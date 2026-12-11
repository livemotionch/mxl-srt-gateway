#include "mxl/domain.hpp"
#include "media/slate.hpp"
#include "media/v210.hpp"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>
#include <chrono>
#include <cmath>
#include <vector>

namespace
{
std::atomic<bool> stopping{false};
std::atomic<bool> paused{false};
}

// Writes a short v210 colour-bar flow plus a DC level on channel 0.
// Usage: mxl-srt-flow-writer <domain-dir> <domain-id> <flow-id> <seconds> [audio-flow-id] [marks]
//        [miss-percent] [late-ms]
// The audio flow id defaults to <flow-id>-a. SIGTERM ends it early; the flows are deleted when it
// exits. SIGUSR1 pauses or resumes the writing (the flows stay, their heads stand still).
// "marks": a black picture with three white frames, and silence with a 100 ms 1 kHz tone, both
// starting on each TAI multiple of 5 s (for mxl-srt-avsync-check).
// "tone": a black picture with a white bar 24 pixels wide that moves 6 pixels to the right per
// grain (at 6 × (grain index mod 210)), and a continuous 1 kHz sine on channel 0 and 1.5 kHz on
// channel 1 (0.25 each), both from the TAI sample index: what a reader decodes can be compared
// with what was written, sample by sample (tests/integration/handover.sh).
// SRTGW_WRITER_RATE=50 writes 720p50 instead of 720p25.
// miss-percent: that share of the video grains (pseudo-random, the same every run) is skipped
// (never written), written invalid, or written late-ms (default 120) after its time, a third each,
// as a source under load does (later grains are written on time meanwhile). The audio is always
// written on time.
int main(int argc, char** argv)
{
    if (argc < 5)
    {
        std::cerr << "usage: mxl-srt-flow-writer <domain-dir> <domain-id> <flow-id> <seconds> [audio-flow-id]\n";
        return 2;
    }
    using namespace srtgw;
    std::string const domainDir = argv[1];
    std::string const domainId = argv[2];
    std::string const flowId = argv[3];
    int const seconds = std::atoi(argv[4]);
    std::signal(SIGTERM, [](int) { stopping.store(true); });
    std::signal(SIGUSR1, [](int) { paused.store(!paused.load()); });
    std::string const audioFlowId = argc > 5 ? argv[5] : flowId + "-a";
    bool const marks = argc > 6 && std::string(argv[6]) == "marks";
    bool const tone = argc > 6 && std::string(argv[6]) == "tone";
    int const missPercent = argc > 7 ? std::atoi(argv[7]) : 0;
    int const lateMs = argc > 8 ? std::atoi(argv[8]) : 120;
    // Late grains: index and when to write it.
    std::vector<std::pair<std::uint64_t, std::chrono::steady_clock::time_point>> late;
    std::uint32_t random = 12345;
    VideoFormat format;
    format.width = 1280;
    format.height = 720;
    char const* rateEnv = std::getenv("SRTGW_WRITER_RATE");
    int const fps = rateEnv != nullptr && std::string(rateEnv) == "50" ? 50 : 25;
    format.rate = Rate{fps, 1, std::to_string(fps)};
    try
    {
        MxlDomain domain(domainDir, domainId, 1000000000, true);
        MxlVideoWriter video(domain, flowId, "test video", "test:Video", format);
        MxlAudioWriter audio(domain, audioFlowId, "test audio", "test:Audio 1", 2);
        auto const bars = renderBars(format.width, format.height);
        std::vector<std::uint8_t> dark(v210Size(format.width, format.height));
        std::vector<std::uint8_t> white(dark.size());
        fillV210(dark.data(), format.width, format.height, 64, 512, 512);
        fillV210(white.data(), format.width, format.height, 940, 512, 512);
        std::int64_t const periodSamples = 5 * 48000;
        std::uint64_t index = grainIndexNow(format.rate);
        int const total = std::max(1, seconds) * fps;
        for (int i = 0; i < total && !stopping.load(); ++i)
        {
            if (paused.load())
            {
                while (paused.load() && !stopping.load())
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                // Resumes at the current grain.
                index = grainIndexNow(format.rate);
            }
            // On the grain clock: a writer that runs slow shows as repeats on the egress.
            while (grainIndexNow(format.rate) < index)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            std::vector<std::uint8_t> moving;
            if (tone)
            {
                moving = dark;
                std::size_t const stride = v210Stride(format.width);
                std::size_t const at = static_cast<std::size_t>(index % 210) * 16;
                for (int row = 0; row < format.height; ++row)
                {
                    std::copy_n(white.begin() + static_cast<std::ptrdiff_t>(row * stride + at), 64, moving.begin() + static_cast<std::ptrdiff_t>(row * stride + at));
                }
            }
            auto const& picture = tone ? moving : !marks ? bars : (index % static_cast<std::uint64_t>(5 * fps) < 3 ? white : dark);
            random = random * 1103515245u + 12345u;
            int const roll = static_cast<int>((random >> 16) % 100);
            int const miss = roll < missPercent ? roll % 3 : -1;
            if (miss != 0 && miss != 2)
            {
                video.write(index, picture.data(), picture.size(), miss == 1);
            }
            int const count = samplesPerGrain(static_cast<std::int64_t>(index), fps, 1);
            std::int64_t const first = sampleIndexAtGrain(static_cast<std::int64_t>(index), fps, 1);
            std::vector<float> samples(static_cast<std::size_t>(count * 2), 0.f);
            for (int frame = 0; frame < count; ++frame)
            {
                std::int64_t const inPeriod = (first + frame) % periodSamples;
                if (tone)
                {
                    // Exact phases: 1 kHz repeats every 48 samples, 1.5 kHz every 32.
                    auto const n = static_cast<double>((first + frame) % 96);
                    samples[static_cast<std::size_t>(frame * 2)] = static_cast<float>(0.25 * std::sin(2.0 * 3.14159265358979 * 1000.0 * n / 48000.0));
                    samples[static_cast<std::size_t>(frame * 2 + 1)] = static_cast<float>(0.25 * std::sin(2.0 * 3.14159265358979 * 1500.0 * n / 48000.0));
                    continue;
                }
                samples[static_cast<std::size_t>(frame * 2)] =
                    !marks ? 0.1f : (inPeriod < 4800 ? static_cast<float>(0.25 * std::sin(2.0 * 3.14159265358979 * 1000.0 * static_cast<double>(inPeriod) / 48000.0)) : 0.f);
            }
            std::uint64_t const end = static_cast<std::uint64_t>(sampleIndexAtGrain(static_cast<std::int64_t>(index + 1), fps, 1));
            audio.write(end, samples.data(), count, 2);
            if (miss == 2)
            {
                late.emplace_back(index, std::chrono::steady_clock::now() + std::chrono::milliseconds(lateMs));
            }
            ++index;
            // Until the next grain is due, write the late grains whose time has come.
            while (!stopping.load() && grainIndexNow(format.rate) < index)
            {
                auto const now = std::chrono::steady_clock::now();
                for (auto it = late.begin(); it != late.end();)
                {
                    if (it->second <= now)
                    {
                        auto const& latePicture = !marks ? bars : (it->first % static_cast<std::uint64_t>(5 * fps) < 3 ? white : dark);
                        video.write(it->first, latePicture.data(), latePicture.size(), false);
                        it = late.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
    }
    catch (std::exception const& ex)
    {
        std::cerr << ex.what() << '\n';
        return 1;
    }
    return 0;
}
