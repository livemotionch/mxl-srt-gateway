#pragma once

#include "config/config.hpp"
#include "media/gpu_flow.hpp"
#include "media/format.hpp"
#include "mxl/domain.hpp"
#include "ops/metrics.hpp"
#include "srt/fanout.hpp"
#include "srt/socket.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace srtgw
{
struct TrackStatus
{
    int pid = 0;
    std::string codec;
    std::string layout;
    std::string language;
    bool missing = false;
};

// Coded egress: one TS stream's input (a coded receiver's encoded flow).
struct CodedStreamStatus
{
    std::string receiver;
    std::string state = "unrouted"; // unrouted | waiting | up | lost
    std::string flowId;
    std::string codec;
    std::string language;
    std::string label;
    int pid = 0;
    std::int64_t bitrate = 0;
    bool inMux = false;
    std::uint64_t aus = 0;     // written into the TS
    std::uint64_t dropped = 0; // not written: before a sync point, late, not in the TS
    std::uint64_t reopens = 0;
    std::uint64_t overruns = 0;
    std::uint64_t gaps = 0;
};

// RTMP egress (ChannelConfig::rtmp): the connection to the server.
struct RtmpStatus
{
    bool active = false;    // the channel is an RTMP egress
    bool connected = false; // published: the header went out and packets are being written
    std::string server;     // rtmpServerLabel: never the stream key
    std::uint64_t connects = 0;
    std::uint64_t failures = 0; // failed connects and lost connections
    std::string lastError;
    std::string lastErrorAt; // ISO 8601 UTC
    std::uint64_t bytes = 0;  // written to the server, all connections
    std::int64_t bitrateBps = 0;
    std::string video; // "h264 1920x1080" or "" (no video in the FLV)
    std::string audio; // "aac 2ch 48000" or ""
};

struct PipelineStatus
{
    std::string state = "idle";
    std::string error;
    std::string peer;
    SrtStats srt;
    std::string sourceFormat;
    std::string targetFormat;
    std::string decoder;
    std::string encoder;
    std::uint64_t frames = 0;
    std::uint64_t repeats = 0;
    std::uint64_t drops = 0;
    // Egress: readers opened again because their MXL flow was re-created, or its head stalled.
    std::uint64_t flowReopensRecreated = 0;
    std::uint64_t flowReopensStalled = 0;
    // Egress: output frames that repeated the last good source frame (its grain missing, invalid
    // or late), frames sent as the slate while routed (no good grain for longer than hold_ms, or
    // none yet), and grains whose audio the open flow did not have in time (sent as silence).
    std::uint64_t repeatedFrames = 0;
    std::uint64_t slateFrames = 0;
    std::uint64_t audioSilentGrains = 0;
    // Ingest: re-anchors of the video mapping (a step of its PTS offset) and of the audio
    // (a step against the video, or a hold beyond av_resync_ms), and the last one's size (ms,
    // + later, - earlier).
    std::uint64_t avResyncsVideo = 0;
    std::uint64_t avResyncsAudio = 0;
    double avResyncJumpVideoMs = 0;
    double avResyncJumpAudioMs = 0;
    double driftPpm = 0;
    double fifoMs = 0;
    std::uint64_t decodeErrors = 0;
    double decodeFps = 0;
    // Video codec delay (ms), smoothed: ingest from a packet's arrival to its picture, egress from a
    // frame into the encoder to its packet.
    double codecDelayMs = 0;
    double encodeFps = 0;
    bool failover = false;
    std::string timecode;
    std::vector<double> meters;
    std::vector<TrackStatus> tracks;
    std::vector<std::string> alarms;
    std::vector<std::uint8_t> jpeg;
    std::uint64_t encodeLatencyCount = 0;
    double encodeLatencySum = 0;
    std::vector<std::uint64_t> latencyBuckets = std::vector<std::uint64_t>(8, 0);
    std::string request;
    // The main link's failed connect attempts (caller and rendezvous).
    ConnectFailure connectFailure;
    // Egress source "coded": its streams in TS order, the CBR muxrate (0: VBR or no TS yet) and
    // the bytes the filler sent while every input was lost.
    std::vector<CodedStreamStatus> coded;
    std::int64_t codedMuxrate = 0;
    std::uint64_t codedFillBytes = 0;
    RtmpStatus rtmp;
    // Ingest: the video flow's GPU copy (GPU_FLOWS).
    bool hasGpuFlow = false;
    GpuFlowStatus gpuFlow;
    // Egress listener: its callers (srt.max_callers; with 1 the one peer, when connected), the
    // limit, and the callers accepted, turned away while full, and dropped (SrtFanout).
    bool hasCallers = false;
    int maxCallers = 1;
    std::vector<SrtCallerStatus> callers;
    FanoutCounters callerCounters;
};

struct FlowRoute
{
    bool active = false;
    std::string domainId;
    std::string flowId;
    bool mirror = false;
    // mxl-encoder: the sender of the IS-05 activation (restored with a handover).
    std::string senderId;
    // Counts activations: a new one opens the flow again even with the same flow id.
    std::uint64_t generation = 0;
};

class IngestPipeline
{
public:
    IngestPipeline(ChannelConfig config, std::shared_ptr<MxlDomain> domain, std::string videoFlow, std::vector<std::string> audioFlows, std::string decoder,
        GpuFlowSettings gpuFlows = {});
    ~IngestPipeline();
    void start();
    void stop();
    // Tells the threads to end without waiting for them (stop() then joins): a shutdown asks
    // every channel first, so they end in parallel.
    void requestStop();
    [[nodiscard]] PipelineStatus status() const;
    // A/V sync contract v1: stamp the video / audio this much later (ms, 0-1000), live. The video
    // moves in whole frames (rounded up, the excess to the audio; planAvDelay).
    void setAvDelay(double videoDelayMs, double audioDelayMs);
    // The delays asked for (ms) and what is applied.
    [[nodiscard]] AvDelayPlan avDelay(double* videoDelayMs = nullptr, double* audioDelayMs = nullptr) const;

private:
    void runIo();
    void runClock();
    void runLink(bool backup);
    // rtmp set (Livemotion): the RTMP connection instead of the SRT links (one, no backup).
    void runRtmpLink();
    void publish(PipelineStatus const& status);
    friend int readActive(void* opaque, std::uint8_t* buf, int bufSize);

    ChannelConfig config_;
    std::shared_ptr<MxlDomain> domain_;
    std::string videoFlow_;
    std::vector<std::string> audioFlows_;
    std::string decoderPref_;
    GpuFlowSettings gpuFlows_;
    // GPU_FLOWS=auto and libmxl-gpu with CUDA: NVDEC pictures stay on the GPU for the GPU copy.
    bool gpuFlowsOn_ = false;
    std::string gpuFlowsOff_;
    // The GPU copy failed: the decode thread downloads its pictures again (as with GPU_FLOWS=off).
    std::atomic<bool> gpuFlowsFailed_{false};
    std::atomic<bool> stop_{false};
    mutable std::mutex statusMu_;
    PipelineStatus status_;
    std::mutex mediaMu_;
    struct Shared;
    std::unique_ptr<Shared> shared_;
    mutable std::mutex avMu_;
    double avVideoMs_ = 0;
    double avAudioMs_ = 0;
    AvDelayPlan avPlan_;
    // The plan's frames and samples, read by the clock and IO threads each grain or frame.
    std::atomic<std::int64_t> avVideoFrames_{0};
    std::atomic<std::int64_t> avAudioSamples_{0};
    std::thread io_;
    std::thread clock_;
    std::thread mainLink_;
    std::thread backupLink_;
};

class EgressPipeline
{
public:
    using DomainFn = std::function<std::shared_ptr<MxlDomain>(std::string const& domainId, bool* mirror)>;
    using RouteFn = std::function<FlowRoute(bool video)>;
    // Coded egress: the activation of a coded receiver ("video", "audio-<n>"), and the directory
    // of an MXL domain by id (empty when unknown).
    using CodedRouteFn = std::function<FlowRoute(std::string const& receiver)>;
    using DomainPathFn = std::function<std::string(std::string const& domainId)>;

    EgressPipeline(ChannelConfig config, std::string encoder, DomainFn domains, RouteFn routes, CodedRouteFn codedRoutes = {}, DomainPathFn domainPaths = {});
    ~EgressPipeline();
    void start();
    void stop();
    // Tells the threads to end without waiting for them (stop() then joins): a shutdown asks
    // every channel first, so they end in parallel.
    void requestStop();
    [[nodiscard]] PipelineStatus status() const;

private:
    void run();
    // egress.source "coded": muxes the coded receivers' flows (src/media/coded_egress.cpp).
    void runCoded(class SrtLink& primary, class SrtLink& duplicate);
    // rtmp.url set: the coded receivers' flows muxed into FLV and published to the RTMP server
    // (src/media/rtmp_egress.cpp). Uses no SRT link.
    void runRtmp();
    // The main link's part of the status: the link's own, or the callers' with a fan-out.
    void srtStatus(PipelineStatus& status, SrtLink const& primary) const;
    // A peer or caller is connected to the main link.
    [[nodiscard]] bool mainConnected(SrtLink const& primary) const;

    ChannelConfig config_;
    std::string encoderPref_;
    DomainFn domains_;
    RouteFn routes_;
    CodedRouteFn codedRoutes_;
    DomainPathFn domainPaths_;
    std::atomic<bool> stop_{false};
    mutable std::mutex statusMu_;
    PipelineStatus status_;
    std::thread thread_;
    class SrtLink* livePrimary_ = nullptr;
    class SrtLink* liveCopy_ = nullptr;
    // Listener with srt.max_callers > 1: every caller's queue (the main link then only listens).
    class SrtFanout* liveFanout_ = nullptr;
    friend int writeEgress(void* opaque, std::uint8_t* buf, int size);
    friend int writeEgress(void* opaque, std::uint8_t const* buf, int size);
};
} // namespace srtgw
