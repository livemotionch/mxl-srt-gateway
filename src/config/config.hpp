#pragma once

#include "media/format.hpp"
#include "media/matrix.hpp"
#include "srt/access.hpp"

#include <picojson/picojson.h>

#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace srtgw
{
struct ConfigError : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

struct SrtEndpointConfig
{
    std::string mode = "listener";
    std::string localAddress;
    int localPort = 0;
    std::string remoteHost;
    int remotePort = 0;
    int latencyMs = 200;
    std::string passphrase;
    int pbkeylen = 0;
    std::string streamId;
    std::vector<std::string> acceptedStreamIds;
    std::int64_t maxBandwidth = 0;
    int overhead = 25;
    int payloadSize = 1316;
    int connectTimeoutMs = 3000;
    std::vector<std::string> peerAllow;
    std::string exposure = "internal";
    // Egress listener: how many callers it serves at once, each with the same TS (SrtFanout;
    // 1-64). 1: one peer, a second one is turned away as `second_peer` (as before 1.5.1-lm.10).
    int maxCallers = 1;
};

// The highest srt.max_callers.
constexpr int kMaxCallers = 64;

struct BackupConfig
{
    bool enabled = false;
    SrtEndpointConfig endpoint;
    int failoverMs = 1000;
    int failbackMs = 5000;
    std::string force = "auto";
};

struct ProgramSelect
{
    std::string select = "first";
    int number = 0;
    std::string serviceName;
    int videoPid = 0;
    std::vector<int> audioPids;
};

// Coded egress (source "coded"): one TS stream from a coded receiver ("video", "audio-<n>").
// pid / language / label override what the flow's tags say (0 / empty: the tags', the default PID).
struct CodedStreamConfig
{
    std::string receiver;
    int pid = 0;
    std::string language;
    std::string label;
};

struct EgressSettings
{
    // "raw": the egress encodes the raw flows (as before). "coded": it muxes encoded flows
    // (mxl-encoder) from its coded receivers, in the order of `streams`, without any encoder.
    std::string source = "raw";
    std::vector<CodedStreamConfig> streams;
    std::string codec = "h264";
    int bitrate = 15000000;
    double gopSeconds = 1.0;
    int bframes = 0;
    std::string profile = "high";
    std::string level = "4.2";
    std::string preset = "veryfast";
    std::string tune = "zerolatency";
    int threads = 0; // libx264 threads; 0 = x264's own choice
    std::string nvencPreset = "p4";
    std::string nvencTune = "ull";
    std::vector<EgressAudioTrack> audioTracks;
    std::string serviceName = "SRTGW";
    std::string provider = "mxl-srt-gateway";
    int programNumber = 1;
    int pcrMs = 40;
    std::string mux = "cbr";
    int pmtPid = 4096;
    int videoPid = 256;
    int readOffsetGrains = 2;
};

// RTMP (Livemotion), both directions (SPECIFICATION.md §6.6, §6.7): set, the channel speaks RTMP
// instead of SRT (srt and backup unused).
// - caller: egress publishes its coded egress (FLV) to url/stream_key; ingest plays url/stream_key.
// - listener: the gateway listens on local_port (TCP, in SRT_PORT_RANGE) at
//   rtmp://<host>:<local_port>/live; the peer gives the stream key as the stream name: an ingest
//   takes one publisher (e.g. OBS), an egress serves one player. Another stream name is refused
//   (FFmpeg patched, docker/ffmpeg-rtmp-listen-key.patch).
struct RtmpConfig
{
    std::string mode = "caller";
    // caller: rtmp://host[:port]/app[/instance] or rtmps://…; the stream key goes after it.
    std::string url;
    // Secret like the SRT passphrase: never logged, returned only with secrets.
    std::string streamKey;
    // listener: the TCP port.
    int localPort = 0;
    [[nodiscard]] bool listener() const { return mode == "listener"; }
    [[nodiscard]] bool enabled() const { return listener() || !url.empty(); }
};

// The URL FFmpeg opens: url/stream_key (caller), rtmp://0.0.0.0:<port>/live/<stream_key> (listener).
std::string rtmpPublishUrl(RtmpConfig const& rtmp);
// The server for status and logs: the url without user info, or the listener's
// rtmp://0.0.0.0:<port>/live (never the stream key).
std::string rtmpServerLabel(RtmpConfig const& rtmp);
// What the far end of a listener opens, without the stream key: rtmp://<host>:<port>/live
// (empty for a caller).
std::string rtmpPeerUrl(RtmpConfig const& rtmp, std::string const& host);

struct ChannelConfig
{
    std::string id;
    std::string label;
    std::string direction = "ingest";
    bool enabled = true;
    SrtEndpointConfig srt;
    // Set: the channel speaks RTMP instead of SRT (srt and backup unused).
    RtmpConfig rtmp;
    BackupConfig backup;
    ProgramSelect program;
    VideoFormat target;
    std::string sourceScan = "auto";
    std::string deinterlacer = "bwdif";
    std::string scale = "bicubic";
    std::string aspect = "letterbox";
    int syncLatencyMs = 120;
    int holdMs = 500;
    std::string lossMode = "slate";
    double audioOffsetMs = 0.0;
    // Ingest: an audio error beyond this (against the video's timeline) is re-anchored at once
    // instead of slewed (SPECIFICATION.md §5.4).
    int avResyncMs = 40;
    // A/V sync contract v1 (`av`): stamp the ingest's video / audio this much later (0-1000 ms).
    // Applied live: not part of the channel's restart signature (channelSignature).
    double avVideoDelayMs = 0.0;
    double avAudioDelayMs = 0.0;
    std::vector<AudioOutput> audioOutputs;
    std::string decoder;
    std::string encoder;
    EgressSettings egress;
    // Filled from the process host address when a pipeline starts. Not part of the saved channel document.
    std::string announceAddress;
};

struct Config
{
    std::string hostId;
    std::string mxlDomainScanPath = "/Volumes/mxl";
    std::string mxlOutputDomainDir;
    std::string mxlOutputDomainId;
    std::string decoder = "auto";
    std::string encoder = "auto";
    // GPU copies of the ingest video flows (Livemotion, mxl-gpu): auto | off, and their host
    // grains: on-demand | always.
    std::string gpuFlows = "auto";
    std::string gpuFlowsHost = "on-demand";
    int srtPortMin = 9000;
    int srtPortMax = 9099;
    std::string nmosRegistryAddress;
    int nmosRegistryPort = 3210;
    std::string nmosQueryAddress;
    int nmosQueryPort = 3211;
    bool nmosDnsSd = false;
    int nmosPort = 3272;
    std::string nmosSeed;
    std::string nmosLabel;
    std::string nmosTagsJson;
    int webPort = 8120;
    // CSP frame-ancestors of the widget pages; /widgets answers CORS for these origins.
    std::string widgetFrameAncestors = "'self'";
    std::string logLevel = "info";
    // Address announced to NMOS, the UI and remote SRT callers.
    // NMOS_HOST_ADDRESS, or SRTGW_PUBLIC_IP when that is unset.
    std::string hostAddress;
    // SRT_PEER_URL_HOST: host in the peer URLs (status, UI) instead of the channel's or the
    // announced address, e.g. a node or edge name outside a pod network. Empty: not used.
    std::string peerUrlHost;
    std::int64_t historyDurationNs = 1000000000;
    std::string stateDir = "/config";
    int shutdownTimeoutS = 10;
    bool cleanupOnExit = false;
    // SRTGW_CONFIG_FILE (standalone): one file with the settings, the channels and their audio.
    std::string configFile;
    // Without a config file: the settings the gateway owns (STATE_DIR/settings.json) and the audio
    // matrices set through PUT /api/v1/channels/:id/matrix (STATE_DIR/channel-state.json).
    std::string settingsFile;
    std::string channelStateFile;
    std::vector<ChannelConfig> channels;
};

enum class ValueOrigin
{
    Default,
    File,
    Env,
};

struct LoadedConfig
{
    Config config;
    std::map<std::string, ValueOrigin> origin;
    bool restartRequired = false;
    // The environment loadFromSources was given (without SRTGW_CHANNELS_JSON), so a reload keeps its precedence.
    std::map<std::string, std::string> env;
    // Per channel id, the audio the gateway's own matrix set (a partial channel document:
    // {"audio_outputs": [...]} for an ingest, {"egress": {"audio_tracks": [...]}} for an egress).
    // Kept for ids that have no channel yet: it applies when the channel is created.
    std::map<std::string, std::string> channelState;
    // Per channel id, the audio its own document gave it (or the defaults), without the matrix: what
    // the channel goes back to when its stored matrix is dropped. Not stored; rebuilt from the documents.
    std::map<std::string, std::string> documentAudio;
    // loadConfig dropped stored channel state entries (no audio, not applicable, or replaced by a
    // seeded document's audio): ConfigStore writes channel-state.json once at start, so they stay dropped.
    bool channelStateDropped = false;
};

// A rejected PUT /api/v1/config: why, per setting.
struct SettingsError : ConfigError
{
    SettingsError(std::string const& message, std::map<std::string, std::string> fields)
        : ConfigError(message)
        , fields(std::move(fields))
    {
    }
    std::map<std::string, std::string> fields;
};

ChannelConfig defaultIngest(std::string const& id, int port);
ChannelConfig defaultEgress(std::string const& id);

LoadedConfig loadFromSources(std::map<std::string, std::string> const& fileValues, std::string const& channelsJsonFromFile,
    std::map<std::string, std::string> const& envValues);
std::map<std::string, std::string> environmentValues();
// SRTGW_CONFIG_FILE: its settings, its channels and (when given) its channel_state.
void readConfigFile(std::string const& path, std::map<std::string, std::string>* globals, std::string* channelsJson,
    std::map<std::string, std::string>* channelState = nullptr);
// What the gateway starts with: SRTGW_CONFIG_FILE when the environment names one, else the settings
// file and the channel state in STATE_DIR, both under the environment (`env`, environmentValues()).
LoadedConfig loadConfig(std::map<std::string, std::string> const& env);

// The settings the gateway owns and stores itself (settings.json; PUT /api/v1/config, export, import):
// DECODER, ENCODER, GPU_FLOWS, GPU_FLOWS_HOST, LOG_LEVEL. The others describe the host or the deployment and come from the
// environment (or SRTGW_CONFIG_FILE).
std::vector<std::string> ownedKeys();
bool isOwnedKey(std::string const& key);
// Whether a channel document sets the channel's audio itself (audio_outputs, audio_preset, or
// egress.audio_tracks / egress.audio_preset / an audio preset name in egress.preset).
bool documentSetsAudio(picojson::value const& document);
// The audio part of a channel, as LoadedConfig::channelState keeps it.
std::string channelAudioDocument(ChannelConfig const& channel);
// The audio part of a stored or imported channel state entry (audio_outputs, egress.audio_tracks, as
// arrays), "" when it has none. `skipped` gets the other keys.
std::string channelAudioPatch(picojson::value const& entry, std::vector<std::string>* skipped);
// The default audio of a new channel of that direction ("ingest", "egress").
std::string defaultAudioDocument(std::string const& direction);
// Why `value` is no valid value of the owned setting `key` ("" when it is; then `text` is the value).
std::string ownedValueError(std::string const& key, picojson::value const& value, std::string* text);
// The 400 body of a refused PUT /api/v1/config: {"error", "fields": {KEY: why}}.
std::string settingsErrorJson(SettingsError const& error);

std::string channelToJson(ChannelConfig const& channel, bool includeSecrets);
// What restarts a running channel when it changes: the channel document without `av` (applied live).
std::string channelSignature(ChannelConfig const& channel);
ChannelConfig channelFromJson(std::string const& json, ChannelConfig const* previous);
// PUT /api/v1/channels/:id: the document with the path's id when it has none (also "id": null).
std::string channelDocumentFor(std::string const& body, std::string const& id);
// GET /api/v1/config: every effective setting, `origin`, `restart_required`, `owned`, `settings_file`
// and the channels (no secrets unless asked; the config file is written with them).
std::string configToJson(LoadedConfig const& loaded, bool includeSecrets);
// GET /api/v1/config/export: what the gateway owns, {"format", "version": 2, "settings", "channel_state"}.
std::string exportJson(LoadedConfig const& loaded);
// GET /api/v1/config/export?format=env: the stored owned settings as KEY=value lines.
std::string exportEnv(LoadedConfig const& loaded);
// The answer of POST /api/v1/config/import: the configuration (no secrets) and, when there are any,
// `warnings` (strings).
std::string importAnswer(LoadedConfig const& loaded, std::vector<std::string> const& warnings);
// GET /api/v1/info: versions, the node label, the announced address and the config file.
std::string infoJson(Config const& config);

bool isRestartKey(std::string const& key);
std::vector<std::string> globalKeys();
void validateConfig(Config const& config);
std::string assignListenerPort(Config const& config, ChannelConfig const& channel);

AccessPolicy policyFor(SrtEndpointConfig const& endpoint);

// Coded egress: the PID of streams[index] (its own, else video_pid for the video, else
// video_pid + 1 + its index among the audio streams).
int codedStreamPid(EgressSettings const& egress, std::size_t index);
// CBR muxrate of a coded egress: per stream, its AUs in TS packets (the mean AU of
// bitrate / 8 / AUs per s, +5 % for AUs larger than the mean, plus the PES header, 19 bytes
// video / 14 audio, rounded up to whole 184-byte payloads of 188-byte packets), plus PAT, PMT
// and SDT (22 packets/s) and a PCR packet every pcr_ms, plus 2 %.
struct CodedRate
{
    std::int64_t bitrate = 0;
    double ausPerSecond = 0;
    bool video = false;
};
std::int64_t codedMuxrate(std::vector<CodedRate> const& streams, int pcrMs);
// "video" -> 0, "audio-<n>" -> n (1…16), else -1.
int codedReceiverIndex(std::string const& receiver);
} // namespace srtgw
