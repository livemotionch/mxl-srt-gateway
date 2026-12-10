#pragma once

#include <array>
#include <cstdint>
#include <string>

// mxl-encoder (Livemotion): the video read from the flow's GPU copy (mxl-gpu) instead of
// its host grains, when the stream encodes on NVENC at the source's raster (GPU_FLOWS).
// The pure rules (why a stream stays on host grains, the fallback reasons, when it asks
// for host grains, the status and metrics text) live here so they are tested without a
// GPU; the CUDA side is GpuFlowReader (media/gpu_flow.hpp).
namespace srtgw::gpuinput
{
// Why a grain came from the host instead of the copy (one counter each).
enum class Miss : int
{
    NoCopy = 0,  // no memory imported yet (no filler, connect still running)
    NotReady,    // MXL_GPU_ERR_NOT_READY: no filler, or its heartbeat is stale
    Timeout,     // the grain was not in the copy by the tick's deadline
    TooLate,     // the slot holds a newer grain already
    Stale,       // a new filler (generation): the memory is imported again
    CheckFailed, // the slot was reused while it was converted
    OtherGpu,    // the copy's memory is on another GPU than NVENC's
    Error,       // anything else (CUDA, a grain smaller than the picture)
};
inline constexpr int kMisses = 8;
[[nodiscard]] char const* missName(Miss miss);

// What decides whether a stream may read the copy at all.
struct Eligibility
{
    std::string mode = "auto";  // GPU_FLOWS: auto | off
    bool nvenc = false;         // the video encoder is NVENC
    bool cudaFrames = false;    // NVENC takes CUDA frames (v210 → NV12 on the GPU)
    std::string runtimeMissing; // libmxl-gpu / CUDA missing: its reason ("" when present)
    bool convertFailed = false; // the GPU conversion failed once: host path for good
    bool fieldGrains = false;   // an interlaced source: two field grains per frame
    bool sameRaster = true;     // the source's raster is the target's (no scaling)
};

// "" when the copy may be read, else the reason the stream stays on host grains:
// gpu_flows_off, cpu_encoder, no_cuda_frames, <runtime reason>, gpu_convert_failed,
// field_grains, adapt.
[[nodiscard]] std::string offReason(Eligibility const& e);

// The ring the reader asks for ({"slots": N}): 0 keeps the filler's default (16). A
// video.delay_ms reads grains that many frames back, plus the read offset and a margin.
[[nodiscard]] std::uint32_t wantedSlots(std::int64_t delayFrames, int readOffsetGrains);

// Host grains are asked for (mxlGpuReaderWantHost) from a miss until `holdNs` passed
// without one: a GPU-only writer then writes them again for the fallback, and drops them
// once the copy serves again. No reader of the copy (no miss counted) asks for nothing.
class HostDemand
{
public:
    explicit HostDemand(std::int64_t holdNs = 2000000000)
        : holdNs_(holdNs)
    {
    }
    // A grain was read (`miss`: from the host). True when wanted() changed.
    bool update(bool miss, std::int64_t nowNs);
    [[nodiscard]] bool wanted() const { return wanted_; }
    void reset()
    {
        wanted_ = false;
        lastMissNs_ = 0;
    }

private:
    std::int64_t holdNs_;
    bool wanted_ = false;
    std::int64_t lastMissNs_ = 0;
};

// The video input's status (GET /api/v1/status video.input, mxl_encoder_video_input_*).
struct Status
{
    std::string mode = "auto";   // GPU_FLOWS
    std::string path = "host";   // gpu | host: where the newest live grain came from
    std::string reason;          // when host: offReason, or the newest miss
    int gpu = -1;                // CUDA ordinal of the copy (NVENC's GPU)
    bool hostWanted = false;     // mxlGpuReaderWantHost is set
    std::uint64_t gpuFrames = 0; // grains converted from the copy
    std::uint64_t hostFrames = 0; // grains read from the host flow
    std::uint64_t imports = 0;    // the copy's memory imported (first and after Stale)
    std::uint64_t generation = 0;
    std::array<std::uint64_t, kMisses> fallbacks{};
};

// A grain converted from the copy.
void countGpu(Status& s);
// The copy missed a grain (the host grain is read for that frame instead).
void countMiss(Status& s, Miss miss);
// A grain read from the host flow; `reason` (offReason, or the miss) is why.
void countHost(Status& s, std::string const& reason);

[[nodiscard]] std::string statusJson(Status const& s);
// Prometheus lines (mxl_encoder_video_input_*, mxl_encoder_video_gpu_*), HELP/TYPE included.
[[nodiscard]] std::string metricsText(Status const& s);
} // namespace srtgw::gpuinput
