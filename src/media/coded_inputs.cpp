// Coded egress: the readers of a channel's coded receivers (coded_inputs.hpp).

#include "media/coded_inputs.hpp"

#include "coded/flow.hpp"
#include "util/logging.hpp"
#include "util/net.hpp"

#include <chrono>

namespace srtgw
{
namespace
{
using Clock = std::chrono::steady_clock;

// A reader that opens a flow starts at its oldest retained entry (up to the domain's history):
// the AUs before this much before the open are skipped, from the next sync point on.
constexpr std::int64_t kFreshNs = 300000000;

std::int64_t bitrateOf(coded::CodedInfo const& info)
{
    return info.kind == "video" ? info.video.bitrate : info.audio.bitrate;
}
} // namespace

std::int64_t codedNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

CodedInputs::CodedInputs(std::string channel, EgressSettings const& egress, std::atomic<bool> const& stop, EgressPipeline::CodedRouteFn routes,
    EgressPipeline::DomainPathFn domainPaths)
    : channel_(std::move(channel))
    , stop_(stop)
    , routes_(std::move(routes))
    , domainPaths_(std::move(domainPaths))
{
    for (std::size_t i = 0; i < egress.streams.size(); ++i)
    {
        auto input = std::make_unique<CodedStreamInput>();
        input->cfg = egress.streams[i];
        input->index = static_cast<int>(i);
        input->status.receiver = input->cfg.receiver;
        input->status.pid = codedStreamPid(egress, i);
        input->status.label = input->cfg.label;
        input->status.language = input->cfg.language;
        inputs_.push_back(std::move(input));
    }
    for (auto& input : inputs_)
    {
        input->thread = std::thread([this, in = input.get()] { read(in); });
    }
}

CodedInputs::~CodedInputs()
{
    quit_.store(true);
    for (auto& input : inputs_)
    {
        if (input->thread.joinable())
        {
            input->thread.join();
        }
    }
}

void CodedInputs::read(CodedStreamInput* input)
{
    coded::Reader reader;
    std::string openKey;
    bool fresh = false;
    std::int64_t openTai = 0;
    auto nextOpen = Clock::time_point{};
    while (!stop_.load() && !quit_.load())
    {
      try
      {
        FlowRoute const route = routes_ ? routes_(input->cfg.receiver) : FlowRoute{};
        std::string const key = route.active && !route.flowId.empty() ? route.domainId + "/" + route.flowId + "#" + std::to_string(route.generation) : "";
        if (key != openKey)
        {
            if (reader.isOpen())
            {
                log::info("coded_input_close", {{"channel", channel_}, {"stream", input->cfg.receiver}});
            }
            reader.close();
            openKey = key;
            nextOpen = {};
            std::lock_guard const lock{input->mu};
            input->status.flowId = route.active ? route.flowId : "";
            input->status.state = key.empty() ? "unrouted" : "waiting";
        }
        if (key.empty())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        if (!reader.isOpen())
        {
            if (Clock::now() < nextOpen)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            nextOpen = Clock::now() + std::chrono::milliseconds(200);
            std::string const path = domainPaths_ ? domainPaths_(route.domainId) : std::string();
            if (path.empty() || !reader.open(path, route.flowId))
            {
                continue;
            }
            fresh = true;
            openTai = static_cast<std::int64_t>(taiNowNs());
            log::info("coded_input_open", {{"channel", channel_}, {"stream", input->cfg.receiver}, {"flow", route.flowId}, {"codec", reader.info().codec},
                                              {"tag", reader.info().raw}});
            std::lock_guard const lock{input->mu};
            input->info = reader.info();
            input->haveInfo = !reader.info().kind.empty();
            input->status.codec = reader.info().codec;
            input->status.bitrate = bitrateOf(reader.info());
            if (input->cfg.language.empty())
            {
                input->status.language = reader.info().kind == "audio" ? reader.info().audio.language : "";
            }
            if (input->cfg.label.empty())
            {
                input->status.label = reader.info().kind == "audio" ? reader.info().audio.label : reader.label();
            }
            ++input->status.reopens;
            input->resumed = true;
        }
        coded::AccessUnit au;
        auto const status = reader.read(100000000, au);
        {
            std::lock_guard const lock{input->mu};
            input->status.overruns = reader.counters().overruns;
            input->status.gaps = reader.counters().sequenceGaps;
        }
        if (status == coded::Reader::Status::Gone)
        {
            log::info("coded_input_gone", {{"channel", channel_}, {"stream", input->cfg.receiver}, {"flow", route.flowId}});
            reader.close();
            nextOpen = {};
            continue;
        }
        if (status != coded::Reader::Status::Au)
        {
            continue;
        }
        if (fresh)
        {
            // Skip the flow's history: start at a sync point of now.
            if (!au.header.sync() || static_cast<std::int64_t>(au.dtsNs) + kFreshNs < openTai)
            {
                std::lock_guard const lock{input->mu};
                ++input->status.dropped;
                continue;
            }
            fresh = false;
        }
        coded::QueuedAu queued;
        queued.stream = input->index;
        queued.ptsNs = au.header.ptsNs;
        queued.dtsNs = static_cast<std::int64_t>(au.dtsNs);
        queued.flags = au.header.flags;
        queued.arrivalMs = codedNowMs();
        queued.data = std::move(au.data);
        std::lock_guard const lock{input->mu};
        input->incoming.push_back(std::move(queued));
        input->lastAuMs = codedNowMs();
      }
      catch (std::exception const& ex)
      {
          // A bad flow (or memory) must not take the gateway down: drop it, open it again.
          log::error("coded_input_failed", {{"channel", channel_}, {"stream", input->cfg.receiver}, {"error", ex.what()}});
          reader.close();
          nextOpen = Clock::now() + std::chrono::seconds(1);
      }
    }
    reader.close();
}
} // namespace srtgw
