#include "config/store.hpp"

#include "util/jsonutil.hpp"

#include <algorithm>
#include <fstream>
#include <set>
#include <sstream>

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

void ConfigStore::persistUnlocked() const
{
    if (loaded_.config.configFile.empty())
    {
        return;
    }
    // Only the settings that come from the file go back into it (see fileGlobals): a default, a
    // derived value, a setting reset with null and the environment's values stay out of it.
    std::string error;
    auto document = json::parse(configToJson(loaded_, true), &error);
    auto& object = document.get<picojson::object>();
    for (auto const& key : globalKeys())
    {
        auto const origin = loaded_.origin.find(key);
        if (origin == loaded_.origin.end() || origin->second != ValueOrigin::File)
        {
            object.erase(key);
        }
    }
    auto const text = document.serialize();
    auto const path = loaded_.config.configFile;
    auto const temporary = path + ".tmp";
    {
        std::ofstream out(temporary, std::ios::trunc);
        if (!out)
        {
            throw ConfigError("cannot write " + temporary);
        }
        out << text << '\n';
    }
    if (std::rename(temporary.c_str(), path.c_str()) != 0)
    {
        throw ConfigError("cannot replace " + path);
    }
}

ChannelConfig ConfigStore::upsertChannel(std::string const& jsonText)
{
    std::lock_guard const lock{mutex_};
    std::string error;
    auto const root = json::parse(jsonText, &error);
    if (!error.empty())
    {
        throw ConfigError(error);
    }
    auto id = json::fieldString(root, "id", "");
    ChannelConfig const* previous = nullptr;
    if (!id.empty())
    {
        for (auto const& channel : loaded_.config.channels)
        {
            if (channel.id == id)
            {
                previous = &channel;
                break;
            }
        }
    }
    auto updated = channelFromJson(jsonText, previous);
    if (updated.id.empty())
    {
        int n = 1;
        while (true)
        {
            auto const candidate = "ch" + std::to_string(n++);
            bool used = false;
            for (auto const& channel : loaded_.config.channels)
            {
                if (channel.id == candidate)
                {
                    used = true;
                    break;
                }
            }
            if (!used)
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
    auto next = loaded_.config;
    bool replaced = false;
    for (auto& channel : next.channels)
    {
        if (channel.id == updated.id)
        {
            channel = updated;
            replaced = true;
            break;
        }
    }
    if (!replaced)
    {
        next.channels.push_back(updated);
    }
    validateConfig(next);
    loaded_.config = std::move(next);
    persistUnlocked();
    return updated;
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
    persistUnlocked();
    return true;
}

void ConfigStore::replaceGlobals(std::map<std::string, std::string> const& values, std::set<std::string> const& reset)
{
    std::lock_guard const lock{mutex_};
    // From the file's settings only, so the derived ones are derived again (a reset of
    // NMOS_REGISTRY_ADDRESS takes NMOS_QUERY_ADDRESS with it unless that one is set itself).
    auto fileValues = fileGlobals(loaded_);
    for (auto const& key : reset)
    {
        // Back to the default (or the environment): the key and its other name leave the file values.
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
    std::string channels = "[";
    bool first = true;
    for (auto const& channel : loaded_.config.channels)
    {
        if (!first)
        {
            channels += ",";
        }
        first = false;
        channels += channelToJson(channel, true);
    }
    channels += "]";
    // loadFromSources sets LOG_LEVEL as it applies (the environment first, lower case).
    auto reloaded = loadFromSources(fileValues, channels, loaded_.env);
    reloaded.config.configFile = loaded_.config.configFile;
    // Only a changed value needs a restart, and only once the change is accepted.
    reloaded.restartRequired = loaded_.restartRequired || restartNeeded(loaded_.config, reloaded.config);
    loaded_ = std::move(reloaded);
    persistUnlocked();
}

std::vector<std::string> ConfigStore::importJson(std::string const& text)
{
    std::map<std::string, std::string> globals;
    std::string error;
    auto const root = json::parse(text, &error);
    if (!error.empty() || !root.is<picojson::object>())
    {
        throw ConfigError("import is not a JSON object");
    }
    for (auto const& key : globalKeys())
    {
        // A missing key, and a null one, is the default (or the environment's value).
        auto const value = json::field(root, key);
        if (!value)
        {
            continue;
        }
        if (value->is<picojson::object>() || value->is<picojson::array>())
        {
            globals[key] = value->serialize();
        }
        else
        {
            globals[key] = json::asString(*value, "");
        }
    }
    // The channel documents, held by value for the whole import. Until 1.5.1-lm.2 this loop ran over
    // `json::field(root, "channels")->get<picojson::array>()`, an array inside a temporary that was
    // destroyed before the loop's first step: every import with channels read freed memory and the
    // gateway's own export segfaulted it.
    auto const sent = json::fieldValue(root, "channels");
    std::string channels;
    if (!sent.is<picojson::null>())
    {
        channels = sent.serialize();
    }
    std::lock_guard const lock{mutex_};
    // An import builds every channel from its document and the defaults, like a new one. Only the
    // passphrases carry over from the channel with the same id, when the document has none (an export
    // without ?secrets=1 never has; "passphrase": null is none too, "" clears). They are put back on
    // the parsed channel before the configuration is validated, so a channel that needs one (exposure
    // "internet") imports from the gateway's own export, and the document itself is read unchanged.
    std::set<std::string> imported;
    auto keep = [&](picojson::value const& document, ChannelConfig& channel) {
        imported.insert(channel.id);
        for (auto const& old : loaded_.config.channels)
        {
            if (old.id != channel.id)
            {
                continue;
            }
            if (!json::field(json::fieldValue(document, "srt"), "passphrase"))
            {
                channel.srt.passphrase = old.srt.passphrase;
            }
            if (!json::field(json::fieldValue(json::fieldValue(document, "backup"), "endpoint"), "passphrase"))
            {
                channel.backup.endpoint.passphrase = old.backup.endpoint.passphrase;
            }
        }
    };
    auto reloaded = loadFromSources(globals, channels, loaded_.env, keep);
    // A passphrase can carry over only by id: say so when a channel that had one is not in the import.
    std::vector<std::string> warnings;
    for (auto const& old : loaded_.config.channels)
    {
        if ((!old.srt.passphrase.empty() || !old.backup.endpoint.passphrase.empty()) && imported.count(old.id) == 0)
        {
            warnings.push_back("channel " + old.id + " had a passphrase and is not in the import (no channel with that id): its passphrase is gone");
        }
    }
    reloaded.config.configFile = loaded_.config.configFile;
    // Importing the same config again (the stack loads every function's export with a production)
    // changes nothing and needs no restart; channels apply live.
    reloaded.restartRequired = loaded_.restartRequired || restartNeeded(loaded_.config, reloaded.config);
    loaded_ = std::move(reloaded);
    persistUnlocked();
    return warnings;
}

void ConfigStore::importEnv(std::string const& text)
{
    std::map<std::string, std::string> values;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line))
    {
        if (line.empty() || line[0] == '#')
        {
            continue;
        }
        auto const eq = line.find('=');
        if (eq == std::string::npos)
        {
            continue;
        }
        values[line.substr(0, eq)] = line.substr(eq + 1);
    }
    replaceGlobals(values);
}

void ConfigStore::save() const
{
    std::lock_guard const lock{mutex_};
    persistUnlocked();
}
} // namespace srtgw
