#include "encoder/nmos_node.hpp"

#include "coded/au.hpp"
#include "util/jsonutil.hpp"
#include "util/logging.hpp"
#include "util/net.hpp"

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <thread>

#ifndef SRTGW_WITH_NMOS
#define SRTGW_WITH_NMOS 0
#endif

#if SRTGW_WITH_NMOS
#include <fstream>
#include <iostream>
#include <limits>

#include "cpprest/host_utils.h"
#include "nmos/channels.h"
#include "nmos/clock_name.h"
#include "nmos/colorspace.h"
#include "nmos/connection_api.h"
#include "nmos/connection_resources.h"
#include "nmos/format.h"
#include "nmos/group_hint.h"
#include "nmos/interlace_mode.h"
#include "nmos/log_gate.h"
#include "nmos/media_type.h"
#include "nmos/model.h"
#include "nmos/mxl.h"
#include "nmos/node_interfaces.h"
#include "nmos/node_resource.h"
#include "nmos/node_resources.h"
#include "nmos/node_server.h"
#include "nmos/resources.h"
#include "nmos/server.h"
#include "nmos/tai.h"
#include "nmos/settings.h"
#include "nmos/transfer_characteristic.h"
#include "nmos/transport.h"
#include "nmos/type.h"
#include "slog/all_in_one.h"
#endif

namespace srtgw::encoder
{
struct EncoderNode::Impl
{
    Service& service;
    std::atomic<bool> running{false};
    std::string error;
#if SRTGW_WITH_NMOS
    std::thread thread;
#endif
    explicit Impl(Service& s)
        : service(s)
    {
    }
};

EncoderNode::EncoderNode(Service& service)
    : impl_(std::make_unique<Impl>(service))
{
}

EncoderNode::~EncoderNode()
{
    stop();
}

bool EncoderNode::running() const
{
    return impl_->running.load();
}

bool EncoderNode::registered() const
{
    auto const& config = impl_->service.settings().config;
    if (config.nmosRegistryAddress.empty())
    {
        return true;
    }
#if !SRTGW_WITH_NMOS
    return false;
#else
    return httpGetStatus(config.nmosQueryAddress, config.nmosQueryPort, "/x-nmos/query/v1.3/nodes/" + impl_->service.ids().node, 800) == 200;
#endif
}

#if !SRTGW_WITH_NMOS
void EncoderNode::start()
{
    log::warn("nmos_not_linked", {{"detail", "built without nmos-cpp; IS-04/IS-05 node is inactive"}});
}

void EncoderNode::stop() {}
#else
namespace
{
utility::string_t us(std::string const& text)
{
    return utility::conversions::to_string_t(text);
}

std::string su(utility::string_t const& text)
{
    return utility::conversions::to_utf8string(text);
}

void tag(nmos::resource& resource, std::string const& name, std::vector<std::string> const& values)
{
    if (!resource.data.has_field(nmos::fields::tags))
    {
        resource.data[U("tags")] = web::json::value::object();
    }
    auto list = web::json::value::array();
    for (auto const& value : values)
    {
        web::json::push_back(list, web::json::value::string(us(value)));
    }
    resource.data[U("tags")][us(name)] = list;
}

void tagGroup(nmos::resource& resource, std::string const& group, std::string const& role)
{
    if (!resource.data.has_field(nmos::fields::tags))
    {
        resource.data[U("tags")] = web::json::value::object();
    }
    resource.data[U("tags")][U("urn:x-nmos:tag:grouphint/v1.0")] = web::json::value::array();
    web::json::push_back(resource.data[U("tags")][U("urn:x-nmos:tag:grouphint/v1.0")], nmos::make_group_hint({us(group), us(role)}));
}

void label(nmos::resource& resource, std::string const& text)
{
    resource.data[U("label")] = web::json::value::string(us(text));
    resource.data[U("description")] = web::json::value::string(us(text));
}

void applyPlatformTags(nmos::resource& resource, std::string const& tagsJson)
{
    if (tagsJson.empty())
    {
        return;
    }
    std::string error;
    auto const parsed = json::parse(tagsJson, &error);
    if (!error.empty() || !parsed.is<picojson::object>())
    {
        return;
    }
    for (auto const& item : parsed.get<picojson::object>())
    {
        if (!item.second.is<picojson::array>())
        {
            continue;
        }
        std::vector<std::string> values;
        for (auto const& entry : item.second.get<picojson::array>())
        {
            if (entry.is<std::string>())
            {
                values.push_back(entry.get<std::string>());
            }
        }
        tag(resource, item.first, values);
    }
}

std::string audioMediaType(std::string const& codec)
{
    if (codec == "aac")
    {
        return "audio/mpeg4-generic";
    }
    if (codec == "mp2")
    {
        return "audio/MPA";
    }
    return "audio/smpte302m";
}

// One encoded stream's NMOS resources, and what they were made from.
struct Published
{
    std::string signature;
    StreamIds ids;
};
} // namespace

void EncoderNode::start()
{
    auto const& config = impl_->service.settings().config;
    for (int const port : {config.nmosPort, config.nmosPort + 1})
    {
        std::string bindError;
        if (!tcpBindAvailable(port, &bindError))
        {
            throw std::runtime_error("port " + std::to_string(port) + " cannot be bound: " + bindError);
        }
    }
    impl_->thread = std::thread([this] {
        auto& service = impl_->service;
        auto const& config = service.settings().config;
        auto const& ids = service.ids();
        nmos::experimental::log_model logModel;
        std::ostream errorLog(std::cerr.rdbuf());
        std::filebuf discarded;
        std::ostream accessLog(&discarded);
        nmos::experimental::log_gate gate(errorLog, accessLog, logModel);
        try
        {
            nmos::node_model nodeModel;
            web::json::value settings = web::json::value::object();
            auto const nodeLabel = config.nmosLabel.empty() ? config.hostId : config.nmosLabel;
            settings[U("http_port")] = config.nmosPort;
            settings[U("label")] = web::json::value::string(us(nodeLabel));
            settings[U("description")] = web::json::value::string(U("mxl-encoder"));
            settings[U("seed_id")] = web::json::value::string(us(ids.node));
            settings[U("service_name_prefix")] = web::json::value::string(U("mxl-encoder"));
            settings[U("logging_level")] = 20;
            settings[U("control_protocol_ws_port")] = -1;
            settings[U("registration_request_max")] = 2;
            settings[U("registration_heartbeat_max")] = 2;
            auto const host = config.hostAddress.empty() ? primaryIpv4() : config.hostAddress;
            settings[U("host_address")] = web::json::value::string(us(host));
            auto hosts = web::json::value::array();
            hosts[0] = web::json::value::string(us(host));
            settings[U("host_addresses")] = hosts;
            if (!config.nmosDnsSd)
            {
                settings[U("pri")] = std::numeric_limits<int>::max();
                settings[U("highest_pri")] = std::numeric_limits<int>::max();
                settings[U("authorization_highest_pri")] = std::numeric_limits<int>::max();
            }
            if (!config.nmosRegistryAddress.empty())
            {
                settings[U("registry_address")] = web::json::value::string(us(config.nmosRegistryAddress));
                settings[U("registration_port")] = config.nmosRegistryPort;
                settings[U("query_port")] = config.nmosQueryPort;
            }
            nodeModel.settings = settings;
            nmos::insert_node_default_settings(nodeModel.settings);
            logModel.settings = nodeModel.settings;
            logModel.level = nmos::fields::logging_level(logModel.settings);

            auto implementation =
                nmos::experimental::node_implementation()
                    .on_parse_transport_file([](nmos::resource const&, nmos::resource const&, utility::string_t const&, utility::string_t const&,
                                                 slog::base_gate&) -> web::json::value { throw std::runtime_error("MXL does not use a transport file"); })
                    .on_resolve_auto([&config](nmos::resource const& resource, nmos::resource const&, web::json::value& params) {
                        if (!params.is_array() || params.size() == 0)
                        {
                            return;
                        }
                        auto& leg = params.at(0);
                        nmos::details::resolve_auto(leg, U("mxl_domain_id"), [&config] { return web::json::value::string(us(config.mxlOutputDomainId)); });
                        if (resource.type == nmos::types::sender && resource.data.has_field(U("flow_id")))
                        {
                            auto const flow = resource.data.at(U("flow_id"));
                            nmos::details::resolve_auto(leg, U("mxl_flow_id"), [flow] { return flow; });
                        }
                        else
                        {
                            nmos::details::resolve_auto(leg, U("mxl_flow_id"), [] { return web::json::value::null(); });
                        }
                    })
                    .on_set_transportfile([](nmos::resource const&, nmos::resource const&, web::json::value& transportFile) { transportFile = web::json::value::null(); })
                    .on_connection_activated([this](nmos::resource const& resource, nmos::resource const& connection) {
                        if (resource.type != nmos::types::receiver || !connection.data.has_field(U("active")))
                        {
                            return;
                        }
                        auto const id = su(connection.id);
                        auto const& active = connection.data.at(U("active"));
                        bool const enable = active.has_field(U("master_enable")) && active.at(U("master_enable")).is_boolean() && active.at(U("master_enable")).as_bool();
                        FlowRoute route;
                        route.active = enable;
                        if (active.has_field(U("transport_params")) && active.at(U("transport_params")).is_array() && active.at(U("transport_params")).size() > 0)
                        {
                            auto const& params = active.at(U("transport_params")).at(0);
                            if (params.has_field(U("mxl_domain_id")) && params.at(U("mxl_domain_id")).is_string())
                            {
                                route.domainId = su(params.at(U("mxl_domain_id")).as_string());
                            }
                            if (params.has_field(U("mxl_flow_id")) && params.at(U("mxl_flow_id")).is_string())
                            {
                                route.flowId = su(params.at(U("mxl_flow_id")).as_string());
                            }
                        }
                        if (active.has_field(U("sender_id")) && active.at(U("sender_id")).is_string())
                        {
                            route.senderId = su(active.at(U("sender_id")).as_string());
                        }
                        auto& svc = impl_->service;
                        int receiver = -1;
                        if (id == svc.ids().videoReceiver)
                        {
                            receiver = 0;
                        }
                        for (int n = 1; n <= kAudioReceivers; ++n)
                        {
                            if (id == svc.ids().audioReceiver(n))
                            {
                                receiver = n;
                            }
                        }
                        if (receiver >= 0)
                        {
                            svc.setRoute(receiver, route);
                        }
                        log::info("nmos_activation", {{"id", id}, {"receiver", receiver == 0 ? "video" : "audio " + std::to_string(receiver)},
                                                         {"domain", route.domainId}, {"flow", route.flowId}, {"enable", enable ? "true" : "false"}});
                    });

            auto server = nmos::experimental::make_node_server(nodeModel, implementation, logModel, gate);
            server.thread_functions.push_back([this, &nodeModel, &config, &ids] {
                auto& svc = impl_->service;
                auto lock = nodeModel.write_lock();
                auto const clocks = web::json::value_of({nmos::make_internal_clock(nmos::clock_names::clk0)});
                auto const interfaces = nmos::experimental::node_interfaces(nmos::get_host_interfaces(nodeModel.settings));
                auto const nodeLabel = config.nmosLabel.empty() ? config.hostId : config.nmosLabel;
                auto node = nmos::make_node(us(ids.node), clocks, nmos::make_node_interfaces(interfaces), nodeModel.settings);
                node.data[U("label")] = web::json::value::string(us(nodeLabel));
                node.data[U("description")] = web::json::value::string(U("mxl-encoder"));
                applyPlatformTags(node, config.nmosTagsJson);
                nmos::insert_resource(nodeModel.node_resources, std::move(node));
                auto device = nmos::make_device(us(ids.device), us(ids.node), {}, {}, nodeModel.settings);
                device.data[U("label")] = web::json::value::string(us(svc.document().name));
                device.data[U("description")] = web::json::value::string(U("mxl-encoder"));
                applyPlatformTags(device, config.nmosTagsJson);
                nmos::insert_resource(nodeModel.node_resources, std::move(device));

                std::map<std::string, Published> published; // "video" | "audio:<id>"
                std::string receiverName;
                std::uint64_t seenGeneration = 0;

                auto eraseStream = [&](Published const& item) {
                    nmos::erase_resource(nodeModel.connection_resources, us(item.ids.sender));
                    nmos::erase_resource(nodeModel.node_resources, us(item.ids.sender));
                    nmos::erase_resource(nodeModel.node_resources, us(item.ids.flow));
                    nmos::erase_resource(nodeModel.node_resources, us(item.ids.source));
                };

                auto sync = [&] {
                    auto const document = svc.document();
                    auto const domainId = config.mxlOutputDomainId;
                    std::vector<std::string> receiverIds;
                    // Receivers: their labels follow the encoder name.
                    if (receiverName != document.name)
                    {
                        auto upsertReceiver = [&](std::string const& id, std::string const& text, bool video, int index) {
                            if (nmos::find_resource(nodeModel.node_resources, us(id)) != nodeModel.node_resources.end())
                            {
                                nmos::modify_resource(nodeModel.node_resources, us(id), [&](nmos::resource& resource) {
                                    label(resource, text);
                                    resource.data[U("version")] = web::json::value::string(nmos::make_version());
                                });
                                return;
                            }
                            auto receiver = video ? nmos::make_receiver(us(id), us(ids.device), nmos::transports::mxl, {}, nmos::formats::video,
                                                        {nmos::media_types::video_v210}, nodeModel.settings)
                                                  : nmos::make_receiver(us(id), us(ids.device), nmos::transports::mxl, {}, nmos::formats::audio,
                                                        {nmos::media_types::audio_float32}, nodeModel.settings);
                            label(receiver, text);
                            tagGroup(receiver, document.name, video ? "Video in" : "Audio in " + text.substr(text.rfind(' ') + 1));
                            tag(receiver, "urn:x-lm:internal", {"true"});
                            // A receiver the service reads already (activated before a handover:
                            // the old version's IS-05 state, from its snapshot) shows it.
                            auto const route = svc.route(index);
                            bool const restored = route.active && !route.flowId.empty();
                            if (restored && !route.senderId.empty())
                            {
                                nmos::set_resource_subscription(receiver, true, us(route.senderId), nmos::tai_now());
                            }
                            nmos::insert_resource(nodeModel.node_resources, std::move(receiver));
                            auto connection = nmos::make_connection_mxl_receiver(us(id), {});
                            connection.data[U("active")][U("master_enable")] = web::json::value::boolean(restored);
                            if (restored)
                            {
                                connection.data[U("active")][U("sender_id")] =
                                    route.senderId.empty() ? web::json::value::null() : web::json::value::string(us(route.senderId));
                                connection.data[U("active")][U("transport_params")][0][U("mxl_domain_id")] = web::json::value::string(us(route.domainId));
                                connection.data[U("active")][U("transport_params")][0][U("mxl_flow_id")] = web::json::value::string(us(route.flowId));
                            }
                            nmos::insert_resource(nodeModel.connection_resources, std::move(connection));
                        };
                        upsertReceiver(ids.videoReceiver, document.name + " video", true, 0);
                        for (int n = 1; n <= kAudioReceivers; ++n)
                        {
                            upsertReceiver(ids.audioReceiver(n), document.name + " audio " + std::to_string(n), false, n);
                        }
                        receiverName = document.name;
                    }
                    receiverIds.push_back(ids.videoReceiver);
                    for (int n = 1; n <= kAudioReceivers; ++n)
                    {
                        receiverIds.push_back(ids.audioReceiver(n));
                    }

                    // Streams.
                    std::map<std::string, std::pair<std::string, std::function<void(StreamIds const&)>>> wanted;
                    if (document.video)
                    {
                        auto const v = *document.video;
                        auto const signature = document.name + "|" + videoJson(v, false);
                        wanted["video"] = {signature, [&, v](StreamIds const& s) {
                                               auto const format = targetFormat(v);
                                               nmos::rational const rate{format.rate.num, format.rate.den};
                                               auto const interlace = format.interlaced ? nmos::interlace_modes::interlaced_tff : nmos::interlace_modes::progressive;
                                               auto const text = document.name + " video";
                                               auto source = nmos::make_video_source(us(s.source), us(ids.device), rate, nodeModel.settings);
                                               label(source, text);
                                               tagGroup(source, document.name, "Video");
                                               nmos::insert_resource(nodeModel.node_resources, std::move(source));
                                               auto flow = nmos::make_coded_video_flow(us(s.flow), us(s.source), us(ids.device), rate, static_cast<unsigned>(v.width),
                                                   static_cast<unsigned>(v.height), interlace, nmos::colorspaces::BT709, nmos::transfer_characteristics::SDR,
                                                   nmos::media_type{us(v.codec == "hevc" ? "video/H265" : "video/H264")}, nodeModel.settings);
                                               label(flow, text);
                                               flow.data[U("bit_rate")] = static_cast<std::int64_t>(v.bitrate / 1000);
                                               tag(flow, coded::kCodedTag, {videoCodedTag(v)});
                                               tagGroup(flow, document.name, "Video");
                                               nmos::insert_resource(nodeModel.node_resources, std::move(flow));
                                               auto sender = nmos::make_sender(us(s.sender), us(s.flow), nmos::transports::mxl, us(ids.device), utility::string_t{},
                                                   std::vector<utility::string_t>{}, nodeModel.settings);
                                               label(sender, text);
                                               tagGroup(sender, document.name, "Video");
                                               tag(sender, "urn:x-lm:internal", {"true"});
                                               tag(sender, "urn:x-lm:coded-stream/v1.0", {"video"});
                                               nmos::insert_resource(nodeModel.node_resources, std::move(sender));
                                               auto connection = nmos::make_connection_mxl_sender(us(s.sender), us(domainId), us(s.flow));
                                               connection.data[U("active")][U("master_enable")] = web::json::value::boolean(true);
                                               connection.data[U("active")][U("transport_params")][0][U("mxl_domain_id")] = web::json::value::string(us(domainId));
                                               connection.data[U("active")][U("transport_params")][0][U("mxl_flow_id")] = web::json::value::string(us(s.flow));
                                               nmos::insert_resource(nodeModel.connection_resources, std::move(connection));
                                           }};
                    }
                    for (auto const& track : document.audioTracks)
                    {
                        auto const signature = document.name + "|" + trackJson(track, false);
                        wanted["audio:" + track.id] = {signature, [&, track](StreamIds const& s) {
                                                           auto const text = document.name + " audio " + track.id;
                                                           int const channels = trackChannels(track.layout);
                                                           std::vector<nmos::channel> list;
                                                           for (int i = 0; i < channels; ++i)
                                                           {
                                                               list.push_back({us(track.label.empty() ? "Ch" + std::to_string(i + 1) : track.label + " " + std::to_string(i + 1)),
                                                                   nmos::channel_symbols::Undefined(static_cast<unsigned>(i + 1))});
                                                           }
                                                           auto source = nmos::make_audio_source(us(s.source), us(ids.device), nmos::rational{48000, 1}, list, nodeModel.settings);
                                                           label(source, text);
                                                           tagGroup(source, document.name, "Audio " + track.id);
                                                           nmos::insert_resource(nodeModel.node_resources, std::move(source));
                                                           auto flow = nmos::make_coded_audio_flow(us(s.flow), us(s.source), us(ids.device), nmos::rational{48000, 1},
                                                               nmos::media_type{us(audioMediaType(track.codec))}, nodeModel.settings);
                                                           label(flow, text);
                                                           flow.data[U("bit_rate")] = static_cast<std::int64_t>(trackBitrate(track) / 1000);
                                                           tag(flow, coded::kCodedTag, {audioCodedTag(track)});
                                                           tagGroup(flow, document.name, "Audio " + track.id);
                                                           nmos::insert_resource(nodeModel.node_resources, std::move(flow));
                                                           auto sender = nmos::make_sender(us(s.sender), us(s.flow), nmos::transports::mxl, us(ids.device),
                                                               utility::string_t{}, std::vector<utility::string_t>{}, nodeModel.settings);
                                                           label(sender, text);
                                                           tagGroup(sender, document.name, "Audio " + track.id);
                                                           tag(sender, "urn:x-lm:internal", {"true"});
                                                           tag(sender, "urn:x-lm:coded-stream/v1.0", {"audio:" + track.id});
                                                           nmos::insert_resource(nodeModel.node_resources, std::move(sender));
                                                           auto connection = nmos::make_connection_mxl_sender(us(s.sender), us(domainId), us(s.flow));
                                                           connection.data[U("active")][U("master_enable")] = web::json::value::boolean(true);
                                                           connection.data[U("active")][U("transport_params")][0][U("mxl_domain_id")] = web::json::value::string(us(domainId));
                                                           connection.data[U("active")][U("transport_params")][0][U("mxl_flow_id")] = web::json::value::string(us(s.flow));
                                                           nmos::insert_resource(nodeModel.connection_resources, std::move(connection));
                                                       }};
                    }
                    for (auto it = published.begin(); it != published.end();)
                    {
                        auto const want = wanted.find(it->first);
                        if (want == wanted.end() || want->second.first != it->second.signature)
                        {
                            eraseStream(it->second);
                            it = published.erase(it);
                        }
                        else
                        {
                            ++it;
                        }
                    }
                    std::vector<std::string> senderIds;
                    for (auto const& [key, item] : wanted)
                    {
                        StreamIds const s = key == "video" ? ids.video() : ids.audio(key.substr(6));
                        if (published.find(key) == published.end())
                        {
                            item.second(s);
                            published[key] = {item.first, s};
                        }
                        senderIds.push_back(s.sender);
                    }
                    auto senders = web::json::value::array();
                    auto receivers = web::json::value::array();
                    for (auto const& id : senderIds)
                    {
                        web::json::push_back(senders, web::json::value::string(us(id)));
                    }
                    for (auto const& id : receiverIds)
                    {
                        web::json::push_back(receivers, web::json::value::string(us(id)));
                    }
                    auto const deviceIt = nmos::find_resource(nodeModel.node_resources, us(ids.device));
                    if (deviceIt != nodeModel.node_resources.end() &&
                        (deviceIt->data.at(U("senders")) != senders || deviceIt->data.at(U("receivers")) != receivers ||
                            su(deviceIt->data.at(U("label")).as_string()) != document.name))
                    {
                        nmos::modify_resource(nodeModel.node_resources, us(ids.device), [&](nmos::resource& resource) {
                            resource.data[U("senders")] = senders;
                            resource.data[U("receivers")] = receivers;
                            resource.data[U("label")] = web::json::value::string(us(document.name));
                            resource.data[U("version")] = web::json::value::string(nmos::make_version());
                        });
                    }
                };
                sync();
                seenGeneration = svc.generation();
                nodeModel.notify();
                impl_->running.store(true);
                while (!nodeModel.shutdown)
                {
                    nodeModel.wait_for(lock, bst::chrono::milliseconds(250), [&] { return nodeModel.shutdown; });
                    if (nodeModel.shutdown)
                    {
                        break;
                    }
                    if (svc.generation() != seenGeneration)
                    {
                        seenGeneration = svc.generation();
                        sync();
                        nodeModel.notify();
                    }
                }
            });
            nmos::server_guard guard(server);
            while (!impl_->running.load() && impl_->error.empty())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            while (impl_->running.load())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            if (!config.nmosRegistryAddress.empty())
            {
                auto const status = httpDelete(config.nmosRegistryAddress, config.nmosRegistryPort, "/x-nmos/registration/v1.3/resource/nodes/" + ids.node, 2000);
                log::info("nmos_deregister", {{"status", std::to_string(status)}});
            }
            {
                auto lock = nodeModel.write_lock();
                nodeModel.shutdown = true;
                nodeModel.notify();
            }
        }
        catch (std::exception const& ex)
        {
            impl_->error = ex.what();
            impl_->running.store(false);
            log::error("nmos_node_failed", {{"error", ex.what()}});
        }
    });
    for (int i = 0; i < 100 && !impl_->running.load() && impl_->error.empty(); ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!impl_->error.empty())
    {
        throw std::runtime_error(impl_->error);
    }
}

void EncoderNode::stop()
{
    impl_->running.store(false);
    if (impl_->thread.joinable())
    {
        impl_->thread.join();
    }
}
#endif
} // namespace srtgw::encoder
