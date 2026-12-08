// Operators (docs/plans/multiview.md §1): configuration, control and its persistence.
#include "app/engine.hpp"
#include "config/config.hpp"
#include "control/operators.hpp"
#include "ops/api.hpp"
#include "util/json.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <map>
#include <string>

using namespace replay;

namespace
{
std::map<std::string, std::string> baseEnv(std::filesystem::path const& dir, int channels)
{
    return {{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "2"}, {"REPLAY_CHANNELS", std::to_string(channels)}, {"REPLAY_BUFFER_HOURS", "0.01"},
        {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"},
        {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}};
}

// The ConfigError's message of loading `env`; empty when it loads.
std::string configError(std::map<std::string, std::string> const& env, std::map<std::string, std::string> const& file = {})
{
    try
    {
        (void)loadConfig(env, file);
        return {};
    }
    catch (ConfigError const& ex)
    {
        return ex.what();
    }
}

std::filesystem::path freshDir(char const* name)
{
    auto const dir = std::filesystem::temp_directory_path() / name;
    std::filesystem::remove_all(dir);
    return dir;
}

Json status(Engine const& engine)
{
    Json doc;
    REQUIRE(parseJson(engine.statusJson(), doc));
    return doc;
}

std::string controlled(Engine const& engine, int op)
{
    return Operators::channelList(engine.operators().find(op)->controlled);
}

HttpResponse call(Engine& engine, std::string method, std::string path, std::string body = {})
{
    HttpRequest request;
    request.method = std::move(method);
    request.path = std::move(path);
    request.body = std::move(body);
    return handleApi(engine, request);
}
} // namespace

TEST_CASE("one operator owns every channel and controls the first by default")
{
    auto const loaded = loadConfig(baseEnv(freshDir("mxl-replay-op-default"), 3), {});
    auto const& list = loaded.config.operators.list();
    REQUIRE(list.size() == 1);
    CHECK(list[0].label == "Operator 1");
    CHECK(list[0].channels == std::vector<int>{1, 2, 3});
    CHECK(list[0].controlled == std::vector<int>{1});
    CHECK(list[0].primary() == 1);
    CHECK_FALSE(list[0].multiview);
    CHECK(loaded.config.operators.ownerOf(3) == 1);
}

TEST_CASE("operator configuration: labels, ownership, multiview, unowned channels")
{
    auto env = baseEnv(freshDir("mxl-replay-op-config"), 4);
    env["REPLAY_OPERATORS"] = "2";
    env["OP1_CHANNELS"] = "2, 1";
    env["OP2_CHANNELS"] = "3";
    env["OP2_LABEL"] = "EVS 2";
    env["OP2_MULTIVIEW"] = "true";
    auto const loaded = loadConfig(env, {});
    auto const& ops = loaded.config.operators;
    REQUIRE(ops.list().size() == 2);
    CHECK(ops.find(1)->channels == std::vector<int>{2, 1});
    CHECK(ops.find(1)->controlled == std::vector<int>{2});
    CHECK(ops.find(2)->label == "EVS 2");
    CHECK(ops.find(2)->multiview);
    CHECK(ops.ownerOf(1) == 1);
    CHECK(ops.ownerOf(3) == 2);
    CHECK(ops.ownerOf(4) == 0);
}

TEST_CASE("invalid operator configuration names the key")
{
    auto const base = baseEnv(freshDir("mxl-replay-op-invalid"), 2);
    auto with = [&](std::map<std::string, std::string> const& extra) {
        auto env = base;
        for (auto const& [key, value] : extra)
        {
            env[key] = value;
        }
        return configError(env);
    };
    CHECK(with({{"REPLAY_OPERATORS", "0"}}).find("REPLAY_OPERATORS") != std::string::npos);
    CHECK(with({{"REPLAY_OPERATORS", "9"}}).find("REPLAY_OPERATORS") != std::string::npos);
    CHECK(with({{"REPLAY_OPERATORS", "two"}}).find("REPLAY_OPERATORS") != std::string::npos);
    // More than one operator: each says what it owns.
    CHECK(with({{"REPLAY_OPERATORS", "2"}, {"OP1_CHANNELS", "1"}}).find("OP2_CHANNELS") != std::string::npos);
    CHECK(with({{"REPLAY_OPERATORS", "2"}}).find("OP1_CHANNELS") != std::string::npos);
    // A channel owned twice, by two operators or listed twice.
    CHECK(with({{"REPLAY_OPERATORS", "2"}, {"OP1_CHANNELS", "1"}, {"OP2_CHANNELS", "1,2"}}).find("OP2_CHANNELS") != std::string::npos);
    CHECK(with({{"OP1_CHANNELS", "1,1"}}).find("OP1_CHANNELS") != std::string::npos);
    // No channels, a channel outside 1..REPLAY_CHANNELS, not a list.
    CHECK(with({{"OP1_CHANNELS", ""}}).find("OP1_CHANNELS") != std::string::npos);
    CHECK(with({{"OP1_CHANNELS", "3"}}).find("OP1_CHANNELS") != std::string::npos);
    CHECK(with({{"OP1_CHANNELS", "0"}}).find("OP1_CHANNELS") != std::string::npos);
    CHECK(with({{"OP1_CHANNELS", "1;2"}}).find("OP1_CHANNELS") != std::string::npos);
    CHECK(with({{"OP1_MULTIVIEW", "maybe"}}).find("OP1_MULTIVIEW") != std::string::npos);
    // The keys are known to the config file; others with the prefix are not.
    CHECK(configError(base, {{"OP1_CHANNELS", "1"}, {"OP1_LABEL", "A"}, {"OP1_MULTIVIEW", "false"}, {"OP1_CONTROLLED", "1"}}).empty());
    CHECK(configError(base, {{"OP1_FOO", "1"}}).find("unknown configuration key OP1_FOO") != std::string::npos);
    CHECK(configError(base, {{"REPLAY_OPERATORS", "1"}}).empty());
    // An empty element.
    CHECK(with({{"OP1_CHANNELS", "1,"}}).find("OP1_CHANNELS") != std::string::npos);
    CHECK(with({{"OP1_CHANNELS", ",1"}}).find("OP1_CHANNELS") != std::string::npos);
    CHECK(with({{"OP1_CHANNELS", "1,,2"}}).find("OP1_CHANNELS") != std::string::npos);
    // Keys of an operator that does not exist (env or config file), not silently ignored.
    CHECK(with({{"REPLAY_OPERATORS", "2"}, {"OP1_CHANNELS", "1"}, {"OP2_CHANNELS", "2"}, {"OP3_LABEL", "C"}}).find("OP3_LABEL") != std::string::npos);
    CHECK(with({{"OP2_MULTIVIEW", "true"}}).find("OP2_MULTIVIEW") != std::string::npos);
    CHECK(with({{"OP9_CHANNELS", "1"}}).find("OP9_CHANNELS") != std::string::npos);
    CHECK(configError(base, {{"OP4_LABEL", "D"}}).find("OP4_LABEL") != std::string::npos);
    // A control left in the state by more operators before is state, not an error.
    CHECK(configError(base, {{"OP3_CONTROLLED", "1"}}).empty());
}

TEST_CASE("export: one operator owning some of the channels keeps its OP1_CHANNELS")
{
    auto env = baseEnv(freshDir("mxl-replay-op-export"), 3);
    auto const all = exportKeyValue(loadConfig(env, {}).config);
    CHECK(all.find("OP1_CHANNELS") == std::string::npos);
    env["OP1_CHANNELS"] = "1,2";
    auto const some = exportKeyValue(loadConfig(env, {}).config);
    CHECK(some.find("OP1_CHANNELS=1,2\n") != std::string::npos);
    // Every channel in another order is written out too.
    env["OP1_CHANNELS"] = "3,2,1";
    CHECK(exportKeyValue(loadConfig(env, {}).config).find("OP1_CHANNELS=3,2,1\n") != std::string::npos);
}

TEST_CASE("an invalid stored OP<n>_CONTROLLED falls back to the first channel")
{
    std::map<std::string, std::string> values{{"REPLAY_OPERATORS", "2"}, {"OP1_CHANNELS", "1,2"}, {"OP2_CHANNELS", "3"}};
    std::string error;
    for (auto const* stored : {"3", "", "x", "2,2", "1,3"})
    {
        values["OP1_CONTROLLED"] = stored;
        Operators ops;
        REQUIRE(Operators::parse(values, 3, ops, error));
        CHECK(ops.find(1)->controlled == std::vector<int>{1});
    }
    values["OP1_CONTROLLED"] = "2,1";
    Operators ops;
    REQUIRE(Operators::parse(values, 3, ops, error));
    CHECK(ops.find(1)->controlled == std::vector<int>{2, 1});
    CHECK(ops.find(1)->primary() == 2);
}

TEST_CASE("control is a non-empty subset of the operator's channels")
{
    Operators ops;
    std::string error;
    REQUIRE(Operators::parse({{"REPLAY_OPERATORS", "2"}, {"OP1_CHANNELS", "1,2"}, {"OP2_CHANNELS", "3"}}, 3, ops, error));
    CHECK(ops.setControl(1, {2}, error) == Operators::Control::Ok);
    CHECK(ops.find(1)->primary() == 2);
    CHECK(ops.setControl(1, {3}, error) == Operators::Control::Invalid);
    CHECK(error.find("does not own channel 3") != std::string::npos);
    CHECK(ops.setControl(1, {}, error) == Operators::Control::Invalid);
    CHECK(ops.setControl(1, {1, 1}, error) == Operators::Control::Invalid);
    CHECK(ops.setControl(3, {1}, error) == Operators::Control::UnknownOperator);
    // A refused change keeps what it controlled.
    CHECK(ops.find(1)->controlled == std::vector<int>{2});
    CHECK(ops.setControl(1, {1, 2}, error) == Operators::Control::Ok);
    CHECK(ops.find(1)->controlled == std::vector<int>{1, 2});
    CHECK(Operators::channelList(ops.find(1)->controlled) == "1,2");
}

TEST_CASE("control is kept in the state directory and survives a restart")
{
    auto const dir = freshDir("mxl-replay-op-persist");
    auto env = baseEnv(dir, 3);
    env["REPLAY_OPERATORS"] = "2";
    env["OP1_CHANNELS"] = "1,2";
    env["OP2_CHANNELS"] = "3";
    auto const statePath = (dir / "state" / "config.json").string();
    {
        auto const loaded = loadStartupConfig(env, {}, statePath);
        Engine engine(loaded.config, loaded.flat, loaded.state);
        std::string error;
        CHECK(engine.setControl(1, {2}, error) == Operators::Control::Ok);
        CHECK(engine.exportConfigJson().find("\"OP1_CONTROLLED\":\"2\"") != std::string::npos);
    }
    auto const again = loadStartupConfig(env, {}, statePath);
    CHECK(again.state.at("OP1_CONTROLLED") == "2");
    Engine engine(again.config, again.flat, again.state);
    CHECK(controlled(engine, 1) == "2");
    CHECK(controlled(engine, 2) == "3");
    std::filesystem::remove_all(dir);
}

TEST_CASE("import: control applies at once, operators and ownership need a restart")
{
    auto const dir = freshDir("mxl-replay-op-import");
    auto env = baseEnv(dir, 3);
    env["REPLAY_OPERATORS"] = "2";
    env["OP1_CHANNELS"] = "1,2";
    env["OP2_CHANNELS"] = "3";
    auto const loaded = loadConfig(env, {});
    Engine engine(loaded.config, loaded.flat, loaded.state);
    auto result = engine.importConfigJson(R"({"OP1_CONTROLLED":"2","OP2_LABEL":"Slomo"})");
    CHECK(result.ok);
    CHECK_FALSE(result.restartRequired);
    CHECK(controlled(engine, 1) == "2");
    CHECK(engine.operators().find(2)->label == "Slomo");
    result = engine.importConfigJson(R"({"OP2_MULTIVIEW":"true"})");
    CHECK(result.ok);
    CHECK(result.restartRequired);
    result = engine.importConfigJson(R"({"OP1_CHANNELS":"1","OP2_CHANNELS":"2,3"})");
    CHECK(result.ok);
    CHECK(result.restartRequired);
    // An import that does not load is refused, naming the key.
    result = engine.importConfigJson(R"({"OP1_CHANNELS":"1","OP2_CHANNELS":"1,3"})");
    CHECK_FALSE(result.ok);
    CHECK(result.error.find("OP2_CHANNELS") != std::string::npos);
    result = engine.importConfigJson(R"({"OP3_LABEL":"Three"})");
    CHECK_FALSE(result.ok);
    CHECK(result.error.find("OP3_LABEL") != std::string::npos);
    engine.openBuffer();
    CHECK(call(engine, "POST", "/api/v2/config/import", R"({"OP3_LABEL":"Three"})").status == 400);
    std::filesystem::remove_all(dir);
}

TEST_CASE("import: a new label of an operator with a multiview sender applies at once and needs a restart for the sender")
{
    auto const dir = freshDir("mxl-replay-op-import-label");
    auto env = baseEnv(dir, 2);
    env["REPLAY_OPERATORS"] = "2";
    env["OP1_CHANNELS"] = "1";
    env["OP2_CHANNELS"] = "2";
    env["OP1_MULTIVIEW"] = "true";
    auto const loaded = loadConfig(env, {});
    Engine engine(loaded.config, loaded.flat, loaded.state);
    // Operator 2 has no sender: nothing to restart.
    auto result = engine.importConfigJson(R"({"OP2_LABEL":"Slomo"})");
    CHECK(result.ok);
    CHECK_FALSE(result.restartRequired);
    result = engine.importConfigJson(R"({"OP1_LABEL":"EVS 1"})");
    CHECK(result.ok);
    CHECK(result.restartRequired);
    CHECK(engine.operators().find(1)->label == "EVS 1");
    MultiviewState state;
    REQUIRE(engine.multiviewState(1, state));
    CHECK(state.label == "EVS 1");
    // The same label again: no change.
    result = engine.importConfigJson(R"({"OP1_LABEL":"EVS 1"})");
    CHECK_FALSE(result.restartRequired);
    std::filesystem::remove_all(dir);
}

TEST_CASE("channel commands do not change control; the status and the API show the operators")
{
    auto const dir = freshDir("mxl-replay-op-engine");
    auto env = baseEnv(dir, 3);
    env["REPLAY_OPERATORS"] = "2";
    env["OP1_CHANNELS"] = "1,2";
    env["OP2_CHANNELS"] = "3";
    env["OP1_LABEL"] = "Left";
    auto const loaded = loadConfig(env, {});
    Engine engine(loaded.config, loaded.flat, loaded.state);
    engine.openBuffer();
    std::uint64_t const period = 20000000ull;
    for (int i = 0; i < 20; ++i)
    {
        for (int camera = 1; camera <= 2; ++camera)
        {
            Frame10 frame;
            frame.allocate(64, 32);
            frame.fill(300, 512, 512);
            engine.ingestVideo(camera, 1, static_cast<std::uint64_t>(i) * period, std::move(frame));
        }
    }
    // Every kind of channel command on the channels of operator 1, the uncontrolled one too.
    for (int channel : {1, 2, 3})
    {
        engine.setPosition(channel, 5 * period);
        engine.markIn(channel);
        engine.setPosition(channel, 10 * period);
        engine.markOut(channel);
        engine.setAngle(channel, 2);
        engine.setSpeed(channel, 0.5);
        engine.play(channel);
        engine.pause(channel);
        engine.stop(channel);
        engine.live(channel);
    }
    std::string error;
    auto const clip = engine.createClip(2, "c", false, false, error);
    REQUIRE(!clip.empty());
    (void)engine.cueShot(2, clip, {}, {}, true);
    (void)engine.render(2, 30 * period);
    CHECK(controlled(engine, 1) == "1");
    CHECK(controlled(engine, 2) == "3");

    auto doc = status(engine);
    auto const& ops = doc.get("operators")->items;
    REQUIRE(ops.size() == 2);
    CHECK(ops[0].get("index")->text == "1");
    CHECK(ops[0].get("label")->text == "Left");
    CHECK(ops[0].get("channels")->items.size() == 2);
    CHECK(ops[0].get("controlled")->items.at(0).text == "1");
    CHECK(ops[0].get("primary")->text == "1");
    auto const* multiview = ops[0].get("multiview");
    REQUIRE(multiview != nullptr);
    CHECK(multiview->kind == Json::Kind::Object);
    CHECK(multiview->get("enabled")->boolean == false);
    CHECK(multiview->get("follow")->text == "1");
    CHECK(multiview->get("position_ns") != nullptr);
    CHECK(multiview->get("live")->boolean);
    CHECK(multiview->get("cameras")->items.size() == 2);
    auto const& channels = doc.get("channels")->items;
    CHECK(channels.at(0).get("operator")->text == "1");
    CHECK(channels.at(2).get("operator")->text == "2");

    // The API: control answers {epoch, rev}; 400 for a channel not owned or an empty list, 404 for an unknown operator.
    CHECK(call(engine, "GET", "/api/v2/state/operators/1").body.find("\"label\":\"Left\"") != std::string::npos);
    CHECK(call(engine, "GET", "/api/v2/state/operators/2").status == 200);
    CHECK(call(engine, "GET", "/api/v2/state/operators/3").status == 404);
    auto response = call(engine, "POST", "/api/v2/operators/1/control", R"({"channels":[2]})");
    CHECK(response.status == 200);
    CHECK(response.body.find("\"rev\":") != std::string::npos);
    CHECK(controlled(engine, 1) == "2");
    CHECK(call(engine, "POST", "/api/v2/operators/1/control", R"({"channels":[3]})").status == 400);
    CHECK(call(engine, "POST", "/api/v2/operators/1/control", R"({"channels":[]})").status == 400);
    CHECK(call(engine, "POST", "/api/v2/operators/1/control", R"({"channels":"2"})").status == 400);
    CHECK(call(engine, "POST", "/api/v2/operators/1/control", "{}").status == 400);
    CHECK(call(engine, "POST", "/api/v2/operators/9/control", R"({"channels":[1]})").status == 404);
    // Exact paths only.
    CHECK(call(engine, "POST", "/api/v2/operators/1/anything/control", R"({"channels":[1]})").status == 404);
    CHECK(call(engine, "POST", "/api/v2/operators/1/control/", R"({"channels":[1]})").status == 404);
    CHECK(call(engine, "GET", "/api/v2/operators/1/x/multiview/layout").status == 404);
    CHECK(call(engine, "GET", "/api/v2/operators/1/layout").status == 404);
    CHECK(call(engine, "GET", "/api/v2/operators/1/multiview/layout").status == 200);
    CHECK(controlled(engine, 1) == "2");
    // The multiview follows the new primary.
    doc = status(engine);
    CHECK(doc.get("operators")->items.at(0).get("multiview")->get("follow")->text == "2");
    std::filesystem::remove_all(dir);
}

TEST_CASE("unowned channels have a null operator")
{
    auto const dir = freshDir("mxl-replay-op-unowned");
    auto env = baseEnv(dir, 2);
    env["OP1_CHANNELS"] = "2";
    auto const loaded = loadConfig(env, {});
    Engine engine(loaded.config, loaded.flat, loaded.state);
    engine.openBuffer();
    auto const doc = status(engine);
    CHECK(doc.get("channels")->items.at(0).get("operator")->kind == Json::Kind::Null);
    CHECK(doc.get("channels")->items.at(1).get("operator")->text == "1");
    CHECK(doc.get("operators")->items.at(0).get("primary")->text == "2");
    std::filesystem::remove_all(dir);
}
