// The operators' multiview picture (docs/plans/multiview.md §3): its layout, the overlay, the composer and its endpoints.
#include "app/composer.hpp"
#include "app/engine.hpp"
#include "config/config.hpp"
#include "media/overlay.hpp"
#include "media/scale.hpp"
#include "media/v210.hpp"
#include "ops/api.hpp"
#include "playout/multiview.hpp"
#include "util/json.hpp"

#include <doctest/doctest.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>

using namespace replay;

namespace
{
constexpr std::uint64_t kHouse = 20000000ull; // 50p

struct Bench
{
    std::filesystem::path dir;
    std::unique_ptr<Engine> engine;

    Bench(char const* name, std::string const& format, int cameras, int channels, std::map<std::string, std::string> extra = {})
        : dir(std::filesystem::temp_directory_path() / name)
    {
        std::filesystem::remove_all(dir);
        std::map<std::string, std::string> env{{"REPLAY_FORMAT", format}, {"REPLAY_INPUTS", std::to_string(cameras)},
            {"REPLAY_CHANNELS", std::to_string(channels)}, {"REPLAY_BUFFER_HOURS", "0.01"}, {"REPLAY_STORAGE_DIR", (dir / "media").string()},
            {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"REPLAY_PROTECT_MAX_PCT", "90"},
            {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}};
        for (auto const& [key, value] : extra)
        {
            env[key] = value;
        }
        auto const loaded = loadConfig(env, {});
        engine = std::make_unique<Engine>(loaded.config, loaded.flat);
        engine->openBuffer();
    }
    ~Bench() { std::filesystem::remove_all(dir); }

    // A flat picture: luma `y`, chroma (cb, cr).
    void record(int camera, std::uint64_t taiNs, std::uint16_t y, std::uint16_t cb = 512, std::uint16_t cr = 512) const
    {
        Frame10 frame;
        frame.allocate(engine->config().format.width, engine->config().format.height);
        frame.fill(y, cb, cr);
        engine->ingestVideo(camera, 1, taiNs, std::move(frame));
    }
};

HttpResponse call(Engine& engine, std::string method, std::string path)
{
    HttpRequest request;
    request.method = std::move(method);
    request.path = std::move(path);
    return handleApi(engine, request, "");
}

// The luma at the centre of `rect` of a packed picture.
int centreLuma(std::vector<std::uint8_t> const& v210, int width, int height, MultiviewRect const& rect)
{
    Frame10 frame;
    frame.allocate(width, height);
    unpackV210(v210.data(), 0, frame);
    return frame.y[static_cast<std::size_t>((rect.y + rect.h / 2) * width + rect.x + rect.w / 2)];
}

bool even(MultiviewRect const& r)
{
    return r.x % 2 == 0 && r.y % 2 == 0 && r.w % 2 == 0 && r.h % 2 == 0;
}

// Luma of camera 1 or 2's frame `i`: a distinct flat colour per camera and stored frame.
int lumaOf(int camera, int i)
{
    return (camera == 1 ? 100 : 500) + i * 20;
}
} // namespace

TEST_CASE("multiview layout: two channels and four cameras at 1080")
{
    auto const layout = multiviewLayout(1920, 1080, {1, 2}, {1, 2, 3, 4});
    CHECK(layout.width == 1920);
    CHECK(layout.height == 1080);
    CHECK(layout.header.x == 0);
    CHECK(layout.header.y == 0);
    CHECK(layout.header.w == 1920);
    CHECK(layout.header.h == 60);
    REQUIRE(layout.tiles.size() == 6);
    for (int i = 0; i < 2; ++i)
    {
        auto const& tile = layout.tiles[static_cast<std::size_t>(i)];
        CHECK(tile.kind == "channel");
        CHECK(tile.index == i + 1);
        CHECK(tile.rect.x == 960 * i);
        CHECK(tile.rect.y == 60);
        CHECK(tile.rect.w == 960);
        CHECK(tile.rect.h == 540);
    }
    for (int i = 0; i < 4; ++i)
    {
        auto const& tile = layout.tiles[static_cast<std::size_t>(2 + i)];
        CHECK(tile.kind == "camera");
        CHECK(tile.index == i + 1);
        CHECK(tile.rect.x == 480 * i);
        CHECK(tile.rect.y == 600);
        CHECK(tile.rect.w == 480);
        CHECK(tile.rect.h == 270);
    }
}

TEST_CASE("multiview layout: twelve cameras get smaller tiles that fit")
{
    std::vector<int> cameras;
    for (int i = 1; i <= 12; ++i)
    {
        cameras.push_back(i);
    }
    auto const layout = multiviewLayout(1920, 1080, {1, 2}, cameras);
    REQUIRE(layout.tiles.size() == 14);
    for (std::size_t i = 2; i < layout.tiles.size(); ++i)
    {
        auto const& r = layout.tiles[i].rect;
        CHECK(layout.tiles[i].kind == "camera");
        CHECK(even(r));
        CHECK(r.w == 320);
        CHECK(r.h == 180);
        CHECK(r.y >= 600);
        CHECK(r.y + r.h <= 1080);
        CHECK(r.x + r.w <= 1920);
    }
    // Six a row.
    CHECK(layout.tiles[7].rect.x == 1600);
    CHECK(layout.tiles[8].rect.x == 0);
    CHECK(layout.tiles[8].rect.y == 780);
}

TEST_CASE("multiview layout: 720p and 2160p are the 1080 layout scaled, one channel centred")
{
    auto const hd = multiviewLayout(1280, 720, {1, 2}, {1, 2, 3, 4});
    CHECK(hd.header.h == 40);
    CHECK(hd.tiles[1].rect.x == 640);
    CHECK(hd.tiles[1].rect.w == 640);
    CHECK(hd.tiles[1].rect.h == 360);
    CHECK(hd.tiles[2].rect.y == 400);
    CHECK(hd.tiles[5].rect.x == 960);
    CHECK(hd.tiles[5].rect.w == 320);
    CHECK(hd.tiles[5].rect.h == 180);
    for (auto const& tile : hd.tiles)
    {
        CHECK(even(tile.rect));
    }
    auto const uhd = multiviewLayout(3840, 2160, {3}, {1, 2});
    REQUIRE(uhd.tiles.size() == 3);
    CHECK(uhd.tiles[0].index == 3);
    CHECK(uhd.tiles[0].rect.x == 960);
    CHECK(uhd.tiles[0].rect.w == 1920);
    CHECK(uhd.tiles[0].rect.h == 1080);
    CHECK(uhd.tiles[1].rect.y == 1200);
    CHECK(uhd.tiles[1].rect.w == 960);
}

TEST_CASE("overlay: text draws pixels and blends onto the packed picture")
{
    Overlay overlay;
    overlay.resize(256, 64);
    drawOverlay(overlay, [](Overlay& o) { o.text(4, 4, "CAM 1 00:00:01:02", 24, {255, 255, 255, 255}); });
    std::size_t opaque = 0;
    for (std::size_t i = 3; i < overlay.rgba.size(); i += 4)
    {
        opaque += overlay.rgba[i] != 0 ? 1 : 0;
    }
    CHECK(opaque > 100);
    CHECK(overlay.textWidth("CAM 1", 24) > 24);
    CHECK(overlay.textWidth("CAM 1 longer", 24) > overlay.textWidth("CAM 1", 24));
    CHECK(overlay.textWidth(fitText(overlay, "a very long camera label", 24, 80), 24) <= 80);

    // White text on black: luma rises where the overlay is, the base stays.
    Frame10 base;
    base.allocate(256, 64);
    base.fill(64, 512, 512);
    auto const prepared = prepareOverlay(overlay);
    std::vector<std::uint8_t> v210(v210Size(256, 64));
    packV210WithOverlay(base, &prepared, v210.data());
    Frame10 out;
    out.allocate(256, 64);
    unpackV210(v210.data(), 0, out);
    int bright = 0;
    for (auto const sample : out.y)
    {
        bright += sample > 700 ? 1 : 0;
    }
    CHECK(bright > 50);
    CHECK(out.y.back() == 64);
    CHECK(base.y.front() == 64);
}

TEST_CASE("scaled tiles: a flat picture stays flat, from v210 and from a frame")
{
    Frame10 source;
    source.allocate(192, 108);
    source.fill(700, 300, 800);
    std::vector<std::uint8_t> v210(v210Size(192, 108));
    packV210(source, v210.data(), 0);
    Frame10 canvas;
    canvas.allocate(200, 100);
    canvas.fill(64, 512, 512);
    scaleV210Into(canvas, {10, 20, 96, 54}, v210.data(), 192, 108);
    scaleFrameInto(canvas, {110, 20, 48, 30}, source);
    CHECK(canvas.y[static_cast<std::size_t>(20 * 200 + 10)] == 700);
    CHECK(canvas.y[static_cast<std::size_t>(73 * 200 + 105)] == 700);
    CHECK(canvas.cb[static_cast<std::size_t>(40 * 100 + 30)] == 300);
    CHECK(canvas.cr[static_cast<std::size_t>(40 * 100 + 30)] == 800);
    CHECK(canvas.y[static_cast<std::size_t>(30 * 200 + 120)] == 700);
    // Outside the tiles: untouched.
    CHECK(canvas.y[static_cast<std::size_t>(20 * 200 + 8)] == 64);
    CHECK(canvas.y[static_cast<std::size_t>(74 * 200 + 50)] == 64);
    CHECK(canvas.y[static_cast<std::size_t>(30 * 200 + 158)] == 64);
    // An odd x or width would read before the rectangle's first tap: not drawn.
    auto const before = canvas.y;
    scaleFrameInto(canvas, {3, 0, 48, 30}, source);
    scaleV210Into(canvas, {3, 0, 48, 30}, v210.data(), 192, 108);
    scaleFrameInto(canvas, {0, 0, 47, 30}, source);
    CHECK(canvas.y == before);
}

TEST_CASE("the composer shows each camera's synced frame and decodes nothing while paused")
{
    // Two operators with one channel each, both composing; three cameras.
    Bench bench("mxl-replay-composer", "384x216p50", 3, 2,
        {{"REPLAY_OPERATORS", "2"}, {"OP1_CHANNELS", "1"}, {"OP2_CHANNELS", "2"}, {"OP1_MULTIVIEW", "true"}, {"OP2_MULTIVIEW", "true"}});
    auto& engine = *bench.engine;
    for (int i = 0; i < 20; ++i)
    {
        bench.record(1, static_cast<std::uint64_t>(i) * kHouse, static_cast<std::uint16_t>(lumaOf(1, i)));
        bench.record(2, static_cast<std::uint64_t>(i) * kHouse, static_cast<std::uint16_t>(lumaOf(2, i)));
        // Camera 3 stops after frame 9.
        if (i < 10)
        {
            bench.record(3, static_cast<std::uint64_t>(i) * kHouse, 500);
        }
    }
    auto const lumaAt = lumaOf;
    engine.setPosition(1, 5 * kHouse);
    engine.setPosition(2, 5 * kHouse);
    (void)engine.render(1, 1000 * kHouse);
    (void)engine.render(2, 1000 * kHouse);
    MultiviewTileCache cache;
    MultiviewComposer one(engine, 1, cache);
    MultiviewComposer two(engine, 2, cache);
    auto const& layout = one.layout();
    REQUIRE(layout.tiles.size() == 4);
    CHECK(layout.tiles[0].kind == "channel");
    auto const camTile = [&](int camera) { return layout.tiles[static_cast<std::size_t>(camera)].rect; };

    auto picture = one.compose(1000 * kHouse);
    REQUIRE(picture.size() == v210Size(384, 216));
    // JPEG keeps a flat picture within a step or two.
    CHECK(std::abs(centreLuma(picture, 384, 216, camTile(1)) - lumaAt(1, 5)) <= 4);
    CHECK(std::abs(centreLuma(picture, 384, 216, camTile(2)) - lumaAt(2, 5)) <= 4);
    CHECK(std::abs(centreLuma(picture, 384, 216, camTile(3)) - 500) <= 4);
    // The channel tile: its last output picture (camera 1, frame 5).
    CHECK(std::abs(centreLuma(picture, 384, 216, layout.tiles[0].rect) - lumaAt(1, 5)) <= 4);
    CHECK(cache.decodes() == 3);
    CHECK(one.counts().drawn == 4);

    // The other operator shows the same frames: decoded once, for both.
    (void)two.compose(1000 * kHouse);
    CHECK(cache.decodes() == 3);

    // Paused: the same frames on every tile grain, nothing decoded or composed again.
    auto const composes = one.counts().composes;
    for (std::uint64_t grain = 1001; grain <= 1010; ++grain)
    {
        (void)engine.render(1, grain * kHouse);
        (void)one.compose(grain * kHouse);
    }
    CHECK(cache.decodes() == 3);
    CHECK(one.counts().repeat >= 4 * 5);
    CHECK(one.counts().composes == composes);
    CHECK(one.counts().drawn == 4);

    // A new position: every camera at the new frame, camera 3 has none there.
    engine.setPosition(1, 12 * kHouse);
    (void)engine.render(1, 1012 * kHouse);
    picture = one.compose(1012 * kHouse);
    CHECK(std::abs(centreLuma(picture, 384, 216, camTile(1)) - lumaAt(1, 12)) <= 4);
    CHECK(std::abs(centreLuma(picture, 384, 216, camTile(2)) - lumaAt(2, 12)) <= 4);
    // NO FRAME: a black tile (beside its text).
    auto const none = camTile(3);
    CHECK(centreLuma(picture, 384, 216, {none.x + 1, none.y + 2, 2, 8}) == 64);
    CHECK(cache.decodes() == 5);
    CHECK(one.counts().missing >= 1);
    CHECK(one.counts().overlays >= 2);

    // Its preview: from the last composed picture.
    auto const response = call(engine, "GET", "/api/v1/operators/1/multiview/preview.jpg");
    CHECK(response.status == 200);
    CHECK(response.contentType == "image/jpeg");
    auto const layoutResponse = call(engine, "GET", "/api/v1/operators/1/multiview/layout");
    REQUIRE(layoutResponse.status == 200);
    Json doc;
    REQUIRE(parseJson(layoutResponse.body, doc));
    CHECK(doc.get("width")->text == "384");
    REQUIRE(doc.get("tiles")->items.size() == 4);
    CHECK(doc.get("tiles")->items[0].get("kind")->text == "channel");
    CHECK(doc.get("tiles")->items[3].get("kind")->text == "camera");
    CHECK(doc.get("tiles")->items[3].get("index")->text == "3");
    CHECK(engine.metrics().render().find("multiview_tiles_total{operator=\"1\",result=\"repeat\"}") != std::string::npos);
    CHECK(engine.metrics().render().find("multiview_compose_seconds") != std::string::npos);
}

TEST_CASE("multiview state: the channels' pictures by reference, labels and the followed channel's state")
{
    Bench bench("mxl-replay-composer-state", "64x32p50", 1, 1, {{"CH1_LABEL", "Replay A"}});
    auto& engine = *bench.engine;
    for (int i = 0; i < 10; ++i)
    {
        bench.record(1, static_cast<std::uint64_t>(i) * kHouse, 300);
    }
    engine.setPosition(1, 5 * kHouse);
    (void)engine.render(1, 100 * kHouse);
    MultiviewState state;
    std::vector<std::shared_ptr<std::vector<std::uint8_t> const>> pictures;
    REQUIRE(engine.multiviewState(1, state, &pictures));
    REQUIRE(pictures.size() == 1);
    REQUIRE(pictures[0]);
    auto const first = pictures[0];
    auto const bytes = *first;
    // Nothing is copied: the same picture until the channel renders again.
    REQUIRE(engine.multiviewState(1, state, &pictures));
    CHECK(pictures[0] == first);
    (void)engine.render(1, 101 * kHouse);
    REQUIRE(engine.multiviewState(1, state, &pictures));
    CHECK(pictures[0] != first);
    // A picture handed out is never written into.
    CHECK(*first == bytes);
    // The header shows the state as the channel tile does, not a speed while it stands still.
    CHECK(state.state == state.channels[0].state);
    CHECK(state.state != "PLAY");
    REQUIRE(state.cameras.size() == 1);
    REQUIRE(state.cameras[0].on.size() == 1);
    CHECK(state.cameras[0].on[0].channel == 1);
    CHECK(state.cameras[0].on[0].label == "Replay A");
    // The channel preview still comes from the last picture.
    CHECK_FALSE(engine.previewJpeg(1).empty());
    engine.live(1);
    (void)engine.render(1, 102 * kHouse);
    REQUIRE(engine.multiviewState(1, state, &pictures));
    CHECK(state.state == "LIVE");
}

TEST_CASE("multiview preview: 404 without OP<n>_MULTIVIEW or a picture")
{
    Bench bench("mxl-replay-composer-off", "64x32p50", 1, 1);
    auto& engine = *bench.engine;
    CHECK(call(engine, "GET", "/api/v1/operators/1/multiview/preview.jpg").status == 404);
    CHECK(call(engine, "GET", "/api/v1/operators/9/multiview/preview.jpg").status == 404);
    // The layout is there either way (the UI maps clicks before the sender is turned on).
    CHECK(call(engine, "GET", "/api/v1/operators/1/multiview/layout").status == 200);

    Bench on("mxl-replay-composer-on", "64x32p50", 1, 1, {{"OP1_MULTIVIEW", "true"}});
    // Nothing composed yet.
    CHECK(call(*on.engine, "GET", "/api/v1/operators/1/multiview/preview.jpg").status == 404);
}

TEST_CASE("compose time at 1080p50: two channels, four cameras")
{
    Bench bench("mxl-replay-composer-1080", "1920x1080p50", 4, 2, {{"OP1_MULTIVIEW", "true"}});
    auto& engine = *bench.engine;
    for (int i = 0; i < 12; ++i)
    {
        for (int camera = 1; camera <= 4; ++camera)
        {
            bench.record(camera, static_cast<std::uint64_t>(i) * kHouse, static_cast<std::uint16_t>(100 + camera * 100 + i * 10), 400, 600);
        }
    }
    MultiviewTileCache cache;
    MultiviewComposer composer(engine, 1, cache);
    engine.setPosition(1, 1 * kHouse);
    engine.setPosition(2, 1 * kHouse);
    engine.play(1);
    engine.play(2);
    int composed = 0;
    double seconds = 0;
    for (std::uint64_t grain = 2000; grain < 2020; grain += 2)
    {
        (void)engine.render(1, grain * kHouse);
        (void)engine.render(2, grain * kHouse);
        auto const began = std::chrono::steady_clock::now();
        (void)composer.compose(grain * kHouse);
        seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
        ++composed;
    }
    MESSAGE("multiview compose at 1080p (2 channels, 4 cameras, playing): " << seconds / composed * 1000 << " ms per picture, " << cache.decodes()
                                                                            << " decodes, overlay " << std::string(overlayUsesBlend2d() ? "blend2d" : "bitmap"));
    CHECK(composer.counts().composes == static_cast<std::uint64_t>(composed));
    CHECK(cache.decodes() >= 4);
}

