#pragma once

// The mxl-encoder document (docs/encoded-flows-contract.md §3.2).

#include "config/config.hpp"

#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace srtgw::encoder
{
struct DocumentError : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

struct Loss
{
    int holdMs = 500;
    std::string then = "slate"; // hold | black | slate
};

struct Video
{
    std::string codec = "h264";
    int width = 1920;
    int height = 1080;
    std::string rate = "50";
    std::string scan = "progressive";
    std::int64_t bitrate = 15000000;
    double gopSeconds = 1.0;
    int bframes = 0;
    std::string profile = "high";
    std::string level = "4.2";
    std::string encoder = "auto"; // auto | nvenc | cpu
    std::string preset = "veryfast";
    std::string tune = "zerolatency";
    int threads = 0;
    std::string nvencPreset = "p4";
    std::string nvencTune = "ull";
    Loss loss;
    // A/V sync contract v1: read the video this much later (ms, 0-1000), rounded up to whole frames.
    double delayMs = 0;
};

struct Route
{
    int receiver = 1; // 1…16
    int channel = 1;  // 1-based channel of that receiver's flow
};

struct AudioTrack
{
    std::string id;
    std::string codec = "aac"; // aac | mp2 | s302m
    std::string layout = "stereo";
    int bitrate = 0; // 0: the gateway's default for codec and layout
    std::string language = "und";
    std::string label;
    std::vector<Route> routes;
    // A/V sync contract v1: read this track this much later (ms, 0-1000), plus the video delay's
    // rounding excess.
    double delayMs = 0;
};

struct Document
{
    std::string name;
    std::optional<Video> video;
    std::vector<AudioTrack> audioTracks;
};

// Throws DocumentError with a message fit for a 400 answer.
Document parseDocument(std::string const& json);
std::string documentJson(Document const& document);
// `withDelay` false: without `delay_ms`, the stream's restart signature (a delay applies live).
std::string videoJson(Video const& video, bool withDelay = true);
std::string trackJson(AudioTrack const& track, bool withDelay = true);

// A/V sync contract v1: the delays the encoder reads with, by the video rate (planAvDelay): the
// video's frames, and each track's samples (its delay + the video's rounding excess).
std::int64_t videoDelayFrames(Document const& document);
std::int64_t trackDelaySamples(Document const& document, AudioTrack const& track);
// Why the MXL history (`historyNs`, MXL_HISTORY_DURATION_MS) cannot hold the document's delays
// (they are read that much further back than the read offset of 2 grains); empty when it can.
std::string delayProblem(Document const& document, std::int64_t historyNs);

// Channels of a track layout: mono 1, stereo 2, 5.1 6, 302m-2|4|6|8.
int trackChannels(std::string const& layout);
// The bitrate a track is encoded at (its own, else the gateway's default).
int trackBitrate(AudioTrack const& track);
// The video settings as the gateway's egress settings and target format.
EgressSettings egressSettings(Video const& video);
VideoFormat targetFormat(Video const& video);
// The `urn:x-lm:coded/v1.0` tag of a stream: the same string in the MXL flow definition and on
// the IS-04 flow (contract §1.4, §2).
std::string videoCodedTag(Video const& video);
std::string audioCodedTag(AudioTrack const& track);

// The highest audio receiver (1…16) any track routes from; 0 when none.
int audioReceiversUsed(Document const& document);
} // namespace srtgw::encoder
