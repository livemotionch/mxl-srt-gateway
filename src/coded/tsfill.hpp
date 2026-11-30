#pragma once

// Coded egress: keeps the TS going while every input is lost (docs/encoded-flows-contract.md §4,
// "the TS continues with PCR/null packets"). It watches the muxer's output for the last PAT,
// PMT and SDT packets and the PCR, and then produces, at wall-clock pace, null packets at the
// muxrate, the PSI again every 100 ms (500 ms for the SDT) with their continuity counters
// carried on, and PCR-only packets every pcr_ms with the PCR running on from the last one.
// MXL- and FFmpeg-free.

#include <cstdint>
#include <vector>

namespace srtgw::coded
{
inline constexpr std::size_t kTsPacket = 188;

class TsFiller
{
public:
    TsFiller(int pmtPid, int pcrMs);

    // The muxer's output (whole 188-byte packets; a partial tail is kept for the next call).
    void observe(std::uint8_t const* data, std::size_t size, std::int64_t nowNs);
    // The fill starts now (nothing is due yet).
    void begin(std::int64_t nowNs);
    // Packets due at `nowNs` since begin(). `muxrate` 0 (VBR): only PSI and PCR.
    std::vector<std::uint8_t> due(std::int64_t nowNs, std::int64_t muxrate);

    [[nodiscard]] bool havePsi() const { return havePat_ && havePmt_; }
    [[nodiscard]] int pcrPid() const { return pcrPid_; }
    [[nodiscard]] std::int64_t lastPcr() const { return lastPcr_; }

private:
    void take(std::uint8_t const* packet, std::int64_t nowNs);
    void appendSection(std::vector<std::uint8_t>& out, std::uint8_t* packet);
    void appendPcr(std::vector<std::uint8_t>& out, std::int64_t nowNs);

    int pmtPid_;
    std::int64_t pcrPeriodNs_;
    std::uint8_t partial_[kTsPacket] = {};
    std::size_t partialSize_ = 0;
    std::uint8_t pat_[kTsPacket] = {};
    std::uint8_t pmt_[kTsPacket] = {};
    std::uint8_t sdt_[kTsPacket] = {};
    bool havePat_ = false;
    bool havePmt_ = false;
    bool haveSdt_ = false;
    std::uint8_t cc_[8192] = {};
    int pcrPid_ = -1;
    std::int64_t lastPcr_ = 0; // 27 MHz
    std::int64_t lastPcrNs_ = 0;
    std::int64_t startNs_ = 0;
    std::int64_t sentBytes_ = 0;
    std::int64_t nextPsiNs_ = 0;
    std::int64_t nextSdtNs_ = 0;
    std::int64_t nextPcrNs_ = 0;
};
} // namespace srtgw::coded
