#pragma once

// The video and audio encoders of the egress path, shared by the gateway's egress
// (EgressPipeline) and mxl-encoder.

#include "config/config.hpp"
#include "media/format.hpp"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
}

#include <string>

namespace srtgw
{
// FFmpeg's log level, once per process.
void ffmpegOnce();
std::string ffError(int code);

// The v210 codecs are intra-only and cheap to run but not to open: one context per
// thread and raster instead of one per frame.
struct V210Codec
{
    AVCodecContext* ctx = nullptr;
    int width = 0;
    int height = 0;

    ~V210Codec();
    AVCodecContext* get(bool encoder, int w, int h);
};

// A v210 picture as a yuv422p10le frame (nullptr on failure).
AVFrame* unpackV210(std::uint8_t const* data, int size, int width, int height);

// NV12 CUDA frames for NVENC input, in the GPU's primary context.
AVBufferRef* cudaFramePool(int width, int height);

// An audio encoder's input format: float when it takes it (the egress FIFO is float), else
// integers (SMPTE 302M: s32, MP2: s16).
AVSampleFormat audioSampleFormat(AVCodec const* codec);

struct VideoEncoderParams
{
    EgressSettings settings;
    VideoFormat target;
    // mxl-encoder only (the gateway's egress keeps its behaviour): set the profile and level of
    // `settings`, and a GOP of exactly gop_seconds (no scene-cut keyframes).
    bool applyProfileLevel = false;
    bool fixedGop = false;
    // x264 nal-hrd (the gateway: when its mux is CBR).
    bool cbrHrd = true;
};

struct OpenedVideoEncoder
{
    AVCodecContext* ctx = nullptr;
    // NVENC input frames on the GPU (primary CUDA context), when the converter is available.
    AVBufferRef* gpuFrames = nullptr;
    std::string name;
    bool nvenc = false;
    // Why NVENC was wanted (ENCODER auto) but the CPU encodes.
    std::string fallback;
};

// NVENC when `encoderPref` allows it (auto, nvenc) and it opens, else libx264/libx265. `auto`
// becomes `cpu` when NVENC fails to open. `existingGpuFrames` is taken over when given.
bool openVideoEncoder(VideoEncoderParams const& params, std::string& encoderPref, OpenedVideoEncoder* out, std::string* error,
    AVBufferRef* existingGpuFrames = nullptr);

// aac, mp2, ac3, opus, s302m at 48 kHz. nullptr when the codec is missing or does not open;
// `name` gets the FFmpeg encoder name.
AVCodecContext* openAudioEncoder(std::string const& codec, int channels, int bitrate, std::string const& layout, std::string* name, std::string* error);
} // namespace srtgw
