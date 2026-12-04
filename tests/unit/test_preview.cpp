// Previews (SPECIFICATION.md §8.6), widgets (§8.7), the playout resync counter and the audio stall watch.
#include <doctest/doctest.h>

#include "app/composer.hpp"
#include "app/engine.hpp"
#include "app/mosaic_output.hpp"
#include "app/operator_mosaic.hpp"
#include "config/config.hpp"
#include "media/mosaic.hpp"
#include "nmos/ids.hpp"
#include "media/timebase.hpp"
#include "media/v210.hpp"
#include "mxl/io.hpp"
#include "ops/api.hpp"
#include "ops/preview.hpp"
#include "playout/scheduler.hpp"
#include "util/json.hpp"
#include "version.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <random>
#include <thread>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace replay;

namespace
{
std::map<std::string, std::string> settings(std::map<std::string, std::string> extra = {})
{
    std::map<std::string, std::string> env{{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "2"}, {"REPLAY_CHANNELS", "2"}, {"REPLAY_BUFFER_HOURS", "0.01"},
        {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}};
    for (auto const& [key, value] : extra)
    {
        env[key] = value;
    }
    return env;
}

Config configOf(std::map<std::string, std::string> extra = {})
{
    return loadConfig(settings(std::move(extra)), {}).config;
}

// An engine on its own directory; webrtc mode when `mode` says so.
std::unique_ptr<Engine> engineIn(char const* name, std::map<std::string, std::string> extra = {})
{
    auto const dir = std::filesystem::temp_directory_path() / name;
    std::filesystem::remove_all(dir);
    extra["REPLAY_STORAGE_DIR"] = (dir / "media").string();
    extra["REPLAY_STATE_DIR"] = (dir / "state").string();
    auto const loaded = loadConfig(settings(extra), {});
    auto engine = std::make_unique<Engine>(loaded.config, loaded.flat);
    engine->openBuffer();
    return engine;
}

HttpResponse get(Engine& engine, std::string path, std::string query = {}, std::map<std::string, std::string> headers = {})
{
    HttpRequest request;
    request.method = "GET";
    request.path = std::move(path);
    request.query = std::move(query);
    request.headers = std::move(headers);
    return handleApi(engine, request, "<html>replay</html>");
}

std::string header(HttpResponse const& response, std::string const& name)
{
    for (auto const& [key, value] : response.headers)
    {
        if (key == name)
        {
            return value;
        }
    }
    return {};
}

// The luma of canvas pixel x, y and the CbCr pair of its 2×2 block.
struct Pixel
{
    int y;
    int cb;
    int cr;
};
Pixel pixelAt(std::vector<std::uint8_t> const& luma, std::vector<std::uint8_t> const& chroma, int width, int x, int y)
{
    auto const pair = static_cast<std::size_t>(y / 2) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x & ~1);
    return {luma[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)], chroma[pair], chroma[pair + 1]};
}
} // namespace

TEST_CASE("preview mode: jpeg by default, webrtc with the own or a shared MediaMTX, never both")
{
    auto const jpeg = configOf();
    CHECK(jpeg.previewMode == "jpeg");
    CHECK_FALSE(previewPlan(jpeg).webrtc);
    CHECK_FALSE(previewPlan(jpeg).ownMediamtx);

    auto const own = previewPlan(configOf({{"REPLAY_PREVIEW_MODE", "WebRTC"}}));
    CHECK(own.webrtc);
    CHECK(own.ownMediamtx);
    CHECK(own.path == "mxl-replay/mosaic");
    CHECK(own.publishUrl == "rtsp://127.0.0.1:8854/mxl-replay/mosaic");

    auto const sharedConfig = configOf({{"REPLAY_PREVIEW_MODE", "webrtc"}, {"PREVIEW_PUBLISH_URL", "rtsp://mediamtx.mxl:8554/"}, {"PREVIEW_PATH_PREFIX", "/test-all/rp1/"}});
    auto const shared = previewPlan(sharedConfig);
    CHECK(shared.webrtc);
    CHECK_FALSE(shared.ownMediamtx);
    CHECK(shared.publishUrl == "rtsp://mediamtx.mxl:8554/test-all/rp1/mosaic");
    CHECK(previewWhepUrl(sharedConfig) == "http://10.4.4.4:8689/test-all/rp1/mosaic/whep");
    auto const publicUrls = configOf({{"PREVIEW_WHEP_URL", "https://whep.example/"}, {"PREVIEW_HLS_URL", "https://hls.example"}});
    CHECK(previewWhepUrl(publicUrls) == "https://whep.example/mxl-replay/mosaic/whep");
    CHECK(previewHlsUrl(publicUrls) == "https://hls.example/mxl-replay/mosaic/index.m3u8");

    // An operator multiview is a stream of its own unless PREVIEW_MULTIVIEW_STREAMS=false.
    CHECK(previewPlan(configOf({{"REPLAY_PREVIEW_MODE", "webrtc"}, {"OP1_MULTIVIEW", "true"}})).multiview.size() == 1);
    CHECK(previewPlan(configOf({{"REPLAY_PREVIEW_MODE", "webrtc"}, {"OP1_MULTIVIEW", "true"}, {"PREVIEW_MULTIVIEW_STREAMS", "false"}})).multiview.empty());
    CHECK_THROWS_AS(configOf({{"PREVIEW_MULTIVIEW_STREAMS", "maybe"}}), ConfigError);

    CHECK_THROWS_AS(configOf({{"REPLAY_PREVIEW_MODE", "both"}}), ConfigError);
    CHECK_THROWS_AS(configOf({{"PREVIEW_PUBLISH_URL", "http://mediamtx:8554"}}), ConfigError);
    CHECK_THROWS_AS(configOf({{"PREVIEW_PUBLISH_URL", "rtsp://user:pw@mediamtx:8554"}}), ConfigError);
    CHECK_THROWS_AS(configOf({{"PREVIEW_PUBLISH_URL", "rtsp://mediamtx:8554/path"}}), ConfigError);
    CHECK_THROWS_AS(configOf({{"PREVIEW_PATH_PREFIX", "a/../b"}}), ConfigError);
    CHECK_THROWS_AS(configOf({{"WIDGET_FRAME_ANCESTORS", "'self'; script-src *"}}), ConfigError);
    // The own MediaMTX's ports may not take the web or NMOS ports; a shared one binds nothing here.
    CHECK_THROWS_AS(configOf({{"REPLAY_PREVIEW_MODE", "webrtc"}, {"MEDIAMTX_WHEP_PORT", "8150"}}), ConfigError);
    CHECK_THROWS_AS(configOf({{"REPLAY_PREVIEW_MODE", "webrtc"}, {"MEDIAMTX_HLS_PORT", "3303"}}), ConfigError);
    CHECK_NOTHROW(configOf({{"REPLAY_PREVIEW_MODE", "webrtc"}, {"MEDIAMTX_WHEP_PORT", "8150"}, {"PREVIEW_PUBLISH_URL", "rtsp://shared:8554"}}));

    CHECK(mosaicStep(configOf({{"REPLAY_FORMAT", "1080p50"}})) == 2);
    CHECK(mosaicStep(configOf({{"REPLAY_FORMAT", "1080p25"}})) == 1);

    auto const yml = renderMediamtxConfig(configOf({{"REPLAY_PREVIEW_MODE", "webrtc"}}));
    CHECK(yml.find("rtspAddress: 127.0.0.1:8854\n") != std::string::npos);
    CHECK(yml.find("webrtcAddress: :8689\n") != std::string::npos);
    CHECK(yml.find("hlsAddress: :8688\n") != std::string::npos);
    CHECK(yml.find("webrtcLocalUDPAddress: :8489\n") != std::string::npos);
    CHECK(yml.find("webrtcAdditionalHosts: [\"10.4.4.4\"]\n") != std::string::npos);
    CHECK(yml.find("api: false\n") != std::string::npos);
}

TEST_CASE("never both: the WebRTC mode makes no camera or channel JPEG")
{
    auto jpeg = engineIn("mxl-replay-preview-jpeg");
    Frame10 frame;
    frame.allocate(64, 32);
    frame.fill(400, 512, 512);
    jpeg->ingestVideo(1, 1, 1000 * 1000000000ull, frame);
    (void)jpeg->render(1, 1000 * 1000000000ull);
    CHECK(get(*jpeg, "/api/v1/channels/1/preview.jpg").status == 200);
    CHECK(get(*jpeg, "/api/v1/cameras/1/preview.jpg").status == 200);
    CHECK(get(*jpeg, "/api/v1/preview/map").body.find("\"mode\":\"jpeg\"") != std::string::npos);

    auto webrtc = engineIn("mxl-replay-preview-webrtc", {{"REPLAY_PREVIEW_MODE", "webrtc"}});
    webrtc->ingestVideo(1, 1, 1000 * 1000000000ull, frame);
    (void)webrtc->render(1, 1000 * 1000000000ull);
    CHECK(get(*webrtc, "/api/v1/channels/1/preview.jpg").status == 404);
    CHECK(get(*webrtc, "/api/v1/cameras/1/preview.jpg").status == 404);
    CHECK(get(*webrtc, "/api/v1/preview/map").body.find("\"mode\":\"webrtc\"") != std::string::npos);
}

TEST_CASE("the tile map: channels above cameras, even edges, within 1920x1080")
{
    auto const layout = mosaicLayout(configOf({{"REPLAY_INPUTS", "4"}}));
    CHECK(layout.width == 1920);
    CHECK(layout.height == 630);
    REQUIRE(layout.tiles.size() == 6);
    CHECK(layout.tiles[0].id == "ch1");
    CHECK(layout.tiles[0].label == "LSM A");
    CHECK(layout.tiles[1].id == "ch2");
    CHECK((layout.tiles[1].x == 640 && layout.tiles[1].y == 0 && layout.tiles[1].w == 640 && layout.tiles[1].h == 360));
    CHECK(layout.tiles[2].id == "cam1");
    CHECK(layout.tiles[2].kind == "camera");
    CHECK((layout.tiles[2].x == 0 && layout.tiles[2].y == 360 && layout.tiles[2].w == 480 && layout.tiles[2].h == 270));
    CHECK((layout.tiles[5].id == "cam4" && layout.tiles[5].x == 1440));

    // PREVIEW_MOSAIC_SCALE=2: every tile twice as large, within 3840x2160.
    auto const doubled = mosaicLayout(configOf({{"REPLAY_INPUTS", "8"}, {"PREVIEW_MOSAIC_SCALE", "2"}}));
    CHECK(doubled.width == 3840);
    CHECK(doubled.height == 1800);
    CHECK((doubled.tiles[1].x == 1280 && doubled.tiles[1].w == 1280 && doubled.tiles[1].h == 720));
    CHECK((doubled.tiles[2].id == "cam1" && doubled.tiles[2].y == 720 && doubled.tiles[2].w == 960 && doubled.tiles[2].h == 540));
    auto const many = mosaicLayout(std::vector<std::string>(4, "LSM"), std::vector<std::string>(16, "Cam"), 2);
    CHECK(many.height <= 2160);
    CHECK(many.width <= 3840);

    auto const small = mosaicLayout({"PGM"}, {"Cam 1"});
    CHECK(small.width == 640);
    CHECK(small.height == 630);

    // The most the replay takes: 8 channels and 12 cameras.
    std::vector<std::string> channels(8, "ch");
    std::vector<std::string> cameras(12, "cam");
    auto const big = mosaicLayout(channels, cameras);
    CHECK(big.width <= 1920);
    CHECK(big.height <= 1080);
    CHECK(big.width % 2 == 0);
    CHECK(big.height % 2 == 0);
    for (std::size_t i = 0; i < big.tiles.size(); ++i)
    {
        auto const& a = big.tiles[i];
        CHECK((a.x % 2 == 0 && a.y % 2 == 0 && a.w % 2 == 0 && a.h % 2 == 0));
        CHECK(a.x + a.w <= big.width);
        CHECK(a.y + a.h <= big.height);
        for (std::size_t j = i + 1; j < big.tiles.size(); ++j)
        {
            auto const& b = big.tiles[j];
            CHECK((a.x + a.w <= b.x || b.x + b.w <= a.x || a.y + a.h <= b.y || b.y + b.h <= a.y));
        }
    }

    Json map;
    REQUIRE(parseJson(previewMapJson(configOf({{"REPLAY_PREVIEW_MODE", "webrtc"}})), map));
    CHECK(map.get("mode")->text == "webrtc");
    CHECK(map.get("width")->text == "1280");
    CHECK(map.get("height")->text == "630");
    CHECK(map.get("fps")->text == "25");
    CHECK(map.get("path")->text == "mxl-replay/mosaic");
    CHECK(map.get("whep")->text == "http://10.4.4.4:8689/mxl-replay/mosaic/whep");
    REQUIRE(map.get("tiles")->items.size() == 4);
    CHECK(map.get("tiles")->items[3].get("id")->text == "cam2");
    CHECK(map.get("tiles")->items[3].get("y")->text == "360");
}

TEST_CASE("multiview streams: the house raster fit into 1920x1080, even edges, never larger")
{
    CHECK(multiviewStreamSize(1920, 1080) == std::pair{1920, 1080});
    CHECK(multiviewStreamSize(3840, 2160) == std::pair{1920, 1080});
    CHECK(multiviewStreamSize(1280, 720) == std::pair{1280, 720});
    CHECK(multiviewStreamSize(1440, 1080) == std::pair{1440, 1080});
    CHECK(multiviewStreamSize(2880, 2160) == std::pair{1440, 1080});
    CHECK(multiviewStreamSize(720, 576) == std::pair{720, 576});
    CHECK(multiviewStreamSize(2048, 858) == std::pair{1920, 804});
    CHECK(multiviewStreamSize(64, 32) == std::pair{64, 32});
    CHECK(multiviewStreamSize(0, 0) == std::pair{0, 0});
    // PREVIEW_MULTIVIEW_MAX_HEIGHT: another 16:9 box.
    CHECK(multiviewStreamSize(1920, 1080, 720) == std::pair{1280, 720});
    CHECK(multiviewStreamSize(3840, 2160, 2160) == std::pair{3840, 2160});
    CHECK(multiviewStreamSize(1920, 1080, 2160) == std::pair{1920, 1080});
    CHECK(multiviewStreamSize(1440, 1080, 720) == std::pair{960, 720});
}

TEST_CASE("multiview streams: one per operator with OP<n>_MULTIVIEW in WebRTC mode, in the map and the status")
{
    std::map<std::string, std::string> const ops{{"REPLAY_FORMAT", "1920x1080p50"}, {"REPLAY_CHANNELS", "3"}, {"REPLAY_OPERATORS", "3"},
        {"OP1_CHANNELS", "1"}, {"OP2_CHANNELS", "2"}, {"OP3_CHANNELS", "3"}, {"OP1_MULTIVIEW", "true"}, {"OP3_MULTIVIEW", "true"}};
    auto jpegSettings = ops;
    CHECK(previewPlan(configOf(jpegSettings)).multiview.empty());
    Json jpegMap;
    REQUIRE(parseJson(previewMapJson(configOf(jpegSettings)), jpegMap));
    CHECK(jpegMap.get("multiview")->items.empty());

    auto webrtcSettings = ops;
    webrtcSettings["REPLAY_PREVIEW_MODE"] = "webrtc";
    webrtcSettings["PREVIEW_PUBLISH_URL"] = "rtsp://127.0.0.1:8554";
    webrtcSettings["PREVIEW_PATH_PREFIX"] = "stack/replay";
    webrtcSettings["PREVIEW_WHEP_URL"] = "https://studio.test:8889";
    auto const cfg = configOf(webrtcSettings);
    auto const plan = previewPlan(cfg);
    REQUIRE(plan.multiview.size() == 2);
    CHECK(plan.multiview[0].op == 1);
    CHECK(plan.multiview[0].path == "stack/replay/multiview-1");
    CHECK(plan.multiview[0].publishUrl == "rtsp://127.0.0.1:8554/stack/replay/multiview-1");
    CHECK((plan.multiview[0].width == 1920 && plan.multiview[0].height == 1080));
    CHECK(plan.multiview[1].op == 3);
    CHECK(plan.multiview[1].path == "stack/replay/multiview-3");

    Json map;
    REQUIRE(parseJson(previewMapJson(cfg), map));
    auto const& streams = map.get("multiview")->items;
    REQUIRE(streams.size() == 2);
    CHECK(streams[0].get("operator")->text == "1");
    CHECK(streams[0].get("path")->text == "stack/replay/multiview-1");
    CHECK(streams[0].get("whep")->text == "https://studio.test:8889/stack/replay/multiview-1/whep");
    // No public HLS base: the own address.
    CHECK(streams[0].get("hls")->text == "http://10.4.4.4:8688/stack/replay/multiview-1/index.m3u8");
    CHECK(streams[0].get("width")->text == "1920");
    CHECK(streams[0].get("height")->text == "1080");
    CHECK(streams[0].get("fps")->text == "25");
    CHECK(streams[1].get("operator")->text == "3");

    auto dir = std::filesystem::temp_directory_path() / "mxl-replay-preview-multiview-status";
    std::filesystem::remove_all(dir);
    auto engineSettings = webrtcSettings;
    engineSettings["REPLAY_FORMAT"] = "64x32p50";
    engineSettings["REPLAY_STORAGE_DIR"] = (dir / "media").string();
    engineSettings["REPLAY_STATE_DIR"] = (dir / "state").string();
    auto const loaded = loadConfig(settings(engineSettings), {});
    Engine engine(loaded.config, loaded.flat);
    engine.openBuffer();
    engine.setPreviewStatus([] {
        PreviewStatus status;
        status.state = "publishing";
        status.encoder = "x264";
        status.frames = 7;
        status.multiview.push_back({1, "publishing", "", "x264", 99});
        return status;
    });
    Json status;
    REQUIRE(parseJson(engine.statusJson(), status));
    auto const& items = status.get("preview")->get("streams")->items;
    REQUIRE(items.size() == 3);
    CHECK(items[0].get("kind")->text == "mosaic");
    CHECK(items[0].get("frames")->text == "7");
    CHECK(items[1].get("kind")->text == "multiview");
    CHECK(items[1].get("operator")->text == "1");
    CHECK(items[1].get("path")->text == "stack/replay/multiview-1");
    CHECK(items[1].get("state")->text == "publishing");
    CHECK(items[1].get("encoder")->text == "x264");
    CHECK(items[1].get("frames")->text == "99");
    CHECK((items[1].get("width")->text == "64" && items[1].get("height")->text == "32"));
    // Operator 3's publisher has not reported: connecting.
    CHECK(items[2].get("operator")->text == "3");
    CHECK(items[2].get("state")->text == "connecting");
    auto const metrics = get(engine, "/metrics").body;
    CHECK(metrics.find("mxl_replay_preview_publish_state{state=\"publishing\",stream=\"stack/replay/multiview-1\"} 1") != std::string::npos);
    CHECK(metrics.find("mxl_replay_preview_publish_state{state=\"connecting\",stream=\"stack/replay/multiview-3\"} 1") != std::string::npos);
    CHECK(metrics.find("mxl_replay_preview_multiview_frames_total{operator=\"1\"} 99") != std::string::npos);
    std::filesystem::remove_all(dir);
}

TEST_CASE("the mosaic canvas takes each tile from its picture")
{
    PreviewMosaic mosaic(mosaicLayout({"PGM"}, {"Cam 1"}), false);
    REQUIRE_FALSE(mosaic.onDevice());
    auto const& layout = mosaic.layout();
    std::vector<std::uint8_t> luma(static_cast<std::size_t>(layout.width * layout.height));
    std::vector<std::uint8_t> chroma(luma.size() / 2);
    REQUIRE(mosaic.copyTo(luma.data(), layout.width, chroma.data(), layout.width, false));
    auto const black = pixelAt(luma, chroma, layout.width, 10, 10);
    CHECK((black.y == 16 && black.cb == 128 && black.cr == 128));
    CHECK_FALSE(mosaic.copyTo(luma.data(), layout.width, chroma.data(), layout.width, true));

    // Camera 1 (tile 1) from a v210 grain: 10-bit values, 8 bits in the canvas.
    Frame10 frame;
    frame.allocate(96, 54);
    frame.fill(400, 300, 600);
    std::vector<std::uint8_t> v210(v210Size(96, 54));
    packV210(frame, v210.data(), 0);
    mosaic.drawV210(1, v210.data(), 96, 54);
    // The channel (tile 0) from 10-bit planes.
    frame.fill(800, 512, 512);
    mosaic.drawFrame(0, frame);
    mosaic.drawV210(7, v210.data(), 96, 54); // no such tile: ignored
    REQUIRE(mosaic.copyTo(luma.data(), layout.width, chroma.data(), layout.width, false));
    auto const& cam = layout.tiles[1];
    for (auto const& [x, y] : std::vector<std::pair<int, int>>{{cam.x, cam.y}, {cam.x + cam.w - 1, cam.y + cam.h - 1}, {cam.x + 101, cam.y + 37}})
    {
        auto const p = pixelAt(luma, chroma, layout.width, x, y);
        CHECK((p.y == 100 && p.cb == 75 && p.cr == 150));
    }
    auto const channel = pixelAt(luma, chroma, layout.width, 320, 180);
    CHECK((channel.y == 200 && channel.cb == 128 && channel.cr == 128));
    // Right of the camera row is still black.
    CHECK(pixelAt(luma, chroma, layout.width, cam.x + cam.w + 4, cam.y + 4).y == 16);
}

TEST_CASE("the engine draws its channels and cameras into the mosaic on every second grain at 50p")
{
    auto engine = engineIn("mxl-replay-preview-draw", {{"REPLAY_PREVIEW_MODE", "webrtc"}});
    PreviewMosaic mosaic(mosaicLayout(engine->config()), false);
    engine->setPreviewMosaic(&mosaic);
    auto const& layout = mosaic.layout();
    std::vector<std::uint8_t> luma(static_cast<std::size_t>(layout.width * layout.height));
    std::vector<std::uint8_t> chroma(luma.size() / 2);
    auto const grain = [](std::uint64_t index) { return index * 20000000ull; };
    Frame10 frame;
    frame.allocate(64, 32);
    // Grain 1001 is not drawn (odd), grain 1002 is.
    frame.fill(400, 512, 512);
    engine->ingestVideo(2, 1, grain(1001), frame);
    REQUIRE(mosaic.copyTo(luma.data(), layout.width, chroma.data(), layout.width, false));
    auto const& cam2 = layout.tiles[3];
    CHECK(pixelAt(luma, chroma, layout.width, cam2.x + 8, cam2.y + 8).y == 16);
    frame.fill(600, 512, 512);
    engine->ingestVideo(2, 1, grain(1002), frame);
    REQUIRE(mosaic.copyTo(luma.data(), layout.width, chroma.data(), layout.width, false));
    CHECK(pixelAt(luma, chroma, layout.width, cam2.x + 8, cam2.y + 8).y == 150);
    // Channel 2 shows camera 2 paused on that frame (stored as JPEG: within 2 of it).
    engine->setAngle(2, 2);
    engine->setPosition(2, grain(1002));
    (void)engine->render(2, grain(1004));
    // A channel's tile is drawn on the mosaic's thread (not the playout's): shortly after.
    auto const& ch2 = layout.tiles[1];
    bool drawn = false;
    for (int wait = 0; wait < 200 && !drawn; ++wait)
    {
        REQUIRE(mosaic.copyTo(luma.data(), layout.width, chroma.data(), layout.width, false));
        drawn = std::abs(pixelAt(luma, chroma, layout.width, ch2.x + 8, ch2.y + 8).y - 150) <= 2;
        if (!drawn)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    CHECK(drawn);
    engine->setPreviewMosaic(nullptr);
}

TEST_CASE("the status and the metrics show the preview mode and the publish state")
{
    auto jpeg = engineIn("mxl-replay-preview-status-jpeg");
    CHECK(jpeg->statusJson().find("\"preview\":{\"mode\":\"jpeg\"}") != std::string::npos);
    CHECK(get(*jpeg, "/metrics").body.find("mxl_replay_preview_mode{mode=\"jpeg\"} 1") != std::string::npos);

    auto webrtc = engineIn("mxl-replay-preview-status", {{"REPLAY_PREVIEW_MODE", "webrtc"}});
    webrtc->setPreviewStatus([] {
        PreviewStatus status;
        status.state = "publishing";
        status.encoder = "x264";
        status.frames = 42;
        status.mediamtxRunning = true;
        return status;
    });
    Json status;
    REQUIRE(parseJson(webrtc->statusJson(), status));
    auto const* preview = status.get("preview");
    REQUIRE(preview != nullptr);
    CHECK(preview->get("mode")->text == "webrtc");
    CHECK(preview->get("publish")->text == "own");
    CHECK(preview->get("publish_url")->text == "rtsp://127.0.0.1:8854");
    CHECK(preview->get("path")->text == "mxl-replay/mosaic");
    CHECK(preview->get("state")->text == "publishing");
    CHECK(preview->get("encoder")->text == "x264");
    CHECK(preview->get("mediamtx")->get("running")->boolean);
    REQUIRE(preview->get("streams")->items.size() == 1);
    CHECK(preview->get("streams")->items[0].get("state")->text == "publishing");
    auto const metrics = get(*webrtc, "/metrics").body;
    CHECK(metrics.find("mxl_replay_preview_mode{mode=\"webrtc\"} 1") != std::string::npos);
    CHECK(metrics.find("mxl_replay_preview_publish_mode{mode=\"own\"} 1") != std::string::npos);
    CHECK(metrics.find("mxl_replay_preview_publish_state{state=\"publishing\",stream=\"mxl-replay/mosaic\"} 1") != std::string::npos);
    CHECK(metrics.find("mxl_replay_preview_publish_state{state=\"error\",stream=\"mxl-replay/mosaic\"} 0") != std::string::npos);
    CHECK(metrics.find("mxl_replay_preview_encoder{encoder=\"x264\"} 1") != std::string::npos);
    CHECK(metrics.find("mxl_replay_preview_frames_total 42") != std::string::npos);
}

TEST_CASE("widgets: the list with CORS for listed origins, the pages with CSP frame-ancestors")
{
    auto engine = engineIn("mxl-replay-widgets", {{"WIDGET_FRAME_ANCESTORS", "'self' https://designer.example"}});
    auto const list = get(*engine, "/widgets", {}, {{"origin", "https://designer.example"}});
    CHECK(list.status == 200);
    CHECK(header(list, "Access-Control-Allow-Origin") == "https://designer.example");
    CHECK(header(list, "Vary") == "Origin");
    CHECK(header(get(*engine, "/widgets", {}, {{"origin", "https://evil.example"}}), "Access-Control-Allow-Origin").empty());
    CHECK(header(get(*engine, "/widgets"), "Access-Control-Allow-Origin").empty());
    Json widgets;
    REQUIRE(parseJson(list.body, widgets));
    REQUIRE(widgets.items.size() == widgetSpecs().size());
    std::vector<std::string> ids;
    for (auto const& item : widgets.items)
    {
        ids.push_back(item.get("id")->text);
        CHECK(item.get("version")->text == REPLAY_VERSION);
        CHECK(item.get("params")->get("type")->text == "object");
    }
    CHECK(ids == std::vector<std::string>{"transport", "clip-list", "playlist-editor", "timeline", "multiview"});
    auto const& transport = widgets.items[0];
    CHECK(transport.get("min_size")->get("w")->text == "480");
    CHECK(transport.get("min_size")->get("h")->text == "180");
    auto const* transportParams = transport.get("params")->get("properties");
    CHECK(transportParams->get("channel")->get("maximum")->text == "2");
    // channel, or operator (follows its primary): one of them.
    CHECK(transport.get("params")->get("required") == nullptr);
    REQUIRE(transport.get("params")->get("anyOf")->items.size() == 2);
    CHECK(transport.get("params")->get("anyOf")->items[0].get("required")->items[0].text == "channel");
    CHECK(transport.get("params")->get("anyOf")->items[1].get("required")->items[0].text == "operator");
    CHECK(transportParams->get("operator")->get("maximum")->text == "1");
    // The optional sections: clip off, presets on (the look before them).
    CHECK(transportParams->get("clip")->get("type")->text == "boolean");
    CHECK_FALSE(transportParams->get("clip")->get("default")->boolean);
    CHECK(transportParams->get("presets")->get("default")->boolean);
    auto const& clips = widgets.items[1];
    CHECK(clips.get("min_size")->get("w")->text == "400");
    CHECK(clips.get("params")->get("required") == nullptr);
    auto const& editor = widgets.items[2];
    CHECK(editor.get("params")->get("properties")->get("playlist")->get("type")->text == "string");
    CHECK(editor.get("params")->get("required") == nullptr);
    auto const& timeline = widgets.items[3];
    CHECK(timeline.get("params")->get("anyOf")->items[0].get("required")->items[0].text == "channel");
    CHECK(timeline.get("min_size")->get("w")->text == "600");
    auto const& multiview = widgets.items[4];
    CHECK(multiview.get("min_size")->get("w")->text == "480");
    CHECK(multiview.get("params")->get("properties")->get("operator")->get("type")->text == "integer");
    CHECK(multiview.get("params")->get("required") == nullptr);

    auto const page = get(*engine, "/widget/transport", "channel=2&theme=transparent");
    CHECK(page.status == 200);
    CHECK(page.body == "<html>replay</html>");
    CHECK(header(page, "Content-Security-Policy") == "frame-ancestors 'self' https://designer.example");
    CHECK(header(page, "X-Frame-Options").empty());
    // Every listed widget is served, with the same CSP.
    for (auto const& spec : widgetSpecs())
    {
        auto const each = get(*engine, "/widget/" + spec.id, "channel=1");
        CHECK(each.status == 200);
        CHECK(header(each, "Content-Security-Policy") == "frame-ancestors 'self' https://designer.example");
    }
    CHECK(get(*engine, "/widget/clip-list").status == 200);
    CHECK(get(*engine, "/widget/clip-list", "channel=1&theme=light").status == 200);
    CHECK(get(*engine, "/widget/transport", "channel=1&clip=true&presets=false").status == 200);
    CHECK(get(*engine, "/widget/transport", "channel=1&clip=1&presets=0").status == 200);
    CHECK(get(*engine, "/widget/transport", "channel=1&clip=yes").status == 400);
    CHECK(get(*engine, "/widget/transport", "channel=1&presets=2").status == 400);
    CHECK(get(*engine, "/widget/transport").status == 400);
    CHECK(get(*engine, "/widget/transport", "channel=3").status == 400);
    CHECK(get(*engine, "/widget/transport", "channel=x").status == 400);
    CHECK(get(*engine, "/widget/clip-list", "theme=pink").status == 400);
    CHECK(get(*engine, "/widget/playlist-editor").status == 200);
    CHECK(get(*engine, "/widget/playlist-editor", "playlist=playlist-3").status == 200);
    CHECK(get(*engine, "/widget/playlist-editor", "playlist=a%2Fb").status == 400);
    CHECK(get(*engine, "/widget/playlist-editor", "playlist=" + std::string(65, 'p')).status == 400);
    // 1.7.0: the playlist player widget is gone (playlists play from clip-list, as in the shotbox).
    CHECK(get(*engine, "/widget/playlist-player", "channel=2&playlist=playlist-3").status == 404);
    CHECK(get(*engine, "/widget/timeline", "channel=2").status == 200);
    CHECK(get(*engine, "/widget/timeline").status == 400);
    CHECK(get(*engine, "/widget/timeline", "channel=0").status == 400);
    // ?operator= instead of ?channel=: that operator's primary.
    CHECK(get(*engine, "/widget/transport", "operator=1").status == 200);
    CHECK(get(*engine, "/widget/timeline", "operator=1&theme=dark").status == 200);
    CHECK(get(*engine, "/widget/clip-list", "operator=1").status == 200);
    CHECK(get(*engine, "/widget/transport", "operator=2").status == 400);
    CHECK(get(*engine, "/widget/transport", "operator=x").status == 400);
    CHECK(get(*engine, "/widget/multiview").status == 200);
    CHECK(get(*engine, "/widget/multiview", "operator=1").status == 200);
    CHECK(get(*engine, "/widget/multiview", "operator=0").status == 400);
    CHECK(get(*engine, "/widget/tally").status == 404);
    CHECK(get(*engine, "/widget/").status == 404);
    CHECK(get(*engine, "/widget/transport/x", "channel=1").status == 404);
    CHECK(findWidget("timeline") != nullptr);
    CHECK(findWidget("Timeline") == nullptr);
    // The app itself is not framed by others.
    CHECK(header(get(*engine, "/"), "Content-Security-Policy").empty());

    CHECK(listedOrigin("'self' https://A.example/", "https://a.example"));
    CHECK(listedOrigin("*", "http://x.example:8080"));
    CHECK_FALSE(listedOrigin("'self'", "null"));
    CHECK(configOf().widgetFrameAncestors == "'self'");
}

TEST_CASE("the operator screen is served at /operator, with a note when it was not embedded")
{
    auto engine = engineIn("mxl-replay-operator-page");
    HttpRequest request;
    request.method = "GET";
    request.path = "/operator";
    auto const page = handleApi(*engine, request, "<html>replay</html>", "<html>operator</html>");
    CHECK(page.status == 200);
    CHECK(page.body == "<html>operator</html>");
    CHECK(page.contentType.rfind("text/html", 0) == 0);
    request.path = "/operator/";
    CHECK(handleApi(*engine, request, "", "<html>operator</html>").body == "<html>operator</html>");
    request.path = "/operator";
    auto const missing = handleApi(*engine, request, "<html>replay</html>");
    CHECK(missing.status == 200);
    CHECK(missing.body.find("not embedded") != std::string::npos);
    request.path = "/operator/x";
    CHECK(handleApi(*engine, request, "", "<html>operator</html>").body != "<html>operator</html>");
}

TEST_CASE("a channel more than two grains late resyncs once, counted and logged at most every 10 s")
{
    PlayoutGrid grid;
    bool resynced = false;
    CHECK(grid.take(100, resynced) == 100);
    CHECK_FALSE(resynced);
    CHECK(grid.take(101, resynced) == 101);
    CHECK(grid.take(103, resynced) == 102); // two late: catches up
    CHECK_FALSE(resynced);
    CHECK(grid.take(110, resynced) == 110); // seven late: jumps
    CHECK(resynced);
    CHECK(grid.lastJump == 7);
    CHECK(grid.resyncs == 1);
    CHECK(grid.take(111, resynced) == 111);
    CHECK_FALSE(resynced);
    CHECK(grid.take(105, resynced) == 105); // ahead of the clock (it went back): jumps back
    CHECK(resynced);
    CHECK(grid.lastJump == -7);
    CHECK(grid.resyncs == 2);

    std::uint64_t const s = 1000000000ull;
    CHECK(grid.toLog(100 * s) == 2);
    CHECK(grid.toLog(101 * s) == 0);
    CHECK(grid.take(120, resynced) == 120);
    CHECK(grid.toLog(105 * s) == 0); // within 10 s of the last line
    CHECK(grid.toLog(110 * s) == 1);
    CHECK(grid.toLog(130 * s) == 0); // nothing new
}

TEST_CASE("an output slack of four grains catches up four grains late and resyncs only beyond")
{
    PlayoutGrid grid;
    grid.slack = 4;
    bool resynced = false;
    CHECK(grid.take(100, resynced) == 100);
    CHECK(grid.take(105, resynced) == 101); // four late: every grain is still written
    CHECK_FALSE(resynced);
    CHECK(grid.take(105, resynced) == 102);
    CHECK(grid.take(105, resynced) == 103);
    CHECK(grid.take(105, resynced) == 104);
    CHECK(grid.take(105, resynced) == 105); // caught up
    CHECK_FALSE(resynced);
    CHECK(grid.take(111, resynced) == 111); // five late: jumps
    CHECK(resynced);
    CHECK(grid.lastJump == 5);
}

TEST_CASE("a camera's audio that stops while its video records is reported once, and when it is back")
{
    AudioWatch watch{3};
    std::uint64_t gap = 0;
    CHECK(watch.frame(true, &gap) == AudioWatch::Change::None);
    CHECK(watch.frame(false) == AudioWatch::Change::None);
    CHECK(watch.frame(false) == AudioWatch::Change::None);
    CHECK(watch.frame(false) == AudioWatch::Change::Stopped);
    CHECK(watch.frame(false) == AudioWatch::Change::None);
    CHECK(watch.frame(false) == AudioWatch::Change::None);
    CHECK(watch.frame(true, &gap) == AudioWatch::Change::Resumed);
    CHECK(gap == 5);
    // A short gap is not a stall.
    CHECK(watch.frame(false) == AudioWatch::Change::None);
    CHECK(watch.frame(true, &gap) == AudioWatch::Change::None);
    CHECK(gap == 1);
    // Not routed: nothing is watched.
    CHECK(watch.frame(false) == AudioWatch::Change::None);
    CHECK(watch.frame(false) == AudioWatch::Change::None);
    watch.reset();
    CHECK(watch.limit == 3);
    CHECK(watch.frame(false) == AudioWatch::Change::None);
    CHECK(watch.frame(false) == AudioWatch::Change::None);
    CHECK(watch.frame(false) == AudioWatch::Change::Stopped);
}

TEST_CASE("preview bitrates and the multiview stream height are settings")
{
    auto const defaults = configOf();
    CHECK(defaults.previewBitrateKbps == 5000);
    CHECK(defaults.previewMultiviewBitrateKbps == 10000);
    CHECK(defaults.previewMultiviewMaxHeight == 1080);

    auto const set = configOf({{"REPLAY_FORMAT", "1080p50"}, {"REPLAY_PREVIEW_MODE", "webrtc"}, {"OP1_MULTIVIEW", "true"}, {"PREVIEW_BITRATE_KBPS", "3000"},
        {"PREVIEW_MULTIVIEW_BITRATE_KBPS", "20000"}, {"PREVIEW_MULTIVIEW_MAX_HEIGHT", "720"}});
    CHECK(set.previewBitrateKbps == 3000);
    CHECK(set.previewMultiviewBitrateKbps == 20000);
    auto const plan = previewPlan(set);
    REQUIRE(plan.multiview.size() == 1);
    CHECK((plan.multiview[0].width == 1280 && plan.multiview[0].height == 720));

    CHECK_THROWS_AS(configOf({{"PREVIEW_BITRATE_KBPS", "499"}}), ConfigError);
    CHECK_THROWS_AS(configOf({{"PREVIEW_MULTIVIEW_BITRATE_KBPS", "50001"}}), ConfigError);
    CHECK_THROWS_AS(configOf({{"PREVIEW_MULTIVIEW_BITRATE_KBPS", "ten"}}), ConfigError);
    CHECK_THROWS_AS(configOf({{"PREVIEW_MULTIVIEW_MAX_HEIGHT", "721"}}), ConfigError);
    CHECK_THROWS_AS(configOf({{"PREVIEW_MULTIVIEW_MAX_HEIGHT", "4320"}}), ConfigError);
}

namespace
{
// v210ToNv12 as it was before the column tables (a division and a modulo per pixel): the reference.
void referenceV210ToNv12(std::uint8_t const* v210, int width, int height, int w, int h, std::uint8_t* nv12)
{
    static constexpr int kY[6][2] = {{0, 10}, {1, 0}, {1, 20}, {2, 10}, {3, 0}, {3, 20}};
    static constexpr int kCb[3][2] = {{0, 0}, {1, 10}, {2, 20}};
    static constexpr int kCr[3][2] = {{0, 20}, {2, 0}, {3, 10}};
    auto const rowBytes = v210RowBytes(width);
    std::uint8_t* chroma = nv12 + static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    for (int oy = 0; oy < h; ++oy)
    {
        auto const* line = v210 + static_cast<std::size_t>(oy) * static_cast<std::size_t>(height) / static_cast<std::size_t>(h) * rowBytes;
        for (int ox = 0; ox < w; ++ox)
        {
            int const x = static_cast<int>(static_cast<long long>(ox) * width / w);
            std::uint32_t words[4];
            std::memcpy(words, line + static_cast<std::size_t>(x / 6) * 16u, sizeof(words));
            auto const sample = [&](int const (&at)[2]) { return static_cast<std::uint8_t>(((words[at[0]] >> at[1]) & 0x3ffu) >> 2); };
            nv12[static_cast<std::size_t>(oy) * static_cast<std::size_t>(w) + static_cast<std::size_t>(ox)] = sample(kY[x % 6]);
            if ((ox & 1) == 0 && (oy & 1) == 0)
            {
                auto* pair = chroma + static_cast<std::size_t>(oy / 2) * static_cast<std::size_t>(w) + static_cast<std::size_t>(ox);
                pair[0] = sample(kCb[(x % 6) / 2]);
                pair[1] = sample(kCr[(x % 6) / 2]);
            }
        }
    }
}
} // namespace

TEST_CASE("mosaic: the column-table v210 conversion gives the same tile as the per-pixel one")
{
    std::mt19937 random(7);
    for (auto const [width, height, w, h] : std::vector<std::array<int, 4>>{{1920, 1080, 1280, 720}, {1920, 1080, 960, 540}, {1280, 720, 640, 360}, {96, 54, 62, 34}, {100, 50, 100, 50}})
    {
        std::vector<std::uint8_t> v210(v210Size(width, height));
        for (auto& b : v210)
        {
            b = static_cast<std::uint8_t>(random());
        }
        std::vector<std::uint8_t> expected(static_cast<std::size_t>(w * h * 3 / 2), 0);
        std::vector<std::uint8_t> got(expected.size(), 0);
        referenceV210ToNv12(v210.data(), width, height, w, h, expected.data());
        v210ToNv12(v210.data(), width, height, w, h, got.data());
        CHECK(got == expected);
    }
}

TEST_CASE("mosaic: a tile drawn later (on the mosaic's thread) is the tile drawn at once")
{
    auto const layout = mosaicLayout({"LSM A", "LSM B"}, {"Cam 1"});
    PreviewMosaic now(layout, false);
    PreviewMosaic later(layout, false);
    std::mt19937 random(11);
    std::vector<std::uint8_t> v210(v210Size(192, 108));
    std::vector<std::uint8_t> lumaNow(static_cast<std::size_t>(layout.width * layout.height));
    std::vector<std::uint8_t> chromaNow(lumaNow.size() / 2);
    auto lumaLater = lumaNow;
    auto chromaLater = chromaNow;
    for (int picture = 0; picture < 3; ++picture)
    {
        for (auto& b : v210)
        {
            b = static_cast<std::uint8_t>(random());
        }
        now.drawV210(1, v210.data(), 192, 108);
        later.drawV210Later(1, v210.data(), 192, 108);
        later.drawV210Later(9, v210.data(), 192, 108); // no such tile: ignored
    }
    REQUIRE(now.copyTo(lumaNow.data(), layout.width, chromaNow.data(), layout.width, false));
    bool same = false;
    for (int wait = 0; wait < 200 && !same; ++wait)
    {
        REQUIRE(later.copyTo(lumaLater.data(), layout.width, chromaLater.data(), layout.width, false));
        same = lumaLater == lumaNow && chromaLater == chromaNow;
        if (!same)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    CHECK(same);
}

TEST_CASE("a live channel on the CPU shows the camera's grain as it arrived, not its stored picture decoded again")
{
    auto engine = engineIn("mxl-replay-live-raw");
    auto const width = engine->config().format.width;
    auto const height = engine->config().format.height;
    auto const period = static_cast<std::uint64_t>(framePeriodNs(engine->config().format.rateNum, engine->config().format.rateDen));
    auto const delay = static_cast<std::uint64_t>(engine->config().liveDelayFrames);
    std::mt19937 random(3);
    Frame10 frame;
    frame.allocate(width, height);
    auto grain = [&](std::uint64_t index) {
        // Noise: the stored JPEG decoded again would not be these bytes.
        for (auto& v : frame.y)
        {
            v = static_cast<std::uint16_t>(64 + random() % 876);
        }
        std::vector<std::uint8_t> v210(v210Size(width, height));
        packV210(frame, v210.data(), 0);
        engine->ingestV210(1, 1, index * period, v210.data(), v210.size());
        return v210;
    };
    auto rawCount = [&] {
        auto const body = get(*engine, "/metrics").body;
        std::string const key = "mxl_replay_live_raw_pictures_total{channel=\"1\"} ";
        auto const at = body.find(key);
        return at == std::string::npos ? -1 : std::stoi(body.substr(at + key.size()));
    };
    // Not live: no grains are kept, the channel decodes the stored picture.
    engine->setAngle(1, 1);
    for (int channel = 1; channel <= engine->config().channels; ++channel)
    {
        engine->setPosition(channel, 50 * period); // out of live (channels start live)
    }
    (void)grain(100);
    engine->live(1);
    (void)engine->render(1, (100 + delay) * period);
    CHECK(rawCount() == 0);
    // Live on camera 1: the grain itself.
    auto const sent = grain(101);
    auto const shown = engine->render(1, (101 + delay) * period);
    CHECK(rawCount() == 1);
    CHECK(shown.v210 == sent);
    // And its audio, kept with it (the input hands it over before the picture); after the two grains of the fade-in.
    std::vector<float> pcm;
    for (std::uint64_t index = 102; index <= 104; ++index)
    {
        pcm.assign(960 * 2, 0.f);
        for (std::size_t i = 0; i < pcm.size(); ++i)
        {
            pcm[i] = static_cast<float>((index * 7 + i) % 100) / 200.f;
        }
        engine->ingestAudio(1, index * period, pcm, 2);
        auto const picture = grain(index);
        auto const out = engine->render(1, (index + delay) * period);
        CHECK(out.v210 == picture);
    }
    auto const last = engine->render(1, (104 + delay) * period);
    REQUIRE(last.audio.size() == pcm.size());
    CHECK(last.audio == pcm);
    CHECK(get(*engine, "/metrics").body.find("mxl_replay_live_wait_seconds_count{channel=\"1\",source=\"raw\"}") != std::string::npos);
}

TEST_CASE("operator mosaics: one stream per operator instead of the shared mosaic, in the plan, the map and the status")
{
    std::map<std::string, std::string> const ops{{"REPLAY_FORMAT", "1920x1080p50"}, {"REPLAY_CHANNELS", "2"}, {"REPLAY_OPERATORS", "2"},
        {"OP1_CHANNELS", "1"}, {"OP2_CHANNELS", "2"}, {"REPLAY_PREVIEW_MODE", "webrtc"}};
    // Off by default: the shared mosaic.
    auto const off = previewPlan(configOf(ops));
    CHECK(off.operatorMosaics.empty());
    CHECK(off.sharedPublished());
    CHECK(off.path == "mxl-replay/mosaic");

    auto on = ops;
    on["PREVIEW_OPERATOR_MOSAIC"] = "true";
    auto const cfg = configOf(on);
    auto const plan = previewPlan(cfg);
    REQUIRE(plan.operatorMosaics.size() == 2);
    CHECK_FALSE(plan.sharedPublished());
    CHECK(plan.operatorMosaics[0].op == 1);
    CHECK(plan.operatorMosaics[0].path == "mxl-replay/mosaic-op1");
    CHECK(plan.operatorMosaics[0].publishUrl == "rtsp://127.0.0.1:8854/mxl-replay/mosaic-op1");
    CHECK(plan.operatorMosaics[1].path == "mxl-replay/mosaic-op2");
    // Readers that know one mosaic get operator 1's.
    CHECK(plan.path == "mxl-replay/mosaic-op1");
    // Without the multiview streams the operators' mosaics stay.
    auto noStreams = on;
    noStreams["PREVIEW_MULTIVIEW_STREAMS"] = "false";
    CHECK(previewPlan(configOf(noStreams)).operatorMosaics.size() == 2);

    Json map;
    REQUIRE(parseJson(previewMapJson(cfg), map));
    CHECK(map.get("path")->text == "mxl-replay/mosaic-op1");
    auto const& mosaics = map.get("operators")->items;
    REQUIRE(mosaics.size() == 2);
    CHECK(mosaics[1].get("operator")->text == "2");
    CHECK(mosaics[1].get("path")->text == "mxl-replay/mosaic-op2");
    CHECK(mosaics[1].get("whep")->text == "http://10.4.4.4:8689/mxl-replay/mosaic-op2/whep");

    PreviewStatus status;
    status.state = "publishing";
    status.operatorMosaics.push_back({1, "publishing", "", "x264", 5});
    Json shown;
    REQUIRE(parseJson(previewStatusJson(cfg, status), shown));
    auto const& items = shown.get("streams")->items;
    REQUIRE(items.size() == 3);
    CHECK(items[1].get("kind")->text == "operator-mosaic");
    CHECK(items[1].get("operator")->text == "1");
    CHECK(items[1].get("frames")->text == "5");
    CHECK(items[2].get("operator")->text == "2");
    CHECK(items[2].get("state")->text == "connecting");
}

TEST_CASE("operator mosaic: the shared picture while the followed channel is live")
{
    auto dir = std::filesystem::temp_directory_path() / "mxl-replay-operator-mosaic";
    std::filesystem::remove_all(dir);
    auto const loaded = loadConfig(settings({{"REPLAY_PREVIEW_MODE", "webrtc"}, {"PREVIEW_OPERATOR_MOSAIC", "true"},
                                               {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()}}),
        {});
    Engine engine(loaded.config, loaded.flat);
    engine.openBuffer();
    PreviewMosaic shared(mosaicLayout(engine.config()), false);
    MultiviewTileCache cache;
    OperatorMosaic mosaic(engine, 1, shared, cache, 0);
    CHECK(mosaic.width() == shared.width());
    CHECK(mosaic.height() == shared.height());
    CHECK_FALSE(mosaic.onDevice());
    mosaic.refresh();
    CHECK_FALSE(mosaic.synced());
    auto const w = static_cast<std::size_t>(shared.width());
    auto const h = static_cast<std::size_t>(shared.height());
    std::vector<std::uint8_t> a(w * h * 3 / 2, 1);
    std::vector<std::uint8_t> b(w * h * 3 / 2, 2);
    REQUIRE(shared.copyTo(a.data(), shared.width(), a.data() + w * h, shared.width(), false));
    REQUIRE(mosaic.copyTo(b.data(), shared.width(), b.data() + w * h, shared.width(), false));
    CHECK(a == b);
    CHECK(mosaic.shownFrame(1) == 0);
    std::filesystem::remove_all(dir);
}

TEST_CASE("NV12 into v210: the samples at 10 bits, each chroma row for its two lines")
{
    // 14 wide: two full v210 groups and a partial one (repeats its last pixel).
    int const w = 14;
    int const h = 4;
    std::vector<std::uint8_t> luma(static_cast<std::size_t>(w * h));
    std::vector<std::uint8_t> chroma(static_cast<std::size_t>(w * h / 2));
    for (int i = 0; i < w * h; ++i)
    {
        luma[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(16 + i);
    }
    for (int i = 0; i < w * h / 2; ++i)
    {
        chroma[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(100 + i);
    }
    std::vector<std::uint8_t> v210(v210Size(w, h));
    nv12ToV210(luma.data(), w, chroma.data(), w, w, h, v210.data());
    // Back to NV12 at the same size (point-sampled, as the mosaic reads v210): the same 8-bit samples.
    std::vector<std::uint8_t> back(static_cast<std::size_t>(w * h * 3 / 2));
    v210ToNv12(v210.data(), w, h, w, h, back.data());
    CHECK(std::equal(luma.begin(), luma.end(), back.begin()));
    // Chroma: v210ToNv12 takes the even rows' chroma, which is NV12 row y/2.
    CHECK(std::equal(chroma.begin(), chroma.end(), back.begin() + w * h));
    // Three groups of six pixels, 16 bytes each.
    CHECK(v210RowBytes(w) == 48);
}

TEST_CASE("PREVIEW_MOSAIC_OUTPUT=mxl: the mosaics as MXL senders, no MediaMTX, no streams; the map gives their NMOS ids")
{
    auto const webrtc = previewPlan(configOf({{"REPLAY_PREVIEW_MODE", "webrtc"}, {"OP1_MULTIVIEW", "true"}}));
    CHECK_FALSE(webrtc.mxl);
    CHECK(webrtc.mxlMosaics.empty());
    CHECK_THROWS_AS(configOf({{"PREVIEW_MOSAIC_OUTPUT", "srt"}}), ConfigError);

    auto const cfg = configOf({{"REPLAY_PREVIEW_MODE", "webrtc"}, {"OP1_MULTIVIEW", "true"}, {"PREVIEW_MOSAIC_OUTPUT", "MXL"}});
    auto const plan = previewPlan(cfg);
    CHECK(plan.mxl);
    CHECK_FALSE(plan.ownMediamtx);
    CHECK(plan.multiview.empty());
    CHECK(plan.mxlMosaics == std::vector<int>{0});
    auto const layout = mosaicLayout(cfg);
    CHECK(plan.mxlFormat.width == layout.width);
    CHECK(plan.mxlFormat.height == layout.height);
    // 50p house: the mosaic at 25.
    CHECK(static_cast<double>(plan.mxlFormat.rateNum) / plan.mxlFormat.rateDen == doctest::Approx(25.0));
    auto const map = previewMapJson(cfg);
    auto const ids = makeNmosIds(cfg.nmosSeed);
    CHECK(map.find("\"output\":\"mxl\"") != std::string::npos);
    CHECK(map.find("\"sender\":\"" + ids.mosaicSender(0) + "\"") != std::string::npos);
    CHECK(map.find(ids.mosaicFlow(0, plan.mxlFormat.token())) != std::string::npos);

    // Per operator: one sender each, no shared one.
    auto const perOperator = configOf({{"REPLAY_PREVIEW_MODE", "webrtc"}, {"OP1_MULTIVIEW", "true"}, {"PREVIEW_OPERATOR_MOSAIC", "true"}, {"PREVIEW_MOSAIC_OUTPUT", "mxl"}});
    auto const opPlan = previewPlan(perOperator);
    CHECK(opPlan.mxlMosaics == std::vector<int>{1});
    CHECK(previewMapJson(perOperator).find("\"sender\":\"" + ids.mosaicSender(1) + "\"") != std::string::npos);
    CHECK(mosaicSenderLabel(perOperator, 1) == "Operator 1 Mosaic");
    CHECK(ids.mosaicSender(1) != ids.mosaicSender(0));
}

TEST_CASE("mosaic MXL output: every grain, also when a write takes more than half a grain")
{
    using replay::MosaicMxlOutput;
    std::uint64_t const period = 40'000'000; // 25/s
    std::uint64_t const n = 1'000'000;       // some grain
    // Started mid-grain: the next boundary.
    CHECK(MosaicMxlOutput::nextGrain(0, n * period + 30'000'000, 25, 1) == n + 1);
    // Grain n written, the write ended 22 ms in (past the half, where timestampToIndex rounds up): still n + 1.
    CHECK(MosaicMxlOutput::nextGrain(n, n * period + 22'000'000, 25, 1) == n + 1);
    CHECK(MosaicMxlOutput::nextGrain(n, n * period + 39'000'000, 25, 1) == n + 1);
    // The write overran into grain n + 1: n + 1 at once (late), not skipped.
    CHECK(MosaicMxlOutput::nextGrain(n, (n + 1) * period + 5'000'000, 25, 1) == n + 1);
    // More than a grain behind: the next boundary.
    CHECK(MosaicMxlOutput::nextGrain(n, (n + 3) * period + 5'000'000, 25, 1) == n + 4);
    // 50/2 is the same grid.
    CHECK(MosaicMxlOutput::nextGrain(n, n * period + 22'000'000, 50, 2) == n + 1);
}

TEST_CASE("nv12ToV210: SSSE3 and scalar the same words, every width, padding zero")
{
    using namespace replay;
    std::uint32_t seed = 12345;
    auto const rnd = [&seed] {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<std::uint8_t>(seed >> 24);
    };
    for (int const w : {2, 6, 8, 12, 14, 64, 1286, 1920, 3840})
    {
        int const h = 6;
        int const pitch = w + 32; // a pitch wider than the row: the reads must stay in their row
        std::vector<std::uint8_t> luma(static_cast<std::size_t>(pitch * h));
        std::vector<std::uint8_t> chroma(static_cast<std::size_t>(pitch * h / 2));
        for (auto& b : luma) b = rnd();
        for (auto& b : chroma) b = rnd();
        auto const size = v210Size(w, h);
        std::vector<std::uint8_t> scalar(size, 0xAB);
        std::vector<std::uint8_t> simd(size, 0xCD);
        nv12ToV210Rows(luma.data(), pitch, chroma.data(), pitch, w, 0, h, scalar.data(), false);
        nv12ToV210Rows(luma.data(), pitch, chroma.data(), pitch, w, 0, h, simd.data(), true);
        CAPTURE(w);
        CHECK(scalar == simd);
        // Group 0 by hand: Cb0 Y0 Cr0 in the first word.
        std::uint32_t w0 = 0;
        std::memcpy(&w0, scalar.data(), 4);
        CHECK(w0 == ((std::uint32_t{chroma[0]} << 2) | (std::uint32_t{luma[0]} << 12) | (std::uint32_t{chroma[1]} << 22)));
        // The padding after the last group is zero.
        auto const used = static_cast<std::size_t>((w + 5) / 6) * 16;
        auto const row = v210RowBytes(w);
        for (int y = 0; y < h; ++y)
        {
            CHECK(std::all_of(scalar.begin() + static_cast<long>(y * row + used), scalar.begin() + static_cast<long>((y + 1) * row), [](std::uint8_t b) { return b == 0; }));
        }
    }
}
