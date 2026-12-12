#include "channel/runtime.hpp"

#include "nmos/ids.hpp"
#include "srt/url.hpp"
#include "util/jsonutil.hpp"
#include "util/logging.hpp"
#include "util/net.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace srtgw
{
namespace
{
std::string jsonEscape(std::string const& text)
{
    return log::jsonEscape(text);
}

double readRss()
{
    std::ifstream in("/proc/self/statm");
    double pages = 0;
    in >> pages >> pages;
    return pages * 4096.0;
}
} // namespace

ChannelManager::ChannelManager(ConfigStore& store)
    : store_(store)
    , ids_(makeNmosIds(store.config().nmosSeed))
{
}

ChannelManager::~ChannelManager()
{
    stop();
}

NmosIds ChannelManager::ids() const
{
    return ids_;
}

std::shared_ptr<MxlDomain> ChannelManager::outputDomain() const
{
    return output_;
}

void ChannelManager::loadRoutes()
{
    auto const path = store_.config().stateDir + "/routes.json";
    std::ifstream in(path);
    if (!in)
    {
        return;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    std::string error;
    auto const root = json::parse(buffer.str(), &error);
    if (!error.empty() || !root.is<picojson::object>())
    {
        log::warn("routes_unreadable", {{"path", path}});
        return;
    }
    auto read = [](picojson::value const& value) {
        FlowRoute route;
        route.active = json::fieldBool(value, "active", false);
        route.domainId = json::fieldString(value, "domain_id", "");
        route.flowId = json::fieldString(value, "flow_id", "");
        route.mirror = json::fieldBool(value, "mirror", false);
        return route;
    };
    for (auto const& item : root.get<picojson::object>())
    {
        if (json::has(item.second, "video"))
        {
            videoRoutes_[item.first] = read(json::fieldValue(item.second, "video"));
        }
        if (json::has(item.second, "audio"))
        {
            audioRoutes_[item.first] = read(json::fieldValue(item.second, "audio"));
        }
        if (auto const coded = json::field(item.second, "coded"); coded && coded->is<picojson::object>())
        {
            for (auto const& receiver : coded->get<picojson::object>())
            {
                codedRoutes_[item.first][receiver.first] = read(receiver.second);
            }
        }
    }
    log::info("routes_loaded", {{"path", path}});
}

void ChannelManager::saveRoutes() const
{
    auto const dir = store_.config().stateDir;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec)
    {
        log::warn("routes_not_saved", {{"path", dir}, {"error", ec.message()}});
        return;
    }
    picojson::object root;
    std::map<std::string, int> ids;
    for (auto const& item : videoRoutes_)
    {
        ids[item.first] = 1;
    }
    for (auto const& item : audioRoutes_)
    {
        ids[item.first] = 1;
    }
    for (auto const& item : codedRoutes_)
    {
        ids[item.first] = 1;
    }
    auto write = [](FlowRoute const& route) {
        picojson::object obj;
        obj["active"] = picojson::value(route.active);
        obj["domain_id"] = picojson::value(route.domainId);
        obj["flow_id"] = picojson::value(route.flowId);
        obj["mirror"] = picojson::value(route.mirror);
        return picojson::value(obj);
    };
    for (auto const& item : ids)
    {
        picojson::object channel;
        if (videoRoutes_.count(item.first) != 0)
        {
            channel["video"] = write(videoRoutes_.at(item.first));
        }
        if (audioRoutes_.count(item.first) != 0)
        {
            channel["audio"] = write(audioRoutes_.at(item.first));
        }
        if (codedRoutes_.count(item.first) != 0)
        {
            picojson::object coded;
            for (auto const& receiver : codedRoutes_.at(item.first))
            {
                coded[receiver.first] = write(receiver.second);
            }
            channel["coded"] = picojson::value(coded);
        }
        root[item.first] = picojson::value(channel);
    }
    auto const path = dir + "/routes.json";
    std::ofstream out(path, std::ios::trunc);
    if (!out)
    {
        log::warn("routes_not_saved", {{"path", path}});
        return;
    }
    out << picojson::value(root).serialize() << '\n';
}

void ChannelManager::start()
{
    auto const config = store_.config();
    ids_ = makeNmosIds(config.nmosSeed);
    for (auto const& channel : config.channels)
    {
        if (!channel.enabled || channel.rtmp.enabled() || channel.srt.mode == "caller" || channel.srt.localPort == 0)
        {
            continue;
        }
        std::string bindError;
        if (!udpBindAvailable(channel.srt.localAddress, channel.srt.localPort, &bindError))
        {
            throw std::runtime_error("cannot bind UDP " + channel.id + " port " + std::to_string(channel.srt.localPort) + ": " + bindError);
        }
    }
    output_ = std::make_shared<MxlDomain>(config.mxlOutputDomainDir, config.mxlOutputDomainId, config.historyDurationNs, true);
    stop_.store(false);
    ready_.store(true);
    loadRoutes();
    for (auto const& channel : config.channels)
    {
        if (channel.enabled)
        {
            launch(channel);
        }
    }
    supervisor_ = std::thread([this] { supervise(); });
    log::info("channels_started", {{"count", std::to_string(config.channels.size())}});
}

void ChannelManager::stop()
{
    stop_.store(true);
    if (supervisor_.joinable())
    {
        supervisor_.join();
    }
    // The pipelines are stopped outside mu_: an egress asks route() (which takes mu_) on every
    // grain, so joining it under mu_ deadlocked the shutdown with two egress channels or more
    // (the second one blocked in route() while the first was being stopped). All are asked to
    // stop first, so they end in parallel.
    std::map<std::string, Slot> stopping;
    {
        std::lock_guard const lock{mu_};
        stopping.swap(slots_);
        ready_.store(false);
    }
    for (auto& item : stopping)
    {
        stopSlot(item.second);
    }
    stopping.clear();
}

void ChannelManager::stopSlot(Slot& slot)
{
    if (slot.ingest)
    {
        slot.ingest->requestStop();
    }
    if (slot.egress)
    {
        slot.egress->requestStop();
    }
}

bool ChannelManager::ready() const
{
    return ready_.load();
}

void ChannelManager::launch(ChannelConfig const& channel)
{
    Slot slot;
    slot.signature = channelSignature(channel);
    auto const config = store_.config();
    if (channel.direction == "ingest")
    {
        std::vector<std::string> audioIds;
        for (std::size_t i = 0; i < channel.audioOutputs.size(); ++i)
        {
            audioIds.push_back(ids_.audioFlow(channel, static_cast<int>(i)));
        }
        auto decoder = channel.decoder.empty() ? config.decoder : channel.decoder;
        auto configured = channel;
        configured.announceAddress = config.hostAddress;
        GpuFlowSettings gpuFlows;
        gpuFlows.mode = config.gpuFlows;
        gpuFlows.host = config.gpuFlowsHost;
        slot.ingest = std::make_unique<IngestPipeline>(configured, output_, ids_.videoFlow(channel), audioIds, decoder, gpuFlows);
        }
    else
    {
        auto encoder = channel.encoder.empty() ? config.encoder : channel.encoder;
        auto configured = channel;
        configured.announceAddress = config.hostAddress;
        slot.egress = std::make_unique<EgressPipeline>(configured, encoder, [this](std::string const& id, bool* mirror) { return openInput(id, mirror); },
            [this, id = channel.id](bool video) { return route(id, video); },
            [this, id = channel.id](std::string const& receiver) { return codedRoute(id, receiver); },
            [this](std::string const& domainId) { return domainPath(domainId); });
    }
    IngestPipeline* ingest = nullptr;
    EgressPipeline* egress = nullptr;
    {
        std::lock_guard const lock{mu_};
        auto const id = channel.id;
        slots_[id] = std::move(slot);
        ingest = slots_[id].ingest.get();
        egress = slots_[id].egress.get();
    }
    if (ingest != nullptr)
    {
        ingest->start();
    }
    if (egress != nullptr)
    {
        egress->start();
    }
}

std::shared_ptr<MxlDomain> ChannelManager::openInput(std::string const& domainId, bool* mirror)
{
    auto const config = store_.config();
    if (mirror != nullptr)
    {
        *mirror = false;
    }
    if (domainId.empty())
    {
        return nullptr;
    }
    std::string path = domainId == config.mxlOutputDomainId ? config.mxlOutputDomainDir : resolveDomainPath(config.mxlDomainScanPath, domainId);
    bool isMirror = false;
    for (auto const& domain : scanDomains(config.mxlDomainScanPath))
    {
        if (domain.id == domainId)
        {
            isMirror = domain.mirror;
            path = domain.path;
        }
    }
    if (mirror != nullptr)
    {
        *mirror = isMirror;
    }
    if (path.empty())
    {
        return nullptr;
    }
    // A new MXL instance for each caller: MXL shares one reader per flow id within an instance,
    // so a reader still open elsewhere in a shared instance would hand back the deleted files of
    // a re-created flow.
    try
    {
        return std::make_shared<MxlDomain>(path, domainId, config.historyDurationNs, false);
    }
    catch (std::exception const& ex)
    {
        log::warn("mxl_input_domain_failed", {{"id", domainId}, {"error", ex.what()}});
        return nullptr;
    }
}

void ChannelManager::supervise()
{
    while (!stop_.load())
    {
        auto const config = store_.config();
        std::map<std::string, ChannelConfig> wanted;
        for (auto const& channel : config.channels)
        {
            if (channel.enabled)
            {
                wanted[channel.id] = channel;
            }
        }
        std::vector<ChannelConfig> starting;
        // Channels that go are stopped outside mu_ (see stop()).
        std::vector<Slot> removed;
        {
            std::lock_guard const lock{mu_};
            for (auto it = slots_.begin(); it != slots_.end();)
            {
                auto const found = wanted.find(it->first);
                if (found == wanted.end() || channelSignature(found->second) != it->second.signature)
                {
                    removed.push_back(std::move(it->second));
                    it = slots_.erase(it);
                }
                else
                {
                    // `av` alone changed: the running pipeline takes it live (A/V sync contract v1).
                    if (it->second.ingest)
                    {
                        it->second.ingest->setAvDelay(found->second.avVideoDelayMs, found->second.avAudioDelayMs);
                    }
                    wanted.erase(found);
                    ++it;
                }
            }
            for (auto const& item : wanted)
            {
                if (slots_.count(item.first) == 0)
                {
                    starting.push_back(item.second);
                }
            }
        }
        for (auto& slot : removed)
        {
            stopSlot(slot);
        }
        removed.clear();
        for (auto const& channel : starting)
        {
            try
            {
                launch(channel);
            }
            catch (std::exception const& ex)
            {
                log::error("channel_start_failed", {{"channel", channel.id}, {"error", ex.what()}});
            }
        }
        if (output_)
        {
            output_->garbageCollect();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }
}

void ChannelManager::setRoute(std::string const& id, bool video, FlowRoute route)
{
    auto const config = store_.config();
    for (auto const& domain : scanDomains(config.mxlDomainScanPath))
    {
        if (domain.id == route.domainId)
        {
            route.mirror = domain.mirror;
        }
    }
    std::lock_guard const lock{mu_};
    route.generation = ++routeGeneration_;
    if (video)
    {
        videoRoutes_[id] = std::move(route);
    }
    else
    {
        audioRoutes_[id] = std::move(route);
    }
    log::info("route_updated", {{"channel", id}, {"kind", video ? "video" : "audio"}, {"flow", video ? videoRoutes_[id].flowId : audioRoutes_[id].flowId}});
    saveRoutes();
}

void ChannelManager::setCodedRoute(std::string const& id, std::string const& receiver, FlowRoute route)
{
    std::lock_guard const lock{mu_};
    route.generation = ++routeGeneration_;
    log::info("route_updated", {{"channel", id}, {"kind", "coded " + receiver}, {"flow", route.flowId}, {"active", route.active ? "true" : "false"}});
    codedRoutes_[id][receiver] = std::move(route);
    saveRoutes();
}

FlowRoute ChannelManager::codedRoute(std::string const& id, std::string const& receiver) const
{
    std::lock_guard const lock{mu_};
    auto const it = codedRoutes_.find(id);
    if (it == codedRoutes_.end())
    {
        return {};
    }
    auto const found = it->second.find(receiver);
    return found == it->second.end() ? FlowRoute{} : found->second;
}

std::string ChannelManager::domainPath(std::string const& domainId) const
{
    auto const config = store_.config();
    if (domainId.empty())
    {
        return {};
    }
    if (domainId == config.mxlOutputDomainId)
    {
        return config.mxlOutputDomainDir;
    }
    return resolveDomainPath(config.mxlDomainScanPath, domainId);
}

FlowRoute ChannelManager::route(std::string const& id, bool video) const
{
    std::lock_guard const lock{mu_};
    auto const& table = video ? videoRoutes_ : audioRoutes_;
    auto const it = table.find(id);
    if (it == table.end())
    {
        return {};
    }
    return it->second;
}

std::string ChannelManager::statusJson() const
{
    std::ostringstream out;
    out << "{\"ready\":" << (ready_.load() ? "true" : "false") << ",\"channels\":[";
    auto const config = store_.config();
    bool first = true;
    for (auto const& channel : config.channels)
    {
        if (!first)
        {
            out << ',';
        }
        first = false;
        out << channelJson(channel.id, true);
    }
    out << "]}";
    return out.str();
}

std::string ChannelManager::avEntryJson(ChannelConfig const& channel) const
{
    AvDelayPlan plan = planAvDelay(channel.avVideoDelayMs, channel.avAudioDelayMs, channel.target.rate.num, channel.target.rate.den);
    double videoMs = channel.avVideoDelayMs;
    double audioMs = channel.avAudioDelayMs;
    std::string state = "pending";
    {
        std::lock_guard const lock{mu_};
        auto const it = slots_.find(channel.id);
        if (it != slots_.end() && it->second.ingest)
        {
            double runningVideo = 0;
            double runningAudio = 0;
            auto const running = it->second.ingest->avDelay(&runningVideo, &runningAudio);
            if (runningVideo == videoMs && runningAudio == audioMs)
            {
                plan = running;
                state = "ok";
            }
        }
    }
    std::ostringstream out;
    out << "{\"id\":\"" << jsonEscape(channel.id) << "\",\"direction\":\"input\",\"video_delay_ms\":" << videoMs << ",\"audio_delay_ms\":" << audioMs
        << ",\"applied\":{\"video_frames\":" << plan.videoFrames << ",\"audio_samples\":" << plan.audioSamples << ",\"video_ms\":" << plan.videoMs
        << ",\"audio_ms\":" << plan.audioMs << "},\"state\":\"" << state << "\",\"error\":null}";
    return out.str();
}

void ChannelManager::applyAv(std::string const& id, double videoDelayMs, double audioDelayMs)
{
    std::lock_guard const lock{mu_};
    auto const it = slots_.find(id);
    if (it != slots_.end() && it->second.ingest)
    {
        it->second.ingest->setAvDelay(videoDelayMs, audioDelayMs);
    }
}

std::string ChannelManager::channelJson(std::string const& id, bool wrapped) const
{
    PipelineStatus status;
    bool found = false;
    {
        std::lock_guard const lock{mu_};
        auto const it = slots_.find(id);
        if (it != slots_.end())
        {
            found = true;
            status = it->second.ingest ? it->second.ingest->status() : it->second.egress->status();
        }
    }
    ChannelConfig channel;
    bool haveChannel = false;
    auto const config = store_.config();
    for (auto const& item : config.channels)
    {
        if (item.id == id)
        {
            channel = item;
            haveChannel = true;
        }
    }
    if (!haveChannel)
    {
        return wrapped ? "{}" : "";
    }
    if (!found)
    {
        status.state = channel.enabled ? "connecting" : "idle";
        status.targetFormat = channel.target.label();
    }
    auto const videoRoute = route(id, true);
    auto const audioRoute = route(id, false);
    std::ostringstream out;
    out << "{\"id\":\"" << jsonEscape(id) << "\",\"label\":\"" << jsonEscape(channel.label) << "\",\"direction\":\"" << channel.direction
        << "\",\"enabled\":" << (channel.enabled ? "true" : "false") << ",\"state\":\"" << status.state << "\",\"error\":\"" << jsonEscape(status.error)
        << "\",\"peer\":\"" << jsonEscape(status.peer) << "\",\"source_format\":\"" << jsonEscape(status.sourceFormat) << "\",\"target_format\":\""
        << jsonEscape(status.targetFormat.empty() ? channel.target.label() : status.targetFormat) << "\",\"decoder\":\"" << jsonEscape(status.decoder)
        << "\",\"encoder\":\"" << jsonEscape(status.encoder) << "\",\"video_codec_hw\":\"" << videoCodecHw(status.decoder, status.encoder) << "\",\"frames\":" << status.frames << ",\"repeats\":" << status.repeats << ",\"drops\":" << status.drops
        << ",\"repeated_frames\":" << status.repeatedFrames << ",\"slate_frames\":" << status.slateFrames << ",\"audio_silent_grains\":" << status.audioSilentGrains
        << ",\"audio_drift_ppm\":" << status.driftPpm << ",\"audio_fifo_ms\":" << status.fifoMs << ",\"av_resyncs\":{\"video\":" << status.avResyncsVideo
        << ",\"audio\":" << status.avResyncsAudio << "}" << ",\"decode_fps\":" << status.decodeFps << ",\"codec_delay_ms\":" << status.codecDelayMs
        << ",\"encode_fps\":" << status.encodeFps << ",\"failover_active\":" << (status.failover ? "true" : "false") << ",\"timecode\":\""
        << jsonEscape(status.timecode) << "\",\"request\":\"" << jsonEscape(status.request) << "\",\"peer_url\":\""
        << jsonEscape(channel.rtmp.enabled() ? rtmpPeerUrl(channel.rtmp, !config.peerUrlHost.empty() ? config.peerUrlHost : config.hostAddress)
                                             : peerUrl(channel.srt, config.hostAddress, false, config.peerUrlHost))
        << "\",\"protocol\":\"" << (channel.rtmp.enabled() ? "rtmp" : "srt") << "\",\"connect_failures\":" << status.connectFailure.total
        << ",\"last_failure\":\"" << jsonEscape(status.connectFailure.reason) << "\",\"last_failure_at\":\"" << jsonEscape(status.connectFailure.at)
        << "\",\"srt\":{\"rtt_ms\":" << status.srt.rttMs
        << ",\"loss\":" << status.srt.pktLoss << ",\"retrans\":" << status.srt.pktRetrans << ",\"drop\":" << status.srt.pktDrop
        << ",\"bitrate_bps\":" << status.srt.bitrateBps << ",\"buffer_ms\":" << status.srt.bufferMs << ",\"connected\":"
        << (status.srt.connected ? "true" : "false") << ",\"streamid\":\"" << jsonEscape(status.srt.streamId) << "\"";
    if (channel.direction == "egress" && channel.srt.mode == "listener" && !channel.rtmp.enabled())
    {
        // The callers (srt.max_callers, Livemotion 1.5.1-lm.10).
        auto const& n = status.callerCounters;
        out << ",\"max_callers\":" << channel.srt.maxCallers << ",\"callers_connected\":" << status.callers.size() << ",\"callers_accepted\":" << n.accepted
            << ",\"callers_rejected_full\":" << n.rejectedFull << ",\"callers_dropped\":{\"behind\":" << n.droppedBehind << ",\"lost\":" << n.droppedLost
            << "},\"callers\":[";
        for (std::size_t i = 0; i < status.callers.size(); ++i)
        {
            auto const& c = status.callers[i];
            out << (i != 0 ? "," : "") << "{\"peer\":\"" << jsonEscape(c.peer) << "\",\"streamid\":\"" << jsonEscape(c.streamId) << "\",\"connected_at\":\""
                << jsonEscape(c.connectedAt) << "\",\"connected_s\":" << c.connectedS << ",\"rtt_ms\":" << c.rttMs << ",\"loss\":" << c.pktLoss
                << ",\"retrans\":" << c.pktRetrans << ",\"drop\":" << c.pktDrop << ",\"bitrate_bps\":" << c.bitrateBps << ",\"buffer_ms\":" << c.bufferMs
                << ",\"queue_ms\":" << c.queueMs << ",\"queue_bytes\":" << c.queueBytes << ",\"sent_bytes\":" << c.sentBytes << "}";
        }
        out << "]";
    }
    out << "},\"meters\":[";
    for (std::size_t i = 0; i < status.meters.size(); ++i)
    {
        if (i != 0)
        {
            out << ',';
        }
        out << status.meters[i];
    }
    out << "],\"tracks\":[";
    for (std::size_t i = 0; i < status.tracks.size(); ++i)
    {
        if (i != 0)
        {
            out << ',';
        }
        auto const& track = status.tracks[i];
        out << "{\"pid\":" << track.pid << ",\"codec\":\"" << jsonEscape(track.codec) << "\",\"layout\":\"" << jsonEscape(track.layout)
            << "\",\"language\":\"" << jsonEscape(track.language) << "\",\"missing\":" << (track.missing ? "true" : "false") << "}";
    }
    out << "],\"alarms\":[";
    for (std::size_t i = 0; i < status.alarms.size(); ++i)
    {
        if (i != 0)
        {
            out << ',';
        }
        out << "\"" << jsonEscape(status.alarms[i]) << "\"";
    }
    out << "],\"flows\":{\"video\":\"" << (channel.direction == "ingest" ? ids_.videoFlow(channel) : videoRoute.flowId) << "\",\"audio\":[";
    if (channel.direction == "ingest")
    {
        for (std::size_t i = 0; i < channel.audioOutputs.size(); ++i)
        {
            if (i != 0)
            {
                out << ',';
            }
            out << "\"" << ids_.audioFlow(channel, static_cast<int>(i)) << "\"";
        }
    }
    else if (!audioRoute.flowId.empty())
    {
        out << "\"" << audioRoute.flowId << "\"";
    }
    out << "]},\"route\":{\"video_domain\":\"" << videoRoute.domainId << "\",\"video_flow\":\"" << videoRoute.flowId << "\",\"video_active\":"
        << (videoRoute.active ? "true" : "false") << ",\"audio_domain\":\"" << audioRoute.domainId << "\",\"audio_flow\":\"" << audioRoute.flowId
        << "\",\"audio_active\":" << (audioRoute.active ? "true" : "false") << "}";
    if (channel.direction == "egress")
    {
        out << ",\"source\":\"" << jsonEscape(channel.egress.source) << "\",\"muxrate\":" << status.codedMuxrate << ",\"fill_bytes\":" << status.codedFillBytes
            << ",\"coded\":[";
        for (std::size_t i = 0; i < status.coded.size(); ++i)
        {
            auto const& c = status.coded[i];
            auto const r = codedRoute(id, c.receiver);
            out << (i != 0 ? "," : "") << "{\"receiver\":\"" << jsonEscape(c.receiver) << "\",\"state\":\"" << c.state << "\",\"flow\":\"" << jsonEscape(c.flowId)
                << "\",\"domain\":\"" << jsonEscape(r.domainId) << "\",\"codec\":\"" << jsonEscape(c.codec) << "\",\"pid\":" << c.pid << ",\"language\":\""
                << jsonEscape(c.language) << "\",\"label\":\"" << jsonEscape(c.label) << "\",\"bitrate\":" << c.bitrate << ",\"in_mux\":" << (c.inMux ? "true" : "false")
                << ",\"aus\":" << c.aus << ",\"dropped\":" << c.dropped << ",\"reopens\":" << c.reopens << ",\"overruns\":" << c.overruns << ",\"gaps\":" << c.gaps
                << "}";
        }
        out << "]";
    }
    if (channel.rtmp.enabled())
    {
        // RTMP (Livemotion): the server (a listener: rtmp://0.0.0.0:<port>/live), never the stream key.
        auto const& r = status.rtmp;
        out << ",\"rtmp\":{\"mode\":\"" << jsonEscape(channel.rtmp.mode) << "\",\"server\":\"" << jsonEscape(rtmpServerLabel(channel.rtmp)) << "\",\"stream_key_set\":"
            << (channel.rtmp.streamKey.empty() ? "false" : "true") << ",\"connected\":" << (r.connected ? "true" : "false") << ",\"connects\":" << r.connects
            << ",\"failures\":" << r.failures << ",\"last_error\":\"" << jsonEscape(r.lastError) << "\",\"last_error_at\":\"" << jsonEscape(r.lastErrorAt)
            << "\",\"bytes\":" << r.bytes << ",\"bitrate_bps\":" << r.bitrateBps << ",\"video\":\"" << jsonEscape(r.video) << "\",\"audio\":\""
            << jsonEscape(r.audio) << "\"}";
    }
    if (status.hasGpuFlow)
    {
        // The video flow's GPU copy (GPU_FLOWS, Livemotion).
        auto const& g = status.gpuFlow;
        out << ",\"gpu_flow\":{\"state\":\"" << g.state << "\",\"reason\":\"" << jsonEscape(g.reason) << "\",\"host\":\"" << g.host
            << "\",\"host_written_now\":" << (g.hostWanted ? "true" : "false") << ",\"gpu\":" << g.gpu << ",\"slots\":" << g.slots
            << ",\"generation\":" << g.generation << ",\"grains\":" << g.grains << ",\"host_written\":" << g.hostWritten << ",\"host_skipped\":" << g.hostSkipped
            << ",\"grows\":" << g.grows << ",\"convert_ms\":" << g.convertMs << ",\"copy_ms\":" << g.copyMs << ",\"host_ms\":" << g.hostMs << "}";
    }
    out << ",\"thumbnail\":\"/api/v1/channels/" << jsonEscape(id) << "/thumbnail\"}";
    return out.str();
}

std::vector<std::uint8_t> ChannelManager::thumbnail(std::string const& id) const
{
    std::lock_guard const lock{mu_};
    auto const it = slots_.find(id);
    if (it == slots_.end())
    {
        return {};
    }
    auto const status = it->second.ingest ? it->second.ingest->status() : it->second.egress->status();
    return status.jpeg;
}

ProcessMetrics ChannelManager::metrics() const
{
    ProcessMetrics metrics;
    metrics.residentBytes = readRss();
    std::lock_guard const lock{mu_};
    for (auto const& slot : slots_)
    {
        auto const status = slot.second.ingest ? slot.second.ingest->status() : slot.second.egress->status();
        ChannelMetrics item;
        item.id = slot.first;
        item.state = stateCode(status.state);
        item.srtRttMs = status.srt.rttMs;
        item.pktLoss = status.srt.pktLoss;
        item.pktRetrans = status.srt.pktRetrans;
        item.pktDrop = status.srt.pktDrop;
        item.bitrateBps = status.srt.bitrateBps;
        item.bufferMs = status.srt.bufferMs;
        item.connected = status.srt.connected ? 1 : 0;
        item.connectFailures = status.connectFailure.total;
        item.videoFrames = status.frames;
        item.repeats = status.repeats;
        item.drops = status.drops;
        item.flowReopensRecreated = status.flowReopensRecreated;
        item.flowReopensStalled = status.flowReopensStalled;
        item.repeatedFrames = status.repeatedFrames;
        item.slateFrames = status.slateFrames;
        item.audioSilentGrains = status.audioSilentGrains;
        item.avResyncsVideo = status.avResyncsVideo;
        item.avResyncsAudio = status.avResyncsAudio;
        item.avResyncJumpVideoMs = status.avResyncJumpVideoMs;
        item.avResyncJumpAudioMs = status.avResyncJumpAudioMs;
        item.audioDriftPpm = status.driftPpm;
        item.audioFifoMs = status.fifoMs;
        item.decodeErrors = status.decodeErrors;
        item.decodeFps = status.decodeFps;
        item.codecDelayMs = status.codecDelayMs;
        item.encodeFps = status.encodeFps;
        item.encodeLatencyCount = status.encodeLatencyCount;
        item.encodeLatencySum = status.encodeLatencySum;
        item.encodeLatencyBuckets = status.latencyBuckets;
        item.failoverActive = status.failover ? 1 : 0;
        if (slot.second.ingest)
        {
            auto const plan = slot.second.ingest->avDelay();
            item.hasAv = true;
            item.avVideoDelayMs = plan.videoMs;
            item.avAudioDelayMs = plan.audioMs;
        }
        item.decoder = status.decoder;
        if (status.hasGpuFlow)
        {
            auto const& g = status.gpuFlow;
            item.hasGpuFlow = true;
            item.gpuFlowActive = g.state == "active" ? 1 : 0;
            item.gpuFlowGrains = g.grains;
            item.gpuFlowHostWritten = g.hostWritten;
            item.gpuFlowHostSkipped = g.hostSkipped;
            item.gpuFlowSlots = g.slots;
            item.gpuFlowGrows = g.grows;
            item.gpuFlowConvertMs = g.convertMs;
            item.gpuFlowCopyMs = g.copyMs;
            item.gpuFlowHostMs = g.hostMs;
        }
        item.encoder = status.encoder;
        item.sourceFormat = status.sourceFormat;
        item.targetFormat = status.targetFormat;
        for (auto const& coded : status.coded)
        {
            item.codedInputs.emplace_back(coded.receiver, coded.state == "up" ? 1 : 0);
        }
        if (status.hasCallers)
        {
            item.hasCallers = true;
            item.maxCallers = status.maxCallers;
            item.callers = status.callers;
            item.callerCounters = status.callerCounters;
        }
        metrics.channels.push_back(std::move(item));
    }
    return metrics;
}
} // namespace srtgw
