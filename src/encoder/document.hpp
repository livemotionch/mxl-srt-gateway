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
std::string videoJson(Video const& video);
std::string trackJson(AudioTrack const& track);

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
