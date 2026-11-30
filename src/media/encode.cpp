#include "media/encode.hpp"

#include "media/cuda_convert.hpp"
#include "media/matrix.hpp"

extern "C"
{
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <cmath>

namespace srtgw
{
namespace
{
struct Once
{
    Once()
    {
        av_log_set_level(AV_LOG_ERROR);
    }
};

// "4.2" -> 42 (avctx->level of libx264), 0 when empty or unparsable.
int levelNumber(std::string const& level)
{
    if (level.empty())
    {
        return 0;
    }
    try
    {
        return static_cast<int>(std::lround(std::stod(level) * 10.0));
    }
    catch (...)
    {
        return 0;
    }
}

// The encoder's own settings beyond the gateway's (profile, level, fixed GOP).
void applyExtras(AVCodecContext* ctx, std::string const& name, VideoEncoderParams const& params)
{
    auto const& s = params.settings;
    bool const hevc = s.codec == "hevc";
    if (params.applyProfileLevel && !s.profile.empty())
    {
        std::string profile = s.profile;
        if (hevc && profile == "high")
        {
            profile = "main";
        }
        av_opt_set(ctx->priv_data, "profile", profile.c_str(), 0);
        if (name == "libx264")
        {
            if (int const level = levelNumber(s.level); level > 0)
            {
                ctx->level = level;
            }
        }
        else if (name.ends_with("_nvenc") && !s.level.empty())
        {
            av_opt_set(ctx->priv_data, "level", s.level.c_str(), 0);
        }
    }
    if (params.fixedGop)
    {
        if (name == "libx264")
        {
            av_opt_set(ctx->priv_data, "x264-params", "scenecut=0", 0);
            av_opt_set(ctx->priv_data, "forced-idr", "1", 0);
        }
        else if (name == "libx265")
        {
            av_opt_set(ctx->priv_data, "x265-params", "scenecut=0:open-gop=0", 0);
            av_opt_set(ctx->priv_data, "forced-idr", "1", 0);
        }
        else if (name.ends_with("_nvenc"))
        {
            av_opt_set(ctx->priv_data, "no-scenecut", "1", 0);
        }
    }
}

AVCodecContext* allocVideo(AVCodec const* codec, VideoEncoderParams const& params, int bframes)
{
    auto const& s = params.settings;
    auto const& target = params.target;
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    ctx->width = target.width;
    ctx->height = target.height;
    ctx->pix_fmt = AV_PIX_FMT_YUV420P;
    ctx->time_base = AVRational{target.rate.den, target.rate.num};
    ctx->framerate = AVRational{target.rate.num, target.rate.den};
    ctx->bit_rate = s.bitrate;
    ctx->rc_max_rate = s.bitrate;
    ctx->rc_buffer_size = s.bitrate;
    ctx->gop_size = std::max(1, static_cast<int>(std::llround(target.rate.hz() * s.gopSeconds)));
    ctx->max_b_frames = bframes;
    return ctx;
}
} // namespace

void ffmpegOnce()
{
    static Once once;
    (void)once;
}

std::string ffError(int code)
{
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, buf, sizeof(buf));
    return buf;
}

V210Codec::~V210Codec()
{
    avcodec_free_context(&ctx);
}

AVCodecContext* V210Codec::get(bool encoder, int w, int h)
{
    if (ctx != nullptr && width == w && height == h)
    {
        return ctx;
    }
    avcodec_free_context(&ctx);
    AVCodec const* codec = encoder ? avcodec_find_encoder(AV_CODEC_ID_V210) : avcodec_find_decoder(AV_CODEC_ID_V210);
    if (codec == nullptr || (ctx = avcodec_alloc_context3(codec)) == nullptr)
    {
        return nullptr;
    }
    ctx->width = w;
    ctx->height = h;
    if (encoder)
    {
        ctx->pix_fmt = AV_PIX_FMT_YUV422P10LE;
        ctx->time_base = AVRational{1, 25};
    }
    if (avcodec_open2(ctx, codec, nullptr) < 0)
    {
        avcodec_free_context(&ctx);
        return nullptr;
    }
    width = w;
    height = h;
    return ctx;
}

AVFrame* unpackV210(std::uint8_t const* data, int size, int width, int height)
{
    if (data == nullptr || size <= 0)
    {
        return nullptr;
    }
    thread_local V210Codec decoder;
    AVCodecContext* ctx = decoder.get(false, width, height);
    if (ctx == nullptr)
    {
        return nullptr;
    }
    AVPacket* packet = av_packet_alloc();
    packet->data = const_cast<std::uint8_t*>(data);
    packet->size = size;
    AVFrame* frame = av_frame_alloc();
    if (avcodec_send_packet(ctx, packet) < 0 || avcodec_receive_frame(ctx, frame) < 0)
    {
        av_frame_free(&frame);
    }
    packet->data = nullptr;
    packet->size = 0;
    av_packet_free(&packet);
    return frame;
}

AVBufferRef* cudaFramePool(int width, int height)
{
    AVBufferRef* device = nullptr;
    AVDictionary* options = nullptr;
    av_dict_set(&options, "primary_ctx", "1", 0);
    int const created = av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_CUDA, nullptr, options, 0);
    av_dict_free(&options);
    if (created < 0)
    {
        return nullptr;
    }
    AVBufferRef* frames = av_hwframe_ctx_alloc(device);
    av_buffer_unref(&device);
    if (frames == nullptr)
    {
        return nullptr;
    }
    auto* ctx = reinterpret_cast<AVHWFramesContext*>(frames->data);
    ctx->format = AV_PIX_FMT_CUDA;
    ctx->sw_format = AV_PIX_FMT_NV12;
    ctx->width = width;
    ctx->height = height;
    if (av_hwframe_ctx_init(frames) < 0)
    {
        av_buffer_unref(&frames);
    }
    return frames;
}

AVSampleFormat audioSampleFormat(AVCodec const* codec)
{
    for (AVSampleFormat const wanted : {AV_SAMPLE_FMT_FLTP, AV_SAMPLE_FMT_FLT, AV_SAMPLE_FMT_S32, AV_SAMPLE_FMT_S32P, AV_SAMPLE_FMT_S16, AV_SAMPLE_FMT_S16P})
    {
        for (auto const* format = codec->sample_fmts; format != nullptr && *format != AV_SAMPLE_FMT_NONE; ++format)
        {
            if (*format == wanted)
            {
                return wanted;
            }
        }
    }
    return AV_SAMPLE_FMT_FLTP;
}

namespace
{
// One encoder context with all our settings, for the first attempt and for the CPU fallback
// alike (the fallback used to miss interlacing, the BT.709 colour fields and nal-hrd).
AVCodecContext* configuredVideo(AVCodec const* codec, std::string const& name, bool nvenc, VideoEncoderParams const& params, AVBufferRef** gpuFrames)
{
    auto const& s = params.settings;
    auto const& target = params.target;
    AVCodecContext* ctx = allocVideo(codec, params, s.bframes);
    ctx->color_primaries = AVCOL_PRI_BT709;
    ctx->color_trc = AVCOL_TRC_BT709;
    ctx->colorspace = AVCOL_SPC_BT709;
    if (target.interlaced)
    {
        ctx->flags |= AV_CODEC_FLAG_INTERLACED_DCT;
    }
    if (nvenc)
    {
        av_opt_set(ctx->priv_data, "preset", s.nvencPreset.c_str(), 0);
        av_opt_set(ctx->priv_data, "tune", s.nvencTune.c_str(), 0);
        av_opt_set(ctx->priv_data, "rc", "cbr", 0);
        av_opt_set(ctx->priv_data, "forced-idr", "1", 0);
        // NVENC takes CUDA frames: v210 becomes NV12 on the GPU instead of being
        // unpacked and converted on the CPU.
        if (cudaconvert::available() && *gpuFrames == nullptr)
        {
            *gpuFrames = cudaFramePool(target.width, target.height);
        }
        if (*gpuFrames != nullptr)
        {
            ctx->pix_fmt = AV_PIX_FMT_CUDA;
            ctx->hw_frames_ctx = av_buffer_ref(*gpuFrames);
        }
    }
    else if (name == "libx264")
    {
        if (s.threads > 0)
        {
            ctx->thread_count = s.threads;
        }
        av_opt_set(ctx->priv_data, "preset", s.preset.c_str(), 0);
        av_opt_set(ctx->priv_data, "tune", s.tune.c_str(), 0);
        av_opt_set(ctx->priv_data, "nal-hrd", params.cbrHrd ? "cbr" : "none", 0);
    }
    else
    {
        av_opt_set(ctx->priv_data, "preset", "ultrafast", 0);
        av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
    }
    applyExtras(ctx, name, params);
    return ctx;
}
} // namespace

bool openVideoEncoder(VideoEncoderParams const& params, std::string& encoderPref, OpenedVideoEncoder* out, std::string* error, AVBufferRef* existingGpuFrames)
{
    auto const& s = params.settings;
    auto const& target = params.target;
    std::string name;
    std::string fallback;
    AVBufferRef* gpuFrames = existingGpuFrames;
    bool nvenc = encoderPref != "cpu";
    if (nvenc)
    {
        name = s.codec == "hevc" ? "hevc_nvenc" : "h264_nvenc";
    }
    AVCodec const* codec = nvenc ? avcodec_find_encoder_by_name(name.c_str()) : nullptr;
    if (codec == nullptr)
    {
        if (encoderPref == "nvenc")
        {
            *error = "NVENC is not available";
            av_buffer_unref(&gpuFrames);
            return false;
        }
        fallback = nvenc ? "no_nvenc_encoder" : "";
        name = s.codec == "hevc" ? "libx265" : "libx264";
        codec = avcodec_find_encoder_by_name(name.c_str());
        nvenc = false;
    }
    if (codec == nullptr)
    {
        *error = "encoder " + name + " is not available in this build";
        av_buffer_unref(&gpuFrames);
        return false;
    }
    if (target.interlaced && s.codec == "hevc")
    {
        *error = "HEVC interlaced encoding is not supported";
        av_buffer_unref(&gpuFrames);
        return false;
    }
    AVCodecContext* videoEnc = configuredVideo(codec, name, nvenc, params, &gpuFrames);
    if (avcodec_open2(videoEnc, codec, nullptr) < 0)
    {
        avcodec_free_context(&videoEnc);
        if (nvenc && encoderPref == "auto")
        {
            encoderPref = "cpu";
            nvenc = false;
            fallback = "open_failed";
            name = s.codec == "hevc" ? "libx265" : "libx264";
            codec = avcodec_find_encoder_by_name(name.c_str());
            if (codec == nullptr)
            {
                *error = "CPU encoder " + name + " is not available";
                av_buffer_unref(&gpuFrames);
                return false;
            }
            videoEnc = configuredVideo(codec, name, false, params, &gpuFrames);
            if (avcodec_open2(videoEnc, codec, nullptr) < 0)
            {
                avcodec_free_context(&videoEnc);
                *error = "failed to open " + name;
                av_buffer_unref(&gpuFrames);
                return false;
            }
        }
        else
        {
            *error = "failed to open " + name;
            if (target.interlaced)
            {
                *error += " (interlaced encoding was refused by the encoder)";
            }
            av_buffer_unref(&gpuFrames);
            return false;
        }
    }
    out->ctx = videoEnc;
    out->gpuFrames = gpuFrames;
    out->name = name;
    out->nvenc = nvenc;
    out->fallback = fallback;
    return true;
}

AVCodecContext* openAudioEncoder(std::string const& codecName, int channels, int bitrate, std::string const& layout, std::string* name, std::string* error)
{
    std::string audioName = codecName == "aac" ? "aac" : codecName == "mp2" ? "mp2" : codecName == "ac3" ? "ac3" : codecName == "opus" ? "libopus" : "s302m";
    AVCodec const* audioCodec = avcodec_find_encoder_by_name(audioName.c_str());
    if (audioCodec == nullptr && codecName == "opus")
    {
        audioCodec = avcodec_find_encoder_by_name("opus");
        audioName = "opus";
    }
    *name = audioName;
    if (audioCodec == nullptr)
    {
        *error = "encoder " + audioName + " is not available";
        return nullptr;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(audioCodec);
    av_channel_layout_default(&ctx->ch_layout, channels);
    ctx->sample_rate = 48000;
    ctx->sample_fmt = audioSampleFormat(audioCodec);
    ctx->bit_rate = bitrate > 0 ? bitrate : defaultAudioBitrate(codecName, layout);
    ctx->time_base = AVRational{1, 48000};
    // FFmpeg's SMPTE 302M encoder is marked experimental and does not open otherwise.
    if ((audioCodec->capabilities & AV_CODEC_CAP_EXPERIMENTAL) != 0)
    {
        ctx->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
    }
    if (int const opened = avcodec_open2(ctx, audioCodec, nullptr); opened < 0)
    {
        *error = ffError(opened);
        avcodec_free_context(&ctx);
        return nullptr;
    }
    return ctx;
}
} // namespace srtgw
