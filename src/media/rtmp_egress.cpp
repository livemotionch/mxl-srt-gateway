// RTMP egress (Livemotion, SPECIFICATION.md §6.6): an egress channel with `rtmp.url` publishes its
// coded receivers' encoded flows to an RTMP or RTMPS server (a CDN's ingest, YouTube, Twitch, a
// restreamer) instead of sending MPEG-TS over SRT. Like the coded egress it encodes nothing: the
// video (H.264 or HEVC, the latter as enhanced RTMP) and one AAC track are muxed into FLV by
// FFmpeg's muxer, which also speaks RTMP(S). FLV carries one audio track: the first AAC stream of
// egress.streams; other streams stay out (status coded[].in_mux false).
//
// A connection starts at a video sync point (the parameter sets of that IDR become the decoder
// configuration record), with timestamps from 0. A failed connect or a lost connection is retried
// (1 s, doubling to 10 s); every connection starts from a sync point and 0 again. The stream key is
// never logged or shown: status and logs name the server (rtmpServerLabel) only.
//
// rtmp.mode listener (§6.7): a thread listens on rtmp.local_port for a player that plays the stream
// key (FFmpeg's RTMP server, patched to refuse other stream names) and hands its connection over;
// the stream then starts at the next sync point. One player at a time: while one plays, the port
// does not listen; when it leaves, the thread listens again.

#include "coded/flv.hpp"
#include "media/coded_inputs.hpp"
#include "media/encode.hpp"
#include "media/engine.hpp"
#include "util/logging.hpp"

#include <mutex>
#include <thread>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>

namespace srtgw
{
namespace
{
using Clock = std::chrono::steady_clock;

// A stream with no AU for this long is lost.
constexpr std::int64_t kLostMs = 500;
// A stream whose AUs stop this long continues at its next sync point.
constexpr std::int64_t kGapMs = 500;
// Connect (TCP, TLS, RTMP handshake, publish) and each write may take this long.
constexpr std::int64_t kConnectTimeoutMs = 10000;
constexpr std::int64_t kWriteTimeoutMs = 5000;
// Closing (FCUnpublish, deleteStream) gets this long, also when the channel stops.
constexpr std::int64_t kCloseTimeoutMs = 2000;
// A listener waits this long (s) for a player, then listens again; the handshake gets 10 s more.
constexpr int kListenTimeoutS = 30;

std::string isoNow()
{
    std::time_t const t = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

bool flvVideo(coded::CodedInfo const& info)
{
    return info.kind == "video" && (info.codec == "h264" || info.codec == "hevc" || info.codec == "h265");
}

bool flvAudio(coded::CodedInfo const& info)
{
    return info.kind == "audio" && info.codec == "aac";
}

std::string videoKey(coded::CodedInfo const& info)
{
    return info.codec + " " + std::to_string(info.video.width) + "x" + std::to_string(info.video.height);
}

std::string audioKey(coded::CodedInfo const& info)
{
    return info.codec + " " + std::to_string(info.audio.channels) + "ch " + std::to_string(info.audio.sampleRate);
}

// Ends blocking RTMP I/O: on its deadline, or when the channel stops (except while closing, which
// has its own deadline so the server hears the unpublish).
struct Interrupt
{
    std::atomic<bool> const* stop = nullptr;
    std::atomic<std::int64_t> deadlineMs{0};
    // The listener thread's (it waits for a player while the mux thread is not connected).
    std::atomic<std::int64_t> acceptDeadlineMs{0};
    std::atomic<bool> closing{false};
};

int interrupted(void* opaque)
{
    auto const* i = static_cast<Interrupt const*>(opaque);
    std::int64_t const now = codedNowMs();
    std::int64_t const deadline = i->deadlineMs.load();
    std::int64_t const acceptDeadline = i->acceptDeadlineMs.load();
    if ((deadline != 0 && now > deadline) || (acceptDeadline != 0 && now > acceptDeadline))
    {
        return 1;
    }
    return i->stop->load() && !i->closing.load() ? 1 : 0;
}

void setExtradata(AVCodecParameters* par, std::vector<std::uint8_t> const& bytes)
{
    par->extradata = static_cast<std::uint8_t*>(av_mallocz(bytes.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if (par->extradata != nullptr)
    {
        std::memcpy(par->extradata, bytes.data(), bytes.size());
        par->extradata_size = static_cast<int>(bytes.size());
    }
}
} // namespace

void EgressPipeline::runRtmp()
{
    ffmpegOnce();
    auto const& egress = config_.egress;
    std::string const server = rtmpServerLabel(config_.rtmp);
    std::string const publishUrl = rtmpPublishUrl(config_.rtmp);
    CodedInputs inputs(config_.id, egress, stop_, codedRoutes_, domainPaths_);
    std::size_t const n = inputs.size();
    coded::Interleaver interleaver(static_cast<int>(n));
    std::vector<bool> up(n, false);
    std::vector<std::int64_t> lastDts(n, INT64_MIN);

    Interrupt interrupt;
    interrupt.stop = &stop_;
    bool const listener = config_.rtmp.listener();
    // listener: the player the listener thread accepted (its connection), and what it refused.
    struct PlayerSlot
    {
        std::mutex mu;
        AVIOContext* pb = nullptr;
        std::uint64_t refused = 0;
        std::string lastError;
        std::string lastErrorAt;
    } player;
    std::atomic<bool> muxConnected{false};
    auto playerWaiting = [&] {
        std::lock_guard const lock{player.mu};
        return player.pb != nullptr;
    };
    std::thread listenThread;
    if (listener)
    {
        listenThread = std::thread([&] {
            AVIOInterruptCB cb{interrupted, &interrupt};
            while (!stop_.load())
            {
                if (muxConnected.load() || playerWaiting())
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    continue;
                }
                AVDictionary* opts = nullptr;
                av_dict_set(&opts, "listen", "1", 0);
                av_dict_set(&opts, "timeout", std::to_string(kListenTimeoutS).c_str(), 0);
                interrupt.acceptDeadlineMs.store(codedNowMs() + kListenTimeoutS * 1000 + kConnectTimeoutMs);
                AVIOContext* pb = nullptr;
                int const result = avio_open2(&pb, publishUrl.c_str(), AVIO_FLAG_WRITE, &cb, &opts);
                av_dict_free(&opts);
                interrupt.acceptDeadlineMs.store(0);
                if (result >= 0)
                {
                    log::info("rtmp_player_connected", {{"channel", config_.id}, {"server", server}});
                    std::lock_guard const lock{player.mu};
                    player.pb = pb;
                }
                else if (result != AVERROR(ETIMEDOUT) && !stop_.load())
                {
                    // A player with another stream name (EACCES), or a broken handshake.
                    std::string const error = ffError(result);
                    log::warn("rtmp_player_refused", {{"channel", config_.id}, {"server", server}, {"error", error}});
                    {
                        std::lock_guard const lock{player.mu};
                        ++player.refused;
                        player.lastError = "player refused: " + error;
                        player.lastErrorAt = isoNow();
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
            }
        });
    }
    AVFormatContext* mux = nullptr;
    int videoStream = -1;
    int audioStream = -1;
    // The streams the connection carries (index into inputs, -1 none) and their layouts.
    int muxVideo = -1;
    int muxAudio = -1;
    std::string muxLayout;
    std::int64_t baseNs = 0;
    bool connected = false;
    // The latest AudioSpecificConfig seen on the selected audio stream, and its header.
    std::vector<std::uint8_t> audioConfig;
    coded::AdtsHeader audioAdts;

    RtmpStatus rtmp;
    rtmp.active = true;
    rtmp.server = server;
    std::uint64_t closedBytes = 0;
    std::uint64_t windowBytes = 0;
    auto windowStart = Clock::now();
    std::uint64_t videoFrames = 0;
    int backoffMs = 1000;
    auto nextAttempt = Clock::time_point{};
    auto const started = Clock::now();
    std::string pendingLayout;
    auto pendingSince = Clock::now();
    bool connectFailing = false;

    auto bytesNow = [&]() -> std::uint64_t {
        std::int64_t const pos = mux != nullptr && mux->pb != nullptr ? avio_tell(mux->pb) : 0;
        return closedBytes + static_cast<std::uint64_t>(std::max<std::int64_t>(0, pos));
    };

    auto closeMux = [&](bool graceful) {
        if (mux == nullptr)
        {
            return;
        }
        interrupt.closing.store(true);
        interrupt.deadlineMs.store(codedNowMs() + kCloseTimeoutMs);
        if (mux->pb != nullptr)
        {
            if (graceful && connected)
            {
                av_write_trailer(mux);
            }
            closedBytes = bytesNow();
            avio_closep(&mux->pb);
        }
        avformat_free_context(mux);
        mux = nullptr;
        interrupt.deadlineMs.store(0);
        interrupt.closing.store(false);
        if (connected)
        {
            log::info("rtmp_closed", {{"channel", config_.id}, {"server", server}});
        }
        connected = false;
        muxConnected.store(false);
        videoStream = -1;
        audioStream = -1;
        std::fill(lastDts.begin(), lastDts.end(), INT64_MIN);
    };

    auto fail = [&](std::string const& what, std::string const& error) {
        ++rtmp.failures;
        rtmp.lastError = what + ": " + error;
        rtmp.lastErrorAt = isoNow();
        // A listener takes the next player at once.
        nextAttempt = Clock::now() + std::chrono::milliseconds(listener ? 0 : backoffMs);
        backoffMs = std::min(10000, backoffMs * 2);
    };

    // Connects and writes the FLV header; `firstVideo` is the video sync AU the stream starts with.
    auto connect = [&](std::vector<coded::CodedInfo> const& infos, coded::QueuedAu const* firstVideo) -> bool {
        if (avformat_alloc_output_context2(&mux, nullptr, "flv", publishUrl.c_str()) < 0 || mux == nullptr)
        {
            mux = nullptr;
            fail("connect", "FLV muxer unavailable");
            return false;
        }
        if (muxVideo >= 0 && firstVideo != nullptr)
        {
            auto const& info = infos[static_cast<std::size_t>(muxVideo)];
            auto* st = avformat_new_stream(mux, nullptr);
            st->time_base = AVRational{1, 1000};
            st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
            st->codecpar->codec_id = info.codec == "h264" ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC;
            st->codecpar->width = info.video.width;
            st->codecpar->height = info.video.height;
            st->codecpar->bit_rate = info.video.bitrate;
            Rate rate;
            if (parseRate(info.video.rate, &rate))
            {
                st->avg_frame_rate = AVRational{rate.num, rate.den};
            }
            setExtradata(st->codecpar, coded::annexBParameterSets(info.codec, firstVideo->data.data(), firstVideo->data.size()));
            videoStream = st->index;
        }
        if (muxAudio >= 0 && !audioConfig.empty())
        {
            auto const& info = infos[static_cast<std::size_t>(muxAudio)];
            auto* st = avformat_new_stream(mux, nullptr);
            st->time_base = AVRational{1, 1000};
            st->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
            st->codecpar->codec_id = AV_CODEC_ID_AAC;
            st->codecpar->profile = AV_PROFILE_AAC_LOW;
            st->codecpar->sample_rate = coded::adtsSampleRate(audioAdts.frequencyIndex);
            av_channel_layout_default(&st->codecpar->ch_layout, audioAdts.channelConfig > 0 ? audioAdts.channelConfig : std::max(1, info.audio.channels));
            st->codecpar->frame_size = 1024;
            st->codecpar->bit_rate = info.audio.bitrate;
            setExtradata(st->codecpar, audioConfig);
            audioStream = st->index;
        }
        mux->interrupt_callback = AVIOInterruptCB{interrupted, &interrupt};
        mux->flags |= AVFMT_FLAG_FLUSH_PACKETS;
        interrupt.deadlineMs.store(codedNowMs() + kConnectTimeoutMs);
        int result = 0;
        if (listener)
        {
            // The player the listener thread accepted.
            std::lock_guard const lock{player.mu};
            mux->pb = player.pb;
            player.pb = nullptr;
            result = mux->pb != nullptr ? 0 : AVERROR(ENOTCONN);
        }
        else
        {
            AVDictionary* ioOpts = nullptr;
            av_dict_set(&ioOpts, "rtmp_live", "live", 0);
            result = avio_open2(&mux->pb, publishUrl.c_str(), AVIO_FLAG_WRITE, &mux->interrupt_callback, &ioOpts);
            av_dict_free(&ioOpts);
        }
        if (result >= 0)
        {
            AVDictionary* opts = nullptr;
            av_dict_set(&opts, "flvflags", "no_duration_filesize", 0);
            result = avformat_write_header(mux, &opts);
            av_dict_free(&opts);
        }
        interrupt.deadlineMs.store(0);
        if (result < 0)
        {
            std::string const error = ffError(result);
            if (!connectFailing || rtmp.lastError != "connect: " + error)
            {
                log::warn("rtmp_connect_failed", {{"channel", config_.id}, {"server", server}, {"error", error}, {"retry_ms", std::to_string(backoffMs)}});
            }
            connectFailing = true;
            closeMux(false);
            fail("connect", error);
            return false;
        }
        connected = true;
        muxConnected.store(true);
        connectFailing = false;
        backoffMs = 1000;
        ++rtmp.connects;
        log::info("rtmp_connected", {{"channel", config_.id}, {"server", server}, {"layout", muxLayout}});
        return true;
    };

    // Writes one AU of the connection's streams; false: the connection is gone.
    auto write = [&](coded::QueuedAu const& au, int streamIndex, bool audio) -> bool {
        std::uint8_t const* data = au.data.data();
        std::size_t size = au.data.size();
        if (audio)
        {
            coded::AdtsHeader adts;
            if (!coded::parseAdts(data, size, &adts))
            {
                return true; // not an ADTS frame: skipped
            }
            data += adts.headerBytes;
            size = static_cast<std::size_t>(adts.frameBytes - adts.headerBytes);
        }
        AVPacket* packet = av_packet_alloc();
        if (packet == nullptr || av_new_packet(packet, static_cast<int>(size)) < 0)
        {
            av_packet_free(&packet);
            return true;
        }
        std::memcpy(packet->data, data, size);
        std::int64_t const dtsMs = (au.dtsNs - baseNs) / 1000000;
        packet->dts = dtsMs;
        packet->pts = std::max(dtsMs, (au.ptsNs - baseNs) / 1000000);
        packet->stream_index = streamIndex;
        packet->flags = (au.flags & coded::kFlagSync) != 0 ? AV_PKT_FLAG_KEY : 0;
        interrupt.deadlineMs.store(codedNowMs() + kWriteTimeoutMs);
        int const result = av_write_frame(mux, packet);
        interrupt.deadlineMs.store(0);
        av_packet_free(&packet);
        if (result < 0)
        {
            std::string const error = ffError(result);
            log::warn("rtmp_write_failed", {{"channel", config_.id}, {"server", server}, {"error", error}});
            closeMux(false);
            fail("connection lost", error);
            return false;
        }
        return true;
    };

    while (!stop_.load())
    {
      try
      {
        std::int64_t const now = codedNowMs();
        std::vector<coded::CodedInfo> infos(n);
        std::vector<bool> known(n, false);
        bool anyRoutedUnknown = false;
        for (std::size_t i = 0; i < n; ++i)
        {
            auto& input = inputs[i];
            std::deque<coded::QueuedAu> taken;
            bool isUp = false;
            {
                std::lock_guard const lock{input.mu};
                taken.swap(input.incoming);
                infos[i] = input.info;
                known[i] = input.haveInfo && !input.info.kind.empty();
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
                log::info(isUp ? "coded_input_back" : "coded_input_lost", {{"channel", config_.id}, {"stream", input.cfg.receiver}});
                up[i] = isUp;
                interleaver.setActive(static_cast<int>(i), isUp);
            }
            for (auto& au : taken)
            {
                interleaver.push(std::move(au));
            }
        }

        // What FLV carries: the first video stream and the first AAC stream.
        int wantVideo = -1;
        int wantAudio = -1;
        for (std::size_t i = 0; i < n; ++i)
        {
            if (wantVideo < 0 && known[i] && flvVideo(infos[i]))
            {
                wantVideo = static_cast<int>(i);
            }
            if (wantAudio < 0 && known[i] && flvAudio(infos[i]))
            {
                wantAudio = static_cast<int>(i);
            }
        }
        std::string const layout = (wantVideo >= 0 ? videoKey(infos[static_cast<std::size_t>(wantVideo)]) : "-") + ";" +
                                   (wantAudio >= 0 ? audioKey(infos[static_cast<std::size_t>(wantAudio)]) : "-");
        if (layout != pendingLayout)
        {
            pendingLayout = layout;
            pendingSince = Clock::now();
        }
        bool const allKnown = std::all_of(known.begin(), known.end(), [](bool k) { return k; });
        // The first connection waits up to 3 s for every stream (activations come one by one); a
        // change of the streams must hold for 1 s before the connection starts again with it.
        bool const settled = !connected ? ((allKnown || Clock::now() - started > std::chrono::seconds(3)) && !anyRoutedUnknown) ||
                                              Clock::now() - started > std::chrono::seconds(6)
                                        : Clock::now() - pendingSince > std::chrono::seconds(1);
        if (connected && settled && layout != muxLayout)
        {
            log::info("rtmp_restart", {{"channel", config_.id}, {"from", muxLayout}, {"to", layout}});
            closeMux(true);
            nextAttempt = {};
        }
        if (!connected)
        {
            muxVideo = wantVideo;
            muxAudio = wantAudio;
            muxLayout = layout;
        }
        bool const armed = !connected && settled && (wantVideo >= 0 || wantAudio >= 0) && (!listener || playerWaiting());

        while (auto next = interleaver.pop(now))
        {
            std::size_t const i = static_cast<std::size_t>(next->stream);
            auto& input = inputs[i];
            bool const isVideo = static_cast<int>(i) == muxVideo;
            bool const isAudio = static_cast<int>(i) == muxAudio;
            bool const sync = (next->flags & coded::kFlagSync) != 0;
            if (isAudio)
            {
                coded::AdtsHeader adts;
                if (coded::parseAdts(next->data.data(), next->data.size(), &adts))
                {
                    audioAdts = adts;
                    audioConfig = coded::audioSpecificConfig(adts);
                }
            }
            bool written = false;
            if (!connected && armed && mux == nullptr && Clock::now() >= nextAttempt && ((isVideo && sync) || (muxVideo < 0 && isAudio)))
            {
                // A connection starts here: at a video IDR (or the audio, without video).
                if ((muxAudio < 0 || !audioConfig.empty()) && connect(infos, isVideo ? &*next : nullptr))
                {
                    baseNs = next->dtsNs;
                }
            }
            if (connected && (isVideo || isAudio))
            {
                int const streamIndex = isVideo ? videoStream : audioStream;
                std::int64_t const dts = next->dtsNs;
                bool const gap = lastDts[i] != INT64_MIN && dts - lastDts[i] > kGapMs * 1000000;
                bool const needSync = isVideo && (lastDts[i] == INT64_MIN || gap);
                if (streamIndex >= 0 && dts >= baseNs && dts > lastDts[i] && (!needSync || sync))
                {
                    if (!write(*next, streamIndex, isAudio))
                    {
                        continue;
                    }
                    lastDts[i] = dts;
                    written = true;
                    videoFrames += isVideo ? 1 : 0;
                }
            }
            std::lock_guard const lock{input.mu};
            if (written)
            {
                ++input.status.aus;
            }
            else
            {
                ++input.status.dropped;
            }
        }

        // Status.
        auto const elapsed = Clock::now() - windowStart;
        if (elapsed >= std::chrono::seconds(1))
        {
            std::uint64_t const bytes = bytesNow();
            double const seconds = std::chrono::duration<double>(elapsed).count();
            rtmp.bitrateBps = static_cast<std::int64_t>(static_cast<double>(bytes - windowBytes) * 8.0 / seconds);
            windowBytes = bytes;
            windowStart = Clock::now();
        }
        if (listener)
        {
            std::lock_guard const lock{player.mu};
            if (player.refused != 0)
            {
                rtmp.failures += player.refused;
                rtmp.lastError = player.lastError;
                rtmp.lastErrorAt = player.lastErrorAt;
                player.refused = 0;
            }
        }
        rtmp.connected = connected;
        rtmp.bytes = bytesNow();
        rtmp.video = connected && muxVideo >= 0 ? videoKey(infos[static_cast<std::size_t>(muxVideo)]) : "";
        rtmp.audio = connected && muxAudio >= 0 && audioStream >= 0 ? audioKey(infos[static_cast<std::size_t>(muxAudio)]) : "";
        if (!connected)
        {
            rtmp.bitrateBps = 0;
        }
        bool const anyUp = std::any_of(up.begin(), up.end(), [](bool u) { return u; });
        PipelineStatus status;
        status.state = connected ? (anyUp ? "running" : "waiting") : (wantVideo >= 0 || wantAudio >= 0 ? "connecting" : "waiting");
        status.error = connected ? "" : rtmp.lastError;
        status.encoder = "coded";
        status.peer = server;
        // The SRT fields an RTMP egress fills (metrics: connected, bitrate).
        status.srt.connected = connected;
        status.srt.bitrateBps = static_cast<double>(rtmp.bitrateBps);
        status.srt.peer = server;
        status.connectFailure.total = rtmp.failures;
        status.connectFailure.reason = rtmp.lastError;
        status.connectFailure.at = rtmp.lastErrorAt;
        status.targetFormat = config_.target.label();
        status.frames = videoFrames;
        status.rtmp = rtmp;
        for (std::size_t i = 0; i < n; ++i)
        {
            std::lock_guard const lock{inputs[i].mu};
            auto item = inputs[i].status;
            item.inMux = connected && (static_cast<int>(i) == muxVideo || (static_cast<int>(i) == muxAudio && audioStream >= 0));
            status.coded.push_back(item);
            TrackStatus track;
            track.pid = 0;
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
          log::error("rtmp_error", {{"channel", config_.id}, {"error", ex.what()}});
          closeMux(false);
          std::this_thread::sleep_for(std::chrono::seconds(1));
      }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    closeMux(true);
    if (listenThread.joinable())
    {
        listenThread.join();
    }
    std::lock_guard const lock{player.mu};
    if (player.pb != nullptr)
    {
        avio_closep(&player.pb);
    }
}
} // namespace srtgw
