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

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>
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
    // 1080 − 60 − (540 + 44) − (22 + 270 + 32) = 112 lines left over: 36 before each row, 40 after the last.
    for (int i = 0; i < 2; ++i)
    {
        auto const& tile = layout.tiles[static_cast<std::size_t>(i)];
        CHECK(tile.kind == "channel");
        CHECK(tile.index == i + 1);
        CHECK(tile.rect.x == 960 * i);
        CHECK(tile.rect.y == 96);
        CHECK(tile.rect.w == 960);
        CHECK(tile.rect.h == 540);
        // The caption band right under the picture; no strip.
        CHECK(tile.caption.x == 960 * i);
        CHECK(tile.caption.y == 636);
        CHECK(tile.caption.w == 960);
        CHECK(tile.caption.h == 44);
        CHECK(tile.strip.h == 0);
    }
    for (int i = 0; i < 4; ++i)
    {
        auto const& tile = layout.tiles[static_cast<std::size_t>(2 + i)];
        CHECK(tile.kind == "camera");
        CHECK(tile.index == i + 1);
        CHECK(tile.rect.x == 480 * i);
        CHECK(tile.rect.y == 738);
        CHECK(tile.rect.w == 480);
        CHECK(tile.rect.h == 270);
        // The strip band right above the picture, the caption band right under it.
        CHECK(tile.strip.x == 480 * i);
        CHECK(tile.strip.y == 716);
        CHECK(tile.strip.w == 480);
        CHECK(tile.strip.h == 22);
        CHECK(tile.caption.y == 1008);
        CHECK(tile.caption.h == 32);
    }
    // No large empty band: the last caption ends 40 lines above the bottom.
    CHECK(1080 - (layout.tiles[5].caption.y + layout.tiles[5].caption.h) == 40);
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
        auto const& tile = layout.tiles[i];
        auto const& r = tile.rect;
        CHECK(tile.kind == "camera");
        CHECK(even(r));
        CHECK(even(tile.strip));
        CHECK(even(tile.caption));
        CHECK(r.w == 320);
        CHECK(r.h == 180);
        CHECK(tile.strip.y + tile.strip.h == r.y);
        CHECK(tile.caption.y == r.y + r.h);
        CHECK(tile.strip.y >= 644);
        CHECK(tile.caption.y + tile.caption.h <= 1080);
        CHECK(r.x + r.w <= 1920);
    }
    // Six a row, each row 14 + 180 + 22 lines.
    CHECK(layout.tiles[7].rect.x == 1600);
    CHECK(layout.tiles[8].rect.x == 0);
    CHECK(layout.tiles[2].rect.y == 658);
    CHECK(layout.tiles[8].rect.y == 874);
}

TEST_CASE("multiview layout: 720p and 2160p are the 1080 layout scaled, one channel centred")
{
    auto const hd = multiviewLayout(1280, 720, {1, 2}, {1, 2, 3, 4});
    CHECK(hd.header.h == 40);
    CHECK(hd.tiles[0].rect.y == 64);
    CHECK(hd.tiles[1].rect.x == 640);
    CHECK(hd.tiles[1].rect.w == 640);
    CHECK(hd.tiles[1].rect.h == 360);
    CHECK(hd.tiles[2].rect.y == 492);
    CHECK(hd.tiles[5].rect.x == 960);
    CHECK(hd.tiles[5].rect.w == 320);
    CHECK(hd.tiles[5].rect.h == 180);
    for (auto const& tile : hd.tiles)
    {
        CHECK(even(tile.rect));
        CHECK(even(tile.caption));
        CHECK(even(tile.strip));
    }
    auto const uhd = multiviewLayout(3840, 2160, {3}, {1, 2});
    REQUIRE(uhd.tiles.size() == 3);
    CHECK(uhd.tiles[0].index == 3);
    CHECK(uhd.tiles[0].rect.x == 960);
    CHECK(uhd.tiles[0].rect.w == 1920);
    CHECK(uhd.tiles[0].rect.h == 1080);
    CHECK(uhd.tiles[1].rect.y == 1476);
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

TEST_CASE("scaled tiles: the half-size v210 box, the copy and the bands match the reference")
{
    // A noisy 384×216 picture.
    Frame10 source;
    source.allocate(384, 216);
    unsigned seed = 7;
    auto const next = [&seed] {
        seed = seed * 1103515245u + 12345u;
        return static_cast<std::uint16_t>(64 + (seed >> 16) % 877);
    };
    for (auto& v : source.y)
    {
        v = next();
    }
    for (auto& v : source.cb)
    {
        v = next();
    }
    for (auto& v : source.cr)
    {
        v = next();
    }
    std::vector<std::uint8_t> v210(v210Size(384, 216));
    packV210(source, v210.data(), 0);
    Frame10 canvas;
    canvas.allocate(400, 240);
    TileRect const rect{8, 10, 192, 108};
    scaleV210Into(canvas, rect, v210.data(), 384, 216);
    Frame10 banded;
    banded.allocate(400, 240);
    for (int band = 0; band < 3; ++band)
    {
        scaleV210Into(banded, rect, v210.data(), 384, 216, rect.h * band / 3, rect.h * (band + 1) / 3);
    }
    CHECK(banded.y == canvas.y);
    CHECK(banded.cb == canvas.cb);
    Frame10 fromFrame;
    fromFrame.allocate(400, 240);
    scaleFrameInto(fromFrame, rect, source);
    int wrong = 0;
    for (int y = 0; y < rect.h; ++y)
    {
        for (int x = 0; x < rect.w; ++x)
        {
            auto const at = [&](int sx, int sy) { return source.y[static_cast<std::size_t>(sy * 384 + sx)]; };
            int const box = (at(2 * x, 2 * y) + at(2 * x + 1, 2 * y) + at(2 * x, 2 * y + 1) + at(2 * x + 1, 2 * y + 1) + 2) >> 2;
            auto const i = static_cast<std::size_t>((rect.y + y) * 400 + rect.x + x);
            wrong += canvas.y[i] != box || fromFrame.y[i] != box ? 1 : 0;
        }
        for (int x = 0; x < rect.w / 2; ++x)
        {
            auto const at = [&](int sx, int sy) { return source.cr[static_cast<std::size_t>(sy * 192 + sx)]; };
            int const box = (at(2 * x, 2 * y) + at(2 * x + 1, 2 * y) + at(2 * x, 2 * y + 1) + at(2 * x + 1, 2 * y + 1) + 2) >> 2;
            auto const i = static_cast<std::size_t>((rect.y + y) * 200 + rect.x / 2 + x);
            wrong += canvas.cr[i] != box || fromFrame.cr[i] != box ? 1 : 0;
        }
    }
    CHECK(wrong == 0);
    // Exactly the tile's size: copied.
    Frame10 tile;
    tile.allocate(192, 108);
    scaleFrameInto(tile, {0, 0, 192, 108}, source);
    Frame10 copy;
    copy.allocate(400, 240);
    scaleFrameInto(copy, {100, 20, 192, 108}, tile);
    CHECK(copy.y[static_cast<std::size_t>(20 * 400 + 100)] == tile.y[0]);
    CHECK(copy.y[static_cast<std::size_t>(127 * 400 + 291)] == tile.y.back());
}

TEST_CASE("overlay: a region drawn again and a rectangle packed again give the picture drawn whole")
{
    Frame10 base;
    base.allocate(240, 64);
    base.fill(300, 400, 600);
    auto const draw = [](Overlay& o, std::string const& tc) {
        o.fillRect(0, 0, 240, 20, {14, 18, 24, 255});
        o.text(4, 2, "HEADER", 16, {255, 255, 255, 255});
        o.fillRect(120, 30, 116, 24, {24, 30, 38, 255});
        o.text(124, 32, tc, 16, {255, 255, 255, 255});
    };
    Overlay whole;
    whole.resize(240, 64);
    drawOverlay(whole, [&](Overlay& o) { draw(o, "00:00:00:02"); });
    PreparedOverlay wholePrepared;
    prepareOverlay(whole, wholePrepared);
    std::vector<std::uint8_t> expected(v210Size(240, 64));
    packV210WithOverlay(base, &wholePrepared, expected.data());

    // The same, the timecode region drawn over an older one and only its rectangle prepared and packed again.
    Overlay parts;
    parts.resize(240, 64);
    drawOverlay(parts, [&](Overlay& o) { draw(o, "00:00:00:01"); });
    PreparedOverlay prepared;
    prepareOverlay(parts, prepared);
    std::vector<std::uint8_t> picture(v210Size(240, 64));
    packV210WithOverlay(base, &prepared, picture.data());
    CHECK(picture != expected);
    drawOverlayRegion(parts, 120, 30, 116, 24, [&](Overlay& o) {
        o.fillRect(120, 30, 116, 24, {24, 30, 38, 255});
        o.text(124, 32, "00:00:00:02", 16, {255, 255, 255, 255});
    });
    CHECK(parts.rgba == whole.rgba);
    prepareOverlayRect(parts, prepared, 120, 30, 116, 24);
    packV210RectWithOverlay(base, &prepared, picture.data(), 120, 30, 116, 24);
    CHECK(picture == expected);
}

TEST_CASE("the composer redraws only what changed and gives the picture a new composer draws whole")
{
    Bench bench("mxl-replay-composer-dirty", "384x216p50", 2, 2, {{"OP1_MULTIVIEW", "true"}});
    auto& engine = *bench.engine;
    for (int i = 0; i < 40; ++i)
    {
        bench.record(1, static_cast<std::uint64_t>(i) * kHouse, static_cast<std::uint16_t>(lumaOf(1, i % 20)));
        bench.record(2, static_cast<std::uint64_t>(i) * kHouse, static_cast<std::uint16_t>(lumaOf(2, i % 20)));
    }
    engine.setPosition(1, 3 * kHouse);
    engine.setPosition(2, 3 * kHouse);
    engine.play(1);
    MultiviewTileCache cache;
    MultiviewComposer composer(engine, 1, cache, 2);
    std::uint64_t grain = 3000;
    for (int i = 0; i < 6; ++i, grain += 2)
    {
        (void)engine.render(1, grain * kHouse);
        (void)engine.render(2, grain * kHouse);
        (void)composer.compose(grain * kHouse);
    }
    engine.pause(1);
    (void)engine.render(1, grain * kHouse);
    (void)engine.render(2, grain * kHouse);
    auto const picture = composer.compose(grain * kHouse);
    // Playing, less than the whole picture was packed on each compose after the first.
    CHECK(composer.counts().packedPixels < composer.counts().composes * 384u * 216u);
    MultiviewComposer fresh(engine, 1, cache, 0);
    CHECK(fresh.compose(grain * kHouse) == picture);
    CHECK(*composer.latest() == picture);
}

TEST_CASE("multiview stream: the composer hands each tile grain's picture over, the source scales it to NV12")
{
    Bench bench("mxl-replay-composer-stream", "384x216p50", 2, 2, {{"OP1_MULTIVIEW", "true"}});
    auto& engine = *bench.engine;
    for (int i = 0; i < 10; ++i)
    {
        bench.record(1, static_cast<std::uint64_t>(i) * kHouse, 700);
        bench.record(2, static_cast<std::uint64_t>(i) * kHouse, 300);
    }
    engine.setPosition(1, 3 * kHouse);
    engine.setPosition(2, 3 * kHouse);
    MultiviewTileCache cache;
    auto composer = std::make_shared<MultiviewComposer>(engine, 1, cache, 1);
    (void)engine.render(1, 3000 * kHouse);
    (void)engine.render(2, 3000 * kHouse);
    auto const picture = composer->compose(3000 * kHouse);

    // Half size: each NV12 luma is the 2x2 box of the composed picture, 10 to 8 bits.
    MultiviewPreviewSource source(composer, 192, 108);
    CHECK_FALSE(source.onDevice());
    std::vector<std::uint8_t> luma(200 * 108);
    std::vector<std::uint8_t> chroma(200 * 54);
    CHECK_FALSE(source.copyTo(luma.data(), 200, chroma.data(), 200, true));
    REQUIRE(source.copyTo(luma.data(), 200, chroma.data(), 200, false));
    for (auto const& tile : composer->layout().tiles)
    {
        auto const& r = tile.rect;
        int const want = centreLuma(picture, 384, 216, r) >> 2;
        int const got = luma[static_cast<std::size_t>((r.y + r.h / 2) / 2 * 200 + (r.x + r.w / 2) / 2)];
        CHECK(std::abs(got - want) <= 2);
    }
    // Neutral chroma stays neutral (the cameras are grey).
    auto const& cam = composer->layout().tiles.back().rect;
    auto const pair = static_cast<std::size_t>((cam.y + cam.h / 2) / 4 * 200 + ((cam.x + cam.w / 2) / 2 & ~1));
    CHECK(std::abs(chroma[pair] - 128) <= 1);
    CHECK(std::abs(chroma[pair + 1] - 128) <= 1);

    // run(): the hook gets each compose's tile grain (every second house grain at 50p).
    std::vector<std::uint64_t> handed;
    std::mutex mutex;
    composer->onComposed([&](std::uint64_t tai) {
        std::lock_guard lock{mutex};
        handed.push_back(tai);
    });
    std::atomic<bool> stop{false};
    std::thread thread([&] { composer->run(stop); });
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    stop = true;
    thread.join();
    std::lock_guard lock{mutex};
    REQUIRE(handed.size() >= 3);
    for (std::size_t i = 0; i < handed.size(); ++i)
    {
        CHECK(handed[i] % (2 * kHouse) == 0);
        if (i > 0)
        {
            CHECK(handed[i] > handed[i - 1]);
        }
    }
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
    for (int i = 0; i < 64; ++i)
    {
        for (int camera = 1; camera <= 4; ++camera)
        {
            bench.record(camera, static_cast<std::uint64_t>(i) * kHouse, static_cast<std::uint16_t>(100 + camera * 100 + i * 5), 400, 600);
        }
    }
    // With no workers (the CPU a compose costs) and with the default ones (how long it takes).
    for (int workers : {0, -1})
    {
        MultiviewTileCache cache;
        MultiviewComposer composer(engine, 1, cache, workers);
        engine.setPosition(1, 1 * kHouse);
        engine.setPosition(2, 1 * kHouse);
        engine.play(1);
        engine.play(2);
        std::uint64_t grain = 2000;
        // Two grains of both channels, then one compose (the tile rate at 50p); the mean of `count` composes.
        auto const measure = [&](int count) {
            double seconds = 0;
            for (int i = 0; i < count; ++i)
            {
                for (int k = 0; k < 2; ++k, ++grain)
                {
                    (void)engine.render(1, grain * kHouse);
                    (void)engine.render(2, grain * kHouse);
                }
                auto const began = std::chrono::steady_clock::now();
                (void)composer.compose(grain * kHouse);
                seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
            }
            return seconds / count * 1000;
        };
        (void)measure(1); // the first picture draws everything
        auto const composes = composer.counts().composes;
        auto const decodes = cache.decodes();
        auto const playing = measure(10);
        CHECK(composer.counts().composes == composes + 10);
        CHECK(cache.decodes() >= decodes + 4 * 9);
        // The followed channel paused (the cameras stand still), the other still playing.
        engine.pause(1);
        (void)measure(1);
        auto const decoded = cache.decodes();
        auto const oneLive = measure(10);
        CHECK(cache.decodes() == decoded);
        // Both paused: nothing changed, nothing composed.
        engine.pause(2);
        (void)measure(2);
        auto const still = composer.counts().composes;
        auto const paused = measure(10);
        CHECK(composer.counts().composes == still);
        MESSAGE("multiview compose at 1080p (2 channels, 4 cameras, overlay " << std::string(overlayUsesBlend2d() ? "blend2d" : "bitmap") << ", "
                                                                         << (workers == 0 ? std::string("no workers") : "default workers")
                                                                         << "): playing " << playing << " ms, followed paused and the other playing "
                                                                         << oneLive << " ms, all paused " << paused << " ms");
    }
}
