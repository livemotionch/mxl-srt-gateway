#pragma once

#include "media/format.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#ifndef SRTGW_WITH_MXL
#define SRTGW_WITH_MXL 0
#endif

#if SRTGW_WITH_MXL
#include <mxl/flow.h>
#include <mxl/mxl.h>
#endif

namespace srtgw
{
struct DomainRecord
{
    std::string path;
    std::string id;
    bool mirror = false;
};

std::vector<DomainRecord> scanDomains(std::string const& root);
std::string resolveDomainPath(std::string const& root, std::string const& id);
// GET /api/v1/domains: each domain's label and its flows (<id>.mxl-flow/flow_def.json) with
// label, media type and format. `ownId` marks this process's output domain.
std::string domainsJson(std::vector<DomainRecord> const& domains, std::string const& ownId);
// Creates the directory and writes domain_def.json and options.json only when they are absent.
// An existing domain_def.json with a different id is left untouched and reported in error.
bool ensureOutputDomain(std::string const& path, std::string const& id, std::int64_t historyNs, std::string* error);
// Deletes path when its domain_def.json id matches. Refuses an empty path, "/", and a mismatched id.
bool removeOwnDomain(std::string const& path, std::string const& id);

// One part of an MXL audio slice: channel c's samples start at data + c * stride.
struct SampleFragment
{
    std::uint8_t const* data = nullptr;
    std::size_t bytes = 0;
};
// Interleaves `count` samples of the slice's first `planes` channels into `out` (`channels` wide).
// A slice that wraps the ring continues at the start of the second fragment.
void interleaveSlice(SampleFragment const& first, SampleFragment const& second, std::size_t stride, std::size_t planes, int count, float* out, int channels);

class MxlDomain
{
public:
    MxlDomain(std::string path, std::string id, std::int64_t historyNs, bool create);
    ~MxlDomain();

    MxlDomain(MxlDomain const&) = delete;
    MxlDomain& operator=(MxlDomain const&) = delete;

    [[nodiscard]] std::string const& path() const;
    [[nodiscard]] std::string const& id() const;
    void garbageCollect();
    // Removes the flow directory <id>.mxl-flow when its flow_def.json is not `def` (a flow of the
    // same id from other settings). True when it removed one.
    bool removeFlowUnlessDefinedAs(std::string const& flowId, std::string const& def);
#if SRTGW_WITH_MXL
    [[nodiscard]] mxlInstance instance() const;
    // mxlCreateFlowWriter, never while garbageCollect runs, retried once. A flow left by a killed
    // run (same id, unlocked) is opened again by its new writer; garbage collection between the
    // writer finding it and locking it deleted it ("Could not open shared memory segment").
    mxlStatus createFlowWriter(std::string const& flowId, std::string const& def, char const* options, mxlFlowWriter* writer, mxlFlowConfigInfo* info,
        bool* created);
#endif

private:
    std::string path_;
    std::string id_;
    // Held while a flow writer is created and while flows are garbage collected.
    std::mutex flowsMu_;
#if SRTGW_WITH_MXL
    mxlInstance instance_ = nullptr;
#endif
};

class MxlVideoWriter
{
public:
    MxlVideoWriter(MxlDomain& domain, std::string flowId, std::string label, std::string group, VideoFormat const& format);
    ~MxlVideoWriter();
    bool write(std::uint64_t index, std::uint8_t const* data, std::size_t size, bool invalid);
    // Fills the grain in place: `fill` gets the payload and its size.
    bool writeWith(std::uint64_t index, std::function<void(std::uint8_t*, std::size_t)> const& fill);
    // For a GPU copy's host grains (GPU_FLOWS): `fill` writes the payload and returns true, or
    // the grain is committed MXL_GRAIN_FLAG_INVALID with validSlices = totalSlices (its index
    // and time still count) when `fill` is empty or returns false.
    bool writeOrInvalid(std::uint64_t index, std::function<bool(std::uint8_t*, std::size_t)> const& fill);
    [[nodiscard]] std::string const& flowId() const;
    [[nodiscard]] std::string const& domainPath() const;
    // Payload bytes of a grain (slice size × rows of a frame or field); 0 without MXL.
    [[nodiscard]] std::size_t grainSize() const;
#if SRTGW_WITH_MXL
    [[nodiscard]] mxlInstance instance() const;
#endif

private:
    std::string flowId_;
    std::string domainPath_;
    std::size_t grainSize_ = 0;
#if SRTGW_WITH_MXL
    MxlDomain& domain_;
    mxlFlowWriter writer_ = nullptr;
#endif
};

class MxlAudioWriter
{
public:
    MxlAudioWriter(MxlDomain& domain, std::string flowId, std::string label, std::string group, int channels);
    ~MxlAudioWriter();
    bool write(std::uint64_t endIndex, float const* interleaved, int frames, int channels);

private:
#if SRTGW_WITH_MXL
    MxlDomain& domain_;
    mxlFlowWriter writer_ = nullptr;
    std::size_t maxWrite_ = 0;
#endif
};

// The device and inode of a flow's data file (<domain>/<flow>.mxl-flow/data). A writer that
// restarts deletes the flow and creates it again under the same id: the file gets a new inode.
struct FlowFileId
{
    std::uint64_t dev = 0;
    std::uint64_t ino = 0;
    bool operator==(FlowFileId const&) const = default;
};
// False when the data file is missing.
bool flowFileId(std::string const& domainPath, std::string const& flowId, FlowFileId* id);

class MxlVideoReader
{
public:
    MxlVideoReader() = default;
    ~MxlVideoReader();
    MxlVideoReader(MxlVideoReader const&) = delete;
    MxlVideoReader& operator=(MxlVideoReader const&) = delete;

    bool open(MxlDomain& domain, std::string const& flowId);
    void close();
    [[nodiscard]] bool isOpen() const;
    // True when the flow this reader maps is gone: its data file is missing or has another
    // device/inode than at open, or MXL reported the flow invalid. The reader then reads the
    // deleted files, and only a new open reads the writer's new flow.
    [[nodiscard]] bool replaced() const;
    [[nodiscard]] std::uint64_t head() const;
    [[nodiscard]] VideoFormat format() const;
    bool read(std::uint64_t index, std::uint64_t timeoutNs, std::vector<std::uint8_t>& payload, bool* invalid);
    // The grain in place, without a copy: valid until the writer reuses its slot (the flow's
    // history later).
    bool view(std::uint64_t index, std::uint64_t timeoutNs, std::uint8_t const** data, std::size_t* size, bool* invalid);
#if SRTGW_WITH_MXL
    [[nodiscard]] mxlFlowReader handle() const;
#endif

private:
#if SRTGW_WITH_MXL
    MxlDomain* domain_ = nullptr;
    mxlFlowReader reader_ = nullptr;
#endif
    std::string flowId_;
    FlowFileId file_;
    bool invalid_ = false;
    VideoFormat format_;
    bool open_ = false;
};

class MxlAudioReader
{
public:
    MxlAudioReader() = default;
    ~MxlAudioReader();
    MxlAudioReader(MxlAudioReader const&) = delete;
    MxlAudioReader& operator=(MxlAudioReader const&) = delete;

    bool open(MxlDomain& domain, std::string const& flowId);
    void close();
    [[nodiscard]] bool isOpen() const;
    // See MxlVideoReader::replaced.
    [[nodiscard]] bool replaced() const;
    [[nodiscard]] int channels() const;
    // The flow's head sample index (0 when closed).
    [[nodiscard]] std::uint64_t head() const;
    bool read(std::uint64_t endIndex, int frames, std::uint64_t timeoutNs, std::vector<float>& interleaved);
#if SRTGW_WITH_MXL
    [[nodiscard]] mxlFlowReader handle() const;
#endif

private:
#if SRTGW_WITH_MXL
    MxlDomain* domain_ = nullptr;
    mxlFlowReader reader_ = nullptr;
    std::size_t maxRead_ = 0;
#endif
    std::string flowId_;
    FlowFileId file_;
    bool invalid_ = false;
    int channels_ = 0;
    bool open_ = false;
};

class MxlSync
{
public:
    explicit MxlSync(MxlDomain& domain);
    ~MxlSync();
    void addVideo(MxlVideoReader const& reader);
    void addAudio(MxlAudioReader const& reader);
    bool waitFor(std::uint64_t timestampNs, std::uint64_t timeoutNs);

private:
#if SRTGW_WITH_MXL
    MxlDomain& domain_;
    mxlFlowSynchronizationGroup group_ = nullptr;
#endif
};

std::uint64_t grainIndexNow(Rate const& rate);
std::uint64_t grainIndexAt(Rate const& rate, std::uint64_t taiNs);
std::uint64_t grainTimeNs(Rate const& rate, std::uint64_t index);
std::string videoFlowJson(std::string const& id, std::string const& label, std::string const& group, VideoFormat const& format);
std::string audioFlowJson(std::string const& id, std::string const& label, std::string const& group, int channels);
} // namespace srtgw
