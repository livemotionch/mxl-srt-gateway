#pragma once

// An egress listener that serves several callers at once (srt.max_callers > 1, Livemotion): every
// caller gets the same TS from the moment it connects. The mux thread hands each chunk to send(),
// which copies it into every caller's queue (CallerQueue) and never waits on SRT; one sender
// thread per caller drains its queue. A caller that falls behind (its oldest chunk older than
// callerBehindMs(latency)) or whose link breaks is dropped and closed; the others go on
// undisturbed. Passphrase, accepted stream ids, peer_allow and the attempt limiter apply to each
// caller as to the single one.

#include "srt/access.hpp"
#include "srt/caller_queue.hpp"
#include "srt/socket.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace srtgw
{
// Callers turned away or dropped, for the status and the metrics.
struct FanoutCounters
{
    std::uint64_t accepted = 0;
    // Turned away while max_callers were connected.
    std::uint64_t rejectedFull = 0;
    // Dropped: fell behind (queue too old), or the link broke / the caller left.
    std::uint64_t droppedBehind = 0;
    std::uint64_t droppedLost = 0;
};

class SrtFanout
{
public:
    // `listener` is the channel's main link (mode listener): it owns the listening socket.
    SrtFanout(SrtLink& listener, int maxCallers);
    ~SrtFanout();

    SrtFanout(SrtFanout const&) = delete;
    SrtFanout& operator=(SrtFanout const&) = delete;

    // The connector thread: listens, accepts a waiting caller (or turns it away when full), and
    // closes the callers that were dropped. Waits up to `timeoutMs` for a caller.
    void service(std::atomic<bool> const& stop, AttemptLimiter& limiter, int timeoutMs);
    // The mux thread: queues the chunk for every connected caller. Never blocks on SRT.
    void send(std::uint8_t const* data, int size);
    // Closes every caller (the channel stops).
    void closeAll();

    [[nodiscard]] int count() const;
    [[nodiscard]] int maxCallers() const { return maxCallers_; }
    // A caller joined since the last call (the raw egress makes its next frame a keyframe).
    bool takeJoined() { return joined_.exchange(false); }
    // The callers together, as the channel's `srt` status: connected while any is, the first
    // caller's peer, the highest RTT and buffer, the summed bitrate, and loss, retransmits and
    // drops summed over every caller since the channel started (also the ones that left).
    [[nodiscard]] SrtStats stats() const;
    [[nodiscard]] std::vector<SrtCallerStatus> callers() const;
    [[nodiscard]] FanoutCounters counters() const;

private:
    struct Caller
    {
        int fd = -1;
        std::string peer;
        std::string streamId;
        std::string connectedAt;
        std::int64_t connectedMs = 0;
        std::mutex mu;
        std::condition_variable cv;
        CallerQueue queue;
        // Set by send() (behind), closeAll() or the sender (lost): the sender ends.
        bool closing = false;
        std::string reason;
        std::uint64_t sentBytes = 0;
        // The sender thread ended: service() reaps it.
        std::atomic<bool> done{false};
        std::thread thread;

        Caller(std::int64_t behindMs, std::size_t maxBytes)
            : queue(behindMs, maxBytes)
        {
        }
    };

    void runSender(Caller& caller);
    // Joins the ended senders, closes their sockets and logs why they left.
    void reap(bool all);

    SrtLink& listener_;
    int const maxCallers_;
    std::int64_t const behindMs_;
    int const payload_;
    mutable std::mutex mu_;
    std::vector<std::shared_ptr<Caller>> callers_;
    // Loss, retransmits and drops of the callers that left (the totals stay monotonic).
    std::uint64_t goneLoss_ = 0;
    std::uint64_t goneRetrans_ = 0;
    std::uint64_t goneDrop_ = 0;
    FanoutCounters counters_;
    std::atomic<bool> joined_{false};
};
} // namespace srtgw
