#pragma once

// Coded egress: the order in which access units of several encoded flows go into the TS
// (docs/encoded-flows-contract.md §4). Time T is written once every active stream has passed T,
// or once the AU at T has waited `waitMs` (200 ms): a late or lost stream holds the others back
// at most that long. MXL- and FFmpeg-free.

#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace srtgw::coded
{
struct QueuedAu
{
    int stream = 0;
    std::int64_t ptsNs = 0;
    std::int64_t dtsNs = 0;
    std::uint16_t flags = 0;
    std::int64_t arrivalMs = 0;
    std::vector<std::uint8_t> data;
};

class Interleaver
{
public:
    explicit Interleaver(int streams, std::int64_t waitMs = 200);

    void push(QueuedAu au);
    // An inactive stream (lost, not connected) holds nobody back; its queued AUs still go out.
    void setActive(int stream, bool active);
    // The next AU to write at wall time `nowMs`, if any is due.
    std::optional<QueuedAu> pop(std::int64_t nowMs);
    // Drops what is queued for a stream (it restarts).
    void clear(int stream);
    [[nodiscard]] std::size_t queued(int stream) const;

private:
    struct Stream
    {
        std::deque<QueuedAu> queue;
        bool active = false;
        bool seen = false;
        std::int64_t latestDts = 0;
    };
    std::vector<Stream> streams_;
    std::int64_t waitMs_;
};
} // namespace srtgw::coded
