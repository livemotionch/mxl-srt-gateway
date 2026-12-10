#pragma once

extern "C"
{
#include <libavutil/frame.h>
}

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

// v210 <-> NV12/P010 on the GPU for the NVDEC and NVENC paths. The kernels are
// PTX built into the binary (src/media/v210_cuda.cu) and run in the decoder's
// or encoder's own CUDA context through the driver API, which the NVIDIA
// container toolkit provides. Without driver or kernels, available() is false
// and the callers keep the CPU path.
namespace srtgw::cudaconvert
{
bool available();

// A decoded CUDA frame (NV12 or P010) to packed v210 in host memory.
bool toV210(AVFrame const* frame, bool interlaced, std::vector<std::uint8_t>& out);

// A packed v210 picture in device memory (GPU copies, GPU_FLOWS): rows `rowBytes` apart,
// in the decoder's (primary) CUDA context. The decode thread converts into it, the
// writer copies it into the GPU copy's slot; the buffer goes back to its pool when the
// last reference is dropped.
struct DeviceV210
{
    void* context = nullptr;    // CUcontext
    std::uint64_t pointer = 0;  // CUdeviceptr
    std::size_t bytes = 0;
    std::size_t rowBytes = 0;
    int width = 0;
    int height = 0;
};

// Reuses the device buffers of one pipeline.
class DevicePool;
std::shared_ptr<DevicePool> newDevicePool();

// A decoded CUDA frame (NV12 or P010) to packed v210 in a buffer of `pool`, with the
// kernels of toV210 (the same bytes). Returns once the GPU has finished; null on failure.
// *gpuMs: the time of the kernel and its wait.
std::shared_ptr<DeviceV210 const> toV210Device(AVFrame const* frame, bool interlaced, std::shared_ptr<DevicePool> const& pool, double* gpuMs = nullptr);

// The picture into host memory (the preview JPEG, a fallback to host grains).
bool download(DeviceV210 const& picture, std::vector<std::uint8_t>& out);

// Packed v210 in host memory into `frame`, a CUDA NV12 frame from an
// AVHWFramesContext (for NVENC). Returns when the frame is written.
bool toNv12(std::uint8_t const* v210, int width, int height, bool interlaced, AVFrame* frame);

// The same from a v210 picture already in device memory (a GPU copy's slot, GPU_FLOWS in
// mxl-encoder), rows `rowBytes` apart, in the frame's CUDA context: no upload. Returns when
// the kernel has finished (the caller then checks the slot still held the grain).
bool toNv12FromDevice(std::uint64_t v210, std::size_t rowBytes, int width, int height, bool interlaced, AVFrame* frame);

// The CUcontext of a CUDA AVHWFramesContext (NVENC's frames), null when it is none.
void* framesContext(AVBufferRef const* framesCtx);
} // namespace srtgw::cudaconvert
