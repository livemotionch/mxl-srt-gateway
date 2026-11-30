#pragma once

// Encoded flows over MXL event flows: the wire format (docs/encoded-flows-contract.md §1).
// This part is MXL-free: header, flow definition, tags, flow ids, the reassembly rules.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace srtgw::coded
{
inline constexpr std::size_t kHeaderSize = 32;
inline constexpr std::uint16_t kVersion = 1;
// Readers reject a header announcing a larger AU (as the Rust reader does).
inline constexpr std::uint32_t kMaxAuSize = 64u * 1024u * 1024u;

// Header flags (§1.2).
inline constexpr std::uint16_t kFlagSync = 1u << 0;
inline constexpr std::uint16_t kFlagParameterSets = 1u << 1;
inline constexpr std::uint16_t kFlagDiscontinuity = 1u << 2;
inline constexpr std::uint16_t kFlagSubstitute = 1u << 3;

// Data item types (§1.3).
inline constexpr char kDitH264[] = "x-lm:h264-au/v1";
inline constexpr char kDitH265[] = "x-lm:h265-au/v1";
inline constexpr char kDitAac[] = "x-lm:aac-adts/v1";
inline constexpr char kDitMp2[] = "x-lm:mp2/v1";
inline constexpr char kDitS302m[] = "x-lm:s302m/v1";

inline constexpr char kCodedTag[] = "urn:x-lm:coded/v1.0";
inline constexpr char kGroupHintTag[] = "urn:x-nmos:tag:grouphint/v1.0";

struct AuHeader
{
    std::uint16_t version = kVersion;
    std::uint16_t flags = 0;
    std::int64_t ptsNs = 0;
    std::uint32_t size = 0;
    std::uint32_t sequence = 0;

    [[nodiscard]] bool sync() const { return (flags & kFlagSync) != 0; }
    [[nodiscard]] bool parameterSets() const { return (flags & kFlagParameterSets) != 0; }
    [[nodiscard]] bool discontinuity() const { return (flags & kFlagDiscontinuity) != 0; }
    [[nodiscard]] bool substitute() const { return (flags & kFlagSubstitute) != 0; }
};

// 32 bytes, little endian.
void packHeader(AuHeader const& header, std::uint8_t* out);
// False on a short buffer, a wrong magic or an unknown version.
bool unpackHeader(std::uint8_t const* data, std::size_t size, AuHeader* out);

// grain_rate numerator: ceil(3 × (bitrate / 32768 + AUs per second)), clamped so that the
// MXL capacity stays within 2…65536 entries at a history of up to 1 s.
std::int64_t grainRateFor(std::int64_t bitrate, double ausPerSecond);
// AUs per second of an audio codec (AAC 1024, MP2 1152 samples at 48 kHz; 302M one per video
// frame at `frameRate`).
double audioAusPerSecond(std::string const& codec, double frameRate);
std::string ditFor(std::string const& codec);

// The `urn:x-lm:coded/v1.0` value (a JSON object as one string).
struct VideoTag
{
    std::string codec = "h264";
    std::string profile = "high";
    std::string level = "4.2";
    int width = 1920;
    int height = 1080;
    std::string rate = "50";
    std::string scan = "progressive";
    std::int64_t bitrate = 0;
    double gopSeconds = 1.0;
    int bframes = 0;
};

struct AudioTag
{
    std::string codec = "aac";
    std::string layout = "stereo";
    int channels = 2;
    int sampleRate = 48000;
    std::int64_t bitrate = 0;
    std::string language = "und";
    std::string label;
    std::string trackId;
};

std::string videoTagJson(VideoTag const& tag);
std::string audioTagJson(AudioTag const& tag);

// The parsed tag of a flow (either kind).
struct CodedInfo
{
    std::string kind; // "video" | "audio" | "" (no or invalid tag)
    std::string dit;
    std::string codec;
    VideoTag video;
    AudioTag audio;
    std::string raw; // the tag string as found
};
CodedInfo parseCodedTag(std::string const& tagJson);

// The MXL flow definition (§1.4).
struct FlowSpec
{
    std::string id;
    std::string label;
    std::string description;
    std::string group; // "<encoder instance>:<label>"
    std::int64_t grainRate = 2;
    std::string codedTag; // JSON object text
};
std::string flowDefinition(FlowSpec const& spec);
// The coded tag string of a flow definition, empty when it has none.
std::string codedTagOf(std::string const& flowDef);
std::string labelOf(std::string const& flowDef);

// UUIDv5(UUIDv5(URL namespace, seed), "/coded/video" | "/coded/audio/<track id>").
std::string seedUuid(std::string const& nmosSeed);
std::string videoFlowId(std::string const& nmosSeed);
std::string audioFlowId(std::string const& nmosSeed, std::string const& trackId);

// Annex B: true when the access unit holds a parameter set (H.264 SPS/PPS, HEVC VPS/SPS/PPS).
bool hasParameterSets(std::uint8_t const* data, std::size_t size, bool hevc);
// Annex B: true when the access unit holds an IDR (H.264) or IRAP (HEVC) slice.
bool hasIdr(std::uint8_t const* data, std::size_t size, bool hevc);

// One MXL entry as the reader sees it, without MXL.
struct Fragment
{
    std::uint64_t timestamp = 0;
    std::uint32_t offset = 0;
    bool complete = true;
    std::uint8_t const* data = nullptr;
    std::size_t size = 0;
};

// An access unit put together again.
struct AccessUnit
{
    AuHeader header;
    std::uint64_t dtsNs = 0; // the MXL event timestamp
    std::vector<std::uint8_t> data; // without the header
};

struct ReaderCounters
{
    std::uint64_t aus = 0;
    std::uint64_t overruns = 0;
    std::uint64_t sequenceGaps = 0;
    std::uint64_t brokenChains = 0;
    std::uint64_t badHeaders = 0;
    std::uint64_t dropped = 0; // complete AUs dropped while waiting for a sync point
};

// Reassembly and the drop/resync rules of §1.2. Feed it fragments in queue order; it returns
// complete AUs. It waits for a sync point at the start and again after an overrun (lost()), a
// sequence gap, a broken fragment chain, or a bad header.
class Assembler
{
public:
    enum class Result
    {
        None,     // fragment taken, nothing complete yet (or dropped)
        Complete, // `out` holds an AU
    };

    Result add(Fragment const& fragment, AccessUnit* out);
    // Entries were lost (MXL_ERR_OUT_OF_RANGE_TOO_LATE): the open AU is gone, resync.
    void lost();
    // Back to the start state (a new flow).
    void reset();
    [[nodiscard]] ReaderCounters const& counters() const { return counters_; }
    [[nodiscard]] bool waitingForSync() const { return needSync_; }

private:
    void breakChain();

    bool needSync_ = true;
    bool assembling_ = false;
    std::uint32_t expectOffset_ = 0;
    AccessUnit current_;
    bool haveSequence_ = false;
    std::uint32_t lastSequence_ = 0;
    ReaderCounters counters_;
};

// The fragments of an event of `total` bytes (header included) at `capacity` bytes per entry:
// (offset, size) pairs; the last one is the complete one.
std::vector<std::pair<std::uint32_t, std::uint32_t>> fragmentPlan(std::size_t total, std::size_t capacity);
// Copies bytes [offset, offset + size) of the concatenation header ‖ data into `out`.
void copyEventBytes(std::uint8_t const* header, std::uint8_t const* data, std::size_t dataSize, std::size_t offset, std::size_t size, std::uint8_t* out);
} // namespace srtgw::coded
