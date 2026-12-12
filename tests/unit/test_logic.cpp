#include "config/config.hpp"
#include "config/store.hpp"
#include "mxl/domain.hpp"
#include "media/adapt.hpp"
#include "media/format.hpp"
#include "media/framesync.hpp"
#include "media/gpu_input.hpp"
#include "media/matrix.hpp"
#include "media/slate.hpp"
#include "media/v210.hpp"
#include "nmos/ids.hpp"
#include "ops/metrics.hpp"
#include "ops/widgets.hpp"
#include "srt/access.hpp"
#include "srt/caller_queue.hpp"
#include "srt/url.hpp"
#include "util/jsonutil.hpp"
#include "util/net.hpp"
#include "util/uuid.hpp"
#include "version.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#include <unistd.h>

using namespace srtgw;

TEST_CASE("uuid v5 matches the RFC URL example")
{
    CHECK(uuidV5(kUuidNamespaceUrl, "https://www.example.com") != "");
    CHECK(isUuid(uuidV5(kUuidNamespaceUrl, "mxl-srt-gateway/lab/node")));
    auto const a = makeNmosIds("lab-srtgw");
    auto const b = makeNmosIds("lab-srtgw");
    CHECK(a.node == b.node);
    CHECK(a.device != a.node);
    ChannelConfig channel = defaultIngest("in1", 9000);
    auto const flowA = a.videoFlow(channel);
    channel.target.rate = Rate{25, 1, "25"};
    auto const flowB = a.videoFlow(channel);
    CHECK(flowA != flowB);
    CHECK(a.videoSender(channel) == b.videoSender(defaultIngest("in1", 9000)));
}

TEST_CASE("config environment overrides the file and defaults")
{
    std::map<std::string, std::string> file = {{"WEB_PORT", "8200"}, {"LOG_LEVEL", "debug"}, {"HOST_ID", "from-file"}};
    std::map<std::string, std::string> env = {{"WEB_PORT", "8300"}, {"DECODER", "cpu"}};
    auto const loaded = loadFromSources(file, "[]", env);
    CHECK(loaded.config.webPort == 8300);
    CHECK(loaded.config.logLevel == "debug");
    CHECK(loaded.config.hostId == "from-file");
    CHECK(loaded.config.decoder == "cpu");
    CHECK(loaded.origin.at("WEB_PORT") == ValueOrigin::Env);
    CHECK(loaded.origin.at("LOG_LEVEL") == ValueOrigin::File);
    CHECK(loaded.origin.at("ENCODER") == ValueOrigin::Default);
    CHECK(loaded.config.srtPortMin == 9000);
    CHECK(loaded.config.srtPortMax == 9099);
    CHECK(isUuid(loaded.config.mxlOutputDomainId));
}

TEST_CASE("GPU_FLOWS and GPU_FLOWS_HOST: defaults, values, export")
{
    auto const defaults = loadFromSources({}, "", {});
    CHECK(defaults.config.gpuFlows == "auto");
    CHECK(defaults.config.gpuFlowsHost == "on-demand");
    CHECK(defaults.origin.at("GPU_FLOWS") == ValueOrigin::Default);
    auto const set = loadFromSources({{"GPU_FLOWS_HOST", "always"}}, "", {{"GPU_FLOWS", "OFF"}});
    CHECK(set.config.gpuFlows == "off");
    CHECK(set.config.gpuFlowsHost == "always");
    CHECK(set.origin.at("GPU_FLOWS") == ValueOrigin::Env);
    CHECK(set.origin.at("GPU_FLOWS_HOST") == ValueOrigin::File);
    CHECK_THROWS_AS(loadFromSources({}, "", {{"GPU_FLOWS", "on"}}), ConfigError);
    CHECK_THROWS_AS(loadFromSources({}, "", {{"GPU_FLOWS_HOST", "never"}}), ConfigError);
    CHECK(isRestartKey("GPU_FLOWS"));
    CHECK(isRestartKey("GPU_FLOWS_HOST"));
    // Owned settings since 1.5.1-lm.5: the stored one (origin File) is exported, the environment's is not.
    CHECK(exportEnv(set) == "GPU_FLOWS_HOST=always\n");
    CHECK(configToJson(set, false).find("\"GPU_FLOWS_HOST\":\"always\"") != std::string::npos);
}

TEST_CASE("platform settings keep aliases and reject bad announce addresses")
{
    auto const host = loadFromSources({}, "", {{"NMOS_HOST_ADDRESS", "10.1.2.3"}, {"SRTGW_PUBLIC_IP", "10.9.9.9"}});
    CHECK(host.config.hostAddress == "10.1.2.3");
    auto const alias = loadFromSources({}, "", {{"SRTGW_PUBLIC_IP", "10.4.5.6"}});
    CHECK(alias.config.hostAddress == "10.4.5.6");
    CHECK_THROWS_AS(loadFromSources({}, "", {{"NMOS_HOST_ADDRESS", "srtgw.example"}}), ConfigError);
    CHECK_THROWS_AS(loadFromSources({}, "", {{"SRTGW_PUBLIC_IP", "127.0.0.1"}}), ConfigError);
    CHECK_THROWS_AS(loadFromSources({}, "", {{"NMOS_HOST_ADDRESS", "0.0.0.0"}}), ConfigError);

    auto const ms = loadFromSources({}, "", {{"MXL_HISTORY_DURATION_MS", "2500"}, {"SRTGW_HISTORY_DURATION_NS", "5"}});
    CHECK(ms.config.historyDurationNs == 2500LL * 1000000LL);
    auto const ns = loadFromSources({}, "", {{"SRTGW_HISTORY_DURATION_NS", "2000000000"}});
    CHECK(ns.config.historyDurationNs == 2000000000LL);

    auto const query = loadFromSources({}, "", {{"NMOS_REGISTRY_PORT", "4000"}});
    CHECK(query.config.nmosQueryPort == 4001);
    CHECK(query.config.nmosQueryAddress.empty());
    auto const querySet = loadFromSources({}, "", {{"NMOS_REGISTRY_ADDRESS", "10.0.0.8"}, {"NMOS_QUERY_ADDRESS", "10.0.0.9"}, {"NMOS_QUERY_PORT", "4002"}});
    CHECK(querySet.config.nmosQueryAddress == "10.0.0.9");
    CHECK(querySet.config.nmosQueryPort == 4002);

    CHECK_THROWS_AS(loadFromSources({}, "", {{"NMOS_TAGS", "[1]"}}), ConfigError);
    auto const tags = loadFromSources({}, "", {{"NMOS_TAGS", "{\"urn:x-srf:production\":[\"sport-sa\"],\"urn:x-srf:function\":[\"srt1\"]}"}});
    CHECK(tags.config.nmosTagsJson.find("sport-sa") != std::string::npos);
    CHECK(tags.config.cleanupOnExit == false);
    CHECK(loadFromSources({}, "", {{"MXL_CLEANUP_ON_EXIT", "true"}}).config.cleanupOnExit);
    CHECK(loadFromSources({}, "", {}).config.stateDir == "/config");
    CHECK(loadFromSources({}, "", {}).config.shutdownTimeoutS == 10);
    CHECK(loadFromSources({}, "", {}).config.nmosDnsSd == false);

    auto const a = makeNmosIds("sport-sa-srtgw");
    auto const b = makeNmosIds("sport-sa-srtgw");
    CHECK(a.node == b.node);
    CHECK(a.domain == b.domain);
    CHECK(a.node != makeNmosIds("other").node);
}

TEST_CASE("output domain files are not overwritten and cleanup stays inside the domain")
{
    auto const root = std::filesystem::temp_directory_path() / "srtgw-domain-test";
    std::filesystem::remove_all(root);
    auto const path = root / "own";
    std::string error;
    CHECK(ensureOutputDomain(path.string(), "11111111-1111-4111-8111-111111111111", 1000000000, &error));
    auto const before = std::filesystem::file_size(path / "domain_def.json");
    CHECK(ensureOutputDomain(path.string(), "11111111-1111-4111-8111-111111111111", 1000000000, &error));
    CHECK(std::filesystem::file_size(path / "domain_def.json") == before);
    CHECK_FALSE(ensureOutputDomain(path.string(), "22222222-2222-4222-8222-222222222222", 1000000000, &error));
    CHECK(error.find("refusing") != std::string::npos);
    std::ifstream in(path / "domain_def.json");
    std::string text;
    std::getline(in, text);
    CHECK(text.find("11111111-1111-4111-8111-111111111111") != std::string::npos);
    // BCP-007-03 schema: id, label, description and tags are required.
    CHECK(text.find("\"label\":\"") != std::string::npos);
    CHECK(text.find("\"description\":\"") != std::string::npos);
    CHECK(text.find("\"tags\":{}") != std::string::npos);
    CHECK_FALSE(removeOwnDomain(path.string(), "22222222-2222-4222-8222-222222222222"));
    CHECK(std::filesystem::exists(path / "domain_def.json"));
    CHECK(removeOwnDomain(path.string(), "11111111-1111-4111-8111-111111111111"));
    CHECK_FALSE(std::filesystem::exists(path));
    CHECK_FALSE(removeOwnDomain("/", "11111111-1111-4111-8111-111111111111"));
    std::filesystem::remove_all(root);
}

TEST_CASE("a flow re-created under the same id has another data file")
{
    auto const root = std::filesystem::temp_directory_path() / "srtgw-flowfile-test";
    std::filesystem::remove_all(root);
    std::string const flow = "33333333-3333-4333-8333-333333333333";
    auto const dir = root / (flow + ".mxl-flow");
    FlowFileId first;
    CHECK_FALSE(flowFileId(root.string(), flow, &first));
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "data") << "old";
    REQUIRE(flowFileId(root.string(), flow, &first));
    FlowFileId same;
    REQUIRE(flowFileId(root.string(), flow, &same));
    CHECK(same == first);
    // What a restarted writer does: the old files go (a reader keeps its mapping), new ones come.
    // The old file stays open here, as a reader's mapping would keep it, so its inode is not reused.
    std::ifstream held(dir / "data");
    std::filesystem::remove_all(dir);
    FlowFileId gone;
    CHECK_FALSE(flowFileId(root.string(), flow, &gone));
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "data") << "new";
    FlowFileId second;
    REQUIRE(flowFileId(root.string(), flow, &second));
    CHECK_FALSE(second == first);
    std::filesystem::remove_all(root);
}

TEST_CASE("a matrix patch keeps the channel label and the per-tap gains")
{
    auto original = channelFromJson("{\"id\":\"in1\",\"label\":\"Ingest 1\",\"direction\":\"ingest\"}", nullptr);
    CHECK(original.label == "Ingest 1");
    auto patched = channelFromJson(
        "{\"id\":\"in1\",\"audio_outputs\":[{\"channels\":2,\"preset\":\"custom\",\"routes\":[[{\"track\":0,\"channel\":0,\"gain_db\":0},{\"track\":0,\"channel\":2,\"gain_db\":-3}],[{\"track\":1,\"channel\":1,\"gain_db\":-6,\"mute\":true}]]}],\"egress\":{\"audio_tracks\":[{\"codec\":\"aac\",\"layout\":\"stereo\",\"channels\":[4,1],\"language\":\"ger\",\"gain_db\":-1.5}]}}",
        &original);
    CHECK(patched.label == "Ingest 1");
    CHECK(patched.audioOutputs.size() == 1);
    CHECK(patched.audioOutputs[0].routes[0].size() == 2);
    CHECK(patched.audioOutputs[0].routes[0][1].gainDb == doctest::Approx(-3.0));
    CHECK(patched.audioOutputs[0].routes[1][0].mute);
    CHECK(patched.egress.audioTracks[0].channels.size() == 2);
    CHECK(patched.egress.audioTracks[0].channels[0] == 4);
    CHECK(patched.egress.audioTracks[0].language == "ger");
    CHECK(patched.egress.codec == original.egress.codec);
}

TEST_CASE("v210 fields: one parity of the rows, and back")
{
    for (auto const& raster : {std::pair{1920, 1080}, std::pair{718, 9}})
    {
        int const width = raster.first;
        int const height = raster.second;
        CAPTURE(height);
        int const cw = (width + 1) / 2;
        int const ch = (height + 1) / 2;
        std::vector<std::uint8_t> y(static_cast<std::size_t>(width * height));
        std::vector<std::uint8_t> cb(static_cast<std::size_t>(cw * ch));
        std::vector<std::uint8_t> cr(cb.size());
        for (std::size_t i = 0; i < y.size(); ++i)
        {
            y[i] = static_cast<std::uint8_t>(i * 7 + i / 1000);
        }
        for (std::size_t i = 0; i < cb.size(); ++i)
        {
            cb[i] = static_cast<std::uint8_t>(i * 13);
            cr[i] = static_cast<std::uint8_t>(i * 5 + 3);
        }
        auto const stride = v210Stride(width);
        std::vector<std::uint8_t> frame(v210Size(width, height));
        yuv420ToV210(y.data(), width, cb.data(), cr.data(), cw, width, height, true, frame.data(), stride);
        std::vector<std::vector<std::uint8_t>> fields;
        for (int parity : {0, 1})
        {
            std::vector<std::uint8_t> direct(stride * static_cast<std::size_t>((height + 1 - parity) / 2));
            yuv420ToV210(y.data(), width, cb.data(), cr.data(), cw, width, height, true, direct.data(), stride, parity);
            std::vector<std::uint8_t> cut(direct.size());
            copyV210Field(frame.data(), stride, height, parity, cut.data());
            CHECK(direct == cut);
            fields.push_back(direct);
        }
        std::vector<std::uint8_t> woven(frame.size());
        interleaveV210Fields(fields[0].data(), fields[1].data(), stride, height, woven.data());
        CHECK(woven == frame);
    }
}

TEST_CASE("the x264 thread count is kept and clamped")
{
    auto const channel = channelFromJson("{\"id\":\"out1\",\"direction\":\"egress\",\"egress\":{\"threads\":4}}", nullptr);
    CHECK(channel.egress.threads == 4);
    CHECK(channelFromJson(channelToJson(channel, true), nullptr).egress.threads == 4);
    CHECK(channelFromJson("{\"id\":\"out1\",\"direction\":\"egress\",\"egress\":{\"threads\":500}}", nullptr).egress.threads == 64);
    CHECK(channelFromJson("{\"id\":\"out1\",\"direction\":\"egress\"}", nullptr).egress.threads == 0);
}

TEST_CASE("the x264 preset does not replace the egress audio tracks")
{
    auto const channel = channelFromJson(
        "{\"id\":\"out1\",\"direction\":\"egress\",\"egress\":{\"preset\":\"veryfast\",\"audio_tracks\":[{\"codec\":\"aac\",\"layout\":\"stereo\",\"channels\":[0,1],\"language\":\"eng\"},{\"codec\":\"mp2\",\"layout\":\"stereo\",\"channels\":[2,3]}]}}",
        nullptr);
    CHECK(channel.egress.preset == "veryfast");
    REQUIRE(channel.egress.audioTracks.size() == 2);
    // A saved channel (the config file, GET /channels) carries both and loads the same tracks.
    auto const again = channelFromJson(channelToJson(channel, true), nullptr);
    REQUIRE(again.egress.audioTracks.size() == 2);
    CHECK(again.egress.audioTracks[0].language == "eng");
    CHECK(again.egress.audioTracks[1].codec == "mp2");
    auto const preset = channelFromJson("{\"id\":\"out1\",\"egress\":{\"audio_preset\":\"8x-stereo-aac\"}}", &channel);
    CHECK(preset.egress.audioTracks.size() == 8);
    CHECK(preset.egress.preset == "veryfast");
    auto const legacy = channelFromJson("{\"id\":\"out1\",\"egress\":{\"preset\":\"16ch-302m\"}}", &channel);
    CHECK(legacy.egress.audioTracks.size() == 2);
    CHECK(legacy.egress.audioTracks[0].codec == "s302m");
    CHECK(legacy.egress.preset == "veryfast");
}

TEST_CASE("saved settings keep the environment and flag a restart only for an accepted change")
{
    ConfigStore store(loadFromSources({{"LOG_LEVEL", "info"}}, "[]", {{"WEB_PORT", "8300"}, {"NMOS_HOST_ADDRESS", "10.1.2.3"}}));
    store.replaceGlobals({{"LOG_LEVEL", "debug"}, {"DECODER", "auto"}});
    auto snapshot = store.snapshot();
    CHECK(snapshot.config.logLevel == "debug");
    CHECK(snapshot.config.webPort == 8300);
    CHECK(snapshot.origin.at("WEB_PORT") == ValueOrigin::Env);
    CHECK(snapshot.origin.at("LOG_LEVEL") == ValueOrigin::File);
    CHECK_FALSE(snapshot.restartRequired);
    CHECK_THROWS_AS(store.replaceGlobals({{"DECODER", "gpu"}}), ConfigError);
    CHECK_FALSE(store.snapshot().restartRequired);
    CHECK(store.snapshot().config.decoder == "auto");
    store.replaceGlobals({{"DECODER", "cpu"}});
    CHECK(store.snapshot().restartRequired);
    CHECK(store.snapshot().config.decoder == "cpu");
}

TEST_CASE("WIDGET_FRAME_ANCESTORS defaults to 'self', is kept on save and must be one source list")
{
    CHECK(loadFromSources({}, "[]", {}).config.widgetFrameAncestors == "'self'");
    auto const set = loadFromSources({}, "[]", {{"WIDGET_FRAME_ANCESTORS", "'self' https://designer.example"}});
    CHECK(set.config.widgetFrameAncestors == "'self' https://designer.example");
    std::string error;
    CHECK(json::fieldString(json::parse(configToJson(set, false), &error), "WIDGET_FRAME_ANCESTORS") == "'self' https://designer.example");
    CHECK_THROWS_AS(loadFromSources({}, "[]", {{"WIDGET_FRAME_ANCESTORS", "'self'; script-src *"}}), ConfigError);
    CHECK_THROWS_AS(loadFromSources({}, "[]", {{"WIDGET_FRAME_ANCESTORS", "https://a.example, https://b.example"}}), ConfigError);

    ConfigStore store(loadFromSources({{"WIDGET_FRAME_ANCESTORS", "https://designer.example"}}, "[]", {}));
    store.replaceGlobals({{"LOG_LEVEL", "debug"}});
    CHECK(store.config().widgetFrameAncestors == "https://designer.example");
    store.replaceGlobals({{"WIDGET_FRAME_ANCESTORS", "'none'"}});
    CHECK(store.config().widgetFrameAncestors == "'none'");
}

TEST_CASE("widgets: the list with CORS for listed origins, the page with CSP frame-ancestors")
{
    Config config;
    config.widgetFrameAncestors = "'self' https://designer.example";
    config.channels = {defaultIngest("in1", 9000), defaultEgress("out 2")};
    auto const get = [&](std::string const& path, std::string const& query = "", std::string const& origin = "", std::string const& method = "GET") {
        return widgetResponse(config, HttpRequest{method, path, query, "", {}}, origin, "<!doctype html><title>ui</title>");
    };
    auto const header = [](HttpResponse const& response, std::string const& name) {
        for (auto const& item : response.headers)
        {
            if (item.first == name)
            {
                return item.second;
            }
        }
        return std::string("(none)");
    };

    auto const list = get("/widgets", "", "https://designer.example");
    CHECK(list.status == 200);
    CHECK(header(list, "Access-Control-Allow-Origin") == "https://designer.example");
    CHECK(header(list, "Vary") == "Origin");
    std::string error;
    auto const body = json::parse(list.body, &error);
    REQUIRE(error.empty());
    REQUIRE(body.is<picojson::array>());
    REQUIRE(body.get<picojson::array>().size() == 1);
    auto const& widget = body.get<picojson::array>()[0];
    CHECK(json::fieldString(widget, "id") == "channel-status");
    CHECK(json::fieldString(widget, "version") == kVersion);
    CHECK(json::field(widget, "min_size")->serialize() == R"({"h":200,"w":360})");
    CHECK(json::field(widget, "params")->serialize() ==
          R"x({"properties":{"channel":{"description":"Channel id (ingest or egress)","enum":["in1","out 2"],"title":"Channel","type":"string"}},)x"
          R"x("required":["channel"],"type":"object"})x");
    auto const other = get("/widgets", "", "https://evil.example");
    CHECK(other.status == 200);
    CHECK(header(other, "Access-Control-Allow-Origin") == "(none)");
    CHECK(header(other, "Vary") == "Origin");
    CHECK(header(get("/widgets"), "Access-Control-Allow-Origin") == "(none)");
    auto const post = get("/widgets", "", "", "POST");
    CHECK(post.status == 405);
    CHECK(header(post, "Allow") == "GET");
    CHECK(get("/widgets", "", "", "OPTIONS").status == 405);
    CHECK(get("/widget/channel-status", "channel=in1", "", "PUT").status == 405);

    auto const page = get("/widget/channel-status", "channel=in1&theme=transparent");
    CHECK(page.status == 200);
    CHECK(page.contentType.rfind("text/html", 0) == 0);
    CHECK(page.body == "<!doctype html><title>ui</title>");
    CHECK(header(page, "Content-Security-Policy") == "frame-ancestors 'self' https://designer.example");
    CHECK(header(page, "X-Frame-Options") == "(none)");
    CHECK(header(page, "Access-Control-Allow-Origin") == "(none)");
    CHECK(get("/widget/channel-status", "theme=light&channel=out%202").status == 200);
    CHECK(get("/widget/channel-status", "channel=out+2").status == 200);
    CHECK(get("/widget/channel-status").status == 400);
    CHECK(get("/widget/channel-status", "channel=").status == 400);
    CHECK(get("/widget/channel-status", "channel=in9").status == 400);
    CHECK(get("/widget/channel-status", "channel=in1&theme=pink").status == 400);
    CHECK(get("/widget/tally", "channel=in1").status == 404);
    CHECK(isWidgetPath("/widgets"));
    CHECK(isWidgetPath("/widget/channel-status"));
    CHECK_FALSE(isWidgetPath("/api/v1/status"));
}

TEST_CASE("info names the versions, the node label and the config file")
{
    auto loaded = loadFromSources({}, "[]", {{"HOST_ID", "lab-1"}, {"NMOS_HOST_ADDRESS", "10.1.2.3"}});
    loaded.config.configFile = "/config/gateway.json";
    std::string error;
    auto const info = json::parse(infoJson(loaded.config), &error);
    CHECK(error.empty());
    CHECK(json::fieldString(info, "version") == kVersion);
    CHECK(json::fieldString(info, "mxl") == kMxlRef);
    CHECK(json::fieldString(info, "label") == "lab-1");
    CHECK(json::fieldString(info, "host_address") == "10.1.2.3");
    CHECK(json::fieldString(info, "config_file") == "/config/gateway.json");
    auto const labelled = loadFromSources({}, "[]", {{"NMOS_LABEL", "Edge SRT"}, {"NMOS_HOST_ADDRESS", "10.1.2.3"}});
    CHECK(json::fieldString(json::parse(infoJson(labelled.config), &error), "label") == "Edge SRT");
}

TEST_CASE("the domain list carries the flows and marks the own domain")
{
    auto const root = std::filesystem::temp_directory_path() / "srtgw-flows-test";
    std::filesystem::remove_all(root);
    auto const video = root / "player" / "aaaaaaaa-0000-4000-8000-000000000001.mxl-flow";
    auto const audio = root / "player" / "aaaaaaaa-0000-4000-8000-000000000002.mxl-flow";
    std::filesystem::create_directories(video);
    std::filesystem::create_directories(audio);
    std::filesystem::create_directories(root / "player" / "not-a-flow");
    std::ofstream(root / "player" / "domain_def.json") << "{\"id\":\"11111111-1111-4111-8111-111111111111\",\"label\":\"Player\"}";
    std::ofstream(video / "flow_def.json")
        << "{\"id\":\"aaaaaaaa-0000-4000-8000-000000000001\",\"label\":\"Cam 1\",\"format\":\"urn:x-nmos:format:video\",\"media_type\":\"video/v210\","
           "\"frame_width\":1920,\"frame_height\":1080,\"interlace_mode\":\"progressive\",\"grain_rate\":{\"numerator\":50,\"denominator\":1}}";
    std::ofstream(audio / "flow_def.json")
        << "{\"id\":\"aaaaaaaa-0000-4000-8000-000000000002\",\"label\":\"Cam 1 audio\",\"format\":\"urn:x-nmos:format:audio\",\"media_type\":\"audio/float32\",\"channel_count\":16}";
    std::string error;
    auto const listed = json::parse(domainsJson({DomainRecord{(root / "player").string(), "11111111-1111-4111-8111-111111111111", false}}, "11111111-1111-4111-8111-111111111111"), &error);
    CHECK(error.empty());
    auto const domains = json::field(listed, "domains");
    REQUIRE(domains);
    REQUIRE(domains->get<picojson::array>().size() == 1);
    auto const& domain = domains->get<picojson::array>()[0];
    CHECK(json::fieldString(domain, "label") == "Player");
    CHECK(json::fieldBool(domain, "own", false));
    auto const flows = json::field(domain, "flows");
    REQUIRE(flows);
    REQUIRE(flows->get<picojson::array>().size() == 2);
    int width = 0;
    int channels = 0;
    for (auto const& flow : flows->get<picojson::array>())
    {
        width = std::max(width, json::fieldInt(flow, "frame_width", 0));
        channels = std::max(channels, json::fieldInt(flow, "channel_count", 0));
    }
    CHECK(width == 1920);
    CHECK(channels == 16);
    std::filesystem::remove_all(root);
}

TEST_CASE("internet listener without a passphrase or streamid is rejected")
{
    auto channel = defaultIngest("edge", 9000);
    channel.srt.exposure = "internet";
    std::string json = "[" + channelToJson(channel, true) + "]";
    CHECK_THROWS_AS(loadFromSources({}, json, {}), ConfigError);
    channel.srt.passphrase = "correct horse battery";
    channel.srt.pbkeylen = 32;
    json = "[" + channelToJson(channel, true) + "]";
    CHECK_THROWS_AS(loadFromSources({}, json, {}), ConfigError);
    channel.srt.acceptedStreamIds = {"news-1"};
    json = "[" + channelToJson(channel, true) + "]";
    auto const loaded = loadFromSources({}, json, {});
    CHECK(loaded.config.channels.size() == 1);
    auto const masked = channelToJson(loaded.config.channels[0], false);
    CHECK(masked.find("correct horse") == std::string::npos);
    CHECK(masked.find("passphrase_set") != std::string::npos);
}

TEST_CASE("an RTMP egress: url and stream key, no SRT endpoint, the key kept secret")
{
    std::string const doc = "{\"id\":\"yt\",\"direction\":\"egress\",\"rtmp\":{\"url\":\"rtmp://a.rtmp.youtube.com/live2\",\"stream_key\":\"abcd-efgh-1234\"},"
                            "\"egress\":{\"source\":\"coded\",\"streams\":[{\"receiver\":\"video\"},{\"receiver\":\"audio-1\"}]}}";
    auto const channel = channelFromJson(doc, nullptr);
    CHECK(channel.rtmp.enabled());
    CHECK(rtmpPublishUrl(channel.rtmp) == "rtmp://a.rtmp.youtube.com/live2/abcd-efgh-1234");
    // No SRT caller check (no remote host): it loads.
    auto const loaded = loadFromSources({}, "[" + channelToJson(channel, true) + "]", {});
    REQUIRE(loaded.config.channels.size() == 1);
    CHECK(loaded.config.channels[0].rtmp.streamKey == "abcd-efgh-1234");
    auto const masked = channelToJson(channel, false);
    CHECK(masked.find("abcd-efgh") == std::string::npos);
    CHECK(masked.find("\"stream_key_set\":true") != std::string::npos);
    // A null stream key keeps it, "" clears it; "rtmp": null makes it an SRT egress again.
    CHECK(channelFromJson("{\"rtmp\":{\"stream_key\":null}}", &channel).rtmp.streamKey == "abcd-efgh-1234");
    CHECK(channelFromJson("{\"rtmp\":{\"stream_key\":\"\"}}", &channel).rtmp.streamKey.empty());
    CHECK_FALSE(channelFromJson("{\"rtmp\":null}", &channel).rtmp.enabled());
    // A trailing slash, and no key at all.
    auto caller = [](std::string url, std::string key) {
        RtmpConfig r;
        r.url = std::move(url);
        r.streamKey = std::move(key);
        return r;
    };
    CHECK(rtmpPublishUrl(caller("rtmps://live.example.net:443/app/", "k")) == "rtmps://live.example.net:443/app/k");
    CHECK(rtmpPublishUrl(caller("rtmp://h/app/key", "")) == "rtmp://h/app/key");
    CHECK(rtmpServerLabel(caller("rtmp://user:pw@h:1935/app", "k")) == "rtmp://h:1935/app");
    CHECK(rtmpServerLabel(caller("rtmp://h/app", "k")) == "rtmp://h/app");
    CHECK(rtmpPeerUrl(caller("rtmp://h/app", "k"), "10.0.0.5").empty());
}

TEST_CASE("an RTMP egress needs an rtmp(s) url, coded streams and no backup; an RTMP ingest plays a url")
{
    auto load = [](std::string const& doc) { return loadFromSources({}, "[" + channelToJson(channelFromJson(doc, nullptr), true) + "]", {}); };
    std::string const coded = ",\"egress\":{\"source\":\"coded\",\"streams\":[{\"receiver\":\"video\"}]}";
    CHECK_NOTHROW(load("{\"id\":\"o\",\"direction\":\"egress\",\"rtmp\":{\"url\":\"rtmps://h/app\"}" + coded + "}"));
    CHECK_THROWS_AS(load("{\"id\":\"o\",\"direction\":\"egress\",\"rtmp\":{\"url\":\"http://h/app\"}" + coded + "}"), ConfigError);
    CHECK_THROWS_AS(load("{\"id\":\"o\",\"direction\":\"egress\",\"rtmp\":{\"url\":\"rtmp://h/app\",\"stream_key\":\"a b\"}" + coded + "}"), ConfigError);
    CHECK_THROWS_AS(load("{\"id\":\"o\",\"direction\":\"egress\",\"rtmp\":{\"url\":\"rtmp://h/app\"}}"), ConfigError);
    CHECK_THROWS_AS(load("{\"id\":\"o\",\"direction\":\"egress\",\"rtmp\":{\"url\":\"rtmp://h/app\"},\"backup\":{\"enabled\":true}" + coded + "}"), ConfigError);
    CHECK_NOTHROW(load("{\"id\":\"i\",\"direction\":\"ingest\",\"rtmp\":{\"url\":\"rtmp://h/app\",\"stream_key\":\"k\"}}"));
    CHECK_THROWS_AS(load("{\"id\":\"i\",\"direction\":\"ingest\",\"rtmp\":{\"url\":\"srt://h:9000\"}}"), ConfigError);
    CHECK_THROWS_AS(load("{\"id\":\"i\",\"direction\":\"ingest\",\"rtmp\":{\"url\":\"rtmp://h/app\"},\"backup\":{\"enabled\":true}}"), ConfigError);
}

TEST_CASE("an RTMP listener: a port in the range, used once, and a stream key; the URL without the key")
{
    auto load = [](std::string const& doc) { return loadFromSources({}, "[" + doc + "]", {}); };
    std::string const coded = ",\"egress\":{\"source\":\"coded\",\"streams\":[{\"receiver\":\"video\"}]}";
    std::string const in = "{\"id\":\"obs\",\"direction\":\"ingest\",\"rtmp\":{\"mode\":\"listener\",\"local_port\":9010,\"stream_key\":\"s3cret\"}}";
    auto const loaded = load(in);
    REQUIRE(loaded.config.channels.size() == 1);
    auto const& rtmp = loaded.config.channels[0].rtmp;
    CHECK(rtmp.enabled());
    CHECK(rtmp.listener());
    CHECK(rtmpPublishUrl(rtmp) == "rtmp://0.0.0.0:9010/live/s3cret");
    CHECK(rtmpServerLabel(rtmp) == "rtmp://0.0.0.0:9010/live");
    CHECK(rtmpPeerUrl(rtmp, "10.0.0.5") == "rtmp://10.0.0.5:9010/live");
    auto const masked = channelToJson(loaded.config.channels[0], false);
    CHECK(masked.find("s3cret") == std::string::npos);
    CHECK(masked.find("\"local_port\":9010") != std::string::npos);
    // An egress listener serves a player.
    CHECK_NOTHROW(load("{\"id\":\"o\",\"direction\":\"egress\",\"rtmp\":{\"mode\":\"listener\",\"local_port\":9011,\"stream_key\":\"k\"}" + coded + "}"));
    // No key, a key with a slash, a port outside the range, a port twice (also with an SRT listener).
    CHECK_THROWS_AS(load("{\"id\":\"obs\",\"direction\":\"ingest\",\"rtmp\":{\"mode\":\"listener\",\"local_port\":9010}}"), ConfigError);
    CHECK_THROWS_AS(load("{\"id\":\"obs\",\"direction\":\"ingest\",\"rtmp\":{\"mode\":\"listener\",\"local_port\":9010,\"stream_key\":\"a/b\"}}"), ConfigError);
    CHECK_THROWS_AS(load("{\"id\":\"obs\",\"direction\":\"ingest\",\"rtmp\":{\"mode\":\"listener\",\"local_port\":80,\"stream_key\":\"k\"}}"), ConfigError);
    CHECK_THROWS_AS(load(in + "," + "{\"id\":\"b\",\"direction\":\"ingest\",\"rtmp\":{\"mode\":\"listener\",\"local_port\":9010,\"stream_key\":\"k\"}}"), ConfigError);
    CHECK_THROWS_AS(load(in + "," + channelToJson(defaultIngest("srt", 9010), true)), ConfigError);
    CHECK_THROWS_AS(load("{\"id\":\"obs\",\"direction\":\"ingest\",\"rtmp\":{\"mode\":\"push\",\"url\":\"rtmp://h/a\"}}"), ConfigError);
}

TEST_CASE("listener ports must sit inside the configured range")
{
    auto channel = defaultIngest("in", 80);
    CHECK_THROWS_AS(loadFromSources({}, "[" + channelToJson(channel, true) + "]", {}), ConfigError);
}

TEST_CASE("sync latency and audio offset stay within their ranges")
{
    auto channel = defaultIngest("in", 9000);
    channel.syncLatencyMs = 2000;
    channel.audioOffsetMs = -1000;
    CHECK(loadFromSources({}, "[" + channelToJson(channel, true) + "]", {}).config.channels.size() == 1);
    channel.syncLatencyMs = 2001;
    CHECK_THROWS_AS(loadFromSources({}, "[" + channelToJson(channel, true) + "]", {}), ConfigError);
    channel.syncLatencyMs = 120;
    channel.audioOffsetMs = 1000.5;
    CHECK_THROWS_AS(loadFromSources({}, "[" + channelToJson(channel, true) + "]", {}), ConfigError);
    channel.audioOffsetMs = 0;
    CHECK(channel.avResyncMs == 40);
    channel.avResyncMs = 1000;
    CHECK(loadFromSources({}, "[" + channelToJson(channel, true) + "]", {}).config.channels.front().avResyncMs == 1000);
    channel.avResyncMs = 39;
    CHECK_THROWS_AS(loadFromSources({}, "[" + channelToJson(channel, true) + "]", {}), ConfigError);
}

TEST_CASE("an audio slice that wraps the ring is read from both fragments")
{
    // Two channel rings of 8 samples, 16 floats apart (MXL pages them): channel c, position i
    // holds c * 100 + i.
    std::vector<float> rings(32, -1.f);
    for (int c = 0; c < 2; ++c)
    {
        for (int i = 0; i < 8; ++i)
        {
            rings[static_cast<std::size_t>(c * 16 + i)] = static_cast<float>(c * 100 + i);
        }
    }
    auto const* ring = reinterpret_cast<std::uint8_t const*>(rings.data());
    std::size_t const stride = 16 * sizeof(float);
    // 5 samples from position 6: 6 and 7 at the end of the ring, then 0, 1 and 2 at its start.
    // 1.3.1 left the last three silent (once per ring, every ~2 s on the lab).
    std::vector<float> out(10, 0.f);
    interleaveSlice({ring + 6 * sizeof(float), 2 * sizeof(float)}, {ring, 3 * sizeof(float)}, stride, 2, 5, out.data(), 2);
    CHECK(out == std::vector<float>{6, 106, 7, 107, 0, 100, 1, 101, 2, 102});
    // No wrap: one fragment.
    interleaveSlice({ring + sizeof(float), 5 * sizeof(float)}, {}, stride, 2, 5, out.data(), 2);
    CHECK(out == std::vector<float>{1, 101, 2, 102, 3, 103, 4, 104, 5, 105});
}

TEST_CASE("audio cadence is exact")
{
    for (int i = 0; i < 100; ++i)
    {
        CHECK(samplesPerGrain(i, 50, 1) == 960);
    }
    std::int64_t sum2997 = 0;
    bool saw1601 = false;
    bool saw1602 = false;
    for (int i = 0; i < 100; ++i)
    {
        int const count = samplesPerGrain(i, 30000, 1001);
        CHECK(count >= 1601);
        CHECK(count <= 1602);
        saw1601 = saw1601 || count == 1601;
        saw1602 = saw1602 || count == 1602;
        sum2997 += count;
    }
    CHECK(saw1601);
    CHECK(saw1602);
    std::int64_t sum5994 = 0;
    bool saw800 = false;
    bool saw801 = false;
    for (std::int64_t i = 0; i < 60000; ++i)
    {
        int const count = samplesPerGrain(i, 60000, 1001);
        CHECK(count >= 800);
        CHECK(count <= 801);
        saw800 = saw800 || count == 800;
        saw801 = saw801 || count == 801;
        sum5994 += count;
    }
    CHECK(saw800);
    CHECK(saw801);
    CHECK(sum5994 == 48000LL * 1001);
    CHECK(sampleIndexAtGrain(5, 50, 1) == 4800);
    (void)sum2997;
}

TEST_CASE("adaptation matrix covers the specification rows")
{
    VideoFormat i50;
    i50.width = 1920;
    i50.height = 1080;
    i50.interlaced = true;
    i50.fieldOrder = "tff";
    i50.rate = Rate{25, 1, "25"};
    VideoFormat p50;
    p50.width = 1920;
    p50.height = 1080;
    p50.rate = Rate{50, 1, "50"};
    VideoFormat p25 = p50;
    p25.rate = Rate{25, 1, "25"};
    VideoFormat hd720 = p50;
    hd720.width = 1280;
    hd720.height = 720;
    VideoFormat sd;
    sd.width = 720;
    sd.height = 576;
    sd.rate = Rate{25, 1, "25"};
    sd.color = "bt601";
    sd.interlaced = true;
    sd.fieldOrder = "tff";

    auto const field = planAdaptation(i50, p50, "bwdif", "letterbox", "bicubic", "auto");
    CHECK(field.deint == Deint::BwdifField);
    CHECK(ffmpegFilter(field, false).find("bwdif=mode=send_field") != std::string::npos);
    auto const fieldCuda = ffmpegFilter(field, true);
    CHECK(fieldCuda.find("bwdif_cuda=mode=send_field") != std::string::npos);
    CHECK(fieldCuda.find("hwdownload,format=nv12") != std::string::npos);

    auto const frame = planAdaptation(i50, p25, "bwdif", "letterbox", "bicubic", "auto");
    CHECK(frame.deint == Deint::BwdifFrame);

    auto const lace = planAdaptation(p50, i50, "bwdif", "letterbox", "bicubic", "auto");
    CHECK(lace.lace == Lace::TwoFrames);
    CHECK(ffmpegFilter(lace, false).find("tinterlace=mode=interleave_top") != std::string::npos);

    auto const psf = planAdaptation(p25, i50, "bwdif", "letterbox", "bicubic", "auto");
    CHECK(psf.lace == Lace::Psf);

    auto const scaled = planAdaptation(p50, hd720, "bwdif", "fill", "lanczos", "auto");
    CHECK(scaled.scale);
    CHECK(ffmpegFilter(scaled, false).find("force_original_aspect_ratio=increase") != std::string::npos);
    auto const scaledCuda = ffmpegFilter(scaled, true);
    CHECK(scaledCuda.find("scale_cuda=1280:720:force_original_aspect_ratio=increase:interp_algo=lanczos") != std::string::npos);
    CHECK(scaledCuda.find("hwdownload") < scaledCuda.find("crop=1280:720"));

    VideoFormat hd = p50;
    auto const color = planAdaptation(sd, hd, "yadif", "letterbox", "bicubic", "auto");
    CHECK(color.color);
    CHECK(color.deint != Deint::None);

    VideoFormat p5994 = p50;
    p5994.rate = Rate{60000, 1001, "59.94"};
    auto const sync = planAdaptation(p5994, p50, "bwdif", "letterbox", "bicubic", "auto");
    CHECK(sync.rateBySync);
    CHECK(sync.deint == Deint::None);

    VideoFormat bff = i50;
    bff.fieldOrder = "bff";
    auto const shift = planAdaptation(i50, bff, "bwdif", "letterbox", "bicubic", "auto");
    CHECK(shift.fieldShift);

    VideoFormat anamorphic = sd;
    anamorphic.sarNum = 16;
    anamorphic.sarDen = 11;
    anamorphic.interlaced = false;
    anamorphic.rate = Rate{25, 1, "25"};
    auto const sar = planAdaptation(anamorphic, p25, "weave", "letterbox", "bicubic", "auto");
    CHECK(sar.anamorphic);
    CHECK(ffmpegFilter(sar, false).find("setsar=1") != std::string::npos);

    auto const forced = planAdaptation(p50, p50, "bwdif", "letterbox", "bicubic", "tff");
    CHECK(forced.deint != Deint::None);

    // keepCuda: a chain that runs on the GPU end to end stays there; one that needs a
    // CPU step still downloads and ends in yuv422p10le.
    auto const same = planAdaptation(p50, p50, "bwdif", "letterbox", "bicubic", "auto");
    CHECK(ffmpegFilter(same, true, true) == "null");
    CHECK(ffmpegFilter(same, true).find("hwdownload") != std::string::npos);
    auto const fieldKept = ffmpegFilter(field, true, true);
    CHECK(fieldKept.find("bwdif_cuda=mode=send_field") != std::string::npos);
    CHECK(fieldKept.find("hwdownload") == std::string::npos);
    CHECK(fieldKept.find("format=yuv422p10le") == std::string::npos);
    auto const scaledKept = ffmpegFilter(scaled, true, true);
    CHECK(scaledKept.find("hwdownload") < scaledKept.find("crop=1280:720"));
    CHECK(scaledKept.find("format=yuv422p10le") != std::string::npos);
}

TEST_CASE("frame synchroniser repeats, drops one at a time, and holds")
{
    FrameSynchroniser slow(0, 1000000000);
    std::vector<SourceFrame> frames;
    int repeats = 0;
    int drops = 0;
    for (int i = 0; i < 20; ++i)
    {
        if (i % 2 == 0)
        {
            frames.push_back(SourceFrame{i / 2, static_cast<std::int64_t>(i / 2) * 25000000});
        }
        auto const decision = slow.choose(static_cast<std::int64_t>(i) * 20000000, frames);
        slow.commit(decision);
        repeats += decision.repeat ? 1 : 0;
        drops += decision.dropped;
        CHECK(decision.dropped <= 1);
    }
    CHECK(repeats > 0);
    CHECK(drops == 0);

    FrameSynchroniser fast(0, 1000000000);
    frames.clear();
    repeats = 0;
    drops = 0;
    int produced = 0;
    for (int i = 0; i < 30; ++i)
    {
        while (produced * 16 <= i * 20)
        {
            frames.push_back(SourceFrame{produced, static_cast<std::int64_t>(produced) * 16000000});
            ++produced;
        }
        auto const decision = fast.choose(static_cast<std::int64_t>(i) * 20000000, frames);
        fast.commit(decision);
        repeats += decision.repeat ? 1 : 0;
        drops += decision.dropped;
        CHECK(decision.dropped <= 1);
        CHECK_FALSE(decision.slate);
    }
    CHECK(drops > 0);
    CHECK(repeats == 0);

    FrameSynchroniser held(120000000, 500000000);
    frames = {SourceFrame{0, 0}};
    auto const fresh = held.choose(200000000, frames);
    CHECK_FALSE(fresh.slate);
    auto const late = held.choose(900000000, frames);
    CHECK(late.slate);
}

TEST_CASE("frame synchroniser resyncs when the next frames have left the buffer")
{
    // Output last showed frame 10; the decoder kept going and the buffer now
    // holds only frames 20..27 (eight frames, like the ingest queue).
    FrameSynchroniser sync(0, 1000000000);
    sync.commit(SyncDecision{false, false, 0, 10});
    std::vector<SourceFrame> frames;
    for (int i = 20; i < 28; ++i)
    {
        frames.push_back(SourceFrame{i, static_cast<std::int64_t>(i) * 20000000});
    }
    auto const decision = sync.choose(27 * 20000000, frames);
    CHECK_FALSE(decision.slate);
    CHECK(decision.sourceIndex == 27);
    CHECK(decision.dropped == 16);
    sync.commit(decision);
    frames.push_back(SourceFrame{28, 28 * 20000000});
    auto const next = sync.choose(28 * 20000000, frames);
    CHECK(next.sourceIndex == 28);
    CHECK(next.dropped == 0);
}

TEST_CASE("audio aligner steps until the start-up error is within the tolerance")
{
    std::int64_t const ms = 1000000;
    // No audio arrives late for its due time.
    std::int64_t const onTime = INT64_MIN;
    // 1.3.0 on the lab: the queue kept ~1 s of start-up audio, its first sample ~960 ms older
    // than the sync latency asks for. After one window all of it is dropped at once.
    AudioAligner late;
    for (int grain = 0; grain < 24; ++grain)
    {
        CHECK(late.add(960 * ms, onTime) == 0);
    }
    CHECK(late.add(960 * ms, onTime) == 960 * 48);
    CHECK(late.speed == 0.0);
    // A backlog is late audio, not a short queue: nothing is held.
    CHECK(late.holdNs == 0);
    // The video mapping still settles: what is left beyond 20 ms is stepped too.
    std::int64_t dropped = 0;
    for (int grain = 0; grain < 25; ++grain)
    {
        dropped += late.add(64 * ms, onTime);
    }
    CHECK(dropped == 64 * 48);
    CHECK_FALSE(late.aligned);
    // Within 20 ms: aligned, the rest is left to the resampler.
    for (int grain = 0; grain < 25; ++grain)
    {
        CHECK(late.add(15 * ms, onTime) == 0);
    }
    CHECK(late.aligned);
    // Audio due later than the output: silence is inserted in front of it.
    AudioAligner early;
    std::int64_t inserted = 0;
    for (int grain = 0; grain < 25; ++grain)
    {
        inserted += early.add(-70 * ms, onTime);
    }
    CHECK(inserted == -70 * 48);
}

TEST_CASE("audio aligner corrects small errors by speed, large ones by a step")
{
    std::int64_t const ms = 1000000;
    std::int64_t const onTime = INT64_MIN;
    AudioAligner aligner;
    auto window = [&](std::int64_t errorNs) {
        std::int64_t moved = 0;
        for (int grain = 0; grain < aligner.window; ++grain)
        {
            moved += aligner.add(errorNs, onTime);
        }
        return moved;
    };
    CHECK(window(0) == 0);
    REQUIRE(aligner.aligned);
    // 4 ms late: 0.2 % faster (gone in about 2 s), no step.
    CHECK(window(4 * ms) == 0);
    CHECK(aligner.speed == doctest::Approx(0.002));
    // 3 ms early: slower.
    CHECK(window(-3 * ms) == 0);
    CHECK(aligner.speed == doctest::Approx(-0.0015));
    // A decoder that falls behind: +-60 ms of jitter around 4 ms averages out to the same speed.
    for (int grain = 0; grain < aligner.window; ++grain)
    {
        std::int64_t const jitter = grain == aligner.window - 1 ? 0 : (grain % 2 == 0 ? 60 : -60);
        CHECK(aligner.add((4 + jitter) * ms, onTime) == 0);
    }
    CHECK(aligner.speed == doctest::Approx(0.002));
    // Up to the step threshold (av_resync_ms, 40) the speed is clamped to 0.5 %, nothing is stepped.
    CHECK(window(30 * ms) == 0);
    CHECK(aligner.speed == doctest::Approx(0.005));
    CHECK(window(-40 * ms) == 0);
    CHECK(aligner.speed == doctest::Approx(-0.005));
    // Beyond it (a jump in the source timestamps): a step, the speed back to nominal, and the
    // alignment starts over.
    CHECK(window(150 * ms) == 150 * 48);
    CHECK(aligner.speed == 0.0);
    CHECK_FALSE(aligner.aligned);
    CHECK(window(-30 * ms) == -30 * 48);
    CHECK(window(5 * ms) == 0);
    CHECK(aligner.aligned);
}

TEST_CASE("audio aligner keeps the queue from running dry")
{
    std::int64_t const ms = 1000000;
    AudioAligner bursts;
    auto window = [&](std::int64_t errorNs, std::int64_t lowNs) {
        std::int64_t moved = 0;
        for (int grain = 0; grain < bursts.window; ++grain)
        {
            // Every 6th grain a burst arrives, as late as the queue ran short (error - headroom).
            moved += bursts.add(errorNs, grain % 6 == 5 ? errorNs - lowNs : INT64_MIN);
        }
        return moved;
    };
    // FFmpeg's TS muxer sends the audio in bursts: on time by the mapping, but the queue runs
    // 30 ms dry before a burst. The audio is held 40 ms later (30 + the 10 ms margin).
    CHECK(window(0, -30 * ms) == -40 * 48);
    CHECK(bursts.holdNs == 40 * ms);
    // Now 40 ms late by the mapping, the queue 10 ms above a grain at its lowest: aligned.
    CHECK(window(40 * ms, 10 * ms) == 0);
    CHECK(bursts.aligned);
    CHECK(bursts.speed == 0.0);
    // Spare headroom releases the hold slowly: 0.5 ms per window, a tiny speed-up.
    CHECK(window(40 * ms, 30 * ms) == 0);
    CHECK(bursts.holdNs == 39500000);
    CHECK(bursts.speed == doctest::Approx(0.00025));
    // A later burst (5 ms short of a grain, 38 ms late) holds 53 ms at once: the 13.5 ms more is
    // inserted now (the video waits as long), the rest is a small speed.
    CHECK(window(38 * ms, -5 * ms) == -648);
    CHECK(bursts.holdNs == 53 * ms);
    CHECK(bursts.speed == doctest::Approx(-0.00075));
    // Audio early by the mapping and a short queue ask for the same delay: it is not added twice.
    AudioAligner early;
    for (int grain = 0; grain < early.window; ++grain)
    {
        CHECK(early.add(0, -100 * ms) == 0);
    }
    for (int grain = 0; grain < early.window; ++grain)
    {
        CHECK(early.add(-35 * ms, grain % 6 == 5 ? -35 * ms : -135 * ms) == 0);
    }
    CHECK(early.holdNs == 0);
    CHECK(early.speed == doctest::Approx(-0.005));
}

TEST_CASE("the PTS mapping follows the earliest frames and steps only for a lasting change")
{
    std::int64_t const ms = 1000000;
    PtsMapper mapper;
    mapper.window = 5;
    auto window = [&](std::int64_t lowest, std::vector<std::int64_t> const& late) {
        std::int64_t step = mapper.add(lowest * ms);
        for (auto const extra : late)
        {
            step += mapper.add((lowest + extra) * ms);
        }
        return step;
    };
    // Start-up: the first frame, then the lowest one; the first window's minimum.
    CHECK(mapper.add(1000 * ms) == 0);
    CHECK(mapper.offsetNs == 1000 * ms);
    CHECK(window(900, {50, 5, 20}) == 0);
    CHECK(mapper.offsetNs == 900 * ms);
    // Late frames (a sender's bursts, a busy decoder) do not move it.
    CHECK(window(900, {80, 40, 60, 10}) == 0);
    CHECK(mapper.offsetNs == 900 * ms);
    // A drifting source clock: at most 1 ms per window.
    CHECK(window(903, {30, 30, 30, 30}) == 0);
    CHECK(mapper.offsetNs == 901 * ms);
    // One window of only late frames does not step it...
    CHECK(window(1000, {10, 10, 10, 10}) == 0);
    CHECK(window(901, {10, 10, 10, 10}) == 0);
    CHECK(mapper.offsetNs == 901 * ms);
    // ...two in a row do, and add() returns the step (the audio moves by it at once).
    CHECK(window(1101, {10, 10, 10, 10}) == 0);
    CHECK(window(1101, {10, 10, 10, 10}) == 200 * ms);
    CHECK(mapper.offsetNs == 1101 * ms);
    CHECK(window(1001, {0, 0, 0, 0}) == 0);
    CHECK(window(1001, {0, 0, 0, 0}) == -100 * ms);
}

TEST_CASE("audio aligner holds no one-off late batch and drops a hold that is no longer needed")
{
    std::int64_t const ms = 1000000;
    AudioAligner aligner;
    // Each grain: the queue error, and how late the audio that arrived came (INT64_MIN: none).
    auto window = [&](std::int64_t errorNs, std::int64_t lateNs) {
        std::int64_t moved = 0;
        for (int grain = 0; grain < aligner.window; ++grain)
        {
            moved += aligner.add(errorNs, grain == aligner.window - 1 ? lateNs : INT64_MIN);
        }
        return moved;
    };
    CHECK(window(0, -100 * ms) == 0);
    REQUIRE(aligner.aligned);
    // A source restart behind an egress: the audio its muxer kept over the stall arrives 1.2 s
    // late, once. 1.4.4 held all audio 1.21 s later and released it by 0.5 ms per window (half an
    // hour of lip sync off); now nothing is held and nothing moves.
    CHECK(window(0, 1200 * ms) == 0);
    CHECK(aligner.holdNs == 0);
    CHECK_FALSE(aligner.resynced);
    CHECK(window(0, -100 * ms) == 0);
    CHECK(aligner.holdNs == 0);
    // A source that now sends its audio 300 ms late for good: held from the second window, as a
    // resync (the silence inserted, the audio 310 ms later).
    CHECK(window(0, 300 * ms) == 0);
    CHECK(aligner.holdNs == 0);
    CHECK(window(0, 300 * ms) == -310 * 48);
    CHECK(aligner.holdNs == 310 * ms);
    CHECK(aligner.resynced);
    CHECK(aligner.jumpNs == 310 * ms);
    // Bursts that need 210 ms in every other window do not make the hold pump.
    for (int i = 0; i < 4; ++i)
    {
        // At most the 0.5 ms released in the window before comes back.
        CHECK(window(310 * ms, (i % 2 == 0 ? 200 : 300) * ms) >= -24);
        CHECK_FALSE(aligner.resynced);
    }
    CHECK(aligner.holdNs >= 309 * ms);
    // On time again for two windows: the hold drops at once and the step removes the 310 ms it
    // had delayed the audio by (1.4.4: 0.5 ms per window, about 5 minutes at 50p).
    CHECK(window(310 * ms, -100 * ms) == 0);
    CHECK(aligner.holdNs > 300 * ms);
    CHECK(window(310 * ms, -100 * ms) == 310 * 48);
    CHECK(aligner.holdNs == 0);
    CHECK(aligner.resynced);
    CHECK(aligner.jumpNs == -310 * ms);
    // Missing audio (no arrival) is no reason to drop the hold either.
    AudioAligner held;
    held.holdNs = 200 * ms;
    held.aligned = true;
    for (int grain = 0; grain < held.window; ++grain)
    {
        CHECK(held.add(200 * ms, INT64_MIN) == 0);
    }
    CHECK(held.holdNs == 199500000);
}

TEST_CASE("timestamp mapping through a PTS discontinuity, a source restart and an audio PTS step")
{
    std::int64_t const ms = 1000000;
    std::int64_t const s = 1000 * ms;
    // Video: TAI - PTS of each frame. A sender that restarts on the same connection with a new
    // PTS base (no discontinuity flag): the offset steps once two windows agree, by the jump.
    PtsMapper mapper;
    std::int64_t step = 0;
    for (int frame = 0; frame < 100; ++frame)
    {
        step += mapper.add(5 * s + (frame % 3) * ms);
    }
    CHECK(step == 0);
    CHECK(mapper.offsetNs == 5 * s);
    // The new base is 37 s lower: TAI - PTS is 37 s higher (and the first frames come late).
    for (int frame = 0; frame < 100; ++frame)
    {
        step += mapper.add(42 * s + (frame < 10 ? 80 * ms : 0));
    }
    CHECK(step == 37 * s);
    CHECK(mapper.offsetNs == 42 * s);
    // A new base later than the old one: the same, in the other direction.
    step = 0;
    for (int frame = 0; frame < 100; ++frame)
    {
        step += mapper.add(2 * s);
    }
    CHECK(step == -40 * s);
    // Audio: the queue follows the video mapping (the writer moves it by each step), so what the
    // aligner sees of a source restart is a jump of its error. An audio PTS that steps against
    // the video by more than av_resync_ms (40 ms) is re-anchored within one window.
    AudioAligner aligner;
    auto window = [&](std::int64_t errorNs) {
        std::int64_t moved = 0;
        for (int grain = 0; grain < aligner.window; ++grain)
        {
            moved += aligner.add(errorNs, INT64_MIN);
        }
        return moved;
    };
    CHECK(window(0) == 0);
    REQUIRE(aligner.aligned);
    // The audio PTS stepped 1.8 s back: its samples are 1.8 s older than their due time.
    CHECK(window(1800 * ms) == 1800 * 48);
    CHECK(aligner.resynced);
    CHECK(aligner.jumpNs == -1800 * ms);
    CHECK(window(0) == 0);
    CHECK(aligner.aligned);
    CHECK_FALSE(aligner.resynced);
    // 60 ms forward (1.5 frames at 25p): silence in front of it at once.
    CHECK(window(-60 * ms) == -60 * 48);
    CHECK(aligner.jumpNs == 60 * ms);
    CHECK(window(0) == 0);
    // Drift-sized errors are slewed, never stepped.
    CHECK(window(25 * ms) == 0);
    CHECK_FALSE(aligner.resynced);
    CHECK(aligner.speed == doctest::Approx(0.005));
    // A larger threshold (av_resync_ms 200) slews 60 ms instead.
    AudioAligner lenient;
    lenient.stepNs = 200 * ms;
    for (int grain = 0; grain < lenient.window; ++grain)
    {
        CHECK(lenient.add(0, INT64_MIN) == 0);
    }
    for (int grain = 0; grain < lenient.window; ++grain)
    {
        CHECK(lenient.add(-60 * ms, INT64_MIN) == 0);
    }
    CHECK(lenient.speed == doctest::Approx(-0.005));
    // A gap in the audio PTS up to 1 s is filled with silence; beyond it the aligner steps.
    CHECK(gapSamples(800 * ms) == 800 * 48);
    CHECK(gapSamples(1800 * ms) == 0);
}

TEST_CASE("the audio follows the phase the video frames are shown with on the output grid")
{
    std::int64_t const ms = 1000000;
    std::int64_t const grain = 20 * ms;
    VideoPhase phase;
    // Before a frame was shown: half a grain, as before.
    CHECK(phase.value(grain) == 10 * ms);
    // A loop at 50p: the frames are shown 15 ms after their mapped time + sync latency, every
    // time (1.4.5 lined the audio up at 10 ms: AV -5 ms). Small jitter is smoothed.
    phase.add(15 * ms, grain);
    CHECK(phase.value(grain) == 15 * ms);
    for (int i = 0; i < 200; ++i)
    {
        phase.add((i % 2 == 0 ? 14 : 16) * ms, grain);
    }
    CHECK(std::llabs(phase.value(grain) - 15 * ms) < ms / 4);
    // One odd frame moves it by a twentieth.
    phase.add(19 * ms, grain);
    CHECK(phase.value(grain) == doctest::Approx(15.2 * ms).epsilon(0.01));
    // The mapping stepped (another phase for good): taken at once.
    phase.add(3 * ms, grain);
    CHECK(phase.value(grain) == 3 * ms);
    // Out of the grain (a held frame): clamped to it (0 here), then smoothed like any other.
    phase.add(-40 * ms, grain);
    CHECK(phase.value(grain) == 2850000);
}

TEST_CASE("egress repeats the last good frame for a missing grain and sends the slate only on a loss")
{
    std::int64_t const ms = 1000000;
    std::int64_t const grain = 20 * ms;
    EgressHold hold;
    hold.holdNs = 500 * ms;
    // Nothing good yet (start, a new route): the slate.
    CHECK(hold.decide(false, 0) == EgressPicture::Slate);
    CHECK(hold.decide(true, grain) == EgressPicture::Source);
    // An invalid, skipped or late grain: the last good frame again, not the slate (1.4.5 sent the
    // slate, which broke an analyzer's flash windows behind SRT).
    CHECK(hold.decide(false, 2 * grain) == EgressPicture::Repeat);
    CHECK(hold.decide(true, 3 * grain) == EgressPicture::Source);
    // A source that misses every other grain never shows the slate.
    for (int i = 4; i < 100; ++i)
    {
        CHECK(hold.decide(i % 2 == 0, i * grain) == (i % 2 == 0 ? EgressPicture::Source : EgressPicture::Repeat));
    }
    // A real loss: repeats up to hold_ms after the last good grain, then the slate.
    std::int64_t const last = 98 * grain;
    CHECK(hold.decide(false, last + 500 * ms) == EgressPicture::Repeat);
    CHECK(hold.decide(false, last + 520 * ms) == EgressPicture::Slate);
    CHECK(hold.decide(false, last + 2000 * ms) == EgressPicture::Slate);
    // Recovery: the first good grain is sent at once, and the next miss repeats it.
    CHECK(hold.decide(true, last + 2020 * ms) == EgressPicture::Source);
    CHECK(hold.decide(false, last + 2040 * ms) == EgressPicture::Repeat);
    // A new route: nothing of the old flow is repeated.
    hold.reset();
    CHECK(hold.decide(false, last + 2060 * ms) == EgressPicture::Slate);
    // hold_ms 0: every miss is the slate, as before.
    EgressHold none;
    none.holdNs = 0;
    CHECK(none.decide(true, 0) == EgressPicture::Source);
    CHECK(none.decide(false, grain) == EgressPicture::Slate);
}

TEST_CASE("a gap in the source audio is filled with silence, rounding and jumps are not")
{
    CHECK(gapSamples(1000000) == 0);
    CHECK(gapSamples(-30000000) == 0);
    CHECK(gapSamples(21333333) == 1023);
    CHECK(gapSamples(100000000) == 4800);
    CHECK(gapSamples(2000000000) == 0);
}

TEST_CASE("an MPEG-TS timestamp wrap after 26.5 h is undone, not stepped")
{
    std::int64_t const range = std::int64_t{1} << 33;
    PtsUnwrap video;
    CHECK(video.add(range - 3600) == range - 3600);
    CHECK(video.add(range - 1800) == range - 1800);
    // Wrapped: continues past 2^33.
    CHECK(video.add(0) == range);
    CHECK(video.add(1800) == range + 1800);
    // A DTS from before the wrap, then the PTS after it (B-frames around the wrap).
    PtsUnwrap mixed;
    CHECK(mixed.add(range - 100) == range - 100);
    CHECK(mixed.add(5) == range + 5);
    CHECK(mixed.add(range - 50) == range - 50);
    CHECK(mixed.add(10) == range + 10);
    // Small steps back (reordering, a restart near the start) are no wrap.
    PtsUnwrap small;
    CHECK(small.add(900000) == 900000);
    CHECK(small.add(0) == 0);
    // No wrap bits known: unchanged.
    PtsUnwrap none;
    none.bits = 64;
    CHECK(none.add(INT64_MAX - 1) == INT64_MAX - 1);
}

TEST_CASE("a video mapping step moves the queued audio up to 1 s, beyond it the queue starts again")
{
    std::int64_t const ms = 1000000;
    CHECK(mapShiftSamples(100 * ms) == 4800);
    CHECK(mapShiftSamples(1000 * ms) == 48000);
    CHECK(mapShiftSamples(-40000 * ms) == -1920000);
    CHECK(mapShiftSamples(1000 * ms + 1) == kClearQueue);
    // 1.4.6 on test-all-srt: the 33-bit wrap, 95 443 718 ms, inserted 18 GB of silence per channel.
    CHECK(mapShiftSamples(95443718 * ms) == kClearQueue);
}

TEST_CASE("audio aligner holds at most 1 s, whatever the lateness")
{
    std::int64_t const ms = 1000000;
    AudioAligner aligner;
    auto window = [&](std::int64_t lateNs) {
        std::int64_t moved = 0;
        for (int grain = 0; grain < aligner.window; ++grain)
        {
            moved += aligner.add(0, grain == aligner.window - 1 ? lateNs : INT64_MIN);
        }
        return moved;
    };
    CHECK(window(-100 * ms) == 0);
    REQUIRE(aligner.aligned);
    // Audio stamped 26.5 h late (its PTS wrapped before the video's): held 1 s, not 26.5 h.
    CHECK(window(95443718 * ms) == 0);
    CHECK(window(95443718 * ms) == -48000);
    CHECK(aligner.holdNs == aligner.maxHoldNs);
}

TEST_CASE("channel map applies gain and silence")
{
    std::vector<float> stereo(8);
    for (int i = 0; i < 4; ++i)
    {
        stereo[static_cast<std::size_t>(i * 2)] = 1.f;
        stereo[static_cast<std::size_t>(i * 2 + 1)] = 0.5f;
    }
    AudioOutput output = presetIngest("sequential", 2);
    output.routes[0][0].gainDb = -6.0;
    output.routes[1][0].mute = true;
    TrackView track;
    track.channels = 2;
    track.samples = stereo.data();
    track.frames = 4;
    std::vector<float> mixed(8, 1.f);
    applyMatrix({track}, output, 4, mixed.data());
    CHECK(mixed[0] == doctest::Approx(dbToLinear(-6.0)).epsilon(0.001));
    CHECK(mixed[1] == doctest::Approx(0.0));
    // A queue shorter than the grain: what it holds, then silence (no read past its end).
    TrackView shortQueue = track;
    shortQueue.frames = 3;
    std::vector<float> partial(8, 1.f);
    applyMatrix({shortQueue}, output, 4, partial.data());
    CHECK(partial[4] == doctest::Approx(dbToLinear(-6.0)).epsilon(0.001));
    CHECK(partial[6] == doctest::Approx(0.0));
    TrackView missing = track;
    missing.missing = true;
    std::vector<float> silent(4, 1.f);
    applyMatrix({missing}, output, 2, silent.data());
    CHECK(silent[0] == doctest::Approx(0.0));
    CHECK(silent[1] == doctest::Approx(0.0));

    auto const down = presetIngest("5.1-stereo-downmix", 2);
    CHECK(down.routes[0].size() == 3);
    auto const stereo16 = presetIngest("16ch-stereo", 16);
    CHECK(stereo16.routes[15][0].track == 7);
    CHECK(stereo16.routes[15][0].channel == 1);
    auto const s302 = presetIngest("302m-16", 16);
    CHECK(s302.routes[8][0].track == 1);
    CHECK(s302.routes[8][0].channel == 0);
    auto const egress = presetEgress("16ch-302m");
    CHECK(egress.size() == 2);
    CHECK(egress[1].channels.front() == 8);
    CHECK(defaultAudioBitrate("aac", "stereo") == 192000);
    CHECK(defaultAudioBitrate("aac", "5.1") == 384000);
}

TEST_CASE("egress audio is packed in the encoder's sample format")
{
    // Two frames of stereo: full scale and beyond, then half scale and silence.
    std::vector<float> const in = {1.5f, -1.5f, 0.5f, 0.f};
    std::vector<float> left(2), right(2);
    std::uint8_t* planar[2] = {reinterpret_cast<std::uint8_t*>(left.data()), reinterpret_cast<std::uint8_t*>(right.data())};
    packSamples(in.data(), 2, 2, SampleLayout{true, 4, true}, planar);
    CHECK(left == std::vector<float>{1.5f, 0.5f});
    CHECK(right == std::vector<float>{-1.5f, 0.f});
    // SMPTE 302M: interleaved 32-bit integers, clipped at full scale.
    std::vector<std::int32_t> s32(4);
    std::uint8_t* packed[1] = {reinterpret_cast<std::uint8_t*>(s32.data())};
    packSamples(in.data(), 2, 2, SampleLayout{false, 4, false}, packed);
    CHECK(s32 == std::vector<std::int32_t>{2147483647, -2147483647 - 1, 1073741824, 0});
    // MP2: interleaved 16-bit; nothing is written past the frame (the float copy overran it).
    std::vector<std::int16_t> s16(6, 7);
    packed[0] = reinterpret_cast<std::uint8_t*>(s16.data());
    packSamples(in.data(), 2, 2, SampleLayout{false, 2, false}, packed);
    CHECK(s16 == std::vector<std::int16_t>{32767, -32768, 16384, 0, 7, 7});
}

TEST_CASE("access control rejects the wrong streamid and rate limits")
{
    AccessPolicy policy;
    policy.exposure = "internet";
    policy.mode = "listener";
    policy.passphraseSet = true;
    policy.pbkeylen = 0;
    policy.acceptedStreamIds = {"news"};
    policy.peerAllow = {"10.1.0.0/16"};
    CHECK(effectiveKeyLength(policy) == 32);
    AccessInput input;
    input.peerIp = "10.1.2.3";
    input.streamId = "other";
    input.nowMs = 1000;
    auto const denied = evaluateAccess(policy, input, nullptr);
    CHECK_FALSE(denied.accept);
    CHECK(denied.reason == "streamid");
    input.streamId = "news";
    CHECK(evaluateAccess(policy, input, nullptr).accept);
    input.peerIp = "192.168.1.9";
    CHECK(evaluateAccess(policy, input, nullptr).reason == "peer_allow");
    AttemptLimiter limiter;
    input.peerIp = "10.1.2.3";
    for (int i = 0; i < 10; ++i)
    {
        limiter.record(input.peerIp, 1000 + i);
    }
    auto const limited = evaluateAccess(policy, input, &limiter);
    CHECK(limited.reason == "rate_limit");
    input.cryptoRejected = true;
    AccessPolicy open;
    auto const crypto = evaluateAccess(open, input, nullptr);
    CHECK(crypto.reason == "passphrase");
}

TEST_CASE("connect failures warn on the first one and on a new reason")
{
    ConnectFailures failures;
    CHECK(failures.fail("srt_connect_failed: Connection timeout", "2026-01-01T00:00:00.000Z"));
    CHECK_FALSE(failures.fail("srt_connect_failed: Connection timeout", "2026-01-01T00:00:10.000Z"));
    CHECK(failures.fail("srt_rejected: passphrase", "2026-01-01T00:00:20.000Z"));
    CHECK_FALSE(failures.fail("srt_rejected: passphrase", "2026-01-01T00:00:30.000Z"));
    CHECK(failures.run() == 4);
    CHECK(failures.last().total == 4);
    CHECK(failures.last().reason == "srt_rejected: passphrase");
    CHECK(failures.last().at == "2026-01-01T00:00:30.000Z");
    CHECK(failures.connected() == 4);
    CHECK(failures.connected() == 0);
    // After a connect the same reason warns again; the total and the last reason stay.
    CHECK(failures.fail("srt_rejected: passphrase", "2026-01-01T00:01:00.000Z"));
    CHECK(failures.last().total == 5);
    CHECK(failures.run() == 1);
}

TEST_CASE("peer URL of a listener, a caller and a rendezvous channel")
{
    SrtEndpointConfig srt;
    srt.mode = "listener";
    srt.localPort = 9001;
    srt.latencyMs = 120;
    CHECK(peerUrl(srt, "10.0.0.5", false) == "srt://10.0.0.5:9001?mode=caller&latency=120");
    srt.localAddress = "0.0.0.0";
    CHECK(peerUrl(srt, "10.0.0.5", false) == "srt://10.0.0.5:9001?mode=caller&latency=120");
    // A listener bound to one address is reached there.
    srt.localAddress = "127.0.0.1";
    CHECK(peerUrl(srt, "10.0.0.5", false) == "srt://127.0.0.1:9001?mode=caller&latency=120");
    srt.localAddress = "fd00::7";
    CHECK(peerUrl(srt, "10.0.0.5", false) == "srt://[fd00::7]:9001?mode=caller&latency=120");
    srt.localAddress.clear();
    // The first accepted stream id, with what would split the query percent-encoded.
    srt.acceptedStreamIds = {"#!::r=news 1,m=request&x", "other"};
    CHECK(peerUrl(srt, "10.0.0.5", false) == "srt://10.0.0.5:9001?mode=caller&latency=120&streamid=%23!::r=news%201,m=request%26x");
    srt.acceptedStreamIds = {"news"};
    srt.latencyMs = 0;
    CHECK(peerUrl(srt, "10.0.0.5", false) == "srt://10.0.0.5:9001?mode=caller&latency=200&streamid=news");

    SrtEndpointConfig caller;
    caller.mode = "caller";
    caller.remoteHost = "198.51.100.7";
    caller.remotePort = 6000;
    caller.latencyMs = 300;
    caller.streamId = "tx1";
    // The far end listens; the stream id is what the gateway sends, so the listener needs none.
    CHECK(peerUrl(caller, "10.0.0.5", false) == "srt://0.0.0.0:6000?mode=listener&latency=300");

    SrtEndpointConfig rendezvous;
    rendezvous.mode = "rendezvous";
    rendezvous.localPort = 9002;
    rendezvous.remoteHost = "198.51.100.7";
    rendezvous.remotePort = 9003;
    CHECK(peerUrl(rendezvous, "10.0.0.5", false) == "srt://10.0.0.5:9002?mode=rendezvous&latency=200");
    // No key for the far end's local port: FFmpeg 8.1 refuses unknown ones, VLC has no rendezvous.
    CHECK(peerUrl(rendezvous, "10.0.0.5", false).find("port=") == std::string::npos);
}

TEST_CASE("peer URL without a port is empty, without an announced address uses the host's")
{
    SrtEndpointConfig srt;
    srt.mode = "listener";
    CHECK(peerUrl(srt, "10.0.0.5", false).empty());
    srt.mode = "rendezvous";
    srt.remotePort = 9003;
    CHECK(peerUrl(srt, "10.0.0.5", false).empty());
    srt.mode = "caller";
    srt.localPort = 9001;
    srt.remotePort = 0;
    CHECK(peerUrl(srt, "10.0.0.5", true).empty());
    srt.mode = "listener";
    srt.localPort = 9001;
    CHECK(peerUrl(srt, "", false) == "srt://" + primaryIpv4() + ":9001?mode=caller&latency=200");
    CHECK(peerUrl(srt, "", false).rfind("srt://:", 0) != 0);
}

TEST_CASE("SRT_PEER_URL_HOST replaces the host of a listener and rendezvous peer URL only")
{
    SrtEndpointConfig srt;
    srt.mode = "listener";
    srt.localPort = 9001;
    srt.latencyMs = 120;
    CHECK(peerUrl(srt, "10.42.1.95", false, "srt-edge.example") == "srt://srt-edge.example:9001?mode=caller&latency=120");
    srt.localAddress = "10.42.1.95";
    CHECK(peerUrl(srt, "10.42.1.95", false, "203.0.113.7") == "srt://203.0.113.7:9001?mode=caller&latency=120");
    CHECK(peerUrl(srt, "10.42.1.95", false, "2001:db8::7") == "srt://[2001:db8::7]:9001?mode=caller&latency=120");
    srt.mode = "rendezvous";
    CHECK(peerUrl(srt, "10.42.1.95", false, "srt-edge.example") == "srt://srt-edge.example:9001?mode=rendezvous&latency=120");
    srt.mode = "caller";
    srt.remotePort = 6000;
    CHECK(peerUrl(srt, "10.42.1.95", false, "srt-edge.example") == "srt://0.0.0.0:6000?mode=listener&latency=120");

    CHECK(loadFromSources({}, "", {{"SRT_PEER_URL_HOST", "srt-edge.example"}}).config.peerUrlHost == "srt-edge.example");
    CHECK(loadFromSources({}, "", {}).config.peerUrlHost.empty());
    CHECK_THROWS_AS(loadFromSources({}, "", {{"SRT_PEER_URL_HOST", "edge/x?y"}}), ConfigError);
    CHECK_THROWS_AS(loadFromSources({}, "", {{"SRT_PEER_URL_HOST", "edge x"}}), ConfigError);
}

TEST_CASE("peer URL has the passphrase only when asked for it")
{
    SrtEndpointConfig srt;
    srt.mode = "listener";
    srt.localPort = 9001;
    srt.latencyMs = 120;
    srt.passphrase = "correct horse&battery";
    auto const plain = peerUrl(srt, "10.0.0.5", false);
    CHECK(plain == "srt://10.0.0.5:9001?mode=caller&latency=120");
    CHECK(plain.find("passphrase") == std::string::npos);
    CHECK(plain.find("horse") == std::string::npos);
    // AES-128 is libsrt's default: no pbkeylen.
    CHECK(peerUrl(srt, "10.0.0.5", true) == "srt://10.0.0.5:9001?mode=caller&latency=120&passphrase=correct%20horse%26battery");
    srt.exposure = "internet";
    CHECK(peerUrl(srt, "10.0.0.5", true) == "srt://10.0.0.5:9001?mode=caller&latency=120&passphrase=correct%20horse%26battery&pbkeylen=32");
    srt.exposure = "internal";
    srt.pbkeylen = 24;
    CHECK(peerUrl(srt, "10.0.0.5", true).find("&pbkeylen=24") != std::string::npos);
    srt.mode = "caller";
    srt.remotePort = 6000;
    CHECK(peerUrl(srt, "10.0.0.5", false) == "srt://0.0.0.0:6000?mode=listener&latency=120");
    CHECK(peerUrl(srt, "10.0.0.5", true) == "srt://0.0.0.0:6000?mode=listener&latency=120&passphrase=correct%20horse%26battery&pbkeylen=24");
    // No passphrase: nothing to reveal.
    srt.passphrase.clear();
    CHECK(peerUrl(srt, "10.0.0.5", true) == peerUrl(srt, "10.0.0.5", false));
}

TEST_CASE("v210 stride and slate are sized for the raster")
{
    CHECK(v210Stride(1920) == 5120);
    CHECK(v210Size(1920, 1080) == 5120U * 1080U);
    // Rows padded to 48 pixels (128 bytes), as MXL lays them out.
    CHECK(v210Stride(1280) == 3456);
    CHECK(v210Stride(720) == 1920);
    CHECK(v210Stride(3840) == 10240);
    auto const slate = renderSlate(320, 180, "CAM 1", true);
    CHECK(slate.size() == v210Size(320, 180));
    bool ink = false;
    for (auto byte : slate)
    {
        if (byte != 0)
        {
            ink = true;
            break;
        }
    }
    CHECK(ink);
}

namespace
{
// The CUDA kernels nv12ToV210 and v210ToNv12 (v210_cuda.cu), one 6-pixel group at a time, on
// planar chroma: the reference for the CPU conversions.
int refClamp(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

void refChromaRows(int y, int chromaHeight, bool interlaced, int* near, int* far)
{
    if (interlaced)
    {
        int const field = y & 1;
        int const fieldRow = y >> 1;
        int const fieldChroma = (chromaHeight + 1 - field) / 2;
        int const c = fieldRow >> 1;
        int const other = (fieldRow & 1) ? c + 1 : c - 1;
        *near = std::min(refClamp(c, 0, fieldChroma - 1) * 2 + field, chromaHeight - 1);
        *far = std::min(refClamp(other, 0, fieldChroma - 1) * 2 + field, chromaHeight - 1);
        return;
    }
    int const c = y >> 1;
    *near = c;
    *far = refClamp((y & 1) ? c + 1 : c - 1, 0, chromaHeight - 1);
}

std::uint8_t refTo8(std::uint32_t v)
{
    std::uint32_t const r = (v + 2) >> 2;
    return static_cast<std::uint8_t>(r > 255 ? 255 : r);
}

std::vector<std::uint8_t> refToV210(std::vector<std::uint8_t> const& y, std::vector<std::uint8_t> const& cb, std::vector<std::uint8_t> const& cr, int width,
    int height, bool interlaced)
{
    int const cw = (width + 1) / 2;
    std::vector<std::uint8_t> out(v210Size(width, height));
    for (int row = 0; row < height; ++row)
    {
        int near = 0;
        int far = 0;
        refChromaRows(row, (height + 1) / 2, interlaced, &near, &far);
        for (int group = 0; group < (width + 5) / 6; ++group)
        {
            std::uint32_t ys[6];
            std::uint32_t bs[3];
            std::uint32_t rs[3];
            for (int i = 0; i < 6; ++i)
            {
                ys[i] = static_cast<std::uint32_t>(y[static_cast<std::size_t>(row * width + refClamp(group * 6 + i, 0, width - 1))]) << 2;
            }
            for (int i = 0; i < 3; ++i)
            {
                int const cx = refClamp(group * 3 + i, 0, cw - 1);
                bs[i] = ((3U * cb[static_cast<std::size_t>(near * cw + cx)] + cb[static_cast<std::size_t>(far * cw + cx)] + 2U) >> 2) << 2;
                rs[i] = ((3U * cr[static_cast<std::size_t>(near * cw + cx)] + cr[static_cast<std::size_t>(far * cw + cx)] + 2U) >> 2) << 2;
            }
            std::uint32_t const w[4] = {bs[0] | (ys[0] << 10) | (rs[0] << 20), ys[1] | (bs[1] << 10) | (ys[2] << 20), rs[1] | (ys[3] << 10) | (bs[2] << 20),
                ys[4] | (rs[2] << 10) | (ys[5] << 20)};
            std::memcpy(out.data() + v210Stride(width) * static_cast<std::size_t>(row) + static_cast<std::size_t>(group) * 16U, w, sizeof(w));
        }
    }
    return out;
}

void refToYuv420(std::vector<std::uint8_t> const& src, int width, int height, bool interlaced, std::vector<std::uint8_t>& y, std::vector<std::uint8_t>& cb,
    std::vector<std::uint8_t>& cr)
{
    int const cw = (width + 1) / 2;
    int const ch = (height + 1) / 2;
    y.assign(static_cast<std::size_t>(width * height), 0);
    cb.assign(static_cast<std::size_t>(cw * ch), 0);
    cr.assign(cb.size(), 0);
    auto word = [&](int row, int group, int k) {
        std::uint32_t w = 0;
        std::memcpy(&w, src.data() + v210Stride(width) * static_cast<std::size_t>(row) + static_cast<std::size_t>(group) * 16U + static_cast<std::size_t>(k) * 4U, 4);
        return w;
    };
    for (int chromaRow = 0; chromaRow < ch; ++chromaRow)
    {
        for (int group = 0; group < (width + 5) / 6; ++group)
        {
            int rowA = 2 * chromaRow;
            int rowB = rowA + 1;
            if (interlaced)
            {
                int const field = chromaRow & 1;
                int const fieldRow = (chromaRow >> 1) * 2;
                rowA = (fieldRow * 2) + field;
                rowB = rowA + 2;
            }
            rowA = refClamp(rowA, 0, height - 1);
            rowB = refClamp(rowB, 0, height - 1);
            std::uint32_t const cbA[3] = {word(rowA, group, 0) & 0x3ff, (word(rowA, group, 1) >> 10) & 0x3ff, (word(rowA, group, 2) >> 20) & 0x3ff};
            std::uint32_t const crA[3] = {(word(rowA, group, 0) >> 20) & 0x3ff, word(rowA, group, 2) & 0x3ff, (word(rowA, group, 3) >> 10) & 0x3ff};
            std::uint32_t const cbB[3] = {word(rowB, group, 0) & 0x3ff, (word(rowB, group, 1) >> 10) & 0x3ff, (word(rowB, group, 2) >> 20) & 0x3ff};
            std::uint32_t const crB[3] = {(word(rowB, group, 0) >> 20) & 0x3ff, word(rowB, group, 2) & 0x3ff, (word(rowB, group, 3) >> 10) & 0x3ff};
            for (int i = 0; i < 3; ++i)
            {
                int const cx = group * 3 + i;
                if (2 * cx < width)
                {
                    cb[static_cast<std::size_t>(chromaRow * cw + cx)] = refTo8((cbA[i] + cbB[i] + 1) >> 1);
                    cr[static_cast<std::size_t>(chromaRow * cw + cx)] = refTo8((crA[i] + crB[i] + 1) >> 1);
                }
            }
            for (int row = 2 * chromaRow; row < 2 * chromaRow + 2 && row < height; ++row)
            {
                std::uint32_t const ys[6] = {(word(row, group, 0) >> 10) & 0x3ff, word(row, group, 1) & 0x3ff, (word(row, group, 1) >> 20) & 0x3ff,
                    (word(row, group, 2) >> 10) & 0x3ff, word(row, group, 3) & 0x3ff, (word(row, group, 3) >> 20) & 0x3ff};
                for (int i = 0; i < 6 && group * 6 + i < width; ++i)
                {
                    y[static_cast<std::size_t>(row * width + group * 6 + i)] = refTo8(ys[i]);
                }
            }
        }
    }
}
} // namespace

TEST_CASE("v210 to and from 4:2:0 as the CUDA kernels do")
{
    std::uint32_t seed = 12345;
    auto next = [&seed]() {
        seed = seed * 1664525U + 1013904223U;
        return seed >> 24;
    };
    struct Raster
    {
        int width;
        int height;
        bool interlaced;
    };
    std::vector<Raster> const rasters = {Raster{1920, 1080, false}, Raster{1920, 1080, true}, Raster{1280, 720, false}, Raster{718, 9, false},
        Raster{718, 9, true}, Raster{8, 5, true}, Raster{6, 2, false}, Raster{14, 4, false}};
    for (bool const simd : {true, false})
    {
        setV210Simd(simd);
        for (Raster const& r : rasters)
        {
            CAPTURE(simd);
            CAPTURE(r.width);
            CAPTURE(r.height);
            CAPTURE(r.interlaced);
            int const cw = (r.width + 1) / 2;
            int const ch = (r.height + 1) / 2;
            std::vector<std::uint8_t> y(static_cast<std::size_t>(r.width * r.height));
            std::vector<std::uint8_t> cb(static_cast<std::size_t>(cw * ch));
            std::vector<std::uint8_t> cr(cb.size());
            for (auto* plane : {&y, &cb, &cr})
            {
                for (auto& v : *plane)
                {
                    v = static_cast<std::uint8_t>(next());
                }
            }
            std::vector<std::uint8_t> packed(v210Size(r.width, r.height));
            yuv420ToV210(y.data(), r.width, cb.data(), cr.data(), cw, r.width, r.height, r.interlaced, packed.data(), v210Stride(r.width));
            CHECK(packed == refToV210(y, cb, cr, r.width, r.height, r.interlaced));

            // Back, from a v210 picture with every 10-bit code (not only multiples of 4).
            for (auto& v : packed)
            {
                v = static_cast<std::uint8_t>(next());
            }
            for (std::size_t i = 3; i < packed.size(); i += 4)
            {
                packed[i] &= 0x3f; // bits 30 and 31 are unused
            }
            std::vector<std::uint8_t> y8(y.size());
            std::vector<std::uint8_t> cb8(cb.size());
            std::vector<std::uint8_t> cr8(cb.size());
            v210ToYuv420(packed.data(), v210Stride(r.width), r.width, r.height, r.interlaced, y8.data(), r.width, cb8.data(), cr8.data(), cw);
            std::vector<std::uint8_t> refY;
            std::vector<std::uint8_t> refCb;
            std::vector<std::uint8_t> refCr;
            refToYuv420(packed, r.width, r.height, r.interlaced, refY, refCb, refCr);
            CHECK(y8 == refY);
            CHECK(cb8 == refCb);
            CHECK(cr8 == refCr);
        }
    }
    setV210Simd(true);
}

TEST_CASE("metrics render the channel set")
{
    ProcessMetrics metrics;
    ChannelMetrics channel;
    channel.id = "in1";
    channel.state = stateCode("running");
    channel.videoFrames = 10;
    channel.repeats = 2;
    channel.flowReopensRecreated = 3;
    channel.flowReopensStalled = 1;
    channel.avResyncsAudio = 2;
    channel.avResyncJumpAudioMs = -310;
    channel.repeatedFrames = 7;
    channel.slateFrames = 2;
    channel.decoder = "h264-cpu";
    channel.targetFormat = "1080p50";
    channel.encodeLatencyCount = 4;
    channel.encodeLatencySum = 0.04;
    channel.encodeLatencyBuckets = {1, 3, 0, 0, 0, 0, 0, 0};
    channel.codecDelayMs = 12.5;
    channel.connectFailures = 5;
    metrics.channels.push_back(channel);
    auto const text = renderMetrics(metrics);
    CHECK(text.find("mxl_srt_gateway_channel_state{channel=\"in1\"} 4") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_framesync_repeats_total{channel=\"in1\"} 2") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_codec_info{channel=\"in1\"") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_mxl_flow_reopens_total{channel=\"in1\",reason=\"recreated\"} 3") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_mxl_flow_reopens_total{channel=\"in1\",reason=\"stalled\"} 1") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_codec_delay_ms{channel=\"in1\"} 12.5") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_av_resyncs_total{channel=\"in1\",essence=\"audio\"} 2") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_av_resyncs_total{channel=\"in1\",essence=\"video\"} 0") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_av_resync_jump_ms{channel=\"in1\",essence=\"audio\"} -310") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_egress_repeated_frames_total{channel=\"in1\"} 7") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_egress_slate_frames_total{channel=\"in1\"} 2") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_egress_audio_silent_grains_total{channel=\"in1\"} 0") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_srt_connect_failures_total{channel=\"in1\"} 5") != std::string::npos);
    // No GPU gauges: reading them ran nvidia-smi (1.4.2).
    CHECK(text.find("nvdec_sessions") == std::string::npos);
    CHECK(text.find("nvenc_sessions") == std::string::npos);
    CHECK(text.find("gpu_memory_bytes") == std::string::npos);
    CHECK(stateCode("no_signal") == 3);
}

TEST_CASE("the channel status names the video codec's hardware")
{
    CHECK(videoCodecHw("h264_cuvid", "") == "nvdec");
    CHECK(videoCodecHw("h264-cpu", "") == "none");
    CHECK(videoCodecHw("", "hevc_nvenc") == "nvenc");
    CHECK(videoCodecHw("", "libx264") == "none");
    CHECK(videoCodecHw("", "").empty());
}

TEST_CASE("A/V delay plan: video in whole frames rounded up, the excess to the audio")
{
    auto plan = planAvDelay(30, 0, 50, 1);
    CHECK(plan.videoFrames == 2);
    CHECK(plan.videoMs == doctest::Approx(40));
    CHECK(plan.audioSamples == 480);
    CHECK(plan.audioMs == doctest::Approx(10));
    plan = planAvDelay(0, 0, 50, 1);
    CHECK(plan.videoFrames == 0);
    CHECK(plan.audioSamples == 0);
    plan = planAvDelay(40, 40, 25, 1);
    CHECK(plan.videoFrames == 1);
    CHECK(plan.audioSamples == 1920);
    plan = planAvDelay(0, 80, 50, 1);
    CHECK(plan.videoFrames == 0);
    CHECK(plan.audioSamples == 3840);
    // 59.94: a frame is 16.683 ms; 20 ms is two frames (33.367 ms), the audio 13.367 ms later.
    plan = planAvDelay(20, 0, 60000, 1001);
    CHECK(plan.videoFrames == 2);
    CHECK(plan.audioSamples == 642);
    // The A/V difference stays exact to the sample.
    plan = planAvDelay(1000, 1000, 30000, 1001);
    CHECK(plan.videoFrames == 30);
    CHECK(plan.audioSamples - std::llround(plan.videoMs * 48.0) == 0);
}

TEST_CASE("channel av: round trip, validation, not in the restart signature")
{
    auto channel = defaultIngest("in1", 9000);
    auto const before = channelSignature(channel);
    auto const changed = channelFromJson(R"({"av":{"video_delay_ms":40,"audio_delay_ms":12.5}})", &channel);
    CHECK(changed.avVideoDelayMs == 40);
    CHECK(changed.avAudioDelayMs == 12.5);
    CHECK(channelSignature(changed) == before);
    CHECK(channelToJson(changed, false) != channelToJson(channel, false));
    auto const again = channelFromJson(channelToJson(changed, true), nullptr);
    CHECK(again.avVideoDelayMs == 40);
    CHECK(again.avAudioDelayMs == 12.5);
    // A body without av keeps the delays.
    auto const kept = channelFromJson(R"({"sync_latency_ms":200})", &changed);
    CHECK(kept.avAudioDelayMs == 12.5);
    CHECK(channelSignature(kept) != before);

    Config config;
    config.mxlOutputDomainDir = "/tmp/x";
    auto bad = channel;
    bad.avVideoDelayMs = 1001;
    config.channels = {bad};
    std::string message;
    try
    {
        validateConfig(config);
    }
    catch (ConfigError const& ex)
    {
        message = ex.what();
    }
    CHECK_MESSAGE(message.find("av video_delay_ms and audio_delay_ms must be 0-1000") != std::string::npos, message);
}

TEST_CASE("metrics: av_delay_ms per channel and essence")
{
    ProcessMetrics metrics;
    ChannelMetrics item;
    item.id = "cam1";
    item.hasAv = true;
    item.avVideoDelayMs = 40;
    item.avAudioDelayMs = 10;
    metrics.channels.push_back(item);
    auto const text = renderMetrics(metrics);
    CHECK(text.find("mxl_srt_gateway_av_delay_ms{channel=\"cam1\",essence=\"video\"} 40\n") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_av_delay_ms{channel=\"cam1\",essence=\"audio\"} 10\n") != std::string::npos);
}

TEST_CASE("metrics: the GPU copy of an ingest's video flow")
{
    ProcessMetrics metrics;
    ChannelMetrics item;
    item.id = "cam1";
    item.hasGpuFlow = true;
    item.gpuFlowActive = 1;
    item.gpuFlowGrains = 500;
    item.gpuFlowHostWritten = 20;
    item.gpuFlowHostSkipped = 480;
    item.gpuFlowSlots = 16;
    item.gpuFlowConvertMs = 0.05;
    metrics.channels.push_back(item);
    ChannelMetrics egress;
    egress.id = "out1";
    metrics.channels.push_back(egress);
    auto const text = renderMetrics(metrics);
    CHECK(text.find("mxl_srt_gateway_gpu_flow_active{channel=\"cam1\"} 1\n") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_gpu_flow_grains_total{channel=\"cam1\"} 500\n") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_gpu_flow_host_grains_total{channel=\"cam1\",written=\"true\"} 20\n") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_gpu_flow_host_grains_total{channel=\"cam1\",written=\"false\"} 480\n") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_gpu_flow_slots{channel=\"cam1\"} 16\n") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_gpu_flow_ms{channel=\"cam1\",step=\"convert\"} 0.05\n") != std::string::npos);
    CHECK(text.find("gpu_flow_active{channel=\"out1\"}") == std::string::npos);
}

TEST_CASE("caller queue: a caller that falls behind is dropped, the queue never waits")
{
    CHECK(callerBehindMs(120) == 1000);
    CHECK(callerBehindMs(800) == 1600);
    CallerQueue queue(1000, 4 * 1316);
    std::vector<std::uint8_t> const chunk(1316, 0x47);
    CHECK(queue.push(chunk.data(), chunk.size(), 0));
    CHECK(queue.push(chunk.data(), chunk.size(), 500));
    CHECK(queue.bytes() == 2 * 1316);
    CHECK(queue.ageMs(700) == 700);
    std::vector<std::uint8_t> out;
    CHECK(queue.pop(out));
    CHECK(out.size() == 1316);
    // The head is now the chunk of 500 ms: 1500 ms is still within the limit, 1501 is not.
    CHECK(queue.push(chunk.data(), chunk.size(), 1500));
    CHECK_FALSE(queue.push(chunk.data(), chunk.size(), 1501));
    // The byte cap.
    CallerQueue small(1000, 2 * 1316);
    CHECK(small.push(chunk.data(), chunk.size(), 0));
    CHECK(small.push(chunk.data(), chunk.size(), 0));
    CHECK_FALSE(small.push(chunk.data(), chunk.size(), 0));
    small.clear();
    CHECK(small.empty());
    CHECK(small.ageMs(5000) == 0);
}

TEST_CASE("srt.max_callers: 1-64, above 1 only for an egress listener, kept by a PUT without it")
{
    auto const egress = [](std::string const& srt) {
        return std::string("[{\"id\":\"out\",\"direction\":\"egress\",\"srt\":") + srt + "}]";
    };
    auto const many = loadFromSources({}, egress("{\"mode\":\"listener\",\"local_port\":9001,\"max_callers\":8}"), {});
    CHECK(many.config.channels.at(0).srt.maxCallers == 8);
    CHECK(loadFromSources({}, egress("{\"mode\":\"listener\",\"local_port\":9001}"), {}).config.channels.at(0).srt.maxCallers == 1);
    CHECK_THROWS_AS(loadFromSources({}, egress("{\"mode\":\"listener\",\"local_port\":9001,\"max_callers\":0}"), {}), ConfigError);
    CHECK_THROWS_AS(loadFromSources({}, egress("{\"mode\":\"listener\",\"local_port\":9001,\"max_callers\":65}"), {}), ConfigError);
    CHECK_THROWS_AS(loadFromSources({}, egress("{\"mode\":\"caller\",\"remote_host\":\"a\",\"remote_port\":1,\"max_callers\":2}"), {}), ConfigError);
    CHECK_THROWS_AS(loadFromSources({}, "[{\"id\":\"in\",\"direction\":\"ingest\",\"srt\":{\"mode\":\"listener\",\"local_port\":9002,\"max_callers\":2}}]", {}),
        ConfigError);
    // The export carries it; a PUT without it keeps it (the stack always sends it).
    auto const json = channelToJson(many.config.channels.at(0), false);
    CHECK(json.find("\"max_callers\":8") != std::string::npos);
    auto const kept = channelFromJson("{\"srt\":{\"latency_ms\":300}}", &many.config.channels.at(0));
    CHECK(kept.srt.maxCallers == 8);
    CHECK(channelFromJson("{\"srt\":{\"max_callers\":1}}", &many.config.channels.at(0)).srt.maxCallers == 1);
}

TEST_CASE("metrics: an egress listener's callers")
{
    ProcessMetrics metrics;
    ChannelMetrics item;
    item.id = "out";
    item.hasCallers = true;
    item.maxCallers = 4;
    SrtCallerStatus a;
    a.peer = "10.0.0.1:5000";
    a.rttMs = 12.5;
    a.pktLoss = 3;
    a.bitrateBps = 8000000;
    SrtCallerStatus b;
    b.peer = "10.0.0.2:5001";
    item.callers = {a, b};
    item.callerCounters.accepted = 5;
    item.callerCounters.rejectedFull = 1;
    item.callerCounters.droppedBehind = 2;
    item.callerCounters.droppedLost = 1;
    metrics.channels.push_back(item);
    ChannelMetrics ingest;
    ingest.id = "cam1";
    metrics.channels.push_back(ingest);
    auto const text = renderMetrics(metrics);
    CHECK(text.find("mxl_srt_gateway_srt_callers{channel=\"out\"} 2\n") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_srt_max_callers{channel=\"out\"} 4\n") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_srt_callers_rejected_full_total{channel=\"out\"} 1\n") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_srt_callers_dropped_total{channel=\"out\",reason=\"behind\"} 2\n") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_srt_caller_rtt_ms{channel=\"out\",caller=\"10.0.0.1:5000\"} 12.5\n") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_srt_caller_pkt_loss_total{channel=\"out\",caller=\"10.0.0.1:5000\"} 3\n") != std::string::npos);
    CHECK(text.find("mxl_srt_gateway_srt_caller_bitrate_bps{channel=\"out\",caller=\"10.0.0.2:5001\"} 0\n") != std::string::npos);
    CHECK(text.find("srt_callers{channel=\"cam1\"}") == std::string::npos);
}

namespace
{
// The gateway's own export of a store with one ingest channel like the stack's (`srt-1`: 16 audio routes,
// egress audio tracks, a backup endpoint, av) and a passphrase that the export does not carry.
ConfigStore importStore()
{
    auto loaded = loadFromSources({{"LOG_LEVEL", "info"}, {"HOST_ID", "livemixer-dev"}, {"SRT_PEER_URL_HOST", "srt.example.net"}},
        "[{\"direction\":\"ingest\",\"enabled\":true,\"id\":\"srt-1\",\"label\":\"srt-1\","
        "\"srt\":{\"latency_ms\":120,\"local_port\":9000,\"mode\":\"listener\",\"passphrase\":\"correct horse battery\"},"
        "\"backup\":{\"enabled\":false,\"endpoint\":{\"mode\":\"listener\",\"passphrase\":\"backup horse battery\"}},"
        "\"av\":{\"video_delay_ms\":0,\"audio_delay_ms\":0},"
        "\"target\":{\"height\":1080,\"rate\":\"50\",\"scan\":\"progressive\",\"width\":1920}}]",
        {{"WEB_PORT", "18012"}, {"SRT_PORT_RANGE", "9000-9099"}, {"NMOS_HOST_ADDRESS", "10.1.2.3"}});
    return ConfigStore(std::move(loaded));
}

std::string channelsOf(ConfigStore const& store)
{
    std::string out;
    for (auto const& channel : store.config().channels)
    {
        out += channelToJson(channel, true) + "\n";
    }
    return out;
}

} // namespace

TEST_CASE("PUT of a channel and of the settings: the same document twice is a no-op")
{
    auto store = importStore();
    auto const before = channelsOf(store);
    auto const document = channelToJson(store.config().channels[0], false);
    store.upsertChannel(document);
    store.upsertChannel(document);
    CHECK(channelsOf(store) == before);
    CHECK(store.config().channels[0].srt.passphrase == "correct horse battery");
    store.replaceGlobals({{"HOST_ID", "livemixer-dev"}, {"LOG_LEVEL", "info"}});
    CHECK(channelsOf(store) == before);
    CHECK_FALSE(store.snapshot().restartRequired);
}

TEST_CASE("null in a channel document: passphrase null keeps it, a null sub-object does not crash, other nulls keep their meaning")
{
    auto store = importStore();
    store.upsertChannel("{\"id\":\"srt-1\",\"srt\":{\"accepted_streamids\":[\"a\",\"b\"],\"peer_allow\":[\"10.0.0.0/8\"]}}");
    auto const before = channelsOf(store);
    store.upsertChannel("{\"id\":\"srt-1\",\"srt\":{\"passphrase\":null},\"backup\":{\"endpoint\":{\"passphrase\":null}}}");
    CHECK(channelsOf(store) == before);
    auto channel = store.config().channels[0];
    CHECK(channel.srt.passphrase == "correct horse battery");
    CHECK(channel.backup.endpoint.passphrase == "backup horse battery");
    // A null sub-object reads as an empty one: nothing changes, nothing crashes.
    store.upsertChannel("{\"id\":\"srt-1\",\"srt\":null,\"backup\":{\"endpoint\":null},\"program\":null,\"target\":null,\"egress\":null}");
    CHECK(channelsOf(store) == before);
    store.upsertChannel("{\"id\":\"srt-1\",\"backup\":null}");
    CHECK(channelsOf(store) == before);
    // Other nulls clear as before 1.5.1-lm.3 (only the passphrase is kept).
    store.upsertChannel("{\"id\":\"srt-1\",\"srt\":{\"accepted_streamids\":null,\"peer_allow\":null}}");
    channel = store.config().channels[0];
    CHECK(channel.srt.acceptedStreamIds.empty());
    CHECK(channel.srt.peerAllow.empty());
    CHECK(channel.srt.passphrase == "correct horse battery");
    // "audio_outputs": null clears the outputs, which an ingest needs: rejected, as before.
    CHECK_THROWS_AS(store.upsertChannel("{\"id\":\"srt-1\",\"audio_outputs\":null}"), ConfigError);
    CHECK(store.config().channels[0].audioOutputs.size() == 1);
    // An empty passphrase clears it.
    store.upsertChannel("{\"id\":\"srt-1\",\"srt\":{\"passphrase\":\"\"}}");
    CHECK(store.config().channels[0].srt.passphrase.empty());
    CHECK(json::has(json::parse("{\"a\":null}", nullptr), "a"));
    CHECK_FALSE(json::field(json::parse("{\"a\":null}", nullptr), "a"));
}

TEST_CASE("PUT /config: null puts a setting back to its default (or the environment's), with its other name")
{
    ConfigStore store(loadFromSources({{"DECODER", "nvdec"}, {"NMOS_PORT", "19010"}, {"NMOS_HOST_ADDRESS", "10.9.9.9"}, {"MXL_HISTORY_DURATION_MS", "2000"}},
        "[]", {{"WEB_PORT", "8300"}}));
    CHECK(store.config().decoder == "nvdec");
    store.replaceGlobals({}, {"DECODER"});
    CHECK(store.config().decoder == "auto");
    CHECK(store.snapshot().origin.at("DECODER") == ValueOrigin::Default);
    CHECK(store.snapshot().restartRequired);
    store.replaceGlobals({{"ENCODER", "cpu"}}, {"NMOS_PORT", "SRTGW_PUBLIC_IP", "SRTGW_HISTORY_DURATION_NS"});
    auto const config = store.config();
    CHECK(config.encoder == "cpu");
    CHECK(config.nmosPort == 3272);
    CHECK(config.hostAddress != "10.9.9.9");
    CHECK(config.historyDurationNs == 1000000000LL);
    // The environment's value stays: no change, no restart.
    ConfigStore pinned(loadFromSources({}, "[]", {{"WEB_PORT", "8300"}}));
    pinned.replaceGlobals({}, {"WEB_PORT"});
    CHECK(pinned.config().webPort == 8300);
    CHECK_FALSE(pinned.snapshot().restartRequired);
    pinned.replaceGlobals({{"WEB_PORT", "9999"}});
    CHECK(pinned.config().webPort == 8300);
    CHECK_FALSE(pinned.snapshot().restartRequired);

    // In an import, a null setting is the default too.
    ConfigStore imported(loadFromSources({{"DECODER", "nvdec"}}, "[]", {}));
    imported.importJson("{\"DECODER\":null,\"ENCODER\":\"cpu\",\"channels\":[]}");
    CHECK(imported.config().decoder == "auto");
    CHECK(imported.config().encoder == "cpu");
}

TEST_CASE("LOG_LEVEL is stored as the gateway takes it: lower case, the environment first")
{
    ConfigStore store(loadFromSources({}, "[]", {}));
    store.replaceGlobals({{"LOG_LEVEL", "DEBUG"}});
    CHECK(store.config().logLevel == "debug");
    store.importEnv("LOG_LEVEL=WARN\nDECODER=auto\n");
    CHECK(store.config().logLevel == "warn");
    store.importJson("{\"LOG_LEVEL\":\"Info\",\"channels\":[]}");
    CHECK(store.config().logLevel == "info");
    ConfigStore pinned(loadFromSources({}, "[]", {{"LOG_LEVEL", "error"}}));
    pinned.replaceGlobals({{"LOG_LEVEL", "debug"}});
    CHECK(pinned.config().logLevel == "error");
    pinned.importEnv("LOG_LEVEL=DEBUG\n");
    CHECK(pinned.config().logLevel == "error");
}

TEST_CASE("a reset re-derives the settings derived from it and leaves the config file")
{
    auto const path = std::filesystem::temp_directory_path() / "srtgw-reset-test.json";
    std::filesystem::remove(path);
    auto loaded = loadFromSources({{"NMOS_REGISTRY_ADDRESS", "10.0.0.5"}, {"NMOS_REGISTRY_PORT", "4000"}, {"HOST_ID", "studio-a"},
                                      {"MXL_DOMAIN_SCAN_PATH", "/mnt/mxl"}, {"DECODER", "cpu"}},
        "[]", {{"WEB_PORT", "8300"}});
    loaded.config.configFile = path.string();
    ConfigStore store(std::move(loaded));
    auto config = store.config();
    CHECK(config.nmosQueryAddress == "10.0.0.5");
    CHECK(config.nmosQueryPort == 4001);
    CHECK(config.nmosSeed == "studio-a-srtgw");
    auto const studioDomain = config.mxlOutputDomainId;
    CHECK(config.mxlOutputDomainDir == "/mnt/mxl/srtgw-" + studioDomain.substr(0, 8));
    auto const exportBefore = configToJson(store.snapshot(), false);

    store.replaceGlobals({}, {"NMOS_REGISTRY_ADDRESS", "NMOS_REGISTRY_PORT", "HOST_ID", "MXL_DOMAIN_SCAN_PATH"});
    config = store.config();
    CHECK(config.nmosRegistryAddress.empty());
    CHECK(config.nmosQueryAddress.empty());
    CHECK(config.nmosQueryPort == 3211);
    CHECK(config.hostId != "studio-a");
    CHECK(config.nmosSeed == config.hostId + "-srtgw");
    CHECK(config.mxlOutputDomainId != studioDomain);
    CHECK(config.mxlDomainScanPath == "/Volumes/mxl");
    CHECK(config.mxlOutputDomainDir.rfind("/Volumes/mxl/srtgw-", 0) == 0);
    CHECK(config.decoder == "cpu");
    CHECK(store.snapshot().origin.at("NMOS_QUERY_ADDRESS") == ValueOrigin::Default);

    // The file holds only what was set: DECODER (and the channels), not the reset keys, the defaults,
    // the derived values or the environment's WEB_PORT.
    std::map<std::string, std::string> fileValues;
    std::string channelsJson;
    readConfigFile(path.string(), &fileValues, &channelsJson);
    CHECK(fileValues == std::map<std::string, std::string>{{"DECODER", "cpu"}});
    CHECK(channelsJson == "[]");
    // ... and a start from that file gives the same configuration.
    auto restarted = loadFromSources(fileValues, channelsJson, {{"WEB_PORT", "8300"}});
    restarted.config.configFile = path.string();
    restarted.restartRequired = store.snapshot().restartRequired;
    CHECK(configToJson(restarted, false) == configToJson(store.snapshot(), false));

    // A setting that is set stays in the file; the export still lists every effective value.
    store.replaceGlobals({{"NMOS_REGISTRY_ADDRESS", "10.0.0.6"}});
    fileValues.clear();
    readConfigFile(path.string(), &fileValues, &channelsJson);
    CHECK(fileValues == std::map<std::string, std::string>{{"DECODER", "cpu"}, {"NMOS_REGISTRY_ADDRESS", "10.0.0.6"}});
    CHECK(store.config().nmosQueryAddress == "10.0.0.6");
    std::string error;
    auto const exported = json::parse(configToJson(store.snapshot(), false), &error);
    for (auto const& key : globalKeys())
    {
        CHECK_MESSAGE(json::has(exported, key), key);
    }
    CHECK(json::has(json::parse(exportBefore, &error), "NMOS_QUERY_ADDRESS"));
    // Since 1.5.1-lm.5 an import of that full document takes only the owned settings, also with a
    // config file: the file's other settings stay as they are, none is added.
    auto const warnings = store.importJson(configToJson(store.snapshot(), false));
    CHECK_FALSE(warnings.empty());
    fileValues.clear();
    readConfigFile(path.string(), &fileValues, &channelsJson);
    CHECK(fileValues == std::map<std::string, std::string>{{"DECODER", "cpu"}, {"NMOS_REGISTRY_ADDRESS", "10.0.0.6"}});
    // The environment's value stays out of the file (it wins anyway).
    CHECK(fileValues.count("WEB_PORT") == 0);
    std::filesystem::remove(path);
}

TEST_CASE("a null id or srt is no id or srt")
{
    // A new egress with "srt": null is a caller like one without srt.
    auto const egress = channelFromJson("{\"id\":\"out\",\"direction\":\"egress\",\"srt\":null}", nullptr);
    CHECK(egress.srt.mode == "caller");
    CHECK(egress.srt.localPort == 0);
    CHECK(channelToJson(egress, true) == channelToJson(channelFromJson("{\"id\":\"out\",\"direction\":\"egress\"}", nullptr), true));
    // PUT /channels/:id with "id": null (or none) updates that channel, it does not make a new one.
    std::string error;
    CHECK(json::fieldString(json::parse(channelDocumentFor("{\"id\":null,\"label\":\"x\"}", "srt-1"), &error), "id") == "srt-1");
    CHECK(json::fieldString(json::parse(channelDocumentFor("{\"label\":\"x\"}", "srt-1"), &error), "id") == "srt-1");
    CHECK(json::fieldString(json::parse(channelDocumentFor("{\"id\":\"other\"}", "srt-1"), &error), "id") == "other");
    CHECK(channelDocumentFor("not json", "srt-1") == "not json");
    auto store = importStore();
    store.upsertChannel(channelDocumentFor("{\"id\":null,\"label\":\"camera\"}", "srt-1"));
    REQUIRE(store.config().channels.size() == 1);
    CHECK(store.config().channels[0].label == "camera");
}

// ---- 1.5.1-lm.5: the settings the gateway owns (settings.json), its channel state, export and import ----

namespace
{
// A fresh STATE_DIR.
std::filesystem::path freshStateDir(std::string const& name)
{
    static int counter = 0;
    auto const dir = std::filesystem::temp_directory_path() / ("srtgw-" + name + "-" + std::to_string(::getpid()) + "-" + std::to_string(counter++));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

std::string const kSeedChannels =
    "[{\"direction\":\"ingest\",\"id\":\"srt-1\",\"label\":\"srt-1\","
    "\"srt\":{\"latency_ms\":120,\"local_port\":9000,\"mode\":\"listener\",\"passphrase\":\"correct horse battery\"},"
    "\"target\":{\"height\":1080,\"rate\":\"50\",\"scan\":\"progressive\",\"width\":1920}},"
    "{\"direction\":\"egress\",\"id\":\"out-1\",\"srt\":{\"mode\":\"caller\",\"remote_host\":\"10.1.1.1\",\"remote_port\":9100}}]";

// The environment the stack gives a gateway: no config file, the channels as SRTGW_CHANNELS_JSON.
std::map<std::string, std::string> stackEnv(std::filesystem::path const& stateDir, std::map<std::string, std::string> extra = {})
{
    std::map<std::string, std::string> env = {{"STATE_DIR", stateDir.string()}, {"WEB_PORT", "18112"}, {"NMOS_PORT", "18115"},
        {"NMOS_HOST_ADDRESS", "10.1.2.3"}, {"SRT_PORT_RANGE", "9000-9099"}, {"NMOS_SEED", "seed-a"}, {"SRTGW_CHANNELS_JSON", kSeedChannels}};
    for (auto const& item : extra)
    {
        env[item.first] = item.second;
    }
    return env;
}

std::string fileText(std::filesystem::path const& path)
{
    std::ifstream in(path);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

picojson::value parsed(std::string const& text)
{
    std::string error;
    auto value = json::parse(text, &error);
    REQUIRE(error.empty());
    return value;
}

std::string const kMatrix =
    "{\"id\":\"srt-1\",\"audio_outputs\":[{\"channels\":2,\"preset\":\"custom\",\"routes\":[[{\"track\":0,\"channel\":1,\"gain_db\":-3}],[{\"track\":0,\"channel\":0}]]}]}";

bool hasWarning(std::vector<std::string> const& warnings, std::string const& part)
{
    return std::any_of(warnings.begin(), warnings.end(), [&](std::string const& w) { return w.find(part) != std::string::npos; });
}
} // namespace

TEST_CASE("owned settings: the list, PUT stores them in STATE_DIR/settings.json and they survive a restart")
{
    CHECK(ownedKeys() == std::vector<std::string>{"DECODER", "ENCODER", "GPU_FLOWS", "GPU_FLOWS_HOST", "LOG_LEVEL"});
    auto const dir = freshStateDir("restart");
    auto const env = stackEnv(dir);
    {
        ConfigStore store(loadConfig(env));
        CHECK(store.config().decoder == "auto");
        CHECK(store.snapshot().origin.at("DECODER") == ValueOrigin::Default);
        CHECK_FALSE(std::filesystem::exists(dir / "settings.json"));
        store.putSettings(parsed("{\"DECODER\":\"cpu\",\"LOG_LEVEL\":\"debug\"}"));
        CHECK(store.config().decoder == "cpu");
        CHECK(store.snapshot().restartRequired);
    }
    // Only the stored owned settings, no channel, no default, no environment value.
    CHECK(parsed(fileText(dir / "settings.json")).serialize() == "{\"DECODER\":\"cpu\",\"LOG_LEVEL\":\"debug\"}");
    CHECK_FALSE(std::filesystem::exists(dir / "settings.json.tmp"));
    // "A restart": a new store from the same STATE_DIR and environment.
    ConfigStore restarted(loadConfig(env));
    auto const snapshot = restarted.snapshot();
    CHECK(snapshot.config.decoder == "cpu");
    CHECK(snapshot.config.logLevel == "debug");
    CHECK(snapshot.config.encoder == "auto");
    CHECK(snapshot.origin.at("DECODER") == ValueOrigin::File);
    CHECK_FALSE(snapshot.restartRequired);
    CHECK(snapshot.config.channels.size() == 2);
    CHECK(snapshot.config.settingsFile == (dir / "settings.json").string());
    auto const answer = parsed(configToJson(snapshot, false));
    CHECK(json::fieldStringList(answer, "owned") == ownedKeys());
    CHECK(json::fieldString(json::fieldValue(answer, "origin"), "DECODER") == "file");
    CHECK(json::fieldString(answer, "settings_file") == (dir / "settings.json").string());
    std::filesystem::remove_all(dir);
}

TEST_CASE("owned settings: the environment wins, is shown as env and is never written")
{
    auto const dir = freshStateDir("env");
    {
        // A settings file from before the environment pinned DECODER.
        std::ofstream(dir / "settings.json") << "{\"DECODER\":\"cpu\",\"ENCODER\":\"cpu\",\"WEB_PORT\":9999}";
    }
    ConfigStore store(loadConfig(stackEnv(dir, {{"DECODER", "nvdec"}})));
    auto snapshot = store.snapshot();
    CHECK(snapshot.config.decoder == "nvdec");
    CHECK(snapshot.origin.at("DECODER") == ValueOrigin::Env);
    CHECK(snapshot.config.encoder == "cpu");
    // A key that is not owned is not read from the settings file.
    CHECK(snapshot.config.webPort == 18112);
    // A PUT of the pinned key is refused, field by field, and changes nothing.
    try
    {
        store.putSettings(parsed("{\"DECODER\":\"cpu\",\"LOG_LEVEL\":\"warn\"}"));
        FAIL("expected a SettingsError");
    }
    catch (SettingsError const& ex)
    {
        CHECK(ex.fields.size() == 1);
        CHECK(ex.fields.count("DECODER") == 1);
    }
    CHECK(store.config().logLevel == "info");
    store.putSettings(parsed("{\"LOG_LEVEL\":\"warn\"}"));
    CHECK(store.config().decoder == "nvdec");
    auto const file = parsed(fileText(dir / "settings.json"));
    CHECK_FALSE(json::has(file, "DECODER"));
    CHECK_FALSE(json::has(file, "WEB_PORT"));
    CHECK(json::fieldString(file, "ENCODER") == "cpu");
    CHECK(json::fieldString(file, "LOG_LEVEL") == "warn");
    // Without a config file, a setting the gateway does not own is refused (it would not survive a restart).
    CHECK_THROWS_AS(store.putSettings(parsed("{\"NMOS_REGISTRY_ADDRESS\":\"10.0.0.5\"}")), SettingsError);
    CHECK_THROWS_AS(store.putSettings(parsed("{\"WIDGET_FRAME_ANCESTORS\":null}")), SettingsError);
    CHECK(store.config().nmosRegistryAddress.empty());
    std::filesystem::remove_all(dir);
}

TEST_CASE("owned settings: null resets a key and removes it from the file")
{
    auto const dir = freshStateDir("reset");
    auto const env = stackEnv(dir);
    ConfigStore store(loadConfig(env));
    store.putSettings(parsed("{\"DECODER\":\"cpu\",\"ENCODER\":\"cpu\"}"));
    store.putSettings(parsed("{\"DECODER\":null}"));
    CHECK(store.config().decoder == "auto");
    CHECK(store.snapshot().origin.at("DECODER") == ValueOrigin::Default);
    CHECK(parsed(fileText(dir / "settings.json")).serialize() == "{\"ENCODER\":\"cpu\"}");
    ConfigStore restarted(loadConfig(env));
    CHECK(restarted.config().decoder == "auto");
    CHECK(restarted.config().encoder == "cpu");
    std::filesystem::remove_all(dir);
}

TEST_CASE("channel state: the matrix is stored per channel id, survives a restart and yields to a document that sets the audio")
{
    auto const dir = freshStateDir("matrix");
    auto const env = stackEnv(dir);
    {
        ConfigStore store(loadConfig(env));
        auto const channel = store.setChannelAudio(kMatrix);
        CHECK(channel.audioOutputs.at(0).channels == 2);
        // The orchestrator's PUT of the channel without audio keeps the matrix.
        store.upsertChannel("{\"id\":\"srt-1\",\"srt\":{\"latency_ms\":200}}");
        CHECK(store.config().channels[0].audioOutputs.at(0).channels == 2);
        CHECK(store.snapshot().channelState.count("srt-1") == 1);
    }
    auto const stateFile = parsed(fileText(dir / "channel-state.json"));
    CHECK(json::has(json::fieldValue(json::fieldValue(stateFile, "channel_state"), "srt-1"), "audio_outputs"));
    CHECK(fileText(dir / "channel-state.json").find("horse") == std::string::npos);
    // After a restart the seeded channel gets its matrix back.
    {
        ConfigStore store(loadConfig(env));
        auto const channel = store.config().channels.at(0);
        REQUIRE(channel.audioOutputs.size() == 1);
        CHECK(channel.audioOutputs[0].channels == 2);
        CHECK(channel.audioOutputs[0].routes[0][0].gainDb == doctest::Approx(-3.0));
        // A channel document that sets the audio itself wins and drops the stored matrix.
        store.upsertChannel("{\"id\":\"srt-1\",\"audio_preset\":\"sequential\"}");
        CHECK(store.snapshot().channelState.count("srt-1") == 0);
        // DELETE drops a channel's state too.
        store.setChannelAudio(kMatrix);
        CHECK(store.removeChannel("srt-1"));
        CHECK(store.snapshot().channelState.empty());
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("export: only the owned settings and the channel state, no channels, secrets or host values")
{
    auto const dir = freshStateDir("export");
    ConfigStore store(loadConfig(stackEnv(dir, {{"LOG_LEVEL", "debug"}})));
    store.putSettings(parsed("{\"DECODER\":\"cpu\"}"));
    store.setChannelAudio(kMatrix);
    auto const text = exportJson(store.snapshot());
    auto const exported = parsed(text);
    std::set<std::string> keys;
    for (auto const& item : exported.get<picojson::object>())
    {
        keys.insert(item.first);
    }
    CHECK(keys == std::set<std::string>{"format", "version", "settings", "channel_state"});
    CHECK(json::fieldInt(exported, "version", 0) == 2);
    // LOG_LEVEL comes from the environment: not exported. Nothing of the host either.
    CHECK(json::fieldValue(exported, "settings").serialize() == "{\"DECODER\":\"cpu\"}");
    for (auto const* hostValue : {"horse", "10.1.2.3", "18112", "seed-a", "9000-9099", "remote_host", "srt\""})
    {
        CHECK_MESSAGE(text.find(hostValue) == std::string::npos, hostValue);
    }
    auto const state = json::fieldValue(exported, "channel_state");
    CHECK(json::objectPtr(state)->size() == 1);
    auto const srt1 = json::fieldValue(state, "srt-1");
    CHECK(json::objectPtr(srt1)->size() == 1);
    CHECK(exportEnv(store.snapshot()) == "DECODER=cpu\n");
    std::filesystem::remove_all(dir);
}

TEST_CASE("import: an lm.3 full export applies only the owned settings, leaves the channels untouched and warns")
{
    auto const dir = freshStateDir("import-lm3");
    ConfigStore store(loadConfig(stackEnv(dir)));
    auto const before = channelsOf(store);
    auto const hostBefore = store.config().hostAddress;
    // An lm.3 export from another host: every setting, origin, channels (other ids, no passphrases).
    auto lm3 = parsed(configToJson(loadFromSources({{"DECODER", "cpu"}, {"HOST_ID", "other-host"}, {"NMOS_REGISTRY_ADDRESS", "10.9.0.1"}},
                                       "[{\"id\":\"cam-9\",\"direction\":\"ingest\",\"srt\":{\"mode\":\"listener\",\"local_port\":9050}}]",
                                       {{"NMOS_HOST_ADDRESS", "10.9.9.9"}, {"WEB_PORT", "8120"}, {"LOG_LEVEL", "debug"}}),
        false));
    REQUIRE(json::has(lm3, "channels"));
    REQUIRE(json::has(lm3, "origin"));
    // lm.3 marked every setting an import carried as `file`: a default there is not taken as set.
    lm3.get<picojson::object>()["origin"].get<picojson::object>()["ENCODER"] = picojson::value(std::string("file"));
    auto const warnings = store.importJson(lm3.serialize());
    auto const config = store.config();
    CHECK(config.decoder == "cpu");
    // LOG_LEVEL was the exporting gateway's environment: not taken (here it is the default).
    CHECK(config.logLevel == "info");
    CHECK(channelsOf(store) == before);
    CHECK(config.channels.at(0).srt.passphrase == "correct horse battery");
    CHECK(config.hostAddress == hostBefore);
    CHECK(config.nmosRegistryAddress.empty());
    CHECK(config.webPort == 18112);
    CHECK(config.nmosSeed == "seed-a");
    CHECK(store.snapshot().restartRequired);
    CHECK(hasWarning(warnings, "channels: not imported"));
    CHECK(hasWarning(warnings, "NMOS_HOST_ADDRESS"));
    CHECK(hasWarning(warnings, "HOST_ID"));
    CHECK(hasWarning(warnings, "exporting gateway's environment: LOG_LEVEL"));
    CHECK(parsed(fileText(dir / "settings.json")).serialize() == "{\"DECODER\":\"cpu\"}");
    // The lm.1–lm.4 shapes do not crash it either: null channels, a hand-written document, KEY=value lines.
    CHECK_NOTHROW(store.importJson("{\"channels\":null,\"DECODER\":null}"));
    CHECK(store.config().decoder == "auto");
    CHECK(hasWarning(store.importEnv("ENCODER=cpu\nWEB_PORT=1\n"), "WEB_PORT"));
    CHECK(store.config().encoder == "cpu");
    CHECK(store.config().webPort == 18112);
    CHECK_THROWS_AS(store.importJson("[1,2]"), ConfigError);
    // A value this version does not take is skipped with a warning; the current value stays.
    auto const skipped = store.importJson("{\"settings\":{\"DECODER\":\"gpu\",\"ENCODER\":\"cpu\"}}");
    CHECK(hasWarning(skipped, "not imported, DECODER"));
    CHECK(store.config().decoder == "auto");
    CHECK(store.config().encoder == "cpu");
    CHECK(channelsOf(store) == before);
    std::filesystem::remove_all(dir);
}

TEST_CASE("import: the new export round-trips as a no-op, also on a restarted gateway")
{
    auto const dir = freshStateDir("import-roundtrip");
    auto const env = stackEnv(dir);
    {
        ConfigStore store(loadConfig(env));
        store.putSettings(parsed("{\"DECODER\":\"cpu\",\"LOG_LEVEL\":\"warn\"}"));
        store.setChannelAudio(kMatrix);
        store.setChannelAudio("{\"id\":\"out-1\",\"egress\":{\"audio_tracks\":[{\"codec\":\"aac\",\"layout\":\"stereo\",\"channels\":[3,4]}]}}");
    }
    ConfigStore store(loadConfig(env));
    auto const before = channelsOf(store);
    auto const exported = exportJson(store.snapshot());
    auto const settingsBefore = fileText(dir / "settings.json");
    auto const stateBefore = fileText(dir / "channel-state.json");
    auto const warnings = store.importJson(exported);
    CHECK(warnings.empty());
    CHECK_FALSE(store.snapshot().restartRequired);
    CHECK(channelsOf(store) == before);
    CHECK(exportJson(store.snapshot()) == exported);
    CHECK(fileText(dir / "settings.json") == settingsBefore);
    CHECK(fileText(dir / "channel-state.json") == stateBefore);

    // On another gateway (fresh state, defaults) the same export sets the settings and the matrices,
    // and only those; a channel that is not there yet gets its matrix when it is created.
    auto const other = freshStateDir("import-other");
    ConfigStore fresh(loadConfig(stackEnv(other, {{"SRTGW_CHANNELS_JSON", "[]"}})));
    auto const answer = fresh.importJson(exported);
    CHECK(fresh.config().decoder == "cpu");
    CHECK(fresh.config().logLevel == "warn");
    CHECK(fresh.config().channels.empty());
    CHECK(hasWarning(answer, "applies when the channel is created"));
    fresh.upsertChannel("{\"id\":\"srt-1\",\"direction\":\"ingest\",\"srt\":{\"mode\":\"listener\",\"local_port\":9000}}");
    CHECK(fresh.config().channels.at(0).audioOutputs.at(0).channels == 2);
    std::filesystem::remove_all(dir);
    std::filesystem::remove_all(other);
}

TEST_CASE("SRTGW_CONFIG_FILE: one file with every setting, the channels and their state; PUT takes any setting")
{
    auto const dir = freshStateDir("config-file");
    auto const path = dir / "gateway.json";
    {
        std::ofstream(path) << "{\"NMOS_REGISTRY_ADDRESS\":\"10.0.0.5\",\"channels\":" << kSeedChannels << "}";
    }
    std::map<std::string, std::string> env = {{"SRTGW_CONFIG_FILE", path.string()}, {"STATE_DIR", (dir / "state").string()}, {"NMOS_HOST_ADDRESS", "10.1.2.3"}};
    {
        ConfigStore store(loadConfig(env));
        CHECK(store.config().channels.size() == 2);
        store.putSettings(parsed("{\"DECODER\":\"cpu\",\"NMOS_REGISTRY_PORT\":\"4000\"}"));
        store.setChannelAudio(kMatrix);
        CHECK_THROWS_AS(store.putSettings(parsed("{\"NMOS_HOST_ADDRESS\":\"10.4.4.4\"}")), SettingsError);
    }
    // Nothing in STATE_DIR; the file holds all of it.
    CHECK_FALSE(std::filesystem::exists(dir / "state"));
    ConfigStore store(loadConfig(env));
    CHECK(store.config().decoder == "cpu");
    CHECK(store.config().nmosRegistryPort == 4000);
    CHECK(store.config().channels.at(0).audioOutputs.at(0).channels == 2);
    CHECK(store.config().channels.at(0).srt.passphrase == "correct horse battery");
    CHECK(store.snapshot().channelState.count("srt-1") == 1);
    // The export is the same as without a config file: owned settings and channel state.
    auto const exported = parsed(exportJson(store.snapshot()));
    CHECK(json::fieldValue(exported, "settings").serialize() == "{\"DECODER\":\"cpu\"}");
    CHECK(exportJson(store.snapshot()).find("NMOS_REGISTRY") == std::string::npos);
    std::filesystem::remove_all(dir);
}

// ---- 1.5.1-lm.5 review: bad stored values, the channel state as a whole, PUT refusals, save before commit ----

TEST_CASE("settings.json: a bad value or an unreadable file falls back to the defaults, the gateway still starts")
{
    std::string why;
    std::string value;
    CHECK(ownedValueError("DECODER", picojson::value(std::string("CPU")), &value).empty());
    CHECK(value == "CPU");
    CHECK_FALSE(ownedValueError("DECODER", picojson::value(std::string("vaapi")), &value).empty());
    CHECK_FALSE(ownedValueError("LOG_LEVEL", picojson::value(3.0), &value).empty());
    CHECK_FALSE(ownedValueError("WEB_PORT", picojson::value(std::string("8120")), &value).empty());

    auto const dir = freshStateDir("bad-settings");
    // A rollback after a newer version stored a value this one does not know, and hand edits.
    std::ofstream(dir / "settings.json") << "{\"DECODER\":\"vaapi\",\"ENCODER\":\"cpu\",\"LOG_LEVEL\":3}";
    LoadedConfig loaded;
    CHECK_NOTHROW(loaded = loadConfig(stackEnv(dir)));
    CHECK(loaded.config.decoder == "auto");
    CHECK(loaded.origin.at("DECODER") == ValueOrigin::Default);
    CHECK(loaded.config.encoder == "cpu");
    CHECK(loaded.config.logLevel == "info");
    std::ofstream(dir / "settings.json") << "{\"DECODER\":{\"a\":1}}";
    CHECK_NOTHROW(loaded = loadConfig(stackEnv(dir)));
    CHECK(loaded.config.decoder == "auto");
    // Not JSON at all: the defaults, and the next PUT writes the file again.
    std::ofstream(dir / "settings.json") << "{not json";
    CHECK_NOTHROW(loaded = loadConfig(stackEnv(dir)));
    ConfigStore store(std::move(loaded));
    CHECK(store.config().decoder == "auto");
    store.putSettings(parsed("{\"DECODER\":\"cpu\"}"));
    CHECK(parsed(fileText(dir / "settings.json")).serialize() == "{\"DECODER\":\"cpu\"}");
    std::filesystem::remove_all(dir);
}

TEST_CASE("channel-state.json: a bad entry or an unreadable file is skipped, the other entries apply")
{
    auto const dir = freshStateDir("bad-state");
    std::ofstream(dir / "channel-state.json")
        << "{\"version\":1,\"channel_state\":{"
           "\"srt-1\":{\"audio_outputs\":[{\"channels\":200,\"preset\":\"sequential\"}]},"
           "\"out-1\":{\"egress\":{\"audio_tracks\":[{\"codec\":\"aac\",\"layout\":\"stereo\",\"channels\":[3,4]}]}},"
           "\"ghost\":{\"label\":\"no audio\"},\"later\":{\"audio_outputs\":[{\"channels\":2,\"preset\":\"sequential\"}]},\"odd\":7}}";
    LoadedConfig loaded;
    CHECK_NOTHROW(loaded = loadConfig(stackEnv(dir)));
    CHECK(loaded.config.channels.at(0).audioOutputs.at(0).channels == 16);
    CHECK(loaded.config.channels.at(1).egress.audioTracks.at(0).channels == std::vector<int>{3, 4});
    CHECK(loaded.channelState.count("srt-1") == 0);
    CHECK(loaded.channelState.count("ghost") == 0);
    CHECK(loaded.channelState.count("odd") == 0);
    CHECK(loaded.channelState.count("out-1") == 1);
    // An entry for a channel that is not there yet waits for it.
    CHECK(loaded.channelState.count("later") == 1);
    std::ofstream(dir / "channel-state.json") << "[broken";
    CHECK_NOTHROW(loaded = loadConfig(stackEnv(dir)));
    CHECK(loaded.channelState.empty());
    CHECK(loaded.config.channels.size() == 2);
    std::filesystem::remove_all(dir);
}

TEST_CASE("start: a seeded document that sets the audio itself wins over the stored matrix, and the drop is written")
{
    auto const dir = freshStateDir("seed-audio");
    {
        ConfigStore store(loadConfig(stackEnv(dir)));
        store.setChannelAudio(kMatrix);
    }
    REQUIRE(fileText(dir / "channel-state.json").find("srt-1") != std::string::npos);
    // The orchestrator now seeds srt-1 with an audio preset of its own (as a PUT with it would).
    auto seeded = std::string(kSeedChannels);
    seeded.replace(seeded.find("\"label\":\"srt-1\","), std::string("\"label\":\"srt-1\",").size(), "\"label\":\"srt-1\",\"audio_preset\":\"sequential\",");
    {
        ConfigStore store(loadConfig(stackEnv(dir, {{"SRTGW_CHANNELS_JSON", seeded}})));
        CHECK(store.config().channels.at(0).audioOutputs.at(0).channels == 16);
        CHECK(store.snapshot().channelState.count("srt-1") == 0);
    }
    // Written at that start: the next restart, with a document without audio, does not bring it back.
    CHECK(fileText(dir / "channel-state.json").find("srt-1") == std::string::npos);
    ConfigStore restarted(loadConfig(stackEnv(dir)));
    CHECK(restarted.config().channels.at(0).audioOutputs.at(0).channels == 16);
    CHECK(restarted.snapshot().channelState.empty());

    // Without audio in the document the stored matrix applies, as before, and nothing is rewritten.
    restarted.setChannelAudio(kMatrix);
    auto const stored = fileText(dir / "channel-state.json");
    ConfigStore again(loadConfig(stackEnv(dir)));
    CHECK(again.config().channels.at(0).audioOutputs.at(0).channels == 2);
    CHECK(fileText(dir / "channel-state.json") == stored);

    // An entry that does not apply at start is dropped from the file too.
    std::ofstream(dir / "channel-state.json") << "{\"channel_state\":{\"srt-1\":{\"audio_outputs\":[{\"channels\":200}]},\"ghost\":{\"x\":1}}}";
    ConfigStore cleaned(loadConfig(stackEnv(dir)));
    CHECK(cleaned.snapshot().channelState.empty());
    CHECK(parsed(fileText(dir / "channel-state.json")).serialize() == "{\"channel_state\":{},\"version\":1}");
    std::filesystem::remove_all(dir);
}

TEST_CASE("import: a document without channel_state leaves the matrices and says so")
{
    auto const dir = freshStateDir("settings-only");
    ConfigStore store(loadConfig(stackEnv(dir)));
    store.setChannelAudio(kMatrix);
    auto const stored = fileText(dir / "channel-state.json");
    auto const warnings = store.importJson("{\"format\":\"mxl-srt-gateway\",\"version\":2,\"settings\":{\"DECODER\":\"cpu\"}}");
    CHECK(hasWarning(warnings, "channel_state: not in the import"));
    CHECK(store.config().decoder == "cpu");
    CHECK(store.config().channels.at(0).audioOutputs.at(0).channels == 2);
    CHECK(store.snapshot().channelState.count("srt-1") == 1);
    CHECK(fileText(dir / "channel-state.json") == stored);
    // channel_state that is not an object counts as none.
    CHECK(hasWarning(store.importJson("{\"version\":2,\"settings\":{},\"channel_state\":[]}"), "channel_state: not in the import"));
    CHECK(store.snapshot().channelState.count("srt-1") == 1);
    std::filesystem::remove_all(dir);
}

TEST_CASE("import: the channel state is replaced as a whole; a dropped matrix goes back to the channel's own audio, live")
{
    auto const dir = freshStateDir("state-replace");
    ConfigStore store(loadConfig(stackEnv(dir)));
    // A channel whose own document sets 4 channels, then a matrix on it and on srt-1.
    store.upsertChannel("{\"id\":\"doc-1\",\"direction\":\"ingest\",\"srt\":{\"mode\":\"listener\",\"local_port\":9005},"
                        "\"audio_outputs\":[{\"channels\":4,\"preset\":\"sequential\"}]}");
    store.setChannelAudio(kMatrix);
    store.setChannelAudio("{\"id\":\"doc-1\",\"audio_outputs\":[{\"channels\":2,\"preset\":\"sequential\"}]}");
    // Production A also had a matrix for a channel that is not here: it waits.
    auto productionA = parsed(exportJson(store.snapshot()));
    productionA.get<picojson::object>()["channel_state"].get<picojson::object>()["gone"] = parsed("{\"audio_outputs\":[{\"channels\":2,\"preset\":\"sequential\"}]}");
    store.importJson(productionA.serialize());
    REQUIRE(store.snapshot().channelState.size() == 3);
    // Production B has no matrix at all.
    auto const warnings = store.importJson("{\"format\":\"mxl-srt-gateway\",\"version\":2,\"settings\":{},\"channel_state\":{}}");
    CHECK(warnings.empty());
    auto const config = store.config();
    CHECK(config.channels.at(0).audioOutputs.at(0).channels == 16);
    CHECK(config.channels.at(2).id == "doc-1");
    CHECK(config.channels.at(2).audioOutputs.at(0).channels == 4);
    CHECK(store.snapshot().channelState.empty());
    CHECK(parsed(fileText(dir / "channel-state.json")).serialize() == "{\"channel_state\":{},\"version\":1}");
    CHECK_FALSE(store.snapshot().restartRequired);
    // An lm.3 export or KEY=value lines have no channel state: they leave it as it is.
    store.setChannelAudio(kMatrix);
    store.importJson("{\"DECODER\":\"auto\",\"channels\":[]}");
    store.importEnv("LOG_LEVEL=info\n");
    CHECK(store.snapshot().channelState.count("srt-1") == 1);
    std::filesystem::remove_all(dir);
}

TEST_CASE("import: one bad channel_state entry is skipped and dropped, the rest of the import applies")
{
    auto const dir = freshStateDir("state-bad-entry");
    ConfigStore store(loadConfig(stackEnv(dir)));
    store.setChannelAudio(kMatrix);
    std::vector<std::string> warnings;
    CHECK_NOTHROW(warnings = store.importJson(
                      "{\"version\":2,\"settings\":{\"DECODER\":\"cpu\"},\"channel_state\":{"
                      "\"srt-1\":{\"audio_outputs\":[{\"channels\":200,\"preset\":\"sequential\"}]},"
                      "\"out-1\":{\"egress\":{\"audio_tracks\":[{\"codec\":\"aac\",\"layout\":\"stereo\",\"channels\":[5,6]}]}},"
                      "\"x\":{\"label\":\"nothing\"},\"y\":\"not an object\"}}"));
    CHECK(hasWarning(warnings, "channel_state srt-1: not applied"));
    CHECK(hasWarning(warnings, "channel_state x: no audio"));
    CHECK(hasWarning(warnings, "channel_state srt-1: not applied (srt-1 audio channel count must be 2-64; ), skipped; its stored matrix is dropped and the channel goes back to its own audio"));
    CHECK(hasWarning(warnings, "channel_state y: not an object"));
    auto const snapshot = store.snapshot();
    CHECK(snapshot.config.decoder == "cpu");
    CHECK(snapshot.config.channels.at(1).egress.audioTracks.at(0).channels == std::vector<int>{5, 6});
    // srt-1's entry is dropped: back to its own audio, not the earlier matrix.
    CHECK(snapshot.config.channels.at(0).audioOutputs.at(0).channels == 16);
    CHECK(snapshot.channelState.count("srt-1") == 0);
    CHECK(snapshot.channelState.count("x") == 0);
    CHECK(snapshot.channelState.count("out-1") == 1);
    std::filesystem::remove_all(dir);
}

TEST_CASE("PUT /config: unknown keys and a null for an environment key are refused, field by field")
{
    auto const dir = freshStateDir("put-refused");
    ConfigStore store(loadConfig(stackEnv(dir, {{"ENCODER", "cpu"}})));
    try
    {
        store.putSettings(parsed("{\"FOO\":\"1\",\"decoder\":\"cpu\",\"ENCODER\":null,\"LOG_LEVEL\":\"debug\"}"));
        FAIL("expected a SettingsError");
    }
    catch (SettingsError const& ex)
    {
        CHECK(ex.fields.size() == 3);
        auto const body = parsed(settingsErrorJson(ex));
        CHECK(json::fieldString(body, "error").find("not changed") == 0);
        auto const fields = json::fieldValue(body, "fields");
        CHECK(json::fieldString(fields, "FOO").find("unknown setting") == 0);
        CHECK(json::fieldString(fields, "decoder").find("unknown setting") == 0);
        CHECK(json::fieldString(fields, "ENCODER").find("set by the environment") == 0);
    }
    // Nothing of a refused PUT applies.
    CHECK(store.config().logLevel == "info");
    CHECK(store.config().encoder == "cpu");
    CHECK_FALSE(std::filesystem::exists(dir / "settings.json"));
    CHECK_THROWS_AS(store.putSettings(parsed("[1]")), ConfigError);
    std::filesystem::remove_all(dir);
}

TEST_CASE("SRTGW_CONFIG_FILE: a change that cannot be written is refused and not applied")
{
    auto const dir = freshStateDir("config-file-fail");
    auto const path = dir / "gateway.json";
    std::ofstream(path) << "{\"channels\":" << kSeedChannels << "}";
    ConfigStore store(loadConfig({{"SRTGW_CONFIG_FILE", path.string()}, {"NMOS_HOST_ADDRESS", "10.1.2.3"}}));
    auto const before = channelsOf(store);
    // The file's place is taken by a directory with something in it: the rename fails (also as root).
    std::filesystem::remove(path);
    std::filesystem::create_directories(path / "blocker");
    CHECK_THROWS_AS(store.setChannelAudio(kMatrix), ConfigError);
    CHECK_THROWS_AS(store.upsertChannel("{\"id\":\"srt-1\",\"label\":\"renamed\"}"), ConfigError);
    CHECK_THROWS_AS(store.removeChannel("out-1"), ConfigError);
    CHECK_THROWS_AS(store.putSettings(parsed("{\"DECODER\":\"cpu\"}")), ConfigError);
    CHECK(channelsOf(store) == before);
    CHECK(store.snapshot().channelState.empty());
    CHECK(store.config().decoder == "auto");
    std::filesystem::remove_all(dir);
}

TEST_CASE("GPU_FLOWS and GPU_FLOWS_HOST are owned settings: stored, restart flagged, exported, imported, bad values skipped")
{
    std::string value;
    CHECK(ownedValueError("GPU_FLOWS", picojson::value(std::string("OFF")), &value).empty());
    CHECK_FALSE(ownedValueError("GPU_FLOWS", picojson::value(std::string("on")), &value).empty());
    CHECK(ownedValueError("GPU_FLOWS_HOST", picojson::value(std::string("always")), &value).empty());
    CHECK_FALSE(ownedValueError("GPU_FLOWS_HOST", picojson::value(std::string("never")), &value).empty());

    auto const dir = freshStateDir("gpu-flows");
    auto const env = stackEnv(dir);
    std::string exported;
    {
        // The stack's settings page PUTs them (x-store: function, x-apply: restart).
        ConfigStore store(loadConfig(env));
        store.putSettings(parsed("{\"GPU_FLOWS\":\"off\",\"GPU_FLOWS_HOST\":\"always\"}"));
        CHECK(store.config().gpuFlows == "off");
        CHECK(store.config().gpuFlowsHost == "always");
        CHECK(store.snapshot().restartRequired);
        CHECK(parsed(fileText(dir / "settings.json")).serialize() == "{\"GPU_FLOWS\":\"off\",\"GPU_FLOWS_HOST\":\"always\"}");
        CHECK_THROWS_AS(store.putSettings(parsed("{\"GPU_FLOWS\":\"on\"}")), ConfigError);
        CHECK(store.config().gpuFlows == "off");
    }
    {
        ConfigStore restarted(loadConfig(env));
        CHECK(restarted.config().gpuFlows == "off");
        CHECK(restarted.config().gpuFlowsHost == "always");
        CHECK(restarted.snapshot().origin.at("GPU_FLOWS") == ValueOrigin::File);
        CHECK_FALSE(restarted.snapshot().restartRequired);
        exported = exportJson(restarted.snapshot());
        CHECK(json::fieldValue(parsed(exported), "settings").serialize() == "{\"GPU_FLOWS\":\"off\",\"GPU_FLOWS_HOST\":\"always\"}");
        // Its own export imports as a no-op.
        CHECK(restarted.importJson(exported).empty());
        CHECK_FALSE(restarted.snapshot().restartRequired);
    }
    // Another gateway takes them from the export, and flags the restart that applies them.
    auto const other = freshStateDir("gpu-flows-other");
    ConfigStore fresh(loadConfig(stackEnv(other)));
    fresh.importJson(exported);
    CHECK(fresh.config().gpuFlows == "off");
    CHECK(fresh.config().gpuFlowsHost == "always");
    CHECK(fresh.snapshot().restartRequired);
    // A value this version does not take: skipped with a warning, the current one stays.
    auto const warnings = fresh.importJson("{\"version\":2,\"settings\":{\"GPU_FLOWS\":\"maybe\",\"GPU_FLOWS_HOST\":\"always\"},\"channel_state\":{}}");
    CHECK(hasWarning(warnings, "not imported, GPU_FLOWS"));
    CHECK(fresh.config().gpuFlows == "off");
    // An lm.4 export (every key origin `file`): the defaults are not taken as set.
    ConfigStore lm4(loadConfig(stackEnv(freshStateDir("gpu-flows-lm4"))));
    auto old = parsed(configToJson(loadFromSources({{"GPU_FLOWS", "auto"}, {"GPU_FLOWS_HOST", "always"}}, "[]", {}), false));
    lm4.importJson(old.serialize());
    CHECK(lm4.config().gpuFlowsHost == "always");
    CHECK(lm4.snapshot().origin.at("GPU_FLOWS") == ValueOrigin::Default);
    CHECK(exportEnv(lm4.snapshot()) == "GPU_FLOWS_HOST=always\n");

    // At start a bad stored value falls back to its default, the other one stays.
    std::ofstream(dir / "settings.json") << "{\"GPU_FLOWS\":\"on\",\"GPU_FLOWS_HOST\":\"always\"}";
    ConfigStore rolledBack(loadConfig(env));
    CHECK(rolledBack.config().gpuFlows == "auto");
    CHECK(rolledBack.snapshot().origin.at("GPU_FLOWS") == ValueOrigin::Default);
    CHECK(rolledBack.config().gpuFlowsHost == "always");
    std::filesystem::remove_all(dir);
    std::filesystem::remove_all(other);
}

TEST_CASE("encoder GPU input: why a stream stays on host grains")
{
    gpuinput::Eligibility e;
    e.nvenc = true;
    e.cudaFrames = true;
    CHECK(gpuinput::offReason(e).empty());
    auto with = [&](auto change) {
        auto copy = e;
        change(copy);
        return gpuinput::offReason(copy);
    };
    CHECK(with([](auto& x) { x.mode = "off"; }) == "gpu_flows_off");
    CHECK(with([](auto& x) { x.nvenc = false; }) == "cpu_encoder");
    CHECK(with([](auto& x) { x.cudaFrames = false; }) == "no_cuda_frames");
    CHECK(with([](auto& x) { x.runtimeMissing = "no_libmxl_gpu"; }) == "no_libmxl_gpu");
    CHECK(with([](auto& x) { x.convertFailed = true; }) == "gpu_convert_failed");
    CHECK(with([](auto& x) { x.fieldGrains = true; }) == "field_grains");
    CHECK(with([](auto& x) { x.sameRaster = false; }) == "adapt");
    // The first reason wins: GPU_FLOWS=off before anything about the source.
    CHECK(with([](auto& x) {
        x.mode = "off";
        x.nvenc = false;
        x.fieldGrains = true;
    }) == "gpu_flows_off");
}

TEST_CASE("encoder GPU input: the ring asked for covers video.delay_ms")
{
    CHECK(gpuinput::wantedSlots(0, 2) == 0);
    CHECK(gpuinput::wantedSlots(10, 2) == 0);  // 16 slots hold it
    CHECK(gpuinput::wantedSlots(11, 2) == 17);
    CHECK(gpuinput::wantedSlots(25, 2) == 31);
    CHECK(gpuinput::wantedSlots(500, 2) == 64); // at most 64; deeper delays fall back (too_late)
    CHECK(gpuinput::wantedSlots(-3, 2) == 0);
}

TEST_CASE("encoder GPU input: host grains are asked for only while falling back")
{
    gpuinput::HostDemand demand(2000);
    CHECK_FALSE(demand.wanted());
    CHECK_FALSE(demand.update(false, 100)); // the copy serves: nothing asked
    CHECK_FALSE(demand.wanted());
    CHECK(demand.update(true, 200)); // a miss: ask
    CHECK(demand.wanted());
    CHECK_FALSE(demand.update(false, 1000));
    CHECK(demand.wanted()); // still within the hold
    CHECK_FALSE(demand.update(true, 1500)); // another miss restarts the hold
    CHECK_FALSE(demand.update(false, 3400));
    CHECK(demand.wanted());
    CHECK(demand.update(false, 3500)); // 2000 after the last miss: dropped
    CHECK_FALSE(demand.wanted());
    CHECK(demand.update(true, 4000));
    demand.reset();
    CHECK_FALSE(demand.wanted());
}

TEST_CASE("encoder GPU input: counters, status JSON and metrics")
{
    gpuinput::Status s;
    CHECK(s.path == "host");
    gpuinput::countGpu(s);
    gpuinput::countGpu(s);
    CHECK(s.path == "gpu");
    CHECK(s.reason.empty());
    gpuinput::countMiss(s, gpuinput::Miss::Timeout);
    gpuinput::countMiss(s, gpuinput::Miss::Timeout);
    gpuinput::countMiss(s, gpuinput::Miss::CheckFailed);
    gpuinput::countHost(s, gpuinput::missName(gpuinput::Miss::CheckFailed));
    CHECK(s.path == "host");
    CHECK(s.reason == "check_failed");
    s.gpu = 0;
    s.hostWanted = true;
    s.imports = 1;
    s.generation = 3;
    auto const json = gpuinput::statusJson(s);
    CHECK(json ==
          "{\"gpu_flows\":\"auto\",\"path\":\"host\",\"reason\":\"check_failed\",\"gpu\":0,\"host_wanted\":true,\"gpu_frames\":2,\"host_frames\":1,"
          "\"imports\":1,\"generation\":3,\"fallbacks\":{\"no_copy\":0,\"not_ready\":0,\"timeout\":2,\"too_late\":0,\"stale\":0,\"check_failed\":1,"
          "\"other_gpu\":0,\"error\":0}}");
    picojson::value parsed;
    CHECK(picojson::parse(parsed, json).empty());
    auto const text = gpuinput::metricsText(s);
    CHECK(text.find("mxl_encoder_video_input_gpu 0\n") != std::string::npos);
    CHECK(text.find("mxl_encoder_video_input_info{path=\"host\",reason=\"check_failed\",gpu_flows=\"auto\"} 1\n") != std::string::npos);
    CHECK(text.find("mxl_encoder_video_input_frames_total{path=\"gpu\"} 2\n") != std::string::npos);
    CHECK(text.find("mxl_encoder_video_input_frames_total{path=\"host\"} 1\n") != std::string::npos);
    CHECK(text.find("mxl_encoder_video_gpu_fallbacks_total{reason=\"timeout\"} 2\n") != std::string::npos);
    CHECK(text.find("mxl_encoder_video_gpu_fallbacks_total{reason=\"check_failed\"} 1\n") != std::string::npos);
    CHECK(text.find("mxl_encoder_video_gpu_imports_total 1\n") != std::string::npos);
    CHECK(text.find("mxl_encoder_video_gpu_host_wanted 1\n") != std::string::npos);
    for (int i = 0; i < gpuinput::kMisses; ++i)
    {
        CHECK(text.find(std::string("reason=\"") + gpuinput::missName(static_cast<gpuinput::Miss>(i)) + "\"") != std::string::npos);
    }
}
