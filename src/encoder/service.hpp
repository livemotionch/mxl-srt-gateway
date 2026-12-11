#pragma once

// mxl-encoder: reads raw MXL flows (one video receiver, up to 16 audio receivers), encodes them
// once and writes one encoded flow per stream (docs/encoded-flows-contract.md §1, §3).

#include "coded/au.hpp"
#include "config/config.hpp"
#include "encoder/document.hpp"
#include "media/engine.hpp"
#include "media/gpu_input.hpp"
#include "mxl/domain.hpp"

#include "mxl_handover/mxl_handover.hpp"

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

// The output flows of a document: spec and data item type per stream.
struct StreamFlow
{
    coded::FlowSpec spec;
    std::string dit;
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

    // Updates without interruption (third_party/mxl_handover, lm-mxl-stack
    // docs/function-handover.md): which grains this process writes. Set before start().
    void setHandover(mxl_handover::Handover* handover) { handover_ = handover; }
    // Writes the AUs of grain n (output ticks of the primary stream: video, else the audio).
    [[nodiscard]] bool writes(std::uint64_t n) const { return handover_ == nullptr || handover_->writes(n); }
    // A standby before its state is loaded encodes nothing.
    [[nodiscard]] bool idle() const { return handover_ != nullptr && handover_->is_standby() && !handover_->is_loaded(); }
    // A standby (the flows are another process's until it takes over).
    [[nodiscard]] bool standby() const { return handover_ != nullptr && handover_->is_standby(); }
    // The primary stream committed the AUs of grain n.
    void wrote(std::uint64_t n)
    {
        if (handover_ != nullptr)
        {
            handover_->wrote(n);
        }
    }
    // The tick the primary stream is at, and its rate.
    [[nodiscard]] std::uint64_t tickIndex() const { return tick_.load(); }
    void setTick(std::uint64_t n) { tick_.store(n); }
    [[nodiscard]] Rate primaryRate() const;
    // Every stream of the document has its flow open and encodes (a standby is warm).
    [[nodiscard]] bool warm() const;
    // Counts the frames for warm() from now on (after a load).
    void resetWarm();
    // The handover snapshot: the document and the receivers' activations (JSON).
    [[nodiscard]] std::string handoverSnapshot() const;
    // The flows of `document`; and why this process could not write them (a flow of the same id
    // and another definition exists): empty when it can.
    [[nodiscard]] std::vector<StreamFlow> streamFlows(Document const& document) const;
    [[nodiscard]] std::string takeOverProblem(Document const& document) const;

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
    mxl_handover::Handover* handover_ = nullptr;
    std::atomic<std::uint64_t> tick_{0};
    std::atomic<bool> hasVideo_{false}; // the video is the primary stream (tick, wrote)
};
} // namespace srtgw::encoder
