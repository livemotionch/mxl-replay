#include <doctest/doctest.h>

#include "app/engine.hpp"
#include "config/config.hpp"
#include "media/timebase.hpp"
#include "tally/state.hpp"
#include "util/json.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace replay;

namespace
{
// An engine with one camera (frames 0–29 recorded), `channels` channels and a clip of frames 10–20.
struct Bench
{
    std::filesystem::path dir;
    std::unique_ptr<Engine> engine;
    std::string clip;

    Bench(char const* name, int channels, std::map<std::string, std::string> extra = {})
        : dir(std::filesystem::temp_directory_path() / name)
    {
        std::filesystem::remove_all(dir);
        std::map<std::string, std::string> env{{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", std::to_string(channels)},
            {"REPLAY_BUFFER_HOURS", "0.01"}, {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()},
            {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"REPLAY_PROTECT_MAX_PCT", "90"}, {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}};
        for (auto const& [key, value] : extra)
        {
            env[key] = value;
        }
        auto const loaded = loadConfig(env, {});
        engine = std::make_unique<Engine>(loaded.config, loaded.flat);
        engine->openBuffer();
        std::uint64_t const period = 20000000ull;
        for (int i = 0; i < 30; ++i)
        {
            Frame10 frame;
            frame.allocate(64, 32);
            frame.fill(300, 512, 512);
            engine->ingestVideo(1, 1, static_cast<std::uint64_t>(i) * period, std::move(frame));
        }
        engine->setPosition(1, 10 * period);
        engine->markIn(1);
        engine->setPosition(1, 20 * period);
        engine->markOut(1);
        std::string error;
        clip = engine->createClip(1, "goal", false, false, error);
        REQUIRE(error.empty());
        engine->live(1);
    }
    ~Bench() { std::filesystem::remove_all(dir); }

    // The channel's status object.
    [[nodiscard]] std::string field(int channel, char const* key) const
    {
        Json doc;
        REQUIRE(parseJson(engine->statusJson(), doc));
        auto const& item = doc.get("channels")->items.at(static_cast<std::size_t>(channel - 1));
        auto const* value = item.get(key);
        REQUIRE(value != nullptr);
        return value->kind == Json::Kind::String ? value->text : value->kind == Json::Kind::Bool ? (value->boolean ? "true" : "false") : value->text;
    }
    // The tally_state object of a channel (or a camera) as one string: program,preview,link,path.
    [[nodiscard]] std::string state(int index, bool camera = false) const
    {
        Json doc;
        REQUIRE(parseJson(engine->statusJson(), doc));
        auto const& item = doc.get(camera ? "cameras" : "channels")->items.at(static_cast<std::size_t>(index - 1));
        auto const* tally = item.get("tally_state");
        REQUIRE(tally != nullptr);
        return std::string(tally->get("program")->boolean ? "red" : "-") + "," + (tally->get("preview")->boolean ? "green" : "-") + "," +
               tally->get("link")->text + "," + tally->get("path")->text;
    }
    // The channel's IS-07 receivers activated (IS-05) and their first states (off): the baseline.
    void connect(int channel)
    {
        auto const tai = static_cast<std::int64_t>(taiNowNs());
        for (auto const kind : {TallyKind::Program, TallyKind::Preview})
        {
            engine->applyTallyInput(false, channel, kind, false, TallyLink::Pending, 0, 0);
            engine->applyTallyInput(false, channel, kind, false, TallyLink::Ok, tai, tai);
        }
    }
    // The Program receiver's state on a live link.
    void program(int channel, bool red)
    {
        auto const tai = static_cast<std::int64_t>(taiNowNs());
        engine->applyTallyInput(false, channel, TallyKind::Program, red, TallyLink::Ok, tai, tai);
    }
    // Off, then red: a rising red.
    void redEdge(int channel)
    {
        program(channel, false);
        program(channel, true);
    }
    [[nodiscard]] std::string plays(int channel, char const* path = "is07") const
    {
        auto const metrics = engine->metrics().render();
        auto const key = "mxl_replay_tally_plays_total{channel=\"" + std::to_string(channel) + "\",path=\"" + path + "\"} ";
        auto const at = metrics.find(key);
        return at == std::string::npos ? "none" : metrics.substr(at + key.size(), metrics.find('\n', at) - at - key.size());
    }
};
} // namespace

TEST_CASE("play on tally settings; the retired TSL settings are ignored")
{
    auto const defaults = loadConfig({{"NMOS_HOST_ADDRESS", "10.1.2.3"}}, {}).config;
    CHECK(defaults.channelList[0].playOnTally);
    CHECK(defaults.channelList[1].playOnTally);

    auto const set = loadConfig({{"NMOS_HOST_ADDRESS", "10.1.2.3"}, {"CH2_PLAY_ON_TALLY", "false"}}, {}).config;
    CHECK(set.channelList[0].playOnTally);
    CHECK_FALSE(set.channelList[1].playOnTally);
    CHECK_THROWS_AS((void)loadConfig({{"NMOS_HOST_ADDRESS", "10.1.2.3"}, {"CH1_PLAY_ON_TALLY", "maybe"}}, {}), ConfigError);

    // The TSL receiver is gone (1.8.7-lm.27). Its settings, even values it refused, still load from the environment
    // (an older instance's), a config file and the state file, and go no further: not into the settings, not into
    // the state written next.
    std::map<std::string, std::string> const tsl{{"TSL_ENABLE", "maybe"}, {"TSL_UDP_PORT", "0"}, {"TSL_TCP_PORT", "8915"}, {"TSL_SCREEN", "-2"},
        {"TSL_MAP", "0:9,bad"}};
    auto env = tsl;
    env["NMOS_HOST_ADDRESS"] = "10.1.2.3";
    for (auto const& [label, loaded] : {std::pair{"env", loadConfig(env, {})}, std::pair{"file", loadConfig({{"NMOS_HOST_ADDRESS", "10.1.2.3"}}, tsl)},
             std::pair{"state", loadConfig({{"NMOS_HOST_ADDRESS", "10.1.2.3"}}, {}, tsl)}})
    {
        INFO(label);
        for (auto const& [key, value] : tsl)
        {
            (void)value;
            CHECK(loaded.flat.count(key) == 0);
            CHECK(loaded.state.count(key) == 0);
        }
        CHECK(loaded.droppedStateKeys.empty());
    }
    auto const keys = configKeys();
    CHECK(std::none_of(keys.begin(), keys.end(), [](std::string const& key) { return key.rfind("TSL_", 0) == 0; }));
    CHECK(retiredConfigKey("TSL_ENABLE"));
    CHECK(retiredConfigKey("TSL_MAP"));
    CHECK_FALSE(retiredConfigKey("CH1_PLAY_ON_TALLY"));
}

TEST_CASE("a rising red plays a Cued or a Paused channel, once")
{
    Bench bench("mxl-replay-tally-edge", 3);
    auto& engine = *bench.engine;
    (void)engine.cueShot(1, bench.clip, {}, {}, false);
    CHECK(bench.field(1, "shot") == "cued");
    engine.pause(2);
    CHECK(bench.field(2, "shot") == "paused");
    bench.connect(1);
    bench.connect(2);

    // Channels 1 and 2 go red: both play.
    bench.program(1, true);
    bench.program(2, true);
    CHECK(bench.field(1, "shot") == "playing");
    CHECK(bench.field(1, "playing") == "true");
    CHECK(bench.field(2, "shot") == "playing");
    CHECK(bench.field(2, "tally") == "1");
    CHECK(bench.field(1, "tally_play_ns") != "0");
    CHECK(bench.plays(1) == "1");
    CHECK(bench.plays(2) == "1");

    // A red that stays on (repeated) does not play again.
    engine.pause(1);
    bench.program(1, true);
    CHECK(bench.field(1, "shot") == "paused");
    CHECK(bench.plays(1) == "1");
    // Off, then red again: plays.
    bench.program(1, false);
    CHECK(bench.field(1, "tally") == "0");
    bench.program(1, true);
    CHECK(bench.field(1, "shot") == "playing");
    CHECK(bench.plays(1) == "2");
    // Preview alone is not the red light.
    engine.pause(1);
    bench.program(1, false);
    engine.applyTallyInput(false, 1, TallyKind::Preview, true, TallyLink::Ok, 0, 0);
    CHECK(bench.field(1, "shot") == "paused");
    CHECK(bench.field(1, "tally") == "2");
    CHECK(bench.plays(1) == "2");

    // No TSL left in the status or the metrics.
    auto const status = engine.statusJson();
    CHECK(status.find("\"tsl_") == std::string::npos);
    CHECK(status.find("\"tsl\"") == std::string::npos);
    auto const metrics = engine.metrics().render();
    CHECK(metrics.find("tsl_") == std::string::npos);
    CHECK(metrics.find("path=\"tsl\"") == std::string::npos);
}

TEST_CASE("red does not play a live, playing or idle channel, nor with play on tally off")
{
    Bench bench("mxl-replay-tally-not", 3);
    auto& engine = *bench.engine;
    for (int channel = 1; channel <= 3; ++channel)
    {
        bench.connect(channel);
    }
    // Channel 1 live, channel 2 playing, channel 3 idle off live (positioned, nothing cued).
    (void)engine.cueShot(2, bench.clip, {}, {}, true);
    engine.setPosition(3, 5 * 20000000ull);
    REQUIRE(bench.field(3, "shot") == "idle");
    REQUIRE(bench.field(3, "live") == "false");
    bench.redEdge(1);
    bench.redEdge(2);
    bench.redEdge(3);
    CHECK(bench.field(1, "live") == "true");
    CHECK(bench.field(1, "shot") == "idle");
    CHECK(bench.field(3, "playing") == "false");
    CHECK(bench.plays(1) == "0");
    CHECK(bench.plays(2) == "0");
    CHECK(bench.plays(3) == "0");

    // Play on tally off: a Paused channel stays paused. The setting is kept in the state directory.
    std::string error;
    REQUIRE(engine.setPlayOnTally(2, false, error));
    engine.pause(2);
    bench.redEdge(2);
    CHECK(bench.field(2, "shot") == "paused");
    CHECK(bench.field(2, "play_on_tally") == "false");
    CHECK(bench.plays(2) == "0");
    std::ifstream saved(bench.dir / "state" / "config.json");
    std::string const text((std::istreambuf_iterator<char>(saved)), std::istreambuf_iterator<char>());
    CHECK(text.find("\"CH2_PLAY_ON_TALLY\": \"false\"") != std::string::npos);
    CHECK(engine.exportConfigJson().find("\"CH2_PLAY_ON_TALLY\":\"false\"") != std::string::npos);
    REQUIRE(engine.setPlayOnTally(2, true, error));
    bench.redEdge(2);
    CHECK(bench.field(2, "shot") == "playing");
}

TEST_CASE("an export of an older replay with TSL settings imports; they are dropped")
{
    Bench bench("mxl-replay-tally-import", 2);
    auto& engine = *bench.engine;
    auto const result = engine.importConfigJson(
        R"({"version":2,"settings":{"TSL_ENABLE":"true","TSL_UDP_PORT":"8914","TSL_TCP_PORT":"8915","TSL_SCREEN":"-1","TSL_MAP":"0:1","CH2_PLAY_ON_TALLY":"false"}})");
    CHECK(result.error.empty());
    CHECK_FALSE(result.restartRequired);
    CHECK(bench.field(2, "play_on_tally") == "false");
    auto const exported = engine.exportConfigJson();
    CHECK(exported.find("TSL_") == std::string::npos);
    std::ifstream saved(bench.dir / "state" / "config.json");
    std::string const text((std::istreambuf_iterator<char>(saved)), std::istreambuf_iterator<char>());
    CHECK(text.find("CH2_PLAY_ON_TALLY") != std::string::npos);
    CHECK(text.find("TSL_") == std::string::npos);
}

TEST_CASE("tally slot: IS-07 mapping to program, preview, the numeric tally, link and path")
{
    TallySlot slot;
    CHECK(slot.numeric() == 0);
    CHECK(slot.link() == "none");
    CHECK(slot.path() == "none");
    CHECK(slot.json() == R"({"program":false,"preview":false,"link":"none","path":"none"})");
    // Activated, no state yet: IS-07, off, not lost.
    slot.applyIs07(TallyKind::Program, false, TallyLink::Pending);
    CHECK(slot.path() == "is07");
    CHECK(slot.link() == "ok");
    CHECK(slot.numeric() == 0);
    slot.applyIs07(TallyKind::Program, false, TallyLink::Ok);
    slot.applyIs07(TallyKind::Preview, true, TallyLink::Ok);
    CHECK(slot.numeric() == 2);
    CHECK_FALSE(slot.program());
    CHECK(slot.preview());
    // Both: red (Program wins), as the numeric tally 1.
    slot.applyIs07(TallyKind::Program, true, TallyLink::Ok);
    CHECK(slot.numeric() == 1);
    CHECK(slot.json() == R"({"program":true,"preview":true,"link":"ok","path":"is07"})");
    // Lost: off, link lost, still IS-07.
    slot.applyIs07(TallyKind::Program, false, TallyLink::Lost);
    CHECK(slot.json() == R"({"program":false,"preview":true,"link":"lost","path":"is07"})");
    // Deactivated both: none.
    slot.applyIs07(TallyKind::Program, false, TallyLink::None);
    slot.applyIs07(TallyKind::Preview, false, TallyLink::None);
    CHECK(slot.json() == R"({"program":false,"preview":false,"link":"none","path":"none"})");
}

TEST_CASE("tally slot: play only on a rising red on a live link")
{
    TallySlot slot;
    // The first state after the activation is the baseline: red at once does not play.
    CHECK_FALSE(slot.applyIs07(TallyKind::Program, false, TallyLink::Pending));
    CHECK_FALSE(slot.applyIs07(TallyKind::Program, true, TallyLink::Ok));
    CHECK_FALSE(slot.applyIs07(TallyKind::Program, true, TallyLink::Ok)); // repeated
    CHECK_FALSE(slot.applyIs07(TallyKind::Program, false, TallyLink::Ok));
    CHECK(slot.applyIs07(TallyKind::Program, true, TallyLink::Ok)); // rising
    // Preview never plays.
    CHECK_FALSE(slot.applyIs07(TallyKind::Preview, false, TallyLink::Ok));
    CHECK_FALSE(slot.applyIs07(TallyKind::Preview, true, TallyLink::Ok));

    // Red, lost, then the reconnect reports red: no play.
    CHECK_FALSE(slot.applyIs07(TallyKind::Program, false, TallyLink::Lost));
    CHECK_FALSE(slot.applyIs07(TallyKind::Program, true, TallyLink::Ok));
    // Off before the loss, red after the reconnect (it rose while lost): not seen rising, no play.
    CHECK_FALSE(slot.applyIs07(TallyKind::Program, false, TallyLink::Ok));
    CHECK_FALSE(slot.applyIs07(TallyKind::Program, false, TallyLink::Lost));
    CHECK_FALSE(slot.applyIs07(TallyKind::Program, true, TallyLink::Ok));
    // After that baseline, a new rising edge plays again.
    CHECK_FALSE(slot.applyIs07(TallyKind::Program, false, TallyLink::Ok));
    CHECK(slot.applyIs07(TallyKind::Program, true, TallyLink::Ok));
    // A re-activation (pending) is a new baseline too.
    CHECK_FALSE(slot.applyIs07(TallyKind::Program, false, TallyLink::Ok));
    CHECK_FALSE(slot.applyIs07(TallyKind::Program, false, TallyLink::Pending));
    CHECK_FALSE(slot.applyIs07(TallyKind::Program, true, TallyLink::Ok));
}

TEST_CASE("IS-07 tally: rising red plays, reconnect and lost link do not")
{
    Bench bench("mxl-replay-tally-is07", 2);
    auto& engine = *bench.engine;
    auto const tai = static_cast<std::int64_t>(taiNowNs());
    (void)engine.cueShot(1, bench.clip, {}, {}, false);
    REQUIRE(bench.field(1, "shot") == "cued");

    engine.applyTallyInput(false, 1, TallyKind::Program, false, TallyLink::Pending, 0, 0);
    engine.applyTallyInput(false, 1, TallyKind::Preview, false, TallyLink::Pending, 0, 0);
    CHECK(bench.state(1) == "-,-,ok,is07");
    // Baseline red (late join): shown, does not play.
    engine.applyTallyInput(false, 1, TallyKind::Program, true, TallyLink::Ok, tai, tai);
    CHECK(bench.state(1) == "red,-,ok,is07");
    CHECK(bench.field(1, "tally") == "1");
    CHECK(bench.field(1, "shot") == "cued");
    CHECK(bench.plays(1, "is07") == "0");

    // Off again: no play.
    engine.applyTallyInput(false, 1, TallyKind::Program, false, TallyLink::Ok, tai, tai);
    CHECK(bench.field(1, "shot") == "cued");
    CHECK(bench.field(1, "tally") == "0");

    // Preview: green.
    engine.applyTallyInput(false, 1, TallyKind::Preview, true, TallyLink::Ok, tai, tai);
    CHECK(bench.state(1) == "-,green,ok,is07");
    CHECK(bench.field(1, "tally") == "2");

    // Rising red: plays, counted on the is07 path; both on is red.
    engine.applyTallyInput(false, 1, TallyKind::Program, true, TallyLink::Ok, tai, tai);
    CHECK(bench.field(1, "shot") == "playing");
    CHECK(bench.field(1, "tally") == "1");
    CHECK(bench.plays(1, "is07") == "1");
    CHECK(engine.metrics().render().find("mxl_replay_tally_latency_seconds_count 4") != std::string::npos);

    // Lost while red: off, link lost; the reconnect reports red again: no replay.
    engine.pause(1);
    engine.applyTallyInput(false, 1, TallyKind::Program, false, TallyLink::Lost, 0, 0);
    CHECK(bench.state(1) == "-,green,lost,is07");
    CHECK(bench.field(1, "tally") == "2");
    engine.applyTallyInput(false, 1, TallyKind::Program, true, TallyLink::Ok, tai, tai);
    CHECK(bench.field(1, "shot") == "paused");
    CHECK(bench.plays(1, "is07") == "1");
    // A lost link never plays, whatever comes before.
    engine.applyTallyInput(false, 1, TallyKind::Program, false, TallyLink::Ok, tai, tai);
    engine.applyTallyInput(false, 1, TallyKind::Program, true, TallyLink::Lost, 0, 0);
    CHECK(bench.field(1, "shot") == "paused");
    CHECK(bench.state(1) == "-,green,lost,is07");

    // Disconnected (IS-05 master_enable false): no tally, path none.
    engine.applyTallyInput(false, 1, TallyKind::Program, false, TallyLink::None, 0, 0);
    engine.applyTallyInput(false, 1, TallyKind::Preview, false, TallyLink::None, 0, 0);
    CHECK(bench.state(1) == "-,-,none,none");
    CHECK(bench.field(1, "tally") == "0");
    // Connected again: the first state is the baseline (red at once does not play); a rising red then plays.
    engine.applyTallyInput(false, 1, TallyKind::Program, false, TallyLink::Pending, 0, 0);
    engine.applyTallyInput(false, 1, TallyKind::Program, true, TallyLink::Ok, tai, tai);
    CHECK(bench.field(1, "shot") == "paused");
    engine.applyTallyInput(false, 1, TallyKind::Program, false, TallyLink::Ok, tai, tai);
    engine.applyTallyInput(false, 1, TallyKind::Program, true, TallyLink::Ok, tai, tai);
    CHECK(bench.field(1, "shot") == "playing");
    CHECK(bench.plays(1, "is07") == "2");

    // A camera's tally: in the status only.
    CHECK(bench.state(1, true) == "-,-,none,none");
    engine.applyTallyInput(true, 1, TallyKind::Program, false, TallyLink::Pending, 0, 0);
    engine.applyTallyInput(true, 1, TallyKind::Program, true, TallyLink::Ok, tai, tai);
    CHECK(bench.state(1, true) == "red,-,ok,is07");
    engine.applyTallyInput(true, 1, TallyKind::Program, false, TallyLink::Lost, 0, 0);
    CHECK(bench.state(1, true) == "-,-,lost,is07");
}
