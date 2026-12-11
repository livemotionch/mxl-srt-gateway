#include "srt/fanout.hpp"

#include "util/logging.hpp"
#include "util/net.hpp"

#include <srt/srt.h>

#include <algorithm>
#include <chrono>

namespace srtgw
{
namespace
{
// A hard cap on one caller's queue, whatever the stream's rate (about 2.7 s at 200 Mbit/s).
constexpr std::size_t kMaxQueueBytes = 64U * 1024U * 1024U;
}

SrtFanout::SrtFanout(SrtLink& listener, int maxCallers)
    : listener_(listener)
    , maxCallers_(std::max(1, maxCallers))
    , behindMs_(callerBehindMs(listener.config().latencyMs))
    , payload_(listener.config().payloadSize > 0 ? listener.config().payloadSize : 1316)
{
}

SrtFanout::~SrtFanout()
{
    closeAll();
}

void SrtFanout::service(std::atomic<bool> const& stop, AttemptLimiter& limiter, int timeoutMs)
{
    reap(false);
    if (stop.load() || srtInterrupted())
    {
        return;
    }
    // The backlog holds callers that arrive together (each is accepted or turned away at once).
    if (!listener_.listen(std::clamp(maxCallers_, 2, 32)))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        return;
    }
    std::string peer;
    std::string streamId;
    // Asked once a caller is there: the callers that left meanwhile make room first.
    auto const full = [this] {
        reap(false);
        return count() >= maxCallers_;
    };
    int const fd = listener_.acceptCaller(limiter, timeoutMs, full, &peer, &streamId);
    if (fd < 0)
    {
        if (fd == -2)
        {
            // Turned away while full (acceptCaller logged `srt_rejected`, reason max_callers).
            std::lock_guard const lock{mu_};
            ++counters_.rejectedFull;
        }
        return;
    }
    // Live mode, blocking sends with a short timeout: the sender checks for a close between tries.
    int const sendTimeout = 200;
    srt_setsockopt(fd, 0, SRTO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout));
    if (listener_.config().maxBandwidth <= 0)
    {
        // Each caller at most the stream's rate plus `overhead` % (SRT's own estimate of the input
        // rate). SRT's default is no limit: a caller on a link that cannot take the stream drew
        // retransmissions at ten times the stream's rate, from the uplink every caller shares.
        std::int64_t const relative = 0;
        int const overhead = listener_.config().overhead > 0 ? listener_.config().overhead : 25;
        srt_setsockopt(fd, 0, SRTO_MAXBW, &relative, sizeof(relative));
        srt_setsockopt(fd, 0, SRTO_OHEADBW, &overhead, sizeof(overhead));
    }
    auto caller = std::make_shared<Caller>(behindMs_, kMaxQueueBytes);
    caller->fd = fd;
    caller->peer = peer;
    caller->streamId = streamId;
    caller->connectedAt = utcNowIso();
    caller->connectedMs = monoNowMs();
    int connected = 0;
    {
        std::lock_guard const lock{mu_};
        callers_.push_back(caller);
        connected = static_cast<int>(callers_.size());
        ++counters_.accepted;
    }
    Caller* raw = caller.get();
    caller->thread = std::thread([this, raw] { runSender(*raw); });
    joined_.store(true);
    std::vector<log::Field> fields{{"channel", listener_.channelId()}, {"peer", peer}, {"mode", "listener"}, {"callers", std::to_string(connected)},
        {"max_callers", std::to_string(maxCallers_)}};
    if (!streamId.empty())
    {
        fields.push_back({"streamid", streamId});
    }
    log::info("srt_connected", fields);
}

void SrtFanout::send(std::uint8_t const* data, int size)
{
    if (size <= 0)
    {
        return;
    }
    std::int64_t const now = monoNowMs();
    std::lock_guard const lock{mu_};
    for (auto const& caller : callers_)
    {
        std::lock_guard const callerLock{caller->mu};
        if (caller->closing)
        {
            continue;
        }
        if (!caller->queue.push(data, static_cast<std::size_t>(size), now))
        {
            // Too far behind: dropped, so it neither holds up the others nor eats memory.
            caller->closing = true;
            caller->reason = "behind";
            caller->queue.clear();
        }
        caller->cv.notify_one();
    }
}

void SrtFanout::runSender(Caller& caller)
{
    std::vector<std::uint8_t> chunk;
    std::string reason;
    auto nextStateCheck = std::chrono::steady_clock::now();
    while (true)
    {
        {
            std::unique_lock lock{caller.mu};
            caller.cv.wait_for(lock, std::chrono::milliseconds(100), [&] { return caller.closing || !caller.queue.empty(); });
            if (caller.closing)
            {
                break;
            }
            if (!caller.queue.pop(chunk))
            {
                chunk.clear();
            }
        }
        if (srtInterrupted())
        {
            reason = "shutdown";
            break;
        }
        // A caller that hung up while nothing was sent.
        if (auto const now = std::chrono::steady_clock::now(); now >= nextStateCheck)
        {
            nextStateCheck = now + std::chrono::milliseconds(200);
            if (srt_getsockstate(caller.fd) != SRTS_CONNECTED)
            {
                reason = "lost";
                break;
            }
        }
        std::size_t sent = 0;
        while (sent < chunk.size())
        {
            int const piece = static_cast<int>(std::min<std::size_t>(static_cast<std::size_t>(payload_), chunk.size() - sent));
            int const n = srt_send(caller.fd, reinterpret_cast<char const*>(chunk.data() + sent), piece);
            if (n == SRT_ERROR)
            {
                if (srt_getlasterror(nullptr) == SRT_ETIMEOUT)
                {
                    // SRT's send buffer is full: try again unless the caller was dropped meanwhile.
                    std::lock_guard const lock{caller.mu};
                    if (caller.closing || srtInterrupted())
                    {
                        break;
                    }
                    continue;
                }
                reason = "lost";
                break;
            }
            sent += static_cast<std::size_t>(n);
        }
        {
            std::lock_guard const lock{caller.mu};
            caller.sentBytes += sent;
        }
        if (!reason.empty())
        {
            break;
        }
    }
    {
        std::lock_guard const lock{caller.mu};
        caller.closing = true;
        if (caller.reason.empty())
        {
            caller.reason = reason.empty() ? "closed" : reason;
        }
        caller.queue.clear();
    }
    caller.done.store(true);
}

void SrtFanout::reap(bool all)
{
    std::vector<std::shared_ptr<Caller>> gone;
    {
        std::lock_guard const lock{mu_};
        for (auto it = callers_.begin(); it != callers_.end();)
        {
            if (all || (*it)->done.load())
            {
                gone.push_back(*it);
                it = callers_.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }
    for (auto const& caller : gone)
    {
        {
            std::lock_guard const lock{caller->mu};
            caller->closing = true;
            if (caller->reason.empty())
            {
                caller->reason = "closed";
            }
        }
        caller->cv.notify_all();
        if (caller->thread.joinable())
        {
            caller->thread.join();
        }
        SrtCallerStatus last;
        bool const haveStats = senderStats(caller->fd, &last);
        srt_close(caller->fd);
        std::string reason;
        std::uint64_t sentBytes = 0;
        {
            std::lock_guard const lock{caller->mu};
            reason = caller->reason;
            sentBytes = caller->sentBytes;
        }
        int left = 0;
        {
            std::lock_guard const lock{mu_};
            if (haveStats)
            {
                goneLoss_ += last.pktLoss;
                goneRetrans_ += last.pktRetrans;
                goneDrop_ += last.pktDrop;
            }
            if (reason == "behind")
            {
                ++counters_.droppedBehind;
            }
            else if (reason == "lost")
            {
                ++counters_.droppedLost;
            }
            left = static_cast<int>(callers_.size());
        }
        std::vector<log::Field> fields{{"channel", listener_.channelId()}, {"peer", caller->peer}, {"reason", reason},
            {"connected_s", std::to_string((monoNowMs() - caller->connectedMs) / 1000)}, {"sent_bytes", std::to_string(sentBytes)},
            {"callers", std::to_string(left)}};
        if (reason == "behind")
        {
            fields.push_back({"behind_ms", std::to_string(behindMs_)});
            log::warn("srt_caller_dropped", fields);
        }
        else if (reason == "lost")
        {
            log::info("srt_caller_dropped", fields);
        }
        else
        {
            log::debug("srt_caller_dropped", fields);
        }
    }
}

void SrtFanout::closeAll()
{
    reap(true);
}

int SrtFanout::count() const
{
    // The callers still served: one that is being dropped no longer counts.
    std::lock_guard const lock{mu_};
    return static_cast<int>(std::count_if(callers_.begin(), callers_.end(), [](auto const& caller) {
        std::lock_guard const callerLock{caller->mu};
        return !caller->closing;
    }));
}

std::vector<SrtCallerStatus> SrtFanout::callers() const
{
    std::vector<std::shared_ptr<Caller>> list;
    {
        std::lock_guard const lock{mu_};
        list = callers_;
    }
    std::int64_t const now = monoNowMs();
    std::vector<SrtCallerStatus> out;
    for (auto const& caller : list)
    {
        SrtCallerStatus item;
        senderStats(caller->fd, &item);
        item.peer = caller->peer;
        item.streamId = caller->streamId;
        item.connectedAt = caller->connectedAt;
        item.connectedS = static_cast<double>(now - caller->connectedMs) / 1000.0;
        std::lock_guard const lock{caller->mu};
        if (caller->closing)
        {
            continue;
        }
        item.queueMs = static_cast<double>(caller->queue.ageMs(now));
        item.queueBytes = caller->queue.bytes();
        item.sentBytes = caller->sentBytes;
        out.push_back(std::move(item));
    }
    return out;
}

SrtStats SrtFanout::stats() const
{
    auto const list = callers();
    SrtStats stats;
    {
        std::lock_guard const lock{mu_};
        stats.pktLoss = goneLoss_;
        stats.pktRetrans = goneRetrans_;
        stats.pktDrop = goneDrop_;
    }
    for (auto const& caller : list)
    {
        if (!stats.connected)
        {
            stats.connected = true;
            stats.peer = caller.peer;
            stats.streamId = caller.streamId;
            stats.connectedAt = caller.connectedAt;
        }
        stats.rttMs = std::max(stats.rttMs, caller.rttMs);
        stats.pktLoss += caller.pktLoss;
        stats.pktRetrans += caller.pktRetrans;
        stats.pktDrop += caller.pktDrop;
        stats.bitrateBps += caller.bitrateBps;
        stats.bufferMs = std::max(stats.bufferMs, caller.bufferMs);
    }
    return stats;
}

FanoutCounters SrtFanout::counters() const
{
    std::lock_guard const lock{mu_};
    return counters_;
}
} // namespace srtgw
