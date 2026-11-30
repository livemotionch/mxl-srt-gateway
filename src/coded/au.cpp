#include "coded/au.hpp"

#include "util/jsonutil.hpp"
#include "util/logging.hpp"
#include "util/uuid.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <sstream>

namespace srtgw::coded
{
namespace
{
void put16(std::uint8_t* p, std::uint16_t v)
{
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
}

void put32(std::uint8_t* p, std::uint32_t v)
{
    for (int i = 0; i < 4; ++i)
    {
        p[i] = static_cast<std::uint8_t>(v >> (8 * i));
    }
}

void put64(std::uint8_t* p, std::uint64_t v)
{
    for (int i = 0; i < 8; ++i)
    {
        p[i] = static_cast<std::uint8_t>(v >> (8 * i));
    }
}

std::uint16_t get16(std::uint8_t const* p)
{
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}

std::uint32_t get32(std::uint8_t const* p)
{
    std::uint32_t v = 0;
    for (int i = 3; i >= 0; --i)
    {
        v = (v << 8) | p[i];
    }
    return v;
}

std::uint64_t get64(std::uint8_t const* p)
{
    std::uint64_t v = 0;
    for (int i = 7; i >= 0; --i)
    {
        v = (v << 8) | p[i];
    }
    return v;
}

std::string str(std::string const& s)
{
    return "\"" + log::jsonEscape(s) + "\"";
}

std::string num(double v)
{
    std::ostringstream out;
    out.precision(15);
    out << v;
    return out.str();
}

// Calls fn(nalType, nalHeaderByte0) for each Annex B NAL unit.
template <typename Fn>
void eachNal(std::uint8_t const* data, std::size_t size, Fn&& fn)
{
    std::size_t i = 0;
    while (i + 3 <= size)
    {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
        {
            std::size_t const at = i + 3;
            if (at < size && fn(data[at]))
            {
                return;
            }
            i = at;
            continue;
        }
        ++i;
    }
}
} // namespace

void packHeader(AuHeader const& header, std::uint8_t* out)
{
    out[0] = 0x4C;
    out[1] = 0x4D;
    out[2] = 0x41;
    out[3] = 0x55;
    put16(out + 4, header.version);
    put16(out + 6, header.flags);
    put64(out + 8, static_cast<std::uint64_t>(header.ptsNs));
    put32(out + 16, header.size);
    put32(out + 20, header.sequence);
    put64(out + 24, 0);
}

bool unpackHeader(std::uint8_t const* data, std::size_t size, AuHeader* out)
{
    if (data == nullptr || size < kHeaderSize || data[0] != 0x4C || data[1] != 0x4D || data[2] != 0x41 || data[3] != 0x55)
    {
        return false;
    }
    AuHeader header;
    header.version = get16(data + 4);
    if (header.version != kVersion)
    {
        return false;
    }
    header.flags = get16(data + 6);
    header.ptsNs = static_cast<std::int64_t>(get64(data + 8));
    header.size = get32(data + 16);
    header.sequence = get32(data + 20);
    *out = header;
    return true;
}

std::int64_t grainRateFor(std::int64_t bitrate, double ausPerSecond)
{
    double const value = 3.0 * (static_cast<double>(std::max<std::int64_t>(0, bitrate)) / 32768.0 + std::max(0.0, ausPerSecond));
    auto rate = static_cast<std::int64_t>(std::ceil(value - 1e-9));
    // MXL needs 2…65536 entries: at least 2 at a 200 ms history.
    return std::clamp<std::int64_t>(rate, 10, 65536);
}

double audioAusPerSecond(std::string const& codec, double frameRate)
{
    if (codec == "aac")
    {
        return 48000.0 / 1024.0;
    }
    if (codec == "mp2")
    {
        return 48000.0 / 1152.0;
    }
    return frameRate;
}

std::string ditFor(std::string const& codec)
{
    if (codec == "h264")
    {
        return kDitH264;
    }
    if (codec == "hevc" || codec == "h265")
    {
        return kDitH265;
    }
    if (codec == "aac")
    {
        return kDitAac;
    }
    if (codec == "mp2")
    {
        return kDitMp2;
    }
    if (codec == "s302m")
    {
        return kDitS302m;
    }
    return {};
}

std::string videoTagJson(VideoTag const& tag)
{
    std::ostringstream out;
    out << "{\"kind\":\"video\",\"dit\":" << str(ditFor(tag.codec)) << ",\"codec\":" << str(tag.codec) << ",\"profile\":" << str(tag.profile)
        << ",\"level\":" << str(tag.level) << ",\"width\":" << tag.width << ",\"height\":" << tag.height << ",\"rate\":" << str(tag.rate)
        << ",\"scan\":" << str(tag.scan) << ",\"bitrate\":" << tag.bitrate << ",\"gop_seconds\":" << num(tag.gopSeconds) << ",\"bframes\":" << tag.bframes << "}";
    return out.str();
}

std::string audioTagJson(AudioTag const& tag)
{
    std::ostringstream out;
    out << "{\"kind\":\"audio\",\"dit\":" << str(ditFor(tag.codec)) << ",\"codec\":" << str(tag.codec) << ",\"layout\":" << str(tag.layout)
        << ",\"channels\":" << tag.channels << ",\"sample_rate\":" << tag.sampleRate << ",\"bitrate\":" << tag.bitrate << ",\"language\":" << str(tag.language)
        << ",\"label\":" << str(tag.label) << ",\"track_id\":" << str(tag.trackId) << "}";
    return out.str();
}

CodedInfo parseCodedTag(std::string const& tagJson)
{
    CodedInfo info;
    info.raw = tagJson;
    std::string error;
    auto const root = json::parse(tagJson, &error);
    if (!error.empty() || !root.is<picojson::object>())
    {
        return info;
    }
    info.kind = json::fieldString(root, "kind");
    info.dit = json::fieldString(root, "dit");
    info.codec = json::fieldString(root, "codec");
    if (info.codec == "h265")
    {
        info.codec = "hevc"; // ditFor() takes both names
    }
    if (info.kind == "video")
    {
        auto& v = info.video;
        v.codec = info.codec;
        v.profile = json::fieldString(root, "profile", v.profile);
        v.level = json::fieldString(root, "level", v.level);
        v.width = json::fieldInt(root, "width", v.width);
        v.height = json::fieldInt(root, "height", v.height);
        v.rate = json::fieldString(root, "rate", v.rate);
        v.scan = json::fieldString(root, "scan", v.scan);
        v.bitrate = json::fieldInt64(root, "bitrate", 0);
        v.gopSeconds = json::fieldDouble(root, "gop_seconds", v.gopSeconds);
        v.bframes = json::fieldInt(root, "bframes", 0);
    }
    else if (info.kind == "audio")
    {
        auto& a = info.audio;
        a.codec = info.codec;
        a.layout = json::fieldString(root, "layout", a.layout);
        a.channels = json::fieldInt(root, "channels", a.channels);
        a.sampleRate = json::fieldInt(root, "sample_rate", a.sampleRate);
        a.bitrate = json::fieldInt64(root, "bitrate", 0);
        a.language = json::fieldString(root, "language", a.language);
        a.label = json::fieldString(root, "label", a.label);
        a.trackId = json::fieldString(root, "track_id", a.trackId);
    }
    else
    {
        info.kind.clear();
    }
    return info;
}

std::string flowDefinition(FlowSpec const& spec)
{
    std::ostringstream out;
    out << "{\"id\":" << str(spec.id) << ",\"format\":\"urn:x-nmos:format:event\",\"label\":" << str(spec.label) << ",\"description\":"
        << str(spec.description.empty() ? spec.label : spec.description) << ",\"grain_rate\":{\"numerator\":" << spec.grainRate
        << ",\"denominator\":1},\"tags\":{\"" << kGroupHintTag << "\":[" << str(spec.group) << "],\"" << kCodedTag << "\":[" << str(spec.codedTag)
        << "]},\"parents\":[]}";
    return out.str();
}

std::string codedTagOf(std::string const& flowDef)
{
    std::string error;
    auto const root = json::parse(flowDef, &error);
    auto const tags = json::field(root, "tags");
    if (!tags)
    {
        return {};
    }
    auto const values = json::fieldStringList(*tags, kCodedTag);
    return values.empty() ? std::string() : values.front();
}

std::string labelOf(std::string const& flowDef)
{
    std::string error;
    return json::fieldString(json::parse(flowDef, &error), "label");
}

std::string seedUuid(std::string const& nmosSeed)
{
    return uuidV5(kUuidNamespaceUrl, nmosSeed);
}

std::string videoFlowId(std::string const& nmosSeed)
{
    return uuidV5(seedUuid(nmosSeed), "/coded/video");
}

std::string audioFlowId(std::string const& nmosSeed, std::string const& trackId)
{
    return uuidV5(seedUuid(nmosSeed), "/coded/audio/" + trackId);
}

bool hasParameterSets(std::uint8_t const* data, std::size_t size, bool hevc)
{
    bool found = false;
    eachNal(data, size, [&](std::uint8_t header) {
        int const type = hevc ? (header >> 1) & 0x3f : header & 0x1f;
        found = hevc ? (type >= 32 && type <= 34) : (type == 7 || type == 8);
        return found;
    });
    return found;
}

bool hasIdr(std::uint8_t const* data, std::size_t size, bool hevc)
{
    bool found = false;
    eachNal(data, size, [&](std::uint8_t header) {
        int const type = hevc ? (header >> 1) & 0x3f : header & 0x1f;
        found = hevc ? (type >= 16 && type <= 23) : type == 5;
        return found;
    });
    return found;
}

void Assembler::reset()
{
    needSync_ = true;
    assembling_ = false;
    expectOffset_ = 0;
    current_ = AccessUnit{};
    haveSequence_ = false;
}

void Assembler::lost()
{
    ++counters_.overruns;
    assembling_ = false;
    needSync_ = true;
}

void Assembler::breakChain()
{
    ++counters_.brokenChains;
    assembling_ = false;
    needSync_ = true;
}

Assembler::Result Assembler::add(Fragment const& fragment, AccessUnit* out)
{
    if (fragment.offset == 0)
    {
        if (assembling_)
        {
            // The previous AU never completed.
            breakChain();
        }
        AuHeader header;
        if (!unpackHeader(fragment.data, fragment.size, &header))
        {
            ++counters_.badHeaders;
            needSync_ = true;
            assembling_ = false;
            return Result::None;
        }
        if (header.size > kMaxAuSize)
        {
            // The header comes from shared memory: never trust it with an allocation.
            ++counters_.badHeaders;
            needSync_ = true;
            assembling_ = false;
            return Result::None;
        }
        if (haveSequence_ && header.sequence != lastSequence_ + 1)
        {
            ++counters_.sequenceGaps;
            needSync_ = true;
        }
        haveSequence_ = true;
        lastSequence_ = header.sequence;
        if (needSync_ && header.sync())
        {
            needSync_ = false;
        }
        current_.header = header;
        current_.dtsNs = fragment.timestamp;
        current_.data.clear();
        if (!needSync_)
        {
            current_.data.reserve(header.size);
            current_.data.assign(fragment.data + kHeaderSize, fragment.data + fragment.size);
        }
        expectOffset_ = static_cast<std::uint32_t>(fragment.size);
        assembling_ = true;
    }
    else
    {
        if (!assembling_)
        {
            // A continuation without its start: lost with an overrun already, or a broken chain.
            if (!needSync_)
            {
                breakChain();
            }
            return Result::None;
        }
        if (fragment.offset != expectOffset_ || fragment.timestamp != current_.dtsNs)
        {
            breakChain();
            return Result::None;
        }
        if (!needSync_)
        {
            current_.data.insert(current_.data.end(), fragment.data, fragment.data + fragment.size);
        }
        expectOffset_ += static_cast<std::uint32_t>(fragment.size);
    }
    if (!fragment.complete)
    {
        return Result::None;
    }
    assembling_ = false;
    if (expectOffset_ != kHeaderSize + current_.header.size)
    {
        breakChain();
        return Result::None;
    }
    if (needSync_)
    {
        ++counters_.dropped;
        return Result::None;
    }
    ++counters_.aus;
    *out = std::move(current_);
    current_ = AccessUnit{};
    return Result::Complete;
}

std::vector<std::pair<std::uint32_t, std::uint32_t>> fragmentPlan(std::size_t total, std::size_t capacity)
{
    std::vector<std::pair<std::uint32_t, std::uint32_t>> plan;
    if (capacity == 0)
    {
        return plan;
    }
    std::size_t offset = 0;
    do
    {
        std::size_t const n = std::min(capacity, total - offset);
        plan.emplace_back(static_cast<std::uint32_t>(offset), static_cast<std::uint32_t>(n));
        offset += n;
    } while (offset < total);
    return plan;
}

void copyEventBytes(std::uint8_t const* header, std::uint8_t const* data, std::size_t dataSize, std::size_t offset, std::size_t size, std::uint8_t* out)
{
    std::size_t done = 0;
    if (offset < kHeaderSize)
    {
        std::size_t const n = std::min(size, kHeaderSize - offset);
        std::memcpy(out, header + offset, n);
        done = n;
    }
    if (done < size)
    {
        std::size_t const from = offset + done - kHeaderSize;
        std::size_t const n = std::min(size - done, dataSize - std::min(dataSize, from));
        if (n > 0)
        {
            std::memcpy(out + done, data + from, n);
        }
    }
}
} // namespace srtgw::coded
