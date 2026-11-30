// mxl-coded-probe: reads an encoded MXL flow (docs/encoded-flows-contract.md §1) and prints its
// access units as JSON lines, then a summary line.
//
// Usage: mxl-coded-probe --domain <dir> --flow <id> [--seconds S] [--count N] [--decode] [--quiet]
//   --decode   decodes every AU with libavcodec (codec from the flow's urn:x-lm:coded/v1.0 tag)
//              and counts frames and errors
//   --quiet    the summary only
//   --dump F   writes the AUs as they are (an elementary stream: Annex B, ADTS, …) to file F
// The summary: {"summary":true, aus, sync, substitute, discontinuity, decoded, decode_errors,
// pts_monotonic, dts_monotonic, fps, sync_interval, ...}. Exit 0 when at least one AU came.

#include "coded/flow.hpp"
#include "media/encode.hpp"
#include "util/logging.hpp"

extern "C"
{
#include <libavcodec/avcodec.h>
}

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <thread>
#include <string>
#include <vector>

using namespace srtgw;

namespace
{
AVCodecID decoderFor(std::string const& codec)
{
    if (codec == "h264")
    {
        return AV_CODEC_ID_H264;
    }
    if (codec == "hevc")
    {
        return AV_CODEC_ID_HEVC;
    }
    if (codec == "aac")
    {
        return AV_CODEC_ID_AAC;
    }
    if (codec == "mp2")
    {
        return AV_CODEC_ID_MP2;
    }
    if (codec == "s302m")
    {
        return AV_CODEC_ID_S302M;
    }
    return AV_CODEC_ID_NONE;
}
} // namespace

int main(int argc, char** argv)
{
    std::string domain;
    std::string flow;
    double seconds = 5;
    long count = 0;
    bool decode = false;
    bool quiet = false;
    std::string dump;
    for (int i = 1; i < argc; ++i)
    {
        std::string const arg = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (arg == "--domain")
        {
            domain = next();
        }
        else if (arg == "--flow")
        {
            flow = next();
        }
        else if (arg == "--seconds")
        {
            seconds = std::atof(next().c_str());
        }
        else if (arg == "--count")
        {
            count = std::atol(next().c_str());
        }
        else if (arg == "--decode")
        {
            decode = true;
        }
        else if (arg == "--quiet")
        {
            quiet = true;
        }
        else if (arg == "--dump")
        {
            dump = next();
        }
        else
        {
            std::cerr << "usage: mxl-coded-probe --domain <dir> --flow <id> [--seconds S] [--count N] [--decode] [--quiet] [--dump file]\n";
            return 2;
        }
    }
    if (domain.empty() || flow.empty())
    {
        std::cerr << "usage: mxl-coded-probe --domain <dir> --flow <id> [--seconds S] [--count N] [--decode] [--quiet] [--dump file]\n";
        return 2;
    }
    log::setLevel("warn");
    ffmpegOnce();
    coded::Reader reader;
    auto const started = std::chrono::steady_clock::now();
    auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(); };
    while (!reader.open(domain, flow))
    {
        if (elapsed() > seconds)
        {
            std::cerr << "flow " << flow << " not found in " << domain << "\n";
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    auto const info = reader.info();
    std::cout << "{\"flow\":\"" << flow << "\",\"label\":\"" << log::jsonEscape(reader.label()) << "\",\"kind\":\"" << info.kind << "\",\"codec\":\"" << info.codec
              << "\",\"dit\":\"" << info.dit << "\",\"tag\":\"" << log::jsonEscape(info.raw) << "\"}" << std::endl;

    std::FILE* dumpFile = dump.empty() ? nullptr : std::fopen(dump.c_str(), "wb");
    AVCodecContext* dec = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    auto openDecoder = [&] {
        avcodec_free_context(&dec);
        AVCodec const* codec = avcodec_find_decoder(decoderFor(info.codec));
        if (codec == nullptr)
        {
            std::cerr << "no decoder for " << info.codec << "\n";
            return;
        }
        dec = avcodec_alloc_context3(codec);
        if (info.codec == "s302m")
        {
            dec->sample_rate = 48000;
        }
        if (avcodec_open2(dec, codec, nullptr) < 0)
        {
            avcodec_free_context(&dec);
        }
    };
    if (decode)
    {
        openDecoder();
    }

    long aus = 0;
    long sync = 0;
    long substitute = 0;
    long discontinuity = 0;
    long parameterSets = 0;
    long syncWithoutParams = 0;
    long reopens = 0;
    long decoded = 0;
    long decodeErrors = 0;
    long decodedSamples = 0;
    bool ptsMonotonic = true;
    bool dtsMonotonic = true;
    std::int64_t firstPts = 0;
    std::int64_t lastPts = 0;
    std::uint64_t lastDts = 0;
    long lastSyncAt = -1;
    std::vector<long> syncIntervals;
    long width = 0;
    long height = 0;
    while (elapsed() < seconds && (count == 0 || aus < count))
    {
        coded::AccessUnit au;
        auto const status = reader.read(100000000, au);
        if (status == coded::Reader::Status::Gone)
        {
            ++reopens;
            while (!reader.open(domain, flow) && elapsed() < seconds)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (!quiet && reader.isOpen())
            {
                std::cout << "{\"reopen\":true,\"t\":" << elapsed() << ",\"tag\":\"" << log::jsonEscape(reader.info().raw) << "\"}\n";
            }
            continue;
        }
        if (status != coded::Reader::Status::Au)
        {
            continue;
        }
        auto const& h = au.header;
        if (aus == 0)
        {
            firstPts = h.ptsNs;
        }
        else
        {
            ptsMonotonic = ptsMonotonic && (h.ptsNs > lastPts || info.kind == "video");
            dtsMonotonic = dtsMonotonic && au.dtsNs >= lastDts;
        }
        if (h.sync())
        {
            ++sync;
            if (lastSyncAt >= 0)
            {
                syncIntervals.push_back(aus - lastSyncAt);
            }
            lastSyncAt = aus;
            if (info.kind == "video" && !h.parameterSets())
            {
                ++syncWithoutParams;
            }
        }
        if (dumpFile != nullptr)
        {
            std::fwrite(au.data.data(), 1, au.data.size(), dumpFile);
        }
        substitute += h.substitute() ? 1 : 0;
        discontinuity += h.discontinuity() ? 1 : 0;
        parameterSets += h.parameterSets() ? 1 : 0;
        int frames = 0;
        if (dec != nullptr)
        {
            if (h.discontinuity() && aus > 0)
            {
                openDecoder();
            }
            packet->data = au.data.data();
            packet->size = static_cast<int>(au.data.size());
            packet->pts = h.ptsNs;
            packet->dts = static_cast<std::int64_t>(au.dtsNs);
            if (avcodec_send_packet(dec, packet) < 0)
            {
                ++decodeErrors;
            }
            while (avcodec_receive_frame(dec, frame) >= 0)
            {
                ++frames;
                if ((frame->decode_error_flags != 0) || (frame->flags & AV_FRAME_FLAG_CORRUPT) != 0)
                {
                    ++decodeErrors;
                }
                width = frame->width;
                height = frame->height;
                decodedSamples += frame->nb_samples;
                av_frame_unref(frame);
            }
            decoded += frames;
            packet->data = nullptr;
            packet->size = 0;
        }
        if (!quiet)
        {
            std::cout << "{\"seq\":" << h.sequence << ",\"pts\":" << h.ptsNs << ",\"dts\":" << au.dtsNs << ",\"size\":" << h.size << ",\"sync\":" << (h.sync() ? 1 : 0)
                      << ",\"ps\":" << (h.parameterSets() ? 1 : 0) << ",\"disc\":" << (h.discontinuity() ? 1 : 0) << ",\"sub\":" << (h.substitute() ? 1 : 0)
                      << ",\"decoded\":" << frames << ",\"t\":" << elapsed() << "}\n";
        }
        lastPts = h.ptsNs;
        lastDts = au.dtsNs;
        ++aus;
    }
    double const span = aus > 1 ? static_cast<double>(lastPts - firstPts) / 1e9 : 0;
    double interval = 0;
    for (long value : syncIntervals)
    {
        interval += static_cast<double>(value);
    }
    interval = syncIntervals.empty() ? 0 : interval / static_cast<double>(syncIntervals.size());
    auto const& c = reader.counters();
    std::cout << "{\"summary\":true,\"aus\":" << aus << ",\"sync\":" << sync << ",\"parameter_sets\":" << parameterSets << ",\"sync_without_parameter_sets\":"
              << syncWithoutParams << ",\"substitute\":" << substitute << ",\"discontinuity\":" << discontinuity << ",\"decoded\":" << decoded
              << ",\"decoded_samples\":" << decodedSamples << ",\"decode_errors\":" << decodeErrors << ",\"width\":" << width << ",\"height\":" << height
              << ",\"pts_monotonic\":" << (ptsMonotonic ? "true" : "false") << ",\"dts_monotonic\":" << (dtsMonotonic ? "true" : "false")
              << ",\"pts_span_s\":" << span << ",\"aus_per_s\":" << (span > 0 ? static_cast<double>(aus - 1) / span : 0) << ",\"sync_interval\":" << interval
              << ",\"overruns\":" << c.overruns << ",\"gaps\":" << c.sequenceGaps << ",\"broken\":" << c.brokenChains << ",\"dropped\":" << c.dropped
              << ",\"reopens\":" << reopens << "}" << std::endl;
    if (dumpFile != nullptr)
    {
        std::fclose(dumpFile);
    }
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&dec);
    return aus > 0 ? 0 : 1;
}
