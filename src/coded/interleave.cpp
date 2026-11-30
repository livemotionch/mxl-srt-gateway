#include "coded/interleave.hpp"

namespace srtgw::coded
{
Interleaver::Interleaver(int streams, std::int64_t waitMs)
    : streams_(static_cast<std::size_t>(streams > 0 ? streams : 0))
    , waitMs_(waitMs)
{
}

void Interleaver::push(QueuedAu au)
{
    if (au.stream < 0 || au.stream >= static_cast<int>(streams_.size()))
    {
        return;
    }
    auto& stream = streams_[static_cast<std::size_t>(au.stream)];
    if (!stream.seen || au.dtsNs > stream.latestDts)
    {
        stream.latestDts = au.dtsNs;
    }
    stream.seen = true;
    stream.queue.push_back(std::move(au));
}

void Interleaver::setActive(int stream, bool active)
{
    if (stream >= 0 && stream < static_cast<int>(streams_.size()))
    {
        streams_[static_cast<std::size_t>(stream)].active = active;
    }
}

void Interleaver::clear(int stream)
{
    if (stream >= 0 && stream < static_cast<int>(streams_.size()))
    {
        streams_[static_cast<std::size_t>(stream)].queue.clear();
    }
}

std::size_t Interleaver::queued(int stream) const
{
    if (stream >= 0 && stream < static_cast<int>(streams_.size()))
    {
        return streams_[static_cast<std::size_t>(stream)].queue.size();
    }
    return 0;
}

std::optional<QueuedAu> Interleaver::pop(std::int64_t nowMs)
{
    int best = -1;
    for (std::size_t i = 0; i < streams_.size(); ++i)
    {
        auto const& queue = streams_[i].queue;
        if (!queue.empty() && (best < 0 || queue.front().dtsNs < streams_[static_cast<std::size_t>(best)].queue.front().dtsNs))
        {
            best = static_cast<int>(i);
        }
    }
    if (best < 0)
    {
        return std::nullopt;
    }
    auto& candidate = streams_[static_cast<std::size_t>(best)].queue.front();
    bool ready = nowMs - candidate.arrivalMs >= waitMs_;
    if (!ready)
    {
        ready = true;
        for (std::size_t i = 0; i < streams_.size(); ++i)
        {
            auto const& other = streams_[i];
            if (static_cast<int>(i) == best || !other.active)
            {
                continue;
            }
            if (!other.seen || other.latestDts < candidate.dtsNs)
            {
                ready = false;
                break;
            }
        }
    }
    if (!ready)
    {
        return std::nullopt;
    }
    QueuedAu out = std::move(candidate);
    streams_[static_cast<std::size_t>(best)].queue.pop_front();
    return out;
}
} // namespace srtgw::coded
