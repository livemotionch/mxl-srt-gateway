#pragma once

// One caller's send queue on an egress listener with several callers (srt.max_callers > 1,
// SrtFanout). The mux thread pushes each TS chunk into every caller's queue and never waits; the
// caller's sender thread pops them into SRT. A caller whose oldest queued chunk is older than the
// limit (it cannot take the stream: a slow link, or a peer that stopped reading) has fallen behind
// and is dropped; the others go on.

#include <cstdint>
#include <deque>
#include <vector>

namespace srtgw
{
class CallerQueue
{
public:
    // `behindMs`: the age of the oldest chunk that drops the caller. `maxBytes`: a hard cap on the
    // queue (a stream far above its nominal rate would otherwise grow it for `behindMs`).
    CallerQueue(std::int64_t behindMs, std::size_t maxBytes)
        : behindMs_(behindMs)
        , maxBytes_(maxBytes)
    {
    }

    // False when the caller has fallen behind (the chunk is not queued): drop the caller.
    bool push(std::uint8_t const* data, std::size_t size, std::int64_t nowMs);
    // The oldest chunk, or false when the queue is empty.
    bool pop(std::vector<std::uint8_t>& out);
    [[nodiscard]] std::size_t bytes() const { return bytes_; }
    [[nodiscard]] bool empty() const { return chunks_.empty(); }
    // How long the oldest chunk has waited (0: empty).
    [[nodiscard]] std::int64_t ageMs(std::int64_t nowMs) const;
    void clear();

private:
    struct Chunk
    {
        std::vector<std::uint8_t> data;
        std::int64_t queuedMs = 0;
    };
    std::int64_t behindMs_;
    std::size_t maxBytes_;
    std::deque<Chunk> chunks_;
    std::size_t bytes_ = 0;
};

// The age limit of a caller's queue: twice the SRT latency, at least 1 s (SRT itself drops
// packets older than the latency, so a queue this old is a caller that cannot keep up).
std::int64_t callerBehindMs(int latencyMs);
} // namespace srtgw
