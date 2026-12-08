#include "ops/preview.hpp"

#include "nmos/ids.hpp"
#include "util/logging.hpp"
#include "version.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace replay
{
namespace
{
std::string quote(std::string const& text)
{
    return "\"" + jsonEscape(text) + "\"";
}
} // namespace

PreviewPlan previewPlan(Config const& cfg)
{
    PreviewPlan plan;
    plan.webrtc = cfg.previewMode == "webrtc";
    plan.ownMediamtx = plan.webrtc && cfg.previewPublishUrl.empty();
    plan.path = cfg.previewPathPrefix + "/mosaic";
    plan.publishBase = cfg.previewPublishUrl.empty() ? "rtsp://127.0.0.1:" + std::to_string(cfg.mediamtxRtspPort) : cfg.previewPublishUrl;
    plan.publishUrl = plan.publishBase + "/" + plan.path;
    if (plan.webrtc && cfg.previewMultiviewStreams)
    {
        auto const [width, height] = multiviewStreamSize(cfg.format.width, cfg.format.height, cfg.previewMultiviewMaxHeight);
        for (auto const& op : cfg.operators.list())
        {
            if (op.multiview)
            {
                MultiviewStreamPlan stream;
                stream.op = op.index;
                stream.path = cfg.previewPathPrefix + "/multiview-" + std::to_string(op.index);
                stream.publishUrl = plan.publishBase + "/" + stream.path;
                stream.width = width;
                stream.height = height;
                plan.multiview.push_back(std::move(stream));
            }
        }
    }
    if (plan.webrtc)
    {
        if (cfg.previewOperatorMosaic)
        {
            for (auto const& op : cfg.operators.list())
            {
                PreviewPlan::OperatorMosaicPlan mosaic;
                mosaic.op = op.index;
                mosaic.path = cfg.previewPathPrefix + "/mosaic-op" + std::to_string(op.index);
                mosaic.publishUrl = plan.publishBase + "/" + mosaic.path;
                plan.operatorMosaics.push_back(std::move(mosaic));
            }
        }
        if (!plan.operatorMosaics.empty())
        {
            // Readers that know one mosaic only get operator 1's.
            plan.path = plan.operatorMosaics.front().path;
            plan.publishUrl = plan.operatorMosaics.front().publishUrl;
        }
    }
    if (plan.webrtc && cfg.previewMosaicOutput == "mxl")
    {
        plan.mxl = true;
        plan.ownMediamtx = false;
        plan.multiview.clear();
        if (plan.operatorMosaics.empty())
        {
            plan.mxlMosaics.push_back(0);
        }
        for (auto const& mosaic : plan.operatorMosaics)
        {
            plan.mxlMosaics.push_back(mosaic.op);
        }
        auto const layout = mosaicLayout(cfg);
        plan.mxlFormat.width = layout.width;
        plan.mxlFormat.height = layout.height;
        plan.mxlFormat.rateNum = cfg.format.rateNum;
        plan.mxlFormat.rateDen = cfg.format.rateDen * mosaicStep(cfg);
        plan.mxlFormat.interlaced = false;
    }
    return plan;
}

std::string mosaicSenderLabel(Config const& cfg, int op)
{
    if (op != 0)
    {
        for (auto const& o : cfg.operators.list())
        {
            if (o.index == op)
            {
                return o.label + " Mosaic";
            }
        }
        return "Operator " + std::to_string(op) + " Mosaic";
    }
    return (cfg.nmosLabel.empty() ? std::string("Replay") : cfg.nmosLabel) + " Mosaic";
}

std::pair<int, int> multiviewStreamSize(int width, int height, int maxHeight)
{
    if (width <= 0 || height <= 0 || maxHeight <= 0)
    {
        return {0, 0};
    }
    double const scale = std::min({1.0, maxHeight * 16.0 / 9.0 / width, static_cast<double>(maxHeight) / height});
    auto const even = [scale](int size) { return std::max(2, static_cast<int>(size * scale + 0.5) & ~1); };
    return {even(width), even(height)};
}

std::string previewWhepUrl(Config const& cfg, std::string const& path)
{
    auto const base = cfg.previewWhepUrl.empty() ? "http://" + cfg.nmosHostAddress + ":" + std::to_string(cfg.mediamtxWhepPort) : cfg.previewWhepUrl;
    return base + "/" + path + "/whep";
}

std::string previewHlsUrl(Config const& cfg, std::string const& path)
{
    auto const base = cfg.previewHlsUrl.empty() ? "http://" + cfg.nmosHostAddress + ":" + std::to_string(cfg.mediamtxHlsPort) : cfg.previewHlsUrl;
    return base + "/" + path + "/index.m3u8";
}

std::string previewWhepUrl(Config const& cfg)
{
    return previewWhepUrl(cfg, previewPlan(cfg).path);
}

std::string previewHlsUrl(Config const& cfg)
{
    return previewHlsUrl(cfg, previewPlan(cfg).path);
}

MosaicLayout mosaicLayout(Config const& cfg)
{
    std::vector<std::string> channels;
    std::vector<std::string> cameras;
    for (auto const& channel : cfg.channelList)
    {
        channels.push_back(channel.label);
    }
    for (auto const& camera : cfg.cameras)
    {
        cameras.push_back(camera.label);
    }
    return mosaicLayout(channels, cameras, cfg.previewMosaicScale);
}

int mosaicStep(Config const& cfg)
{
    int step = 1;
    while (static_cast<double>(cfg.format.rateNum) / (static_cast<double>(cfg.format.rateDen) * step) > 30.5)
    {
        ++step;
    }
    return step;
}

std::string renderMediamtxConfig(Config const& cfg)
{
    std::string yml;
    yml += "logLevel: warn\n";
    yml += "api: false\n";
    yml += "metrics: false\n";
    yml += "pprof: false\n";
    yml += "playback: false\n";
    yml += "rtsp: true\n";
    yml += "rtspAddress: 127.0.0.1:" + std::to_string(cfg.mediamtxRtspPort) + "\n";
    // TCP only: without UDP, MediaMTX binds no RTP/RTCP ports (8000/8001 in every instance).
    yml += "rtspTransports: [tcp]\n";
    yml += "rtmp: false\n";
    yml += "srt: false\n";
    yml += "moq: false\n";
    yml += "hls: true\n";
    yml += "hlsAddress: :" + std::to_string(cfg.mediamtxHlsPort) + "\n";
    yml += "hlsAllowOrigins: [\"*\"]\n";
    yml += "hlsVariant: lowLatency\n";
    yml += "hlsSegmentDuration: 1s\n";
    yml += "hlsPartDuration: 200ms\n";
    yml += "webrtc: true\n";
    yml += "webrtcAddress: :" + std::to_string(cfg.mediamtxWhepPort) + "\n";
    yml += "webrtcAllowOrigins: [\"*\"]\n";
    yml += "webrtcLocalUDPAddress: :" + std::to_string(cfg.mediamtxIcePort) + "\n";
    yml += "webrtcLocalTCPAddress: :" + std::to_string(cfg.mediamtxIcePort) + "\n";
    yml += cfg.nmosHostAddress.empty() ? "webrtcAdditionalHosts: []\n" : "webrtcAdditionalHosts: [\"" + cfg.nmosHostAddress + "\"]\n";
    yml += "webrtcICEServers2: []\n";
    yml += "pathDefaults:\n";
    yml += "  source: publisher\n";
    yml += "paths:\n";
    yml += "  all_others:\n";
    return yml;
}

std::string previewStatusJson(Config const& cfg, PreviewStatus const& status, bool frames)
{
    auto const count = [&](std::uint64_t n) { return frames ? ",\"frames\":" + std::to_string(n) : std::string{}; };
    auto const plan = previewPlan(cfg);
    std::ostringstream out;
    out << "{\"mode\":" << quote(cfg.previewMode);
    if (plan.webrtc)
    {
        out << ",\"publish\":" << quote(plan.ownMediamtx ? "own" : "shared") << ",\"publish_url\":" << quote(plan.publishBase)
            << ",\"path_prefix\":" << quote(cfg.previewPathPrefix) << ",\"path\":" << quote(plan.path) << ",\"state\":" << quote(status.state)
            << ",\"error\":" << quote(status.error) << ",\"encoder\":" << quote(status.encoder) << count(status.frames);
        if (plan.ownMediamtx)
        {
            out << ",\"mediamtx\":{\"running\":" << (status.mediamtxRunning ? "true" : "false") << ",\"restarts\":" << status.mediamtxRestarts << "}";
        }
        // The mosaic, then each operator's multiview.
        out << ",\"streams\":[{\"kind\":\"mosaic\",\"path\":" << quote(plan.path) << ",\"state\":" << quote(status.state)
            << ",\"error\":" << quote(status.error) << ",\"encoder\":" << quote(status.encoder) << count(status.frames) << "}";
        for (auto const& stream : plan.multiview)
        {
            PreviewStatus::Stream shown;
            for (auto const& s : status.multiview)
            {
                if (s.op == stream.op)
                {
                    shown = s;
                }
            }
            out << ",{\"kind\":\"multiview\",\"operator\":" << stream.op << ",\"path\":" << quote(stream.path) << ",\"state\":" << quote(shown.state)
                << ",\"error\":" << quote(shown.error) << ",\"encoder\":" << quote(shown.encoder) << count(shown.frames)
                << ",\"width\":" << stream.width << ",\"height\":" << stream.height << "}";
        }
        for (auto const& mosaic : plan.operatorMosaics)
        {
            PreviewStatus::Stream shown;
            for (auto const& s : status.operatorMosaics)
            {
                if (s.op == mosaic.op)
                {
                    shown = s;
                }
            }
            out << ",{\"kind\":\"operator-mosaic\",\"operator\":" << mosaic.op << ",\"path\":" << quote(mosaic.path) << ",\"state\":" << quote(shown.state)
                << ",\"error\":" << quote(shown.error) << ",\"encoder\":" << quote(shown.encoder) << count(shown.frames) << "}";
        }
        out << "]";
    }
    out << "}";
    return out.str();
}

std::string previewMapJson(Config const& cfg)
{
    auto const layout = mosaicLayout(cfg);
    double const fps = static_cast<double>(cfg.format.rateNum) / (static_cast<double>(cfg.format.rateDen) * mosaicStep(cfg));
    std::ostringstream out;
    auto const plan = previewPlan(cfg);
    out << "{\"mode\":" << quote(cfg.previewMode) << ",\"output\":" << quote(plan.mxl ? "mxl" : cfg.previewMode == "webrtc" ? "webrtc" : "none")
        << ",\"width\":" << layout.width << ",\"height\":" << layout.height << ",\"fps\":" << fps
        << ",\"path\":" << quote(previewPlan(cfg).path) << ",\"whep\":" << quote(previewWhepUrl(cfg)) << ",\"hls\":" << quote(previewHlsUrl(cfg))
        << ",\"public\":{\"whep\":" << (cfg.previewWhepUrl.empty() ? "false" : "true") << ",\"hls\":" << (cfg.previewHlsUrl.empty() ? "false" : "true")
        << "}";
    // PREVIEW_MOSAIC_OUTPUT=mxl: the mosaics are MXL senders (play them through the platform's preview service);
    // `sender` and `flow` are the shared mosaic's NMOS ids, each operator's below.
    if (plan.mxl)
    {
        auto const ids = makeNmosIds(cfg.nmosSeed);
        bool const shared = std::find(plan.mxlMosaics.begin(), plan.mxlMosaics.end(), 0) != plan.mxlMosaics.end();
        int const first = plan.mxlMosaics.empty() ? 0 : plan.mxlMosaics.front();
        out << ",\"sender\":" << quote(ids.mosaicSender(shared ? 0 : first)) << ",\"flow\":" << quote(ids.mosaicFlow(shared ? 0 : first, plan.mxlFormat.token()))
            << ",\"label\":" << quote(mosaicSenderLabel(cfg, shared ? 0 : first));
    }
    out << ",\"tiles\":[";
    for (std::size_t i = 0; i < layout.tiles.size(); ++i)
    {
        auto const& tile = layout.tiles[i];
        out << (i > 0 ? "," : "") << "{\"id\":" << quote(tile.id) << ",\"kind\":" << quote(tile.kind) << ",\"index\":" << tile.index
            << ",\"label\":" << quote(tile.label) << ",\"x\":" << tile.x << ",\"y\":" << tile.y << ",\"w\":" << tile.w << ",\"h\":" << tile.h << "}";
    }
    // The operators' multiview streams (WebRTC mode, OP<n>_MULTIVIEW), at the composer's rate (the mosaic's).
    out << "],\"multiview\":[";
    for (std::size_t i = 0; i < plan.multiview.size(); ++i)
    {
        auto const& stream = plan.multiview[i];
        out << (i > 0 ? "," : "") << "{\"operator\":" << stream.op << ",\"path\":" << quote(stream.path) << ",\"whep\":" << quote(previewWhepUrl(cfg, stream.path))
            << ",\"hls\":" << quote(previewHlsUrl(cfg, stream.path)) << ",\"width\":" << stream.width << ",\"height\":" << stream.height << ",\"fps\":" << fps
            << "}";
    }
    // Each operator's mosaic (PREVIEW_OPERATOR_MOSAIC): the layout above, its camera tiles at the operator's synced pick.
    out << "],\"operators\":[";
    for (std::size_t i = 0; i < plan.operatorMosaics.size(); ++i)
    {
        auto const& mosaic = plan.operatorMosaics[i];
        out << (i > 0 ? "," : "") << "{\"operator\":" << mosaic.op << ",\"path\":" << quote(mosaic.path) << ",\"whep\":" << quote(previewWhepUrl(cfg, mosaic.path))
            << ",\"hls\":" << quote(previewHlsUrl(cfg, mosaic.path));
        if (plan.mxl)
        {
            auto const ids = makeNmosIds(cfg.nmosSeed);
            out << ",\"sender\":" << quote(ids.mosaicSender(mosaic.op)) << ",\"flow\":" << quote(ids.mosaicFlow(mosaic.op, plan.mxlFormat.token()))
                << ",\"label\":" << quote(mosaicSenderLabel(cfg, mosaic.op));
        }
        out << "}";
    }
    out << "]}";
    return out.str();
}

} // namespace replay
