// Coded egress (egress.source "coded", docs/encoded-flows-contract.md §4): the egress opens no
// encoder. Each TS stream is a coded receiver's encoded flow (written by mxl-encoder); a reader
// thread per stream puts its access units together, and this thread muxes them into MPEG-TS in
// TAI order (coded::Interleaver) and sends it over SRT like the raw egress.

#include "coded/flow.hpp"
#include "coded/interleave.hpp"
#include "coded/tsfill.hpp"
#include "media/format.hpp"
#include "media/encode.hpp"
#include "media/engine.hpp"
#include "util/logging.hpp"
#include "util/net.hpp"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <chrono>
#include <deque>
#include <map>
#include <sstream>

namespace srtgw
{
int writeEgress(void* opaque, std::uint8_t* buf, int size);
int writeEgress(void* opaque, std::uint8_t const* buf, int size);

namespace
{
using Clock = std::chrono::steady_clock;

std::int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

// A stream with no AU for this long is lost (video 40 ms, audio about 21 ms apart normally).
constexpr std::int64_t kLostMs = 500;
// A reader that opens a flow starts at its oldest retained entry (up to the domain's history):
// the AUs before this much before the open are skipped, from the next sync point on.
constexpr std::int64_t kFreshNs = 300000000;
// Nothing written for this long (every input lost): the filler keeps the TS going.
constexpr std::int64_t kFillAfterMs = 250;
// Content after a gap this long starts a new TS (rebased PCR).
constexpr std::int64_t kRebaseMs = 500;

struct StreamInput
{
    CodedStreamConfig cfg;
    int index = 0;
    std::thread thread;
    std::mutex mu;
    std::deque<coded::QueuedAu> incoming;
    coded::CodedInfo info;
    bool haveInfo = false;
    CodedStreamStatus status;
    std::int64_t lastAuMs = 0;
    bool resumed = false; // the next AU follows a (re)open
};

std::string layoutKey(coded::CodedInfo const& info)
{
    std::ostringstream out;
    out << info.kind << "/" << info.codec;
    if (info.kind == "video")
    {
        out << "/" << info.video.width << "x" << info.video.height;
    }
    else
    {
        out << "/" << info.audio.channels << "/" << info.audio.sampleRate;
    }
    return out.str();
}

// Codecs this mux can carry (the tags' names; "h265" is read as "hevc").
bool supported(coded::CodedInfo const& info)
{
    if (info.kind == "video")
    {
        return info.codec == "h264" || info.codec == "hevc";
    }
    return info.kind == "audio" && (info.codec == "aac" || info.codec == "mp2" || info.codec == "s302m");
}

CodedRate rateOf(coded::CodedInfo const& info)
{
    CodedRate rate;
    rate.video = info.kind == "video";
    rate.bitrate = rate.video ? info.video.bitrate : info.audio.bitrate;
    if (rate.video)
    {
        Rate frame;
        rate.ausPerSecond = parseRate(info.video.rate, &frame) ? frame.hz() : 50.0;
    }
    else
    {
        // 302M: one AU per video frame of the encoder (not in the tag): 50 as the worst case.
        rate.ausPerSecond = coded::audioAusPerSecond(info.codec, 50.0);
    }
    return rate;
}

// The mux's output: the TS filler watches it, then it goes to the SRT links.
struct CodedOutput
{
    EgressPipeline* pipeline = nullptr;
    coded::TsFiller* filler = nullptr;
};

int writeCoded(void* opaque, std::uint8_t const* buf, int size);

std::int64_t bitrateOf(coded::CodedInfo const& info)
{
    return info.kind == "video" ? info.video.bitrate : info.audio.bitrate;
}

bool codecParameters(coded::CodedInfo const& info, AVCodecParameters* par)
{
    if (info.kind == "video")
    {
        par->codec_type = AVMEDIA_TYPE_VIDEO;
        par->codec_id = info.codec == "hevc" ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
        par->width = info.video.width;
        par->height = info.video.height;
        par->bit_rate = info.video.bitrate;
        return info.codec == "h264" || info.codec == "hevc";
    }
    if (info.kind != "audio")
    {
        return false;
    }
    par->codec_type = AVMEDIA_TYPE_AUDIO;
    par->sample_rate = info.audio.sampleRate > 0 ? info.audio.sampleRate : 48000;
    av_channel_layout_default(&par->ch_layout, std::max(1, info.audio.channels));
    par->bit_rate = info.audio.bitrate;
    if (info.codec == "aac")
    {
        par->codec_id = AV_CODEC_ID_AAC;
        par->profile = AV_PROFILE_AAC_LOW;
        par->frame_size = 1024;
        return true;
    }
    if (info.codec == "mp2")
    {
        par->codec_id = AV_CODEC_ID_MP2;
        par->frame_size = 1152;
        return true;
    }
    if (info.codec == "s302m")
    {
        par->codec_id = AV_CODEC_ID_S302M;
        par->bits_per_raw_sample = 24;
        return true;
    }
    return false;
}

std::int64_t to90k(std::int64_t ns)
{
    return static_cast<std::int64_t>((static_cast<__int128>(ns) * 9) / 100000);
}
} // namespace

void EgressPipeline::runCoded(SrtLink& primary, SrtLink& duplicate)
{
    ffmpegOnce();
    auto const& egress = config_.egress;
    std::vector<std::unique_ptr<StreamInput>> inputs;
    for (std::size_t i = 0; i < egress.streams.size(); ++i)
    {
        auto input = std::make_unique<StreamInput>();
        input->cfg = egress.streams[i];
        input->index = static_cast<int>(i);
        input->status.receiver = input->cfg.receiver;
        input->status.pid = codedStreamPid(egress, i);
        input->status.label = input->cfg.label;
        input->status.language = input->cfg.language;
        inputs.push_back(std::move(input));
    }

    // The readers end with the channel, or when this function leaves (also by an exception).
    std::atomic<bool> quit{false};
    struct Joiner
    {
        std::vector<std::unique_ptr<StreamInput>>& inputs;
        std::atomic<bool>& quit;
        ~Joiner()
        {
            quit.store(true);
            for (auto& input : inputs)
            {
                if (input->thread.joinable())
                {
                    input->thread.join();
                }
            }
        }
    } joiner{inputs, quit};

    // One reader thread per stream, each with its own MXL instance (coded::Reader).
    for (auto& inputPtr : inputs)
    {
        StreamInput* input = inputPtr.get();
        input->thread = std::thread([this, input, &quit] {
            coded::Reader reader;
            std::string openKey;
            bool fresh = false;
            std::int64_t openTai = 0;
            auto nextOpen = Clock::time_point{};
            while (!stop_.load() && !quit.load())
            {
              try
              {
                FlowRoute const route = codedRoutes_ ? codedRoutes_(input->cfg.receiver) : FlowRoute{};
                std::string const key = route.active && !route.flowId.empty() ? route.domainId + "/" + route.flowId + "#" + std::to_string(route.generation) : "";
                if (key != openKey)
                {
                    if (reader.isOpen())
                    {
                        log::info("coded_input_close", {{"channel", config_.id}, {"stream", input->cfg.receiver}});
                    }
                    reader.close();
                    openKey = key;
                    nextOpen = {};
                    std::lock_guard const lock{input->mu};
                    input->status.flowId = route.active ? route.flowId : "";
                    input->status.state = key.empty() ? "unrouted" : "waiting";
                }
                if (key.empty())
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    continue;
                }
                if (!reader.isOpen())
                {
                    if (Clock::now() < nextOpen)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                        continue;
                    }
                    nextOpen = Clock::now() + std::chrono::milliseconds(200);
                    std::string const path = domainPaths_ ? domainPaths_(route.domainId) : std::string();
                    if (path.empty() || !reader.open(path, route.flowId))
                    {
                        continue;
                    }
                    fresh = true;
                    openTai = static_cast<std::int64_t>(taiNowNs());
                    log::info("coded_input_open", {{"channel", config_.id}, {"stream", input->cfg.receiver}, {"flow", route.flowId}, {"codec", reader.info().codec},
                                                      {"tag", reader.info().raw}});
                    std::lock_guard const lock{input->mu};
                    input->info = reader.info();
                    input->haveInfo = !reader.info().kind.empty();
                    input->status.codec = reader.info().codec;
                    input->status.bitrate = bitrateOf(reader.info());
                    if (input->cfg.language.empty())
                    {
                        input->status.language = reader.info().kind == "audio" ? reader.info().audio.language : "";
                    }
                    if (input->cfg.label.empty())
                    {
                        input->status.label = reader.info().kind == "audio" ? reader.info().audio.label : reader.label();
                    }
                    ++input->status.reopens;
                    input->resumed = true;
                }
                coded::AccessUnit au;
                auto const status = reader.read(100000000, au);
                {
                    std::lock_guard const lock{input->mu};
                    input->status.overruns = reader.counters().overruns;
                    input->status.gaps = reader.counters().sequenceGaps;
                }
                if (status == coded::Reader::Status::Gone)
                {
                    log::info("coded_input_gone", {{"channel", config_.id}, {"stream", input->cfg.receiver}, {"flow", route.flowId}});
                    reader.close();
                    nextOpen = {};
                    continue;
                }
                if (status != coded::Reader::Status::Au)
                {
                    continue;
                }
                if (fresh)
                {
                    // Skip the flow's history: start at a sync point of now.
                    if (!au.header.sync() || static_cast<std::int64_t>(au.dtsNs) + kFreshNs < openTai)
                    {
                        std::lock_guard const lock{input->mu};
                        ++input->status.dropped;
                        continue;
                    }
                    fresh = false;
                }
                coded::QueuedAu queued;
                queued.stream = input->index;
                queued.ptsNs = au.header.ptsNs;
                queued.dtsNs = static_cast<std::int64_t>(au.dtsNs);
                queued.flags = au.header.flags;
                queued.arrivalMs = nowMs();
                queued.data = std::move(au.data);
                std::lock_guard const lock{input->mu};
                input->incoming.push_back(std::move(queued));
                input->lastAuMs = nowMs();
              }
              catch (std::exception const& ex)
              {
                  // A bad flow (or memory) must not take the gateway down: drop it, open it again.
                  log::error("coded_input_failed", {{"channel", config_.id}, {"stream", input->cfg.receiver}, {"error", ex.what()}});
                  reader.close();
                  nextOpen = Clock::now() + std::chrono::seconds(1);
              }
            }
            reader.close();
        });
    }

    // The mux: (re)built when the streams it carries change, and after every input was lost
    // (so that its CBR PCR, which counts the bytes written, starts again from the AUs' time).
    AVFormatContext* mux = nullptr;
    AVIOContext* avio = nullptr;
    coded::TsFiller filler(egress.pmtPid, egress.pcrMs);
    CodedOutput output{this, &filler};
    std::string muxLayout;
    std::vector<std::string> muxKeys(inputs.size()); // the layout of each stream in the mux
    std::int64_t muxBits = 0;                         // bitrates of the streams in the mux
    std::int64_t muxrate = 0;
    std::vector<int> muxStream(inputs.size(), -1); // input -> AVStream index
    std::vector<std::int64_t> lastDts(inputs.size(), INT64_MIN);
    std::vector<bool> up(inputs.size(), false);
    coded::Interleaver interleaver(static_cast<int>(inputs.size()));
    // TAI ns of 90 kHz zero: the channel's start, minus a margin for DTS before PTS.
    std::int64_t const baseNs = static_cast<std::int64_t>(taiNowNs()) - 2000000000LL;
    auto const started = Clock::now();
    std::string pendingLayout;
    auto pendingSince = Clock::now();
    auto nextOpenAttempt = Clock::time_point{};
    bool openFailing = false;
    std::int64_t lastWriteMs = 0;
    bool filling = false;
    std::uint64_t videoFrames = 0;
    std::uint64_t fillBytes = 0;

    auto closeMux = [&] {
        if (mux != nullptr)
        {
            if (mux->pb != nullptr)
            {
                av_write_trailer(mux);
            }
            avformat_free_context(mux);
            mux = nullptr;
        }
        if (avio != nullptr)
        {
            av_freep(&avio->buffer);
            avio_context_free(&avio);
        }
        std::fill(muxStream.begin(), muxStream.end(), -1);
        std::fill(muxKeys.begin(), muxKeys.end(), std::string());
    };

    // `discontinuity`: every PID starts with the discontinuity indicator (a TS that follows another).
    auto openMux = [&](std::vector<coded::CodedInfo> const& infos, std::vector<bool> const& known, bool discontinuity) {
        closeMux();
        if (avformat_alloc_output_context2(&mux, nullptr, "mpegts", nullptr) < 0 || mux == nullptr)
        {
            return false;
        }
        std::vector<CodedRate> rates;
        muxBits = 0;
        for (std::size_t i = 0; i < inputs.size(); ++i)
        {
            if (!known[i] || !supported(infos[i]))
            {
                continue;
            }
            auto* stream = avformat_new_stream(mux, nullptr);
            if (stream == nullptr || !codecParameters(infos[i], stream->codecpar))
            {
                closeMux();
                return false;
            }
            stream->time_base = AVRational{1, 90000};
            stream->id = codedStreamPid(egress, i);
            std::string language = inputs[i]->cfg.language;
            if (language.empty() && infos[i].kind == "audio")
            {
                language = infos[i].audio.language;
            }
            if (!language.empty() && infos[i].kind == "audio")
            {
                av_dict_set(&stream->metadata, "language", language.c_str(), 0);
            }
            std::string label = inputs[i]->cfg.label.empty() && infos[i].kind == "audio" ? infos[i].audio.label : inputs[i]->cfg.label;
            if (!label.empty())
            {
                av_dict_set(&stream->metadata, "title", label.c_str(), 0);
            }
            muxStream[i] = stream->index;
            muxKeys[i] = layoutKey(infos[i]);
            rates.push_back(rateOf(infos[i]));
            muxBits += bitrateOf(infos[i]);
        }
        int const avioSize = 1316;
        auto* buffer = static_cast<std::uint8_t*>(av_malloc(static_cast<std::size_t>(avioSize)));
        avio = avio_alloc_context(buffer, avioSize, 1, &output, nullptr, writeCoded, nullptr);
        mux->pb = avio;
        mux->flags |= AVFMT_FLAG_CUSTOM_IO | AVFMT_FLAG_FLUSH_PACKETS;
        av_dict_set(&mux->metadata, "service_name", egress.serviceName.c_str(), 0);
        av_dict_set(&mux->metadata, "service_provider", egress.provider.c_str(), 0);
        AVDictionary* opts = nullptr;
        av_dict_set(&opts, "mpegts_service_id", std::to_string(egress.programNumber).c_str(), 0);
        av_dict_set(&opts, "pcr_period", std::to_string(egress.pcrMs).c_str(), 0);
        av_dict_set(&opts, "mpegts_pmt_start_pid", std::to_string(egress.pmtPid).c_str(), 0);
        av_dict_set(&opts, "mpegts_start_pid", std::to_string(egress.videoPid).c_str(), 0);
        av_dict_set(&opts, "mpegts_flags", discontinuity ? "resend_headers+initial_discontinuity" : "resend_headers", 0);
        muxrate = egress.mux == "cbr" ? codedMuxrate(rates, egress.pcrMs) : 0;
        if (muxrate > 0)
        {
            av_dict_set(&opts, "muxrate", std::to_string(muxrate).c_str(), 0);
        }
        int const written = avformat_write_header(mux, &opts);
        av_dict_free(&opts);
        if (written < 0)
        {
            if (!openFailing)
            {
                log::error("coded_mux_failed", {{"channel", config_.id}, {"error", ffError(written)}});
            }
            closeMux();
            return false;
        }
        std::fill(lastDts.begin(), lastDts.end(), INT64_MIN);
        log::info("coded_mux_open", {{"channel", config_.id}, {"layout", muxLayout}, {"muxrate", muxrate > 0 ? std::to_string(muxrate) : "vbr"},
                                       {"streams", std::to_string(rates.size())}, {"discontinuity", discontinuity ? "true" : "false"}});
        return true;
    };

    AVPacket* packet = av_packet_alloc();
    while (!stop_.load())
    {
      try
      {
        std::int64_t const now = nowMs();
        // Take what the readers have, see which streams are up.
        std::vector<coded::CodedInfo> infos(inputs.size());
        std::vector<bool> known(inputs.size(), false);
        bool anyRoutedUnknown = false;
        for (std::size_t i = 0; i < inputs.size(); ++i)
        {
            auto& input = *inputs[i];
            std::deque<coded::QueuedAu> taken;
            bool isUp = false;
            {
                std::lock_guard const lock{input.mu};
                taken.swap(input.incoming);
                infos[i] = input.info;
                known[i] = input.haveInfo && supported(input.info);
                isUp = input.lastAuMs != 0 && now - input.lastAuMs < kLostMs && input.status.state != "unrouted";
                anyRoutedUnknown = anyRoutedUnknown || (input.status.state != "unrouted" && !input.haveInfo);
                if (isUp)
                {
                    input.status.state = "up";
                }
                else if (input.status.state == "up")
                {
                    input.status.state = "lost";
                }
            }
            if (isUp != up[i])
            {
                if (isUp)
                {
                    log::info("coded_input_back", {{"channel", config_.id}, {"stream", input.cfg.receiver}});
                }
                else
                {
                    log::warn("coded_input_lost", {{"channel", config_.id}, {"stream", input.cfg.receiver}});
                }
                up[i] = isUp;
                interleaver.setActive(static_cast<int>(i), isUp);
            }
            for (auto& au : taken)
            {
                interleaver.push(std::move(au));
            }
        }
        // The layout: codecs and rasters of the streams the mux can carry. A higher total
        // bitrate needs a higher muxrate; a lower one keeps it (more null packets), so the TS
        // does not start again for it.
        std::string layout;
        std::int64_t bits = 0;
        for (std::size_t i = 0; i < inputs.size(); ++i)
        {
            layout += (known[i] ? layoutKey(infos[i]) : "-") + ";";
            bits += known[i] ? bitrateOf(infos[i]) : 0;
        }
        bool const anyKnown = std::any_of(known.begin(), known.end(), [](bool k) { return k; });
        bool const allKnown = std::all_of(known.begin(), known.end(), [](bool k) { return k; });
        if (layout != pendingLayout)
        {
            pendingLayout = layout;
            pendingSince = Clock::now();
        }
        // The first TS waits up to 3 s for every stream (activations come one by one); a later
        // change of the streams must hold for 1 s before the TS starts again.
        bool const settled = mux == nullptr ? (allKnown || Clock::now() - started > std::chrono::seconds(3)) && !anyRoutedUnknown
                                            : Clock::now() - pendingSince > std::chrono::seconds(1);
        bool const wantOpen = anyKnown && (settled || (mux == nullptr && Clock::now() - started > std::chrono::seconds(6))) &&
                              (mux == nullptr || layout != muxLayout || (muxrate > 0 && bits > muxBits));
        if (wantOpen && Clock::now() >= nextOpenAttempt)
        {
            if (mux != nullptr)
            {
                log::info("coded_mux_rebuild", {{"channel", config_.id}, {"from", muxLayout}, {"to", layout}, {"bits", std::to_string(bits)}});
            }
            bool const hadMux = mux != nullptr || lastWriteMs != 0;
            muxLayout = layout;
            if (openMux(infos, known, hadMux))
            {
                openFailing = false;
                filling = false;
                lastWriteMs = now;
            }
            else
            {
                // Once a second, logged once until it works.
                openFailing = true;
                nextOpenAttempt = Clock::now() + std::chrono::seconds(1);
            }
        }
        // Write what is due.
        while (auto next = interleaver.pop(now))
        {
            std::size_t const i = static_cast<std::size_t>(next->stream);
            auto& input = *inputs[i];
            int streamIndex = mux != nullptr ? muxStream[i] : -1;
            // A stream re-routed to a flow of another layout waits for the rebuild.
            if (streamIndex >= 0 && (!known[i] || layoutKey(infos[i]) != muxKeys[i]))
            {
                streamIndex = -1;
            }
            bool const sync = (next->flags & coded::kFlagSync) != 0;
            bool const needRebase = streamIndex >= 0 && (filling || (lastWriteMs != 0 && now - lastWriteMs > kRebaseMs));
            if (needRebase && !sync)
            {
                streamIndex = -1; // the new TS starts at a sync point
            }
            else if (needRebase)
            {
                // Content again after every input was lost: a new TS (PCR from this AU's time,
                // discontinuity indicators), so the muxer does not send the outage's null
                // packets at once.
                log::info("coded_mux_rebase", {{"channel", config_.id}, {"gap_ms", std::to_string(now - lastWriteMs)}, {"fill_bytes", std::to_string(fillBytes)}});
                if (!openMux(infos, known, true))
                {
                    openFailing = true;
                    nextOpenAttempt = Clock::now() + std::chrono::seconds(1);
                    streamIndex = -1;
                }
                else
                {
                    streamIndex = muxStream[i];
                }
                filling = false;
            }
            std::int64_t const dts = to90k(next->dtsNs - baseNs);
            std::int64_t const pts = std::max(dts, to90k(next->ptsNs - baseNs));
            if (streamIndex < 0 || dts <= lastDts[i] || (lastDts[i] == INT64_MIN && !sync))
            {
                // Not in the TS (yet), late, or before the stream's first sync point.
                std::lock_guard const lock{input.mu};
                ++input.status.dropped;
                continue;
            }
            lastDts[i] = dts;
            packet->data = next->data.data();
            packet->size = static_cast<int>(next->data.size());
            packet->stream_index = streamIndex;
            packet->pts = pts;
            packet->dts = dts;
            packet->flags = sync ? AV_PKT_FLAG_KEY : 0;
            av_packet_rescale_ts(packet, AVRational{1, 90000}, mux->streams[streamIndex]->time_base);
            if (av_write_frame(mux, packet) >= 0)
            {
                lastWriteMs = now;
                std::lock_guard const lock{input.mu};
                ++input.status.aus;
                videoFrames += input.info.kind == "video" ? 1 : 0;
            }
            packet->data = nullptr;
            packet->size = 0;
            if (mux->pb != nullptr)
            {
                avio_flush(mux->pb);
            }
        }
        // Nothing to write (every input lost): PAT/PMT/SDT, PCR and null packets at the muxrate, at
        // wall-clock pace.
        bool const anyUp = std::any_of(up.begin(), up.end(), [](bool u) { return u; });
        // (Not "every input lost": that takes kLostMs to tell, and the TS would stop meanwhile.)
        if (mux != nullptr && lastWriteMs != 0 && now - lastWriteMs > kFillAfterMs)
        {
            std::int64_t const monoNs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
            if (!filling)
            {
                filling = true;
                filler.begin(monoNs);
                log::info("coded_fill_start", {{"channel", config_.id}, {"muxrate", std::to_string(muxrate)}});
            }
            auto const bytes = filler.due(monoNs, muxrate);
            for (std::size_t at = 0; at < bytes.size(); at += 1316)
            {
                int const n = static_cast<int>(std::min<std::size_t>(1316, bytes.size() - at));
                writeEgress(this, bytes.data() + at, n);
            }
            fillBytes += bytes.size();
        }
        // Status.
        PipelineStatus status;
        status.state = anyUp ? "running" : "waiting";
        status.encoder = "coded";
        status.srt = primary.stats();
        status.peer = status.srt.peer;
        status.connectFailure = primary.failures();
        status.targetFormat = config_.target.label();
        status.frames = videoFrames;
        status.failover = config_.backup.enabled && duplicate.connected();
        status.codedMuxrate = muxrate;
        status.codedFillBytes = fillBytes;
        for (std::size_t i = 0; i < inputs.size(); ++i)
        {
            std::lock_guard const lock{inputs[i]->mu};
            auto item = inputs[i]->status;
            item.inMux = muxStream[i] >= 0;
            status.coded.push_back(item);
            TrackStatus track;
            track.pid = item.pid;
            track.codec = item.codec;
            track.language = item.language;
            track.missing = item.state != "up";
            status.tracks.push_back(track);
        }
        {
            std::lock_guard const lock{statusMu_};
            status_ = status;
        }
      }
      catch (std::exception const& ex)
      {
          log::error("coded_mux_error", {{"channel", config_.id}, {"error", ex.what()}});
          closeMux();
          std::this_thread::sleep_for(std::chrono::seconds(1));
      }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    av_packet_free(&packet);
    closeMux();
}

namespace
{
int writeCoded(void* opaque, std::uint8_t const* buf, int size)
{
    auto* output = static_cast<CodedOutput*>(opaque);
    if (output->filler != nullptr && size > 0)
    {
        std::int64_t const monoNs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
        output->filler->observe(buf, static_cast<std::size_t>(size), monoNs);
    }
    return writeEgress(output->pipeline, buf, size);
}
} // namespace
} // namespace srtgw
