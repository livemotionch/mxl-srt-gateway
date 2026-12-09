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
    auto const parent = std::filesystem::path(path).parent_path().string();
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
    // The rename is durable once the directory is: fsync it too. The new file is in place either
    // way, so a directory that cannot be synced (some file systems) is only logged.
    int const dir = ::open(parent.empty() ? "." : parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0 || ::fsync(dir) != 0)
    {
        log::warn("state_dir_not_synced", {{"file", path}, {"error", std::strerror(errno)}});
    }
    if (dir >= 0)
    {
        ::close(dir);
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
    if (key == "LOG_LEVEL")
    {
        return "info";
    }
    return key == "GPU_FLOWS_HOST" ? "on-demand" : "auto";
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
    // Entries the start dropped stay dropped: without this a later restart (e.g. with a document
    // that no longer sets the audio) would bring an old matrix back. Best effort, logged on failure.
    if (loaded_.channelStateDropped && loaded_.config.configFile.empty() && !loaded_.config.channelStateFile.empty())
    {
        log::info("channel_state_rewritten", {{"file", loaded_.config.channelStateFile}});
        saveChannelStateUnlocked(loaded_);
    }
    loaded_.channelStateDropped = false;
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

void ConfigStore::saveChannelStateUnlocked(LoadedConfig const& next) const
{
    if (!next.config.configFile.empty())
    {
        writeFileAtomically(next.config.configFile, configFileText(next));
        return;
    }
    if (next.config.channelStateFile.empty())
    {
        return;
    }
    // The matrix applies live: a state volume that cannot be written costs it after a restart, it
    // does not refuse the change.
    try
    {
        picojson::object out;
        out["version"] = picojson::value(1.0);
        out["channel_state"] = channelStateJson(next.channelState);
        writeFileAtomically(next.config.channelStateFile, picojson::value(out).serialize(true));
    }
    catch (ConfigError const& ex)
    {
        log::warn("channel_state_not_saved", {{"file", next.config.channelStateFile}, {"error", ex.what()}});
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
        log::warn("channel_state_entry_ignored", {{"channel", updated.id}, {"error", ex.what()}});
        state.erase(updated.id);
        result = build({});
    }
    auto documentAudio = loaded_.documentAudio;
    if (storeAudio)
    {
        state[result.second.id] = channelAudioDocument(result.second);
        documentAudio.emplace(result.second.id, defaultAudioDocument(result.second.direction));
    }
    else if (setsAudio)
    {
        // The document's audio wins (a stack that sets audio_preset owns it from now on).
        state.erase(result.second.id);
        documentAudio[result.second.id] = channelAudioDocument(result.second);
    }
    else if (previous == nullptr)
    {
        // A new channel: its own audio is the defaults (before any stored matrix).
        documentAudio[updated.id] = channelAudioDocument(updated);
    }
    LoadedConfig next = loaded_;
    next.config = std::move(result.first);
    next.channelState = std::move(state);
    next.documentAudio = std::move(documentAudio);
    if (!next.config.configFile.empty() || next.channelState != loaded_.channelState)
    {
        saveChannelStateUnlocked(next);
    }
    loaded_ = std::move(next);
    return result.second;
}

bool ConfigStore::removeChannel(std::string const& id)
{
    std::lock_guard const lock{mutex_};
    LoadedConfig next = loaded_;
    auto& channels = next.config.channels;
    auto const before = channels.size();
    channels.erase(std::remove_if(channels.begin(), channels.end(), [&](ChannelConfig const& channel) { return channel.id == id; }), channels.end());
    if (channels.size() == before)
    {
        return false;
    }
    bool const stateChanged = next.channelState.erase(id) != 0;
    next.documentAudio.erase(id);
    if (!next.config.configFile.empty() || stateChanged)
    {
        saveChannelStateUnlocked(next);
    }
    loaded_ = std::move(next);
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
    reloaded.documentAudio = loaded_.documentAudio;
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
    if (!body.is<picojson::object>())
    {
        throw ConfigError("the body must be a JSON object");
    }
    auto const known = globalKeys();
    for (auto const& item : body.get<picojson::object>())
    {
        if (std::find(known.begin(), known.end(), item.first) == known.end())
        {
            refused[item.first] = "unknown setting (the keys are the upper-case environment names, e.g. DECODER)";
        }
    }
    for (auto const& key : known)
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
        else if (pinned)
        {
            // A value or a null: the environment's value stays either way.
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
        // An export of 1.5.1-lm.5 or later: {"format", "version", "settings", "channel_state"}.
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
        // An export of 1.5.1-lm.1 to lm.4 (every setting at the top, `origin`, `channels`), or a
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
            // lm.1–lm.4 marked every setting an import carried as `file`, so their exports often say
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
    // Only an import with a channel_state object replaces the channel state; without one (an older
    // export, a settings-only document) it stays as it is.
    bool const replaceState = json::objectPtr(stateValue) != nullptr;
    if (json::objectPtr(settingsValue) != nullptr && !replaceState)
    {
        warnings.push_back("channel_state: not in the import (or not an object), so the stored audio matrices are unchanged");
    }
    std::lock_guard const lock{mutex_};
    return importSettingsUnlocked(given, std::move(warnings), channelState, replaceState);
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
    return importSettingsUnlocked(given, std::move(warnings), {}, false);
}

std::vector<std::string> ConfigStore::importSettingsUnlocked(std::map<std::string, std::string> const& given, std::vector<std::string> warnings,
    std::map<std::string, std::string> const& channelState, bool replaceState)
{
    // The import replaces the owned settings: a given one is stored, any other is reset (removed
    // from the settings file), except where this gateway's environment sets it. A value this version
    // does not take is skipped with a warning and the current one stays (a production saved by a
    // newer version must still load).
    std::map<std::string, std::string> values;
    std::set<std::string> reset;
    std::vector<std::string> pinnedHere;
    for (auto const& key : ownedKeys())
    {
        auto const origin = loaded_.origin.find(key);
        bool const pinned = origin != loaded_.origin.end() && origin->second == ValueOrigin::Env;
        auto const it = given.find(key);
        std::string text;
        std::string why;
        if (it != given.end())
        {
            why = ownedValueError(key, picojson::value(it->second), &text);
        }
        if (it != given.end() && pinned)
        {
            pinnedHere.push_back(key);
        }
        else if (it != given.end() && !why.empty())
        {
            warnings.push_back("not imported, " + key + ": " + why + "; the current value stays");
        }
        else if (it != given.end())
        {
            values[key] = text;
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
    if (replaceState)
    {
        // The channel state as a whole: each entry on its own (one that does not apply is skipped
        // and dropped with a warning, the others still apply), and a channel whose stored matrix is
        // not in the import goes back to its own audio (its document's, or the defaults), live.
        std::map<std::string, std::string> state;
        std::string const droppedNote = "its stored matrix is dropped and the channel goes back to its own audio (its document's, or the defaults)";
        for (auto const& item : channelState)
        {
            std::string error;
            std::vector<std::string> skipped;
            auto const patch = channelAudioPatch(json::parse(item.second, &error), &skipped);
            if (patch.empty())
            {
                warnings.push_back("channel_state " + item.first + ": no audio_outputs or egress.audio_tracks array, skipped; " + droppedNote);
                continue;
            }
            if (!skipped.empty())
            {
                warnings.push_back("channel_state " + item.first + ": only the audio (audio_outputs, egress.audio_tracks) is imported; skipped: " + joined(skipped));
            }
            auto* channel = channelById(reloaded.config, item.first);
            if (channel == nullptr)
            {
                if (!reloaded.config.configFile.empty())
                {
                    warnings.push_back("channel_state " + item.first + ": no channel with that id, skipped");
                }
                else
                {
                    state[item.first] = patch;
                    warnings.push_back("channel_state " + item.first + ": no channel with that id yet; its audio applies when the channel is created");
                }
                continue;
            }
            auto trial = reloaded.config;
            try
            {
                auto* target = channelById(trial, item.first);
                auto const id = target->id;
                *target = channelFromJson(patch, target);
                target->id = id;
                validateConfig(trial);
            }
            catch (ConfigError const& ex)
            {
                warnings.push_back("channel_state " + item.first + ": not applied (" + ex.what() + "), skipped; " + droppedNote);
                continue;
            }
            reloaded.config = std::move(trial);
            state[item.first] = channelAudioDocument(*channelById(reloaded.config, item.first));
        }
        for (auto const& old : reloaded.channelState)
        {
            auto* channel = channelById(reloaded.config, old.first);
            if (state.count(old.first) != 0 || channel == nullptr)
            {
                continue;
            }
            auto const own = reloaded.documentAudio.find(old.first);
            auto const audio = own != reloaded.documentAudio.end() ? own->second : defaultAudioDocument(channel->direction);
            auto trial = reloaded.config;
            try
            {
                auto* target = channelById(trial, old.first);
                auto const id = target->id;
                *target = channelFromJson(audio, target);
                target->id = id;
                validateConfig(trial);
                reloaded.config = std::move(trial);
            }
            catch (ConfigError const& ex)
            {
                log::warn("channel_audio_not_restored", {{"channel", old.first}, {"error", ex.what()}});
            }
        }
        reloaded.channelState = std::move(state);
    }
    validateConfig(reloaded.config);
    // Written before it is committed: a refused write changes nothing.
    saveSettingsUnlocked(reloaded);
    if (reloaded.config.configFile.empty() && reloaded.channelState != loaded_.channelState)
    {
        saveChannelStateUnlocked(reloaded);
    }
    loaded_ = std::move(reloaded);
    return warnings;
}
} // namespace srtgw
