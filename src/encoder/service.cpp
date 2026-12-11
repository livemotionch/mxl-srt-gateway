#include "encoder/service.hpp"

#include "coded/flow.hpp"
#include "media/adapt.hpp"
#include "media/cuda_convert.hpp"
#include "media/encode.hpp"
#include "media/framesync.hpp"
#include "media/gpu_flow.hpp"
#include "media/matrix.hpp"
#include "media/slate.hpp"
#include "media/v210.hpp"
#include "ops/metrics.hpp"
#include "util/logging.hpp"
#include "util/net.hpp"
#include "util/uuid.hpp"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>

namespace srtgw::encoder
{
namespace
{
using Clock = std::chrono::steady_clock;

std::string child(std::string const& seed, std::string const& name)
{
    return uuidV5(coded::seedUuid(seed), name);
}

std::string num(double value)
{
    std::ostringstream out;
    out.precision(10);
    out << value;
    return out.str();
}

std::string str(std::string const& s)
{
    return "\"" + log::jsonEscape(s) + "\"";
}

std::int64_t taiNs(std::uint64_t value)
{
    return static_cast<std::int64_t>(value);
}

// Sample index (48 kHz) to TAI ns.
// A/V sync contract v1: each track's read delay (samples), in document order.
std::vector<std::int64_t> trackDelays(Document const& document)
{
    std::vector<std::int64_t> out;
    for (auto const& track : document.audioTracks)
    {
        out.push_back(trackDelaySamples(document, track));
    }
    return out;
}

std::int64_t sampleNs(std::int64_t sample)
{
    return static_cast<std::int64_t>((static_cast<__int128>(sample) * 62500) / 3);
}

// A flow's head as last seen, when it last moved, and whether its stall was answered by a
// reopen already (once per stall), as the gateway's egress does.
struct HeadWatch
{
    std::uint64_t head = 0;
    Clock::time_point moved;
    bool reopened = false;
    void reset(std::uint64_t now, Clock::time_point at)
    {
        head = now;
        moved = at;
        reopened = false;
    }
    bool stalled(std::uint64_t now, Clock::time_point at)
    {
        if (now != head)
        {
            head = now;
            moved = at;
            reopened = false;
            return false;
        }
        return !reopened && at - moved >= std::chrono::seconds(1);
    }
};

std::string routeKey(FlowRoute const& route)
{
    if (!route.active || route.flowId.empty())
    {
        return {};
    }
    return route.domainId + "/" + route.flowId + "#" + std::to_string(route.generation);
}

// Bytes and frames over the last second, for fps and bitrate.
struct RateMeter
{
    Clock::time_point start = Clock::now();
    std::uint64_t frames = 0;
    std::uint64_t bytes = 0;
    double fps = 0;
    double bps = 0;
    void add(std::uint64_t frameCount, std::uint64_t byteCount)
    {
        frames += frameCount;
        bytes += byteCount;
        auto const now = Clock::now();
        double const seconds = std::chrono::duration<double>(now - start).count();
        if (seconds >= 1.0)
        {
            fps = static_cast<double>(frames) / seconds;
            bps = static_cast<double>(bytes) * 8.0 / seconds;
            frames = 0;
            bytes = 0;
            start = now;
        }
    }
};

// AAC-LC at 48 kHz in an ADTS frame (the native encoder gives raw AAC).
void adtsHeader(int channels, std::size_t payload, std::uint8_t* h)
{
    std::size_t const length = payload + 7;
    int const profile = 1; // AAC LC (object type 2)
    int const rateIndex = 3; // 48000
    int const config = channels == 6 ? 6 : channels;
    h[0] = 0xFF;
    h[1] = 0xF1;
    h[2] = static_cast<std::uint8_t>((profile << 6) | (rateIndex << 2) | ((config >> 2) & 1));
    h[3] = static_cast<std::uint8_t>(((config & 3) << 6) | ((length >> 11) & 3));
    h[4] = static_cast<std::uint8_t>((length >> 3) & 0xFF);
    h[5] = static_cast<std::uint8_t>(((length & 7) << 5) | 0x1F);
    h[6] = 0xFC;
}

// The encoded flow of the video and of an audio track (contract §1.4).
StreamFlow videoFlow(EncoderIds const& ids, std::string const& instance, std::string const& name, Video const& video)
{
    StreamFlow out;
    auto& spec = out.spec;
    spec.id = ids.video().flow;
    spec.label = name + " video";
    spec.description = spec.label;
    spec.group = instance + ":" + spec.label;
    spec.grainRate = coded::grainRateFor(video.bitrate, targetFormat(video).rate.hz());
    spec.codedTag = videoCodedTag(video);
    out.dit = coded::ditFor(video.codec);
    return out;
}

StreamFlow audioFlow(EncoderIds const& ids, std::string const& instance, std::string const& name, AudioTrack const& cfg, Rate const& rate)
{
    StreamFlow out;
    auto& spec = out.spec;
    spec.id = ids.audio(cfg.id).flow;
    spec.label = name + " audio " + cfg.id;
    spec.description = spec.label;
    spec.group = instance + ":" + spec.label;
    // The configured rate (the opened encoder's is the same; 302M: 48000 × channels × 28).
    std::int64_t const bitrate = trackBitrate(cfg);
    spec.grainRate = coded::grainRateFor(bitrate, coded::audioAusPerSecond(cfg.codec, rate.hz()));
    spec.codedTag = audioCodedTag(cfg);
    out.dit = coded::ditFor(cfg.codec);
    return out;
}

Rate documentRate(Document const& document)
{
    return document.video ? targetFormat(*document.video).rate : Rate{25, 1, "25"};
}

std::string stateGauge(std::string const& state)
{
    if (state == "running")
    {
        return "4";
    }
    if (state == "no_signal")
    {
        return "3";
    }
    if (state == "waiting")
    {
        return "2";
    }
    if (state == "error")
    {
        return "5";
    }
    return "0";
}
} // namespace

std::string EncoderIds::audioReceiver(int n) const
{
    return child(seed, "/receiver/audio/" + std::to_string(n));
}

StreamIds EncoderIds::video() const
{
    return {coded::videoFlowId(seed), child(seed, "/coded/video/source"), child(seed, "/coded/video/sender")};
}

StreamIds EncoderIds::audio(std::string const& trackId) const
{
    return {coded::audioFlowId(seed, trackId), child(seed, "/coded/audio/" + trackId + "/source"), child(seed, "/coded/audio/" + trackId + "/sender")};
}

EncoderIds makeEncoderIds(std::string const& seed)
{
    EncoderIds ids;
    ids.seed = seed;
    ids.node = uuidV5(kUuidNamespaceUrl, "mxl-encoder/" + seed + "/node");
    ids.device = uuidV5(kUuidNamespaceUrl, "mxl-encoder/" + seed + "/device");
    ids.videoReceiver = child(seed, "/receiver/video");
    return ids;
}

// ---------------------------------------------------------------------------------------------
// Video: the egress path of the gateway (frame sync, hold, loss picture, adaptation, encoder)
// writing access units instead of a TS.
struct Service::VideoStream
{
    Service& svc;
    Video video;
    std::string name;
    std::atomic<bool> stop{false};
    // A/V sync contract v1: video.delay_ms in whole frames, changed live (Service::apply).
    std::atomic<std::int64_t> delayFrames{0};
    // Frames sent to the encoder (Service::warm; reset by a handover load).
    std::atomic<std::uint64_t> warmFrames{0};
    mutable std::mutex mu;
    VideoStatus status;
    std::thread thread;

    VideoStream(Service& service, Video settings, std::string encoderName, std::int64_t frames)
        : svc(service)
        , video(std::move(settings))
        , name(std::move(encoderName))
        , delayFrames(frames)
    {
        thread = std::thread([this] { run(); });
    }

    ~VideoStream()
    {
        stop.store(true);
        if (thread.joinable())
        {
            thread.join();
        }
    }

    VideoStatus snapshot() const
    {
        std::lock_guard const lock{mu};
        return status;
    }

    void fail(std::string const& error)
    {
        log::error("video_encoder_failed", {{"error", error}});
        {
            std::lock_guard const lock{mu};
            status.state = "error";
            status.error = error;
        }
        while (!stop.load())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }

    void run();
};

void Service::VideoStream::run()
{
    ffmpegOnce();
    VideoFormat const target = targetFormat(video);
    VideoEncoderParams params;
    params.settings = egressSettings(video);
    params.target = target;
    params.applyProfileLevel = true;
    params.fixedGop = true;
    params.cbrHrd = true;
    std::string pref = video.encoder == "auto" ? svc.settings_.hardware : video.encoder;
    OpenedVideoEncoder opened;
    std::string error;
    if (!openVideoEncoder(params, pref, &opened, &error))
    {
        fail(error);
        return;
    }
    AVCodecContext* videoEnc = opened.ctx;
    AVBufferRef* gpuFrames = opened.gpuFrames;
    log::info("codec_opened", {{"stream", "video"}, {"codec", opened.name}, {"hw", opened.nvenc ? "nvenc" : "none"}, {"fallback", opened.fallback}});
    {
        std::lock_guard const lock{mu};
        status.codec = opened.name;
        status.codecHw = opened.nvenc ? "nvenc" : "none";
        status.state = "waiting";
    }
    std::unique_ptr<coded::Writer> writer;
    try
    {
        auto flow = videoFlow(svc.ids_, svc.settings_.instance, name, video);
        writer = std::make_unique<coded::Writer>(*svc.output_, flow.spec, flow.dit, svc.standby());
    }
    catch (std::exception const& ex)
    {
        avcodec_free_context(&videoEnc);
        av_buffer_unref(&gpuFrames);
        fail(ex.what());
        return;
    }
    bool const hevc = video.codec == "hevc";

    std::vector<std::uint8_t> const slate = renderSlate(target.width, target.height, name, true);
    std::vector<std::uint8_t> black(v210Size(target.width, target.height));
    fillV210(black.data(), target.width, target.height, 64, 512, 512);

    std::shared_ptr<MxlDomain> openDomain;
    MxlVideoReader reader;
    std::string openRoute;
    std::string openReason = "activation";
    auto nextOpen = Clock::time_point{};
    auto nextCheck = Clock::time_point{};
    HeadWatch watch;
    bool gpuConvertFailed = false;
    AVFilterGraph* graph = nullptr;
    AVFilterContext* sourceFilter = nullptr;
    AVFilterContext* sinkFilter = nullptr;
    VideoFormat graphSource;
    bool plainGraph = false;
    AVFrame* yuv = nullptr;
    std::vector<std::uint8_t> woven;
    EgressHold hold;
    hold.holdNs = static_cast<std::int64_t>(video.loss.holdMs) * 1000000LL;
    std::vector<std::uint8_t> held;
    bool heldValid = false;
    std::uint64_t heldIndex = 0;
    VideoFormat heldFormat;
    VideoFormat lastFormat;
    bool lastWoven = false;
    std::uint64_t lastSource = 0;
    bool haveSource = false;
    bool forceKey = true;
    // A writer that pauses keeps its head: the newest grain would be shown for ever. A head that
    // has not moved for 3 source grains is a lost source (hold, then the loss picture).
    std::uint64_t seenHead = 0;
    Clock::time_point headMoved = Clock::now();
    int const offset = EgressSettings{}.readOffsetGrains;
    std::map<std::int64_t, std::pair<Clock::time_point, bool>> sentAt; // pts -> (sent, substitute)
    double codecDelayMs = 0;
    RateMeter meter;
    std::uint64_t frames = 0;
    std::uint64_t substituteFrames = 0;
    std::uint64_t repeatedFrames = 0;
    std::uint64_t idrFrames = 0;
    std::uint64_t reopens = 0;
    std::uint64_t index = grainIndexNow(target.rate);
    AVPacket* packet = av_packet_alloc();
    // Handover: the last AU not written (its MXL timestamp), whether the AUs before the next
    // written one were skipped, whether this stream wrote any, and whether the last frame sent
    // to the encoder is one this process writes.
    std::uint64_t lastSkippedDts = 0;
    bool skipped = false;
    bool everWritten = false;
    bool sentWrote = true;

    // GPU_FLOWS (Livemotion): with NVENC at the source's raster the grain is converted from the
    // flow's GPU copy (mxl-gpu) straight into the NVENC frame; a miss reads the host grain for
    // that frame and asks the writer for host grains until the copy serves again.
    gpuinput::Eligibility eligible;
    eligible.mode = svc.settings_.config.gpuFlows;
    eligible.nvenc = opened.nvenc;
    eligible.cudaFrames = videoEnc->hw_frames_ctx != nullptr;
    if (eligible.mode == "auto" && eligible.nvenc && eligible.cudaFrames)
    {
        gpuflow::readerAvailable(&eligible.runtimeMissing);
    }
    void* const gpuContext = cudaconvert::framesContext(videoEnc->hw_frames_ctx);
    std::unique_ptr<GpuFlowReader> gpuReader;
    std::string gpuReaderKey;
    std::string gpuReaderError;
    auto nextGpuReader = Clock::time_point{}; // a reader that could not be created: tried again then
    gpuinput::HostDemand hostDemand;
    gpuinput::Status input;
    input.mode = eligible.mode;
    input.reason = gpuinput::offReason(eligible);
    AVFrame* gpuHeld = nullptr; // the newest frame converted from the copy (hold / repeat)
    bool lastFromGpu = false;
    int gpuErrors = 0; // consecutive Error misses: the GPU read is dropped after 50
    bool gpuReadFailed = false;
    auto dropGpuReader = [&] {
        gpuReader.reset();
        gpuReaderKey.clear();
        hostDemand.reset();
        lastFromGpu = false;
        av_frame_free(&gpuHeld);
    };
    {
        std::lock_guard const lock{mu};
        status.input = input;
    }

    auto drain = [&] {
        while (avcodec_receive_packet(videoEnc, packet) >= 0)
        {
            bool substitute = false;
            if (auto const sent = sentAt.find(packet->pts); sent != sentAt.end())
            {
                double const delayMs = std::chrono::duration<double, std::milli>(Clock::now() - sent->second.first).count();
                codecDelayMs = codecDelayMs == 0 ? delayMs : codecDelayMs * 0.95 + delayMs * 0.05;
                substitute = sent->second.second;
                sentAt.erase(sentAt.begin(), std::next(sent));
            }
            std::int64_t const pts = packet->pts;
            std::int64_t const dts = packet->dts == AV_NOPTS_VALUE ? pts : packet->dts;
            std::int64_t const ptsNs = taiNs(grainTimeNs(target.rate, static_cast<std::uint64_t>(pts - offset)));
            std::int64_t const dtsNs = taiNs(grainTimeNs(target.rate, static_cast<std::uint64_t>(dts - offset)));
            std::uint16_t flags = 0;
            bool const key = (packet->flags & AV_PKT_FLAG_KEY) != 0;
            if (key)
            {
                flags |= coded::kFlagSync;
                ++idrFrames;
            }
            if (coded::hasParameterSets(packet->data, static_cast<std::size_t>(packet->size), hevc))
            {
                flags |= coded::kFlagParameterSets;
            }
            if (substitute)
            {
                flags |= coded::kFlagSubstitute;
            }
            auto const grain = static_cast<std::uint64_t>(pts);
            auto const timestamp = static_cast<std::uint64_t>(std::max<std::int64_t>(0, dtsNs));
            if (!svc.writes(grain))
            {
                // Handover: another process writes this grain (a warm standby, or handed over).
                lastSkippedDts = timestamp;
                skipped = true;
                av_packet_unref(packet);
                continue;
            }
            if (skipped)
            {
                skipped = false;
                if (!everWritten)
                {
                    // Taking over: after the old process's last AU, on its sequence numbers.
                    writer->follow(lastSkippedDts);
                }
                else
                {
                    // Writing again after an abort: readers wait for the IDR this frame forced.
                    writer->skipSequence(1);
                }
            }
            if (!writer->write(ptsNs, timestamp, flags, packet->data, static_cast<std::size_t>(packet->size)))
            {
                std::lock_guard const lock{mu};
                ++status.writeErrors;
            }
            everWritten = true;
            if (!writer->waiting())
            {
                svc.wrote(grain);
            }
            meter.add(0, static_cast<std::uint64_t>(packet->size));
            {
                std::lock_guard const lock{mu};
                status.bytes += static_cast<std::uint64_t>(packet->size);
            }
            av_packet_unref(packet);
        }
    };

    while (!stop.load())
    {
        std::uint64_t const nowIndex = grainIndexNow(target.rate);
        if (nowIndex < index)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        if (nowIndex > index + 4)
        {
            index = nowIndex;
        }
        svc.setTick(index);
        if (svc.idle())
        {
            // A standby before its state is loaded: nothing to read or encode yet.
            {
                std::lock_guard const lock{mu};
                status.state = "standby";
            }
            forceKey = true;
            ++index;
            continue;
        }
        std::uint64_t const tickNs = grainTimeNs(target.rate, index);
        std::uint64_t const nextTickNs = grainTimeNs(target.rate, index + 1);
        std::uint64_t const deadlineNs = tickNs + (nextTickNs - tickNs) / 2;
        auto const budget = [](std::uint64_t until) -> std::uint64_t {
            std::uint64_t const now = taiNowNs();
            return now < until ? until - now : 0;
        };
        auto const route = svc.route(0);
        std::string const key = routeKey(route);
        std::string state = "waiting";
        std::uint8_t const* picture = nullptr;
        std::size_t pictureSize = 0;
        VideoFormat source = target;
        bool live = false;
        AVFrame* copied = nullptr; // this tick's grain, converted from the GPU copy
        if (key != openRoute)
        {
            reader.close();
            openDomain.reset();
            hold.reset();
            heldValid = false;
            dropGpuReader();
            openRoute = key;
            openReason = "activation";
            nextOpen = {};
            watch.reopened = false;
        }
        if (!key.empty())
        {
            auto const now = Clock::now();
            if (reader.isOpen() && now >= nextCheck)
            {
                nextCheck = now + std::chrono::milliseconds(250);
                std::string why = reader.replaced() ? "recreated" : "";
                if (why.empty() && watch.stalled(reader.head(), now))
                {
                    why = "stalled";
                    watch.reopened = true;
                }
                if (!why.empty())
                {
                    ++reopens;
                    log::warn("mxl_flow_reopen", {{"stream", "video"}, {"reason", why}, {"flow", route.flowId}});
                    reader.close();
                    openDomain.reset();
                    openReason = why;
                    nextOpen = {};
                }
            }
            if (!reader.isOpen() && now >= nextOpen)
            {
                nextOpen = now + std::chrono::milliseconds(200);
                if (!openDomain)
                {
                    openDomain = svc.inputDomain(route.domainId);
                }
                if (openDomain && reader.open(*openDomain, route.flowId))
                {
                    bool const wasReopened = watch.reopened;
                    watch.reset(reader.head(), now);
                    watch.reopened = wasReopened;
                    log::info("mxl_flow_open", {{"stream", "video"}, {"reason", openReason}, {"flow", route.flowId}});
                }
            }
            if (reader.isOpen())
            {
                source = reader.format();
                bool const fieldGrains = source.interlaced;
                std::uint64_t head = reader.head();
                if (fieldGrains)
                {
                    head = head % 2 == 1 ? head / 2 : (head > 0 ? head / 2 - 1 : 0);
                }
                auto const tickAt = Clock::now();
                if (head != seenHead)
                {
                    seenHead = head;
                    headMoved = tickAt;
                }
                bool const headFresh = tickAt - headMoved < std::chrono::nanoseconds(static_cast<std::int64_t>(3e9 / std::max(1.0, source.rate.hz())));
                if (head > static_cast<std::uint64_t>(offset) && headFresh)
                {
                    // video.delay_ms: the grain of that many frames earlier, with this tick's PTS
                    // (the delayed video shows older content at the same output time).
                    auto const frames = static_cast<std::uint64_t>(std::max<std::int64_t>(0, delayFrames.load()));
                    std::uint64_t const delayNs = frames > index ? 0 : tickNs - grainTimeNs(target.rate, index - frames);
                    std::uint64_t const due = grainIndexAt(source.rate, tickNs - delayNs);
                    std::uint64_t const srcIndex = std::min(due - static_cast<std::uint64_t>(offset), head);
                    // GPU_FLOWS: the copy first. Interlaced sources (two field grains) and
                    // sources that are scaled stay on the host grains.
                    eligible.convertFailed = gpuConvertFailed || gpuReadFailed;
                    eligible.fieldGrains = fieldGrains;
                    eligible.sameRaster = source.width == target.width && source.height == target.height && source.interlaced == target.interlaced;
                    std::string const off = gpuinput::offReason(eligible);
                    std::uint32_t const slots = gpuinput::wantedSlots(delayFrames.load(), offset);
                    std::string const gpuKey = openRoute + "#" + std::to_string(reopens) + "#" + std::to_string(slots);
                    bool const retry = gpuReader && !gpuReader->ok() && tickAt >= nextGpuReader;
                    if (!off.empty() || gpuKey != gpuReaderKey || retry)
                    {
                        if (gpuReader)
                        {
                            dropGpuReader();
                        }
                        gpuReaderError.clear();
                        if (off.empty())
                        {
                            gpuReader = std::make_unique<GpuFlowReader>(openDomain->path(), route.flowId, gpuContext, slots);
                            gpuReaderKey = gpuKey;
                            gpuReaderError = gpuReader->ok() ? "" : gpuReader->error();
                            if (!gpuReader->ok())
                            {
                                log::warn("gpu_flow_reader_failed", {{"stream", "video"}, {"flow", route.flowId}, {"reason", gpuReaderError}});
                                nextGpuReader = tickAt + std::chrono::seconds(5);
                            }
                        }
                    }
                    bool fromCopy = false;
                    std::string hostReason = off;
                    if (off.empty() && gpuReader && gpuReader->ok())
                    {
                        gpuinput::Miss miss = gpuinput::Miss::Error;
                        copied = av_frame_alloc();
                        fromCopy = copied != nullptr && av_hwframe_get_buffer(videoEnc->hw_frames_ctx, copied, 0) >= 0 &&
                                   gpuReader->read(srcIndex, budget(deadlineNs), source.width, source.height, copied, &miss);
                        if (!fromCopy)
                        {
                            av_frame_free(&copied);
                            gpuinput::countMiss(input, miss);
                            hostReason = gpuinput::missName(miss);
                            gpuErrors = miss == gpuinput::Miss::Error ? gpuErrors + 1 : 0;
                            if (gpuErrors >= 50)
                            {
                                log::error("gpu_flow_read_failed", {{"stream", "video"}, {"flow", route.flowId}});
                                gpuReadFailed = true;
                            }
                        }
                        else
                        {
                            gpuErrors = 0;
                        }
                        if (hostDemand.update(!fromCopy, static_cast<std::int64_t>(taiNowNs())))
                        {
                            gpuReader->wantHost(hostDemand.wanted());
                            log::info("gpu_flow_want_host", {{"stream", "video"}, {"flow", route.flowId}, {"want", hostDemand.wanted() ? "true" : "false"},
                                                                {"reason", fromCopy ? "" : hostReason}});
                        }
                    }
                    else if (off.empty() && !gpuReaderError.empty())
                    {
                        hostReason = gpuReaderError;
                    }
                    bool invalid = false;
                    std::uint8_t const* grain = nullptr;
                    std::size_t grainSize = 0;
                    bool haveGrain = false;
                    if (fromCopy)
                    {
                        live = true;
                        state = "running";
                        lastSource = srcIndex;
                        haveSource = true;
                        lastFormat = source;
                        lastWoven = false;
                        lastFromGpu = true;
                        av_frame_free(&gpuHeld);
                        gpuHeld = av_frame_clone(copied);
                        gpuinput::countGpu(input);
                    }
                    else
                    {
                        haveGrain = reader.view(fieldGrains ? srcIndex * 2 : srcIndex, budget(deadlineNs), &grain, &grainSize, &invalid) && !invalid;
                    }
                    if (haveGrain && fieldGrains)
                    {
                        auto const stride = v210Stride(source.width);
                        std::size_t const fieldBytes = stride * static_cast<std::size_t>(source.height / 2);
                        std::uint8_t const* second = nullptr;
                        std::size_t secondSize = 0;
                        haveGrain = grainSize >= fieldBytes && reader.view(srcIndex * 2 + 1, budget(deadlineNs), &second, &secondSize, &invalid) && !invalid &&
                                    secondSize >= fieldBytes;
                        if (haveGrain)
                        {
                            bool const topFirst = source.fieldOrder != "bff";
                            woven.resize(v210Size(source.width, source.height));
                            interleaveV210Fields(topFirst ? grain : second, topFirst ? second : grain, stride, source.height, woven.data());
                            grain = woven.data();
                            grainSize = woven.size();
                        }
                    }
                    if (haveGrain)
                    {
                        picture = grain;
                        pictureSize = grainSize;
                        live = true;
                        state = "running";
                        lastSource = srcIndex;
                        haveSource = true;
                        lastFormat = source;
                        lastWoven = fieldGrains;
                        lastFromGpu = false;
                        gpuinput::countHost(input, hostReason);
                    }
                    else if (!fromCopy)
                    {
                        state = "no_signal";
                    }
                }
                else
                {
                    state = "no_signal";
                }
            }
            else
            {
                state = "no_signal";
            }
        }
        bool substitute = !live;
        auto const choice = hold.decide(live, static_cast<std::int64_t>(tickNs));
        // A frame already on the GPU (from the copy): this tick's, or the held one.
        AVFrame* ready = nullptr;
        bool const gpuHold = lastFromGpu && gpuHeld != nullptr;
        if (choice == EgressPicture::Repeat || (choice == EgressPicture::Slate && video.loss.then == "hold"))
        {
            if (!gpuHold && (!heldValid || heldIndex != lastSource))
            {
                heldValid = false;
                std::uint8_t const* last = nullptr;
                std::size_t lastSize = 0;
                bool lastInvalid = false;
                if (lastWoven && woven.size() == v210Size(lastFormat.width, lastFormat.height))
                {
                    held = woven;
                    heldValid = true;
                }
                else if (!lastWoven && haveSource && reader.isOpen() && reader.view(lastSource, 0, &last, &lastSize, &lastInvalid) && !lastInvalid)
                {
                    held.assign(last, last + lastSize);
                    heldValid = true;
                }
                heldIndex = lastSource;
                heldFormat = lastFormat;
            }
        }
        if (choice == EgressPicture::Repeat && gpuHold)
        {
            ready = gpuHeld;
            source = lastFormat;
            state = "running";
            substitute = false;
            ++repeatedFrames;
        }
        else if (choice == EgressPicture::Repeat && heldValid)
        {
            picture = held.data();
            pictureSize = held.size();
            source = heldFormat;
            state = "running";
            substitute = false;
            ++repeatedFrames;
        }
        else if (choice == EgressPicture::Slate)
        {
            substitute = true;
            if (video.loss.then == "hold" && gpuHold)
            {
                ready = gpuHeld;
                source = lastFormat;
            }
            else if (video.loss.then == "hold" && heldValid)
            {
                picture = held.data();
                pictureSize = held.size();
                source = heldFormat;
            }
            else
            {
                auto const& loss = video.loss.then == "slate" ? slate : black;
                picture = loss.data();
                pictureSize = loss.size();
                source = target;
            }
        }
        else if (choice == EgressPicture::Source)
        {
            substitute = false;
            ready = copied;
        }
        if (ready == nullptr && (picture == nullptr || (pictureSize != v210Size(source.width, source.height) && pictureSize != v210Size(target.width, target.height))))
        {
            auto const& loss = video.loss.then == "slate" ? slate : black;
            picture = loss.data();
            pictureSize = loss.size();
            source = target;
            substitute = true;
        }
        if (graph == nullptr || source.width != graphSource.width || source.height != graphSource.height || source.interlaced != graphSource.interlaced)
        {
            avfilter_graph_free(&graph);
            graph = avfilter_graph_alloc();
            auto plan = planAdaptation(source, target, "bwdif", "letterbox", "bicubic", "auto");
            std::string desc = ffmpegFilter(plan, false);
            plainGraph = desc == "format=yuv422p10le";
            bool const toNv12 = videoEnc->hw_frames_ctx != nullptr;
            auto const marker = desc.rfind("format=yuv422p10le");
            if (marker != std::string::npos)
            {
                desc.replace(marker, std::string("format=yuv422p10le").size(), toNv12 ? "format=nv12" : "format=yuv420p");
            }
            char args[256];
            std::snprintf(args, sizeof(args), "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=1/1", source.width, source.height, AV_PIX_FMT_YUV422P10LE,
                target.rate.den, target.rate.num);
            avfilter_graph_create_filter(&sourceFilter, avfilter_get_by_name("buffer"), "in", args, nullptr, graph);
            avfilter_graph_create_filter(&sinkFilter, avfilter_get_by_name("buffersink"), "out", nullptr, nullptr, graph);
            enum AVPixelFormat const pixfmts[] = {toNv12 ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P, AV_PIX_FMT_NONE};
            av_opt_set_int_list(sinkFilter, "pix_fmts", pixfmts, AV_PIX_FMT_NONE, AV_OPT_SEARCH_CHILDREN);
            AVFilterInOut* outputs = avfilter_inout_alloc();
            AVFilterInOut* inputs = avfilter_inout_alloc();
            outputs->name = av_strdup("in");
            outputs->filter_ctx = sourceFilter;
            outputs->pad_idx = 0;
            inputs->name = av_strdup("out");
            inputs->filter_ctx = sinkFilter;
            inputs->pad_idx = 0;
            if (avfilter_graph_parse_ptr(graph, desc.c_str(), &inputs, &outputs, nullptr) < 0 || avfilter_graph_config(graph, nullptr) < 0)
            {
                avfilter_graph_free(&graph);
            }
            avfilter_inout_free(&inputs);
            avfilter_inout_free(&outputs);
            graphSource = source;
            if (source.width != target.width || source.height != target.height || source.interlaced != target.interlaced)
            {
                log::info("video_adapt", {{"source", source.label()}, {"target", target.label()}, {"filter", desc}});
            }
        }
        bool const gpuInput = videoEnc->hw_frames_ctx != nullptr;
        bool const sameRaster = source.width == target.width && source.height == target.height && source.interlaced == target.interlaced &&
                                (!source.interlaced || source.fieldOrder == target.fieldOrder);
        AVFrame* frame = av_frame_alloc();
        AVFrame* raw = nullptr;
        bool haveFrame = false;
        if (ready != nullptr)
        {
            haveFrame = av_frame_ref(frame, ready) >= 0;
        }
        if (!haveFrame && picture == nullptr)
        {
            auto const& loss = video.loss.then == "slate" ? slate : black;
            picture = loss.data();
            pictureSize = loss.size();
            source = target;
            substitute = true;
        }
        if (!haveFrame && gpuInput && sameRaster && !gpuConvertFailed)
        {
            haveFrame = av_hwframe_get_buffer(videoEnc->hw_frames_ctx, frame, 0) >= 0 && cudaconvert::toNv12(picture, source.width, source.height, source.interlaced, frame);
            if (!haveFrame)
            {
                log::error("gpu_nv12_failed", {{"stream", "video"}});
                gpuConvertFailed = true;
                av_frame_unref(frame);
            }
        }
        if (!haveFrame && !gpuInput && plainGraph && videoEnc->pix_fmt == AV_PIX_FMT_YUV420P)
        {
            if (yuv == nullptr || yuv->width != source.width || yuv->height != source.height)
            {
                av_frame_free(&yuv);
                yuv = av_frame_alloc();
                yuv->format = AV_PIX_FMT_YUV420P;
                yuv->width = source.width;
                yuv->height = source.height;
                if (av_frame_get_buffer(yuv, 0) < 0)
                {
                    av_frame_free(&yuv);
                }
            }
            if (yuv != nullptr && av_frame_make_writable(yuv) >= 0)
            {
                v210ToYuv420(picture, v210Stride(source.width), source.width, source.height, source.interlaced, yuv->data[0], yuv->linesize[0], yuv->data[1],
                    yuv->data[2], yuv->linesize[1]);
                haveFrame = av_frame_ref(frame, yuv) >= 0;
            }
        }
        if (!haveFrame)
        {
            raw = unpackV210(picture, static_cast<int>(pictureSize), source.width, source.height);
            if (raw == nullptr)
            {
                raw = av_frame_alloc();
                raw->format = AV_PIX_FMT_YUV422P10LE;
                raw->width = source.width;
                raw->height = source.height;
                av_frame_get_buffer(raw, 0);
            }
            raw->pts = static_cast<std::int64_t>(index);
            AVFrame* adapted = av_frame_alloc();
            if (graph != nullptr && av_buffersrc_add_frame(sourceFilter, raw) >= 0 && av_buffersink_get_frame(sinkFilter, adapted) >= 0)
            {
                if (gpuInput)
                {
                    haveFrame = av_hwframe_get_buffer(videoEnc->hw_frames_ctx, frame, 0) >= 0 && av_hwframe_transfer_data(frame, adapted, 0) >= 0;
                }
                else
                {
                    av_frame_move_ref(frame, adapted);
                    haveFrame = true;
                }
            }
            av_frame_free(&adapted);
        }
        if (haveFrame)
        {
            frame->pts = static_cast<std::int64_t>(index);
            if (target.interlaced)
            {
                frame->flags |= AV_FRAME_FLAG_INTERLACED;
                if (target.fieldOrder != "bff")
                {
                    frame->flags |= AV_FRAME_FLAG_TOP_FIELD_FIRST;
                }
            }
            // Handover: the first frame this process writes after frames it did not write is an
            // IDR (the new side at grain `at`, the old side again after an abort). With B-frames
            // the old side's last frame is a P: nothing it writes refers to a frame it doesn't.
            bool const writesFrame = svc.writes(index);
            if (writesFrame && !sentWrote)
            {
                forceKey = true;
            }
            sentWrote = writesFrame;
            if (forceKey)
            {
                frame->pict_type = AV_PICTURE_TYPE_I;
                frame->flags |= AV_FRAME_FLAG_KEY;
                forceKey = false;
            }
            else if (video.bframes > 0 && writesFrame && !svc.writes(index + 1))
            {
                frame->pict_type = AV_PICTURE_TYPE_P;
            }
            sentAt[frame->pts] = {Clock::now(), substitute};
            while (sentAt.size() > 64)
            {
                sentAt.erase(sentAt.begin());
            }
            if (avcodec_send_frame(videoEnc, frame) >= 0)
            {
                drain();
            }
            ++frames;
            warmFrames.fetch_add(1);
            substituteFrames += substitute ? 1 : 0;
            meter.add(1, 0);
        }
        av_frame_free(&frame);
        av_frame_free(&raw);
        av_frame_free(&copied);
        if (gpuReader)
        {
            input.gpu = gpuReader->gpu();
            input.imports = gpuReader->imports();
            input.generation = gpuReader->generation();
        }
        input.hostWanted = hostDemand.wanted();
        if (!gpuReader && input.path != "host")
        {
            input.path = "host";
        }
        {
            std::lock_guard const lock{mu};
            status.state = state;
            status.error.clear();
            status.fps = meter.fps;
            status.bitrateBps = meter.bps;
            status.codecDelayMs = codecDelayMs;
            status.substitute = substitute;
            status.frames = frames;
            status.substituteFrames = substituteFrames;
            status.repeatedFrames = repeatedFrames;
            status.idrFrames = idrFrames;
            status.flowReopens = reopens;
            status.source = live ? source.label() : "";
            status.input = input;
        }
        ++index;
    }
    dropGpuReader();
    av_packet_free(&packet);
    avfilter_graph_free(&graph);
    av_frame_free(&yuv);
    avcodec_free_context(&videoEnc);
    av_buffer_unref(&gpuFrames);
    writer.reset();
    reader.close();
}

// ---------------------------------------------------------------------------------------------
// Audio: one thread reads the audio receivers on a tick and feeds every encoded track.
struct Service::AudioEngine
{
    struct Track
    {
        AudioTrack cfg;
        std::string key; // settings, to see a change
        AVCodecContext* enc = nullptr;
        std::unique_ptr<coded::Writer> writer;
        int channels = 0;
        std::vector<float> fifo;
        std::deque<std::pair<int, bool>> segments; // (samples, substitute) in the FIFO
        std::int64_t fifoStart = 0;                // sample index of fifo[0]
        bool haveStart = false;
        // A/V sync contract v1: the samples this track is read later by (changed live).
        std::int64_t delaySamples = 0;
        // Handover, as the video's: the last AU not written, skipped since, wrote any.
        std::uint64_t lastSkippedDts = 0;
        bool skipped = false;
        bool everWritten = false;
        std::uint64_t encodedFrames = 0; // since the last resetWarm
        RateMeter meter;
        AudioStatus status;

        ~Track()
        {
            avcodec_free_context(&enc);
        }
    };

    struct Input
    {
        std::shared_ptr<MxlDomain> domain;
        MxlAudioReader reader;
        std::string key;
        Clock::time_point nextOpen;
        Clock::time_point nextCheck;
        HeadWatch watch;
        // This tick's samples by the delay (samples) they were read with.
        struct Read
        {
            std::vector<float> samples;
            bool valid = false;
        };
        std::map<std::int64_t, Read> reads;
    };

    Service& svc;
    std::atomic<bool> stop{false};
    std::mutex mu; // desired_, name_, rate_, statuses_
    std::vector<AudioTrack> desired_;
    std::vector<std::int64_t> delays_; // samples, by desired_
    std::string name_;
    Rate rate_;
    bool dirty_ = true;
    std::vector<AudioStatus> statuses_;
    std::thread thread;
    // The tick rate and read offset (grains) of the running loop: an AU's grain for the handover.
    Rate tickRate_{25, 1, "25"};
    int const offset_ = EgressSettings{}.readOffsetGrains;
    // The newest grain whose AUs this tick committed (the primary stream without video).
    std::uint64_t wroteGrain_ = 0;
    bool wroteThisTick_ = false;
    std::atomic<bool> warm_{false};
    std::atomic<bool> resetWarm_{false};

    explicit AudioEngine(Service& service)
        : svc(service)
    {
        thread = std::thread([this] { run(); });
    }

    ~AudioEngine()
    {
        stop.store(true);
        if (thread.joinable())
        {
            thread.join();
        }
    }

    void set(std::vector<AudioTrack> tracks, std::vector<std::int64_t> delays, std::string name, Rate rate)
    {
        std::lock_guard const lock{mu};
        desired_ = std::move(tracks);
        delays_ = std::move(delays);
        name_ = std::move(name);
        rate_ = rate;
        dirty_ = true;
    }

    std::vector<AudioStatus> snapshot()
    {
        std::lock_guard const lock{mu};
        return statuses_;
    }

    static std::string keyOf(AudioTrack const& track, std::string const& name, Rate const& rate)
    {
        // Without delay_ms: a delay changes live.
        return trackJson(track, false) + "|" + name + "|" + rate.name;
    }

    std::unique_ptr<Track> open(AudioTrack const& cfg, std::string const& name, Rate const& rate)
    {
        auto track = std::make_unique<Track>();
        track->cfg = cfg;
        track->key = keyOf(cfg, name, rate);
        track->channels = trackChannels(cfg.layout);
        track->status.id = cfg.id;
        track->status.codec = cfg.codec;
        std::string codecName;
        std::string error;
        track->enc = openAudioEncoder(cfg.codec, track->channels, trackBitrate(cfg), cfg.layout, &codecName, &error);
        if (track->enc == nullptr)
        {
            track->status.state = "error";
            track->status.error = codecName + ": " + error;
            log::error("audio_encoder_failed", {{"track", cfg.id}, {"codec", codecName}, {"error", error}});
            return track;
        }
        try
        {
            auto flow = audioFlow(svc.ids_, svc.settings_.instance, name, cfg, rate);
            track->writer = std::make_unique<coded::Writer>(*svc.output_, flow.spec, flow.dit, svc.standby());
        }
        catch (std::exception const& ex)
        {
            track->status.state = "error";
            track->status.error = ex.what();
            log::error("audio_flow_failed", {{"track", cfg.id}, {"error", ex.what()}});
            avcodec_free_context(&track->enc);
            return track;
        }
        log::info("codec_opened", {{"stream", "audio"}, {"track", cfg.id}, {"codec", codecName}, {"channels", std::to_string(track->channels)},
                                     {"bitrate", std::to_string(track->enc->bit_rate)}});
        track->status.state = "waiting";
        return track;
    }

    void writePacket(Track& track, AVPacket* packet, bool substitute)
    {
        std::int64_t const ptsNs = sampleNs(packet->pts);
        // Handover: the AU belongs to the grain its PTS falls in (the video's time base: grain n
        // is shown at grainTimeNs(n - offset)). Both sides frame the samples alike (feed), so the
        // AUs below grain `at` are the old side's and the others the new side's, none twice.
        auto const timestamp = static_cast<std::uint64_t>(std::max<std::int64_t>(0, ptsNs));
        std::uint64_t const grain = grainIndexAt(tickRate_, timestamp) + static_cast<std::uint64_t>(offset_);
        if (!svc.writes(grain))
        {
            track.lastSkippedDts = timestamp;
            track.skipped = true;
            return;
        }
        if (track.skipped)
        {
            track.skipped = false;
            if (!track.everWritten)
            {
                track.writer->follow(track.lastSkippedDts);
            }
            else
            {
                track.writer->skipSequence(1);
            }
        }
        track.everWritten = true;
        std::uint16_t flags = coded::kFlagSync;
        if (substitute)
        {
            flags |= coded::kFlagSubstitute;
        }
        bool ok = false;
        std::size_t bytes = static_cast<std::size_t>(packet->size);
        if (track.cfg.codec == "aac")
        {
            std::vector<std::uint8_t> adts(7 + bytes);
            adtsHeader(track.channels, bytes, adts.data());
            std::memcpy(adts.data() + 7, packet->data, bytes);
            bytes = adts.size();
            ok = track.writer->write(ptsNs, static_cast<std::uint64_t>(std::max<std::int64_t>(0, ptsNs)), flags, adts.data(), adts.size());
        }
        else
        {
            ok = track.writer->write(ptsNs, static_cast<std::uint64_t>(std::max<std::int64_t>(0, ptsNs)), flags, packet->data, bytes);
        }
        ++track.status.aus;
        track.status.bytes += bytes;
        track.status.substituteAus += substitute ? 1 : 0;
        track.status.writeErrors += ok ? 0 : 1;
        track.meter.add(1, bytes);
        if (!track.writer->waiting() && (!wroteThisTick_ || grain > wroteGrain_))
        {
            wroteGrain_ = grain;
            wroteThisTick_ = true;
        }
    }

    // Takes `count` samples (`substitute` when any route had no audio) starting at sample `start`.
    void feed(Track& track, float const* interleaved, int count, std::int64_t start, bool substitute, AVPacket* packet)
    {
        if (track.enc == nullptr || !track.writer)
        {
            return;
        }
        int const channels = track.channels;
        std::int64_t const queued = static_cast<std::int64_t>(track.fifo.size() / static_cast<std::size_t>(channels));
        if (!track.haveStart || track.fifoStart + queued != start)
        {
            // First samples, or ticks were skipped: start the queue again at this chunk, at a
            // multiple of the codec's frame size (sample index from the TAI epoch): every
            // process frames the same samples alike, so a handover switches at a frame boundary.
            track.fifo.clear();
            track.segments.clear();
            int skip = 0;
            if (track.enc->frame_size > 0)
            {
                std::int64_t const size = track.enc->frame_size;
                skip = static_cast<int>(((size - start % size) % size + size) % size);
            }
            if (skip >= count)
            {
                track.haveStart = false;
                return;
            }
            interleaved += static_cast<std::ptrdiff_t>(skip * channels);
            count -= skip;
            start += skip;
            track.fifoStart = start;
            track.haveStart = true;
        }
        track.fifo.insert(track.fifo.end(), interleaved, interleaved + static_cast<std::size_t>(count * channels));
        track.segments.emplace_back(count, substitute);
        int const frameSize = track.enc->frame_size > 0 ? track.enc->frame_size : count;
        while (static_cast<int>(track.fifo.size()) >= frameSize * channels)
        {
            bool frameSubstitute = false;
            int need = frameSize;
            while (need > 0 && !track.segments.empty())
            {
                auto& front = track.segments.front();
                frameSubstitute = frameSubstitute || front.second;
                int const take = std::min(need, front.first);
                front.first -= take;
                need -= take;
                if (front.first == 0)
                {
                    track.segments.pop_front();
                }
            }
            AVFrame* frame = av_frame_alloc();
            frame->nb_samples = frameSize;
            frame->format = track.enc->sample_fmt;
            frame->sample_rate = 48000;
            av_channel_layout_copy(&frame->ch_layout, &track.enc->ch_layout);
            av_frame_get_buffer(frame, 0);
            auto const format = track.enc->sample_fmt;
            packSamples(track.fifo.data(), frameSize, channels,
                SampleLayout{format == AV_SAMPLE_FMT_FLT || format == AV_SAMPLE_FMT_FLTP, av_get_bytes_per_sample(format), av_sample_fmt_is_planar(format) != 0},
                frame->extended_data);
            track.fifo.erase(track.fifo.begin(), track.fifo.begin() + static_cast<std::ptrdiff_t>(frameSize * channels));
            frame->pts = track.fifoStart;
            track.fifoStart += frameSize;
            ++track.encodedFrames;
            if (avcodec_send_frame(track.enc, frame) >= 0)
            {
                while (avcodec_receive_packet(track.enc, packet) >= 0)
                {
                    writePacket(track, packet, frameSubstitute);
                    av_packet_unref(packet);
                }
            }
            av_frame_free(&frame);
            track.status.substitute = frameSubstitute;
        }
    }

    void run();
};

void Service::AudioEngine::run()
{
    ffmpegOnce();
    std::vector<std::unique_ptr<Track>> tracks;
    std::vector<Input> inputs(kAudioReceivers + 1);
    Rate rate;
    std::uint64_t index = 0;
    bool haveIndex = false;
    int const offset = EgressSettings{}.readOffsetGrains;
    AVPacket* packet = av_packet_alloc();
    while (!stop.load())
    {
        {
            std::unique_lock lock{mu};
            if (dirty_)
            {
                dirty_ = false;
                auto const desired = desired_;
                auto const delays = delays_;
                auto const name = name_;
                auto const newRate = rate_;
                lock.unlock();
                std::vector<std::unique_ptr<Track>> next;
                for (std::size_t d = 0; d < desired.size(); ++d)
                {
                    auto const& cfg = desired[d];
                    std::int64_t const delay = d < delays.size() ? delays[d] : 0;
                    auto const key = keyOf(cfg, name, newRate);
                    auto it = std::find_if(tracks.begin(), tracks.end(), [&](auto const& t) { return t && t->cfg.id == cfg.id; });
                    if (it != tracks.end() && (*it)->key == key)
                    {
                        if ((*it)->delaySamples != delay)
                        {
                            log::info("av_delay", {{"stream", "audio"}, {"track", cfg.id}, {"delay_samples", std::to_string(delay)}});
                        }
                        (*it)->cfg = cfg;
                        (*it)->delaySamples = delay;
                        next.push_back(std::move(*it));
                        continue;
                    }
                    if (it != tracks.end())
                    {
                        // A changed track: its writer goes before the new one adopts or replaces the flow.
                        log::info("stream_restart", {{"stream", "audio"}, {"track", cfg.id}});
                        it->reset();
                    }
                    next.push_back(open(cfg, name, newRate));
                    next.back()->delaySamples = delay;
                }
                for (auto& old : tracks)
                {
                    if (old)
                    {
                        log::info("stream_stop", {{"stream", "audio"}, {"track", old->cfg.id}});
                    }
                }
                tracks = std::move(next);
                if (!haveIndex || !newRate.sameAs(rate))
                {
                    rate = newRate;
                    index = grainIndexNow(rate);
                    haveIndex = true;
                }
                lock.lock();
            }
        }
        if (tracks.empty())
        {
            {
                std::lock_guard const lock{mu};
                statuses_.clear();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            index = grainIndexNow(rate);
            continue;
        }
        std::uint64_t const nowIndex = grainIndexNow(rate);
        if (nowIndex < index)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        if (nowIndex > index + 4)
        {
            index = nowIndex;
        }
        tickRate_ = rate;
        if (!svc.hasVideo_.load())
        {
            svc.setTick(index);
        }
        if (resetWarm_.exchange(false))
        {
            for (auto& track : tracks)
            {
                track->encodedFrames = 0;
            }
        }
        if (svc.idle())
        {
            // A standby before its state is loaded: nothing to read or encode yet.
            for (auto& track : tracks)
            {
                track->haveStart = false;
                track->status.state = "standby";
            }
            warm_.store(false);
            {
                std::lock_guard const lock{mu};
                statuses_.clear();
                for (auto const& track : tracks)
                {
                    statuses_.push_back(track->status);
                }
            }
            ++index;
            continue;
        }
        wroteThisTick_ = false;
        int const count = samplesPerGrain(static_cast<std::int64_t>(index), rate.num, rate.den);
        std::int64_t const end = sampleIndexAtGrain(static_cast<std::int64_t>(index + 1), rate.num, rate.den) - sampleIndexAtGrain(offset, rate.num, rate.den);
        std::int64_t const start = end - count;
        std::uint64_t const nextTickNs = grainTimeNs(rate, index + 1);
        // The receivers the tracks route from, and the delays they are read with.
        bool used[kAudioReceivers + 1] = {};
        std::set<std::int64_t> delays[kAudioReceivers + 1];
        for (auto const& track : tracks)
        {
            for (auto const& route : track->cfg.routes)
            {
                used[route.receiver] = true;
                delays[route.receiver].insert(track->delaySamples);
            }
        }
        auto const now = Clock::now();
        for (int n = 1; n <= kAudioReceivers; ++n)
        {
            auto& input = inputs[static_cast<std::size_t>(n)];
            for (auto& read : input.reads)
            {
                read.second.valid = false;
            }
            if (!used[n])
            {
                if (input.reader.isOpen())
                {
                    input.reader.close();
                    input.domain.reset();
                    input.key.clear();
                }
                continue;
            }
            auto const route = svc.route(n);
            std::string const key = routeKey(route);
            if (key != input.key)
            {
                input.reader.close();
                input.domain.reset();
                input.key = key;
                input.nextOpen = {};
                input.watch.reopened = false;
            }
            if (key.empty())
            {
                continue;
            }
            if (input.reader.isOpen() && now >= input.nextCheck)
            {
                input.nextCheck = now + std::chrono::milliseconds(250);
                std::string why = input.reader.replaced() ? "recreated" : "";
                if (why.empty() && input.watch.stalled(input.reader.head(), now))
                {
                    why = "stalled";
                    input.watch.reopened = true;
                }
                if (!why.empty())
                {
                    log::warn("mxl_flow_reopen", {{"stream", "audio"}, {"receiver", std::to_string(n)}, {"reason", why}, {"flow", route.flowId}});
                    input.reader.close();
                    input.domain.reset();
                    input.nextOpen = {};
                }
            }
            if (!input.reader.isOpen() && now >= input.nextOpen)
            {
                input.nextOpen = now + std::chrono::milliseconds(200);
                input.domain = svc.inputDomain(route.domainId);
                if (input.domain && input.reader.open(*input.domain, route.flowId))
                {
                    bool const wasReopened = input.watch.reopened;
                    input.watch.reset(input.reader.head(), now);
                    input.watch.reopened = wasReopened;
                    log::info("mxl_flow_open", {{"stream", "audio"}, {"receiver", std::to_string(n)}, {"flow", route.flowId}});
                }
            }
            if (input.reader.isOpen())
            {
                std::uint64_t const nowNs = taiNowNs();
                std::uint64_t const timeout = std::min<std::uint64_t>(20000000, nowNs < nextTickNs ? nextTickNs - nowNs : 0);
                for (std::int64_t const delay : delays[n])
                {
                    // A delayed read is older than the undelayed one: it is there, no wait.
                    auto& read = input.reads[delay];
                    read.valid = end - delay > 0 && input.reader.read(static_cast<std::uint64_t>(end - delay), count, delay == 0 ? timeout : 0, read.samples);
                }
            }
        }
        std::vector<float> chunk;
        for (auto& trackPtr : tracks)
        {
            auto& track = *trackPtr;
            if (track.enc == nullptr || !track.writer)
            {
                continue;
            }
            int const channels = track.channels;
            chunk.assign(static_cast<std::size_t>(count * channels), 0.f);
            bool substitute = false;
            for (int ch = 0; ch < channels && ch < static_cast<int>(track.cfg.routes.size()); ++ch)
            {
                auto const& route = track.cfg.routes[static_cast<std::size_t>(ch)];
                auto const& input = inputs[static_cast<std::size_t>(route.receiver)];
                int const srcChannels = input.reader.channels();
                auto const read = input.reads.find(track.delaySamples);
                if (read == input.reads.end() || !read->second.valid || route.channel > srcChannels)
                {
                    substitute = true;
                    continue;
                }
                int const src = route.channel - 1;
                for (int i = 0; i < count; ++i)
                {
                    chunk[static_cast<std::size_t>(i * channels + ch)] = read->second.samples[static_cast<std::size_t>(i * srcChannels + src)];
                }
            }
            feed(track, chunk.data(), count, start, substitute, packet);
            track.status.state = substitute ? "no_signal" : "running";
            track.status.bitrateBps = track.meter.bps;
        }
        bool warm = true;
        for (auto const& track : tracks)
        {
            warm = warm && track->enc != nullptr && track->writer && track->encodedFrames >= 5;
        }
        warm_.store(warm);
        if (wroteThisTick_ && !svc.hasVideo_.load())
        {
            svc.wrote(wroteGrain_);
        }
        {
            std::lock_guard const lock{mu};
            statuses_.clear();
            for (auto const& track : tracks)
            {
                statuses_.push_back(track->status);
            }
        }
        ++index;
    }
    av_packet_free(&packet);
}

// ---------------------------------------------------------------------------------------------
Service::Service(Settings settings)
    : settings_(std::move(settings))
    , ids_(makeEncoderIds(settings_.config.nmosSeed))
{
    output_ = std::make_shared<MxlDomain>(settings_.config.mxlOutputDomainDir, settings_.config.mxlOutputDomainId, settings_.config.historyDurationNs, true);
}

Service::~Service()
{
    stop();
}

void Service::start(Document document)
{
    std::lock_guard const lock{mu_};
    started_ = true;
    audio_ = std::make_unique<AudioEngine>(*this);
    if (document.name.empty())
    {
        document.name = settings_.name;
    }
    document_ = document;
    if (document_.video)
    {
        video_ = std::make_unique<VideoStream>(*this, *document_.video, document_.name, videoDelayFrames(document_));
    }
    Rate rate{25, 1, "25"};
    if (document_.video)
    {
        rate = targetFormat(*document_.video).rate;
    }
    hasVideo_.store(document_.video.has_value());
    audio_->set(document_.audioTracks, trackDelays(document_), document_.name, rate);
    generation_.fetch_add(1);
    log::info("encoder_started", {{"name", document_.name}, {"video", document_.video ? document_.video->codec : "none"},
                                     {"audio_tracks", std::to_string(document_.audioTracks.size())}});
}

void Service::requestStop()
{
    std::lock_guard const lock{mu_};
    if (video_)
    {
        video_->stop.store(true);
    }
    if (audio_)
    {
        audio_->stop.store(true);
    }
}

void Service::stop()
{
    std::lock_guard const lock{mu_};
    video_.reset();
    audio_.reset();
}

void Service::apply(Document document)
{
    std::lock_guard const lock{mu_};
    if (document.name.empty())
    {
        document.name = settings_.name;
    }
    bool const nameChanged = document.name != document_.name;
    bool const videoChanged = nameChanged || document.video.has_value() != document_.video.has_value() ||
                              (document.video && videoJson(*document.video, false) != videoJson(*document_.video, false));
    if (videoChanged)
    {
        log::info("stream_restart", {{"stream", "video"}, {"video", document.video ? videoJson(*document.video) : "null"}});
        // The old writer goes first: the new one replaces or adopts the flow.
        video_.reset();
        if (document.video)
        {
            video_ = std::make_unique<VideoStream>(*this, *document.video, document.name, videoDelayFrames(document));
        }
    }
    else if (video_ && document.video)
    {
        // Only video.delay_ms changed (or nothing): live, no restart.
        auto const frames = videoDelayFrames(document);
        if (video_->delayFrames.exchange(frames) != frames)
        {
            log::info("av_delay", {{"stream", "video"}, {"delay_frames", std::to_string(frames)}});
        }
    }
    Rate rate{25, 1, "25"};
    if (document.video)
    {
        rate = targetFormat(*document.video).rate;
    }
    hasVideo_.store(document.video.has_value());
    if (audio_)
    {
        audio_->set(document.audioTracks, trackDelays(document), document.name, rate);
    }
    document_ = std::move(document);
    generation_.fetch_add(1);
}

Document Service::document() const
{
    std::lock_guard const lock{mu_};
    return document_;
}

void Service::setRoute(int receiver, FlowRoute route)
{
    if (receiver < 0 || receiver > kAudioReceivers)
    {
        return;
    }
    std::lock_guard const lock{routesMu_};
    route.generation = routes_[receiver].generation + 1;
    routes_[receiver] = route;
}

FlowRoute Service::route(int receiver) const
{
    std::lock_guard const lock{routesMu_};
    if (receiver < 0 || receiver > kAudioReceivers)
    {
        return {};
    }
    return routes_[receiver];
}

Rate Service::primaryRate() const
{
    std::lock_guard const lock{mu_};
    return documentRate(document_);
}

bool Service::warm() const
{
    std::lock_guard const lock{mu_};
    bool const videoWarm = !document_.video || (video_ && video_->warmFrames.load() >= 10);
    bool const audioWarm = document_.audioTracks.empty() || (audio_ && audio_->warm_.load());
    return videoWarm && audioWarm;
}

void Service::resetWarm()
{
    std::lock_guard const lock{mu_};
    if (video_)
    {
        video_->warmFrames.store(0);
    }
    if (audio_)
    {
        audio_->warm_.store(false);
        audio_->resetWarm_.store(true);
    }
}

std::string Service::handoverSnapshot() const
{
    std::string out = "{\"format\":\"mxl-encoder-handover\",\"version\":1,\"document\":" + documentJson(document()) + ",\"routes\":[";
    bool first = true;
    for (int n = 0; n <= kAudioReceivers; ++n)
    {
        auto const r = route(n);
        if (!r.active && r.flowId.empty())
        {
            continue;
        }
        out += std::string(first ? "" : ",") + "{\"receiver\":" + std::to_string(n) + ",\"active\":" + (r.active ? "true" : "false") +
               ",\"domain_id\":" + str(r.domainId) + ",\"flow_id\":" + str(r.flowId) + ",\"sender_id\":" + str(r.senderId) + "}";
        first = false;
    }
    return out + "]}";
}

std::vector<StreamFlow> Service::streamFlows(Document const& document) const
{
    std::vector<StreamFlow> out;
    std::string const name = document.name.empty() ? settings_.name : document.name;
    if (document.video)
    {
        out.push_back(videoFlow(ids_, settings_.instance, name, *document.video));
    }
    for (auto const& track : document.audioTracks)
    {
        out.push_back(audioFlow(ids_, settings_.instance, name, track, documentRate(document)));
    }
    return out;
}

std::string Service::takeOverProblem(Document const& document) const
{
    for (auto const& flow : streamFlows(document))
    {
        auto const path = std::filesystem::path(settings_.config.mxlOutputDomainDir) / (flow.spec.id + ".mxl-flow") / "flow_def.json";
        std::ifstream in(path, std::ios::binary);
        if (!in)
        {
            continue;
        }
        std::string const existing((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (existing != coded::flowDefinition(flow.spec))
        {
            return "flow " + flow.spec.id + " (" + flow.spec.label + ") is defined otherwise by the running version";
        }
    }
    return {};
}

std::shared_ptr<MxlDomain> Service::inputDomain(std::string const& domainId) const
{
    if (domainId.empty())
    {
        return nullptr;
    }
    auto const& config = settings_.config;
    std::string path = domainId == config.mxlOutputDomainId ? config.mxlOutputDomainDir : resolveDomainPath(config.mxlDomainScanPath, domainId);
    if (path.empty())
    {
        return nullptr;
    }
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

std::string Service::statusJson() const
{
    std::lock_guard const lock{mu_};
    std::string out = "{\"name\":" + str(document_.name) + ",\"domain_id\":" + str(settings_.config.mxlOutputDomainId) +
                      ",\"handover\":" + (handover_ != nullptr ? str(handover_->phase()) : "null") + ",\"video\":";
    if (document_.video && video_)
    {
        auto const s = video_->snapshot();
        auto const ids = ids_.video();
        out += "{\"state\":" + str(s.state) + ",\"error\":" + str(s.error) + ",\"fps\":" + num(s.fps) + ",\"bitrate_bps\":" + num(s.bitrateBps) +
               ",\"codec\":" + str(s.codec) + ",\"codec_hw\":" + str(s.codecHw) + ",\"codec_delay_ms\":" + num(s.codecDelayMs) +
               ",\"substitute\":" + (s.substitute ? "true" : "false") + ",\"frames\":" + std::to_string(s.frames) +
               ",\"substitute_frames\":" + std::to_string(s.substituteFrames) + ",\"repeated_frames\":" + std::to_string(s.repeatedFrames) +
               ",\"idr_frames\":" + std::to_string(s.idrFrames) + ",\"source\":" + str(s.source) + ",\"flow_id\":" + str(ids.flow) +
               ",\"sender_id\":" + str(ids.sender) + ",\"input\":" + gpuinput::statusJson(s.input) + "}";
    }
    else
    {
        out += "null";
    }
    out += ",\"audio\":[";
    std::vector<AudioStatus> audio = audio_ ? audio_->snapshot() : std::vector<AudioStatus>{};
    bool first = true;
    for (auto const& track : document_.audioTracks)
    {
        AudioStatus s;
        s.id = track.id;
        for (auto const& candidate : audio)
        {
            if (candidate.id == track.id)
            {
                s = candidate;
            }
        }
        auto const ids = ids_.audio(track.id);
        out += std::string(first ? "" : ",") + "{\"id\":" + str(track.id) + ",\"state\":" + str(s.state) + ",\"error\":" + str(s.error) +
               ",\"codec\":" + str(track.codec) + ",\"bitrate_bps\":" + num(s.bitrateBps) + ",\"aus\":" + std::to_string(s.aus) +
               ",\"substitute\":" + (s.substitute ? "true" : "false") + ",\"substitute_aus\":" + std::to_string(s.substituteAus) + ",\"flow_id\":" + str(ids.flow) +
               ",\"sender_id\":" + str(ids.sender) + "}";
        first = false;
    }
    out += "]}";
    return out;
}

std::string Service::metrics() const
{
    std::ostringstream out;
    std::lock_guard const lock{mu_};
    out << "# HELP mxl_encoder_video_state Video stream state 0 stopped 2 waiting 3 no_signal 4 running 5 error\n";
    out << "# TYPE mxl_encoder_video_state gauge\n";
    if (document_.video && video_)
    {
        auto const s = video_->snapshot();
        out << "mxl_encoder_video_state " << stateGauge(s.state) << "\n";
        out << "mxl_encoder_video_fps " << s.fps << "\n";
        out << "mxl_encoder_video_bitrate_bps " << s.bitrateBps << "\n";
        out << "mxl_encoder_codec_delay_ms " << s.codecDelayMs << "\n";
        out << "mxl_encoder_video_frames_total " << s.frames << "\n";
        out << "mxl_encoder_video_substitute " << (s.substitute ? 1 : 0) << "\n";
        out << "mxl_encoder_video_substitute_frames_total " << s.substituteFrames << "\n";
        out << "mxl_encoder_video_repeated_frames_total " << s.repeatedFrames << "\n";
        out << "mxl_encoder_video_idr_total " << s.idrFrames << "\n";
        out << "mxl_encoder_video_flow_reopens_total " << s.flowReopens << "\n";
        out << "mxl_encoder_write_errors_total{stream=\"video\"} " << s.writeErrors << "\n";
        out << "mxl_encoder_video_info{codec=\"" << s.codec << "\",hw=\"" << s.codecHw << "\",codec_name=\"" << document_.video->codec << "\"} 1\n";
        auto const rate = targetFormat(*document_.video).rate;
        out << "mxl_encoder_av_delay_ms{stream=\"video\"} " << static_cast<double>(video_->delayFrames.load()) * 1000.0 * rate.den / rate.num << "\n";
        out << gpuinput::metricsText(s.input);
    }
    else
    {
        out << "mxl_encoder_video_state 0\n";
    }
    std::vector<AudioStatus> audio = audio_ ? audio_->snapshot() : std::vector<AudioStatus>{};
    for (auto const& s : audio)
    {
        auto const label = "{track=\"" + s.id + "\"}";
        out << "mxl_encoder_audio_state" << label << " " << stateGauge(s.state) << "\n";
        out << "mxl_encoder_audio_aus_total" << label << " " << s.aus << "\n";
        out << "mxl_encoder_audio_bitrate_bps" << label << " " << s.bitrateBps << "\n";
        out << "mxl_encoder_audio_substitute" << label << " " << (s.substitute ? 1 : 0) << "\n";
        out << "mxl_encoder_audio_substitute_aus_total" << label << " " << s.substituteAus << "\n";
        out << "mxl_encoder_write_errors_total{stream=\"audio:" << s.id << "\"} " << s.writeErrors << "\n";
    }
    for (auto const& track : document_.audioTracks)
    {
        out << "mxl_encoder_av_delay_ms{stream=\"audio:" << track.id << "\"} " << static_cast<double>(trackDelaySamples(document_, track)) / 48.0 << "\n";
    }
    double resident = 0;
    double cpu = 0;
    {
        std::ifstream statm("/proc/self/statm");
        double pages = 0;
        double rss = 0;
        if (statm >> pages >> rss)
        {
            resident = rss * 4096.0;
        }
        std::ifstream stat("/proc/self/stat");
        std::string line;
        std::getline(stat, line);
        auto const close = line.rfind(')');
        if (close != std::string::npos)
        {
            std::istringstream rest(line.substr(close + 2));
            std::string field;
            double utime = 0;
            double stime = 0;
            for (int i = 3; i <= 15 && rest >> field; ++i)
            {
                if (i == 14)
                {
                    utime = std::stod(field);
                }
                if (i == 15)
                {
                    stime = std::stod(field);
                }
            }
            cpu = (utime + stime) / 100.0;
        }
    }
    out << "mxl_encoder_process_resident_bytes " << resident << "\n";
    out << "mxl_encoder_process_cpu_seconds " << cpu << "\n";
    return out.str();
}
} // namespace srtgw::encoder
