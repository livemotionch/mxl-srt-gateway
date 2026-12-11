#include "coded/flv.hpp"

namespace srtgw::coded
{
bool parseAdts(std::uint8_t const* data, std::size_t size, AdtsHeader* out)
{
    if (data == nullptr || size < 7 || data[0] != 0xFF || (data[1] & 0xF6) != 0xF0)
    {
        return false;
    }
    bool const protectionAbsent = (data[1] & 0x01) != 0;
    AdtsHeader h;
    h.headerBytes = protectionAbsent ? 7 : 9;
    h.objectType = ((data[2] >> 6) & 0x03) + 1;
    h.frequencyIndex = (data[2] >> 2) & 0x0F;
    h.channelConfig = ((data[2] & 0x01) << 2) | ((data[3] >> 6) & 0x03);
    h.frameBytes = ((data[3] & 0x03) << 11) | (data[4] << 3) | ((data[5] >> 5) & 0x07);
    // One raw data block per frame (the encoder's); more than one is not split here.
    int const blocks = (data[6] & 0x03) + 1;
    if (blocks != 1 || h.frameBytes < h.headerBytes || static_cast<std::size_t>(h.frameBytes) > size || adtsSampleRate(h.frequencyIndex) == 0)
    {
        return false;
    }
    if (out != nullptr)
    {
        *out = h;
    }
    return true;
}

std::vector<std::uint8_t> audioSpecificConfig(AdtsHeader const& adts)
{
    unsigned const value = (static_cast<unsigned>(adts.objectType) << 11) | (static_cast<unsigned>(adts.frequencyIndex) << 7) |
                           (static_cast<unsigned>(adts.channelConfig) << 3);
    return {static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value & 0xFF)};
}

int adtsSampleRate(int frequencyIndex)
{
    static constexpr int kRates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
    return frequencyIndex >= 0 && frequencyIndex < 13 ? kRates[frequencyIndex] : 0;
}

std::vector<std::uint8_t> annexBParameterSets(std::string const& codec, std::uint8_t const* data, std::size_t size)
{
    bool const hevc = codec == "hevc" || codec == "h265";
    std::vector<std::uint8_t> out;
    if (data == nullptr)
    {
        return out;
    }
    // Start code positions (3- or 4-byte), and where each NAL's payload begins.
    struct Nal
    {
        std::size_t start; // of the start code
        std::size_t payload;
    };
    std::vector<Nal> nals;
    for (std::size_t i = 0; i + 3 <= size;)
    {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
        {
            std::size_t const start = i > 0 && data[i - 1] == 0 ? i - 1 : i;
            nals.push_back({start, i + 3});
            i += 3;
        }
        else
        {
            ++i;
        }
    }
    for (std::size_t n = 0; n < nals.size(); ++n)
    {
        std::size_t const payload = nals[n].payload;
        std::size_t end = n + 1 < nals.size() ? nals[n + 1].start : size;
        if (payload >= end)
        {
            continue;
        }
        bool parameterSet = false;
        if (hevc)
        {
            int const type = (data[payload] >> 1) & 0x3F;
            parameterSet = type == 32 || type == 33 || type == 34;
        }
        else
        {
            int const type = data[payload] & 0x1F;
            parameterSet = type == 7 || type == 8;
        }
        if (parameterSet)
        {
            // Trailing zero bytes belong to the next start code (or are padding).
            while (end > payload && data[end - 1] == 0)
            {
                --end;
            }
            static constexpr std::uint8_t kStart[] = {0, 0, 0, 1};
            out.insert(out.end(), kStart, kStart + 4);
            out.insert(out.end(), data + payload, data + end);
        }
    }
    return out;
}
} // namespace srtgw::coded
