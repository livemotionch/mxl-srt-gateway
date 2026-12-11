#include "ops/metrics.hpp"

#include <fstream>
#include <sstream>

namespace srtgw
{
namespace
{
double const kLatencyBounds[] = {0.005, 0.01, 0.02, 0.04, 0.08, 0.16, 0.32, 0.64};

std::string labels(std::string const& id)
{
    return std::string("{channel=\"") + id + "\"}";
}

void gauge(std::ostringstream& out, char const* name, std::string const& id, double value)
{
    out << "mxl_srt_gateway_" << name << labels(id) << " " << value << "\n";
}

void counter(std::ostringstream& out, char const* name, std::string const& id, std::uint64_t value)
{
    out << "mxl_srt_gateway_" << name << labels(id) << " " << value << "\n";
}
} // namespace

int stateCode(std::string const& name)
{
    if (name == "connecting")
    {
        return 1;
    }
    if (name == "waiting")
    {
        return 2;
    }
    if (name == "no_signal")
    {
        return 3;
    }
    if (name == "running")
    {
        return 4;
    }
    if (name == "error")
    {
        return 5;
    }
    return 0;
}

std::string renderMetrics(ProcessMetrics const& metrics)
{
    std::ostringstream out;
    out << "# HELP mxl_srt_gateway_channel_state Channel state 0 idle 1 connecting 2 waiting 3 no_signal 4 running 5 error\n";
    out << "# TYPE mxl_srt_gateway_channel_state gauge\n";
    for (auto const& channel : metrics.channels)
    {
        auto const id = channel.id;
        gauge(out, "channel_state", id, channel.state);
        gauge(out, "srt_rtt_ms", id, channel.srtRttMs);
        counter(out, "srt_pkt_loss_total", id, channel.pktLoss);
        counter(out, "srt_pkt_retrans_total", id, channel.pktRetrans);
        counter(out, "srt_pkt_drop_total", id, channel.pktDrop);
        gauge(out, "srt_bitrate_bps", id, channel.bitrateBps);
        gauge(out, "srt_buffer_ms", id, channel.bufferMs);
        gauge(out, "srt_connected", id, channel.connected);
        counter(out, "srt_connect_failures_total", id, channel.connectFailures);
        counter(out, "video_frames_out_total", id, channel.videoFrames);
        counter(out, "framesync_repeats_total", id, channel.repeats);
        counter(out, "framesync_drops_total", id, channel.drops);
        out << "mxl_srt_gateway_mxl_flow_reopens_total{channel=\"" << id << "\",reason=\"recreated\"} " << channel.flowReopensRecreated << "\n";
        out << "mxl_srt_gateway_mxl_flow_reopens_total{channel=\"" << id << "\",reason=\"stalled\"} " << channel.flowReopensStalled << "\n";
        out << "mxl_srt_gateway_av_resyncs_total{channel=\"" << id << "\",essence=\"video\"} " << channel.avResyncsVideo << "\n";
        out << "mxl_srt_gateway_av_resyncs_total{channel=\"" << id << "\",essence=\"audio\"} " << channel.avResyncsAudio << "\n";
        out << "mxl_srt_gateway_av_resync_jump_ms{channel=\"" << id << "\",essence=\"video\"} " << channel.avResyncJumpVideoMs << "\n";
        out << "mxl_srt_gateway_av_resync_jump_ms{channel=\"" << id << "\",essence=\"audio\"} " << channel.avResyncJumpAudioMs << "\n";
        if (channel.hasAv)
        {
            out << "mxl_srt_gateway_av_delay_ms{channel=\"" << id << "\",essence=\"video\"} " << channel.avVideoDelayMs << "\n";
            out << "mxl_srt_gateway_av_delay_ms{channel=\"" << id << "\",essence=\"audio\"} " << channel.avAudioDelayMs << "\n";
        }
        counter(out, "egress_repeated_frames_total", id, channel.repeatedFrames);
        counter(out, "egress_slate_frames_total", id, channel.slateFrames);
        counter(out, "egress_audio_silent_grains_total", id, channel.audioSilentGrains);
        gauge(out, "audio_drift_ppm", id, channel.audioDriftPpm);
        gauge(out, "audio_fifo_ms", id, channel.audioFifoMs);
        counter(out, "decode_errors_total", id, channel.decodeErrors);
        gauge(out, "decode_fps", id, channel.decodeFps);
        gauge(out, "codec_delay_ms", id, channel.codecDelayMs);
        gauge(out, "encode_fps", id, channel.encodeFps);
        gauge(out, "failover_active", id, channel.failoverActive);
        out << "mxl_srt_gateway_codec_info{channel=\"" << id << "\",decoder=\"" << channel.decoder << "\",encoder=\"" << channel.encoder
            << "\",source=\"" << channel.sourceFormat << "\",target=\"" << channel.targetFormat << "\"} 1\n";
        auto const buckets = channel.encodeLatencyBuckets.size() == 8 ? channel.encodeLatencyBuckets : std::vector<std::uint64_t>(8, 0);
        std::uint64_t cumulative = 0;
        for (std::size_t i = 0; i < 8; ++i)
        {
            cumulative += buckets[i];
            out << "mxl_srt_gateway_encode_latency_seconds_bucket{channel=\"" << id << "\",le=\"" << kLatencyBounds[i] << "\"} " << cumulative << "\n";
        }
        out << "mxl_srt_gateway_encode_latency_seconds_bucket{channel=\"" << id << "\",le=\"+Inf\"} " << channel.encodeLatencyCount << "\n";
        out << "mxl_srt_gateway_encode_latency_seconds_sum{channel=\"" << id << "\"} " << channel.encodeLatencySum << "\n";
        out << "mxl_srt_gateway_encode_latency_seconds_count{channel=\"" << id << "\"} " << channel.encodeLatencyCount << "\n";
        if (channel.hasGpuFlow)
        {
            gauge(out, "gpu_flow_active", id, channel.gpuFlowActive);
            counter(out, "gpu_flow_grains_total", id, channel.gpuFlowGrains);
            out << "mxl_srt_gateway_gpu_flow_host_grains_total{channel=\"" << id << "\",written=\"true\"} " << channel.gpuFlowHostWritten << "\n";
            out << "mxl_srt_gateway_gpu_flow_host_grains_total{channel=\"" << id << "\",written=\"false\"} " << channel.gpuFlowHostSkipped << "\n";
            gauge(out, "gpu_flow_slots", id, channel.gpuFlowSlots);
            counter(out, "gpu_flow_grows_total", id, channel.gpuFlowGrows);
            out << "mxl_srt_gateway_gpu_flow_ms{channel=\"" << id << "\",step=\"convert\"} " << channel.gpuFlowConvertMs << "\n";
            out << "mxl_srt_gateway_gpu_flow_ms{channel=\"" << id << "\",step=\"copy\"} " << channel.gpuFlowCopyMs << "\n";
            out << "mxl_srt_gateway_gpu_flow_ms{channel=\"" << id << "\",step=\"host\"} " << channel.gpuFlowHostMs << "\n";
        }
        if (channel.hasCallers)
        {
            gauge(out, "srt_callers", id, static_cast<double>(channel.callers.size()));
            gauge(out, "srt_max_callers", id, channel.maxCallers);
            auto const& n = channel.callerCounters;
            counter(out, "srt_callers_accepted_total", id, n.accepted);
            counter(out, "srt_callers_rejected_full_total", id, n.rejectedFull);
            out << "mxl_srt_gateway_srt_callers_dropped_total{channel=\"" << id << "\",reason=\"behind\"} " << n.droppedBehind << "\n";
            out << "mxl_srt_gateway_srt_callers_dropped_total{channel=\"" << id << "\",reason=\"lost\"} " << n.droppedLost << "\n";
            for (auto const& c : channel.callers)
            {
                auto const l = std::string("{channel=\"") + id + "\",caller=\"" + c.peer + "\"} ";
                out << "mxl_srt_gateway_srt_caller_rtt_ms" << l << c.rttMs << "\n";
                out << "mxl_srt_gateway_srt_caller_pkt_loss_total" << l << c.pktLoss << "\n";
                out << "mxl_srt_gateway_srt_caller_pkt_retrans_total" << l << c.pktRetrans << "\n";
                out << "mxl_srt_gateway_srt_caller_pkt_drop_total" << l << c.pktDrop << "\n";
                out << "mxl_srt_gateway_srt_caller_bitrate_bps" << l << c.bitrateBps << "\n";
                out << "mxl_srt_gateway_srt_caller_buffer_ms" << l << c.bufferMs << "\n";
                out << "mxl_srt_gateway_srt_caller_queue_ms" << l << c.queueMs << "\n";
                out << "mxl_srt_gateway_srt_caller_connected_seconds" << l << c.connectedS << "\n";
            }
        }
        for (auto const& [stream, upValue] : channel.codedInputs)
        {
            out << "mxl_srt_gateway_egress_coded_input_up{channel=\"" << id << "\",stream=\"" << stream << "\"} " << upValue << "\n";
        }
    }
    out << "mxl_srt_gateway_process_resident_bytes " << metrics.residentBytes << "\n";
    out << "mxl_srt_gateway_process_cpu_seconds " << metrics.cpuSeconds << "\n";
    return out.str();
}

std::string videoCodecHw(std::string const& decoder, std::string const& encoder)
{
    if (decoder.ends_with("_cuvid"))
    {
        return "nvdec";
    }
    if (encoder.ends_with("_nvenc"))
    {
        return "nvenc";
    }
    return decoder.empty() && encoder.empty() ? "" : "none";
}
} // namespace srtgw
