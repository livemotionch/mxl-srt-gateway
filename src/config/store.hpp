#pragma once

#include "config/config.hpp"

#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace srtgw
{
// The configuration while the gateway runs, and where it is kept:
//
// - without SRTGW_CONFIG_FILE (Livemotion's stack, a container with a state volume): the settings the
//   gateway owns (ownedKeys()) in STATE_DIR/settings.json, the audio matrices set through
//   PUT /api/v1/channels/:id/matrix in STATE_DIR/channel-state.json. The channels come from
//   SRTGW_CHANNELS_JSON and the channel API, from whoever owns them (the orchestrator); they are not
//   stored by the gateway. Every other setting comes from the environment.
// - with SRTGW_CONFIG_FILE (standalone): that one file holds the settings, the channels and their
//   channel_state, as before 1.5.1-lm.4.
//
// The environment wins over both and is never written.
class ConfigStore
{
public:
    explicit ConfigStore(LoadedConfig loaded);

    [[nodiscard]] LoadedConfig snapshot() const;
    [[nodiscard]] Config config() const;
    void setRestartRequired(bool value);
    // POST/PUT of a channel. A document that sets the channel's audio itself replaces the audio
    // stored for it; a new channel without audio of its own gets the stored audio.
    ChannelConfig upsertChannel(std::string const& jsonText);
    // PUT /api/v1/channels/:id/matrix: the patch (audio only) applies and is stored as the channel's state.
    ChannelConfig setChannelAudio(std::string const& jsonText);
    bool removeChannel(std::string const& id);
    // PUT /api/v1/config: the keys of `body` (a null resets one). Without a config file only the owned
    // settings; a setting the environment sets is refused either way. SettingsError names each refused key.
    void putSettings(picojson::value const& body);
    // `values` are saved; the keys in `reset` go back to the default (or the environment's value).
    void replaceGlobals(std::map<std::string, std::string> const& values, std::set<std::string> const& reset = {});
    // POST /api/v1/config/import: applies the owned settings and the channel state of an export
    // (exportJson, or an older full export), nothing else. Returns warnings for what it skipped.
    std::vector<std::string> importJson(std::string const& text);
    // The same for KEY=value lines.
    std::vector<std::string> importEnv(std::string const& text);

private:
    LoadedConfig reloadUnlocked(std::map<std::string, std::string> const& values, std::set<std::string> const& reset) const;
    // `replaceState`: the import is a channel_state as a whole (an export of 1.5.1-lm.4 or later).
    std::vector<std::string> importSettingsUnlocked(std::map<std::string, std::string> const& given, std::vector<std::string> warnings,
        std::map<std::string, std::string> const& channelState, bool replaceState);
    ChannelConfig upsertUnlocked(std::string const& jsonText, bool storeAudio);
    void saveSettingsUnlocked(LoadedConfig const& loaded) const;
    // Writes `next`'s channel state (with a config file: the whole file, and a failure throws), before
    // `next` is committed, so a refused write changes nothing.
    void saveChannelStateUnlocked(LoadedConfig const& next) const;

    mutable std::mutex mutex_;
    LoadedConfig loaded_;
};
} // namespace srtgw
