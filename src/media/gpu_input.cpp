#include "media/gpu_input.hpp"

#include <algorithm>
#include <sstream>

namespace srtgw::gpuinput
{
char const* missName(Miss miss)
{
    switch (miss)
    {
    case Miss::NoCopy:
        return "no_copy";
    case Miss::NotReady:
        return "not_ready";
    case Miss::Timeout:
        return "timeout";
    case Miss::TooLate:
        return "too_late";
    case Miss::Stale:
        return "stale";
    case Miss::CheckFailed:
        return "check_failed";
    case Miss::OtherGpu:
        return "other_gpu";
    case Miss::Error:
        return "error";
    }
    return "error";
}

std::string offReason(Eligibility const& e)
{
    if (e.mode != "auto")
    {
        return "gpu_flows_off";
    }
    if (!e.nvenc)
    {
        return "cpu_encoder";
    }
    if (!e.cudaFrames)
    {
        return "no_cuda_frames";
    }
    if (!e.runtimeMissing.empty())
    {
        return e.runtimeMissing;
    }
    if (e.convertFailed)
    {
        return "gpu_convert_failed";
    }
    if (e.fieldGrains)
    {
        return "field_grains";
    }
    if (!e.sameRaster)
    {
        return "adapt";
    }
    return {};
}

std::uint32_t wantedSlots(std::int64_t delayFrames, int readOffsetGrains)
{
    std::int64_t const need = std::max<std::int64_t>(0, delayFrames) + std::max(0, readOffsetGrains) + 4;
    if (need <= 16)
    {
        return 0;
    }
    return static_cast<std::uint32_t>(std::min<std::int64_t>(64, need));
}

bool HostDemand::update(bool miss, std::int64_t nowNs)
{
    bool const was = wanted_;
    if (miss)
    {
        lastMissNs_ = nowNs;
        wanted_ = true;
    }
    else if (wanted_ && nowNs - lastMissNs_ >= holdNs_)
    {
        wanted_ = false;
    }
    return wanted_ != was;
}

void countGpu(Status& s)
{
    ++s.gpuFrames;
    s.path = "gpu";
    s.reason.clear();
}

void countMiss(Status& s, Miss miss)
{
    ++s.fallbacks[static_cast<std::size_t>(miss)];
}

void countHost(Status& s, std::string const& reason)
{
    ++s.hostFrames;
    s.path = "host";
    s.reason = reason;
}

std::string statusJson(Status const& s)
{
    std::ostringstream out;
    out << "{\"gpu_flows\":\"" << s.mode << "\",\"path\":\"" << s.path << "\",\"reason\":\"" << s.reason << "\",\"gpu\":" << s.gpu
        << ",\"host_wanted\":" << (s.hostWanted ? "true" : "false") << ",\"gpu_frames\":" << s.gpuFrames << ",\"host_frames\":" << s.hostFrames
        << ",\"imports\":" << s.imports << ",\"generation\":" << s.generation << ",\"fallbacks\":{";
    for (int i = 0; i < kMisses; ++i)
    {
        out << (i == 0 ? "" : ",") << "\"" << missName(static_cast<Miss>(i)) << "\":" << s.fallbacks[static_cast<std::size_t>(i)];
    }
    out << "}}";
    return out.str();
}

std::string metricsText(Status const& s)
{
    std::ostringstream out;
    out << "# HELP mxl_encoder_video_input_gpu 1 while the video is read from the flow's GPU copy (GPU_FLOWS), 0 on host grains\n";
    out << "# TYPE mxl_encoder_video_input_gpu gauge\n";
    out << "mxl_encoder_video_input_gpu " << (s.path == "gpu" ? 1 : 0) << "\n";
    out << "# HELP mxl_encoder_video_input_info The video input path and, on host grains, why\n";
    out << "# TYPE mxl_encoder_video_input_info gauge\n";
    out << "mxl_encoder_video_input_info{path=\"" << s.path << "\",reason=\"" << s.reason << "\",gpu_flows=\"" << s.mode << "\"} 1\n";
    out << "# HELP mxl_encoder_video_input_frames_total Source grains read, by where they came from\n";
    out << "# TYPE mxl_encoder_video_input_frames_total counter\n";
    out << "mxl_encoder_video_input_frames_total{path=\"gpu\"} " << s.gpuFrames << "\n";
    out << "mxl_encoder_video_input_frames_total{path=\"host\"} " << s.hostFrames << "\n";
    out << "# HELP mxl_encoder_video_gpu_fallbacks_total Grains read from the host after a miss in the GPU copy, by reason\n";
    out << "# TYPE mxl_encoder_video_gpu_fallbacks_total counter\n";
    for (int i = 0; i < kMisses; ++i)
    {
        out << "mxl_encoder_video_gpu_fallbacks_total{reason=\"" << missName(static_cast<Miss>(i)) << "\"} " << s.fallbacks[static_cast<std::size_t>(i)] << "\n";
    }
    out << "# HELP mxl_encoder_video_gpu_imports_total Imports of the GPU copy's memory (first and after a new filler)\n";
    out << "# TYPE mxl_encoder_video_gpu_imports_total counter\n";
    out << "mxl_encoder_video_gpu_imports_total " << s.imports << "\n";
    out << "# HELP mxl_encoder_video_gpu_host_wanted 1 while the encoder asks the writer for host grains (falling back)\n";
    out << "# TYPE mxl_encoder_video_gpu_host_wanted gauge\n";
    out << "mxl_encoder_video_gpu_host_wanted " << (s.hostWanted ? 1 : 0) << "\n";
    return out.str();
}
} // namespace srtgw::gpuinput
