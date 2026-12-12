#include "media/engine.hpp"

#include "media/adapt.hpp"
#include "media/cuda_convert.hpp"
#include "media/encode.hpp"
#include "media/framesync.hpp"
#include "media/matrix.hpp"
#include "media/slate.hpp"
#include "media/v210.hpp"
#include "util/logging.hpp"
#include "util/net.hpp"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <sstream>

namespace srtgw
{
namespace
{
// Sleeps `ms`, but returns within 20 ms once `stop` is set or SRT is interrupted (shutdown): a
// reconnect backoff of up to 10 s held a channel's stop that long.
void sleepUnlessStopped(std::atomic<bool> const& stop, int ms)
{
    auto const until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!stop.load() && !srtInterrupted() && std::chrono::steady_clock::now() < until)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

bool cudaFilterChainAvailable(AdaptationPlan const& plan)
{
    bool const bwdif = plan.deint == Deint::BwdifField || plan.deint == Deint::BwdifFrame;
    bool const yadif = plan.deint == Deint::YadifField || plan.deint == Deint::YadifFrame;
    bool const otherDeint = plan.deint != Deint::None && !bwdif && !yadif;
    if (otherDeint)
    {
        return false;
    }
    if (bwdif && avfilter_get_by_name("bwdif_cuda") == nullptr)
    {
        return false;
    }
    if (yadif && avfilter_get_by_name("yadif_cuda") == nullptr)
    {
        return false;
    }
    bool const scaleOnGpu = plan.scale && !plan.fieldShift && !plan.anamorphic;
    if (scaleOnGpu && avfilter_get_by_name("scale_cuda") == nullptr)
    {
        return false;
    }
    if ((plan.fieldShift || plan.anamorphic) && !bwdif && !yadif)
    {
        return false;
    }
    return bwdif || yadif || scaleOnGpu;
}

int configureFilterGraph(AVFilterGraph** graph, AVFilterContext** source, AVFilterContext** sink, AVFrame* sample, AVRational timeBase, int sarNum,
    int sarDen, std::string const& desc, bool cuda, AVPixelFormat sinkFmt)
{
    avfilter_graph_free(graph);
    *source = nullptr;
    *sink = nullptr;
    if (sample == nullptr || sample->width <= 0 || sample->height <= 0 || desc.empty())
    {
        return AVERROR(EINVAL);
    }
    *graph = avfilter_graph_alloc();
    if (*graph == nullptr)
    {
        return AVERROR(ENOMEM);
    }
    char args[256];
    int const pix = cuda ? AV_PIX_FMT_CUDA : sample->format;
    std::snprintf(args, sizeof(args), "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d", sample->width, sample->height, pix, timeBase.num,
        timeBase.den, std::max(1, sarNum), std::max(1, sarDen));
    int const srcOk = avfilter_graph_create_filter(source, avfilter_get_by_name("buffer"), "in", args, nullptr, *graph);
    int const sinkOk = avfilter_graph_create_filter(sink, avfilter_get_by_name("buffersink"), "out", nullptr, nullptr, *graph);
    if (cuda && *source != nullptr && sample->hw_frames_ctx != nullptr)
    {
        AVBufferSrcParameters* par = av_buffersrc_parameters_alloc();
        if (par != nullptr)
        {
            par->format = AV_PIX_FMT_CUDA;
            par->hw_frames_ctx = sample->hw_frames_ctx;
            par->width = sample->width;
            par->height = sample->height;
            par->time_base = timeBase;
            par->sample_aspect_ratio = AVRational{std::max(1, sarNum), std::max(1, sarDen)};
            av_buffersrc_parameters_set(*source, par);
            av_freep(&par);
        }
    }
    if (*sink != nullptr)
    {
        enum AVPixelFormat const pixfmts[] = {sinkFmt, AV_PIX_FMT_NONE};
        av_opt_set_int_list(*sink, "pix_fmts", pixfmts, AV_PIX_FMT_NONE, AV_OPT_SEARCH_CHILDREN);
    }
    AVFilterInOut* outputs = avfilter_inout_alloc();
    AVFilterInOut* inputs = avfilter_inout_alloc();
    if (outputs == nullptr || inputs == nullptr || srcOk < 0 || sinkOk < 0 || *source == nullptr || *sink == nullptr)
    {
        int const error = srcOk < 0 ? srcOk : (sinkOk < 0 ? sinkOk : AVERROR(ENOMEM));
        avfilter_inout_free(&inputs);
        avfilter_inout_free(&outputs);
        avfilter_graph_free(graph);
        *source = nullptr;
        *sink = nullptr;
        return error;
    }
    outputs->name = av_strdup("in");
    outputs->filter_ctx = *source;
    outputs->pad_idx = 0;
    inputs->name = av_strdup("out");
    inputs->filter_ctx = *sink;
    inputs->pad_idx = 0;
    int const parsed = avfilter_graph_parse_ptr(*graph, desc.c_str(), &inputs, &outputs, nullptr);
    int const configured = parsed >= 0 ? avfilter_graph_config(*graph, nullptr) : parsed;
    if (configured < 0)
    {
        avfilter_graph_free(graph);
        *source = nullptr;
        *sink = nullptr;
        return configured;
    }
    return 0;
}

int latencyBucket(double seconds)
{
    double const bounds[] = {0.005, 0.01, 0.02, 0.04, 0.08, 0.16, 0.32, 0.64};
    for (int i = 0; i < 8; ++i)
    {
        if (seconds <= bounds[i])
        {
            return i;
        }
    }
    return 7;
}

std::string publicRequest(ChannelConfig const& config, std::string const& nodeIp)
{
    std::ostringstream out;
    auto const& srt = config.srt;
    if (srt.mode == "listener")
    {
        out << "UDP " << nodeIp << ":" << srt.localPort;
        if (srt.exposure == "internet")
        {
            out << " NAT to this listener. Require AES-" << (effectiveKeyLength(policyFor(srt)) * 8) << " and streamid";
            if (!srt.acceptedStreamIds.empty())
            {
                out << " " << srt.acceptedStreamIds.front();
            }
            out << ".";
        }
        else
        {
            out << " listener.";
        }
    }
    else
    {
        out << "Outbound UDP to " << srt.remoteHost << ":" << srt.remotePort << ".";
    }
    return out.str();
}

struct BytePipe
{
    std::mutex mu;
    std::vector<std::uint8_t> bytes;
    std::int64_t lastMs = 0;
    bool up = false;
    std::string peer;
    SrtStats stats;
    ConnectFailure failures;
    // Counts SRT connections: a new one is a new stream (new PIDs, timestamps, format).
    std::uint64_t generation = 0;

    // Bytes of connection `expected` only: -1 once another connection started (its bytes stay for
    // the next demuxer, which needs them from the start: an FLV header is not sent again).
    int readSome(std::uint8_t* dst, int size, std::atomic<bool> const& stop, std::uint64_t expected)
    {
        for (int i = 0; i < 10 && !stop.load(); ++i)
        {
            std::unique_lock lock{mu};
            if (generation != expected)
            {
                return -1;
            }
            if (!bytes.empty())
            {
                int const n = std::min(size, static_cast<int>(bytes.size()));
                std::memcpy(dst, bytes.data(), static_cast<std::size_t>(n));
                bytes.erase(bytes.begin(), bytes.begin() + n);
                return n;
            }
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        std::lock_guard const lock{mu};
        if (generation != expected)
        {
            return -1;
        }
        if (bytes.empty())
        {
            return 0;
        }
        int const n = std::min(size, static_cast<int>(bytes.size()));
        std::memcpy(dst, bytes.data(), static_cast<std::size_t>(n));
        bytes.erase(bytes.begin(), bytes.begin() + n);
        return n;
    }
};

void appendPipe(BytePipe& pipe, std::uint8_t const* data, int size)
{
    std::lock_guard const lock{pipe.mu};
    pipe.bytes.insert(pipe.bytes.end(), data, data + size);
    if (pipe.bytes.size() > 4 * 1024 * 1024)
    {
        pipe.bytes.erase(pipe.bytes.begin(), pipe.bytes.begin() + static_cast<std::ptrdiff_t>(pipe.bytes.size() - 2 * 1024 * 1024));
    }
    pipe.lastMs = monoNowMs();
    pipe.up = true;
}

void packV210(AVFrame* frame, std::vector<std::uint8_t>& packed)
{
    packed.clear();
    if (frame == nullptr)
    {
        return;
    }
    thread_local V210Codec encoder;
    AVCodecContext* ctx = encoder.get(true, frame->width, frame->height);
    if (ctx == nullptr)
    {
        return;
    }
    AVPacket* packet = av_packet_alloc();
    if (avcodec_send_frame(ctx, frame) >= 0 && avcodec_receive_packet(ctx, packet) >= 0)
    {
        packed.assign(packet->data, packet->data + packet->size);
    }
    av_packet_free(&packet);
}

// Picture buffers for the writer thread: a buffer comes back here when its last reference
// goes, so a frame does not allocate (and page-fault) megabytes afresh.
class BufferPool : public std::enable_shared_from_this<BufferPool>
{
public:
    // A buffer of any size (its last use's); the caller sizes or assigns it.
    std::shared_ptr<std::vector<std::uint8_t>> acquire()
    {
        std::vector<std::uint8_t>* buffer = nullptr;
        {
            std::lock_guard const lock{mu_};
            if (!free_.empty())
            {
                buffer = free_.back().release();
                free_.pop_back();
            }
        }
        if (buffer == nullptr)
        {
            buffer = new std::vector<std::uint8_t>();
        }
        auto self = shared_from_this();
        return std::shared_ptr<std::vector<std::uint8_t>>(buffer, [self](std::vector<std::uint8_t>* done) {
            std::lock_guard const lock{self->mu_};
            self->free_.emplace_back(done);
        });
    }

private:
    std::mutex mu_;
    std::vector<std::unique_ptr<std::vector<std::uint8_t>>> free_;
};

std::vector<std::uint8_t> encodeJpeg(std::uint8_t const* v210, int width, int height)
{
    std::vector<std::uint8_t> jpeg;
    if (v210 == nullptr || width < 16 || height < 16)
    {
        return jpeg;
    }
    AVFrame* decoded = unpackV210(v210, static_cast<int>(v210Size(width, height)), width, height);
    if (decoded == nullptr)
    {
        return jpeg;
    }
    int const outW = 320;
    int const outH = std::max(16, height * outW / width);
    SwsContext* sws = sws_getContext(width, height, static_cast<AVPixelFormat>(decoded->format), outW, outH, AV_PIX_FMT_YUVJ420P, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (sws == nullptr)
    {
        av_frame_free(&decoded);
        return jpeg;
    }
    AVFrame* frame = av_frame_alloc();
    frame->format = AV_PIX_FMT_YUVJ420P;
    frame->width = outW;
    frame->height = outH;
    if (av_frame_get_buffer(frame, 0) < 0)
    {
        av_frame_free(&frame);
        sws_freeContext(sws);
        return jpeg;
    }
    sws_scale(sws, decoded->data, decoded->linesize, 0, height, frame->data, frame->linesize);
    sws_freeContext(sws);
    av_frame_free(&decoded);
    AVCodec const* codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    AVCodecContext* ctx = codec == nullptr ? nullptr : avcodec_alloc_context3(codec);
    if (ctx == nullptr)
    {
        av_frame_free(&frame);
        return jpeg;
    }
    ctx->width = outW;
    ctx->height = outH;
    ctx->pix_fmt = AV_PIX_FMT_YUVJ420P;
    ctx->time_base = AVRational{1, 1};
    ctx->color_range = AVCOL_RANGE_JPEG;
    if (avcodec_open2(ctx, codec, nullptr) < 0)
    {
        avcodec_free_context(&ctx);
        av_frame_free(&frame);
        return jpeg;
    }
    AVPacket* packet = av_packet_alloc();
    if (avcodec_send_frame(ctx, frame) >= 0 && avcodec_receive_packet(ctx, packet) >= 0)
    {
        jpeg.assign(packet->data, packet->data + packet->size);
    }
    av_packet_free(&packet);
    avcodec_free_context(&ctx);
    av_frame_free(&frame);
    return jpeg;
}

const AVCodec* findVideoDecoder(AVCodecID id, std::string const& prefer, std::string* used, bool* hardware)
{
    *hardware = false;
    if (prefer != "cpu")
    {
        char const* name = nullptr;
        if (id == AV_CODEC_ID_H264)
        {
            name = "h264_cuvid";
        }
        else if (id == AV_CODEC_ID_HEVC)
        {
            name = "hevc_cuvid";
        }
        else if (id == AV_CODEC_ID_MPEG2VIDEO)
        {
            name = "mpeg2_cuvid";
        }
        else if (id == AV_CODEC_ID_AV1)
        {
            name = "av1_cuvid";
        }
        if (name != nullptr)
        {
            if (AVCodec const* codec = avcodec_find_decoder_by_name(name))
            {
                *used = name;
                *hardware = true;
                return codec;
            }
        }
        if (prefer == "nvdec")
        {
            return nullptr;
        }
    }
    AVCodec const* codec = avcodec_find_decoder(id);
    if (codec != nullptr)
    {
        *used = std::string(avcodec_get_name(id)) + "-cpu";
    }
    return codec;
}

bool openDecoder(AVCodecContext** ctx, AVCodec const* codec, AVCodecParameters const* params, AVBufferRef* hw)
{
    *ctx = avcodec_alloc_context3(codec);
    if (*ctx == nullptr || avcodec_parameters_to_context(*ctx, params) < 0)
    {
        avcodec_free_context(ctx);
        return false;
    }
    if (hw != nullptr)
    {
        (*ctx)->hw_device_ctx = av_buffer_ref(hw);
    }
    (*ctx)->pkt_timebase = params->sample_aspect_ratio.num == 0 ? AVRational{1, 90000} : (*ctx)->pkt_timebase;
    if (avcodec_open2(*ctx, codec, nullptr) < 0)
    {
        avcodec_free_context(ctx);
        return false;
    }
    return true;
}
// RTMP ingest (Livemotion): ends blocking RTMP reads on their deadline or when the channel stops.
struct RtmpReadInterrupt
{
    std::atomic<bool> const* stop = nullptr;
    std::atomic<std::int64_t> deadlineMs{0};
};

int rtmpReadInterrupted(void* opaque)
{
    auto const* i = static_cast<RtmpReadInterrupt const*>(opaque);
    std::int64_t const deadline = i->deadlineMs.load();
    return i->stop->load() || (deadline != 0 && monoNowMs() > deadline) ? 1 : 0;
}

} // namespace

struct IngestPipeline::Shared
{
    BytePipe mainPipe;
    BytePipe backupPipe;
    // RTMP ingest: its connection (under mainPipe.mu).
    RtmpStatus rtmp;
    // The pipe the demuxer reads and that pipe's connection (IO thread only).
    BytePipe* readingPipe = nullptr;
    std::uint64_t readingGeneration = 0;
    // Set when that link reconnected: reads end (EOF) until runIo opens a new demuxer.
    bool restartDemux = false;
    int active = 0;
    std::int64_t mainStableSince = 0;
    std::mutex mediaMu;
    struct Frame
    {
        // Shared: the writer takes a frame per output grain without copying the picture.
        std::shared_ptr<std::vector<std::uint8_t> const> bytes;
        // Or the decoded 8-bit 4:2:0 picture, which the writer packs straight into the grain.
        std::shared_ptr<AVFrame const> yuv;
        // Or the v210 picture on the GPU (GPU_FLOWS): the writer copies it into the GPU copy.
        std::shared_ptr<cudaconvert::DeviceV210 const> gpu;
        bool interlaced = false;
        std::int64_t ptsNs = 0;
        std::int64_t index = 0;
        std::string timecode;
        int width = 0;
        int height = 0;
    };
    std::deque<Frame> frames;
    struct AudioQ
    {
        int channels = 0;
        std::vector<float> samples;
        bool missing = true;
        TrackStatus info;
        std::int64_t lastMs = 0;
        // Source PTS (ns) just after the last queued sample; ptsValid once a frame carried one.
        std::int64_t endPtsNs = 0;
        bool ptsValid = false;
        AudioAligner aligner;
        // How late the audio that arrived since the writer's last grain came for its due time.
        std::int64_t lateNs = INT64_MIN;
        // The A/V delay (`av.audio_delay_ms`, samples) the queue's head has been moved by.
        std::int64_t avDelaySamples = 0;
    };
    std::vector<AudioQ> audio;
    // The source PTS -> TAI offset (ns) the video frames are stamped with.
    std::int64_t ptsOffsetNs = 0;
    bool haveOffset = false;
    // Steps of that offset (PtsMapper) the writer has not moved the audio queues by yet.
    std::int64_t mapStepNs = 0;
    // The writer's VideoPhase (ns), for the audio's due time; -1 until it has one.
    std::int64_t videoPhaseNs = -1;
    // Those steps: how many, and the last one (ns).
    std::uint64_t videoResyncs = 0;
    std::int64_t videoJumpNs = 0;
    // Video packet arrival to its picture being ready (decoder, adaptation), smoothed.
    double codecDelayMs = 0;
    // GPU copies: NV12/P010 → v210 on the GPU (ms, smoothed), and whether the adapter ends
    // on the GPU (else its pictures are in host memory and there is no copy to fill).
    double gpuConvertMs = 0;
    bool gpuGraph = false;
    std::string decoder;
    std::string sourceFormat;
    VideoFormat source;
    bool sourceKnown = false;
    std::uint64_t decoded = 0;
    std::int64_t decodeWindowMs = 0;
    std::uint64_t decodeWindowFrames = 0;
    std::string sessionError;
};

IngestPipeline::IngestPipeline(ChannelConfig config, std::shared_ptr<MxlDomain> domain, std::string videoFlow, std::vector<std::string> audioFlows,
    std::string decoder, GpuFlowSettings gpuFlows)
    : config_(std::move(config))
    , domain_(std::move(domain))
    , videoFlow_(std::move(videoFlow))
    , audioFlows_(std::move(audioFlows))
    , decoderPref_(std::move(decoder))
    , gpuFlows_(std::move(gpuFlows))
    , shared_(std::make_unique<Shared>())
{
    // GPU copies need NVDEC: with DECODER=cpu (or the channel's) nothing changes.
    if (gpuFlows_.mode != "auto")
    {
        gpuFlowsOff_ = "gpu_flows_off";
    }
    else if (decoderPref_ == "cpu")
    {
        gpuFlowsOff_ = "cpu_decoder";
    }
    else if (!gpuflow::available(&gpuFlowsOff_))
    {
        log::info("gpu_flow_unavailable", {{"channel", config_.id}, {"reason", gpuFlowsOff_}});
    }
    else
    {
        gpuFlowsOn_ = true;
    }
    status_.targetFormat = config_.target.label();
    status_.request = config_.rtmp.enabled()
                          ? (config_.rtmp.listener() ? "TCP " + (config_.announceAddress.empty() ? std::string("0.0.0.0") : config_.announceAddress) + ":" + std::to_string(config_.rtmp.localPort) + " RTMP listener."
                                                     : "Outbound TCP to " + rtmpServerLabel(config_.rtmp) + ".")
                          : publicRequest(config_, config_.announceAddress.empty() ? config_.srt.localAddress : config_.announceAddress);
    setAvDelay(config_.avVideoDelayMs, config_.avAudioDelayMs);
}

void IngestPipeline::setAvDelay(double videoDelayMs, double audioDelayMs)
{
    std::lock_guard const lock{avMu_};
    if (videoDelayMs == avVideoMs_ && audioDelayMs == avAudioMs_)
    {
        return;
    }
    avVideoMs_ = videoDelayMs;
    avAudioMs_ = audioDelayMs;
    avPlan_ = planAvDelay(videoDelayMs, audioDelayMs, config_.target.rate.num, config_.target.rate.den);
    avVideoFrames_.store(avPlan_.videoFrames);
    avAudioSamples_.store(avPlan_.audioSamples);
    log::info("av_delay", {{"channel", config_.id}, {"video_delay_ms", std::to_string(videoDelayMs)}, {"audio_delay_ms", std::to_string(audioDelayMs)},
                              {"video_frames", std::to_string(avPlan_.videoFrames)}, {"audio_samples", std::to_string(avPlan_.audioSamples)}});
}

AvDelayPlan IngestPipeline::avDelay(double* videoDelayMs, double* audioDelayMs) const
{
    std::lock_guard const lock{avMu_};
    if (videoDelayMs != nullptr)
    {
        *videoDelayMs = avVideoMs_;
    }
    if (audioDelayMs != nullptr)
    {
        *audioDelayMs = avAudioMs_;
    }
    return avPlan_;
}

IngestPipeline::~IngestPipeline()
{
    stop();
}

void IngestPipeline::publish(PipelineStatus const& status)
{
    std::lock_guard const lock{statusMu_};
    auto jpeg = status_.jpeg;
    status_ = status;
    if (status.jpeg.empty())
    {
        status_.jpeg = std::move(jpeg);
    }
}

PipelineStatus IngestPipeline::status() const
{
    std::lock_guard const lock{statusMu_};
    return status_;
}

void IngestPipeline::start()
{
    stop_.store(false);
    if (config_.rtmp.enabled())
    {
        mainLink_ = std::thread([this] { runRtmpLink(); });
    }
    else
    {
        mainLink_ = std::thread([this] { runLink(false); });
    }
    if (config_.backup.enabled && !config_.rtmp.enabled())
    {
        backupLink_ = std::thread([this] { runLink(true); });
    }
    io_ = std::thread([this] { runIo(); });
    clock_ = std::thread([this] { runClock(); });
}

void IngestPipeline::requestStop()
{
    stop_.store(true);
}

void IngestPipeline::stop()
{
    stop_.store(true);
    if (mainLink_.joinable())
    {
        mainLink_.join();
    }
    if (backupLink_.joinable())
    {
        backupLink_.join();
    }
    if (io_.joinable())
    {
        io_.join();
    }
    if (clock_.joinable())
    {
        clock_.join();
    }
}

void IngestPipeline::runLink(bool backup)
{
    SrtLink link;
    auto endpoint = backup ? config_.backup.endpoint : config_.srt;
    if (backup && endpoint.mode.empty())
    {
        endpoint.mode = config_.srt.mode;
    }
    link.configure(endpoint, config_.id + (backup ? "/backup" : ""));
    AttemptLimiter limiter;
    int backoffMs = 1000;
    while (!stop_.load() && !srtInterrupted())
    {
        bool const established = link.establish(stop_, limiter);
        {
            auto& pipe = backup ? shared_->backupPipe : shared_->mainPipe;
            std::lock_guard const lock{pipe.mu};
            pipe.failures = link.failures();
        }
        if (!established)
        {
            sleepUnlessStopped(stop_, backoffMs);
            backoffMs = std::min(10000, backoffMs * 2);
            continue;
        }
        backoffMs = 1000;
        auto& pipe = backup ? shared_->backupPipe : shared_->mainPipe;
        {
            // A new connection starts a new stream: the bytes left from the last one go, and the
            // demuxer starts again (readActive).
            std::lock_guard const lock{pipe.mu};
            pipe.bytes.clear();
            ++pipe.generation;
            pipe.up = true;
            pipe.peer = link.stats().peer;
        }
        auto lastData = std::chrono::steady_clock::now();
        while (!stop_.load() && link.connected())
        {
            auto const idle = std::chrono::steady_clock::now() - lastData;
            if (idle >= std::chrono::seconds(1))
            {
                // A listener whose peer sent nothing for 1 s while another caller waits: the peer
                // is likely gone (a sender killed without a shutdown is only noticed after SRT's
                // 5 s idle timeout). The caller takes over if it passes the access checks.
                if (link.takeOverPending(limiter))
                {
                    std::lock_guard const lock{pipe.mu};
                    pipe.bytes.clear();
                    ++pipe.generation;
                    pipe.peer = link.stats().peer;
                    lastData = std::chrono::steady_clock::now();
                }
            }
            else if (!backup && idle < std::chrono::milliseconds(200))
            {
                // A caller while the peer sends is a second peer. While the peer is silent the
                // caller waits (a sender restarting fast is not counted against its rate limit).
                link.rejectPending(limiter);
            }
            std::uint8_t buffer[1500];
            int const n = link.recv(buffer, static_cast<int>(sizeof(buffer)));
            if (n > 0)
            {
                appendPipe(pipe, buffer, n);
                lastData = std::chrono::steady_clock::now();
            }
            else if (n < 0)
            {
                break;
            }
            auto const stats = link.stats();
            std::lock_guard const lock{pipe.mu};
            pipe.stats = stats;
            pipe.peer = stats.peer;
            pipe.up = true;
        }
        log::warn("srt_disconnected", {{"channel", config_.id}, {"link", backup ? "backup" : "main"}, {"peer", pipe.peer}});
        std::lock_guard const lock{pipe.mu};
        pipe.up = false;
        // No stale rate or RTT while the link is down.
        pipe.stats = SrtStats{};
        link.closeData();
    }
    link.closeAll();
}

void IngestPipeline::runRtmpLink()
{
    // RTMP ingest (Livemotion, SPECIFICATION.md §6.7): the FLV that FFmpeg's RTMP protocol reads
    // goes into the main pipe, which runIo demuxes like the SRT's MPEG-TS (the format is probed).
    // A new connection is a new stream (generation). caller: plays url/stream_key, reconnecting
    // after 1 s doubling to 10 s. listener: waits for a publisher of the stream key on local_port
    // (30 s, then it listens again; other stream names are refused, the FFmpeg patch).
    constexpr std::int64_t kConnectTimeoutMs = 10000;
    constexpr std::int64_t kReadTimeoutMs = 5000;
    constexpr int kListenTimeoutS = 30;
    ffmpegOnce();
    auto const& cfg = config_.rtmp;
    bool const listener = cfg.listener();
    std::string const url = rtmpPublishUrl(cfg);
    std::string const server = rtmpServerLabel(cfg);
    auto& pipe = shared_->mainPipe;
    {
        std::lock_guard const lock{pipe.mu};
        shared_->rtmp.active = true;
        shared_->rtmp.server = server;
    }
    RtmpReadInterrupt interrupt;
    interrupt.stop = &stop_;
    AVIOInterruptCB const cb{rtmpReadInterrupted, &interrupt};
    int backoffMs = 1000;
    std::string lastLogged;
    std::uint64_t total = 0;
    auto failed = [&](std::string const& what, std::string const& error) {
        std::string const reason = what + ": " + error;
        if (reason != lastLogged)
        {
            log::warn("rtmp_ingest_failed", {{"channel", config_.id}, {"server", server}, {"error", reason}});
            lastLogged = reason;
        }
        std::lock_guard const lock{pipe.mu};
        ++shared_->rtmp.failures;
        shared_->rtmp.lastError = reason;
        shared_->rtmp.lastErrorAt = utcNowIso();
        ++pipe.failures.total;
        pipe.failures.reason = "rtmp_" + reason;
        pipe.failures.at = shared_->rtmp.lastErrorAt;
    };
    while (!stop_.load())
    {
        AVIOContext* io = nullptr;
        AVDictionary* opts = nullptr;
        if (listener)
        {
            av_dict_set(&opts, "listen", "1", 0);
            av_dict_set(&opts, "timeout", std::to_string(kListenTimeoutS).c_str(), 0);
        }
        else
        {
            av_dict_set(&opts, "rtmp_live", "live", 0);
        }
        interrupt.deadlineMs.store(monoNowMs() + kConnectTimeoutMs + (listener ? kListenTimeoutS * 1000 : 0));
        int const opened = avio_open2(&io, url.c_str(), AVIO_FLAG_READ, &cb, &opts);
        av_dict_free(&opts);
        interrupt.deadlineMs.store(0);
        if (opened < 0)
        {
            if (stop_.load())
            {
                break;
            }
            if (listener && opened == AVERROR(ETIMEDOUT))
            {
                continue; // nobody published: listen again
            }
            failed(listener ? "publisher refused" : "connect", ffError(opened));
            sleepUnlessStopped(stop_, listener ? 200 : backoffMs);
            backoffMs = listener ? 1000 : std::min(10000, backoffMs * 2);
            continue;
        }
        backoffMs = 1000;
        lastLogged.clear();
        log::info("rtmp_connected", {{"channel", config_.id}, {"server", server}, {"direction", "ingest"}});
        {
            std::lock_guard const lock{pipe.mu};
            pipe.bytes.clear();
            ++pipe.generation;
            pipe.up = true;
            pipe.peer = server;
            pipe.stats = SrtStats{};
            pipe.stats.connected = true;
            pipe.stats.peer = server;
            shared_->rtmp.connected = true;
            ++shared_->rtmp.connects;
        }
        std::vector<std::uint8_t> buffer(64 * 1024);
        auto windowStart = std::chrono::steady_clock::now();
        std::uint64_t windowBytes = 0;
        std::string lost;
        while (!stop_.load())
        {
            interrupt.deadlineMs.store(monoNowMs() + kReadTimeoutMs);
            int const n = avio_read_partial(io, buffer.data(), static_cast<int>(buffer.size()));
            interrupt.deadlineMs.store(0);
            if (n < 0)
            {
                lost = n == AVERROR_EXIT ? std::string("no data for 5 s") : ffError(n);
                break;
            }
            if (n > 0)
            {
                appendPipe(pipe, buffer.data(), n);
                total += static_cast<std::uint64_t>(n);
                windowBytes += static_cast<std::uint64_t>(n);
            }
            auto const elapsed = std::chrono::steady_clock::now() - windowStart;
            if (elapsed >= std::chrono::seconds(1))
            {
                double const bps = static_cast<double>(windowBytes) * 8.0 / std::chrono::duration<double>(elapsed).count();
                windowBytes = 0;
                windowStart = std::chrono::steady_clock::now();
                std::lock_guard const lock{pipe.mu};
                pipe.stats.bitrateBps = bps;
                pipe.stats.connected = true;
                shared_->rtmp.bitrateBps = static_cast<std::int64_t>(bps);
                shared_->rtmp.bytes = total;
            }
        }
        avio_closep(&io);
        if (!stop_.load())
        {
            log::warn("rtmp_disconnected", {{"channel", config_.id}, {"server", server}, {"error", lost}});
            failed("connection lost", lost);
        }
        std::lock_guard const lock{pipe.mu};
        pipe.up = false;
        pipe.stats = SrtStats{};
        shared_->rtmp.connected = false;
        shared_->rtmp.bitrateBps = 0;
        shared_->rtmp.bytes = total;
    }
}

int readActive(void* opaque, std::uint8_t* buf, int bufSize)
{
    auto* self = static_cast<IngestPipeline*>(opaque);
    auto& shared = *self->shared_;
    // Blocks until there are bytes. An AVERROR(EAGAIN) here stuck in FFmpeg's AVIOContext
    // (error and eof_reached stay set, it never reads again): the demuxer then returned EAGAIN
    // forever after any gap of 200 ms, also after a reconnect, and the ingest wrote no picture.
    for (;;)
    {
        BytePipe* pipe = &shared.mainPipe;
        if (self->config_.backup.enabled)
        {
            auto const now = monoNowMs();
            if (self->config_.backup.force == "backup")
            {
                shared.active = 1;
            }
            else if (self->config_.backup.force == "main")
            {
                shared.active = 0;
            }
            else
            {
                bool const mainDead = shared.mainPipe.lastMs == 0 || now - shared.mainPipe.lastMs > self->config_.backup.failoverMs;
                bool const backupLive = shared.backupPipe.lastMs != 0 && now - shared.backupPipe.lastMs < self->config_.backup.failoverMs;
                if (shared.active == 0 && mainDead && backupLive)
                {
                    shared.active = 1;
                    shared.mainStableSince = 0;
                    log::warn("srt_failover", {{"channel", self->config_.id}, {"active", "backup"}});
                }
                if (shared.active == 1)
                {
                    bool const mainLive = shared.mainPipe.lastMs != 0 && now - shared.mainPipe.lastMs < 400;
                    if (mainLive)
                    {
                        if (shared.mainStableSince == 0)
                        {
                            shared.mainStableSince = now;
                        }
                        if (now - shared.mainStableSince >= self->config_.backup.failbackMs)
                        {
                            shared.active = 0;
                            log::info("srt_failback", {{"channel", self->config_.id}});
                        }
                    }
                    else
                    {
                        shared.mainStableSince = 0;
                    }
                }
            }
            pipe = shared.active == 1 ? &shared.backupPipe : &shared.mainPipe;
        }
        if (self->stop_.load())
        {
            return AVERROR_EXIT;
        }
        if (shared.restartDemux)
        {
            return AVERROR_EOF;
        }
        std::uint64_t generation = 0;
        {
            std::lock_guard const lock{pipe->mu};
            generation = pipe->generation;
        }
        char const* restart = nullptr;
        if (pipe != shared.readingPipe && shared.readingPipe != nullptr)
        {
            // A failover or failback: the other link's stream has its own PIDs and timestamps,
            // and what it queued while it was not read is old.
            std::lock_guard const lock{pipe->mu};
            pipe->bytes.clear();
            restart = "switch";
        }
        else if (pipe != shared.readingPipe)
        {
            // The first read of this demuxer.
            shared.readingPipe = pipe;
            shared.readingGeneration = generation;
        }
        else if (generation != shared.readingGeneration)
        {
            // The link reconnected (its old bytes were dropped then).
            restart = "reconnect";
        }
        if (restart != nullptr)
        {
            // End this demuxer, so that the stream is probed and decoded from scratch (its PIDs,
            // timestamps and format may all be new).
            log::info("srt_stream_restart",
                {{"channel", self->config_.id}, {"link", pipe == &shared.backupPipe ? "backup" : "main"}, {"reason", restart}});
            shared.restartDemux = true;
            return AVERROR_EOF;
        }
        int const n = pipe->readSome(buf, bufSize, self->stop_, shared.readingGeneration);
        if (n > 0)
        {
            return n;
        }
    }
}

void IngestPipeline::runIo()
{
    ffmpegOnce();
    // Counts the pictures handed to the writer, across demuxer restarts: the writer tells new
    // pictures from old ones by it (restarting at 0 left a slate until it passed the old count).
    std::int64_t frameIndex = 0;
    // Why the stream could not be opened, at most every 5 s; the open is retried.
    std::int64_t lastProbeLog = 0;
    auto const probeFailed = [&](std::string const& reason) {
        auto const now = monoNowMs();
        if (lastProbeLog == 0 || now - lastProbeLog >= 5000)
        {
            lastProbeLog = now;
            log::warn("ingest_probe_failed", {{"channel", config_.id}, {"reason", reason}});
        }
    };
    while (!stop_.load())
    {
        AVFormatContext* fmt = avformat_alloc_context();
        if (fmt == nullptr)
        {
            return;
        }
        int const bufferSize = 64 * 1024;
        auto* avioBuffer = static_cast<std::uint8_t*>(av_malloc(static_cast<std::size_t>(bufferSize)));
        AVIOContext* avio = avio_alloc_context(avioBuffer, bufferSize, 0, this, readActive, nullptr, nullptr);
        fmt->pb = avio;
        fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
        fmt->probesize = 2 * 1024 * 1024;
        fmt->max_analyze_duration = 800000;
        fmt->interrupt_callback.callback = [](void* opaque) { return static_cast<std::atomic<bool>*>(opaque)->load() ? 1 : 0; };
        fmt->interrupt_callback.opaque = &stop_;
        shared_->readingPipe = nullptr;
        shared_->restartDemux = false;
        if (int const opened = avformat_open_input(&fmt, nullptr, nullptr, nullptr); opened < 0)
        {
            if (!stop_.load() && opened != AVERROR_EOF)
            {
                probeFailed(ffError(opened));
            }
            if (avio != nullptr)
            {
                av_freep(&avio->buffer);
                avio_context_free(&avio);
            }
            avformat_free_context(fmt);
            if (stop_.load())
            {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }
        avformat_find_stream_info(fmt, nullptr);
        int programIndex = 0;
        if (config_.program.select == "number")
        {
            for (unsigned i = 0; i < fmt->nb_programs; ++i)
            {
                if (fmt->programs[i]->id == config_.program.number)
                {
                    programIndex = static_cast<int>(i);
                }
            }
        }
        else if (config_.program.select == "name")
        {
            for (unsigned i = 0; i < fmt->nb_programs; ++i)
            {
                AVDictionaryEntry* service = av_dict_get(fmt->programs[i]->metadata, "service_name", nullptr, 0);
                if (service != nullptr && config_.program.serviceName == service->value)
                {
                    programIndex = static_cast<int>(i);
                }
            }
        }
        std::vector<int> streams;
        if (fmt->nb_programs > 0)
        {
            auto* program = fmt->programs[programIndex];
            for (unsigned i = 0; i < program->nb_stream_indexes; ++i)
            {
                streams.push_back(static_cast<int>(program->stream_index[i]));
            }
        }
        else
        {
            for (unsigned i = 0; i < fmt->nb_streams; ++i)
            {
                streams.push_back(static_cast<int>(i));
            }
        }
        int videoStream = -1;
        std::vector<int> audioStreams;
        for (int index : streams)
        {
            auto const type = fmt->streams[index]->codecpar->codec_type;
            if (type == AVMEDIA_TYPE_VIDEO && videoStream < 0)
            {
                if (config_.program.videoPid == 0 || fmt->streams[index]->id == config_.program.videoPid)
                {
                    videoStream = index;
                }
            }
            else if (type == AVMEDIA_TYPE_AUDIO)
            {
                if (config_.program.audioPids.empty() ||
                    std::find(config_.program.audioPids.begin(), config_.program.audioPids.end(), fmt->streams[index]->id) != config_.program.audioPids.end())
                {
                    audioStreams.push_back(index);
                }
            }
        }
        if (videoStream < 0)
        {
            probeFailed("no video stream (" + std::to_string(fmt->nb_streams) + " streams)");
            avformat_close_input(&fmt);
            if (avio != nullptr)
            {
                av_freep(&avio->buffer);
                avio_context_free(&avio);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            continue;
        }

        AVBufferRef* hw = nullptr;
        std::string decoderName;
        bool hardware = false;
        AVCodec const* videoCodec = findVideoDecoder(fmt->streams[videoStream]->codecpar->codec_id, decoderPref_, &decoderName, &hardware);
        // Why NVDEC was wanted (DECODER auto or nvdec) but the CPU decodes.
        std::string fallback = decoderPref_ != "cpu" && !hardware ? "no_nvdec_decoder" : "";
        AVCodecContext* videoCtx = nullptr;
        if (hardware)
        {
            // Every channel shares the GPU's primary context. A context per connection
            // costs device memory, and kernels of different contexts never overlap.
            AVDictionary* options = nullptr;
            av_dict_set(&options, "primary_ctx", "1", 0);
            int const created = av_hwdevice_ctx_create(&hw, AV_HWDEVICE_TYPE_CUDA, nullptr, options, 0);
            av_dict_free(&options);
            if (created < 0)
            {
                hw = nullptr;
                hardware = false;
                videoCodec = avcodec_find_decoder(fmt->streams[videoStream]->codecpar->codec_id);
                decoderName = std::string(avcodec_get_name(fmt->streams[videoStream]->codecpar->codec_id)) + "-cpu";
                fallback = "cuda_unavailable";
            }
        }
        if (videoCodec == nullptr || !openDecoder(&videoCtx, videoCodec, fmt->streams[videoStream]->codecpar, hardware ? hw : nullptr))
        {
            if (hardware)
            {
                fallback = "open_failed";
                hardware = false;
                videoCodec = avcodec_find_decoder(fmt->streams[videoStream]->codecpar->codec_id);
                decoderName = std::string(avcodec_get_name(fmt->streams[videoStream]->codecpar->codec_id)) + "-cpu";
                openDecoder(&videoCtx, videoCodec, fmt->streams[videoStream]->codecpar, nullptr);
            }
        }
        if (videoCtx == nullptr)
        {
            avformat_close_input(&fmt);
            av_buffer_unref(&hw);
            if (avio != nullptr)
            {
                av_freep(&avio->buffer);
                avio_context_free(&avio);
            }
            PipelineStatus failed;
            failed.state = "error";
            failed.error = "video decoder failed to open";
            failed.targetFormat = config_.target.label();
            publish(failed);
            return;
        }
        lastProbeLog = 0;
        log::info("codec_opened",
            {{"channel", config_.id}, {"direction", "ingest"}, {"codec", decoderName}, {"hw", hardware ? "nvdec" : "none"}, {"fallback", fallback}});
        {
            std::lock_guard const lock{shared_->mediaMu};
            shared_->decoder = decoderName;
        }

        struct AudioDec
        {
            int stream = -1;
            AVCodecContext* ctx = nullptr;
            SwrContext* swr = nullptr;
            int index = 0;
        };
        std::vector<AudioDec> audio;
        int audioIndex = 0;
        for (int index : audioStreams)
        {
            AVCodec const* codec = avcodec_find_decoder(fmt->streams[index]->codecpar->codec_id);
            AVCodecContext* ctx = nullptr;
            if (codec == nullptr || !openDecoder(&ctx, codec, fmt->streams[index]->codecpar, nullptr))
            {
                continue;
            }
            AudioDec dec;
            dec.stream = index;
            dec.ctx = ctx;
            dec.index = audioIndex++;
            audio.push_back(dec);
            TrackStatus info;
            info.pid = fmt->streams[index]->id;
            info.codec = avcodec_get_name(fmt->streams[index]->codecpar->codec_id);
            info.layout = std::to_string(fmt->streams[index]->codecpar->ch_layout.nb_channels) + "ch";
            if (AVDictionaryEntry* lang = av_dict_get(fmt->streams[index]->metadata, "language", nullptr, 0))
            {
                info.language = lang->value;
            }
            std::lock_guard const lock{shared_->mediaMu};
            if (static_cast<int>(shared_->audio.size()) <= dec.index)
            {
                shared_->audio.resize(static_cast<std::size_t>(dec.index + 1));
            }
            shared_->audio[static_cast<std::size_t>(dec.index)].info = info;
            shared_->audio[static_cast<std::size_t>(dec.index)].channels = fmt->streams[index]->codecpar->ch_layout.nb_channels;
            shared_->audio[static_cast<std::size_t>(dec.index)].ptsValid = false;
            shared_->audio[static_cast<std::size_t>(dec.index)].aligner = AudioAligner{};
            shared_->audio[static_cast<std::size_t>(dec.index)].aligner.stepNs = static_cast<std::int64_t>(config_.avResyncMs) * 1000000LL;
            shared_->haveOffset = false;
        }

        AVFilterGraph* graph = nullptr;
        AVFilterContext* sourceFilter = nullptr;
        AVFilterContext* sinkFilter = nullptr;
        VideoFormat filteredSource;
        bool haveGraph = false;
        bool graphCuda = false;
        // Nothing to adapt and the decoder gives 8-bit 4:2:0: the graph is skipped and the
        // writer packs the decoded picture straight into the grain.
        bool directPack = false;
        auto const pool = std::make_shared<BufferPool>();
        // GPU copies (GPU_FLOWS): the v210 pictures stay on the GPU.
        auto const devicePool = gpuFlowsOn_ ? cudaconvert::newDevicePool() : nullptr;
        // The graph ends on the GPU and its frames are packed to v210 there.
        bool graphOnGpu = false;
        bool outputInterlaced = false;
        bool gpuPackFailed = false;
        // Frames the writer's queue keeps (set with the graph).
        std::size_t queueFrames = 8;
        // The rate of the frames the queue gets: it also keeps the A/V video delay's frames.
        double queueHz = 0;
        std::int64_t const latencyNs = static_cast<std::int64_t>(config_.syncLatencyMs) * 1000000LL;
        std::int64_t const grainNs = 1000000000LL * config_.target.rate.den / config_.target.rate.num;
        auto const audioOffsetNs = static_cast<std::int64_t>(config_.audioOffsetMs * 1000000.0);
        // The PTS -> TAI mapping follows the earliest frames; late ones are what sync_latency_ms is for.
        PtsMapper mapper;
        mapper.stepNs = std::max<std::int64_t>(40000000, static_cast<std::int64_t>(config_.syncLatencyMs) * 500000LL);
        // TAI arrival of each video packet by its PTS (ns), for the codec delay.
        std::map<std::int64_t, std::int64_t> arrivals;
        std::vector<PtsUnwrap> unwrap;
        AVPacket* packet = av_packet_alloc();
        AVFrame* frame = av_frame_alloc();
        AVFrame* filtered = av_frame_alloc();
        while (!stop_.load())
        {
            int const read = av_read_frame(fmt, packet);
            if (read == AVERROR(EAGAIN))
            {
                continue;
            }
            if (read < 0)
            {
                if (read != AVERROR_EOF && read != AVERROR_EXIT)
                {
                    log::warn("ingest_demux_ended", {{"channel", config_.id}, {"error", ffError(read)}});
                }
                break;
            }
            // The 33-bit MPEG-TS PTS wraps every 26.5 h. FFmpeg undoes that only for a stream that
            // started more than 60 s into the range; here it is undone for every stream.
            if (packet->stream_index >= 0)
            {
                auto const index = static_cast<std::size_t>(packet->stream_index);
                while (unwrap.size() <= index)
                {
                    PtsUnwrap stream;
                    stream.bits = fmt->streams[unwrap.size()]->pts_wrap_bits;
                    unwrap.push_back(stream);
                }
                if (packet->pts != AV_NOPTS_VALUE)
                {
                    packet->pts = unwrap[index].add(packet->pts);
                }
                if (packet->dts != AV_NOPTS_VALUE)
                {
                    packet->dts = unwrap[index].add(packet->dts);
                }
            }
            if (packet->stream_index == videoStream)
            {
                if (packet->pts != AV_NOPTS_VALUE)
                {
                    arrivals[av_rescale_q(packet->pts, fmt->streams[videoStream]->time_base, AVRational{1, 1000000000})] = static_cast<std::int64_t>(taiNowNs());
                    while (arrivals.size() > 256)
                    {
                        arrivals.erase(arrivals.begin());
                    }
                }
                if (avcodec_send_packet(videoCtx, packet) >= 0)
                {
                    while (avcodec_receive_frame(videoCtx, frame) >= 0)
                    {
                        bool const interlaced = (frame->flags & AV_FRAME_FLAG_INTERLACED) != 0;
                        bool const top = (frame->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) != 0;
                        VideoFormat detected;
                        detected.width = frame->width;
                        detected.height = frame->height;
                        detected.interlaced = interlaced;
                        detected.fieldOrder = interlaced ? (top ? "tff" : "bff") : "progressive";
                        AVRational guessed = av_guess_frame_rate(fmt, fmt->streams[videoStream], frame);
                        if (guessed.num <= 0)
                        {
                            guessed = fmt->streams[videoStream]->avg_frame_rate;
                        }
                        detected.rate.num = guessed.num > 0 ? guessed.num : 25;
                        detected.rate.den = guessed.den > 0 ? guessed.den : 1;
                        for (auto const& known : knownRates())
                        {
                            if (known.sameAs(Rate{detected.rate.num, detected.rate.den, known.name}))
                            {
                                detected.rate = known;
                                break;
                            }
                        }
                        if (detected.rate.name.empty())
                        {
                            detected.rate.name = std::to_string(detected.rate.num) + "/" + std::to_string(detected.rate.den);
                        }
                        detected.sarNum = frame->sample_aspect_ratio.num > 0 ? frame->sample_aspect_ratio.num : 1;
                        detected.sarDen = frame->sample_aspect_ratio.den > 0 ? frame->sample_aspect_ratio.den : 1;
                        detected.color = frame->colorspace == AVCOL_SPC_BT470BG || frame->colorspace == AVCOL_SPC_SMPTE170M ? "bt601" : "bt709";
                        if (detected.width != filteredSource.width || detected.height != filteredSource.height || detected.interlaced != filteredSource.interlaced ||
                            !detected.rate.sameAs(filteredSource.rate) || filteredSource.fieldOrder != detected.fieldOrder)
                        {
                            auto const plan = planAdaptation(detected, config_.target, config_.deinterlacer, config_.aspect, config_.scale, config_.sourceScan);
                            auto const timeBase = fmt->streams[videoStream]->time_base;
                            bool built = false;
                            graphCuda = false;
                            graphOnGpu = false;
                            outputInterlaced = plan.output.interlaced;
                            // A source already in the target format needs no step; it also stays on
                            // the GPU (the CUDA chain is just "null") and is packed there.
                            bool const keep = !gpuPackFailed && cudaconvert::available();
                            bool const passthrough = keep && ffmpegFilter(plan, true, true) == "null";
                            if (frame->format == AV_PIX_FMT_CUDA && frame->hw_frames_ctx != nullptr && (cudaFilterChainAvailable(plan) || passthrough))
                            {
                                // When every step runs on CUDA, the frame stays on the GPU and is
                                // packed to v210 there; only the packed picture is downloaded.
                                std::string const desc = ffmpegFilter(plan, true, keep);
                                bool const onGpu = keep && desc.find("hwdownload") == std::string::npos;
                                int const graphError = configureFilterGraph(&graph, &sourceFilter, &sinkFilter, frame, timeBase, detected.sarNum, detected.sarDen, desc,
                                    true, onGpu ? AV_PIX_FMT_CUDA : AV_PIX_FMT_YUV422P10LE);
                                built = graphError >= 0;
                                if (built)
                                {
                                    graphCuda = true;
                                    graphOnGpu = onGpu;
                                    log::info("adapter_configured",
                                        {{"channel", config_.id}, {"plan", plan.summary}, {"cuda", "true"}, {"v210", onGpu ? "gpu" : "cpu"}});
                                }
                                else
                                {
                                    log::info("cuda_filter_fallback", {{"channel", config_.id}, {"graph", desc}, {"error", ffError(graphError)}});
                                }
                            }
                            AVFrame* probe = nullptr;
                            AVFrame* sample = frame;
                            if (!built && frame->format == AV_PIX_FMT_CUDA)
                            {
                                probe = av_frame_alloc();
                                if (probe != nullptr && av_hwframe_transfer_data(probe, frame, 0) >= 0)
                                {
                                    probe->pts = frame->pts;
                                    probe->sample_aspect_ratio = frame->sample_aspect_ratio;
                                    sample = probe;
                                }
                                else
                                {
                                    av_frame_free(&probe);
                                }
                            }
                            if (!built && sample->format != AV_PIX_FMT_CUDA)
                            {
                                std::string desc = ffmpegFilter(plan, false);
                                if (detected.interlaced)
                                {
                                    desc = std::string("setfield=") + (detected.fieldOrder == "bff" ? "bff" : "tff") + "," + desc;
                                }
                                int const graphError = configureFilterGraph(&graph, &sourceFilter, &sinkFilter, sample, timeBase, detected.sarNum, detected.sarDen, desc, false,
                                    AV_PIX_FMT_YUV422P10LE);
                                built = graphError >= 0;
                                graphCuda = false;
                                if (!built)
                                {
                                    log::error("filter_graph_failed", {{"channel", config_.id}, {"graph", desc}, {"error", ffError(graphError)}});
                                }
                                else
                                {
                                    log::info("adapter_configured", {{"channel", config_.id}, {"plan", plan.summary}, {"cuda", "false"}});
                                }
                            }
                            else if (!built)
                            {
                                log::error("filter_graph_failed", {{"channel", config_.id}, {"reason", "cuda_download"}});
                            }
                            av_frame_free(&probe);
                            haveGraph = built;
                            directPack = built && !graphCuda && frame->format == AV_PIX_FMT_YUV420P && frame->color_range != AVCOL_RANGE_JPEG &&
                                         ffmpegFilter(plan, false) == "format=yuv422p10le";
                            filteredSource = detected;
                            // The synchroniser shows frames sync_latency_ms old: the queue keeps those
                            // and 100 ms more (decode bursts), at least 8. The adapter gives at most a
                            // frame per source field, or the target's frames.
                            double const frameHz = std::max(detected.fieldHz(), config_.target.fieldHz());
                            queueFrames = std::max<std::size_t>(8, static_cast<std::size_t>(std::ceil((config_.syncLatencyMs + 100) * frameHz / 1000.0)));
                            queueHz = frameHz;
                            std::lock_guard const lock{shared_->mediaMu};
                            shared_->gpuGraph = graphOnGpu;
                            shared_->source = detected;
                            shared_->sourceKnown = true;
                            shared_->sourceFormat = detected.label();
                        }
                        AVFrame* input = frame;
                        AVFrame* transferred = nullptr;
                        if (haveGraph && !graphCuda && frame->format == AV_PIX_FMT_CUDA)
                        {
                            transferred = av_frame_alloc();
                            if (transferred != nullptr && av_hwframe_transfer_data(transferred, frame, 0) >= 0)
                            {
                                transferred->pts = frame->pts;
                                input = transferred;
                            }
                            else
                            {
                                av_frame_free(&transferred);
                                input = nullptr;
                            }
                        }
                        // A converted picture to the writer thread, stamped on the TAI clock.
                        auto const publishPicture = [&](AVFrame const* picture, std::int64_t ptsNs, std::shared_ptr<std::vector<std::uint8_t> const> bytes,
                                                        std::shared_ptr<AVFrame const> yuv, std::shared_ptr<cudaconvert::DeviceV210 const> gpu = nullptr) {
                            auto const now = static_cast<std::int64_t>(taiNowNs());
                            std::int64_t const step = mapper.add(now - ptsNs);
                            if (step != 0)
                            {
                                log::warn("av_resync", {{"channel", config_.id}, {"essence", "video"}, {"jump_ms", std::to_string(step / 1000000)}});
                            }
                            double delayMs = -1;
                            if (auto const arrived = arrivals.find(ptsNs); arrived != arrivals.end())
                            {
                                delayMs = static_cast<double>(now - arrived->second) / 1e6;
                                arrivals.erase(arrivals.begin(), std::next(arrived));
                            }
                            IngestPipeline::Shared::Frame adapted;
                            adapted.width = picture->width;
                            adapted.height = picture->height;
                            adapted.ptsNs = ptsNs + mapper.offsetNs;
                            adapted.index = frameIndex++;
                            adapted.bytes = std::move(bytes);
                            adapted.yuv = std::move(yuv);
                            adapted.gpu = std::move(gpu);
                            adapted.interlaced = outputInterlaced;
                            if (AVFrameSideData* side = av_frame_get_side_data(picture, AV_FRAME_DATA_S12M_TIMECODE))
                            {
                                if (side->size >= 16)
                                {
                                    adapted.timecode = "sei";
                                }
                            }
                            {
                                std::lock_guard const lock{shared_->mediaMu};
                                shared_->ptsOffsetNs = mapper.offsetNs;
                                shared_->mapStepNs += step;
                                if (step != 0)
                                {
                                    ++shared_->videoResyncs;
                                    shared_->videoJumpNs = step;
                                }
                                shared_->haveOffset = true;
                                if (delayMs >= 0)
                                {
                                    shared_->codecDelayMs = shared_->codecDelayMs == 0 ? delayMs : shared_->codecDelayMs * 0.95 + delayMs * 0.05;
                                }
                                shared_->frames.push_back(std::move(adapted));
                                std::size_t const delayFrames = static_cast<std::size_t>(
                                    std::ceil(static_cast<double>(avVideoFrames_.load()) * queueHz * config_.target.rate.den / std::max(1, config_.target.rate.num)));
                                while (shared_->frames.size() > queueFrames + delayFrames)
                                {
                                    shared_->frames.pop_front();
                                }
                                shared_->decoded++;
                                auto const nowMs = monoNowMs();
                                if (shared_->decodeWindowMs == 0)
                                {
                                    shared_->decodeWindowMs = nowMs;
                                }
                                shared_->decodeWindowFrames++;
                                if (nowMs - shared_->decodeWindowMs >= 1000)
                                {
                                    shared_->decodeWindowMs = nowMs;
                                    shared_->decodeWindowFrames = 0;
                                }
                            }
                        };
                        if (haveGraph && directPack && input == frame && frame->format == AV_PIX_FMT_YUV420P && frame->width == filteredSource.width &&
                            frame->height == filteredSource.height)
                        {
                            std::shared_ptr<AVFrame const> const yuv(av_frame_clone(frame), [](AVFrame const* done) {
                                auto* f = const_cast<AVFrame*>(done);
                                av_frame_free(&f);
                            });
                            publishPicture(frame, av_rescale_q(frame->pts, fmt->streams[videoStream]->time_base, AVRational{1, 1000000000}), nullptr, yuv);
                        }
                        else if (haveGraph && input != nullptr)
                        {
                            input->pts = frame->pts;
                            if (av_buffersrc_add_frame_flags(sourceFilter, input, AV_BUFFERSRC_FLAG_KEEP_REF) >= 0)
                            {
                                while (av_buffersink_get_frame(sinkFilter, filtered) >= 0)
                                {
                                    std::int64_t const ptsNs = av_rescale_q(filtered->pts, av_buffersink_get_time_base(sinkFilter), AVRational{1, 1000000000});
                                    std::shared_ptr<cudaconvert::DeviceV210 const> device;
                                    if (graphOnGpu && devicePool != nullptr && !gpuFlowsFailed_.load())
                                    {
                                        // GPU copies: packed on the GPU and left there.
                                        double gpuMs = 0;
                                        device = cudaconvert::toV210Device(filtered, outputInterlaced, devicePool, &gpuMs);
                                        if (device == nullptr)
                                        {
                                            log::error("gpu_flow_convert_failed", {{"channel", config_.id}});
                                            gpuFlowsFailed_ = true;
                                        }
                                        else
                                        {
                                            std::lock_guard const lock{shared_->mediaMu};
                                            shared_->gpuConvertMs = shared_->gpuConvertMs == 0 ? gpuMs : shared_->gpuConvertMs * 0.95 + gpuMs * 0.05;
                                        }
                                    }
                                    if (device != nullptr)
                                    {
                                        publishPicture(filtered, ptsNs, nullptr, nullptr, std::move(device));
                                        av_frame_unref(filtered);
                                        continue;
                                    }
                                    auto packed = pool->acquire();
                                    if (graphOnGpu)
                                    {
                                        if (!cudaconvert::toV210(filtered, outputInterlaced, *packed))
                                        {
                                            // Rebuild on the next frame with the CPU conversion.
                                            log::error("gpu_v210_failed", {{"channel", config_.id}});
                                            gpuPackFailed = true;
                                            filteredSource = VideoFormat{};
                                            packed.reset();
                                        }
                                    }
                                    else
                                    {
                                        packV210(filtered, *packed);
                                    }
                                    publishPicture(filtered, ptsNs, std::move(packed), nullptr);
                                    av_frame_unref(filtered);
                                }
                            }
                        }
                        av_frame_free(&transferred);
                        av_frame_unref(frame);
                    }
                }
            }
            else
            {
                for (auto& dec : audio)
                {
                    if (packet->stream_index != dec.stream)
                    {
                        continue;
                    }
                    if (avcodec_send_packet(dec.ctx, packet) < 0)
                    {
                        break;
                    }
                    while (avcodec_receive_frame(dec.ctx, frame) >= 0)
                    {
                        int const channels = frame->ch_layout.nb_channels > 0 ? frame->ch_layout.nb_channels : 2;
                        if (dec.swr == nullptr)
                        {
                            AVChannelLayout inLayout = frame->ch_layout;
                            AVChannelLayout outLayout;
                            av_channel_layout_default(&outLayout, channels);
                            if (swr_alloc_set_opts2(&dec.swr, &outLayout, AV_SAMPLE_FMT_FLT, 48000, &inLayout, static_cast<AVSampleFormat>(frame->format), frame->sample_rate, 0,
                                    nullptr) < 0)
                            {
                                dec.swr = nullptr;
                            }
                            else
                            {
                                // The default engine (soxr has no swr_set_compensation), always
                                // resampling, also 48 to 48 kHz, so the aligner's speed applies
                                // without re-initialising the context. 64 taps keep 48 kHz flat
                                // to 21 kHz (32: -0.36 dB there).
                                av_opt_set_int(dec.swr, "flags", SWR_FLAG_RESAMPLE, 0);
                                av_opt_set_int(dec.swr, "filter_size", 64, 0);
                                if (swr_init(dec.swr) < 0)
                                {
                                    swr_free(&dec.swr);
                                }
                            }
                            av_channel_layout_uninit(&outLayout);
                        }
                        if (dec.swr != nullptr)
                        {
                            int const outCount = swr_get_out_samples(dec.swr, frame->nb_samples) + 64;
                            std::vector<float> converted(static_cast<std::size_t>(outCount * channels));
                            std::uint8_t* outPlanes[1] = {reinterpret_cast<std::uint8_t*>(converted.data())};
                            std::uint8_t const* inPlanes[8] = {};
                            for (int plane = 0; plane < 8; ++plane)
                            {
                                inPlanes[plane] = frame->extended_data[plane];
                            }
                            int const got = swr_convert(dec.swr, outPlanes, outCount, inPlanes, frame->nb_samples);
                            double speed = 0;
                            if (got > 0)
                            {
                                std::lock_guard const lock{shared_->mediaMu};
                                auto& queue = shared_->audio[static_cast<std::size_t>(dec.index)];
                                queue.channels = channels;
                                // The stream often says 0 channels until the first frame is decoded (AAC in TS).
                                queue.info.layout = std::to_string(channels) + "ch";
                                // The writer lines the queue up with the video by these stamps.
                                std::int64_t const pts = frame->pts != AV_NOPTS_VALUE ? frame->pts : frame->best_effort_timestamp;
                                std::int64_t const duration = static_cast<std::int64_t>(got) * 1000000000LL / 48000;
                                std::int64_t const startNs =
                                    pts != AV_NOPTS_VALUE ? av_rescale_q(pts, fmt->streams[dec.stream]->time_base, AVRational{1, 1000000000}) : queue.endPtsNs;
                                if (queue.aligner.aligned && shared_->haveOffset)
                                {
                                    // Its first sample is due when the writer's grain reaches it: TAI of its
                                    // PTS + sync_latency_ms + the video's phase on the grid (VideoPhase) - a
                                    // grain (+ audio_offset_ms).
                                    std::int64_t const phaseNs = shared_->videoPhaseNs >= 0 ? shared_->videoPhaseNs : grainNs / 2;
                                    std::int64_t const avDelayNs = avAudioSamples_.load() * 1000000000LL / 48000;
                                    std::int64_t const dueNs = startNs + shared_->ptsOffsetNs + latencyNs + phaseNs - grainNs + audioOffsetNs + avDelayNs;
                                    queue.lateNs = std::max(queue.lateNs, static_cast<std::int64_t>(taiNowNs()) - dueNs);
                                }
                                if (queue.ptsValid && !queue.samples.empty())
                                {
                                    // A gap in the source's audio (a sender that skipped, lost packets): silence in
                                    // its place, so the queued samples keep their times.
                                    queue.samples.insert(queue.samples.end(), static_cast<std::size_t>(gapSamples(startNs - queue.endPtsNs) * channels), 0.f);
                                }
                                queue.samples.insert(queue.samples.end(), converted.begin(), converted.begin() + static_cast<std::ptrdiff_t>(got * channels));
                                queue.missing = false;
                                queue.lastMs = monoNowMs();
                                queue.endPtsNs = startNs + duration;
                                queue.ptsValid = queue.ptsValid || pts != AV_NOPTS_VALUE;
                                speed = queue.aligner.speed;
                            }
                            // From the next frame on, the aligner's speed: over 2^20 output samples
                            // (re-armed with every frame) that many fewer (faster) or more.
                            int const distance = 1 << 20;
                            swr_set_compensation(dec.swr, static_cast<int>(std::lround(-speed * distance)), distance);
                        }
                        av_frame_unref(frame);
                    }
                }
            }
            av_packet_unref(packet);
        }
        for (auto& dec : audio)
        {
            swr_free(&dec.swr);
            avcodec_free_context(&dec.ctx);
        }
        avfilter_graph_free(&graph);
        avcodec_free_context(&videoCtx);
        av_buffer_unref(&hw);
        av_frame_free(&filtered);
        av_frame_free(&frame);
        av_packet_free(&packet);
        avformat_close_input(&fmt);
        if (avio != nullptr)
        {
            av_freep(&avio->buffer);
            avio_context_free(&avio);
        }
    }
}

void IngestPipeline::runClock()
{
    std::unique_ptr<MxlVideoWriter> video;
    std::vector<std::unique_ptr<MxlAudioWriter>> audioWriters;
    try
    {
        if (domain_)
        {
            video = std::make_unique<MxlVideoWriter>(*domain_, videoFlow_, config_.label + " video", config_.label + ":Video", config_.target);
            for (std::size_t i = 0; i < audioFlows_.size() && i < config_.audioOutputs.size(); ++i)
            {
                audioWriters.push_back(std::make_unique<MxlAudioWriter>(*domain_, audioFlows_[i], config_.label + " audio " + std::to_string(i + 1),
                    config_.label + ":Audio " + std::to_string(i + 1), config_.audioOutputs[i].channels));
            }
        }
    }
    catch (std::exception const& ex)
    {
        PipelineStatus failed;
        failed.state = "error";
        failed.error = ex.what();
        failed.targetFormat = config_.target.label();
        publish(failed);
        return;
    }
    // The video flow's GPU copy (GPU_FLOWS): made with the first picture on the GPU, destroyed
    // before the flow writer.
    std::unique_ptr<GpuFlowWriter> gpu;
    FrameSynchroniser sync(static_cast<std::int64_t>(config_.syncLatencyMs) * 1000000LL, static_cast<std::int64_t>(config_.holdMs) * 1000000LL);
    auto const slate = renderSlate(config_.target.width, config_.target.height, config_.label, config_.lossMode != "black");
    auto const black = renderSlate(config_.target.width, config_.target.height, config_.label, false);
    std::uint64_t index = grainIndexNow(config_.target.rate);
    std::uint64_t repeats = 0;
    std::uint64_t drops = 0;
    std::uint64_t frames = 0;
    std::int64_t lastJpeg = 0;
    // Audio drift: the first track's resampling speed (samples dropped + or inserted - per sample
    // written, ppm), averaged over about a minute. Steps are re-alignments, not drift, and so are
    // the first 10 s after one, which remove the error it left.
    double drift = 0;
    std::int64_t alignedSamples = 0;
    // Audio re-anchors (AudioAligner::resynced) of all tracks, and the last one's size (ns).
    std::uint64_t audioResyncs = 0;
    std::int64_t audioJumpNs = 0;
    std::uint64_t videoResyncs = 0;
    std::int64_t videoJumpNs = 0;
    // When the synchroniser shows a frame after its mapped time + sync latency (VideoPhase).
    VideoPhase phase;
    // MXL interlaced flows: one grain per field (see the video write below).
    bool const fieldGrains = config_.target.interlaced;
    bool const topFieldFirst = config_.target.fieldOrder != "bff";
    while (!stop_.load())
    {
        std::uint64_t const nowIndex = grainIndexNow(config_.target.rate);
        if (nowIndex < index)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        if (nowIndex > index + 8)
        {
            index = nowIndex;
        }
        std::vector<SourceFrame> stamps;
        Shared::Frame chosen;
        bool haveChosen = false;
        std::string sourceFormat;
        std::string decoder;
        int const samples = samplesPerGrain(static_cast<std::int64_t>(index), config_.target.rate.num, config_.target.rate.den);
        std::vector<Shared::AudioQ> audioCopy;
        bool failover = false;
        SrtStats srtStats;
        RtmpStatus rtmpStatus;
        ConnectFailure connectFailure;
        std::string peer;
        double decodeFps = 0;
        double codecDelayMs = 0;
        double gpuConvertMs = 0;
        bool gpuGraph = false;
        bool sourceKnown = false;
        std::int64_t videoHoldNs = 0;
        {
            std::lock_guard const lock{shared_->mediaMu};
            for (auto const& frame : shared_->frames)
            {
                stamps.push_back(SourceFrame{frame.index, frame.ptsNs});
            }
            sourceFormat = shared_->sourceFormat;
            decoder = shared_->decoder;
            // Line each audio queue up with the video: its first sample plays at the time its PTS
            // maps to plus the sync latency, plus the phase the synchroniser shows the frames with
            // on the output grid (VideoPhase; half a grain until a frame was shown). Without a
            // video mapping the queue is held at the sync latency.
            auto const outputNs = static_cast<std::int64_t>(grainTimeNs(config_.target.rate, index));
            auto const grainNs = static_cast<std::int64_t>(grainTimeNs(config_.target.rate, index + 1)) - outputNs;
            std::int64_t const latencyNs = static_cast<std::int64_t>(config_.syncLatencyMs) * 1000000LL;
            // audio_offset_ms: + plays the audio later against the video, - earlier.
            auto const audioOffsetNs = static_cast<std::int64_t>(config_.audioOffsetMs * 1000000.0);
            // The video mapping stepped (PtsMapper): the queued audio moves with the video at once,
            // + later (silence before it), - earlier (its head dropped).
            std::int64_t const mapStep = mapShiftSamples(shared_->mapStepNs);
            shared_->mapStepNs = 0;
            // av.audio_delay_ms (and the video delay's excess): the audio plays that much later. A
            // change moves the queued audio at once (silence before it, or its head dropped), so the
            // aligner sees no error from it.
            std::int64_t const avDelaySamples = avAudioSamples_.load();
            std::int64_t const avAudioDelayNs = avDelaySamples * 1000000000LL / 48000;
            shared_->videoPhaseNs = phase.valid ? phase.value(grainNs) : -1;
            for (std::size_t q = 0; q < shared_->audio.size(); ++q)
            {
                auto& live = shared_->audio[q];
                std::int64_t const avShift = avDelaySamples - live.avDelaySamples;
                live.avDelaySamples = avDelaySamples;
                if (live.channels <= 0 || live.samples.empty())
                {
                    continue;
                }
                if (avShift > 0 && mapStep != kClearQueue)
                {
                    live.samples.insert(live.samples.begin(), static_cast<std::size_t>(avShift * live.channels), 0.f);
                }
                else if (avShift < 0)
                {
                    auto const queuedNow = static_cast<std::int64_t>(live.samples.size() / static_cast<std::size_t>(live.channels));
                    live.samples.erase(live.samples.begin(), live.samples.begin() + static_cast<std::ptrdiff_t>(std::min(-avShift, queuedNow) * live.channels));
                    if (live.samples.empty())
                    {
                        continue;
                    }
                }
                if (mapStep == kClearQueue)
                {
                    live.samples.clear();
                    continue;
                }
                if (mapStep > 0)
                {
                    live.samples.insert(live.samples.begin(), static_cast<std::size_t>(mapStep * live.channels), 0.f);
                }
                else if (mapStep < 0)
                {
                    auto const queuedNow = static_cast<std::int64_t>(live.samples.size() / static_cast<std::size_t>(live.channels));
                    live.samples.erase(live.samples.begin(), live.samples.begin() + static_cast<std::ptrdiff_t>(std::min(-mapStep, queuedNow) * live.channels));
                    if (live.samples.empty())
                    {
                        continue;
                    }
                }
                auto const queued = static_cast<std::int64_t>(live.samples.size() / static_cast<std::size_t>(live.channels));
                std::int64_t const levelNs = queued * 1000000000LL / 48000;
                std::int64_t headNs = outputNs - levelNs;
                std::int64_t targetNs = outputNs - latencyNs;
                std::int64_t const mappedNs = live.endPtsNs + shared_->ptsOffsetNs - levelNs;
                if (shared_->haveOffset && live.ptsValid && std::llabs(mappedNs - (targetNs - phase.value(grainNs))) < 2000000000LL)
                {
                    headNs = mappedNs;
                    targetNs -= phase.value(grainNs);
                }
                targetNs -= audioOffsetNs + avAudioDelayNs;
                std::int64_t const correction = live.aligner.add(targetNs - headNs, live.lateNs);
                live.lateNs = INT64_MIN;
                if (live.aligner.resynced)
                {
                    ++audioResyncs;
                    audioJumpNs = live.aligner.jumpNs;
                    log::warn("av_resync", {{"channel", config_.id}, {"essence", "audio"}, {"track", std::to_string(q + 1)},
                                               {"jump_ms", std::to_string(live.aligner.jumpNs / 1000000)}});
                }
                if (correction > 0)
                {
                    auto const drop = static_cast<std::ptrdiff_t>(std::min(correction, queued) * live.channels);
                    live.samples.erase(live.samples.begin(), live.samples.begin() + drop);
                }
                else if (correction < 0)
                {
                    live.samples.insert(live.samples.begin(), static_cast<std::size_t>(-correction * live.channels), 0.f);
                }
                if (q == 0)
                {
                    alignedSamples = live.aligner.aligned ? alignedSamples + samples : 0;
                    if (alignedSamples > 48000 * 10)
                    {
                        drift += (live.aligner.speed * 1000000.0 - drift) * samples / (48000.0 * 60.0);
                    }
                }
            }
            audioCopy = shared_->audio;
            videoResyncs = shared_->videoResyncs;
            videoJumpNs = shared_->videoJumpNs;
            videoHoldNs = shared_->audio.empty() ? 0 : std::min<std::int64_t>(shared_->audio[0].aligner.holdNs, 80000000);
            codecDelayMs = shared_->codecDelayMs;
            gpuConvertMs = shared_->gpuConvertMs;
            gpuGraph = shared_->gpuGraph;
            sourceKnown = shared_->sourceKnown;
            auto const now = monoNowMs();
            if (shared_->decodeWindowMs != 0 && now > shared_->decodeWindowMs)
            {
                decodeFps = shared_->decodeWindowFrames * 1000.0 / static_cast<double>(now - shared_->decodeWindowMs + 1);
            }
        }
        {
            std::lock_guard const lock{shared_->mainPipe.mu};
            srtStats = shared_->active == 1 ? shared_->backupPipe.stats : shared_->mainPipe.stats;
            peer = shared_->active == 1 ? shared_->backupPipe.peer : shared_->mainPipe.peer;
            connectFailure = shared_->mainPipe.failures;
            rtmpStatus = shared_->rtmp;
            if (!shared_->mainPipe.up && shared_->active == 0)
            {
                srtStats.connected = false;
            }
        }
        failover = shared_->active == 1;
        // The video waits as long as the first track's audio is held (AudioAligner), up to 80 ms, so
        // lip sync holds while a source sends its audio late; the frame queue keeps 100 ms beyond
        // sync_latency_ms.
        // av.video_delay_ms: the frame of that many frames earlier (stamped that much later).
        auto const avFrames = static_cast<std::uint64_t>(std::max<std::int64_t>(0, avVideoFrames_.load()));
        auto const videoDelayNs = avFrames > index ? 0
                                                   : static_cast<std::int64_t>(grainTimeNs(config_.target.rate, index)) -
                                                         static_cast<std::int64_t>(grainTimeNs(config_.target.rate, index - avFrames));
        auto const decision = sync.choose(static_cast<std::int64_t>(grainTimeNs(config_.target.rate, index)) - videoHoldNs - videoDelayNs, stamps);
        sync.commit(decision);
        if (!decision.slate && !decision.repeat)
        {
            for (auto const& stamp : stamps)
            {
                if (stamp.index == decision.sourceIndex)
                {
                    auto const shownNs = static_cast<std::int64_t>(grainTimeNs(config_.target.rate, index));
                    phase.add(shownNs - videoHoldNs - videoDelayNs - static_cast<std::int64_t>(config_.syncLatencyMs) * 1000000LL - stamp.mappedPtsNs,
                        static_cast<std::int64_t>(grainTimeNs(config_.target.rate, index + 1)) - shownNs);
                    break;
                }
            }
        }
        if (decision.repeat)
        {
            ++repeats;
        }
        drops += static_cast<std::uint64_t>(decision.dropped);
        std::uint8_t const* picture = config_.lossMode == "black" ? black.data() : slate.data();
        std::size_t pictureSize = config_.lossMode == "black" ? black.size() : slate.size();
        std::string timecode;
        if (!decision.slate)
        {
            std::lock_guard const lock{shared_->mediaMu};
            for (auto const& frame : shared_->frames)
            {
                if (frame.index == decision.sourceIndex && (frame.bytes || frame.yuv || frame.gpu))
                {
                    chosen = frame;
                    haveChosen = true;
                    timecode = frame.timecode;
                    if (chosen.bytes)
                    {
                        picture = chosen.bytes->data();
                        pictureSize = chosen.bytes->size();
                    }
                    break;
                }
            }
        }
        // An interlaced MXL flow holds one field per grain at twice the frame rate: frame
        // `index` is grains 2·index (first field: the top one when tff) and 2·index + 1.
        AVFrame const* const yuv =
            haveChosen && chosen.yuv && chosen.yuv->width == config_.target.width && chosen.yuv->height == config_.target.height ? chosen.yuv.get() : nullptr;
        int const width = config_.target.width;
        int const height = config_.target.height;
        auto const stride = v210Stride(width);
        // GPU copies: the first picture on the GPU makes the copy's writer; from then on every
        // grain (also the slate and CPU pictures) goes into the copy, the host grain on demand.
        auto const device = haveChosen ? chosen.gpu : nullptr;
        if (device != nullptr && video && gpu == nullptr && !gpuFlowsFailed_.load())
        {
            gpu = std::make_unique<GpuFlowWriter>(*video, config_.id, gpuFlows_.host == "always");
        }
        bool gpuPath = false;
        if (gpu != nullptr && !gpu->failed())
        {
            gpuPath = gpu->isOpen() || (device != nullptr && gpu->open(device->context));
        }
        // A picture on the GPU that goes to the host grain only (no copy, or it failed).
        std::vector<std::uint8_t> downloaded;
        auto const fromDevice = [&]() {
            if (device != nullptr && downloaded.empty() && cudaconvert::download(*device, downloaded))
            {
                picture = downloaded.data();
                pictureSize = downloaded.size();
            }
        };
        if (device != nullptr && !gpuPath)
        {
            fromDevice();
        }
        for (int part = 0; video && part < (fieldGrains ? 2 : 1); ++part)
        {
            std::uint64_t const grain = fieldGrains ? index * 2 + static_cast<std::uint64_t>(part) : index;
            int const parity = !fieldGrains ? -1 : ((part == 0) == topFieldFirst ? 0 : 1);
            std::size_t const rows = static_cast<std::size_t>(parity < 0 ? height : (height + 1 - parity) / 2);
            if (gpuPath)
            {
                bool const written = device != nullptr ? gpu->writeDevice(grain, *device, parity) : gpu->writeFill(grain, [&](std::uint8_t* dst, std::size_t size) {
                    if (yuv != nullptr)
                    {
                        if (size >= stride * rows)
                        {
                            yuv420ToV210(yuv->data[0], yuv->linesize[0], yuv->data[1], yuv->data[2], yuv->linesize[1], width, height, chosen.interlaced, dst,
                                stride, parity);
                        }
                    }
                    else if (fieldGrains)
                    {
                        if (size >= stride * rows && pictureSize >= v210Size(width, height))
                        {
                            copyV210Field(picture, stride, height, parity, dst);
                        }
                    }
                    else
                    {
                        std::memcpy(dst, picture, std::min(size, pictureSize));
                    }
                });
                if (written)
                {
                    continue;
                }
                // The copy failed: this grain and the next ones go to the host flow only.
                gpuPath = false;
                if (gpu->failed())
                {
                    gpuFlowsFailed_ = true;
                }
                fromDevice();
            }
            if (yuv != nullptr)
            {
                video->writeWith(grain, [&](std::uint8_t* dst, std::size_t size) {
                    if (size >= stride * rows)
                    {
                        yuv420ToV210(yuv->data[0], yuv->linesize[0], yuv->data[1], yuv->data[2], yuv->linesize[1], width, height, chosen.interlaced, dst, stride,
                            parity);
                    }
                });
            }
            else if (fieldGrains)
            {
                video->writeWith(grain, [&](std::uint8_t* dst, std::size_t size) {
                    if (size >= stride * rows && pictureSize >= v210Size(width, height))
                    {
                        copyV210Field(picture, stride, height, parity, dst);
                    }
                });
            }
            else
            {
                video->write(grain, picture, pictureSize, false);
            }
        }
        std::vector<double> meters;
        std::vector<std::string> alarms;
        if (!config_.audioOutputs.empty())
        {
            meters.assign(static_cast<std::size_t>(config_.audioOutputs.front().channels), 0.0);
        }
        std::vector<TrackView> views;
        double fifoMs = 0;
        for (auto& queue : audioCopy)
        {
            bool const stale = queue.lastMs != 0 && monoNowMs() - queue.lastMs > 1000 && queue.samples.empty();
            if (stale)
            {
                queue.missing = true;
                alarms.push_back("audio pid " + std::to_string(queue.info.pid) + " missing");
            }
            TrackView view;
            view.channels = queue.channels;
            view.samples = queue.samples.empty() ? nullptr : queue.samples.data();
            view.frames = queue.channels > 0 ? static_cast<int>(queue.samples.size() / static_cast<std::size_t>(queue.channels)) : 0;
            view.missing = queue.samples.empty();
            views.push_back(view);
            if (queue.channels > 0)
            {
                fifoMs = std::max(fifoMs, static_cast<double>(queue.samples.size() / static_cast<std::size_t>(queue.channels)) / 48.0);
            }
        }
        bool consumed = false;
        std::size_t const outputs = std::max<std::size_t>(config_.audioOutputs.size(), audioWriters.empty() ? 0 : 1);
        for (std::size_t out = 0; out < config_.audioOutputs.size(); ++out)
        {
            std::vector<float> mixed(static_cast<std::size_t>(samples * config_.audioOutputs[out].channels), 0.f);
            if (!decision.slate)
            {
                applyMatrix(views, config_.audioOutputs[out], samples, mixed.data());
            }
            if (out < audioWriters.size())
            {
                std::uint64_t const end = static_cast<std::uint64_t>(sampleIndexAtGrain(static_cast<std::int64_t>(index + 1), config_.target.rate.num, config_.target.rate.den));
                audioWriters[out]->write(end, mixed.data(), samples, config_.audioOutputs[out].channels);
            }
            if (out == 0)
            {
                for (int ch = 0; ch < config_.audioOutputs[out].channels && ch < static_cast<int>(meters.size()); ++ch)
                {
                    float peak = 0;
                    for (int frame = 0; frame < samples; ++frame)
                    {
                        peak = std::max(peak, std::fabs(mixed[static_cast<std::size_t>(frame * config_.audioOutputs[out].channels + ch)]));
                    }
                    meters[static_cast<std::size_t>(ch)] = peak;
                }
            }
            if (!decision.slate && !consumed)
            {
                consumed = true;
                std::lock_guard const lock{shared_->mediaMu};
                for (std::size_t q = 0; q < shared_->audio.size(); ++q)
                {
                    auto& live = shared_->audio[q];
                    if (live.channels <= 0)
                    {
                        continue;
                    }
                    int const consume = samples * live.channels;
                    if (static_cast<int>(live.samples.size()) >= consume)
                    {
                        live.samples.erase(live.samples.begin(), live.samples.begin() + consume);
                    }
                    else
                    {
                        live.samples.clear();
                    }
                }
            }
        }
        (void)outputs;
        ++frames;
        if (gpu != nullptr && gpu->failed())
        {
            gpuFlowsFailed_ = true;
        }
        if (monoNowMs() - lastJpeg > 1000 && haveChosen && (!chosen.gpu || !downloaded.empty() || cudaconvert::download(*chosen.gpu, downloaded)))
        {
            std::vector<std::uint8_t> packed;
            if (chosen.gpu)
            {
                packed = downloaded;
            }
            else if (chosen.yuv)
            {
                AVFrame const* f = chosen.yuv.get();
                packed.resize(v210Size(f->width, f->height));
                yuv420ToV210(f->data[0], f->linesize[0], f->data[1], f->data[2], f->linesize[1], f->width, f->height, chosen.interlaced, packed.data(),
                    v210Stride(f->width));
            }
            auto jpeg = encodeJpeg(chosen.yuv || chosen.gpu ? packed.data() : chosen.bytes->data(), chosen.width, chosen.height);
            std::lock_guard const lock{statusMu_};
            status_.jpeg = std::move(jpeg);
            lastJpeg = monoNowMs();
        }
        PipelineStatus status;
        status.state = decision.slate ? (srtStats.connected || shared_->mainPipe.lastMs != 0 ? "no_signal" : "connecting") : "running";
        if (!srtStats.connected && shared_->mainPipe.lastMs == 0 && shared_->backupPipe.lastMs == 0)
        {
            status.state = "connecting";
        }
        status.peer = peer;
        status.srt = srtStats;
        status.rtmp = rtmpStatus;
        status.connectFailure = connectFailure;
        status.sourceFormat = sourceFormat;
        status.targetFormat = config_.target.label();
        status.decoder = decoder;
        status.hasGpuFlow = true;
        status.gpuFlow.convertMs = gpuConvertMs;
        if (gpu != nullptr)
        {
            gpu->status(status.gpuFlow);
        }
        else if (!gpuFlowsOn_ || gpuFlowsFailed_.load())
        {
            status.gpuFlow.state = gpuFlowsOn_ ? "error" : "off";
            status.gpuFlow.reason = gpuFlowsOn_ ? "convert_failed" : gpuFlowsOff_;
        }
        else
        {
            // Until NVDEC gives a picture the copy waits; a CPU decoder (no NVDEC for this
            // codec, or it failed to open) or an adaptation on the CPU leaves it off.
            bool const cpuDecoder = !decoder.empty() && !decoder.ends_with("_cuvid");
            bool const cpuGraph = !cpuDecoder && sourceKnown && !gpuGraph;
            status.gpuFlow.state = cpuDecoder || cpuGraph ? "off" : "waiting";
            status.gpuFlow.reason = cpuDecoder ? "cpu_decoder" : (cpuGraph ? "cpu_adaptation" : "");
        }
        if (status.gpuFlow.host.empty())
        {
            status.gpuFlow.host = gpuFlows_.host;
        }
        status.frames = frames;
        status.repeats = repeats;
        status.drops = drops;
        status.driftPpm = drift;
        status.fifoMs = fifoMs;
        status.avResyncsVideo = videoResyncs;
        status.avResyncsAudio = audioResyncs;
        status.avResyncJumpVideoMs = static_cast<double>(videoJumpNs) / 1e6;
        status.avResyncJumpAudioMs = static_cast<double>(audioJumpNs) / 1e6;
        status.decodeFps = decodeFps;
        status.codecDelayMs = codecDelayMs;
        status.failover = failover;
        status.timecode = timecode;
        status.meters = meters;
        status.alarms = alarms;
        for (auto const& queue : audioCopy)
        {
            status.tracks.push_back(queue.info);
            status.tracks.back().missing = queue.missing;
        }
        status.request = publicRequest(config_, config_.announceAddress.empty() ? primaryIpv4() : config_.announceAddress);
        publish(status);
        ++index;
    }
}

EgressPipeline::EgressPipeline(ChannelConfig config, std::string encoder, DomainFn domains, RouteFn routes, CodedRouteFn codedRoutes, DomainPathFn domainPaths)
    : config_(std::move(config))
    , encoderPref_(std::move(encoder))
    , domains_(std::move(domains))
    , routes_(std::move(routes))
    , codedRoutes_(std::move(codedRoutes))
    , domainPaths_(std::move(domainPaths))
{
    status_.targetFormat = config_.target.label();
    status_.state = "idle";
}

EgressPipeline::~EgressPipeline()
{
    stop();
}

void EgressPipeline::start()
{
    stop_.store(false);
    thread_ = std::thread([this] { run(); });
}

void EgressPipeline::requestStop()
{
    stop_.store(true);
}

void EgressPipeline::stop()
{
    stop_.store(true);
    if (thread_.joinable())
    {
        thread_.join();
    }
}

PipelineStatus EgressPipeline::status() const
{
    std::lock_guard const lock{statusMu_};
    return status_;
}

bool EgressPipeline::mainConnected(SrtLink const& primary) const
{
    return liveFanout_ != nullptr ? liveFanout_->count() > 0 : primary.connected();
}

void EgressPipeline::srtStatus(PipelineStatus& status, SrtLink const& primary) const
{
    status.connectFailure = primary.failures();
    status.hasCallers = config_.srt.mode == "listener";
    status.maxCallers = config_.srt.maxCallers;
    if (liveFanout_ != nullptr)
    {
        status.srt = liveFanout_->stats();
        status.callers = liveFanout_->callers();
        status.callerCounters = liveFanout_->counters();
    }
    else
    {
        status.srt = primary.stats();
        if (status.hasCallers && status.srt.connected && !status.srt.peer.empty())
        {
            // The one peer, as a caller.
            SrtCallerStatus one;
            one.peer = status.srt.peer;
            one.streamId = status.srt.streamId;
            one.connectedAt = status.srt.connectedAt;
            primary.senderStats(&one);
            status.callers.push_back(one);
        }
    }
    status.peer = status.srt.peer;
}

#if LIBAVFORMAT_VERSION_MAJOR >= 61
int writeEgress(void* opaque, std::uint8_t const* buf, int size)
#else
int writeEgress(void* opaque, std::uint8_t* buf, int size)
#endif
{
    auto* self = static_cast<EgressPipeline*>(opaque);
    if (self->liveFanout_ != nullptr)
    {
        self->liveFanout_->send(buf, size);
    }
    else if (self->livePrimary_ != nullptr && self->livePrimary_->connected())
    {
        self->livePrimary_->send(buf, size);
    }
    if (self->liveCopy_ != nullptr && self->liveCopy_->connected())
    {
        self->liveCopy_->send(buf, size);
    }
    return size;
}

void EgressPipeline::run()
{
    ffmpegOnce();
    if (config_.rtmp.enabled())
    {
        runRtmp();
        return;
    }
    SrtLink primary;
    SrtLink duplicate;
    primary.configure(config_.srt, config_.id);
    if (config_.backup.enabled)
    {
        duplicate.configure(config_.backup.endpoint, config_.id + "/copy");
    }
    livePrimary_ = &primary;
    liveCopy_ = &duplicate;
    // A listener for several callers (srt.max_callers > 1): one queue and sender per caller.
    std::unique_ptr<SrtFanout> fanout;
    if (config_.srt.mode == "listener" && config_.srt.maxCallers > 1)
    {
        fanout = std::make_unique<SrtFanout>(primary, config_.srt.maxCallers);
        liveFanout_ = fanout.get();
        log::info("srt_fanout", {{"channel", config_.id}, {"max_callers", std::to_string(config_.srt.maxCallers)},
                                    {"behind_ms", std::to_string(callerBehindMs(config_.srt.latencyMs))}});
    }
    AttemptLimiter limiter;
    std::thread connector([&] {
        int backoff = 1000;
        while (!stop_.load() && !srtInterrupted())
        {
            if (fanout)
            {
                fanout->service(stop_, limiter, 200);
            }
            else if (!primary.connected())
            {
                if (!primary.establish(stop_, limiter))
                {
                    sleepUnlessStopped(stop_, backoff);
                    backoff = std::min(10000, backoff * 2);
                }
                else
                {
                    backoff = 1000;
                }
            }
            else
            {
                primary.rejectPending(limiter);
                sleepUnlessStopped(stop_, 200);
            }
            if (config_.backup.enabled && !duplicate.connected() && !stop_.load())
            {
                duplicate.establish(stop_, limiter);
            }
        }
        if (fanout)
        {
            fanout->closeAll();
        }
        primary.closeAll();
        duplicate.closeAll();
    });

    if (config_.egress.source == "coded")
    {
        runCoded(primary, duplicate);
        stop_.store(true);
        connector.join();
        liveFanout_ = nullptr;
        return;
    }

    auto const slateFrame = renderSlate(config_.target.width, config_.target.height, config_.label, true);
    // Declared before the readers: a reader is released into its domain's instance.
    std::shared_ptr<MxlDomain> openDomain;
    MxlVideoReader videoReader;
    MxlAudioReader audioReader;
    // The activation the readers belong to (domain, flows, generations).
    std::string openRoute;
    std::unique_ptr<MxlSync> sync;
    // Why the next open happens, for its log line.
    std::string openReason = "activation";
    auto nextOpen = std::chrono::steady_clock::time_point{};
    auto nextCheck = std::chrono::steady_clock::time_point{};
    // A flow's head as last seen, when it last moved, and whether its stall was answered by a
    // reopen already (once per stall). [0] video, [1] audio.
    struct HeadWatch
    {
        std::uint64_t head = 0;
        std::chrono::steady_clock::time_point moved;
        bool reopened = false;
        void reset(std::uint64_t now, std::chrono::steady_clock::time_point at)
        {
            head = now;
            moved = at;
        }
        // True once the head has not moved for 1 s and no reopen answered it yet.
        bool stalled(std::uint64_t now, std::chrono::steady_clock::time_point at)
        {
            if (now != head)
            {
                reset(now, at);
                reopened = false;
                return false;
            }
            return !reopened && at - moved >= std::chrono::seconds(1);
        }
    };
    HeadWatch watch[2];
    std::uint64_t reopensRecreated = 0;
    std::uint64_t reopensStalled = 0;
    AVCodecContext* videoEnc = nullptr;
    // NVENC input frames on the GPU (primary CUDA context), when the converter is available.
    AVBufferRef* gpuFrames = nullptr;
    bool gpuConvertFailed = false;
    AVFilterGraph* graph = nullptr;
    AVFilterContext* sourceFilter = nullptr;
    AVFilterContext* sinkFilter = nullptr;
    VideoFormat graphSource;
    // The graph only converts the pixel format: v210 goes straight into `yuv` instead.
    bool plainGraph = false;
    AVFrame* yuv = nullptr;
    // An interlaced source frame woven from its two field grains.
    std::vector<std::uint8_t> woven;
    std::vector<AVCodecContext*> audioEnc;
    AVFormatContext* mux = nullptr;
    AVIOContext* avio = nullptr;
    std::int64_t videoPts = 0;
    bool needKeyframe = true;
    std::uint64_t frames = 0;
    std::uint64_t repeats = 0;
    std::uint64_t drops = 0;
    std::uint64_t lastSource = 0;
    bool haveSource = false;
    // A source grain that is missing, invalid or late repeats the last good frame, up to hold_ms
    // (EgressHold); `held` is that frame, copied when the first grain after it fails.
    EgressHold hold;
    hold.holdNs = static_cast<std::int64_t>(config_.holdMs) * 1000000LL;
    std::vector<std::uint8_t> held;
    bool heldValid = false;
    std::uint64_t heldIndex = 0;
    VideoFormat heldFormat;
    VideoFormat lastFormat;
    bool lastWoven = false;
    std::uint64_t repeatedFrames = 0;
    std::uint64_t slateFrames = 0;
    std::uint64_t audioSilentGrains = 0;
    auto const started = std::chrono::steady_clock::now();
    std::int64_t lastJpeg = 0;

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
        for (auto* ctx : audioEnc)
        {
            avcodec_free_context(&ctx);
        }
        audioEnc.clear();
        avcodec_free_context(&videoEnc);
        av_buffer_unref(&gpuFrames);
        avfilter_graph_free(&graph);
        av_frame_free(&yuv);
    };

    auto ensureEncoder = [&](std::string* error) {
        if (videoEnc != nullptr)
        {
            return true;
        }
        VideoEncoderParams params;
        params.settings = config_.egress;
        params.target = config_.target;
        params.cbrHrd = config_.egress.mux == "cbr";
        OpenedVideoEncoder opened;
        if (!openVideoEncoder(params, encoderPref_, &opened, error, gpuFrames))
        {
            gpuFrames = nullptr;
            return false;
        }
        videoEnc = opened.ctx;
        gpuFrames = opened.gpuFrames;
        std::string const name = opened.name;
        std::string const fallback = opened.fallback;
        bool const nvenc = opened.nvenc;
        status_.encoder = name;
        log::info("codec_opened", {{"channel", config_.id}, {"direction", "egress"}, {"codec", name}, {"hw", nvenc ? "nvenc" : "none"}, {"fallback", fallback}});
        for (auto const& track : config_.egress.audioTracks)
        {
            int const channels = static_cast<int>(track.channels.size());
            std::string audioName;
            std::string audioError;
            AVCodecContext* ctx = openAudioEncoder(track.codec, channels, track.bitrate, track.layout, &audioName, &audioError);
            if (ctx == nullptr && !audioError.starts_with("encoder "))
            {
                log::error("audio_encoder_failed", {{"channel", config_.id}, {"codec", audioName}, {"channels", std::to_string(channels)}, {"error", audioError}});
            }
            audioEnc.push_back(ctx);
        }
        avformat_alloc_output_context2(&mux, nullptr, "mpegts", nullptr);
        auto* videoStream = avformat_new_stream(mux, nullptr);
        avcodec_parameters_from_context(videoStream->codecpar, videoEnc);
        videoStream->time_base = videoEnc->time_base;
        videoStream->id = config_.egress.videoPid;
        for (std::size_t i = 0; i < audioEnc.size(); ++i)
        {
            if (audioEnc[i] == nullptr)
            {
                continue;
            }
            auto* stream = avformat_new_stream(mux, nullptr);
            avcodec_parameters_from_context(stream->codecpar, audioEnc[i]);
            stream->time_base = audioEnc[i]->time_base;
            int const pid = config_.egress.audioTracks[i].pid > 0 ? config_.egress.audioTracks[i].pid : config_.egress.videoPid + 1 + static_cast<int>(i);
            stream->id = pid;
            av_dict_set(&stream->metadata, "language", config_.egress.audioTracks[i].language.c_str(), 0);
        }
        int const avioSize = 1316;
        auto* buffer = static_cast<std::uint8_t*>(av_malloc(static_cast<std::size_t>(avioSize)));
        avio = avio_alloc_context(buffer, avioSize, 1, this, nullptr, writeEgress, nullptr);
        mux->pb = avio;
        mux->flags |= AVFMT_FLAG_CUSTOM_IO | AVFMT_FLAG_FLUSH_PACKETS;
        av_dict_set(&mux->metadata, "service_name", config_.egress.serviceName.c_str(), 0);
        av_dict_set(&mux->metadata, "service_provider", config_.egress.provider.c_str(), 0);
        AVDictionary* opts = nullptr;
        av_dict_set(&opts, "mpegts_service_id", std::to_string(config_.egress.programNumber).c_str(), 0);
        av_dict_set(&opts, "pcr_period", std::to_string(config_.egress.pcrMs).c_str(), 0);
        av_dict_set(&opts, "mpegts_pmt_start_pid", std::to_string(config_.egress.pmtPid).c_str(), 0);
        av_dict_set(&opts, "mpegts_start_pid", std::to_string(config_.egress.videoPid).c_str(), 0);
        av_dict_set(&opts, "mpegts_flags", "resend_headers", 0);
        if (config_.egress.mux == "cbr")
        {
            // The opened encoders' rates: SMPTE 302M sets its own (48000 × channels × 28 bit/s).
            std::int64_t audioBits = 0;
            for (auto const* ctx : audioEnc)
            {
                audioBits += ctx != nullptr ? ctx->bit_rate : 0;
            }
            auto const muxrate = static_cast<std::int64_t>(static_cast<double>(config_.egress.bitrate + audioBits) * 1.08);
            av_dict_set(&opts, "muxrate", std::to_string(muxrate).c_str(), 0);
        }
        if (avformat_write_header(mux, &opts) < 0)
        {
            *error = "MPEG-TS muxer failed to start";
            av_dict_free(&opts);
            return false;
        }
        av_dict_free(&opts);
        return true;
    };

    std::string encoderError;
    if (!ensureEncoder(&encoderError))
    {
        PipelineStatus failed;
        failed.state = "error";
        failed.error = encoderError;
        failed.targetFormat = config_.target.label();
        std::lock_guard const lock{statusMu_};
        status_ = failed;
        stop_.store(true);
        connector.join();
        liveFanout_ = nullptr;
        closeMux();
        return;
    }

    // Replace the placeholder write callback by writing directly after each mux packet
    // through a small local hook stored on the pipeline. The AVIO callback above drops
    // bytes; the explicit send below is the real output. Both stay so the muxer clock
    // never blocks on a disconnected caller.
    std::uint64_t index = grainIndexNow(config_.target.rate);
    std::uint64_t const firstIndex = index;
    std::vector<std::vector<float>> audioFifo(config_.egress.audioTracks.size());
    // Video send time by PTS, for the encoder's delay.
    std::map<std::int64_t, std::chrono::steady_clock::time_point> sentAt;
    double codecDelayMs = 0;
    while (!stop_.load())
    {
        std::uint64_t const nowIndex = grainIndexNow(config_.target.rate);
        if (nowIndex < index)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        if (nowIndex > index + 4)
        {
            index = nowIndex;
        }
        // The PTS follow the output grain's time, so grains skipped by a loop that fell behind leave
        // a gap. A counter ran slow instead, and the receiver mapped the stream later and later.
        videoPts = static_cast<std::int64_t>(index - firstIndex);
        // Waits for the source end at the frame's send deadline, half a grain after its tick (the
        // other half is the encoder's), and for its audio at the next tick: a source that commits
        // late costs a repeated frame, never a skipped output grain.
        std::uint64_t const tickNs = grainTimeNs(config_.target.rate, index);
        std::uint64_t const nextTickNs = grainTimeNs(config_.target.rate, index + 1);
        std::uint64_t const videoDeadlineNs = tickNs + (nextTickNs - tickNs) / 2;
        auto const budget = [](std::uint64_t deadlineNs) -> std::uint64_t {
            std::uint64_t const now = taiNowNs();
            return now < deadlineNs ? deadlineNs - now : 0;
        };
        auto const videoRoute = routes_(true);
        auto const audioRoute = routes_(false);
        // Video and audio are read this many source frames before the output grain's time.
        int const offset = config_.egress.readOffsetGrains + (videoRoute.mirror ? 4 : 0);
        std::string state = "waiting";
        std::uint8_t const* picture = slateFrame.data();
        std::size_t pictureSize = slateFrame.size();
        VideoFormat source = config_.target;
        bool live = false;
        bool const wantAudio = audioRoute.active && !audioRoute.flowId.empty();
        std::string const routeKey = videoRoute.active && !videoRoute.flowId.empty()
                                         ? videoRoute.domainId + "/" + videoRoute.flowId + "#" + std::to_string(videoRoute.generation) + " " +
                                               (wantAudio ? audioRoute.flowId + "#" + std::to_string(audioRoute.generation) : std::string())
                                         : std::string();
        if (routeKey != openRoute)
        {
            // A new activation (also of the same flow) or the first one: a fresh MXL instance and
            // fresh readers, nothing kept from before.
            sync.reset();
            videoReader.close();
            audioReader.close();
            openDomain.reset();
            hold.reset();
            heldValid = false;
            openRoute = routeKey;
            openReason = "activation";
            nextOpen = {};
            watch[0].reopened = false;
            watch[1].reopened = false;
        }
        if (!routeKey.empty())
        {
            auto const now = std::chrono::steady_clock::now();
            // A writer that restarts deletes its flow and creates it again under the same id; a
            // reader keeps the deleted files and sees one frozen grain. Video and audio are checked
            // on their own, 4 times a second.
            if ((videoReader.isOpen() || audioReader.isOpen()) && now >= nextCheck)
            {
                nextCheck = now + std::chrono::milliseconds(250);
                bool videoGone = videoReader.isOpen() && videoReader.replaced();
                bool audioGone = audioReader.isOpen() && audioReader.replaced();
                std::string why = videoGone || audioGone ? "recreated" : "";
                if (why.empty())
                {
                    // A head that stands still for 1 s: a flow re-created under the same inode, or
                    // a writer that paused. Both open flows are opened again, once per stall.
                    bool const videoStalled = videoReader.isOpen() && watch[0].stalled(videoReader.head(), now);
                    bool const audioStalled = audioReader.isOpen() && watch[1].stalled(audioReader.head(), now);
                    if (videoStalled || audioStalled)
                    {
                        why = "stalled";
                        videoGone = videoReader.isOpen();
                        audioGone = audioReader.isOpen();
                        watch[0].reopened = true;
                        watch[1].reopened = true;
                    }
                }
                if (!why.empty())
                {
                    ++(why == "recreated" ? reopensRecreated : reopensStalled);
                    log::warn("mxl_flow_reopen", {{"channel", config_.id}, {"reason", why}, {"video", videoGone ? videoRoute.flowId : ""},
                                                     {"audio", audioGone ? audioRoute.flowId : ""}});
                    sync.reset();
                    if (videoGone)
                    {
                        videoReader.close();
                    }
                    if (audioGone)
                    {
                        audioReader.close();
                    }
                    openReason = why;
                    nextOpen = {};
                }
            }
            bool const needOpen = !videoReader.isOpen() || (wantAudio && !audioReader.isOpen());
            if (needOpen && now >= nextOpen)
            {
                // Missing flows are retried 5 times a second.
                nextOpen = now + std::chrono::milliseconds(200);
                if (!openDomain)
                {
                    bool mirror = false;
                    openDomain = domains_(videoRoute.domainId, &mirror);
                }
                bool opened = false;
                if (openDomain && !videoReader.isOpen() && videoReader.open(*openDomain, videoRoute.flowId))
                {
                    opened = true;
                    watch[0].reset(videoReader.head(), now);
                }
                if (openDomain && videoReader.isOpen() && wantAudio && !audioReader.isOpen() && audioReader.open(*openDomain, audioRoute.flowId))
                {
                    opened = true;
                    watch[1].reset(audioReader.head(), now);
                }
                if (opened)
                {
                    sync.reset();
                    if (audioReader.isOpen())
                    {
                        sync = std::make_unique<MxlSync>(*openDomain);
                        sync->addVideo(videoReader);
                        sync->addAudio(audioReader);
                    }
                    log::info("mxl_flow_open", {{"channel", config_.id}, {"reason", openReason}, {"video", videoRoute.flowId},
                                                   {"audio", audioReader.isOpen() ? audioRoute.flowId : ""}});
                }
            }
            if (videoReader.isOpen())
            {
                source = videoReader.format();
                // An interlaced MXL flow holds one field per grain at twice the frame rate:
                // frame k is grains 2k (first field) and 2k + 1. Indexes below count frames.
                bool const fieldGrains = source.interlaced;
                std::uint64_t head = videoReader.head();
                if (fieldGrains)
                {
                    // The newest frame with both fields written.
                    head = head % 2 == 1 ? head / 2 : (head > 0 ? head / 2 - 1 : 0);
                }
                if (head > static_cast<std::uint64_t>(offset))
                {
                    // MXL grains are indexed by time: take the frame `offset` periods before this
                    // output grain. "Newest minus offset" aliased with the writer's commit (a
                    // repeat and a drop whenever a commit straddled the tick); a source running
                    // later than the offset is still followed.
                    std::uint64_t const due = grainIndexAt(source.rate, grainTimeNs(config_.target.rate, index));
                    std::uint64_t const srcIndex = std::min(due - static_cast<std::uint64_t>(offset), head);
                    Rate fieldRate = source.rate;
                    fieldRate.num *= 2;
                    if (sync)
                    {
                        sync->waitFor(fieldGrains ? grainTimeNs(fieldRate, srcIndex * 2 + 1) : grainTimeNs(source.rate, srcIndex), budget(videoDeadlineNs));
                    }
                    bool invalid = false;
                    std::uint8_t const* grain = nullptr;
                    std::size_t grainSize = 0;
                    // In place: the loop is done with the grain long before the writer comes
                    // round to its slot again.
                    bool haveGrain =
                        videoReader.view(fieldGrains ? srcIndex * 2 : srcIndex, budget(videoDeadlineNs), &grain, &grainSize, &invalid) && !invalid;
                    if (haveGrain && fieldGrains)
                    {
                        auto const stride = v210Stride(source.width);
                        std::size_t const fieldBytes = stride * static_cast<std::size_t>(source.height / 2);
                        std::uint8_t const* second = nullptr;
                        std::size_t secondSize = 0;
                        haveGrain = grainSize >= fieldBytes && videoReader.view(srcIndex * 2 + 1, budget(videoDeadlineNs), &second, &secondSize, &invalid) && !invalid &&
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
                        if (haveSource && srcIndex > lastSource + 1)
                        {
                            drops += srcIndex - lastSource - 1;
                        }
                        else if (haveSource && srcIndex == lastSource)
                        {
                            ++repeats;
                        }
                        lastSource = srcIndex;
                        haveSource = true;
                        lastFormat = source;
                        lastWoven = fieldGrains;
                    }
                    else
                    {
                        state = "no_signal";
                    }
                }
                else
                {
                    state = "waiting";
                }
            }
        }
        if (!routeKey.empty())
        {
            auto const choice = hold.decide(live, static_cast<std::int64_t>(tickNs));
            if (choice == EgressPicture::Repeat && (!heldValid || heldIndex != lastSource))
            {
                // The first grain after the last good one failed: keep a copy of that one (the
                // source's ring may reuse its slot before the hold ends).
                heldValid = false;
                std::uint8_t const* last = nullptr;
                std::size_t lastSize = 0;
                bool lastInvalid = false;
                if (lastWoven && woven.size() == v210Size(lastFormat.width, lastFormat.height))
                {
                    held = woven;
                    heldValid = true;
                }
                else if (!lastWoven && videoReader.isOpen() && videoReader.view(lastSource, 0, &last, &lastSize, &lastInvalid) && !lastInvalid)
                {
                    held.assign(last, last + lastSize);
                    heldValid = true;
                }
                heldIndex = lastSource;
                heldFormat = lastFormat;
            }
            if (choice == EgressPicture::Repeat && heldValid)
            {
                picture = held.data();
                pictureSize = held.size();
                source = heldFormat;
                live = true;
                state = "running";
                ++repeatedFrames;
            }
            else if (choice != EgressPicture::Source)
            {
                ++slateFrames;
            }
        }
        if (!live)
        {
            state = videoRoute.active ? "no_signal" : "waiting";
        }
        if (pictureSize != v210Size(source.width, source.height) && pictureSize != v210Size(config_.target.width, config_.target.height))
        {
            picture = slateFrame.data();
            pictureSize = slateFrame.size();
            source = config_.target;
        }
        if (graph == nullptr || source.width != graphSource.width || source.height != graphSource.height || source.interlaced != graphSource.interlaced)
        {
            avfilter_graph_free(&graph);
            graph = avfilter_graph_alloc();
            auto plan = planAdaptation(source, config_.target, config_.deinterlacer, config_.aspect, config_.scale, "auto");
            std::string desc = ffmpegFilter(plan, false);
            plainGraph = desc == "format=yuv422p10le";
            // NVENC with CUDA input takes NV12 (uploaded below); the CPU encoders take yuv420p.
            bool const toNv12 = videoEnc != nullptr && videoEnc->hw_frames_ctx != nullptr;
            auto const marker = desc.rfind("format=yuv422p10le");
            if (marker != std::string::npos)
            {
                desc.replace(marker, std::string("format=yuv422p10le").size(), toNv12 ? "format=nv12" : "format=yuv420p");
            }
            char args[256];
            std::snprintf(args, sizeof(args), "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=1/1", source.width, source.height, AV_PIX_FMT_YUV422P10LE,
                config_.target.rate.den, config_.target.rate.num);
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
            graphSource = source;
        }
        bool const gpuInput = videoEnc != nullptr && videoEnc->hw_frames_ctx != nullptr;
        bool const sameRaster = source.width == config_.target.width && source.height == config_.target.height &&
                                source.interlaced == config_.target.interlaced && (!source.interlaced || source.fieldOrder == config_.target.fieldOrder);
        AVFrame* encoded = av_frame_alloc();
        AVFrame* raw = nullptr;
        bool haveFrame = false;
        if (gpuInput && sameRaster && !gpuConvertFailed)
        {
            // Nothing to adapt: v210 straight to an NV12 frame on the GPU.
            haveFrame = av_hwframe_get_buffer(videoEnc->hw_frames_ctx, encoded, 0) >= 0 &&
                        cudaconvert::toNv12(picture, source.width, source.height, source.interlaced, encoded);
            if (!haveFrame)
            {
                // From now on convert on the CPU and upload, as for an adapted raster.
                log::error("gpu_nv12_failed", {{"channel", config_.id}});
                gpuConvertFailed = true;
                av_frame_unref(encoded);
            }
        }
        if (!haveFrame && !gpuInput && plainGraph && videoEnc->pix_fmt == AV_PIX_FMT_YUV420P)
        {
            // Nothing to adapt: v210 straight into a 4:2:0 frame (x264 copies it, so the same
            // buffer serves every frame), as the GPU path does.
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
                haveFrame = av_frame_ref(encoded, yuv) >= 0;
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
            raw->pts = videoPts;
            AVFrame* adapted = av_frame_alloc();
            if (graph != nullptr && av_buffersrc_add_frame(sourceFilter, raw) >= 0 && av_buffersink_get_frame(sinkFilter, adapted) >= 0)
            {
                if (gpuInput)
                {
                    haveFrame = av_hwframe_get_buffer(videoEnc->hw_frames_ctx, encoded, 0) >= 0 && av_hwframe_transfer_data(encoded, adapted, 0) >= 0;
                }
                else
                {
                    av_frame_move_ref(encoded, adapted);
                    haveFrame = true;
                }
            }
            av_frame_free(&adapted);
        }
        if (haveFrame)
        {
            encoded->pts = videoPts;
            if (config_.target.interlaced)
            {
                // libx264 takes the field order from the frame; without it the stream says
                // bottom field first.
                encoded->flags |= AV_FRAME_FLAG_INTERLACED;
                if (config_.target.fieldOrder != "bff")
                {
                    encoded->flags |= AV_FRAME_FLAG_TOP_FIELD_FIRST;
                }
            }
            if (liveFanout_ != nullptr && liveFanout_->takeJoined())
            {
                // A new caller starts with a keyframe (the others get one more).
                needKeyframe = true;
            }
            if (needKeyframe && mainConnected(primary))
            {
                encoded->pict_type = AV_PICTURE_TYPE_I;
                encoded->flags |= AV_FRAME_FLAG_KEY;
                needKeyframe = false;
            }
            auto const encodeStart = std::chrono::steady_clock::now();
            sentAt[videoPts] = encodeStart;
            while (sentAt.size() > 64)
            {
                sentAt.erase(sentAt.begin());
            }
            if (avcodec_send_frame(videoEnc, encoded) >= 0)
            {
                AVPacket* packet = av_packet_alloc();
                while (avcodec_receive_packet(videoEnc, packet) >= 0)
                {
                    // The encoder's delay: lookahead, B-frames, NVENC's queue of frames in flight.
                    if (auto const sent = sentAt.find(packet->pts); sent != sentAt.end())
                    {
                        double const delayMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sent->second).count();
                        codecDelayMs = codecDelayMs == 0 ? delayMs : codecDelayMs * 0.95 + delayMs * 0.05;
                        sentAt.erase(sentAt.begin(), std::next(sent));
                    }
                    av_packet_rescale_ts(packet, videoEnc->time_base, mux->streams[0]->time_base);
                    packet->stream_index = 0;
                    av_interleaved_write_frame(mux, packet);
                    if (mux->pb != nullptr)
                    {
                        avio_flush(mux->pb);
                    }
                    if (!mainConnected(primary))
                    {
                        needKeyframe = true;
                    }
                    av_packet_unref(packet);
                }
                av_packet_free(&packet);
            }
            auto const encodeEnd = std::chrono::steady_clock::now();
            double const seconds = std::chrono::duration<double>(encodeEnd - encodeStart).count();
            std::lock_guard const lock{statusMu_};
            status_.encodeLatencySum += seconds;
            status_.encodeLatencyCount++;
            status_.latencyBuckets[static_cast<std::size_t>(latencyBucket(seconds))]++;
        }
        av_frame_free(&encoded);
        av_frame_free(&raw);

        // Every grain feeds the audio encoders, silence while no audio flow is open (a source that
        // restarts, no audio route): without audio packets FFmpeg's interleaver holds the video
        // back (up to 10 s) and the muxer keeps the last audio, which then arrives that late.
        if (!audioEnc.empty())
        {
            int const sampleCount = samplesPerGrain(static_cast<std::int64_t>(index), config_.target.rate.num, config_.target.rate.den);
            // The samples of the video's time, `offset` source frames back: the newest ones are
            // still being written.
            Rate const rate = videoReader.isOpen() ? videoReader.format().rate : config_.target.rate;
            std::uint64_t const end = static_cast<std::uint64_t>(sampleIndexAtGrain(static_cast<std::int64_t>(index + 1), config_.target.rate.num, config_.target.rate.den) -
                                                                 sampleIndexAtGrain(offset, rate.num, rate.den));
            std::vector<float> interleaved;
            if (!audioReader.read(end, sampleCount, std::min<std::uint64_t>(20000000, budget(nextTickNs)), interleaved))
            {
                // Silence for samples the open flow did not have by then (missing, late).
                audioSilentGrains += audioReader.isOpen() ? 1 : 0;
                interleaved.assign(static_cast<std::size_t>(sampleCount * std::max(1, audioReader.channels())), 0.f);
            }
            int const srcChannels = std::max(1, audioReader.channels());
            for (std::size_t t = 0; t < config_.egress.audioTracks.size() && t < audioEnc.size(); ++t)
            {
                if (audioEnc[t] == nullptr)
                {
                    continue;
                }
                auto const& track = config_.egress.audioTracks[t];
                int const channels = static_cast<int>(track.channels.size());
                float const gain = track.mute ? 0.f : static_cast<float>(dbToLinear(track.gainDb));
                // The time (1/48000) of the FIFO's first sample: this grain's first one, minus what
                // is still queued from the grains before.
                std::int64_t pts = sampleIndexAtGrain(videoPts, config_.target.rate.num, config_.target.rate.den) -
                                   static_cast<std::int64_t>(audioFifo[t].size() / static_cast<std::size_t>(channels));
                for (int frame = 0; frame < sampleCount; ++frame)
                {
                    for (int ch = 0; ch < channels; ++ch)
                    {
                        int const src = ch < static_cast<int>(track.channels.size()) ? track.channels[static_cast<std::size_t>(ch)] : 0;
                        float sample = 0;
                        if (src >= 0 && src < srcChannels)
                        {
                            sample = interleaved[static_cast<std::size_t>(frame * srcChannels + src)] * gain;
                        }
                        audioFifo[t].push_back(sample);
                    }
                }
                int const frameSize = audioEnc[t]->frame_size > 0 ? audioEnc[t]->frame_size : sampleCount;
                while (static_cast<int>(audioFifo[t].size()) >= frameSize * channels)
                {
                    AVFrame* aframe = av_frame_alloc();
                    aframe->nb_samples = frameSize;
                    aframe->format = audioEnc[t]->sample_fmt;
                    aframe->sample_rate = 48000;
                    av_channel_layout_copy(&aframe->ch_layout, &audioEnc[t]->ch_layout);
                    av_frame_get_buffer(aframe, 0);
                    // In the encoder's format: a float copy into s16 (MP2) overran the frame and
                    // s32 (SMPTE 302M) took the float bits as integers.
                    auto const format = audioEnc[t]->sample_fmt;
                    packSamples(audioFifo[t].data(), frameSize, channels,
                        SampleLayout{format == AV_SAMPLE_FMT_FLT || format == AV_SAMPLE_FMT_FLTP, av_get_bytes_per_sample(format), av_sample_fmt_is_planar(format) != 0},
                        aframe->extended_data);
                    audioFifo[t].erase(audioFifo[t].begin(), audioFifo[t].begin() + static_cast<std::ptrdiff_t>(frameSize * channels));
                    aframe->pts = pts;
                    pts += frameSize;
                    if (avcodec_send_frame(audioEnc[t], aframe) >= 0)
                    {
                        AVPacket* packet = av_packet_alloc();
                        while (avcodec_receive_packet(audioEnc[t], packet) >= 0)
                        {
                            packet->stream_index = static_cast<int>(t) + 1;
                            av_packet_rescale_ts(packet, audioEnc[t]->time_base, mux->streams[packet->stream_index]->time_base);
                            av_interleaved_write_frame(mux, packet);
                            if (mux->pb != nullptr)
                            {
                                avio_flush(mux->pb);
                            }
                            av_packet_unref(packet);
                        }
                        av_packet_free(&packet);
                    }
                    av_frame_free(&aframe);
                }
            }
        }
        ++frames;
        ++index;
        PipelineStatus status;
        status.state = state;
        status.codecDelayMs = codecDelayMs;
        srtStatus(status, primary);
        status.sourceFormat = source.label();
        status.targetFormat = config_.target.label();
        status.encoder = status_.encoder;
        status.frames = frames;
        status.repeats = repeats;
        status.drops = drops;
        status.flowReopensRecreated = reopensRecreated;
        status.flowReopensStalled = reopensStalled;
        status.repeatedFrames = repeatedFrames;
        status.slateFrames = slateFrames;
        status.audioSilentGrains = audioSilentGrains;
        status.encodeFps = frames / std::max(0.001, std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
        status.encodeLatencyCount = status_.encodeLatencyCount;
        status.encodeLatencySum = status_.encodeLatencySum;
        status.latencyBuckets = status_.latencyBuckets;
        status.failover = config_.backup.enabled && duplicate.connected();
        status.request = publicRequest(config_, config_.announceAddress.empty() ? primaryIpv4() : config_.announceAddress);
        // Once a second. "The first 40 ms of each second" made a loop that had fallen behind
        // (it then runs its grains back to back) encode a thumbnail on every one of them.
        if (monoNowMs() - lastJpeg >= 1000)
        {
            status.jpeg = encodeJpeg(picture, source.width, source.height);
            lastJpeg = monoNowMs();
        }
        {
            std::lock_guard const lock{statusMu_};
            auto const previous = status_.jpeg;
            status_ = status;
            if (status_.jpeg.empty())
            {
                status_.jpeg = previous;
            }
        }
    }
    closeMux();
    connector.join();
    liveFanout_ = nullptr;
}
} // namespace srtgw
