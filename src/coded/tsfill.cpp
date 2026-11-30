#include "coded/tsfill.hpp"

#include <algorithm>
#include <cstring>

namespace srtgw::coded
{
namespace
{
constexpr std::int64_t kPcrWrap = (std::int64_t{1} << 33) * 300;

int pidOf(std::uint8_t const* p)
{
    return ((p[1] & 0x1f) << 8) | p[2];
}
} // namespace

TsFiller::TsFiller(int pmtPid, int pcrMs)
    : pmtPid_(pmtPid)
    , pcrPeriodNs_(static_cast<std::int64_t>(std::clamp(pcrMs, 10, 100)) * 1000000)
{
}

void TsFiller::observe(std::uint8_t const* data, std::size_t size, std::int64_t nowNs)
{
    std::size_t at = 0;
    if (partialSize_ > 0)
    {
        std::size_t const n = std::min(kTsPacket - partialSize_, size);
        std::memcpy(partial_ + partialSize_, data, n);
        partialSize_ += n;
        at = n;
        if (partialSize_ == kTsPacket)
        {
            take(partial_, nowNs);
            partialSize_ = 0;
        }
    }
    while (at + kTsPacket <= size)
    {
        take(data + at, nowNs);
        at += kTsPacket;
    }
    if (at < size)
    {
        std::memcpy(partial_, data + at, size - at);
        partialSize_ = size - at;
    }
}

void TsFiller::take(std::uint8_t const* p, std::int64_t nowNs)
{
    if (p[0] != 0x47)
    {
        return;
    }
    int const pid = pidOf(p);
    int const afc = (p[3] >> 4) & 3;
    bool const pusi = (p[1] & 0x40) != 0;
    if (afc & 1)
    {
        cc_[pid] = p[3] & 0x0f;
    }
    // One-packet sections only (PAT, SDT; a PMT up to about 16 streams): a section that
    // continues in a second packet is not replayed.
    auto keep = [&](std::uint8_t* slot, bool& have) {
        if (pusi && p[4] <= 180 && (afc & 1) && !(afc & 2))
        {
            int const pointer = p[4];
            int const sectionLength = ((p[5 + pointer + 1] & 0x0f) << 8) | p[5 + pointer + 2];
            if (5 + pointer + 3 + sectionLength <= static_cast<int>(kTsPacket))
            {
                std::memcpy(slot, p, kTsPacket);
                have = true;
            }
            else
            {
                have = false;
            }
        }
    };
    if (pid == 0)
    {
        keep(pat_, havePat_);
    }
    else if (pid == pmtPid_)
    {
        keep(pmt_, havePmt_);
    }
    else if (pid == 0x11)
    {
        keep(sdt_, haveSdt_);
    }
    if ((afc & 2) && p[4] >= 7 && (p[5] & 0x10))
    {
        std::int64_t const base = (static_cast<std::int64_t>(p[6]) << 25) | (static_cast<std::int64_t>(p[7]) << 17) | (static_cast<std::int64_t>(p[8]) << 9) |
                                  (static_cast<std::int64_t>(p[9]) << 1) | (p[10] >> 7);
        std::int64_t const ext = ((p[10] & 1) << 8) | p[11];
        pcrPid_ = pid;
        lastPcr_ = base * 300 + ext;
        lastPcrNs_ = nowNs;
    }
}

void TsFiller::begin(std::int64_t nowNs)
{
    startNs_ = nowNs;
    sentBytes_ = 0;
    nextPsiNs_ = nowNs;
    nextSdtNs_ = nowNs;
    nextPcrNs_ = nowNs;
}

void TsFiller::appendSection(std::vector<std::uint8_t>& out, std::uint8_t* packet)
{
    int const pid = pidOf(packet);
    cc_[pid] = static_cast<std::uint8_t>((cc_[pid] + 1) & 0x0f);
    packet[3] = static_cast<std::uint8_t>((packet[3] & 0xf0) | cc_[pid]);
    // No discontinuity flag on a replay (the original may have carried the initial one).
    if (((packet[3] >> 4) & 2) && packet[4] > 0)
    {
        packet[5] &= 0x7f;
    }
    out.insert(out.end(), packet, packet + kTsPacket);
    sentBytes_ += kTsPacket;
}

void TsFiller::appendPcr(std::vector<std::uint8_t>& out, std::int64_t nowNs)
{
    std::uint8_t p[kTsPacket];
    std::memset(p, 0xff, sizeof(p));
    std::int64_t const pcr = (lastPcr_ + (nowNs - lastPcrNs_) * 27 / 1000) % kPcrWrap;
    std::int64_t const base = pcr / 300;
    std::int64_t const ext = pcr % 300;
    p[0] = 0x47;
    p[1] = static_cast<std::uint8_t>((pcrPid_ >> 8) & 0x1f);
    p[2] = static_cast<std::uint8_t>(pcrPid_ & 0xff);
    // Adaptation field only: the continuity counter does not advance.
    p[3] = static_cast<std::uint8_t>(0x20 | cc_[pcrPid_]);
    p[4] = 183;
    p[5] = 0x10;
    p[6] = static_cast<std::uint8_t>(base >> 25);
    p[7] = static_cast<std::uint8_t>(base >> 17);
    p[8] = static_cast<std::uint8_t>(base >> 9);
    p[9] = static_cast<std::uint8_t>(base >> 1);
    p[10] = static_cast<std::uint8_t>(((base & 1) << 7) | 0x7e | ((ext >> 8) & 1));
    p[11] = static_cast<std::uint8_t>(ext & 0xff);
    out.insert(out.end(), p, p + kTsPacket);
    sentBytes_ += kTsPacket;
}

std::vector<std::uint8_t> TsFiller::due(std::int64_t nowNs, std::int64_t muxrate)
{
    std::vector<std::uint8_t> out;
    if (nowNs >= nextPsiNs_)
    {
        if (havePat_)
        {
            appendSection(out, pat_);
        }
        if (havePmt_)
        {
            appendSection(out, pmt_);
        }
        nextPsiNs_ += 100000000;
    }
    if (haveSdt_ && nowNs >= nextSdtNs_)
    {
        appendSection(out, sdt_);
        nextSdtNs_ += 500000000;
    }
    if (pcrPid_ >= 0 && nowNs >= nextPcrNs_)
    {
        appendPcr(out, nowNs);
        nextPcrNs_ += pcrPeriodNs_;
    }
    if (muxrate > 0)
    {
        auto const target = static_cast<std::int64_t>((static_cast<__int128>(nowNs - startNs_) * muxrate) / 8000000000LL);
        while (sentBytes_ + static_cast<std::int64_t>(kTsPacket) <= target)
        {
            std::uint8_t null[kTsPacket];
            std::memset(null, 0xff, sizeof(null));
            null[0] = 0x47;
            null[1] = 0x1f;
            null[2] = 0xff;
            null[3] = 0x10;
            out.insert(out.end(), null, null + kTsPacket);
            sentBytes_ += kTsPacket;
        }
    }
    return out;
}
} // namespace srtgw::coded
