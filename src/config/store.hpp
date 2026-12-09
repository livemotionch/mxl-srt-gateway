#pragma once

#include "config/config.hpp"

#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace srtgw
{
class ConfigStore
{
public:
    explicit ConfigStore(LoadedConfig loaded);

    [[nodiscard]] LoadedConfig snapshot() const;
    [[nodiscard]] Config config() const;
    void setRestartRequired(bool value);
    ChannelConfig upsertChannel(std::string const& jsonText);
    bool removeChannel(std::string const& id);
    // `values` are saved; the keys in `reset` go back to the default (or the environment's value).
    void replaceGlobals(std::map<std::string, std::string> const& values, std::set<std::string> const& reset = {});
    // Replaces the settings and the channels. Returns warnings for the import's answer.
    std::vector<std::string> importJson(std::string const& text);
    void importEnv(std::string const& text);
    void save() const;

private:
    void persistUnlocked() const;

    mutable std::mutex mutex_;
    LoadedConfig loaded_;
};
} // namespace srtgw
