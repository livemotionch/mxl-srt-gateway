// mxl-encoder: encodes raw MXL video and audio once and writes one encoded MXL event flow per
// stream (docs: README.md "mxl-encoder", contract docs/encoded-flows-contract.md in lm-mxl-stack).

#include "encoder/nmos_node.hpp"
#include "encoder/service.hpp"
#include "ops/httpserver.hpp"
#include "util/jsonutil.hpp"
#include "util/logging.hpp"
#include "util/uuid.hpp"
#include "version.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>

#include <pthread.h>
#include <sys/resource.h>

namespace
{
std::atomic<int> gSignal{0};

std::string env(char const* key, std::string const& fallback = {})
{
    char const* value = std::getenv(key);
    return value != nullptr && value[0] != '\0' ? std::string(value) : fallback;
}

std::string slug(std::string const& text)
{
    std::string out;
    for (char c : text)
    {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
        {
            out += c;
        }
        else if (c >= 'A' && c <= 'Z')
        {
            out += static_cast<char>(c - 'A' + 'a');
        }
        else if (!out.empty() && out.back() != '-')
        {
            out += '-';
        }
    }
    while (!out.empty() && out.back() == '-')
    {
        out.pop_back();
    }
    return out.empty() ? "encoder" : out;
}

srtgw::HttpResponse reply(int status, std::string body, std::string const& type = "application/json; charset=utf-8")
{
    srtgw::HttpResponse response;
    response.status = status;
    response.contentType = type;
    response.body = std::move(body);
    return response;
}

std::string errorJson(std::string const& message)
{
    return "{\"error\":\"" + srtgw::log::jsonEscape(message) + "\"}";
}

// "<domain id>/<flow id>": a raw flow a test connects without IS-05.
bool parseTestRoute(std::string const& text, srtgw::FlowRoute* route)
{
    auto const slash = text.find('/');
    if (slash == std::string::npos)
    {
        return false;
    }
    route->active = true;
    route->domainId = text.substr(0, slash);
    route->flowId = text.substr(slash + 1);
    return srtgw::isUuid(route->domainId) && srtgw::isUuid(route->flowId);
}

// Updates without interruption (third_party/mxl_handover): what the handover needs of the
// encoder. Its state is the document and the receivers' IS-05 activations; nothing ever moves
// (busy is false).
class EncoderFunction : public mxl_handover::Function
{
public:
    EncoderFunction(srtgw::encoder::Service& service, std::mutex& controlMu, std::function<void()> registerNmos)
        : service_(service)
        , controlMu_(controlMu)
        , registerNmos_(std::move(registerNmos))
    {
    }

    [[nodiscard]] std::string version() const override { return srtgw::kVersion; }
    [[nodiscard]] std::uint64_t grain_index() const override { return service_.tickIndex(); }
    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> grain_rate() const override
    {
        auto const rate = service_.primaryRate();
        return {static_cast<std::uint32_t>(rate.num), static_cast<std::uint32_t>(rate.den)};
    }
    [[nodiscard]] bool busy() const override { return false; }

    std::optional<std::string> snapshot(std::function<void()> const& freeze, mxl_handover::Busy&) override
    {
        // Under the lock of PUT /api/v1/config: no document change between the two.
        std::lock_guard const lock{controlMu_};
        freeze();
        return service_.handoverSnapshot();
    }

    mxl_handover::Loaded load(std::string const& text) override
    {
        using namespace srtgw;
        mxl_handover::Loaded out;
        std::string err;
        auto const root = json::parse(text, &err);
        if (!err.empty() || !json::isObject(root))
        {
            out.error = "snapshot: not a JSON object" + (err.empty() ? std::string() : ": " + err);
            return out;
        }
        if (json::asString(json::fieldValue(root, "format")) != "mxl-encoder-handover")
        {
            out.error = "snapshot: not an mxl-encoder snapshot";
            return out;
        }
        encoder::Document document;
        try
        {
            document = encoder::parseDocument(json::fieldValue(root, "document").serialize());
        }
        catch (encoder::DocumentError const& ex)
        {
            out.error = std::string("snapshot document: ") + ex.what();
            return out;
        }
        if (auto const problem = encoder::delayProblem(document, service_.settings().config.historyDurationNs); !problem.empty())
        {
            out.warnings.push_back(problem);
        }
        if (auto const problem = service_.takeOverProblem(document); !problem.empty())
        {
            out.error = problem;
            return out;
        }
        std::lock_guard const lock{controlMu_};
        service_.apply(document);
        auto const routes = json::fieldValue(root, "routes");
        if (routes.is<picojson::array>())
        {
            for (auto const& item : routes.get<picojson::array>())
            {
                double const n = json::fieldValue(item, "receiver").is<double>() ? json::fieldValue(item, "receiver").get<double>() : -1;
                if (n < 0 || n > encoder::kAudioReceivers)
                {
                    out.warnings.push_back("a route of an unknown receiver is ignored");
                    continue;
                }
                FlowRoute route;
                route.active = json::fieldValue(item, "active").is<bool>() && json::fieldValue(item, "active").get<bool>();
                route.domainId = json::asString(json::fieldValue(item, "domain_id"));
                route.flowId = json::asString(json::fieldValue(item, "flow_id"));
                route.senderId = json::asString(json::fieldValue(item, "sender_id"));
                service_.setRoute(static_cast<int>(n), route);
            }
        }
        service_.resetWarm();
        log::info("handover_loaded", {{"document", encoder::documentJson(service_.document())}});
        return out;
    }

    void register_nmos() override { registerNmos_(); }

private:
    srtgw::encoder::Service& service_;
    std::mutex& controlMu_;
    std::function<void()> registerNmos_;
};

void saveState(std::string const& dir, std::string const& json)
{
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    auto const path = std::filesystem::path(dir) / "encoder.json";
    auto const temp = path.string() + ".tmp";
    {
        std::ofstream out(temp, std::ios::trunc);
        if (!out)
        {
            srtgw::log::warn("state_save_failed", {{"path", path.string()}});
            return;
        }
        out << json << "\n";
    }
    std::filesystem::rename(temp, path, ec);
    if (ec)
    {
        srtgw::log::warn("state_save_failed", {{"path", path.string()}, {"error", ec.message()}});
    }
}
} // namespace

int main()
{
    using namespace srtgw;
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGTERM);
    sigaddset(&signals, SIGINT);
    pthread_sigmask(SIG_BLOCK, &signals, nullptr);
    rlimit files{};
    if (getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < files.rlim_max)
    {
        files.rlim_cur = files.rlim_max;
        setrlimit(RLIMIT_NOFILE, &files);
    }
    std::thread([&signals] {
        int number = 0;
        if (sigwait(&signals, &number) == 0)
        {
            gSignal.store(number);
        }
    }).detach();
    try
    {
        auto values = environmentValues();
        values.erase("SRTGW_CHANNELS_JSON");
        values.erase("SRTGW_CONFIG_FILE");
        // Ports default to the encoder's own (8130 web, 3282 NMOS) unless set.
        if (values.count("WEB_PORT") == 0)
        {
            values["WEB_PORT"] = "8130";
        }
        if (values.count("NMOS_PORT") == 0)
        {
            values["NMOS_PORT"] = "3282";
        }
        encoder::Settings settings;
        settings.name = env("ENCODER_NAME");
        // The document: ENCODER_CONFIG_JSON, else what the last PUT saved in STATE_DIR.
        auto loaded = loadFromSources({}, "", values);
        std::string documentText = env("ENCODER_CONFIG_JSON");
        auto const statePath = std::filesystem::path(loaded.config.stateDir) / "encoder.json";
        std::string origin = "env";
        if (documentText.empty())
        {
            std::ifstream in(statePath);
            if (in)
            {
                std::stringstream buffer;
                buffer << in.rdbuf();
                documentText = buffer.str();
                origin = "state";
            }
        }
        if (documentText.empty())
        {
            documentText = "{\"video\":null,\"audio_tracks\":[]}";
            origin = "empty";
        }
        encoder::Document document;
        try
        {
            document = encoder::parseDocument(documentText);
        }
        catch (encoder::DocumentError const& ex)
        {
            throw ConfigError(std::string("encoder document (") + origin + "): " + ex.what());
        }
        if (auto const problem = encoder::delayProblem(document, loaded.config.historyDurationNs); !problem.empty())
        {
            log::warn("encoder_delay_too_deep", {{"origin", origin}, {"error", problem}});
        }
        if (settings.name.empty())
        {
            settings.name = document.name.empty() ? "Encoder" : document.name;
        }
        if (document.name.empty())
        {
            document.name = settings.name;
        }
        if (values.count("NMOS_SEED") == 0)
        {
            values["NMOS_SEED"] = loaded.config.hostId + "-enc-" + slug(settings.name);
            loaded = loadFromSources({}, "", values);
        }
        settings.config = loaded.config;
        log::setLevel(settings.config.logLevel);
        settings.hardware = settings.config.encoder.empty() ? "auto" : settings.config.encoder;
        settings.instance = settings.config.nmosLabel.empty() ? slug(settings.name) : settings.config.nmosLabel;
        log::info("starting", {{"app", "mxl-encoder"}, {"version", kVersion}, {"mxl", kMxlRef}, {"name", settings.name}, {"seed", settings.config.nmosSeed},
                                  {"web_port", std::to_string(settings.config.webPort)}, {"nmos_port", std::to_string(settings.config.nmosPort)},
                                  {"domain", settings.config.mxlOutputDomainDir}, {"document", origin}});

        // Updates without interruption: a standby (LM_HANDOVER=standby while another process
        // writes our flows) opens them, writes nothing and waits for the handover.
        mxl_handover::logger() = [](bool warning, std::string const& message) {
            if (warning)
            {
                log::warn("handover", {{"detail", message}});
            }
            else
            {
                log::info("handover", {{"detail", message}});
            }
        };
        std::string firstFlow;
        {
            auto const ids = encoder::makeEncoderIds(settings.config.nmosSeed);
            if (document.video)
            {
                firstFlow = ids.video().flow;
            }
            else if (!document.audioTracks.empty())
            {
                firstFlow = ids.audio(document.audioTracks.front().id).flow;
            }
        }
        mxl_handover::Handover handover{firstFlow.empty() ? mxl_handover::Start::active
                                                          : mxl_handover::Handover::at_start(settings.config.mxlOutputDomainDir, firstFlow)};
        encoder::Service service(settings);
        service.setHandover(&handover);
        // Test knobs: connect the raw receivers without IS-05.
        if (auto const video = env("ENCODER_TEST_VIDEO_FLOW"); !video.empty())
        {
            FlowRoute route;
            if (!parseTestRoute(video, &route))
            {
                throw ConfigError("ENCODER_TEST_VIDEO_FLOW must be <domain id>/<flow id>");
            }
            service.setRoute(0, route);
        }
        if (auto const audio = env("ENCODER_TEST_AUDIO_FLOWS"); !audio.empty())
        {
            std::stringstream list(audio);
            std::string item;
            int n = 1;
            while (std::getline(list, item, ',') && n <= encoder::kAudioReceivers)
            {
                FlowRoute route;
                if (!parseTestRoute(item, &route))
                {
                    throw ConfigError("ENCODER_TEST_AUDIO_FLOWS must be <domain id>/<flow id>[,…]");
                }
                service.setRoute(n++, route);
            }
        }
        service.start(document);

        encoder::EncoderNode nmos(service);
        bool const nmosOn = env("ENCODER_NMOS", "on") != "off";
        // A standby does not register (the ids are the running process's) until the handover.
        if (nmosOn && !handover.is_standby())
        {
            try
            {
                nmos.start();
            }
            catch (std::exception const& ex)
            {
                log::error("nmos_start_failed", {{"port", std::to_string(settings.config.nmosPort)}, {"error", ex.what()}});
                service.stop();
                return 75;
            }
        }

        std::mutex putMu;
        EncoderFunction function(service, putMu, [&] {
            if (!nmosOn || nmos.running())
            {
                return;
            }
            try
            {
                nmos.start();
            }
            catch (std::exception const& ex)
            {
                log::error("nmos_start_failed", {{"port", std::to_string(settings.config.nmosPort)}, {"error", ex.what()}});
            }
        });
        HttpServer server;
        server.setHandler([&](HttpRequest const& request) -> HttpResponse {
            try
            {
                // Updates without interruption: control is refused while a standby, frozen or
                // handed over; the handover's own requests.
                auto handoverReply = [](mxl_handover::Response const& r) {
                    auto response = reply(r.status, r.body);
                    if (r.retry_after)
                    {
                        response.headers.emplace_back("Retry-After", "1");
                    }
                    return response;
                };
                if (auto const r = mxl_handover::guard(handover, request.method, request.path); r.handled)
                {
                    return handoverReply(r);
                }
                if (auto const r = mxl_handover::handle(handover, function, request.method, request.path, request.body); r.handled)
                {
                    return handoverReply(r);
                }
                if (request.path == "/livez")
                {
                    return reply(200, "{\"ok\":true}");
                }
                if (request.path == "/readyz")
                {
                    bool const ready = nmos.registered();
                    return reply(ready ? 200 : 503, std::string("{\"ready\":") + (ready ? "true" : "false") + "}");
                }
                if (request.path == "/metrics")
                {
                    return reply(200, service.metrics(), "text/plain; version=0.0.4");
                }
                if (request.path == "/api/v1/config")
                {
                    if (request.method == "GET")
                    {
                        return reply(200, encoder::documentJson(service.document()));
                    }
                    if (request.method == "PUT")
                    {
                        std::lock_guard const lock{putMu};
                        encoder::Document next;
                        try
                        {
                            next = encoder::parseDocument(request.body);
                        }
                        catch (encoder::DocumentError const& ex)
                        {
                            log::warn("config_rejected", {{"error", ex.what()}});
                            return reply(400, errorJson(ex.what()));
                        }
                        // A/V sync contract v1 §1: a delay the history cannot hold is 422, the
                        // document stays as it was.
                        if (auto const problem = encoder::delayProblem(next, settings.config.historyDurationNs); !problem.empty())
                        {
                            log::warn("config_rejected", {{"error", problem}});
                            return reply(422, errorJson(problem));
                        }
                        service.apply(next);
                        auto const json = encoder::documentJson(service.document());
                        if (handover.owns_state())
                        {
                            saveState(settings.config.stateDir, json);
                        }
                        log::info("config_applied", {{"document", json}});
                        return reply(200, json);
                    }
                    return reply(405, errorJson("method not allowed"));
                }
                if (request.path == "/api/v1/status")
                {
                    return reply(200, service.statusJson());
                }
                if (request.path == "/api/v1/info")
                {
                    auto const& ids = service.ids();
                    return reply(200, "{\"app\":\"mxl-encoder\",\"version\":\"" + std::string(kVersion) + "\",\"mxl\":\"" + kMxlRef + "\",\"ffmpeg\":\"" + kFfmpegRef +
                                          "\",\"name\":\"" + log::jsonEscape(service.document().name) + "\",\"node_id\":\"" + ids.node + "\",\"device_id\":\"" + ids.device +
                                          "\",\"domain_id\":\"" + service.outputDomainId() + "\",\"nmos_seed\":\"" + log::jsonEscape(ids.seed) +
                                          "\",\"nmos_running\":" + (nmos.running() ? "true" : "false") + "}");
                }
                return reply(404, errorJson("not found"));
            }
            catch (std::exception const& ex)
            {
                return reply(500, errorJson(ex.what()));
            }
        });
        if (!server.start(settings.config.webPort))
        {
            log::error("web_bind_failed", {{"port", std::to_string(settings.config.webPort)}});
            service.stop();
            return 75;
        }
        log::info("web_listening", {{"port", std::to_string(server.port())}});
        while (gSignal.load() == 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            // Ready to take over: every output flow open and encoding (warm).
            handover.set_ready(service.warm());
        }
        int const signal = gSignal.load();
        log::info("stopping", {{"signal", std::to_string(signal)}, {"handover", handover.phase()}});
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(std::max(1, settings.config.shutdownTimeoutS));
        service.requestStop();
        service.stop();
        nmos.stop();
        server.stop();
        if (std::chrono::steady_clock::now() > deadline)
        {
            log::warn("shutdown_timeout", {{"seconds", std::to_string(settings.config.shutdownTimeoutS)}});
        }
        std::cout.flush();
        std::cerr.flush();
        std::fflush(nullptr);
        std::_Exit(signal == SIGTERM ? 143 : (signal == 0 ? 0 : 128 + signal));
    }
    catch (ConfigError const& ex)
    {
        log::error("config_invalid", {{"error", ex.what()}});
        return 78;
    }
    catch (std::exception const& ex)
    {
        log::error("startup_failed", {{"error", ex.what()}});
        return 75;
    }
}
