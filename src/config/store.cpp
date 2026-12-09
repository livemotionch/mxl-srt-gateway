#include "config/store.hpp"

#include "util/jsonutil.hpp"

#include <algorithm>
#include <fstream>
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
    auto const text = configToJson(loaded_, true);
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

void ConfigStore::replaceGlobals(std::map<std::string, std::string> const& values)
{
    std::lock_guard const lock{mutex_};
    auto fileValues = globalValues(loaded_.config);
    // Only a changed value needs a restart, and only once the change is accepted.
    bool restart = loaded_.restartRequired;
    for (auto const& key : globalKeys())
    {
        auto const it = values.find(key);
        if (it != values.end())
        {
            if (isRestartKey(key) && it->second != fileValues[key])
            {
                restart = true;
            }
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
    auto const filePath = loaded_.config.configFile;
    auto reloaded = loadFromSources(fileValues, channels, loaded_.env);
    reloaded.config.configFile = filePath;
    reloaded.restartRequired = restart;
    if (values.count("LOG_LEVEL") != 0)
    {
        reloaded.config.logLevel = values.at("LOG_LEVEL");
    }
    loaded_ = std::move(reloaded);
    persistUnlocked();
}

void ConfigStore::importJson(std::string const& text)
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
        if (!json::has(root, key))
        {
            continue;
        }
        auto const value = json::field(root, key);
        if (value && (value->is<picojson::object>() || value->is<picojson::array>()))
        {
            globals[key] = value->serialize();
        }
        else
        {
            globals[key] = json::fieldString(root, key, "");
        }
    }
    // The channel documents, held by value for the whole import. Until 1.5.1-lm.2 the loop below ran
    // over `json::field(root, "channels")->get<picojson::array>()`, an array inside a temporary that
    // was destroyed before the loop's first step: every import with channels read freed memory and
    // the gateway's own export segfaulted it.
    auto sent = json::fieldValue(root, "channels");
    std::lock_guard const lock{mutex_};
    // A passphrase that the import does not carry (an export without ?secrets=1 never does) stays.
    // It goes into the channel's document before loadFromSources validates it, so a channel that
    // needs one (exposure "internet") imports from the gateway's own export.
    if (sent.is<picojson::array>())
    {
        for (auto& item : sent.get<picojson::array>())
        {
            if (!item.is<picojson::object>())
            {
                continue;
            }
            auto const id = json::fieldString(item, "id", "");
            auto const old = std::find_if(loaded_.config.channels.begin(), loaded_.config.channels.end(),
                [&](ChannelConfig const& channel) { return !id.empty() && channel.id == id; });
            if (old == loaded_.config.channels.end())
            {
                continue;
            }
            // A missing or null sub-object becomes an object that holds only the passphrase.
            auto object = [](picojson::object& parent, std::string const& key) -> picojson::object& {
                auto& value = parent[key];
                if (!value.is<picojson::object>())
                {
                    value = picojson::value(picojson::object{});
                }
                return value.get<picojson::object>();
            };
            auto& channel = item.get<picojson::object>();
            if (!json::has(json::fieldValue(item, "srt"), "passphrase") && !old->srt.passphrase.empty())
            {
                object(channel, "srt")["passphrase"] = picojson::value(old->srt.passphrase);
            }
            if (!json::has(json::fieldValue(json::fieldValue(item, "backup"), "endpoint"), "passphrase") &&
                !old->backup.endpoint.passphrase.empty())
            {
                object(object(channel, "backup"), "endpoint")["passphrase"] = picojson::value(old->backup.endpoint.passphrase);
            }
        }
    }
    std::string channels;
    if (!sent.is<picojson::null>())
    {
        channels = sent.serialize();
    }
    auto reloaded = loadFromSources(globals, channels, loaded_.env);
    reloaded.config.configFile = loaded_.config.configFile;
    // Importing the same config again (the stack loads every function's export with a production)
    // changes nothing and needs no restart; channels apply live.
    reloaded.restartRequired = loaded_.restartRequired || restartNeeded(loaded_.config, reloaded.config);
    loaded_ = std::move(reloaded);
    persistUnlocked();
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
