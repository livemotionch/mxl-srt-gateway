#pragma once

#include "config/config.hpp"
#include "srt/access.hpp"
#include "util/logging.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace srtgw
{
struct SrtStats
{
    double rttMs = 0;
    std::uint64_t pktLoss = 0;
    std::uint64_t pktRetrans = 0;
    std::uint64_t pktDrop = 0;
    double bitrateBps = 0;
    double bufferMs = 0;
    bool connected = false;
    std::string peer;
    std::string streamId;
    // When the peer connected (UTC ISO 8601; empty while not connected) and its monotonic ms.
    std::string connectedAt;
    std::int64_t connectedMonoMs = 0;
};

// One caller of an egress listener (status `srt.callers`, metrics mxl_srt_gateway_srt_caller_*):
// the sender's view of its link.
struct SrtCallerStatus
{
    // "<ip>:<port>": the metrics' `caller` label.
    std::string peer;
    std::string streamId;
    std::string connectedAt;
    double connectedS = 0;
    double rttMs = 0;
    // Packets the caller reported lost, retransmitted to it, and dropped by SRT as too late.
    std::uint64_t pktLoss = 0;
    std::uint64_t pktRetrans = 0;
    std::uint64_t pktDrop = 0;
    double bitrateBps = 0;
    // SRT's send buffer, and this gateway's queue in front of it (SrtFanout; 0 with one caller).
    double bufferMs = 0;
    double queueMs = 0;
    std::uint64_t queueBytes = 0;
    std::uint64_t sentBytes = 0;
};

// The sender's statistics of a connected socket (false when SRT has none).
bool senderStats(int fd, SrtCallerStatus* out);

void interruptSrt();
// Ends SRT (srt_cleanup) once every link is gone: the last step of a shutdown.
void cleanupSrt();
bool srtInterrupted();

class SrtLink
{
public:
    SrtLink();
    ~SrtLink();

    SrtLink(SrtLink const&) = delete;
    SrtLink& operator=(SrtLink const&) = delete;

    void configure(SrtEndpointConfig config, std::string channelId);
    bool establish(std::atomic<bool> const& stop, AttemptLimiter& limiter);
    void closeData();
    void closeAll();
    int recv(std::uint8_t* data, int size);
    int send(std::uint8_t const* data, int size);
    void rejectPending(AttemptLimiter& limiter);
    // Listener with a connected peer: another caller is waiting to be accepted.
    [[nodiscard]] bool hasPendingCaller() const;
    // Listener: accepts the waiting caller and, when it passes the access checks, drops the
    // connected peer for it (true). A caller that fails them is rejected as `second_peer` and the
    // peer stays.
    bool takeOverPending(AttemptLimiter& limiter);
    [[nodiscard]] SrtStats stats() const;
    // The connected peer as an egress caller: the sender's counters and how long it is connected.
    bool senderStats(SrtCallerStatus* out) const;
    [[nodiscard]] bool connected() const;
    // Caller and rendezvous: the failed connect attempts and the last one's reason.
    [[nodiscard]] ConnectFailure failures() const;
    // Listener with several callers (SrtFanout): opens, binds and listens, once; true while it
    // listens.
    bool listen(int backlog);
    // Listener with several callers: waits up to `timeoutMs` for a caller, accepts it and runs the
    // access checks (passphrase, stream id, peer_allow, the attempt limiter). When `full()` (asked
    // once a caller is there) a caller
    // that passes them is turned away as `max_callers` (-2). The caller's socket (the fan-out owns
    // it), or -1.
    int acceptCaller(AttemptLimiter& limiter, int timeoutMs, std::function<bool()> const& full, std::string* peerText, std::string* streamId);
    [[nodiscard]] std::string const& channelId() const { return channelId_; }
    [[nodiscard]] SrtEndpointConfig const& config() const { return config_; }

private:
    bool openSocket(bool listener);
    // Opens (once) and binds the listener socket and listens.
    bool bindListener(int backlog);
    bool acceptOne(std::atomic<bool> const& stop, AttemptLimiter& limiter);
    // Accepts a queued caller and runs the access checks; the socket, or -1 when there was none or
    // it was rejected (logged with `rejectAs` or the check's reason, and counted).
    int acceptChecked(AttemptLimiter& limiter, char const* rejectAs, std::string* peerText, std::string* streamId);
    void applyOptions(int fd, bool caller) const;
    // `failedAttempts` (a caller's failed attempts in a row) is logged when it is not 0.
    void logReject(std::string const& peer, std::string const& reason, std::string const& check = "", bool warn = true,
        std::uint64_t failedAttempts = 0) const;
    // A failed connect attempt: recorded, and logged as `event` at warn when it is the first one or
    // its reason changed, else at debug (ConnectFailures).
    void failAttempt(std::string const& event, std::string const& detail, std::vector<log::Field> fields);

    SrtEndpointConfig config_;
    std::string channelId_;
    int listenFd_ = -1;
    // The listener's epoll, for the socket's life: SRT signals a queued caller only to the epolls
    // that hold the listener when it arrives, so an epoll made later never saw a caller that came
    // while the last connection was still up, and that caller was never accepted.
    int listenEid_ = -1;
    // listen(): the socket is bound and listening.
    bool listening_ = false;
    int dataFd_ = -1;
    mutable std::mutex mutex_;
    SrtStats stats_;
    ConnectFailures failures_;
};
} // namespace srtgw
