#include "config/store.hpp"

#include "util/jsonutil.hpp"
#include "util/logging.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <set>
#include <sstream>

#include <fcntl.h>
#include <unistd.h>

namespace srtgw
{
namespace
{
// The settings as their keys' strings, the way a config file holds them.
std::map<std::string, std::string> globalValues(Config const& config)
{
    return {
        {"HOST_ID", config.hostId},
        {"MXL_DOMAIN_SCAN_PATH", config.mxlDomainScanPath},
        {"MXL_OUTPUT_DOMAIN_DIR", config.mxlOutputDomainDir},
        {"MXL_OUTPUT_DOMAIN_ID", config.mxlOutputDomainId},
        {"DECODER", config.decoder},
        {"ENCODER", config.encoder},
        {"GPU_FLOWS", config.gpuFlows},
        {"GPU_FLOWS_HOST", config.gpuFlowsHost},
        {"SRT_PORT_RANGE", std::to_string(config.srtPortMin) + "-" + std::to_string(config.srtPortMax)},
        {"NMOS_REGISTRY_ADDRESS", config.nmosRegistryAddress},
        {"NMOS_REGISTRY_PORT", std::to_string(config.nmosRegistryPort)},
        {"NMOS_QUERY_ADDRESS", config.nmosQueryAddress},
        {"NMOS_QUERY_PORT", std::to_string(config.nmosQueryPort)},
        {"NMOS_DNS_SD", config.nmosDnsSd ? "true" : "false"},
        {"NMOS_PORT", std::to_string(config.nmosPort)},
        {"NMOS_SEED", config.nmosSeed},
        {"NMOS_LABEL", config.nmosLabel},
        {"NMOS_TAGS", config.nmosTagsJson},
        {"WEB_PORT", std::to_string(config.webPort)},
        {"WIDGET_FRAME_ANCESTORS", config.widgetFrameAncestors},
        {"LOG_LEVEL", config.logLevel},
        {"NMOS_HOST_ADDRESS", config.hostAddress},
        {"SRTGW_PUBLIC_IP", config.hostAddress},
        {"SRT_PEER_URL_HOST", config.peerUrlHost},
        {"MXL_HISTORY_DURATION_MS", std::to_string(config.historyDurationNs / 1000000)},
        {"SRTGW_HISTORY_DURATION_NS", std::to_string(config.historyDurationNs)},
        {"STATE_DIR", config.stateDir},
        {"SHUTDOWN_TIMEOUT_S", std::to_string(config.shutdownTimeoutS)},
        {"MXL_CLEANUP_ON_EXIT", config.cleanupOnExit ? "true" : "false"},
    };
}

// Whether `after` differs from `before` in a setting that only a restart applies. Channels are not
// among them: the channel supervisor restarts the changed channels, starts the new ones and stops the
// removed ones by itself.
bool restartNeeded(Config const& before, Config const& after)
{
    auto const was = globalValues(before);
    auto const now = globalValues(after);
    for (auto const& key : globalKeys())
    {
        if (!isRestartKey(key))
        {
            continue;
        }
        auto const a = was.find(key);
        auto const b = now.find(key);
        if ((a == was.end()) != (b == now.end()) || (a != was.end() && a->second != b->second))
        {
            return true;
        }
    }
    return false;
}

// The settings that come from the config file (or were saved or imported), as the file holds them.
// Defaults, derived values (NMOS_QUERY_ADDRESS from the registry, NMOS_SEED and the output domain
// from HOST_ID, ...) and the environment's values are not among them, so they stay derived.
std::map<std::string, std::string> fileGlobals(LoadedConfig const& loaded)
{
    std::map<std::string, std::string> values;
    for (auto const& item : globalValues(loaded.config))
    {
        auto const origin = loaded.origin.find(item.first);
        if (origin != loaded.origin.end() && origin->second == ValueOrigin::File)
        {
            values.insert(item);
        }
    }
    return values;
}

// The other name of the same setting, or "".
std::string aliasOf(std::string const& key)
{
    static std::map<std::string, std::string> const aliases = {
        {"NMOS_HOST_ADDRESS", "SRTGW_PUBLIC_IP"},
        {"SRTGW_PUBLIC_IP", "NMOS_HOST_ADDRESS"},
        {"MXL_HISTORY_DURATION_MS", "SRTGW_HISTORY_DURATION_NS"},
        {"SRTGW_HISTORY_DURATION_NS", "MXL_HISTORY_DURATION_MS"},
    };
    auto const it = aliases.find(key);
    return it == aliases.end() ? std::string() : it->second;
}

// Writes `text` to `path` through a temporary file in the same directory (fsync, rename), so a
// crash leaves the old file or the new one, never a half-written one.
void writeFileAtomically(std::string const& path, std::string const& text)
{
    std::error_code ec;
    auto const parent = std::filesystem::path(path).parent_path();
    if (!parent.empty())
    {
        std::filesystem::create_directories(parent, ec);
    }
    auto const temporary = path + ".tmp";
    int const fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
    {
        throw ConfigError("cannot write " + temporary + ": " + std::strerror(errno));
    }
    std::size_t done = 0;
    bool ok = true;
    while (done < text.size())
    {
        auto const n = ::write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n <= 0)
        {
            ok = false;
            break;
        }
        done += static_cast<std::size_t>(n);
    }
    ok = ok && ::fsync(fd) == 0;
    ok = (::close(fd) == 0) && ok;
    if (!ok)
    {
        ::unlink(temporary.c_str());
        throw ConfigError("cannot write " + temporary);
    }
    if (std::rename(temporary.c_str(), path.c_str()) != 0)
    {
        ::unlink(temporary.c_str());
        throw ConfigError("cannot replace " + path + ": " + std::strerror(errno));
    }
}

picojson::value channelStateJson(std::map<std::string, std::string> const& state)
{
    picojson::object out;
    for (auto const& item : state)
    {
        std::string error;
        out[item.first] = json::parse(item.second, &error);
    }
    return picojson::value(out);
}

// SRTGW_CONFIG_FILE: the settings that come from the file (see fileGlobals), the channels with their
// secrets and the channel state.
std::string configFileText(LoadedConfig const& loaded)
{
    std::string error;
    auto document = json::parse(configToJson(loaded, true), &error);
    auto& object = document.get<picojson::object>();
    for (auto const& key : globalKeys())
    {
        auto const origin = loaded.origin.find(key);
        if (origin == loaded.origin.end() || origin->second != ValueOrigin::File)
        {
            object.erase(key);
        }
    }
    for (auto const* meta : {"origin", "restart_required", "owned", "settings_file"})
    {
        object.erase(meta);
    }
    object["channel_state"] = channelStateJson(loaded.channelState);
    return document.serialize() + "\n";
}

// The keys present (and not null) in an object, as one list for a warning.
std::string joined(std::vector<std::string> const& keys)
{
    std::string out;
    for (auto const& key : keys)
    {
        out += (out.empty() ? "" : ", ") + key;
    }
    return out;
}

std::string lowerCase(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// The default of an owned setting (loadFromSources).
std::string ownedDefault(std::string const& key)
{
    return key == "LOG_LEVEL" ? "info" : "auto";
}

ChannelConfig* channelById(Config& config, std::string const& id)
{
    for (auto& channel : config.channels)
    {
        if (channel.id == id)
        {
            return &channel;
        }
    }
    return nullptr;
}
} // namespace

ConfigStore::ConfigStore(LoadedConfig loaded)
    : loaded_(std::move(loaded))
{
}

LoadedConfig ConfigStore::snapshot() const
{
    std::lock_guard const lock{mutex_};
    return loaded_;
}

Config ConfigStore::config() const
{
    std::lock_guard const lock{mutex_};
    return loaded_.config;
}

void ConfigStore::setRestartRequired(bool value)
{
    std::lock_guard const lock{mutex_};
    loaded_.restartRequired = value;
}

void ConfigStore::saveSettingsUnlocked(LoadedConfig const& loaded) const
{
    if (!loaded.config.configFile.empty())
    {
        writeFileAtomically(loaded.config.configFile, configFileText(loaded));
        return;
    }
    if (loaded.config.settingsFile.empty())
    {
        return;
    }
    // Only the owned settings that were set (origin File): no default, no environment value, no
    // channel. A null reset removes the key.
    auto const values = globalValues(loaded.config);
    picojson::object out;
    for (auto const& key : ownedKeys())
    {
        auto const origin = loaded.origin.find(key);
        if (origin != loaded.origin.end() && origin->second == ValueOrigin::File)
        {
            out[key] = picojson::value(values.at(key));
        }
    }
    writeFileAtomically(loaded.config.settingsFile, picojson::value(out).serialize(true));
}

void ConfigStore::saveChannelStateUnlocked() const
{
    if (!loaded_.config.configFile.empty())
    {
        writeFileAtomically(loaded_.config.configFile, configFileText(loaded_));
        return;
    }
    if (loaded_.config.channelStateFile.empty())
    {
        return;
    }
    // The matrix already applies live: a state volume that cannot be written costs it after a
    // restart, it does not refuse the change.
    try
    {
        picojson::object out;
        out["version"] = picojson::value(1.0);
        out["channel_state"] = channelStateJson(loaded_.channelState);
        writeFileAtomically(loaded_.config.channelStateFile, picojson::value(out).serialize(true));
    }
    catch (ConfigError const& ex)
    {
        log::warn("channel_state_not_saved", {{"file", loaded_.config.channelStateFile}, {"error", ex.what()}});
    }
}

ChannelConfig ConfigStore::upsertChannel(std::string const& jsonText)
{
    std::lock_guard const lock{mutex_};
    return upsertUnlocked(jsonText, false);
}

ChannelConfig ConfigStore::setChannelAudio(std::string const& jsonText)
{
    std::lock_guard const lock{mutex_};
    return upsertUnlocked(jsonText, true);
}

ChannelConfig ConfigStore::upsertUnlocked(std::string const& jsonText, bool storeAudio)
{
    std::string error;
    auto const root = json::parse(jsonText, &error);
    if (!error.empty())
    {
        throw ConfigError(error);
    }
    auto id = json::fieldString(root, "id", "");
    ChannelConfig const* previous = id.empty() ? nullptr : channelById(loaded_.config, id);
    auto updated = channelFromJson(jsonText, previous);
    if (updated.id.empty())
    {
        int n = 1;
        while (true)
        {
            auto const candidate = "ch" + std::to_string(n++);
            if (channelById(loaded_.config, candidate) == nullptr)
            {
                updated.id = candidate;
                if (updated.label.empty())
                {
                    updated.label = candidate;
                }
                break;
            }
        }
    }
    if (updated.srt.mode != "caller" && updated.srt.localPort == 0)
    {
        auto const assigned = assignListenerPort(loaded_.config, updated);
        if (assigned.empty())
        {
            throw ConfigError("no free port in SRT_PORT_RANGE");
        }
        updated.srt.localPort = std::stoi(assigned);
    }
    auto state = loaded_.channelState;
    bool const setsAudio = documentSetsAudio(root);
    auto const stored = state.find(updated.id);
    // A new channel (the orchestrator's POST after a restart, or before an import's state) gets the
    // audio the gateway's matrix set for that id, unless its document sets the audio itself.
    std::string const overlay = previous == nullptr && !setsAudio && stored != state.end() ? stored->second : std::string();
    auto build = [&](std::string const& audio) {
        auto next = loaded_.config;
        auto channel = updated;
        if (!audio.empty())
        {
            channel = channelFromJson(audio, &updated);
        }
        if (auto* existing = channelById(next, channel.id))
        {
            *existing = channel;
        }
        else
        {
            next.channels.push_back(channel);
        }
        validateConfig(next);
        return std::make_pair(next, channel);
    };
    std::pair<Config, ChannelConfig> result;
    try
    {
        result = build(overlay);
    }
    catch (ConfigError const& ex)
    {
        if (overlay.empty())
        {
            throw;
        }
        log::warn("channel_state_not_applied", {{"channel", updated.id}, {"error", ex.what()}});
        state.erase(updated.id);
        result = build({});
    }
    if (storeAudio)
    {
        state[result.second.id] = channelAudioDocument(result.second);
    }
    else if (setsAudio)
    {
        // The document's audio wins (a stack that sets audio_preset owns it from now on).
        state.erase(result.second.id);
    }
    bool const stateChanged = state != loaded_.channelState;
    loaded_.config = std::move(result.first);
    loaded_.channelState = std::move(state);
    if (!loaded_.config.configFile.empty() || stateChanged)
    {
        saveChannelStateUnlocked();
    }
    return result.second;
}

bool ConfigStore::removeChannel(std::string const& id)
{
    std::lock_guard const lock{mutex_};
    auto& channels = loaded_.config.channels;
    auto const before = channels.size();
    channels.erase(std::remove_if(channels.begin(), channels.end(), [&](ChannelConfig const& channel) { return channel.id == id; }), channels.end());
    if (channels.size() == before)
    {
        return false;
    }
    bool const stateChanged = loaded_.channelState.erase(id) != 0;
    if (!loaded_.config.configFile.empty() || stateChanged)
    {
        saveChannelStateUnlocked();
    }
    return true;
}

LoadedConfig ConfigStore::reloadUnlocked(std::map<std::string, std::string> const& values, std::set<std::string> const& reset) const
{
    // From the stored settings only, so the derived ones are derived again (a reset of
    // NMOS_REGISTRY_ADDRESS takes NMOS_QUERY_ADDRESS with it unless that one is set itself).
    auto fileValues = fileGlobals(loaded_);
    for (auto const& key : reset)
    {
        // Back to the default (or the environment): the key and its other name leave the stored values.
        fileValues.erase(key);
        auto const alias = aliasOf(key);
        if (!alias.empty())
        {
            fileValues.erase(alias);
        }
    }
    for (auto const& key : globalKeys())
    {
        auto const it = values.find(key);
        if (it != values.end())
        {
            fileValues[key] = it->second;
        }
    }
    // loadFromSources sets LOG_LEVEL as it applies (the environment first, lower case).
    auto reloaded = loadFromSources(fileValues, "", loaded_.env);
    // The channels stay as they are: settings never change them.
    reloaded.config.channels = loaded_.config.channels;
    auto const channelsOrigin = loaded_.origin.find("channels");
    if (channelsOrigin != loaded_.origin.end())
    {
        reloaded.origin["channels"] = channelsOrigin->second;
    }
    reloaded.config.configFile = loaded_.config.configFile;
    reloaded.config.settingsFile = loaded_.config.settingsFile;
    reloaded.config.channelStateFile = loaded_.config.channelStateFile;
    reloaded.channelState = loaded_.channelState;
    validateConfig(reloaded.config);
    // Only a changed value needs a restart, and only once the change is accepted.
    reloaded.restartRequired = loaded_.restartRequired || restartNeeded(loaded_.config, reloaded.config);
    return reloaded;
}

void ConfigStore::replaceGlobals(std::map<std::string, std::string> const& values, std::set<std::string> const& reset)
{
    std::lock_guard const lock{mutex_};
    auto reloaded = reloadUnlocked(values, reset);
    saveSettingsUnlocked(reloaded);
    loaded_ = std::move(reloaded);
}

void ConfigStore::putSettings(picojson::value const& body)
{
    std::lock_guard const lock{mutex_};
    bool const standalone = !loaded_.config.configFile.empty();
    std::map<std::string, std::string> values;
    std::set<std::string> reset;
    std::map<std::string, std::string> refused;
    for (auto const& key : globalKeys())
    {
        if (!json::has(body, key))
        {
            continue;
        }
        auto const value = json::field(body, key);
        auto const origin = loaded_.origin.find(key);
        bool const pinned = origin != loaded_.origin.end() && origin->second == ValueOrigin::Env;
        if (!standalone && !isOwnedKey(key))
        {
            refused[key] = "not stored by the gateway: it describes the host or the deployment and comes from the environment "
                           "(or from SRTGW_CONFIG_FILE when the gateway runs with one)";
        }
        else if (value && pinned)
        {
            refused[key] = "set by the environment, which wins: change it there";
        }
        else if (value)
        {
            values[key] = json::asString(*value, "");
        }
        else
        {
            // A null resets the setting to its default (the stack's "reset" sends null).
            reset.insert(key);
        }
    }
    if (!refused.empty())
    {
        std::vector<std::string> keys;
        for (auto const& item : refused)
        {
            keys.push_back(item.first);
        }
        throw SettingsError("not changed: " + joined(keys), refused);
    }
    auto reloaded = reloadUnlocked(values, reset);
    saveSettingsUnlocked(reloaded);
    loaded_ = std::move(reloaded);
}

std::vector<std::string> ConfigStore::importJson(std::string const& text)
{
    std::string error;
    auto const root = json::parse(text, &error);
    if (!error.empty() || !root.is<picojson::object>())
    {
        throw ConfigError("import is not a JSON object");
    }
    std::vector<std::string> warnings;
    std::map<std::string, std::string> given;
    std::set<std::string> envOnSource;
    std::map<std::string, std::string> channelState;
    std::vector<std::string> notOwned;
    auto const& object = root.get<picojson::object>();
    // Sub-objects are held by value for as long as they are read (objectPtr of a temporary dangles).
    auto const settingsValue = json::fieldValue(root, "settings");
    auto const stateValue = json::fieldValue(root, "channel_state");
    if (auto const* settings = json::objectPtr(settingsValue))
    {
        // An export of 1.5.1-lm.4 or later: {"format", "version", "settings", "channel_state"}.
        for (auto const& item : *settings)
        {
            if (!isOwnedKey(item.first))
            {
                notOwned.push_back(item.first);
            }
            else if (!item.second.is<picojson::null>())
            {
                given[item.first] = item.second.is<picojson::object>() || item.second.is<picojson::array>() ? item.second.serialize()
                                                                                                            : json::asString(item.second, "");
            }
        }
        if (auto const* state = json::objectPtr(stateValue))
        {
            for (auto const& item : *state)
            {
                if (item.second.is<picojson::object>())
                {
                    channelState[item.first] = item.second.serialize();
                }
                else
                {
                    warnings.push_back("channel_state " + item.first + ": not an object, skipped");
                }
            }
        }
        std::vector<std::string> unknown;
        for (auto const& item : object)
        {
            if (item.first != "format" && item.first != "version" && item.first != "settings" && item.first != "channel_state" && item.first != "channels")
            {
                unknown.push_back(item.first);
            }
        }
        if (!unknown.empty())
        {
            warnings.push_back("not imported, unknown keys: " + joined(unknown));
        }
    }
    else
    {
        // An export of 1.5.1-lm.1 to lm.3 (every setting at the top, `origin`, `channels`), or a
        // hand-written {"KEY": value}. Of the owned settings only those the exporting gateway stored
        // (origin "file", or every given one without `origin`) are taken.
        auto const originValue = json::fieldValue(root, "origin");
        bool const hasOrigin = json::objectPtr(originValue) != nullptr;
        for (auto const& key : globalKeys())
        {
            auto const value = json::field(root, key);
            if (!value)
            {
                continue;
            }
            if (!isOwnedKey(key))
            {
                notOwned.push_back(key);
                continue;
            }
            std::string const source = hasOrigin ? json::fieldString(originValue, key, "default") : "file";
            auto const text = value->is<picojson::object>() || value->is<picojson::array>() ? value->serialize() : json::asString(*value, "");
            // lm.1–lm.3 marked every setting an import carried as `file`, so their exports often say
            // `file` for a default: a default value there is not taken as set.
            bool const isDefault = hasOrigin && lowerCase(text) == ownedDefault(key);
            if (source == "file" && !isDefault)
            {
                given[key] = text;
            }
            else if (source == "env")
            {
                envOnSource.insert(key);
            }
        }
    }
    if (json::field(root, "channels"))
    {
        warnings.push_back("channels: not imported; the channel list is not part of the gateway's export (the orchestrator, or "
                           "SRTGW_CONFIG_FILE, holds it), so the channels here are unchanged");
    }
    if (!notOwned.empty())
    {
        warnings.push_back("not imported, settings of the host or the deployment that the gateway does not store: " + joined(notOwned));
    }
    if (!envOnSource.empty())
    {
        warnings.push_back("not imported, set by the exporting gateway's environment: " +
                           joined(std::vector<std::string>(envOnSource.begin(), envOnSource.end())));
    }
    std::lock_guard const lock{mutex_};
    return importSettingsUnlocked(given, std::move(warnings), channelState);
}

std::vector<std::string> ConfigStore::importEnv(std::string const& text)
{
    std::map<std::string, std::string> given;
    std::vector<std::string> notOwned;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#')
        {
            continue;
        }
        auto const eq = line.find('=');
        if (eq == std::string::npos)
        {
            continue;
        }
        auto const key = line.substr(0, eq);
        if (isOwnedKey(key))
        {
            given[key] = line.substr(eq + 1);
        }
        else
        {
            notOwned.push_back(key);
        }
    }
    std::vector<std::string> warnings;
    if (!notOwned.empty())
    {
        warnings.push_back("not imported, settings of the host or the deployment that the gateway does not store: " + joined(notOwned));
    }
    std::lock_guard const lock{mutex_};
    return importSettingsUnlocked(given, std::move(warnings), {});
}

std::vector<std::string> ConfigStore::importSettingsUnlocked(std::map<std::string, std::string> const& given, std::vector<std::string> warnings,
    std::map<std::string, std::string> const& channelState)
{
    // The import replaces the owned settings: a given one is stored, any other is reset (removed
    // from the settings file), except where this gateway's environment sets it.
    std::map<std::string, std::string> values;
    std::set<std::string> reset;
    std::vector<std::string> pinnedHere;
    for (auto const& key : ownedKeys())
    {
        auto const origin = loaded_.origin.find(key);
        bool const pinned = origin != loaded_.origin.end() && origin->second == ValueOrigin::Env;
        auto const it = given.find(key);
        if (it != given.end() && pinned)
        {
            pinnedHere.push_back(key);
        }
        else if (it != given.end())
        {
            values[key] = it->second;
        }
        else
        {
            reset.insert(key);
        }
    }
    if (!pinnedHere.empty())
    {
        warnings.push_back("not imported, set by this gateway's environment: " + joined(pinnedHere));
    }
    auto reloaded = reloadUnlocked(values, reset);
    // The channel state: the audio the gateway's matrix set, per channel id. Only the audio is taken.
    for (auto const& item : channelState)
    {
        std::string error;
        auto const document = json::parse(item.second, &error);
        picojson::object patch;
        std::vector<std::string> skipped;
        for (auto const& field : document.get<picojson::object>())
        {
            if (field.first == "audio_outputs" && field.second.is<picojson::array>())
            {
                patch["audio_outputs"] = field.second;
            }
            else if (field.first == "egress" && json::field(field.second, "audio_tracks") && json::fieldValue(field.second, "audio_tracks").is<picojson::array>())
            {
                picojson::object egress;
                egress["audio_tracks"] = json::fieldValue(field.second, "audio_tracks");
                patch["egress"] = picojson::value(egress);
                for (auto const& sub : field.second.get<picojson::object>())
                {
                    if (sub.first != "audio_tracks")
                    {
                        skipped.push_back("egress." + sub.first);
                    }
                }
            }
            else
            {
                skipped.push_back(field.first);
            }
        }
        if (!skipped.empty())
        {
            warnings.push_back("channel_state " + item.first + ": only the audio (audio_outputs, egress.audio_tracks) is imported; skipped: " + joined(skipped));
        }
        if (patch.empty())
        {
            continue;
        }
        auto const patchText = picojson::value(patch).serialize();
        if (auto* channel = channelById(reloaded.config, item.first))
        {
            auto const id = channel->id;
            *channel = channelFromJson(patchText, channel);
            channel->id = id;
            reloaded.channelState[id] = channelAudioDocument(*channel);
        }
        else if (!reloaded.config.configFile.empty())
        {
            warnings.push_back("channel_state " + item.first + ": no channel with that id, skipped");
        }
        else
        {
            reloaded.channelState[item.first] = patchText;
            warnings.push_back("channel_state " + item.first + ": no channel with that id yet; its audio applies when the channel is created");
        }
    }
    validateConfig(reloaded.config);
    bool const stateChanged = reloaded.channelState != loaded_.channelState;
    saveSettingsUnlocked(reloaded);
    loaded_ = std::move(reloaded);
    if (stateChanged && loaded_.config.configFile.empty())
    {
        saveChannelStateUnlocked();
    }
    return warnings;
}
} // namespace srtgw
