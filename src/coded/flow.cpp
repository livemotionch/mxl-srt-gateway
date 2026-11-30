#include "coded/flow.hpp"

#include "util/logging.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <stdexcept>

#if SRTGW_WITH_MXL
#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>
#endif

namespace srtgw::coded
{
namespace
{
std::uint64_t monoNs()
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
} // namespace

Writer::Writer(MxlDomain& domain, FlowSpec spec, std::string dit)
    : domain_(domain)
    , spec_(std::move(spec))
    , dit_(std::move(dit))
    , definition_(flowDefinition(spec_))
{
#if SRTGW_WITH_MXL
    domain_.removeFlowUnlessDefinedAs(spec_.id, definition_);
    bool created = false;
    mxlFlowConfigInfo info{};
    auto const status = domain_.createFlowWriter(spec_.id, definition_, nullptr, &writer_, &info, &created);
    if (status != MXL_STATUS_OK || writer_ == nullptr)
    {
        throw std::runtime_error("event flow writer failed for " + spec_.id + " (status " + std::to_string(static_cast<int>(status)) + ")");
    }
    if (info.common.format != MXL_DATA_FORMAT_EVENT)
    {
        mxlReleaseFlowWriter(domain_.instance(), writer_);
        writer_ = nullptr;
        throw std::runtime_error("flow " + spec_.id + " exists and is not an event flow");
    }
    capacity_ = info.event.eventPayloadSize;
    eventCount_ = info.event.eventCount;
    log::info("coded_flow_writer", {{"flow", spec_.id}, {"label", spec_.label}, {"created", created ? "true" : "false"},
                                       {"entries", std::to_string(eventCount_)}, {"entry_bytes", std::to_string(capacity_)}});
#else
    throw std::runtime_error("built without MXL: no encoded flows");
#endif
}

Writer::~Writer()
{
#if SRTGW_WITH_MXL
    if (writer_ != nullptr)
    {
        mxlReleaseFlowWriter(domain_.instance(), writer_);
    }
#endif
}

WriterStats Writer::stats() const
{
    WriterStats stats;
    stats.aus = aus_.load();
    stats.bytes = bytes_.load();
    stats.entries = entries_.load();
    stats.errors = errors_.load();
    return stats;
}

bool Writer::write(std::int64_t ptsNs, std::uint64_t dtsNs, std::uint16_t flags, std::uint8_t const* data, std::size_t size)
{
#if SRTGW_WITH_MXL
    if (writer_ == nullptr || capacity_ <= kHeaderSize)
    {
        return false;
    }
    AuHeader header;
    header.flags = flags;
    if (sequence_ == 0)
    {
        header.flags |= kFlagDiscontinuity;
    }
    header.ptsNs = ptsNs;
    header.size = static_cast<std::uint32_t>(size);
    header.sequence = sequence_++;
    std::uint8_t head[kHeaderSize];
    packHeader(header, head);
    // MXL refuses an earlier timestamp than the last one committed.
    std::uint64_t const timestamp = std::max(dtsNs, lastTimestamp_);
    lastTimestamp_ = timestamp;
    auto const plan = fragmentPlan(kHeaderSize + size, capacity_);
    for (auto const& [offset, count] : plan)
    {
        mxlEventInfo event{};
        std::uint8_t* payload = nullptr;
        if (mxlFlowWriterOpenEvent(writer_, &event, &payload) != MXL_STATUS_OK || payload == nullptr)
        {
            errors_.fetch_add(1);
            return false;
        }
        event.timestamp = timestamp;
        event.registryType = MXL_EVENT_REGISTRY_TYPE_MXL;
        std::memset(event.dataItemType, 0, sizeof(event.dataItemType));
        std::strncpy(event.dataItemType, dit_.c_str(), sizeof(event.dataItemType) - 1);
        event.eventSize = count;
        event.offset = offset;
        event.complete = offset + count == kHeaderSize + size ? 1 : 0;
        copyEventBytes(head, data, size, offset, count, payload);
        if (mxlFlowWriterCommitEvent(writer_, &event) != MXL_STATUS_OK)
        {
            mxlFlowWriterCancelEvent(writer_);
            errors_.fetch_add(1);
            return false;
        }
        entries_.fetch_add(1);
    }
    aus_.fetch_add(1);
    bytes_.fetch_add(size);
    return true;
#else
    (void)ptsNs;
    (void)dtsNs;
    (void)flags;
    (void)data;
    (void)size;
    return false;
#endif
}

Reader::~Reader()
{
    close();
}

bool Reader::open(std::string const& domainPath, std::string const& flowId)
{
    close();
#if SRTGW_WITH_MXL
    domainPath_ = domainPath;
    flowId_ = flowId;
    if (!flowFileId(domainPath, flowId, &file_))
    {
        return false;
    }
    instance_ = mxlCreateInstance(domainPath.c_str(), nullptr);
    if (instance_ == nullptr)
    {
        return false;
    }
    if (mxlCreateFlowReader(instance_, flowId.c_str(), nullptr, &reader_) != MXL_STATUS_OK || reader_ == nullptr)
    {
        reader_ = nullptr;
        close();
        return false;
    }
    mxlFlowConfigInfo config{};
    if (mxlFlowReaderGetConfigInfo(reader_, &config) != MXL_STATUS_OK || config.common.format != MXL_DATA_FORMAT_EVENT)
    {
        close();
        return false;
    }
    std::string def(8192, '\0');
    std::size_t size = def.size();
    if (mxlGetFlowDef(instance_, flowId.c_str(), def.data(), &size) != MXL_STATUS_OK)
    {
        def.assign(size + 1, '\0');
        if (mxlGetFlowDef(instance_, flowId.c_str(), def.data(), &size) != MXL_STATUS_OK)
        {
            def.clear();
        }
    }
    definition_ = def.c_str();
    label_ = labelOf(definition_);
    info_ = parseCodedTag(codedTagOf(definition_));
    assembler_.reset();
    open_ = true;
    return true;
#else
    (void)domainPath;
    (void)flowId;
    return false;
#endif
}

void Reader::close()
{
#if SRTGW_WITH_MXL
    if (reader_ != nullptr && instance_ != nullptr)
    {
        mxlReleaseFlowReader(instance_, reader_);
    }
    reader_ = nullptr;
    if (instance_ != nullptr)
    {
        mxlDestroyInstance(instance_);
    }
    instance_ = nullptr;
#endif
    open_ = false;
}

bool Reader::replaced() const
{
    FlowFileId now;
    return open_ && (!flowFileId(domainPath_, flowId_, &now) || !(now == file_));
}

Reader::Status Reader::read(std::uint64_t timeoutNs, AccessUnit& out)
{
#if SRTGW_WITH_MXL
    if (!open_ || reader_ == nullptr)
    {
        return Status::Closed;
    }
    std::uint64_t const deadline = monoNs() + timeoutNs;
    for (;;)
    {
        std::uint64_t const now = monoNs();
        std::uint64_t const remaining = now < deadline ? deadline - now : 0;
        mxlEventInfo event{};
        std::uint8_t* payload = nullptr;
        auto const status = mxlFlowReaderGetEvent(reader_, remaining, &event, &payload);
        if (status == MXL_STATUS_OK)
        {
            Fragment fragment;
            fragment.timestamp = event.timestamp;
            fragment.offset = event.offset;
            fragment.complete = event.complete != 0;
            fragment.data = payload;
            fragment.size = event.eventSize;
            if (assembler_.add(fragment, &out) == Assembler::Result::Complete)
            {
                return Status::Au;
            }
            if (monoNs() >= deadline && !assembler_.waitingForSync())
            {
                // Mid-AU: the rest of it is on its way, finish it first.
                continue;
            }
            if (monoNs() >= deadline)
            {
                return Status::Timeout;
            }
            continue;
        }
        if (status == MXL_ERR_OUT_OF_RANGE_TOO_LATE)
        {
            assembler_.lost();
            continue;
        }
        if (status == MXL_ERR_OUT_OF_RANGE_TOO_EARLY)
        {
            // A writer that restarts with another definition removes the flow; this reader would
            // wait on the deleted files for ever.
            return replaced() ? Status::Gone : Status::Timeout;
        }
        return Status::Gone;
    }
#else
    (void)timeoutNs;
    (void)out;
    return Status::Closed;
#endif
}
} // namespace srtgw::coded
