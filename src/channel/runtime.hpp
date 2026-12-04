#pragma once

#include "config/store.hpp"
#include "media/engine.hpp"
#include "nmos/ids.hpp"
#include "ops/metrics.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace srtgw
{
class ChannelManager
{
public:
    explicit ChannelManager(ConfigStore& store);
    ~ChannelManager();

    void start();
    void stop();
    [[nodiscard]] bool ready() const;
    [[nodiscard]] std::string statusJson() const;
    [[nodiscard]] std::string channelJson(std::string const& id, bool found) const;
    [[nodiscard]] std::vector<std::uint8_t> thumbnail(std::string const& id) const;
    [[nodiscard]] ProcessMetrics metrics() const;
    void setRoute(std::string const& id, bool video, FlowRoute route);
    [[nodiscard]] FlowRoute route(std::string const& id, bool video) const;
    // Coded egress receivers ("video", "audio-<n>").
    void setCodedRoute(std::string const& id, std::string const& receiver, FlowRoute route);
    [[nodiscard]] FlowRoute codedRoute(std::string const& id, std::string const& receiver) const;
    [[nodiscard]] std::string domainPath(std::string const& domainId) const;
    [[nodiscard]] std::shared_ptr<MxlDomain> outputDomain() const;
    [[nodiscard]] NmosIds ids() const;
    // A/V sync contract v1: one channel's `GET /api/v1/av` entry (from its config and what its
    // running pipeline applies), and the delays applied to a running ingest at once.
    [[nodiscard]] std::string avEntryJson(ChannelConfig const& channel) const;
    void applyAv(std::string const& id, double videoDelayMs, double audioDelayMs);

private:
    void supervise();
    std::shared_ptr<MxlDomain> openInput(std::string const& domainId, bool* mirror);
    void launch(ChannelConfig const& channel);
    void loadRoutes();
    void saveRoutes() const;

    ConfigStore& store_;
    std::shared_ptr<MxlDomain> output_;
    NmosIds ids_;
    std::atomic<bool> stop_{true};
    std::atomic<bool> ready_{false};
    std::thread supervisor_;
    mutable std::mutex mu_;
    struct Slot
    {
        std::string signature;
        std::unique_ptr<IngestPipeline> ingest;
        std::unique_ptr<EgressPipeline> egress;
    };
    std::map<std::string, Slot> slots_;
    // Asks a slot's pipeline to stop, without waiting.
    static void stopSlot(Slot& slot);
    std::map<std::string, FlowRoute> videoRoutes_;
    std::map<std::string, FlowRoute> audioRoutes_;
    // channel id -> receiver -> route
    std::map<std::string, std::map<std::string, FlowRoute>> codedRoutes_;
    std::uint64_t routeGeneration_ = 0;
};
} // namespace srtgw
