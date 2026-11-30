#pragma once

// Encoded flows over MXL event flows (docs/encoded-flows-contract.md §1): a writer for one
// encoded stream and a reader that puts the access units together again.

#include "coded/au.hpp"
#include "mxl/domain.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace srtgw::coded
{
struct WriterStats
{
    std::uint64_t aus = 0;
    std::uint64_t bytes = 0;
    std::uint64_t entries = 0;
    std::uint64_t errors = 0;
};

// One writer per encoded flow. The constructor creates the event flow (or adopts the one a
// previous run of the same settings left); a flow of the same id with another definition (other
// bitrate, tags) is removed first, so readers see a replaced flow and open it again.
class Writer
{
public:
    Writer(MxlDomain& domain, FlowSpec spec, std::string dit);
    ~Writer();
    Writer(Writer const&) = delete;
    Writer& operator=(Writer const&) = delete;

    // Writes one AU: header + fragments. `dtsNs` is the MXL timestamp (kept non-decreasing);
    // the first AU of a writer carries the discontinuity flag.
    bool write(std::int64_t ptsNs, std::uint64_t dtsNs, std::uint16_t flags, std::uint8_t const* data, std::size_t size);

    // Tests: leaves `count` sequence numbers out (a gap readers must see).
    void skipSequence(std::uint32_t count) { sequence_ += count; }

    [[nodiscard]] std::string const& flowId() const { return spec_.id; }
    [[nodiscard]] std::string const& definition() const { return definition_; }
    [[nodiscard]] std::uint32_t nextSequence() const { return sequence_; }
    [[nodiscard]] WriterStats stats() const;
    [[nodiscard]] std::size_t capacity() const { return capacity_; }
    [[nodiscard]] std::uint32_t eventCount() const { return eventCount_; }

private:
    MxlDomain& domain_;
    FlowSpec spec_;
    std::string dit_;
    std::string definition_;
#if SRTGW_WITH_MXL
    mxlFlowWriter writer_ = nullptr;
#endif
    std::size_t capacity_ = 0;
    std::uint32_t eventCount_ = 0;
    std::uint32_t sequence_ = 0;
    std::uint64_t lastTimestamp_ = 0;
    std::vector<std::uint8_t> scratch_;
    std::atomic<std::uint64_t> aus_{0};
    std::atomic<std::uint64_t> bytes_{0};
    std::atomic<std::uint64_t> entries_{0};
    std::atomic<std::uint64_t> errors_{0};
};

// Reads one encoded flow. Each reader has its own MXL instance, so two readers of the same flow
// in one process have their own cursors (MXL caches readers per instance).
class Reader
{
public:
    enum class Status
    {
        Au,      // `out` holds an access unit
        Timeout, // nothing complete before the timeout
        Gone,    // the flow was removed or replaced: open() again
        Closed,  // not open
    };

    Reader() = default;
    ~Reader();
    Reader(Reader const&) = delete;
    Reader& operator=(Reader const&) = delete;

    // `domainPath`: the MXL domain directory.
    bool open(std::string const& domainPath, std::string const& flowId);
    void close();
    [[nodiscard]] bool isOpen() const { return open_; }

    // Blocks up to `timeoutNs` for the next complete AU that the rules of §1.2 let through.
    Status read(std::uint64_t timeoutNs, AccessUnit& out);

    [[nodiscard]] std::string const& flowId() const { return flowId_; }
    [[nodiscard]] std::string const& definition() const { return definition_; }
    [[nodiscard]] std::string const& label() const { return label_; }
    [[nodiscard]] CodedInfo const& info() const { return info_; }
    [[nodiscard]] ReaderCounters const& counters() const { return assembler_.counters(); }
    [[nodiscard]] bool waitingForSync() const { return assembler_.waitingForSync(); }
    // The flow's data file is gone or another one (the writer re-created the flow).
    [[nodiscard]] bool replaced() const;

private:
#if SRTGW_WITH_MXL
    mxlInstance instance_ = nullptr;
    mxlFlowReader reader_ = nullptr;
#endif
    std::string domainPath_;
    std::string flowId_;
    std::string definition_;
    std::string label_;
    CodedInfo info_;
    FlowFileId file_;
    Assembler assembler_;
    bool open_ = false;
};
} // namespace srtgw::coded
