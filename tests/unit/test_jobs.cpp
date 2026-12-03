// Local render and export jobs on a shared box (docs/plans/remote-workers.md Phase 0): the on-air policy, the
// pacing of a throttled job, their configuration, and the removal at start of renders that did not finish.
#include "app/engine.hpp"
#include "app/jobpolicy.hpp"
#include "config/config.hpp"
#include "library/catalog.hpp"
#include "media/convert.hpp"
#include "media/picture.hpp"

#include <doctest/doctest.h>

#include <sqlite3.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace replay;

namespace
{
ChannelActivity liveChannel()
{
    return ChannelActivity{};
}

ChannelActivity playing(std::string clip, std::string playlist = {})
{
    ChannelActivity channel;
    channel.live = false;
    channel.playing = true;
    channel.clipId = std::move(clip);
    channel.playlistId = std::move(playlist);
    return channel;
}

std::filesystem::path freshDir(char const* name)
{
    auto const dir = std::filesystem::temp_directory_path() / name;
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

ClipRef libraryClip(std::string id, std::uint64_t in, std::uint64_t out, std::string renderState)
{
    ClipRef clip;
    clip.id = std::move(id);
    clip.name = clip.id;
    clip.camera = kLibraryCamera;
    clip.inNs = in;
    clip.outNs = out;
    clip.library = true;
    clip.renderState = std::move(renderState);
    return clip;
}
} // namespace

TEST_CASE("a channel is on air while it plays a clip or a playlist")
{
    CHECK_FALSE(playsClip(liveChannel()));
    CHECK(playsClip(playing("clip-1")));
    CHECK(playsClip(playing("", "playlist-1")));
    auto paused = playing("clip-1");
    paused.playing = false; // paused, cued, stopped or ended
    CHECK_FALSE(playsClip(paused));
    auto live = playing("clip-1");
    live.live = true;
    CHECK_FALSE(playsClip(live));
    auto black = playing("clip-1");
    black.black = true;
    CHECK_FALSE(playsClip(black));
    CHECK_FALSE(playsClip(playing(""))); // playing with nothing loaded: scrubbing the buffer
}

TEST_CASE("the on-air decision: the policy while a channel plays, run otherwise")
{
    std::vector<ChannelActivity> const idle{liveChannel(), liveChannel()};
    std::vector<ChannelActivity> const onAir{liveChannel(), playing("clip-3")};
    for (auto const policy : {JobsOnAir::Run, JobsOnAir::Throttle, JobsOnAir::Pause})
    {
        CHECK(onAirHold(policy, idle) == JobHold::None);
        CHECK(onAirHold(policy, {}) == JobHold::None);
    }
    CHECK(onAirHold(JobsOnAir::Run, onAir) == JobHold::None);
    CHECK(onAirHold(JobsOnAir::Throttle, onAir) == JobHold::Throttle);
    CHECK(onAirHold(JobsOnAir::Pause, onAir) == JobHold::Pause);
    // A playlist counts too.
    CHECK(onAirHold(JobsOnAir::Pause, {playing("", "playlist-1")}) == JobHold::Pause);
}

TEST_CASE("playing a render's own clip does not hold that render")
{
    std::vector<ChannelActivity> const own{playing("render-clip-7"), liveChannel()};
    CHECK(onAirHold(JobsOnAir::Pause, own, "render-clip-7") == JobHold::None);
    CHECK(onAirHold(JobsOnAir::Throttle, own, "render-clip-7") == JobHold::None);
    // Another render, or an export (no own clip), is held by it.
    CHECK(onAirHold(JobsOnAir::Pause, own, "render-clip-8") == JobHold::Pause);
    CHECK(onAirHold(JobsOnAir::Throttle, own) == JobHold::Throttle);
    // Another channel playing something else still holds it.
    std::vector<ChannelActivity> const both{playing("render-clip-7"), playing("clip-1")};
    CHECK(onAirHold(JobsOnAir::Pause, both, "render-clip-7") == JobHold::Pause);
}

TEST_CASE("the pacer spaces units at the rate and banks at most a little")
{
    JobPacer pacer(4); // 250 ms a unit
    CHECK(pacer.next(10.0) == doctest::Approx(0));
    // Units that take no time wait out their slot.
    CHECK(pacer.next(10.0) == doctest::Approx(0.25));
    CHECK(pacer.next(10.25) == doctest::Approx(0.25));
    CHECK(pacer.next(10.5) == doctest::Approx(0.25));
    // A slow unit (1 s): the next goes at once, and only 0.5 s is banked: two quick units, then the pace again.
    JobPacer slow(4);
    (void)slow.next(0.0);
    CHECK(slow.next(1.0) == doctest::Approx(0)); // was due at 0.25, banked from 0.5 only
    CHECK(slow.next(1.0) == doctest::Approx(0)); // due 0.75
    CHECK(slow.next(1.0) == doctest::Approx(0)); // due 1.0
    CHECK(slow.next(1.0) == doctest::Approx(0.25));
    // Ten units at 4 fps take 2.25 s of waits after the first.
    JobPacer count(4);
    double t = 0;
    for (int i = 0; i < 10; ++i)
    {
        t += count.next(t);
    }
    CHECK(t == doctest::Approx(2.25));
    // A reset starts again at once.
    count.reset();
    CHECK(count.next(t) == doctest::Approx(0));
    // No rate: no pacing.
    JobPacer none(0);
    CHECK(none.next(1) == 0);
    CHECK(none.next(1) == 0);
    // Real time at 50p: 20 ms.
    JobPacer realTime(50);
    (void)realTime.next(0);
    CHECK(realTime.next(0) == doctest::Approx(0.02));
}

TEST_CASE("REPLAY_JOBS_ON_AIR and REPLAY_RENDER_MAX_FPS: defaults, values, exit 78 and the export")
{
    std::map<std::string, std::string> env{{"NMOS_HOST_ADDRESS", "10.0.0.1"}};
    auto const defaults = loadConfig(env, {}).config;
    CHECK(defaults.jobsOnAir == JobsOnAir::Throttle);
    CHECK(defaults.renderMaxFps == doctest::Approx(4));
    for (auto const& [text, policy] : std::vector<std::pair<std::string, JobsOnAir>>{
             {"run", JobsOnAir::Run}, {"throttle", JobsOnAir::Throttle}, {"pause", JobsOnAir::Pause}, {"PAUSE", JobsOnAir::Pause}})
    {
        env["REPLAY_JOBS_ON_AIR"] = text;
        CHECK(loadConfig(env, {}).config.jobsOnAir == policy);
    }
    env["REPLAY_JOBS_ON_AIR"] = "slow";
    CHECK_THROWS_AS((void)loadConfig(env, {}), ConfigError);
    env["REPLAY_JOBS_ON_AIR"] = "pause";
    env["REPLAY_RENDER_MAX_FPS"] = "0";
    CHECK(loadConfig(env, {}).config.renderMaxFps == 0);
    env["REPLAY_RENDER_MAX_FPS"] = "2.5";
    auto const set = loadConfig(env, {}).config;
    CHECK(set.renderMaxFps == doctest::Approx(2.5));
    for (char const* bad : {"-1", "fast", "1001", "nan", ""})
    {
        env["REPLAY_RENDER_MAX_FPS"] = bad;
        CHECK_THROWS_AS((void)loadConfig(env, {}), ConfigError);
    }
    // The config export carries both, and reads back the same.
    auto const exported = exportKeyValue(set);
    CHECK(exported.find("REPLAY_JOBS_ON_AIR=pause\n") != std::string::npos);
    CHECK(exported.find("REPLAY_RENDER_MAX_FPS=2.5\n") != std::string::npos);
    auto const keys = configKeys();
    CHECK(std::find(keys.begin(), keys.end(), "REPLAY_JOBS_ON_AIR") != keys.end());
    CHECK(std::find(keys.begin(), keys.end(), "REPLAY_RENDER_MAX_FPS") != keys.end());
    // From a config file (the import's path) as from the environment.
    auto const fromFile = loadConfig({{"NMOS_HOST_ADDRESS", "10.0.0.1"}}, {{"REPLAY_JOBS_ON_AIR", "run"}, {"REPLAY_RENDER_MAX_FPS", "8"}}).config;
    CHECK(fromFile.jobsOnAir == JobsOnAir::Run);
    CHECK(fromFile.renderMaxFps == doctest::Approx(8));
}

TEST_CASE("catalog keeps a clip's render_state and removes unfinished renders")
{
    auto const dir = freshDir("mxl-replay-render-state");
    auto const path = (dir / "index.sqlite").string();
    Catalog catalog;
    catalog.open(path);
    catalog.upsertClip(libraryClip("upload-1", 100, 200, ""));
    catalog.upsertClip(libraryClip("render-clip-1", 300, 400, "done"));
    catalog.upsertClip(libraryClip("render-clip-2", 500, 600, "rendering"));
    CHECK(catalog.clip("render-clip-2").renderState == "rendering");
    CHECK(catalog.clip("upload-1").renderState.empty());
    // An edit keeps it; setRenderState changes only it.
    auto edited = catalog.clip("render-clip-2");
    edited.name = "renamed";
    catalog.upsertClip(edited);
    CHECK(catalog.clip("render-clip-2").renderState == "rendering");
    catalog.setRenderState("render-clip-2", "done");
    CHECK(catalog.clip("render-clip-2").renderState == "done");
    CHECK(catalog.clip("render-clip-2").name == "renamed");
    catalog.setRenderState("render-clip-2", "rendering");
    catalog.close();
    // After a restart: the unfinished one goes, the others stay.
    Catalog reopened;
    reopened.open(path);
    auto const removed = reopened.removeUnfinishedRenders();
    REQUIRE(removed.size() == 1);
    CHECK(removed[0].id == "render-clip-2");
    CHECK(removed[0].inNs == 500);
    CHECK(reopened.clip("render-clip-2").id.empty());
    CHECK(reopened.clip("render-clip-1").renderState == "done");
    CHECK(reopened.clip("upload-1").id == "upload-1");
    CHECK(reopened.removeUnfinishedRenders().empty());
    reopened.close();
    std::filesystem::remove_all(dir);
}

TEST_CASE("a catalog from before render_state gets the column, its clips count as finished")
{
    auto const dir = freshDir("mxl-replay-render-state-old");
    auto const path = (dir / "index.sqlite").string();
    {
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
        CHECK(sqlite3_exec(db,
                  "CREATE TABLE clips (id TEXT PRIMARY KEY, name TEXT, camera INTEGER, in_ns INTEGER, out_ns INTEGER, speed REAL,"
                  "motion TEXT, audio TEXT, colour TEXT, tags TEXT, end_action TEXT, group_id TEXT, library INTEGER, time_scale REAL NOT NULL DEFAULT 1);"
                  "INSERT INTO clips VALUES ('render-clip-1','old',0,10,20,0.5,'repeat','mute','#fff','rendered,rife','freeze','',1,0.5);",
                  nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(db);
    }
    Catalog catalog;
    catalog.open(path);
    CHECK(catalog.clip("render-clip-1").renderState.empty());
    CHECK(catalog.removeUnfinishedRenders().empty());
    CHECK(catalog.clip("render-clip-1").timeScale == doctest::Approx(0.5));
    catalog.close();
    std::filesystem::remove_all(dir);
}

TEST_CASE("clips from before 1.8.7-lm.4 lose their copied motion and audio once, rendered clips keep theirs")
{
    auto const dir = freshDir("mxl-replay-clip-modes-old");
    auto const path = (dir / "index.sqlite").string();
    {
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
        CHECK(sqlite3_exec(db,
                  "CREATE TABLE clips (id TEXT PRIMARY KEY, name TEXT, camera INTEGER, in_ns INTEGER, out_ns INTEGER, speed REAL,"
                  "motion TEXT, audio TEXT, colour TEXT, tags TEXT, end_action TEXT, group_id TEXT, library INTEGER);"
                  "INSERT INTO clips VALUES ('clip-1','goal',1,10,20,0.5,'interpolate','stretch','#fff','goal','freeze','',0);"
                  "INSERT INTO clips VALUES ('upload-2','logo',0,30,40,1,'interpolate','mute','#fff','','freeze','',1);"
                  "INSERT INTO clips VALUES ('render-clip-3','goal 25 %',0,50,60,0.25,'repeat','mute','#fff','rendered,rife','freeze','',1);",
                  nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(db);
    }
    {
        Catalog catalog;
        catalog.open(path);
        CHECK(catalog.clip("clip-1").motion.empty());
        CHECK(catalog.clip("clip-1").audio.empty());
        CHECK(catalog.clip("upload-2").motion.empty());
        CHECK(catalog.clip("render-clip-3").motion == "repeat");
        CHECK(catalog.clip("render-clip-3").audio == "mute");
        // A mode set on a clip afterwards stays across a restart.
        auto clip = catalog.clip("clip-1");
        clip.motion = "blend";
        catalog.upsertClip(clip);
        catalog.close();
    }
    Catalog reopened;
    reopened.open(path);
    CHECK(reopened.clip("clip-1").motion == "blend");
    reopened.close();
    std::filesystem::remove_all(dir);
}

TEST_CASE("the replay removes a render clip that did not finish when it starts")
{
    auto const dir = freshDir("mxl-replay-render-restart");
    std::filesystem::create_directories(dir / "state");
    {
        Catalog catalog;
        catalog.open((dir / "state" / "index.sqlite").string());
        catalog.upsertClip(libraryClip("render-clip-1", 1000, 2000, "done"));
        catalog.upsertClip(libraryClip("render-clip-2", 3000, 4000, "rendering"));
    }
    std::map<std::string, std::string> const env{{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"},
        {"REPLAY_BUFFER_HOURS", "0.01"}, {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()},
        {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}};
    auto const loaded = loadConfig(env, {});
    {
        Engine engine(loaded.config, loaded.flat, {});
        engine.openBuffer();
        CHECK(engine.clip("render-clip-2").id.empty());
        CHECK(engine.clip("render-clip-1").id == "render-clip-1");
        // No job runs: nothing is held.
        CHECK(engine.rendersJson() == "[]");
    }
    std::filesystem::remove_all(dir);
}

namespace
{
std::map<std::string, std::string> engineEnv(std::filesystem::path const& dir)
{
    return {{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
        {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"},
        {"REPLAY_PROTECT_MAX_PCT", "90"}, {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}};
}

template <typename F>
bool eventually(F const& done, int ms)
{
    auto const until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!done())
    {
        if (std::chrono::steady_clock::now() >= until)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}
} // namespace

TEST_CASE("worker job keys carry a nonce of the run, so a restart does not reuse render-1's key")
{
    auto const dir = freshDir("mxl-replay-job-keys");
    auto const loaded = loadConfig(engineEnv(dir), {});
    std::string first;
    {
        Engine engine(loaded.config, loaded.flat, {});
        first = engine.remoteJobKey("render-1");
        // Stable within a run: a resubmission is the same job.
        CHECK(engine.remoteJobKey("render-1") == first);
        CHECK(first.rfind(engine.ids().node + ".", 0) == 0);
        CHECK(first.size() == engine.ids().node.size() + 1 + 16 + 1 + 8);
        CHECK(first.ends_with(".render-1"));
    }
    Engine again(loaded.config, loaded.flat, {});
    auto const second = again.remoteJobKey("render-1");
    CHECK(second != first);
    CHECK(second.rfind(again.ids().node + ".", 0) == 0);
    std::filesystem::remove_all(dir);
}

TEST_CASE("the replay removes remote exports' partial downloads when it starts")
{
    auto const dir = freshDir("mxl-replay-export-parts");
    std::filesystem::create_directories(dir / "media" / "exports");
    std::ofstream(dir / "media" / "exports" / "export-3.mp4.part") << "partial";
    std::ofstream(dir / "media" / "exports" / "export-2.mp4") << "kept";
    auto const loaded = loadConfig(engineEnv(dir), {});
    {
        Engine engine(loaded.config, loaded.flat, {});
        engine.openBuffer();
    }
    CHECK_FALSE(std::filesystem::exists(dir / "media" / "exports" / "export-3.mp4.part"));
    CHECK(std::filesystem::exists(dir / "media" / "exports" / "export-2.mp4"));
    std::filesystem::remove_all(dir);
}

TEST_CASE("an upload gives up with busy while a held render keeps the library, and waits for one that runs")
{
    // A local render takes the library for its whole run (uploads append to it too). The CPU build has no render
    // engine, so the render's hold is taken directly, as runRender takes it.
    auto const dir = freshDir("mxl-replay-upload-held");
    auto const loaded = loadConfig(engineEnv(dir), {});
    {
        Engine engine(loaded.config, loaded.flat, {});
        engine.openBuffer();
        Frame10 still;
        still.allocate(64, 32);
        still.fill(500, 512, 512);
        PictureSettings settings;
        auto const jpeg = encodePicture422(still, settings);

        // Held by the on-air policy (a channel plays): the upload gives up after kUploadHeldWait.
        {
            auto const hold = engine.holdLibraryForTests(true);
            auto const started = std::chrono::steady_clock::now();
            std::string error;
            CHECK(engine.upload(jpeg.data(), jpeg.size(), "still", error).empty());
            auto const waited = std::chrono::steady_clock::now() - started;
            CHECK(error.rfind(kUploadBusy, 0) == 0);
            CHECK(waited >= Engine::kUploadHeldWait);
            CHECK(waited < Engine::kUploadHeldWait + std::chrono::seconds(2));
        }

        // A render that runs (not held) keeps the library longer than that: the upload waits for it, as before.
        std::shared_ptr<void> hold = engine.holdLibraryForTests(false);
        std::thread release([&] {
            std::this_thread::sleep_for(Engine::kUploadHeldWait + std::chrono::seconds(1));
            hold.reset();
        });
        std::string error;
        auto const stored = engine.upload(jpeg.data(), jpeg.size(), "still", error);
        release.join();
        INFO(error);
        CHECK_FALSE(stored.empty());
    }
    std::filesystem::remove_all(dir);
}
