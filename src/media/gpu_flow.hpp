#pragma once

#include "media/cuda_convert.hpp"
#include "mxl/domain.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

// GPU copies of the ingest's video flow (GPU_FLOWS, Livemotion). With NVDEC the decoded
// picture is converted to v210 on the GPU and written into the flow's GPU copy
// (mxl-gpu, libmxl-gpu.so loaded at run time); the host grains are written only while a
// reader wants them (GPU_FLOWS_HOST=on-demand) and are committed MXL_GRAIN_FLAG_INVALID
// otherwise. Core MXL readers see an ordinary flow.
namespace srtgw
{
struct GpuFlowSettings
{
    std::string mode = "auto";      // GPU_FLOWS: auto | off
    std::string host = "on-demand"; // GPU_FLOWS_HOST: on-demand | always
};

struct GpuFlowStatus
{
    // off: not used (GPU_FLOWS=off, CPU decoding, no libmxl-gpu); waiting: NVDEC decodes but the
    // copy is not published yet (no picture yet, or another filler lets go); active: this
    // process fills the GPU copy; error: it failed and the flow is written to RAM as before.
    std::string state = "off";
    std::string reason;
    std::string host;          // on-demand | always
    bool hostWanted = false;   // whether host grains are written right now
    int gpu = -1;              // CUDA ordinal
    std::uint32_t slots = 0;   // ring of the GPU copy
    std::uint64_t generation = 0;
    std::uint64_t grains = 0;      // published in the GPU copy
    std::uint64_t hostWritten = 0; // host grains with the picture
    std::uint64_t hostSkipped = 0; // host grains committed invalid
    std::uint64_t grows = 0;       // the ring grown for a reader
    double convertMs = 0;          // decode thread: NV12/P010 → v210 on the GPU (smoothed)
    double copyMs = 0;             // writer: the picture into the slot (smoothed)
    double hostMs = 0;             // writer: the slot into the host grain (smoothed, when written)
};

namespace gpuflow
{
// libmxl-gpu.so with every function it needs (loaded once); `why` says what is missing.
bool available(std::string* why = nullptr);
} // namespace gpuflow

// The filler of one video flow's GPU copy (MXL_GPU_WRITER_NATIVE) and of its host grains.
// Used from the pipeline's clock thread only.
class GpuFlowWriter
{
public:
    GpuFlowWriter(MxlVideoWriter& host, std::string channel, bool hostAlways);
    ~GpuFlowWriter();
    GpuFlowWriter(GpuFlowWriter const&) = delete;
    GpuFlowWriter& operator=(GpuFlowWriter const&) = delete;

    // Becomes the copy's filler on the GPU of `context` (the decoder's primary context). False
    // while another filler does not let go (tried again after a second) or on failure.
    bool open(void* context);
    [[nodiscard]] bool isOpen() const;
    [[nodiscard]] bool failed() const;
    // Grain `index` from a picture on the GPU: the frame, or the rows of one parity (0, 1) for a
    // field grain. Then the host grain, on demand.
    bool writeDevice(std::uint64_t index, cudaconvert::DeviceV210 const& picture, int parity);
    // Grain `index` from host memory (the slate, a CPU-decoded picture): `fill` writes the
    // payload, which is uploaded into the slot.
    bool writeFill(std::uint64_t index, std::function<void(std::uint8_t*, std::size_t)> const& fill);
    void status(GpuFlowStatus& out) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace srtgw
