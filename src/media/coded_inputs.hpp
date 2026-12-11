#pragma once

// Coded egress: the readers of a channel's coded receivers (docs/encoded-flows-contract.md §4),
// one thread each with its own MXL instance (coded::Reader). They follow the receiver's
// activation, put each encoded flow's access units together from its next sync point on and
// queue them for the mux thread: the MPEG-TS mux (coded_egress.cpp) or the FLV mux of an RTMP
// egress (rtmp_egress.cpp).

#include "coded/au.hpp"
#include "coded/interleave.hpp"
#include "config/config.hpp"
#include "media/engine.hpp"

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace srtgw
{
struct CodedStreamInput
{
    CodedStreamConfig cfg;
    int index = 0;
    std::thread thread;
    // Guards everything below.
    std::mutex mu;
    std::deque<coded::QueuedAu> incoming;
    coded::CodedInfo info;
    bool haveInfo = false;
    CodedStreamStatus status;
    std::int64_t lastAuMs = 0;
    bool resumed = false; // the next AU follows a (re)open
};

// Wall-clock milliseconds (steady clock) as the readers stamp lastAuMs and arrivalMs.
std::int64_t codedNowMs();

class CodedInputs
{
public:
    // Starts one reader per egress stream; `stop` ends them as well as this object going away.
    CodedInputs(std::string channel, EgressSettings const& egress, std::atomic<bool> const& stop, EgressPipeline::CodedRouteFn routes,
        EgressPipeline::DomainPathFn domainPaths);
    ~CodedInputs();
    CodedInputs(CodedInputs const&) = delete;
    CodedInputs& operator=(CodedInputs const&) = delete;

    [[nodiscard]] std::size_t size() const { return inputs_.size(); }
    CodedStreamInput& operator[](std::size_t i) { return *inputs_[i]; }

private:
    void read(CodedStreamInput* input);

    std::string channel_;
    std::atomic<bool> const& stop_;
    EgressPipeline::CodedRouteFn routes_;
    EgressPipeline::DomainPathFn domainPaths_;
    std::atomic<bool> quit_{false};
    std::vector<std::unique_ptr<CodedStreamInput>> inputs_;
};
} // namespace srtgw
