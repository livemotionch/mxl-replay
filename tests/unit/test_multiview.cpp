// The synced pick (docs/plans/multiview.md §2), the camera preview at a position and clips of chosen angles (§4).
#include "app/engine.hpp"
#include "config/config.hpp"
#include "ops/api.hpp"
#include "playout/multiview.hpp"
#include "util/json.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>
#include <string>

using namespace replay;

namespace
{
constexpr std::uint64_t kHouse = 20000000ull; // 50p

// A camera whose stored frames are `frames` (TAI ns), looked up as FrameRing::nearestNs does.
MultiviewSource camera(int index, std::uint64_t periodNs, std::set<std::uint64_t> const& frames)
{
    return {index, periodNs, [frames](std::uint64_t ns) -> std::uint64_t {
                if (frames.empty())
                {
                    return 0;
                }
                auto const after = frames.lower_bound(ns);
                if (after == frames.begin())
                {
                    return *after;
                }
                auto const before = std::prev(after);
                if (after == frames.end() || ns - *before <= *after - ns)
                {
                    return *before;
                }
                return *after;
            }};
}

std::set<std::uint64_t> every(std::uint64_t period, int count, std::uint64_t from = 0)
{
    std::set<std::uint64_t> frames;
    for (int i = 0; i < count; ++i)
    {
        frames.insert(from + static_cast<std::uint64_t>(i) * period);
    }
    return frames;
}

struct Bench
{
    std::filesystem::path dir;
    std::unique_ptr<Engine> engine;

    Bench(char const* name, int cameras, int channels, std::map<std::string, std::string> extra = {})
        : dir(std::filesystem::temp_directory_path() / name)
    {
        std::filesystem::remove_all(dir);
        std::map<std::string, std::string> env{{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", std::to_string(cameras)},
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

    void record(int camera, std::uint64_t taiNs) const
    {
        Frame10 frame;
        frame.allocate(64, 32);
        frame.fill(300, 512, 512);
        engine->ingestVideo(camera, 1, taiNs, std::move(frame));
    }

    [[nodiscard]] Json multiview(int op = 1) const
    {
        Json doc;
        REQUIRE(parseJson(engine->statusJson(), doc));
        return *doc.get("operators")->items.at(static_cast<std::size_t>(op - 1)).get("multiview");
    }
};

HttpResponse call(Engine& engine, std::string method, std::string path, std::string body = {}, std::string query = {})
{
    HttpRequest request;
    request.method = std::move(method);
    request.path = std::move(path);
    request.body = std::move(body);
    request.query = std::move(query);
    return handleApi(engine, request);
}
} // namespace

TEST_CASE("house-rate cameras show the same frame")
{
    auto const frames = every(kHouse, 10);
    auto const tiles = multiviewPick({camera(1, kHouse, frames), camera(2, kHouse, frames)}, 4 * kHouse, 1);
    REQUIRE(tiles.size() == 2);
    for (auto const& tile : tiles)
    {
        CHECK(tile.found);
        CHECK(tile.frameNs == 4 * kHouse);
        CHECK(tile.offsetNs == 0);
    }
    CHECK(tiles[0].camera == 1);
    CHECK(tiles[1].camera == 2);
}

TEST_CASE("a gap shows no frame, never a distant one")
{
    // Camera 2 stopped recording after frame 3.
    auto const tiles = multiviewPick({camera(1, kHouse, every(kHouse, 10)), camera(2, kHouse, every(kHouse, 4)), camera(3, kHouse, {})}, 8 * kHouse, 1);
    CHECK(tiles[0].found);
    CHECK_FALSE(tiles[1].found);
    CHECK_FALSE(tiles[2].found);
}

TEST_CASE("half a source period is the tolerance")
{
    std::set<std::uint64_t> const one{100 * kHouse};
    auto const at = [&](std::uint64_t position) { return multiviewPick({camera(1, kHouse, one)}, position, 1).front(); };
    CHECK(at(100 * kHouse + kHouse / 2).found);
    CHECK(at(100 * kHouse + kHouse / 2).offsetNs == -static_cast<std::int64_t>(kHouse / 2));
    CHECK(at(100 * kHouse - kHouse / 2).found);
    CHECK_FALSE(at(100 * kHouse + kHouse / 2 + 1).found);
    CHECK_FALSE(at(100 * kHouse - kHouse / 2 - 1).found);
}

TEST_CASE("an HFR camera lands on its nearest phase at 0.5x")
{
    // A 3x camera (150 fps at 50p) next to a house-rate one. At 0.5x the position moves half a house period a grain.
    std::uint64_t const hfr = kHouse / 3;
    auto const house = every(kHouse, 20);
    auto const fast = every(hfr, 60);
    std::uint64_t position = 4 * kHouse;
    std::set<std::uint64_t> seen;
    for (int grain = 0; grain < 6; ++grain, position += kHouse / 2)
    {
        auto const tiles = multiviewPick({camera(1, kHouse, house), camera(2, hfr, fast)}, position, 1);
        REQUIRE(tiles[1].found);
        // Its nearest phase: within half its own period of the position.
        CHECK(std::abs(tiles[1].offsetNs) <= static_cast<std::int64_t>(hfr / 2));
        CHECK(tiles[1].frameNs % hfr == 0);
        seen.insert(tiles[1].frameNs);
        // The house-rate camera repeats its frame every other grain.
        REQUIRE(tiles[0].found);
        CHECK(std::abs(tiles[0].offsetNs) <= static_cast<std::int64_t>(kHouse / 2));
    }
    // A new phase every grain.
    CHECK(seen.size() == 6);
}

TEST_CASE("an upload clip has no TAI relation to the cameras")
{
    auto const frames = every(kHouse, 10);
    auto const tiles = multiviewPick({camera(1, kHouse, frames), camera(2, kHouse, frames)}, 4 * kHouse, 0);
    CHECK_FALSE(tiles[0].found);
    CHECK_FALSE(tiles[1].found);
}

TEST_CASE("the multiview follows the primary's last grain: replay, live, angles on")
{
    Bench bench("mxl-replay-multiview-engine", 2, 2);
    for (int i = 0; i < 30; ++i)
    {
        bench.record(1, static_cast<std::uint64_t>(i) * kHouse);
        // Camera 2 only records up to frame 14.
        if (i < 15)
        {
            bench.record(2, static_cast<std::uint64_t>(i) * kHouse);
        }
    }
    auto& engine = *bench.engine;
    engine.setPosition(1, 10 * kHouse);
    (void)engine.render(1, 100 * kHouse);
    auto view = bench.multiview();
    CHECK(view.get("follow")->text == "1");
    CHECK(view.get("position_ns")->text == std::to_string(10 * kHouse));
    CHECK_FALSE(view.get("live")->boolean);
    auto const& cameras = view.get("cameras")->items;
    REQUIRE(cameras.size() == 2);
    CHECK(cameras[0].get("frame_ns")->text == std::to_string(10 * kHouse));
    CHECK(cameras[0].get("offset_ns")->text == "0");
    CHECK(cameras[0].get("tc")->kind == Json::Kind::String);
    CHECK(cameras[1].get("frame_ns")->text == std::to_string(10 * kHouse));
    // Both channels are on camera 1.
    CHECK(cameras[0].get("on")->items.size() == 2);
    CHECK(cameras[1].get("on")->items.empty());

    // A command moves the channel; the multiview follows at its next grain.
    engine.setPosition(1, 20 * kHouse);
    view = bench.multiview();
    CHECK(view.get("position_ns")->text == std::to_string(10 * kHouse));
    (void)engine.render(1, 101 * kHouse);
    view = bench.multiview();
    CHECK(view.get("cameras")->items[0].get("frame_ns")->text == std::to_string(20 * kHouse));
    // Camera 2 has no frame there.
    CHECK(view.get("cameras")->items[1].get("frame_ns")->kind == Json::Kind::Null);
    CHECK(view.get("cameras")->items[1].get("tc")->kind == Json::Kind::Null);

    // Channel 2 on camera 2.
    engine.setAngle(2, 2);
    (void)engine.render(2, 101 * kHouse);
    view = bench.multiview();
    CHECK(view.get("cameras")->items[0].get("on")->items.size() == 1);
    REQUIRE(view.get("cameras")->items[1].get("on")->items.size() == 1);
    CHECK(view.get("cameras")->items[1].get("on")->items[0].text == "2");

    // Live: the output time minus the live delay (2 grains).
    engine.live(1);
    (void)engine.render(1, 14 * kHouse);
    view = bench.multiview();
    CHECK(view.get("live")->boolean);
    CHECK(view.get("position_ns")->text == std::to_string(12 * kHouse));
    CHECK(view.get("cameras")->items[0].get("frame_ns")->text == std::to_string(12 * kHouse));
    CHECK(view.get("cameras")->items[1].get("frame_ns")->text == std::to_string(12 * kHouse));
}

TEST_CASE("live: a camera's newest frame stands in for the one not recorded yet, a stopped camera shows none")
{
    auto const recorded = every(kHouse, 13); // frames 0..12
    auto const withNewest = [](MultiviewSource source, std::set<std::uint64_t> const& frames) {
        source.newestNs = [frames] { return frames.empty() ? 0 : *frames.rbegin(); };
        return source;
    };
    std::vector<MultiviewSource> const sources{withNewest(camera(1, kHouse, recorded), recorded),
        withNewest(camera(2, kHouse, every(kHouse, 6)), every(kHouse, 6))};
    // Replay keeps the strict rule: frame 13 is not stored, 12 is a period away.
    auto tiles = multiviewPick(sources, 13 * kHouse, 1);
    CHECK_FALSE(tiles[0].found);
    // Live: the newest frame, a period before the position.
    tiles = multiviewPick(sources, 13 * kHouse, 1, 4 * kHouse);
    REQUIRE(tiles[0].found);
    CHECK(tiles[0].frameNs == 12 * kHouse);
    CHECK(tiles[0].offsetNs == -static_cast<std::int64_t>(kHouse));
    // Camera 2 stopped at frame 5: further back than the slack.
    CHECK_FALSE(tiles[1].found);
    // An upload still shows none.
    CHECK_FALSE(multiviewPick(sources, 13 * kHouse, 0, 4 * kHouse)[0].found);
}

TEST_CASE("live follow: the cameras show the frame the channel shows, not NO FRAME")
{
    Bench bench("mxl-replay-multiview-live", 2, 1);
    for (int i = 0; i <= 12; ++i)
    {
        bench.record(1, static_cast<std::uint64_t>(i) * kHouse);
        bench.record(2, static_cast<std::uint64_t>(i) * kHouse);
    }
    auto& engine = *bench.engine;
    engine.live(1);
    // The live position is frame 13, which the recorders have not stored yet.
    (void)engine.render(1, 15 * kHouse);
    auto const view = bench.multiview();
    CHECK(view.get("live")->boolean);
    for (auto const& camera : view.get("cameras")->items)
    {
        REQUIRE(camera.get("frame_ns")->kind != Json::Kind::Null);
        CHECK(camera.get("frame_ns")->text == std::to_string(12 * kHouse));
    }
    MultiviewState state;
    REQUIRE(engine.multiviewState(1, state));
    CHECK(state.state == "LIVE");
    for (auto const& camera : state.cameras)
    {
        CHECK(camera.found);
    }
}

TEST_CASE("camera preview at a position: answers with the WebRTC mosaic, the live JPEGs do not")
{
    // Only the engine: the mosaic itself is not started (Bench never calls run).
    Bench bench("mxl-replay-multiview-preview-webrtc", 1, 1, {{"REPLAY_PREVIEW_MODE", "webrtc"}});
    for (int i = 0; i < 10; ++i)
    {
        bench.record(1, static_cast<std::uint64_t>(i) * kHouse);
    }
    auto& engine = *bench.engine;
    CHECK(call(engine, "GET", "/api/v2/cameras/1/preview.jpg", {}, "tai_ns=" + std::to_string(5 * kHouse)).status == 200);
    CHECK(call(engine, "GET", "/api/v2/cameras/1/preview.jpg").status == 404);
    CHECK(call(engine, "GET", "/api/v2/channels/1/preview.jpg").status == 404);
}

TEST_CASE("camera preview at a position: the synced frame or 404")
{
    Bench bench("mxl-replay-multiview-preview", 1, 1);
    for (int i = 0; i < 10; ++i)
    {
        bench.record(1, static_cast<std::uint64_t>(i) * kHouse);
    }
    auto& engine = *bench.engine;
    CHECK_FALSE(engine.cameraPreviewJpegAt(1, 5 * kHouse).empty());
    // Cached by the frame: a position near it gives the same picture.
    CHECK(engine.cameraPreviewJpegAt(1, 5 * kHouse + 3) == engine.cameraPreviewJpegAt(1, 5 * kHouse));
    CHECK(engine.cameraPreviewJpegAt(1, 9 * kHouse + kHouse / 2 + 1).empty());
    CHECK(call(engine, "GET", "/api/v2/cameras/1/preview.jpg", {}, "tai_ns=" + std::to_string(5 * kHouse)).status == 200);
    CHECK(call(engine, "GET", "/api/v2/cameras/1/preview.jpg", {}, "tai_ns=" + std::to_string(50 * kHouse)).status == 404);
    CHECK(call(engine, "GET", "/api/v2/cameras/1/preview.jpg", {}, "tai_ns=abc").status == 400);
    CHECK(call(engine, "GET", "/api/v2/cameras/2/preview.jpg", {}, "tai_ns=0").status == 404);
    // The synced previews have a cache of their own: they do not fill (and clear) the thumbnails' cache.
    auto const before = engine.previewCacheSize();
    for (int i = 1; i < 10; ++i)
    {
        CHECK_FALSE(engine.cameraPreviewJpegAt(1, static_cast<std::uint64_t>(i) * kHouse).empty());
    }
    CHECK(engine.previewCacheSize() == before);
}

TEST_CASE("clips of chosen angles: one clip per camera in one group")
{
    Bench bench("mxl-replay-multiview-angles", 3, 1);
    for (int i = 0; i < 30; ++i)
    {
        for (int camera = 1; camera <= 3; ++camera)
        {
            bench.record(camera, static_cast<std::uint64_t>(i) * kHouse);
        }
    }
    auto& engine = *bench.engine;
    engine.setPosition(1, 10 * kHouse);
    engine.markIn(1);
    engine.setPosition(1, 20 * kHouse);
    engine.markOut(1);
    CHECK(call(engine, "POST", "/api/v2/clips", R"({"channel":1,"angles":[5]})").status == 400);
    CHECK(call(engine, "POST", "/api/v2/clips", R"({"channel":1,"angles":"1"})").status == 400);
    CHECK(engine.clips().empty());
    auto const response = call(engine, "POST", "/api/v2/clips", R"({"channel":1,"name":"goal","angles":[3,1,3],"keep_marks":true})");
    REQUIRE(response.status == 201);
    auto const clips = engine.clips();
    REQUIRE(clips.size() == 2);
    std::set<int> cameras;
    for (auto const& clip : clips)
    {
        cameras.insert(clip.camera);
        CHECK(!clip.groupId.empty());
        CHECK(clip.groupId == clips.front().groupId);
        CHECK(clip.inNs == 10 * kHouse);
        CHECK(clip.outNs == 20 * kHouse);
    }
    CHECK(cameras == std::set<int>{1, 3});
    // Without angles: the channel's camera, no group.
    REQUIRE(call(engine, "POST", "/api/v2/clips", R"({"channel":1,"name":"single"})").status == 201);
    auto const single = engine.clips();
    REQUIRE(single.size() == 3);
    CHECK(std::count_if(single.begin(), single.end(), [](ClipRef const& clip) { return clip.groupId.empty(); }) == 1);
}
