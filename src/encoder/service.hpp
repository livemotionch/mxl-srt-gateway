#pragma once

// mxl-encoder: reads raw MXL flows (one video receiver, up to 16 audio receivers), encodes them
// once and writes one encoded flow per stream (docs/encoded-flows-contract.md §1, §3).

#include "config/config.hpp"
#include "encoder/document.hpp"
#include "media/engine.hpp"
#include "media/gpu_input.hpp"
#include "mxl/domain.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace srtgw::encoder
{
inline constexpr int kAudioReceivers = 16;

// The process settings mxl-encoder takes from the environment (§3.1).
struct Settings
{
    Config config; // NMOS, MXL, ports, state dir: the gateway's names and meaning
    std::string name;         // ENCODER_NAME
    std::string hardware = "auto"; // ENCODER: auto | nvenc | cpu (a document's video.encoder auto follows it)
    std::string instance;     // group hint prefix: NMOS_LABEL, else the name
};

struct StreamIds
{
    std::string flow;   // MXL event flow = NMOS flow
    std::string source;
    std::string sender;
};

// Stable ids under the encoder's seed (§1.4).
struct EncoderIds
{
    std::string seed; // NMOS_SEED
    std::string node;
    std::string device;
    std::string videoReceiver;
    std::string audioReceiver(int n) const; // n = 1…16
    StreamIds video() const;
    StreamIds audio(std::string const& trackId) const;
};
EncoderIds makeEncoderIds(std::string const& seed);

struct VideoStatus
{
    std::string state = "stopped"; // stopped | waiting | running | no_signal | error
    std::string error;
    double fps = 0;
    double bitrateBps = 0;
    std::string codec; // ffmpeg encoder name
    std::string codecHw; // nvenc | none | ""
    double codecDelayMs = 0;
    bool substitute = false;
    std::uint64_t frames = 0;
    std::uint64_t substituteFrames = 0;
    std::uint64_t repeatedFrames = 0;
    std::uint64_t idrFrames = 0;
    std::uint64_t writeErrors = 0;
    std::uint64_t bytes = 0;
    std::uint64_t flowReopens = 0;
    std::string source; // the source raster seen
    gpuinput::Status input; // GPU_FLOWS: the video from the flow's GPU copy or its host grains
};

struct AudioStatus
{
    std::string id;
    std::string state = "stopped";
    std::string error;
    std::string codec;
    bool substitute = false;
    std::uint64_t aus = 0;
    std::uint64_t bytes = 0;
    std::uint64_t substituteAus = 0;
    std::uint64_t writeErrors = 0;
    double bitrateBps = 0;
};

class Service
{
public:
    explicit Service(Settings settings);
    ~Service();

    void start(Document document);
    void stop();
    void requestStop();

    // Replaces the document: restarts only the streams whose settings changed.
    void apply(Document document);
    [[nodiscard]] Document document() const;
    [[nodiscard]] Settings const& settings() const { return settings_; }
    [[nodiscard]] EncoderIds const& ids() const { return ids_; }
    [[nodiscard]] std::string const& outputDomainId() const { return settings_.config.mxlOutputDomainId; }

    // IS-05 activations of the raw receivers. `audio` 0 is the video receiver, else 1…16.
    void setRoute(int receiver, FlowRoute route);
    [[nodiscard]] FlowRoute route(int receiver) const;

    [[nodiscard]] std::string statusJson() const;
    [[nodiscard]] std::string metrics() const;
    // Changes whenever the stream set or a stream's settings change (the NMOS node resyncs).
    [[nodiscard]] std::uint64_t generation() const { return generation_.load(); }

    // Resolves an input domain by id (a fresh MXL instance each call).
    std::shared_ptr<MxlDomain> inputDomain(std::string const& domainId) const;
    std::shared_ptr<MxlDomain> outputDomain() const { return output_; }

    struct VideoStream;
    struct AudioEngine;

private:
    Settings settings_;
    EncoderIds ids_;
    std::shared_ptr<MxlDomain> output_;
    mutable std::mutex mu_;
    Document document_;
    std::unique_ptr<VideoStream> video_;
    std::unique_ptr<AudioEngine> audio_;
    mutable std::mutex routesMu_;
    FlowRoute routes_[1 + kAudioReceivers];
    std::atomic<std::uint64_t> generation_{1};
    bool started_ = false;
};
} // namespace srtgw::encoder
