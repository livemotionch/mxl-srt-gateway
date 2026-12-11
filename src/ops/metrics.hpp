#pragma once

#include "srt/fanout.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace srtgw
{
struct ChannelMetrics
{
    std::string id;
    int state = 0;
    double srtRttMs = 0;
    std::uint64_t pktLoss = 0;
    std::uint64_t pktRetrans = 0;
    std::uint64_t pktDrop = 0;
    double bitrateBps = 0;
    double bufferMs = 0;
    int connected = 0;
    // Failed connect attempts of the main link (caller and rendezvous).
    std::uint64_t connectFailures = 0;
    std::uint64_t videoFrames = 0;
    std::uint64_t repeats = 0;
    std::uint64_t drops = 0;
    std::uint64_t flowReopensRecreated = 0;
    std::uint64_t flowReopensStalled = 0;
    std::uint64_t repeatedFrames = 0;
    std::uint64_t slateFrames = 0;
    std::uint64_t audioSilentGrains = 0;
    std::uint64_t avResyncsVideo = 0;
    std::uint64_t avResyncsAudio = 0;
    double avResyncJumpVideoMs = 0;
    double avResyncJumpAudioMs = 0;
    double audioDriftPpm = 0;
    double audioFifoMs = 0;
    double codecDelayMs = 0;
    std::uint64_t decodeErrors = 0;
    double decodeFps = 0;
    double encodeFps = 0;
    std::uint64_t encodeLatencyCount = 0;
    double encodeLatencySum = 0;
    std::vector<std::uint64_t> encodeLatencyBuckets;
    int failoverActive = 0;
    // Ingest: the applied A/V delays (after rounding), mxl_srt_gateway_av_delay_ms.
    bool hasAv = false;
    double avVideoDelayMs = 0;
    double avAudioDelayMs = 0;
    std::string decoder;
    std::string encoder;
    std::string sourceFormat;
    std::string targetFormat;
    // Coded egress: (stream, up).
    std::vector<std::pair<std::string, int>> codedInputs;
    // Egress listener: its callers (srt.max_callers).
    bool hasCallers = false;
    int maxCallers = 1;
    std::vector<SrtCallerStatus> callers;
    FanoutCounters callerCounters;
    // Ingest: the video flow's GPU copy (GPU_FLOWS).
    bool hasGpuFlow = false;
    int gpuFlowActive = 0;
    std::uint64_t gpuFlowGrains = 0;
    std::uint64_t gpuFlowHostWritten = 0;
    std::uint64_t gpuFlowHostSkipped = 0;
    std::uint32_t gpuFlowSlots = 0;
    std::uint64_t gpuFlowGrows = 0;
    double gpuFlowConvertMs = 0;
    double gpuFlowCopyMs = 0;
    double gpuFlowHostMs = 0;
};

struct ProcessMetrics
{
    double residentBytes = 0;
    double cpuSeconds = 0;
    std::vector<ChannelMetrics> channels;
};

std::string renderMetrics(ProcessMetrics const& metrics);
int stateCode(std::string const& name);
// The channel status's `video_codec_hw`: "nvdec" or "nvenc" when the video decoder or encoder
// in use is NVIDIA's, "none" for a CPU codec, empty before one is open.
std::string videoCodecHw(std::string const& decoder, std::string const& encoder);
} // namespace srtgw
