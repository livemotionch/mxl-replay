// The v2 commands (SPECIFICATION.md §14.8) and what the engine does on them (§14.9): answers {epoch, rev[, id …]} whose
// rev is the batch with every field the command sets, errors with epoch and rev, if_rev (409 changed with current,
// 400 on a command that names no entity), force, and the consequences (cued shots kept and cued again, IN/OUT making
// or trimming a clip, copy for an entry, goto-mark, save-speed, speed with play, entry deletion on a channel).
#include <doctest/doctest.h>

#include "app/engine.hpp"
#include "config/config.hpp"
#include "media/audio.hpp"
#include "media/jpeg.hpp"
#include "ops/api.hpp"
#include "sync/store.hpp"
#include "util/json.hpp"

#include "ops/httpserver.hpp"

#include <arpa/inet.h>
#include <sqlite3.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <future>

#include <filesystem>
#include <sstream>
#include <map>
#include <set>
#include <thread>

using namespace replay;

namespace
{
constexpr std::uint64_t kSec = 1'000'000'000ull;

std::filesystem::path v2Dir(std::string const& name)
{
    auto const dir = std::filesystem::temp_directory_path() / ("mxl-replay-v2-" + std::to_string(::getpid()) + "-" + name);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

std::uint64_t at(int frame)
{
    return 1000 * kSec + static_cast<std::uint64_t>(frame) * 20000000ull;
}

// Two cameras (frames 0…frames-1 each), `channels` channels.
std::unique_ptr<Engine> v2Engine(std::filesystem::path const& dir, int channels = 2, int frames = 600, std::string const& cap = "100")
{
    auto const loaded = loadConfig({{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "2"}, {"REPLAY_CHANNELS", std::to_string(channels)},
                                       {"REPLAY_BUFFER_HOURS", "0.01"}, {"REPLAY_STORAGE_DIR", (dir / "media").string()},
                                       {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"REPLAY_PROTECT_MAX_PCT", cap},
                                       {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}},
        {});
    auto engine = std::make_unique<Engine>(loaded.config, loaded.flat);
    engine->openBuffer();
    for (int camera = 1; camera <= 2; ++camera)
    {
        for (int i = 0; i < frames; ++i)
        {
            Frame10 frame;
            frame.allocate(64, 32);
            frame.fill(static_cast<std::uint16_t>(100 + (i % 40) * 20), static_cast<std::uint16_t>(400 + camera * 50), 512);
            engine->ingestVideo(camera, 1, at(i), std::move(frame));
        }
    }
    return engine;
}

Json parsed(std::string const& text)
{
    Json json;
    REQUIRE_MESSAGE(parseJson(text, json), text);
    return json;
}

struct Reply
{
    int status = 0;
    Json body;
    std::string text;
    [[nodiscard]] std::uint64_t rev() const { return jsonUnsigned(*body.get("rev")).value_or(0); }
    [[nodiscard]] std::string str(char const* key) const
    {
        auto const* field = body.get(key);
        return field != nullptr && field->kind == Json::Kind::String ? field->text : std::string{};
    }
    [[nodiscard]] std::string code() const
    {
        auto const* error = body.get("error");
        return error != nullptr && error->get("code") != nullptr ? error->get("code")->text : std::string{};
    }
};

Reply v2(Engine& engine, std::string method, std::string const& path, std::string body = {}, std::string query = {})
{
    HttpRequest request;
    request.method = std::move(method);
    request.path = "/api/v2" + path;
    request.body = std::move(body);
    request.query = std::move(query);
    auto const response = handleApi(engine, request);
    Reply reply;
    reply.status = response.status;
    reply.text = response.body;
    if (response.contentType == "application/json")
    {
        reply.body = parsed(response.body);
        // Every answer and every error has the epoch and the rev.
        CHECK_MESSAGE(reply.body.get("epoch") != nullptr, response.body);
        CHECK_MESSAGE(reply.body.get("rev") != nullptr, response.body);
    }
    return reply;
}

// The ops of batch `rev`: "<collection>/<id>" → the op (its "set" or "v").
std::map<std::string, Json> batchOps(Engine& engine, std::uint64_t rev)
{
    std::map<std::string, Json> out;
    auto const batch = engine.syncStore().batch(rev);
    if (batch == nullptr)
    {
        return out;
    }
    auto const change = parsed(batch->change);
    for (auto const& op : change.get("ops")->items)
    {
        out[op.get("c")->text + "/" + op.get("id")->text] = op;
    }
    return out;
}

// A field the batch set on an entity ("set" of a patch, "v" of a put); null when it did not.
Json const* setIn(std::map<std::string, Json> const& ops, std::string const& key, char const* field)
{
    auto const it = ops.find(key);
    if (it == ops.end())
    {
        return nullptr;
    }
    auto const* values = it->second.get("set") != nullptr ? it->second.get("set") : it->second.get("v");
    return values != nullptr ? values->get(field) : nullptr;
}

// The same as text: a string's text, a number's, true/false/null; "<none>" when the batch did not set it.
std::string val(std::map<std::string, Json> const& ops, std::string const& key, char const* field)
{
    auto const* f = setIn(ops, key, field);
    if (f == nullptr)
    {
        return "<none>";
    }
    if (f->kind == Json::Kind::Bool)
    {
        return f->boolean ? "true" : "false";
    }
    if (f->kind == Json::Kind::Null)
    {
        return "null";
    }
    return f->text;
}

// The committed entity now.
Json entity(Engine& engine, int collection, std::string const& id)
{
    engine.commitSync();
    auto const text = engine.syncStore().entity(collection, id);
    REQUIRE_MESSAGE(!text.empty(), id);
    return parsed(text);
}

std::string field(Json const& json, char const* key)
{
    auto const* f = json.get(key);
    REQUIRE_MESSAGE(f != nullptr, key);
    return f->kind == Json::Kind::String ? f->text : f->text.empty() ? (f->kind == Json::Kind::Bool ? (f->boolean ? "true" : "false") : "null") : f->text;
}

// A clip of frames from…to on channel `channel`'s camera (made with the v2 commands; the marks let go).
std::string makeClip(Engine& engine, int from, int to, std::string const& name = "c", int channel = 1)
{
    auto const c = "/channels/" + std::to_string(channel);
    REQUIRE(v2(engine, "POST", c + "/position", "{\"tai_ns\":" + std::to_string(at(from)) + "}").status == 200);
    REQUIRE(v2(engine, "POST", c + "/marks", R"({"which":"in"})").status == 200);
    REQUIRE(v2(engine, "POST", c + "/position", "{\"tai_ns\":" + std::to_string(at(to)) + "}").status == 200);
    REQUIRE(v2(engine, "POST", c + "/marks", R"({"which":"out"})").status == 200);
    auto const made = v2(engine, "POST", "/clips", "{\"channel\":" + std::to_string(channel) + ",\"name\":\"" + name + "\"}");
    REQUIRE_MESSAGE(made.status == 201, made.text);
    return made.str("id");
}

// A clip's tag ids ("tag-2,tag-1") as their names ("Save, Goal").
std::string tagNames(Engine& engine, std::string const& ids)
{
    std::string out;
    std::stringstream list(ids);
    std::string id;
    auto const tags = engine.tags();
    while (std::getline(list, id, ','))
    {
        for (auto const& tag : tags)
        {
            if (tag.id == id)
            {
                out += (out.empty() ? "" : ", ") + tag.name;
            }
        }
    }
    return out;
}

std::string channelPath(int channel)
{
    return "/channels/" + std::to_string(channel);
}
} // namespace

TEST_CASE("v2: answers carry epoch and rev; errors have a code, the epoch and the rev; a write that changes nothing makes no batch")
{
    auto const dir = v2Dir("shapes");
    auto engine = v2Engine(dir);
    auto& store = engine->syncStore();
    engine->commitSync();
    auto const epoch = store.epoch();
    // A command: its answer's rev is the batch it made.
    auto const played = v2(*engine, "POST", "/channels/1/transport", R"({"command":"pause"})");
    CHECK(played.status == 200);
    CHECK(played.str("epoch") == epoch);
    CHECK(played.rev() == store.rev());
    CHECK(engine->syncStore().batch(played.rev()) != nullptr);
    // Again: nothing changes, no batch, the newest rev.
    auto const again = v2(*engine, "POST", "/channels/1/transport", R"({"command":"pause"})");
    CHECK(again.status == 200);
    CHECK(again.rev() == played.rev());
    // Errors.
    auto const unknown = v2(*engine, "POST", "/channels/9/transport", R"({"command":"play"})");
    CHECK(unknown.status == 404);
    CHECK(unknown.code() == "not_found");
    CHECK(unknown.str("epoch") == epoch);
    CHECK(unknown.rev() == store.rev());
    CHECK(v2(*engine, "POST", "/channels/1/transport", R"({"command":"rewind"})").code() == "bad_request");
    CHECK(v2(*engine, "POST", "/channels/1/transport", R"({"command":)").status == 400);
    CHECK(v2(*engine, "POST", "/channels/1/speed", R"({"speed":3})").status == 400);
    CHECK(v2(*engine, "POST", "/channels/1/speed", R"({"speed":"x"})").status == 400);
    CHECK(v2(*engine, "POST", "/channels/1/position", R"({})").status == 400);
    CHECK(v2(*engine, "POST", "/channels/1/marks", R"({"which":"middle"})").status == 400);
    CHECK(v2(*engine, "POST", "/channels/1/angle", R"({"camera":3})").status == 400);
    CHECK(v2(*engine, "POST", "/channels/1/cue", R"({})").status == 400);
    CHECK(v2(*engine, "POST", "/channels/1/cue", R"({"clip_id":"clip-404"})").code() == "not_found");
    CHECK(v2(*engine, "POST", "/channels/1/goto-mark", R"({"mark_id":"mark-9"})").code() == "not_found");
    CHECK(v2(*engine, "POST", "/channels/1/mode", R"({"motion":"warp"})").status == 400);
    CHECK(v2(*engine, "POST", "/channels/1/idle-playlist", R"({"playlist_id":"playlist-404"})").code() == "not_found");
    CHECK(v2(*engine, "POST", "/nothing", "{}").code() == "not_found");
    CHECK(v2(*engine, "GET", "/clips").code() == "not_found");
    CHECK(v2(*engine, "POST", "/operators/1/control", R"({"channels":[7]})").code() == "bad_request");
    // The transport's next without an entry after: no_entry.
    CHECK(v2(*engine, "POST", "/channels/1/transport", R"({"command":"next"})").code() == "no_entry");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("v2: if_rev on an entity, an entry, a channel; 409 changed with current (null when deleted); 400 where no entity is named")
{
    auto const dir = v2Dir("if-rev");
    auto engine = v2Engine(dir);
    auto const clip = makeClip(*engine, 10, 30);
    auto const rev = jsonUnsigned(*entity(*engine, Engine::kSyncClips, clip).get("rev")).value_or(0);
    // A stale rev: nothing changes, 409 changed with the clip as it is.
    auto const stale = v2(*engine, "PATCH", "/clips/" + clip, "{\"name\":\"x\",\"if_rev\":" + std::to_string(rev - 1) + "}");
    CHECK(stale.status == 409);
    CHECK(stale.code() == "changed");
    REQUIRE(stale.body.get("current") != nullptr);
    CHECK(stale.body.get("current")->get("name")->text == "c");
    CHECK(jsonUnsigned(*stale.body.get("current")->get("rev")).value_or(0) == rev);
    CHECK(engine->clip(clip).name == "c");
    // The rev it has: done.
    auto const renamed = v2(*engine, "PATCH", "/clips/" + clip, "{\"name\":\"x\",\"if_rev\":" + std::to_string(rev) + "}");
    CHECK(renamed.status == 200);
    CHECK(engine->clip(clip).name == "x");
    // DELETE takes it in the query.
    CHECK(v2(*engine, "DELETE", "/clips/" + clip, {}, "if_rev=" + std::to_string(rev)).code() == "changed");
    CHECK(v2(*engine, "DELETE", "/clips/" + clip, {}, "if_rev=" + std::to_string(renamed.rev())).status == 200);
    // Deleted: current null.
    auto const gone = v2(*engine, "PATCH", "/clips/" + clip, "{\"name\":\"y\",\"if_rev\":" + std::to_string(renamed.rev()) + "}");
    CHECK(gone.code() == "changed");
    CHECK(gone.body.get("current")->kind == Json::Kind::Null);
    // An entry: its own rev, not the playlist's.
    auto const a = makeClip(*engine, 40, 50, "a");
    auto const list = v2(*engine, "POST", "/playlists", "{\"name\":\"L\",\"entries\":[{\"clip_id\":\"" + a + "\"},{\"clip_id\":\"" + a + "\"}]}");
    REQUIRE(list.status == 201);
    auto const id = list.str("id");
    auto const entries = entity(*engine, Engine::kSyncPlaylists, id).get("entries")->items;
    auto const e1 = entries[0].get("id")->text;
    auto const e2 = entries[1].get("id")->text;
    auto const e1rev = jsonUnsigned(*entries[0].get("rev")).value_or(0);
    // The other entry changes: e1's rev stays, so an edit of e1 with its rev is fine.
    REQUIRE(v2(*engine, "PATCH", "/playlists/" + id + "/entries/" + e2, R"({"speed":0.5})").status == 200);
    CHECK(v2(*engine, "PATCH", "/playlists/" + id + "/entries/" + e1, "{\"skip\":true,\"if_rev\":" + std::to_string(e1rev) + "}").status == 200);
    auto const stalEntry = v2(*engine, "PATCH", "/playlists/" + id + "/entries/" + e1, "{\"skip\":false,\"if_rev\":" + std::to_string(e1rev) + "}");
    CHECK(stalEntry.code() == "changed");
    CHECK(stalEntry.body.get("current")->get("id")->text == e1);
    CHECK(stalEntry.body.get("current")->get("skip")->boolean);
    CHECK(v2(*engine, "DELETE", "/playlists/" + id + "/entries/" + e1, {}, "if_rev=1").code() == "changed");
    // A channel's rev.
    auto const channelRev = jsonUnsigned(*entity(*engine, Engine::kSyncChannels, "1").get("rev")).value_or(0);
    CHECK(v2(*engine, "POST", "/channels/1/transport", "{\"command\":\"pause\",\"if_rev\":" + std::to_string(channelRev + 100) + "}").code() == "changed");
    CHECK(v2(*engine, "POST", "/channels/1/transport", "{\"command\":\"pause\",\"if_rev\":" + std::to_string(channelRev) + "}").status == 200);
    // Commands that name no entity: 400.
    CHECK(v2(*engine, "POST", "/clips", R"({"channel":1,"if_rev":3})").code() == "bad_request");
    CHECK(v2(*engine, "POST", "/playlists", R"({"if_rev":3})").code() == "bad_request");
    CHECK(v2(*engine, "PUT", "/tags/order", R"({"ids":[],"if_rev":3})").code() == "bad_request");
    CHECK(v2(*engine, "POST", "/marks", R"({"channel":1,"if_rev":3})").code() == "bad_request");
    CHECK(v2(*engine, "DELETE", "/marks", {}, "if_rev=3").code() == "bad_request");
    CHECK(v2(*engine, "POST", "/uploads", "x", "name=a&if_rev=3").code() == "bad_request");
    CHECK(v2(*engine, "PATCH", "/clips/" + a, R"({"if_rev":"x"})").code() == "bad_request");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("v2 transport, speed, position: the batch has the fields the command sets; speed below 1 leaves live; speed with play plays")
{
    auto const dir = v2Dir("transport");
    auto engine = v2Engine(dir);
    auto const clip = makeClip(*engine, 10, 30);
    REQUIRE(v2(*engine, "POST", "/channels/1/transport", R"({"command":"live"})").status == 200);
    // Live, speed 50 %: leaves live and plays from the live picture, in the command's batch.
    auto const slow = v2(*engine, "POST", "/channels/1/speed", R"({"speed":0.5})");
    REQUIRE(slow.status == 200);
    auto ops = batchOps(*engine, slow.rev());
    CHECK(val(ops, "channels/1", "live") == "false");
    CHECK(val(ops, "channels/1", "playing") == "true");
    CHECK(val(ops, "channels/1", "shot") == "playing");
    // Live again; 100 % stays live.
    REQUIRE(v2(*engine, "POST", "/channels/1/transport", R"({"command":"live"})").status == 200);
    v2(*engine, "POST", "/channels/1/speed", R"({"speed":1})");
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "live") == "true");
    // Cued: a scrub pauses it (in the same batch).
    auto const cue = v2(*engine, "POST", "/channels/1/cue", "{\"clip_id\":\"" + clip + "\"}");
    CHECK(cue.str("shot") == "cued");
    ops = batchOps(*engine, cue.rev());
    CHECK(val(ops, "channels/1", "shot") == "cued");
    CHECK(val(ops, "channels/1", "clip") == clip);
    CHECK(val(ops, "channels/1", "in_ns") == std::to_string(at(10)));
    // Grains go by: still cued (the engine keeps it until the channel moves).
    for (int i = 0; i < 3; ++i)
    {
        (void)engine->render(1, 1500 * kSec + static_cast<std::uint64_t>(i) * 20000000ull);
    }
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "shot") == "cued");
    // A goto-mark, a cue: out of turn.
    (void)engine->syncCapture();
    v2(*engine, "POST", "/channels/1/cue", "{\"clip_id\":\"" + clip + "\"}");
    CHECK(engine->syncCapture().oot.empty()); // cued already: nothing changed, no tick
    auto const scrub = v2(*engine, "POST", "/channels/1/position", R"({"frames":2})");
    CHECK(val(batchOps(*engine, scrub.rev()), "channels/1", "shot") == "paused");
    // The fader with play: plays a paused channel; without play only the speed.
    auto const fader = v2(*engine, "POST", "/channels/1/speed", R"({"speed":0.25})");
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "playing") == "false");
    (void)fader;
    auto const lever = v2(*engine, "POST", "/channels/1/speed", R"({"speed":0.3,"play":true})");
    ops = batchOps(*engine, lever.rev());
    CHECK(val(ops, "channels/1", "playing") == "true");
    CHECK(val(ops, "channels/1", "shot") == "playing");
    // A speed of 0 with play does not play.
    REQUIRE(v2(*engine, "POST", "/channels/1/transport", R"({"command":"pause"})").status == 200);
    v2(*engine, "POST", "/channels/1/speed", R"({"speed":0,"play":true})");
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "playing") == "false");
    // goto-in on a cued channel: paused.
    v2(*engine, "POST", "/channels/1/cue", "{\"clip_id\":\"" + clip + "\"}");
    auto const gotoIn = v2(*engine, "POST", "/channels/1/marks", R"({"which":"goto-in"})");
    CHECK(val(batchOps(*engine, gotoIn.rev()), "channels/1", "shot") == "paused");
    // Uncue: the clip and the marks go in the batch.
    auto const uncue = v2(*engine, "POST", "/channels/1/transport", R"({"command":"uncue"})");
    ops = batchOps(*engine, uncue.rev());
    CHECK(val(ops, "channels/1", "clip").empty());
    CHECK(val(ops, "channels/1", "has_in") == "false");
    // Out of turn: a transport command flags the channel.
    (void)engine->syncCapture();
    v2(*engine, "POST", "/channels/1/transport", R"({"command":"play"})");
    CHECK(!engine->syncCapture().oot.empty());
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("v2 cue and play: a cued shot cued again changes nothing; a moved one is loaded again at IN; play plays from IN; playlists at an entry")
{
    auto const dir = v2Dir("cue");
    auto engine = v2Engine(dir);
    auto const clip = makeClip(*engine, 10, 30);
    auto const first = v2(*engine, "POST", "/channels/1/cue", "{\"clip_id\":\"" + clip + "\"}");
    REQUIRE(first.status == 200);
    auto const again = v2(*engine, "POST", "/channels/1/cue", "{\"clip_id\":\"" + clip + "\"}");
    CHECK(again.rev() == first.rev());
    CHECK(again.str("shot") == "cued");
    // Played on a bit: cue loads it again at IN, paused, cued.
    v2(*engine, "POST", "/channels/1/transport", R"({"command":"play"})");
    for (int i = 0; i < 5; ++i)
    {
        (void)engine->render(1, 2000 * kSec + static_cast<std::uint64_t>(i) * 20000000ull);
    }
    auto const recue = v2(*engine, "POST", "/channels/1/cue", "{\"clip_id\":\"" + clip + "\"}");
    CHECK(recue.str("shot") == "cued");
    auto ops = batchOps(*engine, recue.rev());
    CHECK(val(ops, "channels/1", "playing") == "false");
    CHECK(val(ops, "channels/1", "shot") == "cued");
    // play: from IN.
    auto const play = v2(*engine, "POST", "/channels/1/play", "{\"clip_id\":\"" + clip + "\"}");
    CHECK(play.str("shot") == "playing");
    // A playlist at an entry, its first playable without one; an empty one: 409 empty.
    auto const b = makeClip(*engine, 40, 60, "b");
    auto const list = v2(*engine, "POST", "/playlists", "{\"name\":\"L\",\"entries\":[{\"clip_id\":\"" + clip + "\",\"skip\":true},{\"clip_id\":\"" + b + "\"}]}");
    auto const id = list.str("id");
    auto const entries = entity(*engine, Engine::kSyncPlaylists, id).get("entries")->items;
    auto const firstCue = v2(*engine, "POST", "/channels/2/cue", "{\"playlist_id\":\"" + id + "\"}");
    ops = batchOps(*engine, firstCue.rev());
    CHECK(val(ops, "channels/2", "entry") == entries[1].get("id")->text); // the skipped one passed over
    CHECK(val(ops, "channels/2", "playlist") == id);
    CHECK(val(ops, "channels/2", "clip") == b);
    CHECK(val(ops, "channels/2", "live") == "false");
    // Cued on purpose: a skipped entry plays.
    auto const skipped = v2(*engine, "POST", "/channels/2/cue", "{\"playlist_id\":\"" + id + "\",\"entry_id\":\"" + entries[0].get("id")->text + "\"}");
    CHECK(val(batchOps(*engine, skipped.rev()), "channels/2", "clip") == clip);
    CHECK(v2(*engine, "POST", "/channels/2/cue", "{\"playlist_id\":\"" + id + "\",\"entry_id\":\"e-999\"}").code() == "not_found");
    auto const empty = v2(*engine, "POST", "/playlists", R"({"name":"E"})").str("id");
    CHECK(v2(*engine, "POST", "/channels/2/play", "{\"playlist_id\":\"" + empty + "\"}").code() == "empty");
    // An entry whose clip is gone: 409 empty.
    REQUIRE(v2(*engine, "DELETE", "/clips/" + clip).status == 200);
    CHECK(v2(*engine, "POST", "/channels/2/cue", "{\"playlist_id\":\"" + id + "\",\"entry_id\":\"" + entries[0].get("id")->text + "\"}").code() == "empty");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("v2 cued shots follow an edit of their clip or entry; not the paused or playing ones, not the channel whose marks made it")
{
    auto const dir = v2Dir("recue");
    auto engine = v2Engine(dir, 3);
    auto const clip = makeClip(*engine, 10, 30);
    // Channel 1 and 2 cued on the clip; channel 3 cued and then scrubbed (paused).
    for (int channel = 1; channel <= 3; ++channel)
    {
        REQUIRE(v2(*engine, "POST", channelPath(channel) + "/cue", "{\"clip_id\":\"" + clip + "\"}").status == 200);
    }
    v2(*engine, "POST", "/channels/3/position", R"({"frames":1})");
    auto const edit = v2(*engine, "PATCH", "/clips/" + clip, "{\"in_ns\":" + std::to_string(at(14)) + ",\"speed\":0.5}");
    REQUIRE(edit.status == 200);
    auto ops = batchOps(*engine, edit.rev());
    CHECK(val(ops, "clips/" + clip, "in_ns") == std::to_string(at(14)));
    CHECK(val(ops, "channels/1", "in_ns") == std::to_string(at(14)));
    CHECK(val(ops, "channels/2", "in_ns") == std::to_string(at(14)));
    CHECK(val(ops, "channels/3", "in_ns") == "<none>");
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "shot") == "cued");
    // A name changes nothing about how it plays: no re-cue.
    auto const name = v2(*engine, "PATCH", "/clips/" + clip, R"({"name":"n"})");
    CHECK(batchOps(*engine, name.rev()).count("channels/1") == 0);
    // IN with edit_clip on channel 1 trims the clip: channel 2 (cued) follows, channel 1 stays where it is.
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(12)) + "}");
    REQUIRE(v2(*engine, "POST", "/channels/2/cue", "{\"clip_id\":\"" + clip + "\"}").status == 200);
    auto const trim = v2(*engine, "POST", "/channels/1/marks", R"({"which":"in","edit_clip":true})");
    CHECK(trim.str("did") == "trim");
    CHECK(trim.str("clip_id") == clip);
    ops = batchOps(*engine, trim.rev());
    CHECK(val(ops, "clips/" + clip, "in_ns") == std::to_string(at(12)));
    CHECK(val(ops, "channels/2", "in_ns") == std::to_string(at(12)));
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "shot") == "paused");
    // An entry edit: a channel cued on that entry follows; one on another entry does not.
    auto const b = makeClip(*engine, 50, 70, "b", 3);
    auto const list = v2(*engine, "POST", "/playlists", "{\"name\":\"L\",\"entries\":[{\"clip_id\":\"" + clip + "\"},{\"clip_id\":\"" + b + "\"}]}").str("id");
    auto const entries = entity(*engine, Engine::kSyncPlaylists, list).get("entries")->items;
    auto const e1 = entries[0].get("id")->text;
    auto const e2 = entries[1].get("id")->text;
    v2(*engine, "POST", "/channels/1/cue", "{\"playlist_id\":\"" + list + "\",\"entry_id\":\"" + e2 + "\"}");
    v2(*engine, "POST", "/channels/2/cue", "{\"playlist_id\":\"" + list + "\",\"entry_id\":\"" + e1 + "\"}");
    auto const entryEdit = v2(*engine, "PATCH", "/playlists/" + list + "/entries/" + e2, R"({"clip_id":")" + clip + "\"}");
    ops = batchOps(*engine, entryEdit.rev());
    CHECK(val(ops, "channels/1", "clip") == clip);
    CHECK(val(ops, "channels/2", "clip") == "<none>");
    // Skip does not change how a cued entry plays: no re-cue.
    auto const skip = v2(*engine, "PATCH", "/playlists/" + list + "/entries/" + e2, R"({"skip":true})");
    CHECK(batchOps(*engine, skip.rev()).count("channels/1") == 0);
    // Edit all: the speed of every entry; both cued channels follow: cued again at the new speed (a motion column, and
    // out of turn).
    (void)engine->syncCapture();
    auto const all = v2(*engine, "PATCH", "/playlists/" + list + "/entries", R"({"speed":0.75})");
    REQUIRE(all.status == 200);
    auto const capture = engine->syncCapture();
    std::set<std::string> oot;
    for (auto const& [stream, id] : capture.oot)
    {
        if (stream == 0)
        {
            oot.insert(id);
        }
    }
    CHECK(oot.count("1") == 1);
    CHECK(oot.count("2") == 1);
    CHECK(oot.count("3") == 0);
    for (auto const& row : capture.rows[0])
    {
        if (row.id != "3")
        {
            CHECK(parsed(row.json).items[6].text == "0.75"); // target_speed
        }
    }
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("v2 marks with edit_clip: OUT makes a clip (on live too), lets go of the marks only when not live; OUT not after IN; the protection cap and force")
{
    auto const dir = v2Dir("marks");
    auto engine = v2Engine(dir, 2, 600, "1");
    // Not live, nothing loaded: IN, OUT → a clip; the marks let go.
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(10)) + "}");
    CHECK(v2(*engine, "POST", "/channels/1/marks", R"({"which":"in","edit_clip":true})").str("did") == "mark");
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(20)) + "}");
    auto const made = v2(*engine, "POST", "/channels/1/marks", R"({"which":"out","edit_clip":true})");
    CHECK(made.str("did") == "new");
    auto const clip = made.str("clip_id");
    REQUIRE(!clip.empty());
    auto ops = batchOps(*engine, made.rev());
    CHECK(ops.count("clips/" + clip) == 1);
    CHECK(val(ops, "channels/1", "has_in") == "false");
    CHECK(engine->clip(clip).inNs == at(10));
    // OUT not after IN: no clip, the reason.
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(30)) + "}");
    v2(*engine, "POST", "/channels/1/marks", R"({"which":"in"})");
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(25)) + "}");
    auto const before = v2(*engine, "POST", "/channels/1/marks", R"({"which":"out","edit_clip":true})");
    CHECK(before.str("did") == "mark");
    CHECK(!before.str("reason").empty());
    // At the cap (1 %): 409 protect_cap, the mark stays; again with force makes it.
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(40)) + "}");
    auto const capped = v2(*engine, "POST", "/channels/1/marks", R"({"which":"out","edit_clip":true})");
    CHECK(capped.status == 409);
    CHECK(capped.code() == "protect_cap");
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "out_ns") == std::to_string(at(40)));
    auto const forced = v2(*engine, "POST", "/channels/1/marks", R"({"which":"out","edit_clip":true,"force":true})");
    CHECK(forced.str("did") == "new");
    // Live: OUT after an IN makes a clip; the marks stay.
    REQUIRE(v2(*engine, "POST", "/channels/2/transport", R"({"command":"live"})").status == 200);
    for (int i = 0; i < 3; ++i)
    {
        (void)engine->render(2, at(100 + i * 10) + 2 * 20000000ull);
        if (i == 0)
        {
            v2(*engine, "POST", "/channels/2/marks", R"({"which":"in"})");
        }
    }
    auto const live = v2(*engine, "POST", "/channels/2/marks", R"({"which":"out","edit_clip":true,"force":true})");
    CHECK(live.str("did") == "new");
    auto const channel2 = entity(*engine, Engine::kSyncChannels, "2");
    CHECK(field(channel2, "live") == "true");
    CHECK(field(channel2, "has_in") == "true");
    CHECK(field(channel2, "has_out") == "true");
    // Without edit_clip: only the mark.
    CHECK(v2(*engine, "POST", "/channels/2/marks", R"({"which":"out"})").str("did") == "mark");
    // POST /clips at the cap: 409 protect_cap; force makes it; keep_marks keeps the marks.
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(50)) + "}");
    v2(*engine, "POST", "/channels/1/marks", R"({"which":"in"})");
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(60)) + "}");
    v2(*engine, "POST", "/channels/1/marks", R"({"which":"out"})");
    CHECK(v2(*engine, "POST", "/clips", R"({"channel":1})").code() == "protect_cap");
    auto const kept = v2(*engine, "POST", "/clips", R"({"channel":1,"force":true,"keep_marks":true})");
    CHECK(kept.status == 201);
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "has_in") == "true");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("v2 marks trim the loaded clip within 10 s of it; an angle with edit_clip moves the clip to that camera (cameras.on in the batch)")
{
    auto const dir = v2Dir("trim-angle");
    auto engine = v2Engine(dir, 2, 1200, "1");
    auto const clip = makeClip(*engine, 100, 200);
    REQUIRE(v2(*engine, "POST", "/channels/1/cue", "{\"clip_id\":\"" + clip + "\"}").status == 200);
    // OUT 5 frames later: the clip's OUT (shorter range: no cap).
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(150)) + "}");
    auto const trim = v2(*engine, "POST", "/channels/1/marks", R"({"which":"out","edit_clip":true})");
    CHECK(trim.str("did") == "trim");
    CHECK(engine->clip(clip).outNs == at(150));
    // OUT 4 s past it: still within 10 s, a longer range at the cap: protect_cap; with force: trim.
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(350)) + "}");
    CHECK(v2(*engine, "POST", "/channels/1/marks", R"({"which":"out","edit_clip":true})").code() == "protect_cap");
    CHECK(v2(*engine, "POST", "/channels/1/marks", R"({"which":"out","edit_clip":true,"force":true})").str("did") == "trim");
    CHECK(engine->clip(clip).outNs == at(350));
    // More than 10 s away: a new clip (OUT), the loaded clip kept, its marks too.
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(1150)) + "}");
    auto const far = v2(*engine, "POST", "/channels/1/marks", R"({"which":"out","edit_clip":true,"force":true})");
    CHECK(far.str("did") == "new");
    CHECK(far.str("clip_id") != clip);
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "clip") == clip);
    // Marks back on the clip; an angle with edit_clip: the clip's camera, in the batch with the channel's and cameras.on.
    v2(*engine, "POST", "/channels/1/cue", "{\"clip_id\":\"" + clip + "\"}");
    (void)engine->render(1, 5000 * kSec);
    auto const angle = v2(*engine, "POST", "/channels/1/angle", R"({"camera":2,"edit_clip":true,"force":true})");
    CHECK(angle.status == 200);
    CHECK(angle.str("clip_id") == clip);
    auto ops = batchOps(*engine, angle.rev());
    CHECK(val(ops, "clips/" + clip, "camera") == "2");
    CHECK(val(ops, "channels/1", "camera") == "2");
    CHECK(val(ops, "channels/1", "shot") == "paused");
    REQUIRE(setIn(ops, "cameras/2", "on") != nullptr);
    CHECK(setIn(ops, "cameras/2", "on")->items.size() == 1);
    CHECK(engine->clip(clip).camera == 2);
    // At the cap without force: 409, the angle stays.
    auto const capped = v2(*engine, "POST", "/channels/1/angle", R"({"camera":1,"edit_clip":true})");
    CHECK(capped.code() == "protect_cap");
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "camera") == "1");
    CHECK(engine->clip(clip).camera == 2);
    // Without edit_clip only the channel.
    v2(*engine, "POST", "/channels/1/angle", R"({"camera":2})");
    auto const plain = v2(*engine, "POST", "/channels/1/angle", R"({"camera":1})");
    CHECK(batchOps(*engine, plain.rev()).count("clips/" + clip) == 0);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("v2 goto-mark, save-speed: one command each; 409 gone and empty")
{
    auto const dir = v2Dir("goto");
    auto engine = v2Engine(dir);
    auto const clip = makeClip(*engine, 10, 30);
    auto const mark = v2(*engine, "POST", "/marks", "{\"tai_ns\":" + std::to_string(at(55)) + ",\"camera\":2,\"name\":\"M\"}");
    REQUIRE(mark.status == 201);
    auto const old = v2(*engine, "POST", "/marks", "{\"tai_ns\":" + std::to_string(at(0) - 10 * kSec) + ",\"camera\":1}");
    CHECK(v2(*engine, "POST", "/channels/1/goto-mark", "{\"mark_id\":\"" + old.str("id") + "\"}").code() == "gone");
    // From a playing clip: let go, paused at the mark on its camera, one batch.
    v2(*engine, "POST", "/channels/1/play", "{\"clip_id\":\"" + clip + "\"}");
    auto const go = v2(*engine, "POST", "/channels/1/goto-mark", "{\"mark_id\":\"" + mark.str("id") + "\"}");
    REQUIRE(go.status == 200);
    auto const ops = batchOps(*engine, go.rev());
    CHECK(val(ops, "channels/1", "clip").empty());
    CHECK(val(ops, "channels/1", "camera") == "2");
    CHECK(val(ops, "channels/1", "playing") == "false");
    CHECK(val(ops, "channels/1", "shot") == "paused");
    engine->commitSync();
    // The position (motion) is the mark's.
    auto capture = engine->syncCapture();
    CHECK(parsed(capture.rows[0][0].json).items[1].text == std::to_string(at(55)));
    // From live: pauses there.
    v2(*engine, "POST", "/channels/2/transport", R"({"command":"live"})");
    v2(*engine, "POST", "/channels/2/goto-mark", "{\"mark_id\":\"" + mark.str("id") + "\"}");
    CHECK(field(entity(*engine, Engine::kSyncChannels, "2"), "live") == "false");
    // save-speed: nothing loaded → empty; a clip → its speed; an entry → the entry's.
    CHECK(v2(*engine, "POST", "/channels/1/save-speed").code() == "empty");
    v2(*engine, "POST", "/channels/1/cue", "{\"clip_id\":\"" + clip + "\"}");
    v2(*engine, "POST", "/channels/1/speed", R"({"speed":0.333})");
    auto const saved = v2(*engine, "POST", "/channels/1/save-speed");
    CHECK(saved.str("clip_id") == clip);
    CHECK(saved.body.get("speed")->text == "0.33");
    CHECK(val(batchOps(*engine, saved.rev()), "clips/" + clip, "speed") == "0.33");
    auto const list = v2(*engine, "POST", "/playlists", "{\"name\":\"L\",\"entries\":[{\"clip_id\":\"" + clip + "\",\"speed\":1}]}").str("id");
    v2(*engine, "POST", "/channels/1/cue", "{\"playlist_id\":\"" + list + "\"}");
    v2(*engine, "POST", "/channels/1/speed", R"({"speed":-0.5})");
    auto const entrySaved = v2(*engine, "POST", "/channels/1/save-speed");
    CHECK(entrySaved.str("playlist_id") == list);
    CHECK(!entrySaved.str("entry_id").empty());
    CHECK(entrySaved.body.get("speed")->text == "0.5");
    CHECK(engine->playlist(list).entries[0].speed == doctest::Approx(0.5));
    CHECK(engine->clip(clip).speed == doctest::Approx(0.33));
    // The entry's own cued channel is cued again (its target speed the entry's).
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "shot") == "cued");
    v2(*engine, "POST", "/channels/1/transport", R"({"command":"live"})");
    CHECK(v2(*engine, "POST", "/channels/1/save-speed").code() == "empty");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("v2 entries: add after/first/last with the defaults, move, edit, delete, edit all (speed null), clear; ids kept")
{
    auto const dir = v2Dir("entries");
    auto engine = v2Engine(dir);
    auto const a = makeClip(*engine, 10, 30, "a");
    REQUIRE(v2(*engine, "PATCH", "/clips/" + a, R"({"speed":0.5})").status == 200);
    auto const b = makeClip(*engine, 40, 60, "b");
    auto const list = v2(*engine, "POST", "/playlists", R"({"name":"L"})");
    REQUIRE(list.status == 201);
    auto const id = list.str("id");
    auto const path = "/playlists/" + id + "/entries";
    auto const e1 = v2(*engine, "POST", path, "{\"clip_id\":\"" + a + "\"}");
    CHECK(e1.status == 201);
    auto const e2 = v2(*engine, "POST", path, "{\"clip_id\":\"" + b + "\",\"after\":null,\"end\":\"freeze\"}");
    auto const e3 = v2(*engine, "POST", path, "{\"clip_id\":\"" + b + "\",\"after\":\"" + e2.str("id") + "\",\"speed\":2}");
    // The batch of an add: the playlist's entries whole, with the new entry's id, its rev the answer's.
    auto const addOps = batchOps(*engine, e3.rev());
    auto const* entries = setIn(addOps, "playlists/" + id, "entries");
    REQUIRE(entries != nullptr);
    REQUIRE(entries->items.size() == 3);
    CHECK(entries->items[0].get("id")->text == e2.str("id"));
    CHECK(entries->items[1].get("id")->text == e3.str("id"));
    CHECK(entries->items[2].get("id")->text == e1.str("id"));
    CHECK(jsonUnsigned(*entries->items[1].get("rev")).value_or(0) == e3.rev());
    CHECK(jsonUnsigned(*entries->items[0].get("rev")).value_or(0) < e3.rev());
    // Defaults: the clip's speed, next, auto-advance, cut, audio_frames -1, own audio, not skipped.
    auto const stored = engine->playlist(id);
    auto const& first = stored.entries[2];
    CHECK(first.speed == doctest::Approx(0.5));
    CHECK(first.end == EndAction::Next);
    CHECK(first.autoAdvance);
    CHECK(first.transition == Transition::Cut);
    CHECK(first.audioFrames == -1);
    CHECK(first.ownAudio);
    CHECK(!first.skip);
    CHECK(stored.entries[0].end == EndAction::Freeze);
    CHECK(v2(*engine, "POST", path, "{\"clip_id\":\"clip-404\"}").code() == "not_found");
    CHECK(v2(*engine, "POST", path, "{\"clip_id\":\"" + a + "\",\"after\":\"e-404\"}").code() == "not_found");
    CHECK(v2(*engine, "POST", path, "{\"clip_id\":\"" + a + "\",\"speed\":3}").code() == "bad_request");
    CHECK(v2(*engine, "POST", path, "{\"clip_id\":\"" + a + "\",\"transition\":\"wipe\"}").code() == "bad_request");
    // Move: first, after another; ids kept.
    CHECK(v2(*engine, "POST", path + "/" + e1.str("id") + "/move", R"({"after":null})").status == 200);
    CHECK(engine->playlist(id).entries[0].id == e1.str("id"));
    CHECK(v2(*engine, "POST", path + "/" + e1.str("id") + "/move", "{\"after\":\"" + e3.str("id") + "\"}").status == 200);
    CHECK(engine->playlist(id).entries[2].id == e1.str("id"));
    CHECK(v2(*engine, "POST", path + "/" + e1.str("id") + "/move", R"({})").code() == "bad_request");
    // Edit one: a mix of 10 frames.
    REQUIRE(v2(*engine, "PATCH", path + "/" + e1.str("id"), R"({"transition":"mix","transition_frames":10,"own_audio":false})").status == 200);
    auto const edited = engine->playlist(id).entries[2];
    CHECK(edited.transition == Transition::Mix);
    CHECK(edited.transitionFrames == 10);
    CHECK(!edited.ownAudio);
    CHECK(edited.id == e1.str("id"));
    CHECK(v2(*engine, "PATCH", path + "/e-404", R"({"skip":true})").code() == "not_found");
    // Edit all: speed null puts each at its clip's speed.
    REQUIRE(v2(*engine, "PATCH", path, R"({"speed":1.5,"auto_advance":false})").status == 200);
    for (auto const& entry : engine->playlist(id).entries)
    {
        CHECK(entry.speed == doctest::Approx(1.5));
        CHECK(!entry.autoAdvance);
    }
    REQUIRE(v2(*engine, "PATCH", path, R"({"speed":null})").status == 200);
    for (auto const& entry : engine->playlist(id).entries)
    {
        CHECK(entry.speed == doctest::Approx(entry.clipId == a ? 0.5 : 1.0));
    }
    CHECK(v2(*engine, "PATCH", path, "{\"clip_id\":\"" + a + "\"}").code() == "bad_request");
    // Delete one; clear.
    CHECK(v2(*engine, "DELETE", path + "/" + e2.str("id")).status == 200);
    CHECK(engine->playlist(id).entries.size() == 2);
    CHECK(v2(*engine, "DELETE", path).status == 200);
    CHECK(engine->playlist(id).entries.empty());
    // A new entry never takes an id that was used.
    auto const e4 = v2(*engine, "POST", path, "{\"clip_id\":\"" + a + "\"}");
    std::set<std::string> used{e1.str("id"), e2.str("id"), e3.str("id")};
    CHECK(used.count(e4.str("id")) == 0);
    // The playlist: name, loop, aux partial; an unknown aux source 404.
    CHECK(v2(*engine, "PATCH", "/playlists/" + id, R"({"name":"M","loop":true,"aux":{"level_db":-6}})").status == 200);
    CHECK(engine->playlist(id).name == "M");
    CHECK(engine->playlist(id).loop);
    CHECK(engine->playlist(id).aux.levelDb == doctest::Approx(-6));
    CHECK(v2(*engine, "PATCH", "/playlists/" + id, R"({"aux":{"source":"audio-404"}})").code() == "not_found");
    CHECK(v2(*engine, "DELETE", "/playlists/" + id).status == 200);
    CHECK(v2(*engine, "DELETE", "/playlists/" + id).code() == "not_found");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("v2 entries: two clients editing two entries at once both keep their edit")
{
    auto const dir = v2Dir("concurrent");
    auto engine = v2Engine(dir);
    auto const a = makeClip(*engine, 10, 30, "a");
    std::string body = "{\"name\":\"L\",\"entries\":[";
    for (int i = 0; i < 20; ++i)
    {
        body += std::string(i > 0 ? "," : "") + "{\"clip_id\":\"" + a + "\"}";
    }
    auto const id = v2(*engine, "POST", "/playlists", body + "]}").str("id");
    auto const entries = engine->playlist(id).entries;
    // Client 1 edits the even entries' speed, client 2 the odd entries' end, each entry with its if_rev, at once.
    std::vector<std::uint64_t> revs;
    for (auto const& item : entity(*engine, Engine::kSyncPlaylists, id).get("entries")->items)
    {
        revs.push_back(jsonUnsigned(*item.get("rev")).value_or(0));
    }
    auto const client = [&](int parity) {
        for (std::size_t i = static_cast<std::size_t>(parity); i < entries.size(); i += 2)
        {
            auto const fields = parity == 0 ? std::string("\"speed\":0.25") : std::string("\"end\":\"black\"");
            HttpRequest request;
            request.method = "PATCH";
            request.path = "/api/v2/playlists/" + id + "/entries/" + entries[i].id;
            request.body = "{" + fields + ",\"if_rev\":" + std::to_string(revs[i]) + "}";
            auto const response = handleApi(*engine, request);
            CHECK_MESSAGE(response.status == 200, response.body);
        }
    };
    std::thread one(client, 0);
    std::thread two(client, 1);
    one.join();
    two.join();
    auto const after = engine->playlist(id).entries;
    REQUIRE(after.size() == entries.size());
    for (std::size_t i = 0; i < after.size(); ++i)
    {
        CHECK(after[i].id == entries[i].id);
        if (i % 2 == 0)
        {
            CHECK(after[i].speed == doctest::Approx(0.25));
            CHECK(after[i].end == EndAction::Next);
        }
        else
        {
            CHECK(after[i].speed == doctest::Approx(1.0));
            CHECK(after[i].end == EndAction::Black);
        }
    }
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("v2: the channel's entry deleted: it keeps its clip, position and shot (cued becomes paused); entry \"\", next_entry the one after")
{
    auto const dir = v2Dir("entry-delete");
    auto engine = v2Engine(dir);
    auto const a = makeClip(*engine, 10, 30, "a");
    auto const b = makeClip(*engine, 40, 60, "b");
    auto const id = v2(*engine, "POST", "/playlists", "{\"name\":\"L\",\"entries\":[{\"clip_id\":\"" + a + "\"},{\"clip_id\":\"" + a + "\"},{\"clip_id\":\"" + b + "\"}]}").str("id");
    auto const entries = engine->playlist(id).entries;
    REQUIRE(v2(*engine, "POST", "/channels/1/cue", "{\"playlist_id\":\"" + id + "\",\"entry_id\":\"" + entries[0].id + "\"}").status == 200);
    auto const deleted = v2(*engine, "DELETE", "/playlists/" + id + "/entries/" + entries[0].id);
    auto const ops = batchOps(*engine, deleted.rev());
    // The entry with the same clip is not taken for it.
    CHECK(val(ops, "channels/1", "entry").empty());
    CHECK(val(ops, "channels/1", "shot") == "paused");
    auto const channel = entity(*engine, Engine::kSyncChannels, "1");
    CHECK(field(channel, "next_entry") == entries[1].id);
    CHECK(field(channel, "clip") == a);
    CHECK(field(channel, "playlist") == id);
    // No re-cue for it: an edit of the entry after does not move it.
    auto const edit = v2(*engine, "PATCH", "/playlists/" + id + "/entries/" + entries[1].id, R"({"speed":0.5})");
    CHECK(val(batchOps(*engine, edit.rev()), "channels/1", "clip") == "<none>");
    // Play: the clip plays on, then the playlist goes on with next_entry.
    v2(*engine, "POST", "/channels/1/transport", R"({"command":"play"})");
    bool onNext = false;
    for (int i = 0; i < 200 && !onNext; ++i)
    {
        (void)engine->render(1, 3000 * kSec + static_cast<std::uint64_t>(i) * 20000000ull);
        onNext = field(entity(*engine, Engine::kSyncChannels, "1"), "entry") == entries[1].id;
    }
    CHECK(onNext);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("v2 copy for this entry: one command; the copy's name, the entry plays it, the channel cued on it again; 409 not_on_entry and no_marks")
{
    auto const dir = v2Dir("copy-entry");
    auto engine = v2Engine(dir);
    auto const a = makeClip(*engine, 10, 60, "Goal (wide)");
    REQUIRE(v2(*engine, "PATCH", "/clips/" + a, R"({"speed":0.5,"end":"black","colour":"#123456"})").status == 200);
    REQUIRE(v2(*engine, "POST", "/clips/" + a + "/tags", R"({"name":"Home"})").status == 200);
    auto const id = v2(*engine, "POST", "/playlists", "{\"name\":\"Show\",\"entries\":[{\"clip_id\":\"" + a + "\"}]}").str("id");
    auto const entry = engine->playlist(id).entries[0].id;
    auto const path = "/playlists/" + id + "/entries/" + entry + "/copy";
    CHECK(v2(*engine, "POST", path, R"({"channel":1})").code() == "not_on_entry");
    REQUIRE(v2(*engine, "POST", "/channels/1/cue", "{\"playlist_id\":\"" + id + "\"}").status == 200);
    v2(*engine, "POST", "/channels/1/marks", R"({"which":"clear-out"})");
    CHECK(v2(*engine, "POST", path, R"({"channel":1})").code() == "no_marks");
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(20)) + "}");
    v2(*engine, "POST", "/channels/1/marks", R"({"which":"in"})");
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(40)) + "}");
    v2(*engine, "POST", "/channels/1/marks", R"({"which":"out"})");
    auto const copied = v2(*engine, "POST", path, R"({"channel":1})");
    REQUIRE(copied.status == 201);
    auto const copy = copied.str("id");
    auto const clip = engine->clip(copy);
    CHECK(clip.name == "Goal (Show)");
    CHECK(clip.inNs == at(20));
    CHECK(clip.outNs == at(40));
    CHECK(clip.speed == doctest::Approx(0.5));
    CHECK(clip.end == EndAction::Black);
    CHECK(clip.colour == "#123456");
    CHECK(clip.tags == engine->clip(a).tags);
    // One batch: the clip, the entry, the channel cued on the entry at the copy's IN.
    auto const ops = batchOps(*engine, copied.rev());
    CHECK(ops.count("clips/" + copy) == 1);
    REQUIRE(setIn(ops, "playlists/" + id, "entries") != nullptr);
    CHECK(setIn(ops, "playlists/" + id, "entries")->items[0].get("clip_id")->text == copy);
    CHECK(val(ops, "channels/1", "clip") == copy);
    auto const channel = entity(*engine, Engine::kSyncChannels, "1");
    CHECK(field(channel, "shot") == "cued");
    CHECK(field(channel, "entry") == entry);
    CHECK(field(channel, "in_ns") == std::to_string(at(20)));
    // Again: "(Show 2)".
    auto const second = v2(*engine, "POST", path, R"({"channel":1})");
    CHECK(engine->clip(second.str("id")).name == "Goal (Show 2)");
    CHECK(engine->clip(v2(*engine, "POST", path, R"({"channel":1,"name":"Mine"})").str("id")).name == "Mine");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("v2 tags: create (409 exists with current), rename, case-only rename, merge, colour, delete off every clip, order; clip tags by id and name")
{
    auto const dir = v2Dir("tags");
    auto engine = v2Engine(dir);
    auto const a = makeClip(*engine, 10, 30, "a");
    auto const b = makeClip(*engine, 40, 60, "b");
    auto const goal = v2(*engine, "POST", "/tags", R"({"name":"Winner","colour":"#FF0000"})");
    CHECK(goal.status == 201);
    auto const goalId = goal.str("id");
    auto const exists = v2(*engine, "POST", "/tags", R"({"name":"winner"})");
    CHECK(exists.status == 409);
    CHECK(exists.code() == "exists");
    CHECK(exists.body.get("current")->get("id")->text == goalId);
    CHECK(v2(*engine, "POST", "/tags", R"({"name":""})").code() == "bad_request");
    CHECK(v2(*engine, "POST", "/tags", R"({"name":"a,b"})").code() == "bad_request");
    CHECK(v2(*engine, "POST", "/tags", R"({"name":"x","colour":"red"})").code() == "bad_request");
    // A clip's tags: by name (makes it at the end), by id.
    auto const home = v2(*engine, "POST", "/clips/" + a + "/tags", R"({"name":"Bench"})");
    CHECK(home.status == 200);
    auto const homeId = home.str("id");
    CHECK(engine->tags().back().id == homeId);
    CHECK(v2(*engine, "POST", "/clips/" + a + "/tags", R"({"name":"winner"})").str("id") == goalId);
    auto const put = v2(*engine, "PUT", "/clips/" + b + "/tags/" + goalId);
    CHECK(put.status == 200);
    auto const putOps = batchOps(*engine, put.rev());
    REQUIRE(setIn(putOps, "clips/" + b, "tags") != nullptr);
    CHECK(setIn(putOps, "clips/" + b, "tags")->items[0].text == goalId);
    CHECK(v2(*engine, "PUT", "/clips/" + b + "/tags/" + goalId).rev() == put.rev()); // has it: nothing
    CHECK(v2(*engine, "PUT", "/clips/" + b + "/tags/tag-404").code() == "not_found");
    CHECK(engine->clip(a).tags == homeId + "," + goalId);
    // A case-only rename is a rename.
    REQUIRE(v2(*engine, "PATCH", "/tags/" + goalId, R"({"name":"WINNER"})").status == 200);
    CHECK(tagNames(*engine, goalId) == "WINNER");
    // Merge: Bench renamed to winner: a gets Winner once, Bench goes; the id left is Winner's; the colour.
    auto const merged = v2(*engine, "PATCH", "/tags/" + homeId, R"({"name":"winner","colour":"#00ff00"})");
    CHECK(merged.str("id") == goalId);
    CHECK(engine->clip(a).tags == goalId);
    auto ops = batchOps(*engine, merged.rev());
    CHECK(ops.at("tags/" + homeId).get("op")->text == "del");
    CHECK(val(ops, "tags/" + goalId, "colour") == "#00ff00");
    // Order: every tag once.
    auto tags = engine->tags();
    std::vector<std::string> ids;
    for (auto const& tag : tags)
    {
        ids.push_back(tag.id);
    }
    std::reverse(ids.begin(), ids.end());
    std::string list = "[";
    for (auto const& id : ids)
    {
        list += (list.size() > 1 ? ",\"" : "\"") + id + "\"";
    }
    auto const ordered = v2(*engine, "PUT", "/tags/order", "{\"ids\":" + list + "]}");
    CHECK(ordered.status == 200);
    CHECK(engine->tags().front().id == ids.front());
    CHECK(val(batchOps(*engine, ordered.rev()), "tags/" + ids.front(), "pos") == "0");
    CHECK(v2(*engine, "PUT", "/tags/order", "{\"ids\":[\"" + goalId + "\"]}").code() == "bad_request");
    CHECK(v2(*engine, "PUT", "/tags/order", "{\"ids\":[\"" + goalId + "\",\"" + goalId + "\"]}").code() == "bad_request");
    // Delete: off every clip and the list, the pos after it close up, one batch.
    auto const before = engine->tags().size();
    auto const gone = v2(*engine, "DELETE", "/tags/" + goalId);
    CHECK(gone.status == 200);
    CHECK(engine->tags().size() == before - 1);
    CHECK(engine->clip(a).tags.empty());
    CHECK(engine->clip(b).tags.empty());
    ops = batchOps(*engine, gone.rev());
    CHECK(ops.count("clips/" + a) == 1);
    CHECK(ops.count("clips/" + b) == 1);
    CHECK(ops.at("tags/" + goalId).get("op")->text == "del");
    auto const state = parsed(engine->syncStateJson(sync::Mask{1} << Engine::kSyncTags, {}));
    std::set<std::string> positions;
    for (auto const& tag : state.get("state")->get("tags")->items)
    {
        positions.insert(tag.get("pos")->text);
    }
    CHECK(positions.size() == before - 1);
    CHECK(positions.count(std::to_string(before - 2)) == 1);
    CHECK(v2(*engine, "DELETE", "/tags/" + goalId).code() == "not_found");
    CHECK(v2(*engine, "DELETE", "/clips/" + a + "/tags/" + engine->tags().front().id).status == 200);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("v2 clips: POST with angles (id the channel's camera's), tag_ids, the marks let go; PATCH, copy, DELETE; marks and audio items")
{
    auto const dir = v2Dir("clips");
    auto engine = v2Engine(dir);
    auto const tag = v2(*engine, "POST", "/tags", R"({"name":"Winner"})").str("id");
    v2(*engine, "POST", "/channels/1/angle", R"({"camera":2})");
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(10)) + "}");
    v2(*engine, "POST", "/channels/1/marks", R"({"which":"in"})");
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(20)) + "}");
    v2(*engine, "POST", "/channels/1/marks", R"({"which":"out"})");
    CHECK(v2(*engine, "POST", "/clips", "{\"channel\":1,\"tag_ids\":[\"tag-404\"]}").code() == "not_found");
    CHECK(v2(*engine, "POST", "/clips", R"({"channel":1,"angles":[3]})").code() == "bad_request");
    CHECK(v2(*engine, "POST", "/clips", R"({})").code() == "bad_request");
    auto const made = v2(*engine, "POST", "/clips", "{\"channel\":1,\"name\":\"G\",\"all_angles\":true,\"tag_ids\":[\"" + tag + "\"],\"post_roll\":false}");
    REQUIRE(made.status == 201);
    REQUIRE(made.body.get("ids")->items.size() == 2);
    CHECK(engine->clip(made.str("id")).camera == 2); // the channel's camera
    CHECK(engine->clip(made.str("id")).tags == tag);
    CHECK(!engine->clip(made.str("id")).postRoll);
    auto const ops = batchOps(*engine, made.rev());
    CHECK(ops.count("clips/" + made.body.get("ids")->items[0].text) == 1);
    CHECK(ops.count("clips/" + made.body.get("ids")->items[1].text) == 1);
    CHECK(val(ops, "channels/1", "has_in") == "false"); // let go of the marks
    CHECK(v2(*engine, "POST", "/clips", R"({"channel":1})").code() == "no_marks");
    // PATCH.
    auto const id = made.str("id");
    CHECK(v2(*engine, "PATCH", "/clips/" + id, R"({"speed":3})").code() == "bad_request");
    CHECK(v2(*engine, "PATCH", "/clips/" + id, R"({"tags":"Goal"})").code() == "bad_request");
    CHECK(v2(*engine, "PATCH", "/clips/" + id, "{\"in_ns\":" + std::to_string(at(0) - 100 * kSec) + "}").code() == "no_frame");
    auto const patched = v2(*engine, "PATCH", "/clips/" + id, R"({"name":"N","end":"loop","motion":"blend"})");
    CHECK(patched.status == 200);
    CHECK(engine->clip(id).end == EndAction::Loop);
    CHECK(v2(*engine, "PATCH", "/clips/clip-404", R"({"name":"N"})").code() == "not_found");
    // Copy, delete.
    auto const copy = v2(*engine, "POST", "/clips/" + id + "/copy", R"({"name":"C"})");
    CHECK(copy.status == 201);
    CHECK(engine->clip(copy.str("id")).name == "C");
    CHECK(v2(*engine, "DELETE", "/clips/" + copy.str("id")).status == 200);
    CHECK(v2(*engine, "DELETE", "/clips/" + copy.str("id")).code() == "not_found");
    // Marks.
    auto const mark = v2(*engine, "POST", "/marks", R"({"channel":1,"name":"M"})");
    CHECK(mark.status == 201);
    CHECK(v2(*engine, "PATCH", "/marks/" + mark.str("id"), R"({"name":"N"})").status == 200);
    CHECK(engine->marks().front().name == "N");
    CHECK(v2(*engine, "PATCH", "/marks/mark-404", R"({"name":"N"})").code() == "not_found");
    CHECK(v2(*engine, "DELETE", "/marks/" + mark.str("id")).status == 200);
    v2(*engine, "POST", "/marks", R"({"channel":1})");
    CHECK(v2(*engine, "DELETE", "/marks").status == 200);
    CHECK(engine->marks().empty());
    CHECK(v2(*engine, "POST", "/marks", R"({"channel":9})").code() == "not_found");
    // Audio items.
    CHECK(v2(*engine, "PATCH", "/audio/audio-404", R"({"name":"x"})").code() == "not_found");
    // Operators.
    CHECK(v2(*engine, "POST", "/operators/1/control", R"({"channels":[1]})").status == 200);
    CHECK(v2(*engine, "POST", "/operators/9/control", R"({"channels":[1]})").code() == "not_found");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("v2 uploads: the new clip or audio item and the aux_for playlist's source are the upload's own batch, its rev the answer's")
{
    auto const dir = v2Dir("upload");
    auto engine = v2Engine(dir);
    auto const a = makeClip(*engine, 10, 30, "a");
    auto const list = v2(*engine, "POST", "/playlists", "{\"name\":\"L\",\"entries\":[{\"clip_id\":\"" + a + "\"}]}").str("id");
    std::vector<float> tone(48000 * 2, 0.25F);
    auto const wav = writeWav(tone, 2, 48000);
    CHECK(v2(*engine, "POST", "/uploads", std::string(wav.begin(), wav.end()), "name=bed&aux_for=playlist-404").code() == "not_found");
    auto const uploaded = v2(*engine, "POST", "/uploads", std::string(wav.begin(), wav.end()), "name=bed&aux_for=" + list);
    REQUIRE_MESSAGE(uploaded.status == 201, uploaded.text);
    CHECK(uploaded.str("kind") == "audio");
    auto const id = uploaded.str("id");
    CHECK(engine->syncStore().rev() == uploaded.rev());
    auto const ops = batchOps(*engine, uploaded.rev());
    CHECK(ops.count("audio/" + id) == 1);
    REQUIRE(setIn(ops, "playlists/" + list, "aux") != nullptr);
    CHECK(setIn(ops, "playlists/" + list, "aux")->get("source")->text == id);
    // A picture: a clip.
    Frame10 frame;
    frame.allocate(64, 32);
    frame.fill(300, 512, 512);
    auto const jpeg = encodeJpeg422(frame, 90);
    auto const picture = v2(*engine, "POST", "/uploads", std::string(jpeg.begin(), jpeg.end()), "name=still");
    REQUIRE_MESSAGE(picture.status == 201, picture.text);
    CHECK(picture.str("kind") == "clip");
    CHECK(batchOps(*engine, picture.rev()).count("clips/" + picture.str("id")) == 1);
    CHECK(v2(*engine, "PATCH", "/audio/" + id, R"({"name":"Bed"})").status == 200);
    CHECK(engine->audioItem(id).name == "Bed");
    auto const deleted = v2(*engine, "DELETE", "/audio/" + id);
    CHECK(deleted.status == 200);
    // The playlists that used it lose their aux, in the same batch.
    auto const auxGone = batchOps(*engine, deleted.rev());
    REQUIRE(setIn(auxGone, "playlists/" + list, "aux") != nullptr);
    CHECK(setIn(auxGone, "playlists/" + list, "aux")->get("source")->text.empty());
    CHECK(v2(*engine, "POST", "/uploads", "", "name=x").code() == "bad_request");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("v2 config: export version 2 (tag ids, entry ids) and import of version 2 and version 1; a new epoch")
{
    auto const dir = v2Dir("config");
    auto engine = v2Engine(dir);
    auto const a = makeClip(*engine, 10, 30, "a");
    auto const tag = v2(*engine, "POST", "/clips/" + a + "/tags", R"({"name":"Goal"})").str("id");
    v2(*engine, "PATCH", "/tags/" + tag, R"({"colour":"#00ff00"})");
    auto const list = v2(*engine, "POST", "/playlists", "{\"name\":\"L\",\"entries\":[{\"clip_id\":\"" + a + "\"}]}").str("id");
    auto const entry = engine->playlist(list).entries[0].id;
    HttpRequest request;
    request.method = "GET";
    request.path = "/api/v2/config/export";
    auto const exported = handleApi(*engine, request);
    REQUIRE(exported.status == 200);
    auto const doc = parsed(exported.body);
    CHECK(doc.get("version")->text == "2");
    CHECK(doc.get("tag_colours") == nullptr);
    Json const* clip = nullptr;
    for (auto const& item : doc.get("clips")->items)
    {
        if (item.get("id")->text == a)
        {
            clip = &item;
        }
    }
    REQUIRE(clip != nullptr);
    CHECK(clip->get("tags")->items.at(0).text == tag);
    CHECK(doc.get("playlists")->items.at(0).get("entries")->items.at(0).get("id")->text == entry);
    bool found = false;
    for (auto const& item : doc.get("tags")->items)
    {
        found = found || (item.get("id")->text == tag && item.get("name")->text == "Goal" && item.get("colour")->text == "#00ff00");
    }
    CHECK(found);
    // Into a fresh replay: ids kept, counters past them, a new epoch at rev 1.
    auto const other = v2Dir("config-b");
    auto second = v2Engine(other);
    auto const epoch = second->syncStore().epoch();
    auto const imported = v2(*second, "POST", "/config/import", exported.body);
    REQUIRE_MESSAGE(imported.status == 200, imported.text);
    CHECK(imported.body.get("ok")->boolean);
    CHECK(imported.str("epoch") != epoch);
    CHECK(imported.rev() == 1);
    CHECK(second->clip(a).tags == tag);
    CHECK(tagNames(*second, tag) == "Goal");
    CHECK(second->playlist(list).entries.at(0).id == entry);
    auto const fresh = v2(*second, "POST", "/playlists/" + list + "/entries", "{\"clip_id\":\"" + a + "\"}").str("id");
    CHECK(fresh != entry);
    CHECK(std::stoi(fresh.substr(2)) > std::stoi(entry.substr(2)));
    CHECK(v2(*second, "POST", "/tags", R"({"name":"New"})").str("id") != tag);
    // Version 1 (a saved production): names become tags, entries get new ids.
    auto const v1 = std::string(R"({"version":1,"clips":[{"id":"clip-77","name":"old","camera":1,"in_ns":)") + std::to_string(at(5)) + R"(,"out_ns":)" +
                    std::to_string(at(9)) + R"(,"tags":"Save, goal"}],"playlists":[{"id":"playlist-78","name":"P","entries":[{"clip_id":"clip-77"}]}],"tags":["Save","Goal"],"tag_colours":{"save":"#0000ff"}})";
    auto const old = v2(*second, "POST", "/config/import", v1);
    REQUIRE_MESSAGE(old.status == 200, old.text);
    CHECK(tagNames(*second, second->clip("clip-77").tags) == "Save, Goal");
    CHECK(second->clip("clip-77").tags.find(tag) != std::string::npos); // Goal kept its id
    CHECK(!second->playlist("playlist-78").entries.at(0).id.empty());
    CHECK(v2(*second, "POST", "/config/import", "nope").code() == "bad_request");
    second.reset();
    engine.reset();
    std::filesystem::remove_all(dir);
    std::filesystem::remove_all(other);
}

TEST_CASE("v2 reads: renders, exports, workers, nmos, the preview map, the multiview layout and the JPEGs at /api/v2")
{
    auto const dir = v2Dir("reads");
    auto engine = v2Engine(dir);
    auto const clip = makeClip(*engine, 10, 30);
    auto const get = [&](std::string const& path, std::string const& query = {}) {
        HttpRequest request;
        request.method = "GET";
        request.path = "/api/v2" + path;
        request.query = query;
        return handleApi(*engine, request);
    };
    CHECK(get("/renders").body == "[]");
    CHECK(get("/exports").status == 200);
    CHECK(get("/workers").body == "[]");
    CHECK(get("/nmos").body.find("\"senders\"") != std::string::npos);
    CHECK(get("/preview/map").status == 200);
    CHECK(get("/operators/1/multiview/layout").body.find("\"tiles\"") != std::string::npos);
    CHECK(get("/cameras/1/preview.jpg").contentType == "image/jpeg");
    CHECK(get("/cameras/1/preview.jpg", "tai_ns=" + std::to_string(at(12))).contentType == "image/jpeg");
    CHECK(get("/clips/" + clip + "/thumbnail.jpg").contentType == "image/jpeg");
    auto const missing = get("/cameras/9/preview.jpg");
    CHECK(missing.status == 404);
    CHECK(parsed(missing.body).get("error")->get("code")->text == "not_found");
    CHECK(get("/exports/export-404/file").status == 404);
    // Jobs: DELETE answers {epoch, rev}; unknown: 404.
    CHECK(v2(*engine, "DELETE", "/renders/render-404").code() == "not_found");
    CHECK(v2(*engine, "DELETE", "/exports/export-404").code() == "not_found");
    CHECK(v2(*engine, "POST", "/clips/" + clip + "/render", R"({"engine":"warp","speed":0.5})").code() == "bad_request");
    CHECK(v2(*engine, "POST", "/clips/clip-404/exports", R"({})").code() == "not_found");
    engine.reset();
    std::filesystem::remove_all(dir);
}

// ---- Review of step 6: regression tests, each failing before its fix ----

namespace
{
// The newest row of the `channels` stream for `channel` (motion columns: pos_ns at 1, target_speed at 6).
Json channelRow(Engine& engine, int channel)
{
    auto const capture = engine.syncCapture();
    for (auto const& row : capture.rows[0])
    {
        if (row.id == std::to_string(channel))
        {
            return parsed(row.json);
        }
    }
    FAIL("no row");
    return {};
}

bool validUtf8(std::string const& text)
{
    std::size_t i = 0;
    while (i < text.size())
    {
        auto const c = static_cast<unsigned char>(text[i]);
        int n = c < 0x80 ? 0 : (c >> 5) == 0x6 ? 1 : (c >> 4) == 0xe ? 2 : (c >> 3) == 0x1e ? 3 : -1;
        if (n < 0 || i + static_cast<std::size_t>(n) >= text.size() + (n == 0 ? 1 : 0))
        {
            if (n != 0)
            {
                return false;
            }
        }
        for (int k = 1; k <= n; ++k)
        {
            if (i + static_cast<std::size_t>(k) >= text.size() || (static_cast<unsigned char>(text[i + static_cast<std::size_t>(k)]) >> 6) != 0x2)
            {
                return false;
            }
        }
        i += static_cast<std::size_t>(n) + 1;
    }
    return true;
}
} // namespace

TEST_CASE("review A1: cue after a jog, an angle, a cleared OUT or a fader move reloads at IN, cued, never plays")
{
    auto const dir = v2Dir("a1");
    auto engine = v2Engine(dir);
    auto const clip = makeClip(*engine, 10, 30);
    REQUIRE(v2(*engine, "PATCH", "/clips/" + clip, R"({"speed":0.5})").status == 200);
    auto const cueIt = [&] { return v2(*engine, "POST", "/channels/1/cue", "{\"clip_id\":\"" + clip + "\"}"); };
    // A jog, then cue: at IN, cued, not playing.
    cueIt();
    v2(*engine, "POST", "/channels/1/position", R"({"frames":3})");
    CHECK(cueIt().str("shot") == "cued");
    auto channel = entity(*engine, Engine::kSyncChannels, "1");
    CHECK(field(channel, "playing") == "false");
    CHECK(channelRow(*engine, 1).items[1].text == std::to_string(at(10)));
    // An angle, then cue: back on the clip's camera, cued.
    v2(*engine, "POST", "/channels/1/angle", R"({"camera":2})");
    CHECK(cueIt().str("shot") == "cued");
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "camera") == "1");
    // OUT cleared on the cued shot: a cue gives it back.
    v2(*engine, "POST", "/channels/1/marks", R"({"which":"clear-out"})");
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "shot") == "cued");
    cueIt();
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "has_out") == "true");
    // The fader moved without play: a cue puts the clip's speed back.
    v2(*engine, "POST", "/channels/1/speed", R"({"speed":1.5})");
    CHECK(channelRow(*engine, 1).items[6].text == "1.5");
    cueIt();
    CHECK(channelRow(*engine, 1).items[6].text == "0.5");
    // Nothing differs from a fresh cue: no batch.
    auto const before = engine->syncStore().rev();
    CHECK(cueIt().rev() == before);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review A2: a tag merge over 400 clips holds the engine lock under 50 ms (one transaction)")
{
    auto const dir = v2Dir("a2");
    auto engine = v2Engine(dir, 2, 30);
    auto const a = v2(*engine, "POST", "/tags", R"({"name":"Merge me"})").str("id");
    auto const b = v2(*engine, "POST", "/tags", R"({"name":"Into"})").str("id");
    {
        // 400 clips with the tag, written directly (fast).
        v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(2)) + "}");
        v2(*engine, "POST", "/channels/1/marks", R"({"which":"in"})");
        v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(8)) + "}");
        v2(*engine, "POST", "/channels/1/marks", R"({"which":"out"})");
        for (int i = 0; i < 400; ++i)
        {
            REQUIRE(v2(*engine, "POST", "/clips", "{\"channel\":1,\"keep_marks\":true,\"tag_ids\":[\"" + a + "\"]}").status == 201);
        }
    }
    auto const began = std::chrono::steady_clock::now();
    auto const merged = v2(*engine, "PATCH", "/tags/" + a, R"({"name":"into"})");
    auto const ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    CHECK(merged.str("id") == b);
    MESSAGE("merge of 400 clips: " << ms << " ms");
    CHECK(ms < 50);
    for (auto const& clip : engine->clips())
    {
        CHECK(clip.tags == b);
    }
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review A3: invalid UTF-8 in a body is 400; legacy stored names never reach the sync encoded as invalid UTF-8")
{
    auto const dir = v2Dir("a3");
    auto engine = v2Engine(dir, 2, 30);
    auto const bad = std::string("{\"name\":\"x\xff\xfey\"}");
    CHECK(v2(*engine, "POST", "/tags", bad).code() == "bad_request");
    CHECK(v2(*engine, "POST", "/playlists", std::string("{\"name\":\"\xc3\"}")).code() == "bad_request");
    CHECK(v2(*engine, "POST", "/playlists", std::string("{\"name\":\"\xed\xa0\x80\"}")).code() == "bad_request"); // a surrogate
    CHECK(v2(*engine, "POST", "/playlists", std::string("{\"name\":\"caf\xc3\xa9\"}")).status == 201);
    // A name stored before (not through the API): the snapshot and the change are valid UTF-8.
    engine->createPlaylist(std::string("legacy \xff\xc3("), {});
    auto const rev = engine->commitSync().rev;
    CHECK(validUtf8(engine->syncStore().batch(rev)->change));
    CHECK(validUtf8(engine->syncStateJson(sync::kAll, {})));
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review A4: a clip's tag by name finds it trimmed as a tag is; 40 characters, not bytes")
{
    auto const dir = v2Dir("a4");
    auto engine = v2Engine(dir, 2, 30);
    auto const clip = makeClip(*engine, 2, 8);
    auto const count = engine->tags().size();
    auto const goal = engine->tags().front();
    CHECK(v2(*engine, "POST", "/clips/" + clip + "/tags", "{\"name\":\"\\t" + goal.name + "\\n\"}").str("id") == goal.id);
    CHECK(engine->tags().size() == count);
    std::string e25;
    for (int i = 0; i < 25; ++i)
    {
        e25 += "\xc3\xa9";
    }
    CHECK(v2(*engine, "POST", "/tags", "{\"name\":\"" + e25 + "\"}").status == 201);
    std::string e41;
    for (int i = 0; i < 41; ++i)
    {
        e41 += "\xc3\xa9";
    }
    CHECK(v2(*engine, "POST", "/tags", "{\"name\":\"" + e41 + "\"}").code() == "bad_request");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review A5: after the channel's entry is deleted, next_entry stays the entry that followed through inserts and moves, and plays next")
{
    auto const dir = v2Dir("a5");
    auto engine = v2Engine(dir);
    auto const a = makeClip(*engine, 10, 20, "a");
    auto const b = makeClip(*engine, 30, 40, "b");
    auto const c = makeClip(*engine, 50, 60, "c");
    auto const id = v2(*engine, "POST", "/playlists",
        "{\"name\":\"L\",\"entries\":[{\"clip_id\":\"" + a + "\"},{\"clip_id\":\"" + b + "\"},{\"clip_id\":\"" + c + "\"}]}").str("id");
    auto const entries = engine->playlist(id).entries;
    REQUIRE(v2(*engine, "POST", "/channels/1/cue", "{\"playlist_id\":\"" + id + "\"}").status == 200);
    v2(*engine, "DELETE", "/playlists/" + id + "/entries/" + entries[0].id);
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "next_entry") == entries[1].id);
    v2(*engine, "POST", "/playlists/" + id + "/entries", "{\"clip_id\":\"" + c + "\",\"after\":null}");
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "next_entry") == entries[1].id);
    v2(*engine, "POST", "/playlists/" + id + "/entries/" + entries[2].id + "/move", R"({"after":null})");
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "next_entry") == entries[1].id);
    // The followed entry deleted too: the one after it.
    // Play to the end of the clip: the entry that followed plays.
    v2(*engine, "POST", "/channels/1/transport", R"({"command":"play"})");
    std::string now;
    for (int i = 0; i < 100 && now.empty(); ++i)
    {
        (void)engine->render(1, 3000 * kSec + static_cast<std::uint64_t>(i) * 20000000ull);
        now = field(entity(*engine, Engine::kSyncChannels, "1"), "entry");
    }
    CHECK(now == entries[1].id);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review A6: the fader with play on an ended shot plays it again from IN, not ending again at OUT")
{
    auto const dir = v2Dir("a6");
    auto engine = v2Engine(dir);
    auto const clip = makeClip(*engine, 10, 14);
    REQUIRE(v2(*engine, "PATCH", "/clips/" + clip, R"({"post_roll":false})").status == 200);
    v2(*engine, "POST", "/channels/1/play", "{\"clip_id\":\"" + clip + "\"}");
    for (int i = 0; i < 20; ++i)
    {
        (void)engine->render(1, 3000 * kSec + static_cast<std::uint64_t>(i) * 20000000ull);
    }
    REQUIRE(field(entity(*engine, Engine::kSyncChannels, "1"), "shot") == "ended");
    auto const lever = v2(*engine, "POST", "/channels/1/speed", R"({"speed":0.5,"play":true})");
    CHECK(val(batchOps(*engine, lever.rev()), "channels/1", "shot") == "playing");
    CHECK(channelRow(*engine, 1).items[1].text == std::to_string(at(10)));
    for (int i = 0; i < 3; ++i)
    {
        (void)engine->render(1, 4000 * kSec + static_cast<std::uint64_t>(i) * 20000000ull);
    }
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "shot") == "playing");
    CHECK(channelRow(*engine, 1).items[6].text == "0.5");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review A7: commands racing a playout thread: a live angle change is never undone by a grain in flight (cameras.on)")
{
    auto const dir = v2Dir("a7");
    auto engine = v2Engine(dir, 2, 200);
    v2(*engine, "POST", "/channels/1/transport", R"({"command":"live"})");
    std::atomic<bool> stop{false};
    // The playout thread renders the live channel just past the newest frame: each grain waits (lock released) for it.
    std::thread playout([&] {
        auto const delay = static_cast<std::uint64_t>(engine->config().liveDelayFrames) * 20000000ull;
        while (!stop.load())
        {
            (void)engine->render(1, at(199) + delay + 20000000ull);
        }
    });
    int flicker = 0;
    for (int i = 0; i < 40; ++i)
    {
        int const camera = 1 + i % 2;
        REQUIRE(v2(*engine, "POST", "/channels/1/angle", "{\"camera\":" + std::to_string(camera) + "}").status == 200);
        for (int k = 0; k < 5; ++k)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
            auto const has = [&](int index) {
                auto const on = entity(*engine, Engine::kSyncCameras, std::to_string(index)).get("on")->items;
                return std::any_of(on.begin(), on.end(), [](Json const& c) { return c.text == "1"; });
            };
            flicker += has(camera) && !has(3 - camera) ? 0 : 1;
        }
    }
    stop.store(true);
    playout.join();
    CHECK(flicker == 0);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review A8: positions that overflow, OUT not after IN, numbers as strings, colours, large bodies: 400/413")
{
    auto const dir = v2Dir("a8");
    auto engine = v2Engine(dir, 2, 30);
    auto const clip = makeClip(*engine, 2, 8);
    CHECK(v2(*engine, "POST", "/channels/1/position", R"({"seconds":1e300})").code() == "bad_request");
    CHECK(v2(*engine, "POST", "/channels/1/position", R"({"tai_ns":18446744073709551615})").code() == "bad_request");
    CHECK(v2(*engine, "PATCH", "/clips/" + clip, "{\"out_ns\":" + std::to_string(at(2)) + "}").code() == "bad_request");
    CHECK(v2(*engine, "POST", "/channels/1/speed", R"({"speed":"0.5"})").code() == "bad_request");
    CHECK(v2(*engine, "POST", "/channels/1/angle", R"({"camera":"2"})").code() == "bad_request");
    CHECK(v2(*engine, "POST", "/channels/1/lock", R"({"enable":"true"})").code() == "bad_request");
    CHECK(v2(*engine, "PATCH", "/clips/" + clip, R"({"colour":"red"})").code() == "bad_request");
    v2(*engine, "POST", "/channels/1/marks", R"({"which":"in"})");
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(20)) + "}");
    v2(*engine, "POST", "/channels/1/marks", R"({"which":"out"})");
    CHECK(v2(*engine, "POST", "/clips", R"({"channel":1,"colour":"#12"})").code() == "bad_request");
    auto const large = v2(*engine, "POST", "/tags", "{\"name\":\"x\",\"pad\":\"" + std::string(1100000, 'a') + "\"}");
    CHECK(large.status == 413);
    CHECK(large.code() == "too_large");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review A9: aux_for of a playlist deleted during the upload is 404 with the stored id; if_rev on a channel never there 404")
{
    auto const dir = v2Dir("a9");
    auto engine = v2Engine(dir, 2, 30);
    auto const clip = makeClip(*engine, 2, 8);
    auto const list = v2(*engine, "POST", "/playlists", "{\"name\":\"L\",\"entries\":[{\"clip_id\":\"" + clip + "\"}]}").str("id");
    std::vector<float> tone(48000 * 2, 0.25F);
    auto const wav = writeWav(tone, 2, 48000);
    Reply uploaded;
    {
        auto hold = engine->holdLibraryForTests(false);
        std::thread uploader([&] { uploaded = v2(*engine, "POST", "/uploads", std::string(wav.begin(), wav.end()), "name=bed&aux_for=" + list); });
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        REQUIRE(v2(*engine, "DELETE", "/playlists/" + list).status == 200);
        hold.reset();
        uploader.join();
    }
    CHECK(uploaded.status == 404);
    CHECK(uploaded.code() == "not_found");
    CHECK(!uploaded.str("id").empty());
    CHECK(!engine->audioItem(uploaded.str("id")).id.empty());
    CHECK(v2(*engine, "POST", "/channels/9/transport", R"({"command":"play","if_rev":1})").status == 404);
    CHECK(v2(*engine, "POST", "/operators/9/control", R"({"channels":[1],"if_rev":1})").status == 404);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review A9: DELETE /clips removes the freed files after its batch, not under the engine lock")
{
    auto const dir = v2Dir("a9-retention");
    auto engine = v2Engine(dir, 2, 30);
    Frame10 frame;
    frame.allocate(64, 32);
    frame.fill(300, 512, 512);
    auto const jpeg = encodeJpeg422(frame, 90);
    auto const id = v2(*engine, "POST", "/uploads", std::string(jpeg.begin(), jpeg.end()), "name=still").str("id");
    REQUIRE(!id.empty());
    int observed = 0;
    bool underLock = false;
    engine->setRetentionObserver([&] {
        ++observed;
        // Another thread takes the engine lock: it must not wait for this one.
        auto taken = std::async(std::launch::async, [&] { return engine->tags().size(); });
        underLock = taken.wait_for(std::chrono::seconds(1)) != std::future_status::ready;
        taken.wait();
    });
    CHECK(v2(*engine, "DELETE", "/clips/" + id).status == 200);
    CHECK(observed == 1);
    CHECK(!underLock);
    engine.reset();
    std::filesystem::remove_all(dir);
}

namespace
{
// One raw HTTP exchange with the server on `port`; Expect: 100-continue answers without the body.
std::string rawHttp(int port, std::string const& head, std::string const& body = {})
{
    int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
    timeval timeout{5, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    auto const text = head + "\r\nHost: x\r\nConnection: close\r\n\r\n" + body;
    (void)::send(fd, text.data(), text.size(), MSG_NOSIGNAL);
    std::string out;
    char buffer[4096];
    for (ssize_t n; (n = ::recv(fd, buffer, sizeof buffer, 0)) > 0;)
    {
        out.append(buffer, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return out;
}

Json bodyOf(std::string const& response)
{
    auto const at = response.find("\r\n\r\n");
    REQUIRE(at != std::string::npos);
    return parsed(response.substr(at + 4));
}
} // namespace

TEST_CASE("review A9: the HTTP server's own refusals of /api/v2 are v2 errors: busy, length_required, too_large, with epoch and rev")
{
    auto const dir = v2Dir("a9-server");
    auto engine = v2Engine(dir, 2, 30);
    HttpServer server;
    server.start(0, [&](HttpRequest const& request) { return handleApi(*engine, request); }, uploadBodyFiles(*engine));
    int const port = server.port();
    auto const check = [&](std::string const& response, int status, std::string const& code) {
        CHECK_MESSAGE(response.rfind("HTTP/1.1 " + std::to_string(status), 0) == 0, response);
        auto const body = bodyOf(response);
        REQUIRE(body.get("error") != nullptr);
        CHECK(body.get("error")->get("code")->text == code);
        CHECK(body.get("epoch")->text == engine->syncStore().epoch());
        CHECK(body.get("rev") != nullptr);
    };
    check(rawHttp(port, "POST /api/v2/uploads?name=a HTTP/1.1\r\nTransfer-Encoding: chunked", "3\r\nabc\r\n0\r\n\r\n"), 411, "length_required");
    check(rawHttp(port, "POST /api/v2/uploads?name=a HTTP/1.1\r\nContent-Length: 99999999999999\r\nExpect: 100-continue"), 413, "too_large");
    check(rawHttp(port, "POST /api/v2/tags HTTP/1.1\r\nContent-Length: 999999999999\r\nExpect: 100-continue"), 413, "too_large");
    // A second upload while one is stored: busy.
    {
        auto hold = engine->holdLibraryForTests(false);
        std::vector<float> tone(4800 * 2, 0.25F);
        auto const wav = writeWav(tone, 2, 48000);
        std::string first;
        std::thread uploader([&] {
            first = rawHttp(port, "POST /api/v2/uploads?name=a HTTP/1.1\r\nContent-Length: " + std::to_string(wav.size()), std::string(wav.begin(), wav.end()));
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(rawHttp(port, "POST /api/v2/uploads?name=b HTTP/1.1\r\nContent-Length: 4", "abcd"), 409, "busy");
        hold.reset();
        uploader.join();
        CHECK(first.rfind("HTTP/1.1 201", 0) == 0);
    }
    server.stop();
    engine.reset();
    std::filesystem::remove_all(dir);
}

// ---- Second review: regression tests ----

TEST_CASE("review D1: a backward play stops at IN, paused; pos_min_ns only while at or after IN; the row never goes below IN")
{
    auto const dir = v2Dir("d1");
    auto engine = v2Engine(dir);
    auto const clip = makeClip(*engine, 10, 30);
    REQUIRE(v2(*engine, "POST", "/channels/1/cue", "{\"clip_id\":\"" + clip + "\"}").status == 200);
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(14)) + "}");
    v2(*engine, "POST", "/channels/1/transport", R"({"command":"play"})");
    v2(*engine, "POST", "/channels/1/speed", R"({"speed":-1})");
    bool stopped = false;
    for (int i = 0; i < 40 && !stopped; ++i)
    {
        (void)engine->render(1, 9000 * kSec + static_cast<std::uint64_t>(i) * 20000000ull);
        auto const row = channelRow(*engine, 1);
        CHECK(jsonInt(row.items[1]).value_or(0) >= static_cast<std::int64_t>(at(10)));
        stopped = field(entity(*engine, Engine::kSyncChannels, "1"), "playing") == "false";
    }
    REQUIRE(stopped);
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "shot") == "paused");
    auto const row = channelRow(*engine, 1);
    CHECK(row.items[1].text == std::to_string(at(10)));
    CHECK(row.items[2].text == "0");
    CHECK(row.items[3].kind == Json::Kind::Null);
    // Behind IN (a seek there): no pos_min_ns, it plays on backwards in the buffer.
    v2(*engine, "POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(5)) + "}");
    v2(*engine, "POST", "/channels/1/transport", R"({"command":"play"})");
    (void)engine->render(1, 9100 * kSec);
    CHECK(channelRow(*engine, 1).items[3].kind == Json::Kind::Null);
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "playing") == "true");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review D2: an import of 2000 clips is one transaction (lock held well under 300 ms)")
{
    auto const dir = v2Dir("d2");
    auto engine = v2Engine(dir, 2, 30);
    std::string doc = R"({"version":2,"tags":[],"playlists":[],"clips":[)";
    for (int i = 0; i < 2000; ++i)
    {
        doc += std::string(i > 0 ? "," : "") + "{\"id\":\"clip-" + std::to_string(100 + i) + "\",\"name\":\"c" + std::to_string(i) +
               "\",\"camera\":1,\"in_ns\":" + std::to_string(at(2)) + ",\"out_ns\":" + std::to_string(at(8)) + ",\"tags\":[]}";
    }
    doc += "]}";
    auto const began = std::chrono::steady_clock::now();
    auto const imported = engine->importConfigJson(doc);
    auto const ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    REQUIRE(imported.ok);
    CHECK(engine->clips().size() == 2000);
    MESSAGE("import of 2000 clips: " << ms << " ms");
    CHECK(ms < 300);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review D3: a rolled-back transaction leaves no stale tag list (a forced SQLite error after the tag is stored)")
{
    auto const dir = v2Dir("d3");
    auto engine = v2Engine(dir, 2, 30);
    auto const clip = makeClip(*engine, 2, 8);
    auto const count = engine->tags().size();
    {
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open((dir / "state" / "index.sqlite").string().c_str(), &db) == SQLITE_OK);
        REQUIRE(sqlite3_exec(db, "CREATE TRIGGER no_clip_update BEFORE UPDATE ON clips BEGIN SELECT RAISE(ABORT,'forced'); END;", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(db);
    }
    // The new tag is stored, then the clip's write fails: everything goes back.
    CHECK_THROWS(engine->clipTagByName(clip, "Brand new"));
    CHECK(engine->tags().size() == count);
    engine->commitSync();
    CHECK(engine->syncStore().stateJson(engine->syncStore().snapshot(), sync::kAll).find("Brand new") == std::string::npos);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review D4: a locked channel has the first's bounds; play on an ended shot plays from IN; lone surrogates in an import 400")
{
    auto const dir = v2Dir("d4");
    auto engine = v2Engine(dir);
    auto const clip = makeClip(*engine, 10, 14);
    REQUIRE(v2(*engine, "PATCH", "/clips/" + clip, R"({"post_roll":false})").status == 200);
    REQUIRE(v2(*engine, "POST", "/channels/2/lock", R"({"enable":true})").status == 200);
    v2(*engine, "POST", "/channels/2/position", "{\"tai_ns\":" + std::to_string(at(10)) + "}");
    v2(*engine, "POST", "/channels/1/play", "{\"clip_id\":\"" + clip + "\"}");
    (void)engine->render(1, 8000 * kSec);
    (void)engine->render(2, 8000 * kSec);
    CHECK(channelRow(*engine, 2).items[4].text == std::to_string(at(14)));
    CHECK(channelRow(*engine, 2).items[4].text == channelRow(*engine, 1).items[4].text);
    // Played to its end (frozen at OUT): transport play plays it again from IN, it does not end again at once.
    for (int i = 0; i < 20; ++i)
    {
        (void)engine->render(1, 8001 * kSec + static_cast<std::uint64_t>(i) * 20000000ull);
    }
    REQUIRE(field(entity(*engine, Engine::kSyncChannels, "1"), "shot") == "ended");
    v2(*engine, "POST", "/channels/1/transport", R"({"command":"play"})");
    CHECK(channelRow(*engine, 1).items[1].text == std::to_string(at(10)));
    (void)engine->render(1, 8100 * kSec);
    CHECK(field(entity(*engine, Engine::kSyncChannels, "1"), "shot") == "playing");
    // An import with an escaped lone surrogate.
    CHECK(v2(*engine, "POST", "/config/import", R"({"version":2,"clips":[{"id":"clip-9","name":"\ud800"}]})").code() == "bad_request");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review D4: a command body over 1 MiB is refused from its headers (413 too_large, the body never read); an import may be larger")
{
    auto const dir = v2Dir("d4-screen");
    auto engine = v2Engine(dir, 2, 30);
    HttpServer server;
    server.start(0, [&](HttpRequest const& request) { return handleApi(*engine, request); }, uploadBodyFiles(*engine));
    auto const refused = rawHttp(server.port(), "POST /api/v2/tags HTTP/1.1\r\nContent-Length: 2000000\r\nExpect: 100-continue");
    CHECK(refused.rfind("HTTP/1.1 413", 0) == 0);
    CHECK(bodyOf(refused).get("error")->get("code")->text == "too_large");
    // An import of 2 MB is taken (and read).
    std::string doc = R"({"version":2,"settings":{},"clips":[],"pad":")" + std::string(2000000, 'x') + "\"}";
    auto const imported = rawHttp(server.port(), "POST /api/v2/config/import HTTP/1.1\r\nContent-Length: " + std::to_string(doc.size()), doc);
    CHECK(imported.rfind("HTTP/1.1 200", 0) == 0);
    server.stop();
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review B1: a production saved under 1.8.7-lm.15 (export version 1 with REPLAY_GPU_FLOWS) imports into 1.8.7-lm.16")
{
    auto const dir = v2Dir("b1");
    auto engine = v2Engine(dir, 2, 30);
    // As 1.8.7-lm.15's GET /api/v1/config/export wrote it: version 1, names as tags, tag colours by name.
    auto const saved = std::string(R"({"version":1,"secrets":false,"settings":{"REPLAY_GPU_FLOWS":"off","CH1_LABEL":"Main"},"clips":[)") +
                       R"({"id":"clip-40","name":"Goal 1","camera":1,"in_ns":)" + std::to_string(at(2)) + R"(,"out_ns":)" + std::to_string(at(8)) +
                       R"(,"speed":0.5,"motion":"","audio":"","colour":"#ff0000","tags":"Goal, Derby","end":"freeze","library":false,"group":"","time_scale":1,"post_roll":true}],)" +
                       R"("playlists":[{"id":"playlist-41","name":"Show","loop":false,"entries":[{"clip_id":"clip-40","speed":0.5,"end":"next","auto_advance":true,)" +
                       R"("transition":"cut","transition_frames":0,"audio_frames":-1,"own_audio":true,"skip":false}],"aux":{"source":"","level_db":0,"loop":true,"fade_out_frames":50,"duck_db":-12,"attack_ms":200,"release_ms":500}}],)" +
                       R"("tags":["Goal","Derby"],"tag_colours":{"derby":"#00ff00"}})";
    auto const imported = v2(*engine, "POST", "/config/import", saved);
    REQUIRE_MESSAGE(imported.status == 200, imported.text);
    CHECK(imported.body.get("restart_required")->boolean); // GPU flows are set at start
    CHECK(tagNames(*engine, engine->clip("clip-40").tags) == "Goal, Derby");
    auto const tags = engine->tags();
    CHECK(std::any_of(tags.begin(), tags.end(), [](Engine::Tag const& t) { return t.name == "Derby" && t.colour == "#00ff00"; }));
    REQUIRE(engine->playlist("playlist-41").entries.size() == 1);
    CHECK(engine->playlist("playlist-41").entries[0].id.rfind("e-", 0) == 0);
    auto const exported = engine->exportConfigJson();
    CHECK(exported.find("\"version\":2") != std::string::npos);
    CHECK(exported.find("\"REPLAY_GPU_FLOWS\":\"off\"") != std::string::npos);
    CHECK(engine->config().channelList[0].label == "Main");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review 1.8.7-lm.31: a scrub or a slow speed right after live starts from the live picture, also before the channel's next grain")
{
    // The Infomaniak test: two channels stood far back in the buffer (in a gap); each got live, then a scrub of
    // -N s about a second later, then speed 0.5 and play. Channel 2 stayed far back: its scrub started from where it
    // stood before live, as no grain of it had made the live position its position yet.
    auto const dir = v2Dir("live-scrub");
    auto engine = v2Engine(dir, 2, 600);
    auto const delay = static_cast<std::uint64_t>(engine->config().liveDelayFrames) * 20000000ull;
    auto const now = at(599) + delay; // the grain whose live picture is frame 599
    for (int channel = 1; channel <= 2; ++channel)
    {
        auto const path = "/channels/" + std::to_string(channel);
        REQUIRE(v2(*engine, "POST", path + "/position", "{\"tai_ns\":" + std::to_string(at(50)) + "}").status == 200);
        (void)engine->render(channel, now - 20000000ull);
    }
    auto const pos = [&](int channel) { return std::stoll(channelRow(*engine, channel).items[1].text); };
    CHECK(pos(1) == static_cast<std::int64_t>(at(50)));
    CHECK(pos(2) == static_cast<std::int64_t>(at(50)));
    // Channel 1: a grain goes by between live and the scrub; channel 2: none.
    REQUIRE(v2(*engine, "POST", "/channels/1/transport", R"({"command":"live"})").status == 200);
    (void)engine->render(1, now);
    REQUIRE(v2(*engine, "POST", "/channels/1/position", R"({"seconds":-2})").status == 200);
    REQUIRE(v2(*engine, "POST", "/channels/2/transport", R"({"command":"live"})").status == 200);
    REQUIRE(v2(*engine, "POST", "/channels/2/position", R"({"seconds":-2})").status == 200);
    for (int channel = 1; channel <= 2; ++channel)
    {
        auto const path = "/channels/" + std::to_string(channel);
        REQUIRE(v2(*engine, "POST", path + "/speed", R"({"speed":0.5})").status == 200);
        REQUIRE(v2(*engine, "POST", path + "/transport", R"({"command":"play"})").status == 200);
    }
    // Both 2 s behind live (frame 499), give or take the grain between the commands.
    auto const back = static_cast<std::int64_t>(at(499));
    CHECK(std::llabs(pos(1) - back) <= 20000000);
    CHECK(std::llabs(pos(2) - back) <= 20000000);
    // Speed 0.5 straight after live (no grain between): plays from the live picture, not from where it stood.
    REQUIRE(v2(*engine, "POST", "/channels/2/position", "{\"tai_ns\":" + std::to_string(at(50)) + "}").status == 200);
    REQUIRE(v2(*engine, "POST", "/channels/2/transport", R"({"command":"live"})").status == 200);
    REQUIRE(v2(*engine, "POST", "/channels/2/speed", R"({"speed":0.5})").status == 200);
    CHECK(std::llabs(pos(2) - static_cast<std::int64_t>(at(599))) <= 20000000);
    engine.reset();
    std::filesystem::remove_all(dir);
}
