#include "srt/caller_queue.hpp"

#include <algorithm>

namespace srtgw
{
bool CallerQueue::push(std::uint8_t const* data, std::size_t size, std::int64_t nowMs)
{
    if (ageMs(nowMs) > behindMs_ || bytes_ + size > maxBytes_)
    {
        return false;
    }
    Chunk chunk;
    chunk.data.assign(data, data + size);
    chunk.queuedMs = nowMs;
    bytes_ += size;
    chunks_.push_back(std::move(chunk));
    return true;
}

bool CallerQueue::pop(std::vector<std::uint8_t>& out)
{
    if (chunks_.empty())
    {
        return false;
    }
    out = std::move(chunks_.front().data);
    bytes_ -= out.size();
    chunks_.pop_front();
    return true;
}

std::int64_t CallerQueue::ageMs(std::int64_t nowMs) const
{
    return chunks_.empty() ? 0 : std::max<std::int64_t>(0, nowMs - chunks_.front().queuedMs);
}

void CallerQueue::clear()
{
    chunks_.clear();
    bytes_ = 0;
}

std::int64_t callerBehindMs(int latencyMs)
{
    return std::max<std::int64_t>(1000, 2LL * std::max(latencyMs, 0));
}
} // namespace srtgw
