#pragma once

#include "encoder/service.hpp"

#include <memory>
#include <string>

namespace srtgw::encoder
{
// IS-04/IS-05 node of mxl-encoder (docs/encoded-flows-contract.md §2): raw receivers (video,
// audio 1…16) and one coded source, flow and sender per encoded stream.
class EncoderNode
{
public:
    explicit EncoderNode(Service& service);
    ~EncoderNode();

    void start();
    void stop();
    [[nodiscard]] bool running() const;
    // True when no registry is configured, or the Query API lists this node.
    [[nodiscard]] bool registered() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace srtgw::encoder
