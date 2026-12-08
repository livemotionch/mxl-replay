#include "ops/api.hpp"

#include "config/config.hpp"
#include "ops/httpserver.hpp"
#include "util/json.hpp"
#include "util/logging.hpp"
#include "version.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

// The HTTP API (SPECIFICATION.md §14.10): health, metrics, the sync socket, the state read; every command and the
// reads that stay under /api/v2 (ops/api_v2.cpp). /api/v1, its events WebSocket and the web UIs went in 1.8.7-lm.15.
namespace replay
{
namespace
{
std::string queryValue(std::string const& query, std::string const& key)
{
    std::size_t start = 0;
    while (start <= query.size())
    {
        auto const end = std::min(query.find('&', start), query.size());
        auto const item = query.substr(start, end - start);
        if (item.rfind(key + "=", 0) == 0)
        {
            // application/x-www-form-urlencoded: %XX and '+'.
            std::string value;
            for (std::size_t i = key.size() + 1; i < item.size(); ++i)
            {
                if (item[i] == '+')
                {
                    value.push_back(' ');
                }
                else if (item[i] == '%' && i + 2 < item.size() && std::isxdigit(static_cast<unsigned char>(item[i + 1])) != 0 &&
                         std::isxdigit(static_cast<unsigned char>(item[i + 2])) != 0)
                {
                    value.push_back(static_cast<char>(std::stoi(item.substr(i + 1, 2), nullptr, 16)));
                    i += 2;
                }
                else
                {
                    value.push_back(item[i]);
                }
            }
            return value;
        }
        start = end + 1;
    }
    return {};
}

HttpResponse json(int status, std::string body)
{
    HttpResponse response;
    response.status = status;
    response.contentType = "application/json";
    response.body = std::move(body);
    return response;
}

HttpResponse v2Error(Engine& engine, int status, std::string const& code, std::string const& message)
{
    return v2ErrorResponse(engine, status, code, message);
}
} // namespace

std::string nmosJson(Engine& engine)
{
    auto const& cfg = engine.config();
    auto const& ids = engine.ids();
    std::ostringstream out;
    out << "{\"node_id\":\"" << ids.node << "\",\"device_id\":\"" << ids.device << "\",\"node_label\":\"" << jsonEscape(nodeLabel(cfg))
        << "\",\"device_label\":\"" << jsonEscape(deviceLabel(cfg)) << "\",\"host_address\":\"" << jsonEscape(cfg.nmosHostAddress)
        << "\",\"nmos_port\":" << cfg.nmosPort << ",\"registry\":\""
        << (cfg.nmosRegistryAddress.empty() ? std::string{} : jsonEscape(cfg.nmosRegistryAddress) + ":" + std::to_string(cfg.nmosRegistryPort))
        << "\",\"receivers\":[";
    bool first = true;
    auto const receiver = [&](CameraConfig const& camera, int phase, bool video) {
        auto const route = engine.route(camera.index, phase, video);
        out << (first ? "" : ",") << "{\"camera\":" << camera.index << ",\"label\":\"" << jsonEscape(camera.label) << "\",\"kind\":\""
            << (video ? "video" : "audio") << "\",\"phase\":" << phase << ",\"id\":\""
            << (video ? ids.videoReceiver(camera.index, phase) : ids.audioReceiver(camera.index)) << "\",\"active\":" << (route.active ? "true" : "false")
            << ",\"state\":\"" << jsonEscape(route.state) << "\",\"sender_id\":\"" << jsonEscape(route.senderId) << "\",\"flow_id\":\""
            << jsonEscape(route.flowId) << "\",\"domain_id\":\"" << jsonEscape(route.domainId) << "\"}";
        first = false;
    };
    for (auto const& camera : cfg.cameras)
    {
        for (int phase = 1; phase <= camera.phases; ++phase)
        {
            receiver(camera, phase, true);
        }
        receiver(camera, 1, false);
    }
    out << "],\"senders\":[";
    for (std::size_t i = 0; i < cfg.channelList.size(); ++i)
    {
        auto const& channel = cfg.channelList[i];
        out << (i > 0 ? "," : "") << "{\"channel\":" << channel.index << ",\"label\":\"" << jsonEscape(channel.label) << "\",\"video_sender\":\""
            << ids.videoSender(channel.index) << "\",\"video_flow\":\"" << ids.videoFlow(channel.index, cfg.format.token()) << "\",\"audio_sender\":\""
            << ids.audioSender(channel.index) << "\",\"audio_flow\":\"" << ids.audioFlow(channel.index) << "\",\"data_sender\":\""
            << ids.dataSender(channel.index) << "\",\"data_flow\":\"" << ids.dataFlow(channel.index, cfg.format.token()) << "\"}";
    }
    // The operators' multiviews (OP<n>_MULTIVIEW, docs/plans/multiview.md §3).
    out << "],\"multiview_senders\":[";
    first = true;
    for (auto const& op : cfg.operators.list())
    {
        if (op.multiview)
        {
            out << (first ? "" : ",") << "{\"operator\":" << op.index << ",\"label\":\"" << jsonEscape(op.label + " Multiview") << "\",\"video_sender\":\""
                << ids.multiviewSender(op.index) << "\",\"video_flow\":\"" << ids.multiviewFlow(op.index, cfg.format.token()) << "\"}";
            first = false;
        }
    }
    out << "],\"domain_id\":\"" << jsonEscape(cfg.outputDomainId) << "\"}";
    return out.str();
}

HttpResponse handleApi(Engine& engine, HttpRequest const& request)
{
    auto const& path = request.path;
    auto const& method = request.method;
    if (path == "/livez")
    {
        return json(200, "{\"status\":\"ok\"}");
    }
    // The retained segments are indexed after HTTP starts; until then only /livez works.
    if (!engine.bufferReady())
    {
        if (path.rfind("/api/v2/", 0) == 0)
        {
            return v2Error(engine, 503, "not_ready", "the buffer is being indexed");
        }
        return json(503, "{\"status\":\"indexing\"}");
    }
    if (path == "/readyz")
    {
        auto const& cfg = engine.config();
        if (cfg.nmosEnable && !cfg.nmosRegistryAddress.empty())
        {
            auto const query = "/x-nmos/query/v1.3/nodes/" + engine.ids().node;
            if (httpGetStatus(cfg.nmosQueryAddress, cfg.nmosQueryPort, query, 500) != 200)
            {
                return json(503, "{\"status\":\"registering\"}");
            }
        }
        return json(200, "{\"status\":\"ready\"}");
    }
    if (path == "/metrics")
    {
        HttpResponse response;
        response.contentType = "text/plain; version=0.0.4";
        engine.updateMetrics();
        auto& metrics = engine.metrics();
        metrics.set("free_bytes", {}, static_cast<double>(engine.freeBytes()));
        metrics.set("storage_measured_bytes_per_second", {}, engine.storageBytesPerSecond());
        response.body = metrics.render();
        return response;
    }
    if (path == "/" && (method.empty() || method == "GET"))
    {
        HttpResponse response;
        response.contentType = "text/plain; charset=utf-8";
        response.body = std::string("mxl-replay ") + REPLAY_VERSION + ": API at /api/v2\n";
        return response;
    }
    // Instance sync (SPECIFICATION.md §14.3): the WebSocket; a plain GET says which protocols it speaks.
    if (path == "/api/v2/sync")
    {
        if (!method.empty() && method != "GET")
        {
            return v2Error(engine, 405, "bad_request", "GET only");
        }
        auto const upgrade = request.headers.find("upgrade");
        std::string value = upgrade == request.headers.end() ? std::string{} : upgrade->second;
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (value != "websocket")
        {
            return json(426, "{\"proto\":[1]}");
        }
        if (!engine.syncHub().running())
        {
            return v2Error(engine, 503, "not_ready", "sync is not running");
        }
        HttpResponse response;
        response.websocket = true;
        response.upgrade = [&engine](int fd, std::string leftover) { engine.syncHub().attach(fd, std::move(leftover)); };
        return response;
    }
    // The snapshot as a plain read (SPECIFICATION.md §14.7).
    if (path == "/api/v2/state" && (method.empty() || method == "GET"))
    {
        auto& store = engine.syncStore();
        sync::Mask mask = sync::kAll;
        if (auto const c = queryValue(request.query, "c"); !c.empty())
        {
            mask = 0;
            std::stringstream names(c);
            std::string name;
            while (std::getline(names, name, ','))
            {
                auto const index = store.collectionIndex(name);
                if (index < 0)
                {
                    return v2Error(engine, 400, "bad_request", "unknown collection " + name);
                }
                mask |= sync::Mask{1} << index;
            }
        }
        auto const streams = engine.syncStreams();
        std::vector<bool> motion(streams.size(), false);
        if (auto const m = queryValue(request.query, "motion"); !m.empty())
        {
            if (m == "1")
            {
                motion.assign(streams.size(), true);
            }
            else
            {
                std::stringstream names(m);
                std::string name;
                while (std::getline(names, name, ','))
                {
                    auto const it = std::find_if(streams.begin(), streams.end(), [&](sync::Stream const& s) { return s.name == name; });
                    if (it == streams.end())
                    {
                        return v2Error(engine, 400, "bad_request", "unknown stream " + name);
                    }
                    motion[static_cast<std::size_t>(it - streams.begin())] = true;
                }
            }
        }
        return json(200, engine.syncStateJson(mask, motion));
    }
    if (path.rfind("/api/v2/state/", 0) == 0 && (method.empty() || method == "GET"))
    {
        auto const rest = path.substr(std::string("/api/v2/state/").size());
        auto const slash = rest.find('/');
        auto& store = engine.syncStore();
        auto const collection = store.collectionIndex(rest.substr(0, slash));
        if (slash == std::string::npos || collection < 0)
        {
            return v2Error(engine, 404, "not_found", "unknown collection");
        }
        engine.commitSync();
        std::lock_guard lock{store.mutex()};
        auto const entity = store.entityLocked(collection, rest.substr(slash + 1));
        auto const head = "\"epoch\":\"" + store.epochLocked() + "\",\"rev\":" + std::to_string(store.revLocked());
        if (entity.empty())
        {
            return json(404, "{\"error\":{\"code\":\"not_found\",\"message\":\"no such entity\"}," + head + "}");
        }
        return json(200, "{" + head + ",\"entity\":" + entity + "}");
    }
    if (path.rfind("/api/v2/", 0) == 0)
    {
        auto response = handleApiV2(engine, request);
        // A command (cue, play, speed, angle, mode) starts the flows of its next grains now, not at the next grain.
        if (!method.empty() && method != "GET")
        {
            engine.planFlows();
        }
        return response;
    }
    // No compatibility with /api/v1 (SPECIFICATION.md §14): a client of the old API gets 404.
    return v2Error(engine, 404, "not_found", "not found (the API is at /api/v2)");
}

void logUploadStarted(HttpRequest const& request, std::uint64_t bytes)
{
    auto const type = request.headers.find("content-type");
    logInfo("upload_started", {{"name", queryValue(request.query, "name")}, {"bytes", std::to_string(bytes)},
                                  {"content_type", type == request.headers.end() ? std::string{} : type->second}});
}

void logUploadFailed(HttpRequest const& request, std::uint64_t bytes, int status, std::string const& reason)
{
    logWarn("upload_failed", {{"name", queryValue(request.query, "name")}, {"bytes", std::to_string(bytes)}, {"http_status", std::to_string(status)},
                                 {"reason", reason}});
}
} // namespace replay
