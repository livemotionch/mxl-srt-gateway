#include "encoder/document.hpp"

#include "coded/au.hpp"
#include "media/matrix.hpp"
#include "util/jsonutil.hpp"
#include "util/logging.hpp"

#include <algorithm>
#include <cmath>
#include <set>
#include <sstream>

namespace srtgw::encoder
{
namespace
{
bool oneOf(std::string const& value, std::initializer_list<char const*> options)
{
    return std::any_of(options.begin(), options.end(), [&](char const* option) { return value == option; });
}

[[noreturn]] void fail(std::string const& message)
{
    throw DocumentError(message);
}

// A number field: missing keeps `fallback`, anything but a number fails.
double number(picojson::value const& object, std::string const& key, double fallback, std::string const& where)
{
    auto const* obj = json::objectPtr(object);
    auto const it = obj->find(key);
    if (it == obj->end() || it->second.is<picojson::null>())
    {
        return fallback;
    }
    if (!it->second.is<double>())
    {
        fail(where + "." + key + " must be a number");
    }
    return it->second.get<double>();
}

std::string text(picojson::value const& object, std::string const& key, std::string const& fallback, std::string const& where)
{
    auto const* obj = json::objectPtr(object);
    auto const it = obj->find(key);
    if (it == obj->end() || it->second.is<picojson::null>())
    {
        return fallback;
    }
    if (!it->second.is<std::string>())
    {
        fail(where + "." + key + " must be a string");
    }
    return it->second.get<std::string>();
}

std::int64_t integer(picojson::value const& object, std::string const& key, std::int64_t fallback, std::string const& where, std::int64_t lo, std::int64_t hi)
{
    double const value = number(object, key, static_cast<double>(fallback), where);
    if (value != std::floor(value))
    {
        fail(where + "." + key + " must be a whole number");
    }
    if (value < static_cast<double>(lo) || value > static_cast<double>(hi))
    {
        fail(where + "." + key + " must be between " + std::to_string(lo) + " and " + std::to_string(hi));
    }
    return static_cast<std::int64_t>(value);
}

bool validTrackId(std::string const& id)
{
    if (id.empty() || id.size() > 32)
    {
        return false;
    }
    return std::all_of(id.begin(), id.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}

Video parseVideo(picojson::value const& value)
{
    std::string const where = "video";
    if (!value.is<picojson::object>())
    {
        fail("video must be an object or null");
    }
    Video video;
    EgressSettings const defaults;
    video.codec = text(value, "codec", video.codec, where);
    if (!oneOf(video.codec, {"h264", "hevc"}))
    {
        fail("video.codec must be h264 or hevc");
    }
    video.width = static_cast<int>(integer(value, "width", video.width, where, 16, 7680));
    video.height = static_cast<int>(integer(value, "height", video.height, where, 16, 4320));
    if (!allowedRaster(video.width, video.height))
    {
        fail("video raster " + std::to_string(video.width) + "x" + std::to_string(video.height) + " is not supported (1920x1080, 1280x720, 3840x2160)");
    }
    video.rate = text(value, "rate", video.rate, where);
    Rate rate;
    if (!parseRate(video.rate, &rate))
    {
        fail("video.rate " + video.rate + " is not a known rate (23.98, 24, 25, 29.97, 30, 50, 59.94, 60)");
    }
    video.rate = rate.name;
    video.scan = text(value, "scan", video.scan, where);
    if (!oneOf(video.scan, {"progressive", "interlaced"}))
    {
        fail("video.scan must be progressive or interlaced");
    }
    if (video.scan == "interlaced")
    {
        VideoFormat format = targetFormat(video);
        if (!allowedInterlace(format))
        {
            fail("interlaced video is 1920x1080 only, and its rate is the frame rate: \"25\" for 1080i50, \"29.97\" for 1080i59.94 (got " + video.rate +
                 " at " + std::to_string(video.width) + "x" + std::to_string(video.height) + ")");
        }
        if (video.codec == "hevc")
        {
            fail("HEVC interlaced encoding is not supported");
        }
    }
    video.bitrate = integer(value, "bitrate", defaults.bitrate, where, 100000, 200000000);
    video.gopSeconds = number(value, "gop_seconds", defaults.gopSeconds, where);
    if (video.gopSeconds < 0.04 || video.gopSeconds > 10.0)
    {
        fail("video.gop_seconds must be between 0.04 and 10");
    }
    video.bframes = static_cast<int>(integer(value, "bframes", defaults.bframes, where, 0, 4));
    video.profile = text(value, "profile", video.codec == "hevc" ? "main" : defaults.profile, where);
    video.level = text(value, "level", defaults.level, where);
    if (video.codec == "h264" && !oneOf(video.profile, {"baseline", "main", "high"}))
    {
        fail("video.profile must be baseline, main or high for h264");
    }
    if (video.codec == "hevc" && video.profile == "high")
    {
        video.profile = "main";
    }
    if (video.codec == "hevc" && !oneOf(video.profile, {"main"}))
    {
        // The encoder feeds 8-bit 4:2:0 (v210 is converted to yuv420p / NV12).
        fail("video.profile must be main for hevc (main10 needs 10-bit input, the encoder encodes 8-bit 4:2:0)");
    }
    if (video.codec == "h264" && video.profile == "baseline" && video.bframes > 0)
    {
        fail("video.bframes must be 0 with the h264 baseline profile");
    }
    if (video.codec == "h264" && video.profile == "baseline" && video.scan == "interlaced")
    {
        fail("interlaced h264 needs the main or high profile (baseline has no interlaced coding)");
    }
    {
        auto const& l = video.level;
        bool const levelOk = (l.size() == 1 && l[0] >= '1' && l[0] <= '6') ||
                             (l.size() == 3 && l[0] >= '1' && l[0] <= '6' && l[1] == '.' && l[2] >= '0' && l[2] <= '9');
        if (!levelOk)
        {
            fail("video.level must look like 4.2 (got " + l + ")");
        }
    }
    video.encoder = text(value, "encoder", video.encoder, where);
    if (!oneOf(video.encoder, {"auto", "nvenc", "cpu"}))
    {
        fail("video.encoder must be auto, nvenc or cpu");
    }
    video.preset = text(value, "preset", defaults.preset, where);
    video.tune = text(value, "tune", defaults.tune, where);
    video.threads = static_cast<int>(integer(value, "threads", defaults.threads, where, 0, 64));
    video.nvencPreset = text(value, "nvenc_preset", defaults.nvencPreset, where);
    video.nvencTune = text(value, "nvenc_tune", defaults.nvencTune, where);
    if (auto const loss = json::field(value, "loss"))
    {
        if (!loss->is<picojson::object>())
        {
            fail("video.loss must be an object");
        }
        video.loss.holdMs = static_cast<int>(integer(*loss, "hold_ms", video.loss.holdMs, "video.loss", 0, 600000));
        video.loss.then = text(*loss, "then", video.loss.then, "video.loss");
        if (!oneOf(video.loss.then, {"hold", "black", "slate"}))
        {
            fail("video.loss.then must be hold, black or slate");
        }
    }
    video.delayMs = number(value, "delay_ms", 0, where);
    if (!(video.delayMs >= 0 && video.delayMs <= 1000))
    {
        fail("video.delay_ms must be 0-1000");
    }
    return video;
}

AudioTrack parseTrack(picojson::value const& value, std::size_t index)
{
    std::string const where = "audio_tracks[" + std::to_string(index) + "]";
    if (!value.is<picojson::object>())
    {
        fail(where + " must be an object");
    }
    AudioTrack track;
    track.id = text(value, "id", "", where);
    if (!validTrackId(track.id))
    {
        fail(where + ".id must match [a-z0-9-]{1,32}");
    }
    track.codec = text(value, "codec", track.codec, where);
    if (!oneOf(track.codec, {"aac", "mp2", "s302m"}))
    {
        fail(where + ".codec must be aac, mp2 or s302m");
    }
    track.layout = text(value, "layout", track.codec == "s302m" ? "302m-2" : "stereo", where);
    if (track.codec == "aac" && !oneOf(track.layout, {"mono", "stereo", "5.1"}))
    {
        fail(where + ".layout must be mono, stereo or 5.1 for aac");
    }
    if (track.codec == "mp2" && !oneOf(track.layout, {"mono", "stereo"}))
    {
        fail(where + ".layout must be mono or stereo for mp2");
    }
    if (track.codec == "s302m" && !oneOf(track.layout, {"302m-2", "302m-4", "302m-6", "302m-8"}))
    {
        fail(where + ".layout must be 302m-2, 302m-4, 302m-6 or 302m-8 for s302m");
    }
    // SMPTE 302M has its own rate (its bitrate is ignored, GET shows the real one).
    track.bitrate = static_cast<int>(integer(value, "bitrate", 0, where, 0, track.codec == "s302m" ? 20000000 : 1536000));
    if (track.bitrate != 0 && track.codec != "s302m" && track.bitrate < 32000)
    {
        fail(where + ".bitrate must be at least 32000");
    }
    track.language = text(value, "language", track.language, where);
    if (track.language.size() != 3 || !std::all_of(track.language.begin(), track.language.end(), [](char c) { return c >= 'a' && c <= 'z'; }))
    {
        fail(where + ".language must be an ISO 639-2 code (three lower-case letters)");
    }
    track.label = text(value, "label", "", where);
    track.delayMs = number(value, "delay_ms", 0, where);
    if (!(track.delayMs >= 0 && track.delayMs <= 1000))
    {
        fail(where + ".delay_ms must be 0-1000");
    }
    auto const routes = json::field(value, "routes");
    if (!routes || !routes->is<picojson::array>())
    {
        fail(where + ".routes must be an array");
    }
    std::size_t i = 0;
    for (auto const& item : routes->get<picojson::array>())
    {
        std::string const at = where + ".routes[" + std::to_string(i++) + "]";
        if (!item.is<picojson::object>())
        {
            fail(at + " must be an object");
        }
        Route route;
        route.receiver = static_cast<int>(integer(item, "receiver", 0, at, 1, 16));
        route.channel = static_cast<int>(integer(item, "channel", 0, at, 1, 64));
        track.routes.push_back(route);
    }
    int const channels = trackChannels(track.layout);
    if (static_cast<int>(track.routes.size()) != channels)
    {
        fail(where + ".routes must have " + std::to_string(channels) + " entries for layout " + track.layout + " (has " + std::to_string(track.routes.size()) +
             ")");
    }
    return track;
}

std::string str(std::string const& s)
{
    return "\"" + log::jsonEscape(s) + "\"";
}
} // namespace

int trackChannels(std::string const& layout)
{
    if (layout == "mono")
    {
        return 1;
    }
    if (layout == "stereo")
    {
        return 2;
    }
    if (layout == "5.1")
    {
        return 6;
    }
    if (layout.starts_with("302m-"))
    {
        try
        {
            return std::stoi(layout.substr(5));
        }
        catch (...)
        {
            return 0;
        }
    }
    return 0;
}

int trackBitrate(AudioTrack const& track)
{
    if (track.codec == "s302m")
    {
        // 24-bit samples in 28-bit AES3 subframes, as FFmpeg's encoder reports it.
        return 48000 * trackChannels(track.layout) * 28;
    }
    if (track.bitrate > 0)
    {
        return track.bitrate;
    }
    return defaultAudioBitrate(track.codec, track.layout);
}

Document parseDocument(std::string const& text)
{
    std::string error;
    auto const root = json::parse(text, &error);
    if (!error.empty())
    {
        fail("invalid JSON: " + error);
    }
    if (!root.is<picojson::object>())
    {
        fail("the encoder document must be a JSON object");
    }
    Document document;
    document.name = json::fieldString(root, "name", "");
    auto const& obj = root.get<picojson::object>();
    if (auto const it = obj.find("video"); it != obj.end() && !it->second.is<picojson::null>())
    {
        document.video = parseVideo(it->second);
    }
    if (auto const it = obj.find("audio_tracks"); it != obj.end() && !it->second.is<picojson::null>())
    {
        if (!it->second.is<picojson::array>())
        {
            fail("audio_tracks must be an array");
        }
        auto const& tracks = it->second.get<picojson::array>();
        if (tracks.size() > 16)
        {
            fail("audio_tracks has more than 16 entries");
        }
        std::set<std::string> ids;
        for (std::size_t i = 0; i < tracks.size(); ++i)
        {
            auto track = parseTrack(tracks[i], i);
            if (!ids.insert(track.id).second)
            {
                fail("audio track id " + track.id + " is used twice");
            }
            document.audioTracks.push_back(std::move(track));
        }
    }
    return document;
}

std::string videoJson(Video const& v, bool withDelay)
{
    std::string out = "{\"codec\":" + str(v.codec) + ",\"width\":" + std::to_string(v.width) + ",\"height\":" + std::to_string(v.height) +
                      ",\"rate\":" + str(v.rate) + ",\"scan\":" + str(v.scan) + ",\"bitrate\":" + std::to_string(v.bitrate) +
                      ",\"gop_seconds\":" + picojson::value(v.gopSeconds).serialize() + ",\"bframes\":" + std::to_string(v.bframes) + ",\"profile\":" + str(v.profile) +
                      ",\"level\":" + str(v.level) + ",\"encoder\":" + str(v.encoder) + ",\"preset\":" + str(v.preset) + ",\"tune\":" + str(v.tune) +
                      ",\"threads\":" + std::to_string(v.threads) + ",\"nvenc_preset\":" + str(v.nvencPreset) + ",\"nvenc_tune\":" + str(v.nvencTune) +
                      ",\"loss\":{\"hold_ms\":" + std::to_string(v.loss.holdMs) + ",\"then\":" + str(v.loss.then) + "}";
    if (withDelay)
    {
        out += ",\"delay_ms\":" + picojson::value(v.delayMs).serialize();
    }
    return out + "}";
}

std::string trackJson(AudioTrack const& t, bool withDelay)
{
    std::string routes = "[";
    for (std::size_t i = 0; i < t.routes.size(); ++i)
    {
        routes += (i > 0 ? "," : "") + std::string("{\"receiver\":") + std::to_string(t.routes[i].receiver) + ",\"channel\":" + std::to_string(t.routes[i].channel) + "}";
    }
    routes += "]";
    return "{\"id\":" + str(t.id) + ",\"codec\":" + str(t.codec) + ",\"layout\":" + str(t.layout) + ",\"bitrate\":" + std::to_string(trackBitrate(t)) +
           ",\"language\":" + str(t.language) + ",\"label\":" + str(t.label) + ",\"routes\":" + routes +
           (withDelay ? ",\"delay_ms\":" + picojson::value(t.delayMs).serialize() : std::string()) + "}";
}

std::string documentJson(Document const& document)
{
    std::string out = "{\"name\":" + str(document.name) + ",\"video\":" + (document.video ? videoJson(*document.video) : std::string("null")) + ",\"audio_tracks\":[";
    for (std::size_t i = 0; i < document.audioTracks.size(); ++i)
    {
        out += (i > 0 ? "," : "") + trackJson(document.audioTracks[i]);
    }
    return out + "]}";
}

namespace
{
Rate documentRate(Document const& document)
{
    // An audio-only encoder ticks at 25 Hz (Service::apply).
    return document.video ? targetFormat(*document.video).rate : Rate{25, 1, "25"};
}
} // namespace

std::int64_t videoDelayFrames(Document const& document)
{
    if (!document.video)
    {
        return 0;
    }
    auto const rate = documentRate(document);
    return planAvDelay(document.video->delayMs, 0, rate.num, rate.den).videoFrames;
}

std::int64_t trackDelaySamples(Document const& document, AudioTrack const& track)
{
    auto const rate = documentRate(document);
    return planAvDelay(document.video ? document.video->delayMs : 0, track.delayMs, rate.num, rate.den).audioSamples;
}

std::string delayProblem(Document const& document, std::int64_t historyNs)
{
    auto const rate = documentRate(document);
    double const grainMs = 1000.0 * rate.den / rate.num;
    double const historyMs = static_cast<double>(historyNs) / 1e6;
    // The read offset (2 grains) and one grain of margin stay in the history too.
    double const reserveMs = (EgressSettings{}.readOffsetGrains + 1) * grainMs;
    auto const check = [&](double delayMs, std::string const& what) -> std::string {
        if (delayMs + reserveMs > historyMs + 1e-6)
        {
            std::ostringstream out;
            out << what << " " << delayMs << " ms is deeper than the MXL history holds (" << historyMs << " ms history, at most " << std::max(0.0, historyMs - reserveMs)
                << " ms of delay; raise MXL_HISTORY_DURATION_MS)";
            return out.str();
        }
        return {};
    };
    if (document.video)
    {
        auto const plan = planAvDelay(document.video->delayMs, 0, rate.num, rate.den);
        if (auto problem = check(plan.videoMs, "video.delay_ms"); !problem.empty())
        {
            return problem;
        }
    }
    for (auto const& track : document.audioTracks)
    {
        double const ms = static_cast<double>(trackDelaySamples(document, track)) / 48.0;
        if (auto problem = check(ms, "audio track " + track.id + " delay_ms"); !problem.empty())
        {
            return problem;
        }
    }
    return {};
}

EgressSettings egressSettings(Video const& video)
{
    EgressSettings s;
    s.codec = video.codec;
    s.bitrate = static_cast<int>(video.bitrate);
    s.gopSeconds = video.gopSeconds;
    s.bframes = video.bframes;
    s.profile = video.profile;
    s.level = video.level;
    s.preset = video.preset;
    s.tune = video.tune;
    s.threads = video.threads;
    s.nvencPreset = video.nvencPreset;
    s.nvencTune = video.nvencTune;
    s.audioTracks.clear();
    return s;
}

VideoFormat targetFormat(Video const& video)
{
    VideoFormat format;
    format.width = video.width;
    format.height = video.height;
    format.interlaced = video.scan == "interlaced";
    format.fieldOrder = "tff";
    parseRate(video.rate, &format.rate);
    return format;
}

std::string videoCodedTag(Video const& video)
{
    coded::VideoTag tag;
    tag.codec = video.codec;
    tag.profile = video.profile;
    tag.level = video.level;
    tag.width = video.width;
    tag.height = video.height;
    tag.rate = video.rate;
    tag.scan = video.scan;
    tag.bitrate = video.bitrate;
    tag.gopSeconds = video.gopSeconds;
    tag.bframes = video.bframes;
    return coded::videoTagJson(tag);
}

std::string audioCodedTag(AudioTrack const& track)
{
    coded::AudioTag tag;
    tag.codec = track.codec;
    tag.layout = track.layout;
    tag.channels = trackChannels(track.layout);
    tag.bitrate = trackBitrate(track);
    tag.language = track.language;
    tag.label = track.label;
    tag.trackId = track.id;
    return coded::audioTagJson(tag);
}

int audioReceiversUsed(Document const& document)
{
    int highest = 0;
    for (auto const& track : document.audioTracks)
    {
        for (auto const& route : track.routes)
        {
            highest = std::max(highest, route.receiver);
        }
    }
    return highest;
}
} // namespace srtgw::encoder
