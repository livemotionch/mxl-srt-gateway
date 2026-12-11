#pragma once

// RTMP egress: what the FLV mux needs from encoded flows (docs/encoded-flows-contract.md §1.3)
// that MPEG-TS does not. FLV carries AAC raw, with the AudioSpecificConfig once in the sequence
// header, and H.264/HEVC with the parameter sets once in the decoder configuration record.
// MXL- and FFmpeg-free.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace srtgw::coded
{
// One ADTS frame's header, read.
struct AdtsHeader
{
    int headerBytes = 0;    // 7, or 9 with a CRC
    int objectType = 0;     // MPEG-4 audio object type (2: AAC-LC)
    int frequencyIndex = 0; // 3: 48 kHz
    int channelConfig = 0;
    int frameBytes = 0; // the whole frame, header included
};

// False when `data` does not start with an ADTS header of one frame.
bool parseAdts(std::uint8_t const* data, std::size_t size, AdtsHeader* out);

// The 2-byte AudioSpecificConfig the ADTS header stands for.
std::vector<std::uint8_t> audioSpecificConfig(AdtsHeader const& adts);

// The sample rate of an ADTS frequency index (0 when unknown).
int adtsSampleRate(int frequencyIndex);

// The parameter set NAL units of an Annex B access unit, Annex B again (start codes kept):
// SPS and PPS for "h264"; VPS, SPS and PPS for "hevc". Empty when the AU has none (the extradata
// of FLV's decoder configuration record is made from those of the first IDR/IRAP).
std::vector<std::uint8_t> annexBParameterSets(std::string const& codec, std::uint8_t const* data, std::size_t size);
} // namespace srtgw::coded
