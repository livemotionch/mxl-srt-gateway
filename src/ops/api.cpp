#include "ops/api.hpp"

#include "ops/widgets.hpp"
#include "srt/url.hpp"
#include "util/jsonutil.hpp"
#include "util/logging.hpp"
#include "version.hpp"

#include <cctype>
#include <set>
#include <sstream>
#include <vector>

namespace srtgw
{
namespace
{
HttpResponse text(int status, std::string body, std::string const& type = "application/json; charset=utf-8")
{
    HttpResponse response;
    response.status = status;
    response.contentType = type;
    response.body = std::move(body);
    return response;
}

std::vector<std::string> parts(std::string const& path)
{
    std::vector<std::string> out;
    std::stringstream stream(path);
    std::string item;
    while (std::getline(stream, item, '/'))
    {
        if (!item.empty())
        {
            out.push_back(item);
        }
    }
    return out;
}
std::string urlDecode(std::string const& text)
{
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] == '%' && i + 2 < text.size() && std::isxdigit(static_cast<unsigned char>(text[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(text[i + 2])))
        {
            out += static_cast<char>(std::stoi(text.substr(i + 1, 2), nullptr, 16));
            i += 2;
        }
        else
        {
            out += text[i];
        }
    }
    return out;
}

// A/V sync contract v1: a delay in the body (absent: `fallback`); false when it is not a number 0-1000.
bool avDelayField(picojson::value const& body, std::string const& key, double fallback, double* out, std::string* error)
{
    auto const value = json::field(body, key);
    if (!value)
    {
        *out = fallback;
        return true;
    }
    if (!value->is<double>() || !(value->get<double>() >= 0 && value->get<double>() <= 1000))
    {
        *error = key + " must be a number of ms, 0-1000";
        return false;
    }
    *out = value->get<double>();
    return true;
}
} // namespace

Api::Api(ConfigStore& store, ChannelManager& channels, std::function<std::string()> nmosSummary, std::function<bool()> nmosRegistered)
    : store_(store)
    , channels_(channels)
    , nmosSummary_(std::move(nmosSummary))
    , nmosRegistered_(std::move(nmosRegistered))
{
    indexHtml_ = "<!doctype html><meta charset=utf-8><title>mxl-srt-gateway</title><body style=\"font-family:sans-serif;background:#111;color:#eee\"><h1>mxl-srt-gateway</h1><p>API is at <a href=\"/api/v1/status\">/api/v1/status</a>.</p></body>";
}

void Api::setIndex(std::string html)
{
    if (!html.empty())
    {
        indexHtml_ = std::move(html);
    }
}

HttpResponse Api::handle(HttpRequest const& request) const
{
    try
    {
        if (request.path == "/" || request.path == "/index.html")
        {
            return text(200, indexHtml_, "text/html; charset=utf-8");
        }
        if (isWidgetPath(request.path))
        {
            return widgetResponse(store_.config(), request, request.header("Origin"), indexHtml_);
        }
        if (request.path == "/livez")
        {
            return text(200, "ok\n", "text/plain");
        }
        if (request.path == "/readyz")
        {
            bool const channelsReady = channels_.ready();
            bool const registryRequired = !store_.config().nmosRegistryAddress.empty();
            bool const registered = !registryRequired || (nmosRegistered_ && nmosRegistered_());
            if (!channelsReady || !registered)
            {
                return text(503, std::string("{\"ready\":false,\"channels\":") + (channelsReady ? "true" : "false") + ",\"registered\":" + (registered ? "true" : "false") + "}\n");
            }
            return text(200, "{\"ready\":true,\"registered\":true}\n");
        }
        if (request.path == "/statusz")
        {
            return text(200, channels_.statusJson());
        }
        if (request.path == "/metrics")
        {
            return text(200, renderMetrics(channels_.metrics()), "text/plain; version=0.0.4");
        }
        auto const path = parts(request.path);
        if (path.size() >= 2 && path[0] == "api" && path[1] == "v1")
        {
            if (path.size() == 3 && path[2] == "status" && request.method == "GET")
            {
                return text(200, channels_.statusJson());
            }
            if (path.size() == 3 && path[2] == "nmos" && request.method == "GET")
            {
                return text(200, nmosSummary_ ? nmosSummary_() : "{}");
            }
            if (path.size() == 3 && path[2] == "info" && request.method == "GET")
            {
                return text(200, infoJson(store_.config()));
            }
            if (path.size() == 3 && path[2] == "domains" && request.method == "GET")
            {
                auto const config = store_.config();
                return text(200, domainsJson(scanDomains(config.mxlDomainScanPath), config.mxlOutputDomainId));
            }
            if (path.size() == 3 && path[2] == "config")
            {
                if (request.method == "GET")
                {
                    return text(200, configToJson(store_.snapshot(), false));
                }
                if (request.method == "PUT")
                {
                    std::string error;
                    auto const root = json::parse(request.body, &error);
                    if (!error.empty() || !root.is<picojson::object>())
                    {
                        return text(400, "{\"error\":\"invalid json\"}");
                    }
                    std::map<std::string, std::string> values;
                    std::set<std::string> reset;
                    for (auto const& key : globalKeys())
                    {
                        // A null resets the setting to its default (the stack's "reset" sends null).
                        if (auto const value = json::field(root, key))
                        {
                            values[key] = json::asString(*value, "");
                        }
                        else if (json::has(root, key))
                        {
                            reset.insert(key);
                        }
                    }
                    store_.replaceGlobals(values, reset);
                    // The level the store took (the environment first, lower case), at once.
                    log::setLevel(store_.config().logLevel);
                    return text(200, configToJson(store_.snapshot(), false));
                }
            }
            if (path.size() == 4 && path[2] == "config" && path[3] == "export" && request.method == "GET")
            {
                bool const secrets = request.query.find("secrets=1") != std::string::npos || request.query.find("secrets=true") != std::string::npos;
                if (request.query.find("format=env") != std::string::npos)
                {
                    return text(200, configToEnv(store_.config()), "text/plain; charset=utf-8");
                }
                return text(200, configToJson(store_.snapshot(), secrets));
            }
            if (path.size() == 4 && path[2] == "config" && path[3] == "import" && request.method == "POST")
            {
                std::vector<std::string> warnings;
                if (!request.body.empty() && request.body.front() != '{' && request.body.front() != '[')
                {
                    store_.importEnv(request.body);
                }
                else
                {
                    warnings = store_.importJson(request.body);
                }
                // LOG_LEVEL applies at once, as on PUT /config (an import no longer flags a restart for it).
                log::setLevel(store_.config().logLevel);
                for (auto const& warning : warnings)
                {
                    log::warn("config_import_warning", {{"warning", warning}});
                }
                return text(200, importAnswer(store_.snapshot(), warnings));
            }
            if (path.size() == 3 && path[2] == "channels" && request.method == "GET")
            {
                std::ostringstream out;
                out << "{\"channels\":[";
                bool first = true;
                for (auto const& channel : store_.config().channels)
                {
                    if (!first)
                    {
                        out << ',';
                    }
                    first = false;
                    out << channelToJson(channel, false);
                }
                out << "]}";
                return text(200, out.str());
            }
            if (path.size() == 3 && path[2] == "channels" && request.method == "POST")
            {
                auto const channel = store_.upsertChannel(request.body);
                return text(200, channelToJson(channel, false));
            }
            if (path.size() == 3 && path[2] == "av" && request.method == "GET")
            {
                std::ostringstream out;
                out << "{\"version\":1,\"channels\":[";
                bool first = true;
                for (auto const& channel : store_.config().channels)
                {
                    if (channel.direction != "ingest")
                    {
                        continue;
                    }
                    out << (first ? "" : ",") << channels_.avEntryJson(channel);
                    first = false;
                }
                out << "]}";
                return text(200, out.str());
            }
            if (path.size() == 4 && path[2] == "av" && request.method == "PUT")
            {
                auto const id = urlDecode(path[3]);
                ChannelConfig existing;
                bool have = false;
                for (auto const& channel : store_.config().channels)
                {
                    if (channel.id == id)
                    {
                        existing = channel;
                        have = true;
                    }
                }
                if (!have)
                {
                    return text(404, "{\"error\":\"unknown channel\"}");
                }
                if (existing.direction != "ingest")
                {
                    return text(422, "{\"error\":\"A/V delays apply to ingest channels only\"}");
                }
                std::string error;
                auto const body = json::parse(request.body, &error);
                if (!error.empty() || !body.is<picojson::object>())
                {
                    return text(422, "{\"error\":\"the body must be a JSON object\"}");
                }
                double videoMs = 0;
                double audioMs = 0;
                if (!avDelayField(body, "video_delay_ms", existing.avVideoDelayMs, &videoMs, &error) ||
                    !avDelayField(body, "audio_delay_ms", existing.avAudioDelayMs, &audioMs, &error))
                {
                    return text(422, std::string("{\"error\":\"") + log::jsonEscape(error) + "\"}");
                }
                picojson::object av;
                av["video_delay_ms"] = picojson::value(videoMs);
                av["audio_delay_ms"] = picojson::value(audioMs);
                picojson::object patch;
                patch["id"] = picojson::value(id);
                patch["av"] = picojson::value(av);
                auto const channel = store_.upsertChannel(picojson::value(patch).serialize());
                channels_.applyAv(id, channel.avVideoDelayMs, channel.avAudioDelayMs);
                return text(200, channels_.avEntryJson(channel));
            }
            if (path.size() >= 4 && path[2] == "channels")
            {
                auto const& id = path[3];
                if (path.size() == 4 && request.method == "GET")
                {
                    for (auto const& channel : store_.config().channels)
                    {
                        if (channel.id == id)
                        {
                            return text(200, channelToJson(channel, false));
                        }
                    }
                    return text(404, "{\"error\":\"not found\"}");
                }
                if (path.size() == 4 && request.method == "PUT")
                {
                    std::string body = request.body;
                    std::string error;
                    auto root = json::parse(body, &error);
                    if (error.empty() && root.is<picojson::object>() && !json::has(root, "id"))
                    {
                        root.get<picojson::object>()["id"] = picojson::value(id);
                        body = root.serialize();
                    }
                    auto const channel = store_.upsertChannel(body);
                    return text(200, channelToJson(channel, false));
                }
                if (path.size() == 4 && request.method == "DELETE")
                {
                    if (!store_.removeChannel(id))
                    {
                        return text(404, "{\"error\":\"not found\"}");
                    }
                    return text(200, "{\"deleted\":true}");
                }
                if (path.size() == 5 && path[4] == "status" && request.method == "GET")
                {
                    return text(200, channels_.channelJson(id, true));
                }
                if (path.size() == 5 && path[4] == "stats" && request.method == "GET")
                {
                    return text(200, channels_.channelJson(id, true));
                }
                if (path.size() == 5 && path[4] == "peer-url" && request.method == "GET")
                {
                    // Like the config export: the passphrase only on an explicit ?secrets=1.
                    bool const secrets = request.query.find("secrets=1") != std::string::npos || request.query.find("secrets=true") != std::string::npos;
                    auto const config = store_.config();
                    for (auto const& channel : config.channels)
                    {
                        if (channel.id == id)
                        {
                            return text(200, std::string("{\"peer_url\":\"") + log::jsonEscape(peerUrl(channel.srt, config.hostAddress, secrets, config.peerUrlHost))
                                    + "\",\"passphrase_set\":" + (channel.srt.passphrase.empty() ? "false" : "true") + "}");
                        }
                    }
                    return text(404, "{\"error\":\"not found\"}");
                }
                if (path.size() == 5 && path[4] == "thumbnail" && request.method == "GET")
                {
                    auto const jpeg = channels_.thumbnail(id);
                    if (jpeg.empty())
                    {
                        return text(404, "no thumbnail", "text/plain");
                    }
                    return text(200, std::string(reinterpret_cast<char const*>(jpeg.data()), jpeg.size()), "image/jpeg");
                }
                if (path.size() == 5 && path[4] == "matrix" && request.method == "PUT")
                {
                    ChannelConfig existing;
                    bool have = false;
                    for (auto const& channel : store_.config().channels)
                    {
                        if (channel.id == id)
                        {
                            existing = channel;
                            have = true;
                        }
                    }
                    if (!have)
                    {
                        return text(404, "{\"error\":\"not found\"}");
                    }
                    auto body = json::parse(request.body, nullptr);
                    std::string patch = std::string("{\"id\":\"") + id + "\"";
                    if (json::has(body, "preset") || json::has(body, "audio_preset"))
                    {
                        patch += ",\"audio_preset\":\"" + json::fieldString(body, "preset", json::fieldString(body, "audio_preset", "sequential")) + "\"";
                    }
                    // A null value is no value (json::field), never an empty optional to dereference.
                    if (auto const outputs = json::field(body, "audio_outputs"))
                    {
                        patch += ",\"audio_outputs\":" + outputs->serialize();
                    }
                    if (auto const egress = json::field(body, "egress"))
                    {
                        patch += ",\"egress\":" + egress->serialize();
                    }
                    else if (auto const tracks = json::field(body, "audio_tracks"))
                    {
                        patch += ",\"egress\":{\"audio_tracks\":" + tracks->serialize() + "}";
                    }
                    else if (json::has(body, "egress_preset"))
                    {
                        patch += ",\"egress\":{\"audio_preset\":\"" + json::fieldString(body, "egress_preset", "8x-stereo-aac") + "\"}";
                    }
                    patch += "}";
                    auto const channel = store_.upsertChannel(patch);
                    (void)existing;
                    return text(200, channelToJson(channel, false));
                }
                if (path.size() == 5 && path[4] == "coded-route" && request.method == "POST")
                {
                    // A coded receiver's activation without IS-05 (tests, tools): as an IS-05
                    // activation of "<label> coded video" / "<label> coded audio <n>".
                    auto const body = json::parse(request.body, nullptr);
                    auto const receiver = json::fieldString(body, "receiver", "");
                    if (codedReceiverIndex(receiver) < 0)
                    {
                        return text(400, "{\"error\":\"receiver must be video or audio-1 … audio-16\"}");
                    }
                    FlowRoute route;
                    route.active = json::fieldBool(body, "active", true);
                    route.domainId = json::fieldString(body, "domain_id", "");
                    route.flowId = json::fieldString(body, "flow_id", "");
                    channels_.setCodedRoute(id, receiver, route);
                    return text(200, channels_.channelJson(id, true));
                }
                if (path.size() == 5 && path[4] == "route" && request.method == "POST")
                {
                    auto const body = json::parse(request.body, nullptr);
                    FlowRoute video;
                    video.active = json::fieldBool(body, "video_active", true);
                    video.domainId = json::fieldString(body, "video_domain", "");
                    video.flowId = json::fieldString(body, "video_flow", "");
                    FlowRoute audio;
                    audio.active = json::fieldBool(body, "audio_active", video.active);
                    audio.domainId = json::fieldString(body, "audio_domain", video.domainId);
                    audio.flowId = json::fieldString(body, "audio_flow", "");
                    if (!video.flowId.empty())
                    {
                        channels_.setRoute(id, true, video);
                    }
                    if (!audio.flowId.empty())
                    {
                        channels_.setRoute(id, false, audio);
                    }
                    return text(200, channels_.channelJson(id, true));
                }
            }
        }
        return text(404, "{\"error\":\"not found\"}");
    }
    catch (ConfigError const& ex)
    {
        return text(400, std::string("{\"error\":\"") + log::jsonEscape(ex.what()) + "\"}");
    }
    catch (std::exception const& ex)
    {
        return text(500, std::string("{\"error\":\"") + log::jsonEscape(ex.what()) + "\"}");
    }
    (void)kVersion;
}
} // namespace srtgw
