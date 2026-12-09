// Instance sync (SPECIFICATION.md §14, §14.13): the store's revisions, batches and ring; entry and tag ids and their
// migration; the engine's batches (one per write, one per tick for its own) with the property "snapshot@r0 + the
// changes r0…rN == snapshot@rN"; the motion columns and out-of-turn triggers; and the hub's protocol over a socket
// (hello, sub, snapshot or changes, ticks, the pending tick, backpressure, pings, close codes).
#include <doctest/doctest.h>

#include "app/engine.hpp"
#include "config/config.hpp"
#include "library/catalog.hpp"
#include "media/jpeg.hpp"
#include "media/timebase.hpp"
#include "ops/api.hpp"
#include "sync/hub.hpp"
#include "sync/store.hpp"
#include "sync/websocket.hpp"
#include "util/json.hpp"
#include "util/logging.hpp"
#include "v2_test.hpp"
#include "version.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sqlite3.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <thread>

using namespace replay;
using namespace std::chrono_literals;

namespace
{
constexpr std::uint64_t kSec = 1'000'000'000ull;

std::filesystem::path syncDir(std::string const& name)
{
    // Per process: two test runs at once do not share a directory.
    auto const dir = std::filesystem::temp_directory_path() / ("mxl-replay-sync-" + std::to_string(::getpid()) + "-" + name);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

Json parsed(std::string const& text)
{
    Json json;
    REQUIRE_MESSAGE(parseJson(text, json), text);
    return json;
}

// JSON written back the same way every time (members in their order).
std::string canon(Json const& j)
{
    switch (j.kind)
    {
    case Json::Kind::Null:
        return "null";
    case Json::Kind::Bool:
        return j.boolean ? "true" : "false";
    case Json::Kind::Number:
        return j.text;
    case Json::Kind::String:
        return "\"" + jsonEscape(j.text) + "\"";
    case Json::Kind::Array:
    {
        std::string out = "[";
        for (std::size_t i = 0; i < j.items.size(); ++i)
        {
            out += (i > 0 ? "," : "") + canon(j.items[i]);
        }
        return out + "]";
    }
    case Json::Kind::Object:
    {
        std::string out = "{";
        for (std::size_t i = 0; i < j.members.size(); ++i)
        {
            out += (i > 0 ? ",\"" : "\"") + jsonEscape(j.members[i].first) + "\":" + canon(j.members[i].second);
        }
        return out + "}";
    }
    }
    return {};
}

// `j` without any "rev" member (an entity's, an entry's).
std::string canonNoRev(Json const& j)
{
    if (j.kind == Json::Kind::Array)
    {
        std::string out = "[";
        for (std::size_t i = 0; i < j.items.size(); ++i)
        {
            out += (i > 0 ? "," : "") + canonNoRev(j.items[i]);
        }
        return out + "]";
    }
    if (j.kind == Json::Kind::Object)
    {
        std::string out = "{";
        bool first = true;
        for (auto const& [key, value] : j.members)
        {
            if (key == "rev")
            {
                continue;
            }
            out += (first ? "\"" : ",\"") + jsonEscape(key) + "\":" + canonNoRev(value);
            first = false;
        }
        return out + "}";
    }
    return canon(j);
}

// A client's view, as the widget SDK keeps it: collections of entities, each a map of fields.
struct Model
{
    std::string epoch;
    std::uint64_t rev = 0;
    std::map<std::string, std::map<std::string, std::map<std::string, std::string>>> collections;

    static std::map<std::string, std::string> fieldsOf(Json const& entity)
    {
        std::map<std::string, std::string> out;
        for (auto const& [key, value] : entity.members)
        {
            out[key] = canon(value);
        }
        return out;
    }

    void snapshot(Json const& state, std::string const& e, std::uint64_t r)
    {
        epoch = e;
        rev = r;
        collections.clear();
        for (auto const& [name, list] : state.members)
        {
            auto& c = collections[name];
            for (auto const& entity : list.items)
            {
                c[entity.get("id")->text] = fieldsOf(entity);
            }
        }
    }

    // False when the op cannot be applied (a patch of an entity it does not have).
    bool apply(Json const& op)
    {
        auto const coll = op.get("c")->text;
        auto const id = op.get("id")->text;
        auto const kind = op.get("op")->text;
        auto& c = collections[coll];
        if (kind == "put")
        {
            c[id] = fieldsOf(*op.get("v"));
            return true;
        }
        if (kind == "del")
        {
            return c.erase(id) == 1;
        }
        auto it = c.find(id);
        if (it == c.end())
        {
            return false;
        }
        for (auto const& [key, value] : op.get("set")->members)
        {
            it->second[key] = canon(value);
        }
        it->second["rev"] = op.get("rev")->text;
        return true;
    }

    // A change message's ops; its rev must be the next.
    void change(Json const& message)
    {
        auto const r = jsonUnsigned(*message.get("rev")).value_or(0);
        REQUIRE(r == rev + 1);
        for (auto const& op : message.get("ops")->items)
        {
            REQUIRE(apply(op));
        }
        rev = r;
    }

    [[nodiscard]] std::string text() const
    {
        std::string out;
        for (auto const& [name, entities] : collections)
        {
            out += name + ":\n";
            for (auto const& [id, fields] : entities)
            {
                out += "  " + id + " {";
                for (auto const& [key, value] : fields)
                {
                    out += key + "=" + value + " ";
                }
                out += "}\n";
            }
        }
        return out;
    }
};

Model modelOf(sync::Store const& store)
{
    auto const snapshot = store.snapshot();
    Model model;
    model.snapshot(parsed(store.stateJson(snapshot, sync::kAll)), snapshot.epoch, snapshot.rev);
    // Empty collections are there too.
    for (auto const& name : store.collections())
    {
        model.collections[name];
    }
    return model;
}

// Applies every batch after the model's rev (they must be in the ring), checking they are dense.
void follow(Model& model, sync::Store const& store)
{
    auto const batches = store.batchesAfter(model.rev);
    REQUIRE_MESSAGE(batches.has_value(), "the ring lost batches after " << model.rev);
    for (auto const& batch : *batches)
    {
        model.change(parsed(batch->change));
    }
}

sync::Entity plain(std::string id, std::vector<std::pair<std::string, std::string>> fields, bool numeric = false)
{
    sync::Entity e{std::move(id), numeric, {}};
    for (auto& [name, json] : fields)
    {
        e.fields.push_back({name, json, false, {}});
    }
    return e;
}
} // namespace

TEST_CASE("sync store: dense revs, put, patch of the fields that changed, del, and each item's own rev")
{
    sync::Store store({"things", "lists"});
    store.reset({{0, {plain("a", {{"n", "1"}, {"s", "\"x\""}}), plain("1", {{"n", "2"}, {"s", "\"y\""}}, true)}}}, "e0");
    CHECK(store.rev() == 1);
    CHECK(store.epoch() == "e0");
    CHECK(store.entity(0, "a") == "{\"id\":\"a\",\"rev\":1,\"n\":1,\"s\":\"x\"}");
    CHECK(store.entity(0, "1") == "{\"id\":1,\"rev\":1,\"n\":2,\"s\":\"y\"}");
    // Nothing changed: no batch, no rev.
    CHECK(store.commit({{0, {plain("a", {{"n", "1"}, {"s", "\"x\""}}), plain("1", {{"n", "2"}, {"s", "\"y\""}}, true)}}}) == nullptr);
    CHECK(store.rev() == 1);
    // One field of one entity: a patch of that field only; a new entity: a put; a gone one: a del. One batch, rev 2.
    auto const batch = store.commit({{0, {plain("a", {{"n", "5"}, {"s", "\"x\""}}), plain("b", {{"n", "0"}, {"s", "\"\""}})}}});
    REQUIRE(batch != nullptr);
    CHECK(batch->rev == 2);
    REQUIRE(batch->ops.size() == 3);
    CHECK(std::string(batch->json(0)) == "{\"c\":\"things\",\"id\":\"a\",\"op\":\"patch\",\"rev\":2,\"set\":{\"n\":5}}");
    CHECK(std::string(batch->json(1)) == "{\"c\":\"things\",\"id\":\"b\",\"op\":\"put\",\"rev\":2,\"v\":{\"id\":\"b\",\"rev\":2,\"n\":0,\"s\":\"\"}}");
    CHECK(std::string(batch->json(2)) == "{\"c\":\"things\",\"id\":1,\"op\":\"del\",\"rev\":2}");
    CHECK(batch->change == "{\"t\":\"change\",\"rev\":2,\"ops\":[" + std::string(batch->json(0)) + "," + std::string(batch->json(1)) + "," + std::string(batch->json(2)) + "]}");
    CHECK(store.entity(0, "a") == "{\"id\":\"a\",\"rev\":2,\"n\":5,\"s\":\"x\"}");
    // Keyed lists: each item keeps the rev of its own last change; the list goes whole.
    auto const listed = [](std::vector<std::pair<std::string, std::string>> items) {
        sync::Entity e{"p", false, {{"name", "\"p\"", false, {}}, {"entries", "", true, {}}}};
        for (auto& [id, body] : items)
        {
            e.fields[1].items.push_back({id, body});
        }
        return e;
    };
    store.commit({{1, {listed({{"e-1", "\"x\":1"}, {"e-2", "\"x\":2"}})}}});
    CHECK(store.rev() == 3);
    store.commit({{1, {listed({{"e-1", "\"x\":1"}, {"e-2", "\"x\":9"}})}}});
    CHECK(store.entity(1, "p") == "{\"id\":\"p\",\"rev\":4,\"name\":\"p\",\"entries\":[{\"id\":\"e-1\",\"rev\":3,\"x\":1},{\"id\":\"e-2\",\"rev\":4,\"x\":9}]}");
    // A move keeps both revs; a new entry gets the batch's.
    auto const moved = store.commit({{1, {listed({{"e-2", "\"x\":9"}, {"e-3", ""}, {"e-1", "\"x\":1"}})}}});
    REQUIRE(moved != nullptr);
    CHECK(std::string(moved->json(0)) ==
          "{\"c\":\"lists\",\"id\":\"p\",\"op\":\"patch\",\"rev\":5,\"set\":{\"entries\":[{\"id\":\"e-2\",\"rev\":4,\"x\":9},{\"id\":\"e-3\",\"rev\":5},{\"id\":\"e-1\",\"rev\":3,\"x\":1}]}}");
    // The snapshot keeps the order entities were made in; a reset starts a new epoch at rev 1.
    CHECK(store.stateJson(store.snapshot(), sync::kAll).find("\"things\":[{\"id\":\"a\"") != std::string::npos);
    auto const generation = store.generation();
    store.reset({});
    CHECK(store.rev() == 1);
    CHECK(store.epoch() != "e0");
    CHECK(store.epoch().size() == 32);
    CHECK(store.generation() == generation + 1);
    CHECK(store.ringSize() == 0);
}

TEST_CASE("sync store: the ring keeps 10 s, 4096 batches and 8 MiB, and answers a since it covers")
{
    sync::Limits const defaults;
    CHECK(defaults.ringAge == 10000ms);
    CHECK(defaults.ringBatches == 4096);
    CHECK(defaults.ringBytes == 8u << 20);
    auto const t0 = std::chrono::steady_clock::now();
    auto const commitN = [](sync::Store& store, int n, std::chrono::steady_clock::time_point at, std::size_t size = 1) {
        for (int i = 0; i < n; ++i)
        {
            store.commit({{0, {plain("x", {{"v", "\"" + std::to_string(store.rev()) + std::string(size, 'z') + "\""}})}}}, at);
        }
    };
    // Batches: the oldest leave first.
    {
        sync::Store store({"c"}, sync::Limits{10000ms, 4096, 8u << 20});
        store.reset({});
        commitN(store, 4100, t0);
        CHECK(store.ringSize() == 4096);
        CHECK(store.rev() == 4101);
        CHECK(store.ringOldest() == 4101 - 4095);
        CHECK(store.batchesAfter(4101 - 4096).has_value());
        CHECK(store.batchesAfter(4101 - 4096)->size() == 4096);
        CHECK_FALSE(store.batchesAfter(4101 - 4097).has_value());
        CHECK(store.batchesAfter(4101)->empty());       // the newest rev: always
        CHECK_FALSE(store.batchesAfter(4102).has_value()); // newer than the store's
        CHECK_FALSE(store.batchesAfter(0).has_value());
    }
    // Bytes: 8 MiB of encoded ops.
    {
        sync::Store store({"c"});
        store.reset({});
        commitN(store, 20, t0, 1u << 20);
        CHECK(store.ringBytes() <= 8u << 20);
        CHECK(store.ringSize() < 20);
        CHECK(store.ringSize() >= 7);
    }
    // Age: 10 s.
    {
        sync::Store store({"c"});
        store.reset({});
        commitN(store, 3, t0);
        commitN(store, 2, t0 + 9s);
        CHECK(store.ringSize() == 5);
        store.expire(t0 + 10s + 1ms);
        CHECK(store.ringSize() == 2);
        CHECK(store.batchesAfter(4).has_value());
        CHECK_FALSE(store.batchesAfter(3).has_value());
        store.expire(t0 + 20s);
        CHECK(store.ringSize() == 0);
        CHECK(store.batchesAfter(store.rev())->empty());
        CHECK_FALSE(store.batchesAfter(store.rev() - 1).has_value());
    }
}

TEST_CASE("sync store: for random commits, snapshot@r0 + the changes r0…rN == snapshot@rN")
{
    std::mt19937 random(20261208);
    for (int round = 0; round < 20; ++round)
    {
        sync::Store store({"a", "b", "c"});
        // The truth: per collection, entity id → (fields, items).
        struct Thing
        {
            int n = 0;
            std::string s;
            std::vector<std::pair<std::string, int>> items;
            bool extra = false; // one field more: a change of shape is a put
        };
        std::vector<std::string> deleted;
        std::vector<std::map<std::string, Thing>> truth(3);
        std::vector<std::vector<std::string>> order(3);
        int serial = 0;
        auto const states = [&](std::vector<int> const& which) {
            std::vector<sync::CollectionState> out;
            for (int c : which)
            {
                sync::CollectionState state{c, {}};
                for (auto const& id : order[static_cast<std::size_t>(c)])
                {
                    auto const& t = truth[static_cast<std::size_t>(c)].at(id);
                    // Collection "b" has numeric ids (as channels).
                    sync::Entity e{id, c == 1, {{"n", std::to_string(t.n), false, {}}, {"s", "\"" + t.s + "\"", false, {}}, {"items", "", true, {}}}};
                    for (auto const& [itemId, value] : t.items)
                    {
                        e.fields[2].items.push_back({itemId, "\"v\":" + std::to_string(value)});
                    }
                    if (t.extra)
                    {
                        e.fields.push_back({"x", "true", false, {}});
                    }
                    state.entities.push_back(std::move(e));
                }
                out.push_back(std::move(state));
            }
            return out;
        };
        for (int i = 0; i < 5; ++i)
        {
            auto const id = "x" + std::to_string(serial++);
            truth[0][id] = Thing{i, "s", {{"i" + std::to_string(serial++), 1}}};
            order[0].push_back(id);
        }
        store.reset(states({0, 1, 2}));
        auto model = modelOf(store);
        std::vector<int> touched;
        for (int step = 0; step < 400; ++step)
        {
            auto const c = static_cast<int>(random() % 3);
            auto& coll = truth[static_cast<std::size_t>(c)];
            auto& ids = order[static_cast<std::size_t>(c)];
            switch (random() % 7)
            {
            case 0:
            {
                // A new id, or one deleted before (in any collection: the same id comes back).
                auto id = c == 1 ? std::to_string(serial++) : "x" + std::to_string(serial++);
                if (!deleted.empty() && random() % 2 == 0)
                {
                    id = deleted[random() % deleted.size()];
                    if (coll.count(id) != 0 || (c == 1) != (id.find_first_not_of("0123456789") == std::string::npos))
                    {
                        break;
                    }
                }
                coll[id] = Thing{static_cast<int>(random() % 5), "new", {}, random() % 2 == 0};
                ids.push_back(id);
                break;
            }
            case 1:
                if (!ids.empty())
                {
                    auto const k = random() % ids.size();
                    deleted.push_back(ids[k]);
                    coll.erase(ids[k]);
                    ids.erase(ids.begin() + static_cast<long>(k));
                }
                break;
            case 2:
                if (!ids.empty())
                {
                    coll[ids[random() % ids.size()]].n = static_cast<int>(random() % 5); // often the same: no op
                }
                break;
            case 3:
                if (!ids.empty())
                {
                    coll[ids[random() % ids.size()]].items.emplace_back("i" + std::to_string(serial++), static_cast<int>(random() % 3));
                }
                break;
            case 4:
                if (!ids.empty())
                {
                    auto& items = coll[ids[random() % ids.size()]].items;
                    if (!items.empty())
                    {
                        items[random() % items.size()].second = static_cast<int>(random() % 3);
                    }
                }
                break;
            case 5:
                if (!ids.empty())
                {
                    auto& items = coll[ids[random() % ids.size()]].items;
                    std::shuffle(items.begin(), items.end(), random);
                    if (!items.empty() && random() % 2 == 0)
                    {
                        items.pop_back();
                    }
                }
                break;
            default:
                if (!ids.empty())
                {
                    auto& t = coll[ids[random() % ids.size()]];
                    t.s = std::to_string(random() % 4);
                    if (random() % 3 == 0)
                    {
                        t.extra = !t.extra;
                    }
                }
                break;
            }
            touched.push_back(c);
            // Several changes in one batch now and then.
            if (random() % 3 != 0)
            {
                std::sort(touched.begin(), touched.end());
                touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
                auto const before = store.rev();
                auto const batch = store.commit(states(touched));
                CHECK((batch == nullptr ? before : before + 1) == store.rev());
                touched.clear();
                if (random() % 4 == 0)
                {
                    follow(model, store);
                }
            }
        }
        store.commit(states({0, 1, 2}));
        follow(model, store);
        auto const final = modelOf(store);
        CHECK(model.rev == final.rev);
        CHECK_MESSAGE(model.text() == final.text(), "round " << round);
    }
}

TEST_CASE("catalog: stored entries get ids at the first start, playlist by playlist; an id is never used again")
{
    auto const dir = syncDir("entry-ids");
    auto const path = (dir / "index.sqlite").string();
    {
        // A catalog of 1.8.7-lm.14: entries without ids. playlist-9 made before playlist-2.
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
        REQUIRE(sqlite3_exec(db,
                    "CREATE TABLE playlists (id TEXT PRIMARY KEY, name TEXT);"
                    "CREATE TABLE playlist_entries (playlist TEXT, position INTEGER, clip_id TEXT, speed REAL, end_action TEXT, auto_advance INTEGER);"
                    "INSERT INTO playlists VALUES ('playlist-9','b'),('playlist-2','a');"
                    "INSERT INTO playlist_entries VALUES ('playlist-2',1,'clip-2',1,'next',1),('playlist-9',0,'clip-1',1,'next',1),"
                    "('playlist-2',0,'clip-1',0.5,'next',1),('playlist-9',1,'clip-3',1,'freeze',0);",
                    nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(db);
    }
    {
        Catalog catalog;
        catalog.open(path);
        auto const lists = catalog.playlists(true);
        REQUIRE(lists.size() == 2);
        CHECK(lists[0].id == "playlist-9");
        REQUIRE(lists[0].entries.size() == 2);
        CHECK(lists[0].entries[0].id == "e-1");
        CHECK(lists[0].entries[1].id == "e-2");
        CHECK(lists[1].entries[0].id == "e-3");
        CHECK(lists[1].entries[0].clipId == "clip-1");
        CHECK(lists[1].entries[1].id == "e-4");
        // A new entry: a new id; a deleted one's id is not taken again.
        auto list = lists[1];
        list.entries.pop_back();
        catalog.upsertPlaylist(list);
        list.entries.push_back(PlaylistEntry{"clip-5"});
        catalog.upsertPlaylist(list);
        CHECK(catalog.playlists(true)[1].entries[1].id == "e-5");
        auto const version = catalog.version(Catalog::Part::Playlists);
        catalog.deletePlaylist("playlist-9");
        CHECK(catalog.version(Catalog::Part::Playlists) == version + 1);
    }
    {
        // Again: nothing changes, the counter goes on.
        Catalog catalog;
        catalog.open(path);
        CHECK(catalog.playlists(true)[0].entries[0].id == "e-3");
        CHECK(catalog.nextEntryId() == "e-6");
        CHECK(catalog.nextTagId(10) == "tag-10");
        CHECK(catalog.nextTagId() == "tag-11");
    }
    std::filesystem::remove_all(dir);
}

namespace
{
std::unique_ptr<Engine> syncEngine(std::filesystem::path const& dir, int frames = 12, int channels = 1, int inputs = 1)
{
    auto const loaded = loadConfig({{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", std::to_string(inputs)}, {"REPLAY_CHANNELS", std::to_string(channels)}, {"REPLAY_BUFFER_HOURS", "0.01"},
                                       {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()},
                                       {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}},
        {});
    auto engine = std::make_unique<Engine>(loaded.config, loaded.flat);
    engine->openBuffer();
    for (int camera = 1; camera <= inputs; ++camera)
    {
        for (int i = 0; i < frames; ++i)
        {
            Frame10 frame;
            frame.allocate(64, 32);
            frame.fill(static_cast<std::uint16_t>(100 + i * 20), static_cast<std::uint16_t>(400 + camera * 50), 512);
            engine->ingestVideo(camera, 1, 1000 * kSec + static_cast<std::uint64_t>(i) * 20000000ull, std::move(frame));
        }
    }
    return engine;
}

std::uint64_t at(int frame)
{
    return 1000 * kSec + static_cast<std::uint64_t>(frame) * 20000000ull;
}

HttpResponse api(Engine& engine, std::string method, std::string path, std::string body = {}, std::string query = {})
{
    HttpRequest request;
    request.method = std::move(method);
    request.path = std::move(path);
    request.body = std::move(body);
    request.query = std::move(query);
    return handleApi(engine, request);
}

std::string makeClip(Engine& engine, int from, int to, std::string const& name, std::string const& tags = {}, bool postRoll = true)
{
    engine.setPosition(1, at(from));
    engine.markIn(1);
    engine.setPosition(1, at(to));
    engine.markOut(1);
    std::string error;
    auto const id = engine.createClip(1, name, false, true, error, {}, tags, {}, postRoll);
    REQUIRE_MESSAGE(!id.empty(), error);
    return id;
}
} // namespace

TEST_CASE("engine: tags get ids at the first start; a clip's names become ids; colours go to their tags")
{
    auto const dir = syncDir("tag-migration");
    std::filesystem::create_directories(dir / "state");
    {
        // The state of 1.8.7-lm.14: the list as names, colours by lower-case name, clips with comma lists of names.
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open((dir / "state" / "index.sqlite").string().c_str(), &db) == SQLITE_OK);
        REQUIRE(sqlite3_exec(db,
                    "CREATE TABLE clips (id TEXT PRIMARY KEY, name TEXT, camera INTEGER, in_ns INTEGER, out_ns INTEGER, speed REAL,"
                    "motion TEXT, audio TEXT, colour TEXT, tags TEXT, end_action TEXT, group_id TEXT, library INTEGER);"
                    "CREATE TABLE state (key TEXT PRIMARY KEY, value TEXT);"
                    "INSERT INTO state VALUES ('tag_list','[\"Goal\",\"Save\"]'),('tag_colours','{\"goal\":\"#ff0000\",\"foo\":\"#00ff00\"}');"
                    "INSERT INTO clips VALUES ('clip-2','b',1,0,0,1,'','','#fff','save, Foo, goal, GOAL','freeze','',0);"
                    "INSERT INTO clips VALUES ('clip-1','a',1,0,0,1,'','','#fff','bar','freeze','',0);"
                    "PRAGMA user_version=1;",
                    nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(db);
    }
    auto engine = syncEngine(dir, 0);
    auto const tags = engine->tags();
    REQUIRE(tags.size() == 4);
    CHECK(tags[0].id == "tag-1");
    CHECK(tags[0].name == "Goal");
    CHECK(tags[0].colour == "#ff0000");
    CHECK(tags[1].id == "tag-2");
    CHECK(tags[1].name == "Save");
    // Not on the list: in the order the clips are stored (clip-2 first), as the clip had them.
    CHECK(tags[2].id == "tag-3");
    CHECK(tags[2].name == "Foo");
    CHECK(tags[2].colour == "#00ff00");
    CHECK(tags[3].name == "bar");
    CHECK(engine->clip("clip-2").tags == "tag-2,tag-3,tag-1");
    CHECK(engine->clip("clip-1").tags == "tag-4");
    CHECK(test::tagNames(*engine, "tag-2,tag-3,tag-1") == "Save, Foo, Goal");
    // In the sync state: ids, pos, clip tags as ids.
    auto const state = parsed(engine->syncStateJson(sync::Mask{1} << Engine::kSyncTags | sync::Mask{1} << Engine::kSyncClips, {}));
    auto const& synced = state.get("state")->get("tags")->items;
    REQUIRE(synced.size() == 4);
    CHECK(canon(synced[2]) == "{\"id\":\"tag-3\",\"rev\":1,\"name\":\"Foo\",\"colour\":\"#00ff00\",\"pos\":2}");
    CHECK(canon(*state.get("state")->get("clips")->items[0].get("tags")) == "[\"tag-2\",\"tag-3\",\"tag-1\"]");
    // A new tag never takes an id that was used.
    CHECK(engine->createTag("New", "").ok());
    CHECK(engine->tags().back().id == "tag-5");
    CHECK(engine->patchTag("tag-5", std::string("Goal"), std::nullopt).ok()); // into another's name: one tag
    CHECK(engine->tags().size() == 4);
    CHECK(engine->createTag("Newer", "").ok());
    CHECK(engine->tags().back().id == "tag-6");
    // A second start: nothing migrates again.
    engine.reset();
    engine = syncEngine(dir, 0);
    CHECK(engine->tags().size() == 5);
    CHECK(engine->clip("clip-2").tags == "tag-2,tag-3,tag-1");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("engine: a write is one batch; one that changes nothing makes none; the batch carries every collection it changed")
{
    auto const dir = syncDir("one-batch");
    auto engine = syncEngine(dir);
    auto& store = engine->syncStore();
    CHECK(store.rev() == 1);
    auto const first = engine->commitSync();
    CHECK(first.rev == 1); // the state as loaded
    CHECK(first.epoch == store.epoch());
    engine->setPosition(1, at(2));
    engine->markIn(1);
    engine->setPosition(1, at(8));
    engine->markOut(1);
    auto const marked = engine->commitSync();
    CHECK(marked.rev == 2); // four engine calls, one commit: one batch
    // A command: one batch with what it changed (the new clip, and the channel letting go of its marks).
    auto const created = api(*engine, "POST", "/api/v2/clips", R"({"channel":1,"name":"c","tag_ids":["tag-1"]})");
    REQUIRE(created.status == 201);
    CHECK(store.rev() == 3);
    auto const batch = store.batch(3);
    REQUIRE(batch != nullptr);
    std::set<int> collections;
    for (auto const& op : batch->ops)
    {
        collections.insert(op.collection);
    }
    CHECK(collections.count(Engine::kSyncClips) == 1);
    CHECK(collections.count(Engine::kSyncChannels) == 1);
    // A tag made for a clip: the tag and the clip in one batch.
    auto const tagged = api(*engine, "POST", "/api/v2/clips/" + test::member(created) + "/tags", R"({"name":"Brand new"})");
    REQUIRE(tagged.status == 200);
    collections.clear();
    for (auto const& op : store.batch(store.rev())->ops)
    {
        collections.insert(op.collection);
    }
    CHECK(collections == std::set<int>{Engine::kSyncClips, Engine::kSyncTags});
    // Nothing changes: no batch, the newest rev.
    CHECK(api(*engine, "POST", "/api/v2/channels/1/mode", R"({"motion":"repeat"})").status == 200);
    auto const rev = store.rev();
    CHECK(api(*engine, "POST", "/api/v2/channels/1/mode", R"({"motion":"repeat"})").status == 200);
    CHECK(store.rev() == rev);
    CHECK(engine->commitSync().rev == rev);
    // syncWrite: the write's answer rev covers what it changed, under the lock.
    auto const [mark, written] = engine->syncWrite([&] { return engine->addMarkAt(at(3), 1, "m"); });
    CHECK(written.rev == rev + 1);
    CHECK(store.entity(Engine::kSyncMarks, mark.id).find("\"rev\":" + std::to_string(rev + 1)) != std::string::npos);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("engine: for random operations, snapshot@r0 + the changes r0…rN == snapshot@rN, and no change goes past a batch")
{
    auto const dir = syncDir("engine-property");
    auto engine = syncEngine(dir, 12, 2, 2);
    auto& store = engine->syncStore();
    auto model = modelOf(store);
    std::mt19937 random(814);
    std::vector<std::string> names{"Goal", "save", "Foul", "Card", "Corner", "x", "Home"};
    auto const pick = [&](auto const& list) { return list[random() % list.size()]; };
    auto const tagNames = [&] {
        std::string out;
        for (int i = 0, n = static_cast<int>(random() % 3); i < n; ++i)
        {
            out += (out.empty() ? "" : ", ") + pick(names);
        }
        return out;
    };
    int serial = 0;
    std::uint64_t outputNs = 2000 * kSec;
    int v2Done = 0;
    std::uint64_t earlierEpochs = 0; // the revs of the epochs before an import
    // Collections have no order: compared by id.
    auto const byId = [](Json const& state) {
        std::map<std::string, std::string> out;
        for (auto const& [name, list] : state.members)
        {
            for (auto const& entity : list.items)
            {
                out[name + "/" + entity.get("id")->text] = canonNoRev(entity);
            }
        }
        return out;
    };
    // After a v2 command (no playout in between): the committed state is the engine's (its answer's rev covers every
    // field it set), the answer's rev is the newest, and every channel's entry and next_entry are entries of its playlist.
    auto const covered = [&](std::string const& what, HttpResponse const& response) {
        Json answer;
        REQUIRE(parseJson(response.body, answer));
        CHECK_MESSAGE(jsonUnsigned(*answer.get("rev")).value_or(0) == store.rev(), what);
        auto const fresh = parsed(engine->syncFreshStateJson());
        CHECK_MESSAGE(byId(parsed(store.stateJson(store.snapshot(), sync::kAll))) == byId(fresh), what);
        std::map<std::string, std::set<std::string>> entriesOf;
        for (auto const& list : fresh.get("playlists")->items)
        {
            for (auto const& entry : list.get("entries")->items)
            {
                entriesOf[list.get("id")->text].insert(entry.get("id")->text);
            }
        }
        for (auto const& channel : fresh.get("channels")->items)
        {
            auto const& list = channel.get("playlist")->text;
            for (char const* key : {"entry", "next_entry"})
            {
                auto const& id = channel.get(key)->text;
                CHECK_MESSAGE((id.empty() || entriesOf[list].count(id) == 1), std::string(what + " " + key + " " + id));
            }
        }
    };
    for (int step = 0; step < 400; ++step)
    {
        auto const clips = engine->clips();
        auto const lists = engine->playlists();
        std::string error;
        // The v2 commands (SPECIFICATION.md §14.8) too: through the API, each one batch with its consequences (§14.9).
        auto const v2 = [&](std::string const& method, std::string const& path, std::string const& body = {}) {
            auto const response = api(*engine, method, "/api/v2" + path, body);
            CHECK_MESSAGE(response.status < 500, std::string(path + " " + response.body));
            v2Done += response.status < 300 ? 1 : 0;
            if (response.contentType == "application/json")
            {
                covered(method + " " + path, response);
            }
            return response;
        };
        auto const jsonId = [](HttpResponse const& response) {
            Json body;
            if (!parseJson(response.body, body) || body.get("id") == nullptr)
            {
                return std::string{};
            }
            return body.get("id")->text;
        };
        auto const anyEntry = [&](Catalog::Playlist const& list) { return list.entries.empty() ? std::string("e-0") : pick(list.entries).id; };
        auto const channel = "/channels/" + std::to_string(1 + random() % 2);
        switch (random() % 28)
        {
        case 0:
        case 1:
        {
            int const from = static_cast<int>(random() % 5);
            makeClip(*engine, from, from + 2 + static_cast<int>(random() % 5), "c" + std::to_string(serial++), engine->tagIdsFor(tagNames()));
            break;
        }
        case 2:
            if (!clips.empty())
            {
                auto clip = pick(clips);
                clip.name = "r" + std::to_string(serial++);
                clip.speed = random() % 2 == 0 ? 0.5 : 1.0;
                clip.tags = engine->tagIdsFor(tagNames());
                engine->updateClip(clip, true);
            }
            break;
        case 3:
            if (!clips.empty() && random() % 2 == 0)
            {
                engine->deleteClip(pick(clips).id);
            }
            break;
        case 4:
            if (!clips.empty())
            {
                std::vector<PlaylistEntry> entries;
                for (int i = 0, n = 1 + static_cast<int>(random() % 4); i < n; ++i)
                {
                    entries.push_back(PlaylistEntry{pick(clips).id});
                }
                engine->createPlaylist("p" + std::to_string(serial++), entries, random() % 2 == 0);
            }
            break;
        case 5:
            if (!lists.empty())
            {
                // Edit one entry, move, remove or add: ids kept (as an entry command will).
                auto list = pick(lists);
                switch (random() % 4)
                {
                case 0:
                    if (!list.entries.empty())
                    {
                        list.entries[random() % list.entries.size()].speed = (1 + random() % 4) * 0.25;
                    }
                    break;
                case 1:
                    std::shuffle(list.entries.begin(), list.entries.end(), random);
                    break;
                case 2:
                    if (!list.entries.empty())
                    {
                        list.entries.erase(list.entries.begin() + static_cast<long>(random() % list.entries.size()));
                    }
                    break;
                default:
                    if (!clips.empty())
                    {
                        list.entries.push_back(PlaylistEntry{pick(clips).id});
                    }
                    break;
                }
                engine->updatePlaylist(list);
            }
            break;
        case 6:
            if (!lists.empty() && random() % 3 == 0)
            {
                engine->deletePlaylist(pick(lists).id);
            }
            break;
        case 7:
        {
            // The tag list through the engine's commands (by id).
            auto const tags = engine->tags();
            switch (random() % 4)
            {
            case 0:
                (void)engine->createTag(pick(names) + std::to_string(random() % 3), "");
                break;
            case 1:
                if (!tags.empty())
                {
                    (void)engine->patchTag(pick(tags).id, pick(names), std::nullopt);
                }
                break;
            case 2:
                if (!tags.empty())
                {
                    (void)engine->patchTag(pick(tags).id, std::nullopt, std::string(random() % 2 == 0 ? "#123456" : ""));
                }
                break;
            default:
            {
                std::vector<std::string> ids;
                for (auto const& tag : tags)
                {
                    ids.push_back(tag.id);
                }
                std::shuffle(ids.begin(), ids.end(), random);
                (void)engine->orderTags(ids);
                break;
            }
            }
            break;
        }
        case 8:
        {
            auto const marks = engine->marks();
            if (marks.empty() || random() % 2 == 0)
            {
                engine->addMarkAt(at(static_cast<int>(random() % 12)), 1, "m" + std::to_string(serial++));
            }
            else if (random() % 2 == 0)
            {
                engine->renameMark(pick(marks).id, "n" + std::to_string(serial++));
            }
            else
            {
                engine->deleteMark(pick(marks).id);
            }
            break;
        }
        case 9:
            engine->play(1);
            break;
        case 10:
            engine->pause(1);
            break;
        case 11:
            switch (random() % 4)
            {
            case 0:
                engine->live(1);
                break;
            case 1:
                engine->scrubFrames(1, static_cast<int>(random() % 5) - 2);
                break;
            case 2:
                engine->setSpeed(1, random() % 2 == 0 ? 0.5 : 1.0);
                break;
            default:
                engine->uncue(1);
                break;
            }
            break;
        case 12:
            if (!lists.empty())
            {
                engine->playPlaylist(1, pick(lists).id, random() % 2 == 0);
            }
            break;
        case 13:
            if (!clips.empty())
            {
                (void)engine->cueShot(1, pick(clips).id, {}, {}, random() % 2 == 0);
            }
            break;
        case 14:
            if (!lists.empty())
            {
                engine->nextEntry(1, error);
            }
            break;
        case 16:
            // cue or play: a clip, or a playlist at an entry.
            if (!lists.empty() && random() % 2 == 0)
            {
                auto const list = pick(lists);
                v2("POST", std::string("/channels/1/") + (random() % 3 == 0 ? "play" : "cue"),
                    "{\"playlist_id\":\"" + list.id + "\"" + (random() % 2 == 0 ? ",\"entry_id\":\"" + anyEntry(list) + "\"" : std::string{}) + "}");
            }
            else if (!clips.empty())
            {
                v2("POST", std::string("/channels/1/") + (random() % 3 == 0 ? "play" : "cue"), "{\"clip_id\":\"" + pick(clips).id + "\"}");
            }
            break;
        case 17:
        {
            // IN or OUT with edit_clip: a trim or a new clip, at a scrubbed position.
            v2("POST", "/channels/1/position", "{\"tai_ns\":" + std::to_string(at(static_cast<int>(random() % 12))) + "}");
            static char const* const which[] = {"in", "out", "clear-in", "goto-in", "goto-out"};
            v2("POST", "/channels/1/marks", std::string("{\"which\":\"") + which[random() % 5] + "\",\"edit_clip\":" + (random() % 2 == 0 ? "true" : "false") +
                                                ",\"force\":true}");
            break;
        }
        case 18:
            // Entry commands, one entry at a time.
            if (!lists.empty() && !clips.empty())
            {
                auto const list = pick(lists);
                auto const path = "/playlists/" + list.id + "/entries";
                switch (random() % 4)
                {
                case 0:
                    v2("POST", path, "{\"clip_id\":\"" + pick(clips).id + "\"" + (random() % 2 == 0 ? ",\"after\":null" : std::string{}) + "}");
                    break;
                case 1:
                    v2("PATCH", path + "/" + anyEntry(list), random() % 2 == 0 ? "{\"speed\":0.5,\"skip\":false}" : "{\"clip_id\":\"" + pick(clips).id + "\"}");
                    break;
                case 2:
                    v2("POST", path + "/" + anyEntry(list) + "/move", random() % 2 == 0 ? "{\"after\":null}" : "{\"after\":\"" + anyEntry(list) + "\"}");
                    break;
                default:
                    v2("DELETE", path + "/" + anyEntry(list));
                    break;
                }
            }
            break;
        case 19:
        {
            // Tags by id: make, rename (merge), colour, delete, order; a clip's tags.
            auto const tags = engine->tags();
            switch (random() % 5)
            {
            case 0:
                v2("POST", "/tags", "{\"name\":\"" + pick(names) + std::to_string(random() % 4) + "\"}");
                break;
            case 1:
                if (!tags.empty())
                {
                    v2("PATCH", "/tags/" + pick(tags).id, "{\"name\":\"" + pick(names) + "\",\"colour\":\"#abcdef\"}");
                }
                break;
            case 2:
                if (!tags.empty() && random() % 2 == 0)
                {
                    v2("DELETE", "/tags/" + pick(tags).id);
                }
                break;
            case 3:
            {
                std::string ids;
                auto order = tags;
                std::shuffle(order.begin(), order.end(), random);
                for (auto const& tag : order)
                {
                    ids += (ids.empty() ? "\"" : ",\"") + tag.id + "\"";
                }
                v2("PUT", "/tags/order", "{\"ids\":[" + ids + "]}");
                break;
            }
            default:
                if (!clips.empty() && !tags.empty())
                {
                    auto const clip = pick(clips).id;
                    if (random() % 2 == 0)
                    {
                        v2("POST", "/clips/" + clip + "/tags", "{\"name\":\"" + pick(names) + "\"}");
                    }
                    else
                    {
                        v2(random() % 2 == 0 ? "PUT" : "DELETE", "/clips/" + clip + "/tags/" + pick(tags).id);
                    }
                }
                break;
            }
            break;
        }
        case 20:
            // The fader with play, save-speed, goto-mark.
            switch (random() % 3)
            {
            case 0:
                v2("POST", "/channels/1/speed", random() % 2 == 0 ? "{\"speed\":0.5,\"play\":true}" : "{\"speed\":0.25}");
                break;
            case 1:
                v2("POST", "/channels/1/save-speed");
                break;
            default:
            {
                auto const marks = engine->marks();
                if (!marks.empty())
                {
                    v2("POST", "/channels/1/goto-mark", "{\"mark_id\":\"" + pick(marks).id + "\"}");
                }
                break;
            }
            }
            break;
        case 21:
        {
            // Copy for the channel's entry (409 when it is not on one).
            auto const list = lists.empty() ? Catalog::Playlist{} : pick(lists);
            if (!list.id.empty())
            {
                v2("POST", "/playlists/" + list.id + "/entries/" + anyEntry(list) + "/copy", "{\"channel\":1,\"force\":true}");
            }
            break;
        }
        case 22:
            // A clip edit (cued shots follow), or a clip from IN and OUT.
            if (!clips.empty() && random() % 2 == 0)
            {
                auto const clip = pick(clips);
                v2("PATCH", "/clips/" + clip.id, "{\"in_ns\":" + std::to_string(at(static_cast<int>(random() % 3))) + ",\"speed\":" + (random() % 2 == 0 ? "0.5" : "1") +
                                                     ",\"force\":true}");
            }
            else
            {
                (void)jsonId(v2("POST", "/clips", std::string("{\"channel\":1,\"force\":true,\"keep_marks\":") + (random() % 2 == 0 ? "true" : "false") + "}"));
            }
            break;
        case 23:
            // Edit all, clear, or a new playlist with entries.
            if (!lists.empty() && random() % 2 == 0)
            {
                auto const list = pick(lists);
                if (random() % 3 == 0)
                {
                    v2("DELETE", "/playlists/" + list.id + "/entries");
                }
                else
                {
                    v2("PATCH", "/playlists/" + list.id + "/entries", random() % 2 == 0 ? "{\"speed\":null}" : "{\"speed\":0.75,\"end\":\"next\"}");
                }
            }
            else if (!clips.empty())
            {
                v2("POST", "/playlists", "{\"name\":\"v\",\"entries\":[{\"clip_id\":\"" + pick(clips).id + "\"},{\"clip_id\":\"" + pick(clips).id + "\"}]}");
            }
            break;
        case 24:
            // Angle (with edit_clip), live, stop, on either channel.
            switch (random() % 3)
            {
            case 0:
                v2("POST", channel + "/angle", "{\"camera\":" + std::to_string(1 + random() % 2) + ",\"edit_clip\":true,\"force\":true}");
                break;
            case 1:
                v2("POST", channel + "/transport", "{\"command\":\"live\"}");
                break;
            default:
                v2("POST", channel + "/transport", "{\"command\":\"stop\"}");
                break;
            }
            break;
        case 25:
            // The idle playlist: set (it plays now on an ended channel) or cleared.
            v2("POST", channel + "/idle-playlist", "{\"playlist_id\":\"" + (lists.empty() || random() % 3 == 0 ? std::string{} : pick(lists).id) + "\"}");
            break;
        case 26:
            if (random() % 4 == 0)
            {
                // An upload, as a playlist's aux track or not.
                Frame10 still;
                still.allocate(64, 32);
                still.fill(300, 512, 512);
                auto const jpeg = encodeJpeg422(still, 90);
                HttpRequest request;
                request.method = "POST";
                request.path = "/api/v2/uploads";
                request.body.assign(jpeg.begin(), jpeg.end());
                request.query = "name=u" + (lists.empty() ? std::string{} : "&aux_for=" + pick(lists).id);
                auto const response = handleApi(*engine, request);
                CHECK_MESSAGE(response.status == 201, response.body);
                covered("upload", response);
            }
            else if (!clips.empty())
            {
                v2("POST", channel + "/play", "{\"clip_id\":\"" + pick(clips).id + "\"}");
            }
            break;
        case 27:
            if (random() % 10 == 0)
            {
                // Export and import (version 2): a new epoch, the client starts again from its snapshot.
                follow(model, store);
                earlierEpochs += store.rev();
                auto const exported = api(*engine, "GET", "/api/v2/config/export");
                REQUIRE(exported.status == 200);
                auto const imported = api(*engine, "POST", "/api/v2/config/import", exported.body);
                CHECK_MESSAGE(imported.status == 200, imported.body);
                covered("import", imported);
                model = modelOf(store);
            }
            break;
        default:
            // Playout moves on: the engine's own changes (a clip at OUT, the next entry).
            for (int i = 0, n = 1 + static_cast<int>(random() % 15); i < n; ++i)
            {
                (void)engine->render(1, outputNs);
                (void)engine->render(2, outputNs);
                outputNs += 20000000;
            }
            break;
        }
        // A write's batch now, or several engine changes in one tick's batch.
        switch (random() % 4)
        {
        case 0:
        case 1:
            engine->commitSync();
            break;
        case 2:
            (void)engine->syncCapture();
            break;
        default:
            break;
        }
        if (random() % 3 == 0)
        {
            follow(model, store);
        }
    }
    engine->commitSync();
    follow(model, store);
    auto const final = modelOf(store);
    CHECK(model.rev == store.rev());
    CHECK(model.text() == final.text());
    // The committed state is the engine's state: nothing changed without a batch.
    auto const committed = byId(parsed(store.stateJson(store.snapshot(), sync::kAll)));
    auto const fresh = byId(parsed(engine->syncFreshStateJson()));
    CHECK(committed.size() == fresh.size());
    for (auto const& [key, value] : fresh)
    {
        CHECK_MESSAGE(committed.count(key) == 1, key);
        if (committed.count(key) == 1)
        {
            CHECK_MESSAGE(committed.at(key) == value, key);
        }
    }
    CHECK(earlierEpochs + store.rev() > 50);
    // The v2 commands that did something (the rest: 4xx, e.g. copy for an entry the channel is not on).
    MESSAGE("v2 commands done: " << v2Done);
    CHECK(v2Done > 80);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("engine: motion columns, pos_min_ns and pos_max_ns, and the out-of-turn triggers")
{
    auto const dir = syncDir("motion");
    auto engine = syncEngine(dir, 50);
    auto const streams = engine->syncStreams();
    REQUIRE(streams.size() == 6);
    CHECK(streams[0].name == "channels");
    CHECK(streams[0].hz == 25);
    CHECK(streams[0].cols.size() == 14);
    CHECK(streams[4].name == "stats");
    CHECK(streams[4].hz == 1);
    auto const row = [&](sync::Capture const& capture) {
        REQUIRE(!capture.rows[0].empty());
        return parsed(capture.rows[0][0].json);
    };
    (void)engine->syncCapture();
    // Live: rate 1, no bounds; a row has the id and every column.
    auto capture = engine->syncCapture();
    CHECK(capture.oot.empty());
    auto r = row(capture);
    REQUIRE(r.items.size() == 15);
    CHECK(r.items[0].text == "1");
    CHECK(r.items[2].text == "1");
    CHECK(r.items[3].kind == Json::Kind::Null);
    CHECK(r.items[4].kind == Json::Kind::Null);
    CHECK(capture.rows[1].size() == 1);                // cameras
    REQUIRE(capture.rows[2].size() == 3); // meters: channel:1, camera:1, pick:1:1
    CHECK(capture.rows[2][2].id == "pick:1:1");
    REQUIRE(capture.rows[3].size() == 1); // picks: operator 1, camera 1
    CHECK(capture.rows[3][0].id == "1:1");
    CHECK(capture.rows[5][0].json.rfind("[\"replay\",", 0) == 0);
    // A clip played: rate the speed, max its OUT; the play is out of turn (with the operator's picks).
    auto const clip = makeClip(*engine, 5, 40, "c", {}, false); // no post-roll: a forward play stops at OUT
    (void)engine->syncCapture();
    (void)engine->cueShot(1, clip, {}, {}, true);
    capture = engine->syncCapture();
    REQUIRE(!capture.oot.empty());
    CHECK(capture.oot[0] == std::pair<int, std::string>{0, "1"});
    CHECK(std::any_of(capture.oot.begin(), capture.oot.end(), [](auto const& o) { return o.first == 3; }));
    r = row(capture);
    CHECK(r.items[2].text == "1");
    CHECK(r.items[4].text == std::to_string(at(40)));
    CHECK(r.items[3].kind == Json::Kind::Null);
    CHECK(r.items[10].text == "-1"); // counting down
    CHECK(jsonInt(r.items[8]).value_or(0) > 0);
    // The same command again still ticks out of turn (no comparing of fields).
    CHECK(engine->syncCapture().oot.empty());
    engine->play(1);
    CHECK(!engine->syncCapture().oot.empty());
    // Backwards (from well inside the clip): min IN, no max; paused: 0.
    engine->setPosition(1, at(30));
    engine->setSpeed(1, -0.5);
    for (int i = 0; i < 5; ++i)
    {
        (void)engine->render(1, 3000 * kSec + static_cast<std::uint64_t>(i) * 20000000ull);
    }
    r = row(engine->syncCapture());
    CHECK(jsonDouble(r.items[2]).value_or(0) < 0);
    CHECK(r.items[3].text == std::to_string(at(5)));
    CHECK(r.items[4].kind == Json::Kind::Null);
    CHECK(r.items[10].text == "0");
    engine->pause(1);
    r = row(engine->syncCapture());
    CHECK(r.items[2].text == "0");
    CHECK(r.items[3].kind == Json::Kind::Null);
    // A clip that reaches OUT ticks out of turn by itself (the playout thread's own event).
    engine->setSpeed(1, 1);
    engine->setPosition(1, at(38));
    engine->play(1);
    (void)engine->syncCapture();
    bool atOut = false;
    for (int i = 0; i < 10 && !atOut; ++i)
    {
        (void)engine->render(1, 4000 * kSec + static_cast<std::uint64_t>(i) * 20000000ull);
        atOut = !engine->syncCapture().oot.empty();
    }
    CHECK(atOut);
    r = row(engine->syncCapture());
    CHECK(r.items[2].text == "0"); // frozen at OUT (post-roll off)
    // With post-roll the play goes on past OUT: no max.
    auto const rolling = makeClip(*engine, 5, 40, "r");
    (void)engine->cueShot(1, rolling, {}, {}, true);
    r = row(engine->syncCapture());
    CHECK(r.items[2].text == "1");
    CHECK(r.items[4].kind == Json::Kind::Null);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("timecodes in a zone (REPLAY_TIMEZONE): TAI minus TAI−UTC, the zone's time of day, the grain's frame")
{
    REQUIRE(setTimecodeZone("UTC"));
    auto const leap = timecodeTaiMinusUtcSeconds();
    // 2026-11-30 10:22:11 TAI: 10:22:11 − leap UTC; Zurich is UTC+1 in winter, UTC+2 in summer.
    std::uint64_t const tai = 1796034131120000000ull;
    auto const utcText = formatTimecode(tai, 50, 1);
    setTimecodeZone("TAI");
    // UTC is TAI's time of day leap seconds earlier.
    auto const at = [&](std::int64_t shiftS) { return formatTimecode(tai + static_cast<std::uint64_t>((shiftS - leap) * 1000000000ll), 50, 1); };
    CHECK(utcText == at(0));
    setTimecodeZone("UTC");
    CHECK(formatTimecode(tai, 50, 1).substr(8) == ":06");
    if (std::filesystem::exists("/usr/share/zoneinfo/Europe/Zurich"))
    {
        REQUIRE(setTimecodeZone("Europe/Zurich"));
        CHECK(timecodeZone() == "Europe/Zurich");
        setTimecodeZone("UTC");
        auto const utc = formatTimecode(tai, 50, 1);
        setTimecodeZone("Europe/Zurich");
        auto const zurich = formatTimecode(tai, 50, 1);
        CHECK(std::stoi(zurich.substr(0, 2)) == (std::stoi(utc.substr(0, 2)) + 1) % 24);
        CHECK(zurich.substr(2) == utc.substr(2));
        // Summer (2026-07-01 12:00:00 TAI): +2.
        std::uint64_t const summer = 1782907200000000000ull;
        auto const zs = formatTimecode(summer, 50, 1);
        setTimecodeZone("UTC");
        auto const us = formatTimecode(summer, 50, 1);
        CHECK(std::stoi(zs.substr(0, 2)) == (std::stoi(us.substr(0, 2)) + 2) % 24);
    }
    // A POSIX TZ string needs no tzdata.
    REQUIRE(setTimecodeZone("CET-1CEST,M3.5.0,M10.5.0/3"));
    CHECK(formatTimecode(tai, 50, 1).substr(2) == utcText.substr(2));
    CHECK(formatTimecode(tai, 50, 1) != utcText);
    CHECK_FALSE(setTimecodeZone("Nowhere/Atlantis"));
    CHECK(timecodeZone() == "UTC");
    // TAI (the default) is the time of day of TAI as before.
    REQUIRE(setTimecodeZone("TAI"));
    CHECK(timecodeTaiMinusUtcSeconds() == 0);
    CHECK(formatTimecode(tai, 50, 1) == "10:22:11:06");
}

TEST_CASE("sync: timecodes as SPECIFICATION.md §14.4's vectors")
{
    struct Vector
    {
        std::int64_t num;
        std::int64_t den;
        std::uint64_t ns;
        char const* text;
    };
    for (auto const& v : {Vector{50, 1, 0, "00:00:00:00"}, Vector{50, 1, 9999999, "00:00:00:00"}, Vector{50, 1, 10000000, "00:00:00:01"},
             Vector{50, 1, 1796034131120000000ull, "10:22:11:06"}, Vector{50, 1, 1796762909880000000ull, "20:48:29:44"},
             Vector{50, 1, 1796762909990000000ull, "20:48:29:00"}, Vector{30000, 1001, 16683333, "00:00:00:00"}, Vector{30000, 1001, 16683334, "00:00:00:01"},
             Vector{30000, 1001, 1796762909880000000ull, "20:48:29:26"}, Vector{30000, 1001, 1796762909990000000ull, "20:48:29:29"},
             Vector{30000, 1001, 1796762909999999999ull, "20:48:29:00"}, Vector{30000, 1001, 1796762910016683350ull, "20:48:30:00"}})
    {
        CHECK_MESSAGE(formatTimecode(v.ns, v.num, v.den) == v.text, v.num << "/" << v.den << " " << v.ns);
    }
}

// ------------------------------------------------------------------------------------------------- the hub
namespace
{
// A function with two streams and rows the test sets.
struct FakeSource : sync::Source
{
    explicit FakeSource(sync::Store& s)
        : store(s)
    {
    }
    sync::Store& store;
    std::mutex mu;
    std::vector<std::vector<sync::Row>> rows{{{"1", "[1,0]"}, {"2", "[2,0]"}}, {{"replay", "[\"replay\",7]"}}};
    std::vector<std::pair<int, std::string>> oot;
    std::atomic<int> captures{0};
    std::uint64_t tai = 0;

    [[nodiscard]] std::string server() const override { return "fake 1"; }
    [[nodiscard]] std::vector<sync::Stream> streams() const override
    {
        return {{"channels", 25, {"pos_ns"}, "{\"pos_ns\":{\"rate\":1}}"}, {"storage", 1, {"free_bytes"}, {}}};
    }
    sync::Capture capture(bool) override
    {
        std::lock_guard lock{mu};
        ++captures;
        sync::Capture c;
        c.rev = store.rev();
        c.taiNs = ++tai;
        c.rows = rows;
        c.oot = std::move(oot);
        oot.clear();
        return c;
    }
    void set(std::string const& id, int value)
    {
        std::lock_guard lock{mu};
        for (auto& row : rows[0])
        {
            if (row.id == id)
            {
                row.json = "[" + id + "," + std::to_string(value) + "]";
            }
        }
    }
};

// The client's end of a socket pair: masked frames out, the server's frames in.
struct Client
{
    int fd = -1;
    ws::Decoder decoder{false, 64u << 20};
    std::deque<ws::Message> inbox;
    bool closed = false;
    int closeCode = 0;
    bool answerPings = true;
    bool hadSubSent = false;
    int serverFd = -1; // connectTcp: the hub's end (the hub owns and closes it)

    ~Client()
    {
        if (fd >= 0)
        {
            ::close(fd);
        }
    }
    void send(std::string const& text) const
    {
        auto const frame = ws::frame(ws::Text, text, true);
        REQUIRE(::send(fd, frame.data(), frame.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(frame.size()));
    }
    // Reads what is there within `timeout` (at most `max` bytes); false on EOF.
    bool read(std::chrono::milliseconds timeout, std::size_t max = 65536)
    {
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, static_cast<int>(timeout.count())) <= 0)
        {
            return true;
        }
        char buf[65536];
        auto const n = ::recv(fd, buf, std::min(sizeof(buf), max), 0);
        if (n <= 0)
        {
            closed = true;
            return false;
        }
        std::vector<ws::Message> messages;
        REQUIRE(decoder.feed(buf, static_cast<std::size_t>(n), messages));
        for (auto& m : messages)
        {
            if (m.opcode == ws::Ping && answerPings)
            {
                auto const pong = ws::frame(ws::Pong, m.payload, true);
                (void)::send(fd, pong.data(), pong.size(), MSG_NOSIGNAL);
            }
            if (m.opcode == ws::Close)
            {
                closeCode = ws::closeCode(m.payload);
            }
            inbox.push_back(std::move(m));
        }
        return true;
    }
    // The next text message (JSON); pings and pongs skipped. Empty when none came in `timeout`.
    std::optional<Json> next(std::chrono::milliseconds timeout = 2000ms)
    {
        auto const until = std::chrono::steady_clock::now() + timeout;
        while (true)
        {
            while (!inbox.empty())
            {
                auto m = std::move(inbox.front());
                inbox.pop_front();
                if (m.opcode == ws::Text)
                {
                    return parsed(m.payload);
                }
            }
            auto const left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now());
            if (left.count() <= 0 || closed || !read(std::max(1ms, left)))
            {
                return std::nullopt;
            }
        }
    }
    // The next message with t == `type` (others skipped).
    std::optional<Json> nextOf(std::string const& type, std::chrono::milliseconds timeout = 2000ms)
    {
        auto const until = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < until)
        {
            auto const m = next(std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()));
            if (!m)
            {
                return std::nullopt;
            }
            if (m->get("t")->text == type)
            {
                return m;
            }
        }
        return std::nullopt;
    }
    // Reads until the server closes (or `timeout`); the close code seen (0: none).
    int waitClosed(std::chrono::milliseconds timeout = 3000ms)
    {
        auto const until = std::chrono::steady_clock::now() + timeout;
        while (!closed && std::chrono::steady_clock::now() < until)
        {
            read(50ms);
        }
        return closeCode;
    }
};

std::unique_ptr<Client> connect(sync::Hub& hub, int serverBuffer = 0, int clientBuffer = 0)
{
    int fds[2];
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) == 0);
    if (serverBuffer > 0)
    {
        ::setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &serverBuffer, sizeof(serverBuffer));
    }
    if (clientBuffer > 0)
    {
        ::setsockopt(fds[1], SOL_SOCKET, SO_RCVBUF, &clientBuffer, sizeof(clientBuffer));
    }
    hub.attach(fds[0]);
    auto client = std::make_unique<Client>();
    client->fd = fds[1];
    return client;
}

// As connect, over TCP on the loopback (the server's send buffer as the kernel sizes it): the client's receive buffer
// is set before it connects, so its window stays small.
std::unique_ptr<Client> connectTcp(sync::Hub& hub, int clientBuffer)
{
    int const listener = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    REQUIRE(listener >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    REQUIRE(::listen(listener, 1) == 0);
    socklen_t length = sizeof(addr);
    REQUIRE(::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &length) == 0);
    int const fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (clientBuffer > 0)
    {
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &clientBuffer, sizeof(clientBuffer));
    }
    REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    int const server = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
    ::close(listener);
    REQUIRE(server >= 0);
    hub.attach(server);
    auto client = std::make_unique<Client>();
    client->fd = fd;
    client->serverFd = server;
    return client;
}

// The store of the hub tests: a config, two channels, no clips; epoch "e1" at rev 1.
struct HubStore : sync::Store
{
    HubStore(sync::Limits limits = {})
        : sync::Store({"config", "channels", "clips"}, limits)
    {
        reset({{0, {plain("replay", {{"version", "\"1\""}})}}, {1, {plain("1", {{"live", "true"}}, true), plain("2", {{"live", "true"}}, true)}}}, "e1");
    }
};

// A hub that hears of every commit at once, as the engine's.
struct TestHub : sync::Hub
{
    TestHub(sync::Store& store, sync::Source& source, sync::HubOptions options = {})
        : sync::Hub(store, source, options)
        , store_(store)
    {
        store.setListener([this] { committed(); });
        start();
    }
    ~TestHub()
    {
        stop();
        store_.setListener({});
    }
    sync::Store& store_;
};

void commitClip(sync::Store& store, int n, std::string const& name = "x")
{
    std::vector<sync::Entity> clips;
    for (int i = 0; i < n; ++i)
    {
        clips.push_back(plain("clip-" + std::to_string(i), {{"name", "\"" + name + "\""}}));
    }
    store.commit({{2, clips}});
}

std::string sub(std::string const& extra = {})
{
    return "{\"t\":\"sub\",\"proto\":1" + extra + "}";
}
} // namespace

TEST_CASE("hub: hello, a sub answered with a snapshot or the changes since, then every batch in rev order")
{
    HubStore store;
    FakeSource source(store);
    TestHub hub(store, source);
    auto client = connect(hub);
    auto const hello = client->next();
    REQUIRE(hello);
    CHECK(hello->get("t")->text == "hello");
    CHECK(hello->get("proto")->text == "1");
    CHECK(hello->get("server")->text == "fake 1");
    CHECK(hello->get("epoch")->text == "e1");
    CHECK(hello->get("rev")->text == "1");
    CHECK(hello->get("ring_ms")->text == "10000");
    CHECK(hello->get("idle_ms")->text == "500");
    CHECK(canon(*hello->get("collections")) == "[\"config\",\"channels\",\"clips\"]");
    CHECK(canon(*hello->get("motion")) == "{\"channels\":{\"hz\":25,\"cols\":[\"pos_ns\"],\"advance\":{\"pos_ns\":{\"rate\":1}}},\"storage\":{\"hz\":1,\"cols\":[\"free_bytes\"]}}");
    client->send(sub(",\"agent\":\"test\""));
    auto const snapshot = client->nextOf("snapshot");
    REQUIRE(snapshot);
    CHECK(snapshot->get("rev")->text == "1");
    CHECK(canon(*snapshot->get("state")) ==
          "{\"config\":[{\"id\":\"replay\",\"rev\":1,\"version\":\"1\"}],\"channels\":[{\"id\":1,\"rev\":1,\"live\":true},{\"id\":2,\"rev\":1,\"live\":true}],\"clips\":[]}");
    commitClip(store, 1);
    auto change = client->nextOf("change");
    REQUIRE(change);
    CHECK(change->get("rev")->text == "2");
    CHECK(canon(change->get("ops")->items[0]) == "{\"c\":\"clips\",\"id\":\"clip-0\",\"op\":\"put\",\"rev\":2,\"v\":{\"id\":\"clip-0\",\"rev\":2,\"name\":\"x\"}}");
    // Ticks say the rev of the newest change before them; idle connections get empty ticks.
    auto const tick = client->nextOf("tick");
    REQUIRE(tick);
    CHECK(tick->get("rev")->text == "2");
    CHECK(canon(*tick->get("s")) == "{}");
    commitClip(store, 2);
    commitClip(store, 3);
    // A second client comes back at rev 2: the changes 3…4.
    auto other = connect(hub);
    other->send(sub(",\"since\":{\"epoch\":\"e1\",\"rev\":2}"));
    auto const changes = other->nextOf("changes");
    REQUIRE(changes);
    CHECK(changes->get("from")->text == "2");
    CHECK(changes->get("to")->text == "4");
    CHECK(changes->get("ops")->items.size() == 2);
    // At the newest rev: empty changes. Another epoch, a newer rev or one the ring lost: a snapshot.
    auto third = connect(hub);
    third->send(sub(",\"since\":{\"epoch\":\"e1\",\"rev\":4}"));
    auto const none = third->nextOf("changes");
    REQUIRE(none);
    CHECK(none->get("ops")->items.empty());
    for (auto const* since : {"{\"epoch\":\"other\",\"rev\":2}", "{\"epoch\":\"e1\",\"rev\":99}", "{\"epoch\":\"e1\",\"rev\":0}"})
    {
        auto c = connect(hub);
        c->send(sub(std::string(",\"since\":") + since));
        auto const answer = c->nextOf("snapshot", 1000ms);
        CHECK_MESSAGE(answer.has_value(), since);
    }
    // Collections: only those, in snapshots and changes (a change that touched none: no ops).
    auto subset = connect(hub);
    subset->send(sub(",\"collections\":[\"channels\"]"));
    auto const partial = subset->nextOf("snapshot");
    REQUIRE(partial);
    CHECK(canon(*partial->get("state")).rfind("{\"channels\":[", 0) == 0);
    commitClip(store, 4);
    auto const empty = subset->nextOf("change");
    REQUIRE(empty);
    CHECK(empty->get("rev")->text == "5");
    CHECK(empty->get("ops")->items.empty());
    // A sub with other collections than this connection's last: a snapshot, though its since is in the ring.
    subset->send(sub(",\"since\":{\"epoch\":\"e1\",\"rev\":5}"));
    CHECK(subset->nextOf("snapshot"));
}

TEST_CASE("hub: ticks at each stream's rate, hz and ids, and an out-of-turn tick after its change")
{
    HubStore store;
    FakeSource source(store);
    TestHub hub(store, source);
    auto client = connect(hub);
    client->send(sub(",\"motion\":{\"channels\":{\"ids\":[2]},\"storage\":{}}"));
    REQUIRE(client->nextOf("snapshot"));
    // 25/s: about a second gives ~25 ticks of channel 2 only; storage once.
    int ticks = 0;
    int storage = 0;
    auto const began = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - began < 1000ms)
    {
        auto const tick = client->nextOf("tick", 500ms);
        REQUIRE(tick);
        auto const* rows = tick->get("s")->get("channels");
        if (rows != nullptr)
        {
            ++ticks;
            REQUIRE(rows->items.size() == 1);
            CHECK(rows->items[0].items[0].text == "2");
        }
        storage += tick->get("s")->get("storage") != nullptr ? 1 : 0;
    }
    CHECK(ticks >= 15);
    CHECK(ticks <= 30);
    CHECK(storage >= 1);
    CHECK(storage <= 2);
    // A lower rate: every k-th tick (10/s of 25/s: every 3rd).
    client->send("{\"t\":\"motion\",\"motion\":{\"channels\":{\"hz\":10}}}");
    (void)client->next(200ms);
    while (client->next(10ms))
    {
    }
    ticks = 0;
    auto const again = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - again < 1000ms)
    {
        auto const tick = client->nextOf("tick", 500ms);
        REQUIRE(tick);
        if (tick->get("s")->get("channels") != nullptr)
        {
            ++ticks;
            CHECK(tick->get("s")->get("channels")->items.size() == 2);
        }
    }
    CHECK(ticks >= 5);
    CHECK(ticks <= 11);
    // Out of turn: the change first, then a tick with only that row, oot, at the change's rev.
    source.set("1", 42);
    commitClip(store, 1, "played");
    {
        std::lock_guard lock{source.mu};
        source.oot.emplace_back(0, "1");
    }
    hub.courseChanged();
    std::optional<Json> change;
    std::optional<Json> oot;
    auto const until = std::chrono::steady_clock::now() + 1000ms;
    while (!oot && std::chrono::steady_clock::now() < until)
    {
        auto const m = client->next(500ms);
        REQUIRE(m);
        if (m->get("t")->text == "change")
        {
            change = m;
        }
        if (m->get("t")->text == "tick" && m->get("oot") != nullptr)
        {
            CHECK(change); // the change went first
            oot = m;
        }
    }
    REQUIRE(oot);
    CHECK(oot->get("rev")->text == change->get("rev")->text);
    // Only that row (the other with it only when its regular turn fell on the same moment).
    auto const s = canon(*oot->get("s"));
    CHECK((s == "{\"channels\":[[1,42]]}" || s == "{\"channels\":[[1,42],[2,0]]}"));
}

TEST_CASE("hub: one pending tick, replaced by a full one; a stop out of turn is kept under backpressure; a second sub drops what is unsent")
{
    HubStore store;
    FakeSource source(store);
    sync::HubOptions options;
    options.highWater = 1; // one message in the queue at a time: the socket's buffer holds the rest
    TestHub hub(store, source, options);
    auto client = connect(hub, 4096, 4096);
    client->send(sub(",\"motion\":{\"channels\":{}}"));
    REQUIRE(client->nextOf("snapshot"));
    // The client stops reading: big changes fill the socket.
    for (int i = 0; i < 30; ++i)
    {
        commitClip(store, 40, std::string(200, 'a' + static_cast<char>(i % 26)));
    }
    std::this_thread::sleep_for(300ms);
    // A stop while it is behind: the pending tick becomes a full one, out of turn, with the newest values.
    source.set("1", 7);
    source.set("2", 8);
    {
        std::lock_guard lock{source.mu};
        source.oot.emplace_back(0, "1");
    }
    hub.courseChanged();
    std::this_thread::sleep_for(200ms);
    source.set("1", 9);
    std::this_thread::sleep_for(200ms);
    // Reading again: every change in order; ticks only when the changes before them went (one pending at most).
    Model model;
    model.rev = 1;
    model.collections["clips"];
    std::optional<Json> lastTick;
    int ticksAmongChanges = 0;
    bool changed = false;
    while (true)
    {
        auto const m = client->next(1000ms);
        REQUIRE(m);
        auto const type = m->get("t")->text;
        if (type == "change")
        {
            model.change(*m);
            changed = true;
        }
        else if (type == "tick")
        {
            CHECK(jsonUnsigned(*m->get("rev")).value_or(0) == model.rev);
            lastTick = m;
            if (model.rev == store.rev())
            {
                break;
            }
            ticksAmongChanges += changed ? 1 : 0;
        }
    }
    CHECK(ticksAmongChanges <= 2);
    REQUIRE(lastTick);
    // The first tick after the last change: the newest values (taken when it was replaced), the stop kept as oot.
    CHECK(canon(*lastTick->get("s")) == "{\"channels\":[[1,9],[2,8]]}");
    CHECK(lastTick->get("oot") != nullptr);
    // A second sub while changes are queued: no batch lost or doubled from its since.
    for (int i = 0; i < 10; ++i)
    {
        commitClip(store, 40, std::string(200, 'A' + static_cast<char>(i)));
    }
    auto const since = model.rev;
    client->send(sub(",\"motion\":{\"channels\":{}},\"since\":{\"epoch\":\"e1\",\"rev\":" + std::to_string(since) + "}"));
    std::optional<Json> answer;
    while (!answer)
    {
        // Until the answer the client applies nothing (a change written before the sub arrived is ignored).
        auto const m = client->next(1000ms);
        REQUIRE(m);
        if (m->get("t")->text == "changes")
        {
            answer = m;
        }
    }
    CHECK(answer->get("from")->text == std::to_string(since));
    for (auto const& op : answer->get("ops")->items)
    {
        REQUIRE(model.apply(op));
    }
    model.rev = jsonUnsigned(*answer->get("to")).value_or(0);
    commitClip(store, 1, "after");
    auto const next = client->nextOf("change");
    REQUIRE(next);
    model.change(*next);
    CHECK(model.rev == store.rev());
}

TEST_CASE("hub: 4002 when unsent changes pass the limit or leave the ring")
{
    {
        HubStore store;
        FakeSource source(store);
        sync::HubOptions options;
        options.maxQueueBytes = 64u << 10;
        TestHub hub(store, source, options);
        auto client = connect(hub, 4096, 4096);
        client->send(sub());
        REQUIRE(client->nextOf("snapshot"));
        for (int i = 0; i < 40; ++i)
        {
            commitClip(store, 20, std::string(300, 'a' + static_cast<char>(i % 26)));
        }
        CHECK(client->waitClosed() == sync::kTooSlow);
        }
    {
        HubStore store(sync::Limits{10000ms, 8, 8u << 20});
        FakeSource source(store);
        TestHub hub(store, source);
        auto client = connect(hub, 4096, 4096);
        client->send(sub());
        REQUIRE(client->nextOf("snapshot"));
        for (int i = 0; i < 40; ++i)
        {
            commitClip(store, 20, std::string(300, 'a' + static_cast<char>(i % 26)));
        }
        CHECK(client->waitClosed() == sync::kTooSlow);
        }
}

TEST_CASE("hub: pings; a client that answers none of the last two is closed (4003)")
{
    HubStore store;
    FakeSource source(store);
    sync::HubOptions options;
    options.ping = 100ms;
    TestHub hub(store, source, options);
    auto alive = connect(hub);
    auto silent = connect(hub);
    silent->answerPings = false;
    alive->send(sub());
    silent->send(sub());
    auto const began = std::chrono::steady_clock::now();
    // Both read; only `alive` answers the pings.
    int pings = 0;
    auto const count = [&] {
        for (auto const& m : alive->inbox)
        {
            pings += m.opcode == ws::Ping ? 1 : 0;
        }
        alive->inbox.clear();
    };
    while (!silent->closed && std::chrono::steady_clock::now() - began < 2s)
    {
        silent->read(10ms);
        alive->read(10ms);
        count();
    }
    CHECK(silent->closeCode == sync::kDead);
    auto const after = std::chrono::steady_clock::now() - began;
    CHECK(after >= 150ms); // the second ping's moment: 2 × 100 ms after the attach
    CHECK(after < 1000ms);
    // The one that answers stays.
    for (int i = 0; i < 30; ++i)
    {
        alive->read(20ms);
        count();
    }
    CHECK(pings >= 3);
    CHECK_FALSE(alive->closed);
    CHECK(hub.connections() == 1);
}

TEST_CASE("hub: a socket that takes no byte for the stall time while it has data is closed (4003)")
{
    HubStore store;
    FakeSource source(store);
    sync::HubOptions options;
    options.stall = 400ms;
    TestHub hub(store, source, options);
    auto stuck = connect(hub, 4096, 4096);
    stuck->send(sub());
    REQUIRE(stuck->nextOf("snapshot"));
    REQUIRE(hub.connections() == 1);
    for (int i = 0; i < 20; ++i)
    {
        commitClip(store, 20, std::string(300, 'a' + static_cast<char>(i % 26)));
    }
    std::this_thread::sleep_for(250ms);
    CHECK(hub.connections() == 1);
    auto const until = std::chrono::steady_clock::now() + 2s;
    while (hub.connections() == 1 && std::chrono::steady_clock::now() < until)
    {
        std::this_thread::sleep_for(20ms);
    }
    CHECK(hub.connections() == 0);
}

TEST_CASE("hub: a client that stops reading gets no backlog of ticks: when it reads again, the newest tick comes after at most what its socket held")
{
    // The probe of the 1.8.7-lm.17 fix: a small receive window, full motion, the client reads nothing for a while.
    // Before, every tick taken meanwhile was queued (up to 256 KiB, and all the kernel would take) and came late.
    auto const run = [](bool tcp) {
        HubStore store;
        FakeSource source(store);
        {
            std::lock_guard lock{source.mu};
            source.rows[0].clear();
            for (int i = 1; i <= 24; ++i)
            {
                source.rows[0].push_back({std::to_string(i), "[" + std::to_string(i) + ",\"" + std::string(120, 'x') + "\"]"});
            }
        }
        TestHub hub(store, source);
        auto client = tcp ? connectTcp(hub, 4096) : connect(hub, 4096, 4096);
        client->send(sub(",\"motion\":{\"channels\":{}}"));
        REQUIRE(client->nextOf("snapshot"));
        REQUIRE(client->nextOf("tick"));
        std::this_thread::sleep_for(1500ms); // about 37 ticks of 3 KiB
        std::uint64_t newest = 0;
        {
            std::lock_guard lock{source.mu};
            newest = source.tai;
        }
        int stale = 0;
        while (true)
        {
            auto const tick = client->nextOf("tick", 1000ms);
            REQUIRE(tick);
            if (jsonUnsigned(*tick->get("tai_ns")).value_or(0) >= newest)
            {
                break;
            }
            ++stale;
        }
        auto const what = std::string(tcp ? "tcp" : "socket pair") + ": " + std::to_string(stale) + " stale ticks";
        MESSAGE(what);
        // What the client's own receive buffer held when it stopped and the one pending: never the 37 taken meanwhile.
        CHECK(stale <= 4);
        CHECK_FALSE(client->closed);
    };
    SUBCASE("socket pair") { run(false); }
    SUBCASE("tcp") { run(true); }
}

TEST_CASE("hub: a client that reads nothing while only ticks wait (held for its socket) still goes within two ping intervals (4003)")
{
    auto const run = [](bool tcp) {
        HubStore store;
        FakeSource source(store);
        {
            std::lock_guard lock{source.mu};
            source.rows[0].clear();
            for (int i = 1; i <= 24; ++i)
            {
                source.rows[0].push_back({std::to_string(i), "[" + std::to_string(i) + ",\"" + std::string(120, 'x') + "\"]"});
            }
        }
        sync::HubOptions options;
        options.ping = 300ms;
        options.stall = 300ms;
        TestHub hub(store, source, options);
        auto client = tcp ? connectTcp(hub, 4096) : connect(hub, 4096, 4096);
        client->answerPings = false;
        client->send(sub(",\"motion\":{\"channels\":{}}"));
        REQUIRE(client->nextOf("snapshot"));
        auto const began = std::chrono::steady_clock::now();
        while (hub.connections() == 1 && std::chrono::steady_clock::now() - began < 3s)
        {
            std::this_thread::sleep_for(10ms);
        }
        CHECK(hub.connections() == 0);
        CHECK(std::chrono::steady_clock::now() - began < 1000ms);
    };
    SUBCASE("socket pair") { run(false); }
    SUBCASE("tcp") { run(true); }
}

TEST_CASE("hub: a TCP sync socket sends every message at once (TCP_NODELAY) and keeps at most 16 KiB unsent (TCP_NOTSENT_LOWAT)")
{
    HubStore store;
    FakeSource source(store);
    TestHub hub(store, source);
    auto client = connectTcp(hub, 0);
    REQUIRE(client->nextOf("hello")); // attached: the hub has set its options
    int value = 0;
    socklen_t size = sizeof(value);
    REQUIRE(::getsockopt(client->serverFd, IPPROTO_TCP, TCP_NODELAY, &value, &size) == 0);
    CHECK(value != 0);
    size = sizeof(value);
    REQUIRE(::getsockopt(client->serverFd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &value, &size) == 0);
    CHECK(value == 16 << 10);
}

TEST_CASE("hub: the socket thread does not spin while a tick waits for a client that stopped reading and then asks for no motion")
{
    // Review of 1.8.7-lm.17: the idle tick's wake-up stayed in the past while a tick waited (lastQueued no longer
    // moved): poll with timeout 0, a core at 100 %.
    HubStore store;
    FakeSource source(store);
    {
        std::lock_guard lock{source.mu};
        source.rows[0].clear();
        for (int i = 1; i <= 24; ++i)
        {
            source.rows[0].push_back({std::to_string(i), "[" + std::to_string(i) + ",\"" + std::string(120, 'x') + "\"]"});
        }
    }
    TestHub hub(store, source);
    auto client = connectTcp(hub, 4096);
    client->send(sub(",\"motion\":{\"channels\":{}}"));
    REQUIRE(client->nextOf("snapshot"));
    std::this_thread::sleep_for(1500ms); // not reading: a tick waits
    client->send("{\"t\":\"motion\",\"motion\":{}}");
    std::this_thread::sleep_for(200ms);
    auto const before = hub.rounds();
    std::this_thread::sleep_for(1000ms);
    auto const rounds = hub.rounds() - before;
    MESSAGE("rounds in 1 s: " << rounds);
    // Captures (25/s), a held tick looked at every 10 ms, at least every 100 ms: a few hundred at most.
    CHECK(rounds < 400);
    CHECK(hub.connections() == 1);
}

TEST_CASE("hub: a client that reads nothing and sends pongs of its own is still closed (4003): a pong counts only for the ping sent")
{
    HubStore store;
    FakeSource source(store);
    {
        std::lock_guard lock{source.mu};
        source.rows[0].clear();
        for (int i = 1; i <= 24; ++i)
        {
            source.rows[0].push_back({std::to_string(i), "[" + std::to_string(i) + ",\"" + std::string(120, 'x') + "\"]"});
        }
    }
    sync::HubOptions options;
    options.ping = 300ms;
    options.stall = 300ms;
    TestHub hub(store, source, options);
    auto client = connectTcp(hub, 4096);
    client->send(sub(",\"motion\":{\"channels\":{}}"));
    REQUIRE(client->nextOf("snapshot"));
    auto const pong = ws::frame(ws::Pong, {}, true);
    auto const began = std::chrono::steady_clock::now();
    while (hub.connections() == 1 && std::chrono::steady_clock::now() - began < 3s)
    {
        (void)::send(client->fd, pong.data(), pong.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
        std::this_thread::sleep_for(20ms);
    }
    CHECK(hub.connections() == 0);
    CHECK(std::chrono::steady_clock::now() - began < 1500ms);
}

TEST_CASE("hub: a ping waits behind a message half written without counting against the client, then goes before the queued changes; its pong is due a ping interval after it went out")
{
    HubStore store;
    FakeSource source(store);
    sync::HubOptions options;
    options.ping = 300ms;
    TestHub hub(store, source, options);
    auto client = connect(hub, 4096, 4096);
    client->send(sub());
    REQUIRE(client->nextOf("snapshot"));
    // One change of 1.5 MB, five behind it. The client reads 4 KiB every 5 ms (under 0.8 MB/s): the big one takes about
    // 2 s, so pings fall due while it is half written. It answers every ping as soon as it reads it.
    commitClip(store, 1, std::string(1500000, 'b'));
    for (int i = 0; i < 5; ++i)
    {
        commitClip(store, 1, std::string(20000, 'c' + static_cast<char>(i)));
    }
    std::vector<std::string> order; // "change" or "ping", as they came
    int changes = 0;
    int pings = 0;
    auto const until = std::chrono::steady_clock::now() + 8s;
    while (!client->closed && std::chrono::steady_clock::now() < until && (changes < 6 || pings < 3))
    {
        client->read(20ms, 4096);
        std::this_thread::sleep_for(5ms);
        for (auto const& m : client->inbox)
        {
            if (m.opcode == ws::Ping)
            {
                order.emplace_back("ping");
                ++pings;
            }
            else if (m.opcode == ws::Text)
            {
                auto const type = parsed(m.payload).get("t")->text;
                if (type == "change")
                {
                    order.emplace_back("change");
                    ++changes;
                }
                else if (type == "error")
                {
                    MESSAGE(m.payload);
                }
            }
        }
        client->inbox.clear();
    }
    CHECK(client->closeCode == 0);
    CHECK_FALSE(client->closed);
    CHECK(changes == 6);
    CHECK(pings >= 3);
    // The first ping right after the big change, ahead of the five queued behind it.
    REQUIRE(order.size() >= 2);
    CHECK(order[0] == "change");
    CHECK(order[1] == "ping");
}

TEST_CASE("hub: close codes 4000 (bad message, no sub in time), 4001 (proto), 4005 (too many), 4006 (new epoch)")
{
    HubStore store;
    FakeSource source(store);
    sync::HubOptions options;
    options.subWait = 300ms;
    options.maxConnections = 3;
    TestHub hub(store, source, options);
    auto bad = connect(hub);
    bad->send("not json");
    auto const error = bad->nextOf("error");
    REQUIRE(error);
    CHECK(error->get("code")->text == "bad_message");
    CHECK(bad->waitClosed() == sync::kBadMessage);
    auto unknown = connect(hub);
    unknown->send(sub(",\"collections\":[\"nope\"]"));
    CHECK(unknown->waitClosed() == sync::kBadMessage);
    auto stream = connect(hub);
    stream->send(sub(",\"motion\":{\"nope\":{}}"));
    CHECK(stream->waitClosed() == sync::kBadMessage);
    auto proto = connect(hub);
    proto->send("{\"t\":\"sub\",\"proto\":2}");
    CHECK(proto->waitClosed() == sync::kProto);
    auto late = connect(hub);
    CHECK(late->waitClosed() == sync::kBadMessage);
    std::this_thread::sleep_for(100ms);
    // Three at most: the fourth is closed with 4005.
    auto a = connect(hub);
    auto b = connect(hub);
    auto c = connect(hub);
    for (auto* client : {a.get(), b.get(), c.get()})
    {
        client->send(sub());
        REQUIRE(client->nextOf("snapshot"));
    }
    auto d = connect(hub);
    CHECK(d->waitClosed() == sync::kTooMany);
    // A new epoch: every connection goes with 4006.
    store.reset({}, "e2");
    CHECK(a->waitClosed() == sync::kNewEpoch);
    CHECK(b->waitClosed() == sync::kNewEpoch);
}

TEST_CASE("api: /api/v2/sync answers a plain GET 426 and hands an upgrade to the hub; GET /api/v2/state")
{
    auto const dir = syncDir("api");
    auto engine = syncEngine(dir);
    auto const plain = api(*engine, "GET", "/api/v2/sync");
    CHECK(plain.status == 426);
    CHECK(plain.body == "{\"proto\":[1]}");
    HttpRequest upgrade;
    upgrade.method = "GET";
    upgrade.path = "/api/v2/sync";
    upgrade.headers["upgrade"] = "WebSocket";
    CHECK(handleApi(*engine, upgrade).status == 503); // the hub not started
    engine->startSync();
    auto const response = handleApi(*engine, upgrade);
    CHECK(response.websocket);
    CHECK(static_cast<bool>(response.upgrade));
    // The plain read: every collection, motion on demand.
    auto const state = parsed(api(*engine, "GET", "/api/v2/state").body);
    CHECK(state.get("proto")->text == "1");
    CHECK(state.get("epoch")->text == engine->syncStore().epoch());
    CHECK(state.get("state")->members.size() == 9);
    CHECK(state.get("motion") == nullptr);
    auto const some = parsed(api(*engine, "GET", "/api/v2/state", {}, "c=channels,cameras&motion=channels").body);
    CHECK(some.get("state")->members.size() == 2);
    REQUIRE(some.get("motion") != nullptr);
    CHECK(some.get("motion")->members.size() == 1);
    CHECK(some.get("motion")->get("channels")->get("rows")->items.size() == 1);
    CHECK(api(*engine, "GET", "/api/v2/state", {}, "c=nope").status == 400);
    auto const one = api(*engine, "GET", "/api/v2/state/channels/1");
    CHECK(one.status == 200);
    CHECK(parsed(one.body).get("entity")->get("id")->text == "1");
    auto const missing = api(*engine, "GET", "/api/v2/state/clips/clip-404");
    CHECK(missing.status == 404);
    CHECK(parsed(missing.body).get("error")->get("code")->text == "not_found");
    // Over a real socket: the HTTP server hands the upgraded socket to the hub.
    HttpServer server;
    server.start(0, [&](HttpRequest const& request) { return handleApi(*engine, request); });
    int const fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(server.port()));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    std::string const request = "GET /api/v2/sync HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                "Sec-WebSocket-Version: 13\r\n\r\n";
    REQUIRE(::send(fd, request.data(), request.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(request.size()));
    std::string head;
    char ch = 0;
    while (head.find("\r\n\r\n") == std::string::npos && ::recv(fd, &ch, 1, 0) == 1)
    {
        head += ch;
    }
    CHECK(head.rfind("HTTP/1.1 101", 0) == 0);
    CHECK(head.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos);
    Client client;
    client.fd = fd;
    auto const hello = client.next();
    REQUIRE(hello);
    // The fork's full release, so a client can tell releases apart.
    CHECK(hello->get("server")->text == std::string("mxl-replay ") + REPLAY_VERSION);
    CHECK(hello->get("server")->text.rfind("mxl-replay 1.8.7-lm.", 0) == 0);
    CHECK(canon(*hello->get("collections")) == "[\"config\",\"channels\",\"cameras\",\"operators\",\"clips\",\"playlists\",\"tags\",\"marks\",\"audio\"]");
    client.send(sub(",\"motion\":{\"channels\":{}}"));
    auto const snapshot = client.nextOf("snapshot");
    REQUIRE(snapshot);
    auto const* config = snapshot->get("state")->get("config");
    REQUIRE(config != nullptr);
    REQUIRE(config->items.size() == 1);
    CHECK(config->items[0].get("version")->text == REPLAY_VERSION);
    auto const rev = snapshot->get("rev")->text;
    // A write: its change comes, then ticks carry its rev; the play's own tick out of turn.
    CHECK(api(*engine, "POST", "/api/v2/channels/1/transport", R"({"command":"pause"})").status == 200);
    auto const change = client.nextOf("change");
    REQUIRE(change);
    CHECK(canon(change->get("ops")->items[0]).find("\"op\":\"patch\"") != std::string::npos);
    auto const oot = [&] {
        for (int i = 0; i < 30; ++i)
        {
            auto const tick = client.nextOf("tick");
            if (tick && tick->get("oot") != nullptr)
            {
                return tick;
            }
        }
        return std::optional<Json>{};
    }();
    REQUIRE(oot);
    CHECK(jsonUnsigned(*oot->get("rev")).value_or(0) >= jsonUnsigned(*change->get("rev")).value_or(0));
    CHECK(oot->get("s")->get("channels")->items[0].items[2].text == "0"); // paused
    server.stop();
    engine.reset();
    std::filesystem::remove_all(dir);
}

// ------------------------------------------------------------------------------------------- review regressions
namespace
{
// A state directory whose catalog has `count` clips (tags as stored: `tags`), written in one transaction before the
// engine opens it (as an existing production's).
void seedClips(std::filesystem::path const& dir, int count, std::string const& tags, int playlists = 0)
{
    std::filesystem::create_directories(dir / "state");
    Catalog catalog;
    catalog.open((dir / "state" / "index.sqlite").string());
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open((dir / "state" / "index.sqlite").string().c_str(), &db) == SQLITE_OK);
    REQUIRE(sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr) == SQLITE_OK);
    for (int i = 0; i < count; ++i)
    {
        auto const sql = "INSERT INTO clips (id,name,camera,in_ns,out_ns,speed,motion,audio,colour,tags,end_action,group_id,library) VALUES ('clip-" +
                         std::to_string(i + 1) + "','c" + std::to_string(i) + "',1," + std::to_string(at(0)) + "," + std::to_string(at(5)) +
                         ",1,'','','#ffffff','" + tags + "','freeze','',0);";
        REQUIRE(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    }
    for (int p = 0; p < playlists; ++p)
    {
        auto const id = "playlist-" + std::to_string(count + p + 1);
        REQUIRE(sqlite3_exec(db, ("INSERT INTO playlists (id,name) VALUES ('" + id + "','p');").c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        for (int e = 0; e < 20; ++e)
        {
            auto const sql = "INSERT INTO playlist_entries (playlist,position,clip_id,speed,end_action,auto_advance,entry_id) VALUES ('" + id + "'," +
                             std::to_string(e) + ",'clip-" + std::to_string((p * 20 + e) % count + 1) + "',1,'next',1,'e-" + std::to_string(p * 20 + e + 1) + "');";
            REQUIRE(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        }
    }
    REQUIRE(sqlite3_exec(db, ("INSERT OR REPLACE INTO state (key,value) VALUES ('entry_serial','" + std::to_string(playlists * 20 + 1) + "');COMMIT;").c_str(),
                nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(db);
}

double msSince(std::chrono::steady_clock::time_point t)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}
} // namespace

TEST_CASE("review 1: the hub stays live while the engine lock is held (messages at most 500 ms apart)")
{
    auto const dir = syncDir("review-lock");
    auto engine = syncEngine(dir);
    engine->startSync();
    auto client = connect(engine->syncHub());
    client->send(sub()); // no motion: only empty ticks keep it alive
    REQUIRE(client->nextOf("snapshot"));
    std::thread writer([&] { engine->syncWrite([] { std::this_thread::sleep_for(1500ms); return 0; }); });
    auto last = std::chrono::steady_clock::now();
    double longest = 0;
    auto const began = last;
    while (msSince(began) < 1800)
    {
        auto const m = client->next(1000ms);
        if (!m)
        {
            break;
        }
        longest = std::max(longest, msSince(last));
        last = std::chrono::steady_clock::now();
    }
    writer.join();
    CHECK(longest <= 500);
    CHECK(msSince(last) < 600);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review 2: new entry ids are reserved with one counter write")
{
    auto const dir = syncDir("review-entry-block");
    Catalog catalog;
    catalog.open((dir / "index.sqlite").string());
    Catalog::Playlist list;
    list.id = "playlist-1";
    list.name = "p";
    for (int i = 0; i < 300; ++i)
    {
        list.entries.push_back(PlaylistEntry{"clip-1"});
    }
    auto const before = catalog.stateVersion("entry_serial");
    catalog.upsertPlaylist(list);
    CHECK(catalog.stateVersion("entry_serial") == before + 1);
    auto const stored = catalog.playlists()[0];
    REQUIRE(stored.entries.size() == 300);
    std::set<std::string> ids;
    for (auto const& entry : stored.entries)
    {
        ids.insert(entry.id);
    }
    CHECK(ids.size() == 300);
    CHECK(catalog.nextEntryId() == "e-301");
    std::filesystem::remove_all(dir);
}

TEST_CASE("review 3: GET /api/v2/state?c=clips with 450 tagged clips is quick")
{
    auto const dir = syncDir("review-v2-clips");
    seedClips(dir, 450, "Goal, Save, Home");
    auto engine = syncEngine(dir, 0);
    (void)api(*engine, "GET", "/api/v2/state", {}, "c=clips");
    auto const t = std::chrono::steady_clock::now();
    auto const answer = api(*engine, "GET", "/api/v2/state", {}, "c=clips");
    auto const ms = msSince(t);
    CHECK(answer.status == 200);
    CHECK(answer.body.find("\"tags\":[\"tag-1\",\"tag-3\",\"tag-9\"]") != std::string::npos);
    CHECK_MESSAGE(ms < 40, ms << " ms");
    MESSAGE("GET /api/v2/state?c=clips: " << ms << " ms");
    auto const e = std::chrono::steady_clock::now();
    (void)engine->exportConfigJson();
    CHECK_MESSAGE(msSince(e) < 60, msSince(e) << " ms");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review 4: the tag migration is one transaction: a failed start leaves the names, the next start migrates them")
{
    auto const dir = syncDir("review-migration");
    seedClips(dir, 3, "Foo, Bar");
    {
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open((dir / "state" / "index.sqlite").string().c_str(), &db) == SQLITE_OK);
        // The write of the tag list fails, as a crash right before it would.
        REQUIRE(sqlite3_exec(db,
                    "CREATE TRIGGER no_tags BEFORE INSERT ON state WHEN NEW.key='tags' BEGIN SELECT RAISE(ABORT,'crash'); END;"
                    "CREATE TRIGGER no_tags_update BEFORE UPDATE ON state WHEN NEW.key='tags' BEGIN SELECT RAISE(ABORT,'crash'); END;",
                    nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(db);
    }
    try
    {
        auto failed = syncEngine(dir, 0);
    }
    catch (std::exception const&)
    {
    }
    {
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open((dir / "state" / "index.sqlite").string().c_str(), &db) == SQLITE_OK);
        REQUIRE(sqlite3_exec(db, "DROP TRIGGER no_tags; DROP TRIGGER no_tags_update;", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(db);
    }
    auto engine = syncEngine(dir, 0);
    for (auto const& tag : engine->tags())
    {
        CHECK_MESSAGE(tag.name.rfind("tag-", 0) != 0, tag.name);
    }
    CHECK(test::tagNames(*engine, engine->clip("clip-1").tags) == "Foo, Bar");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review 5: a stored tag longer than 40 characters is kept; a write of one is 400")
{
    auto const dir = syncDir("review-long-tag");
    std::string const longName(50, 'x');
    seedClips(dir, 1, longName + ", Short");
    auto engine = syncEngine(dir, 12);
    CHECK(test::tagNames(*engine, engine->clip("clip-1").tags) == longName + ", Short");
    CHECK(api(*engine, "POST", "/api/v2/clips/clip-1/tags", "{\"name\":\"" + std::string(41, 'y') + "\"}").status == 400);
    CHECK(api(*engine, "POST", "/api/v2/tags", "{\"name\":\"" + std::string(41, 'z') + "\"}").status == 400);
    CHECK(test::tagNames(*engine, engine->clip("clip-1").tags) == longName + ", Short");
    // Naming the long tag that is there finds it.
    auto const found = api(*engine, "POST", "/api/v2/clips/clip-1/tags", "{\"name\":\"" + longName + "\"}");
    CHECK(found.status == 200);
    CHECK(test::tagNames(*engine, test::member(found)) == longName);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review 6: with 1000 clips a single-clip write is captured in under 2 ms")
{
    auto const dir = syncDir("review-capture");
    seedClips(dir, 1000, "Goal", 50);
    auto engine = syncEngine(dir, 12);
    (void)engine->commitSync();
    double worst = 0;
    for (int i = 0; i < 20; ++i)
    {
        auto clip = engine->clip("clip-" + std::to_string(1 + i * 37));
        clip.name = "renamed " + std::to_string(i);
        engine->updateClip(clip);
        auto const t = std::chrono::steady_clock::now();
        auto const written = engine->commitSync();
        worst = std::max(worst, msSince(t));
        auto const batch = engine->syncStore().batch(written.rev);
        REQUIRE(batch != nullptr);
    }
    CHECK_MESSAGE(worst < 2.0, worst << " ms");
    auto const t = std::chrono::steady_clock::now();
    (void)engine->syncCapture();
    CHECK_MESSAGE(msSince(t) < 2.0, msSince(t) << " ms");
    auto const committed = parsed(engine->syncStore().stateJson(engine->syncStore().snapshot(), sync::kAll));
    CHECK(committed.get("clips")->items.size() == 1000);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review 7: a sub in the same packet as the upgrade still gets hello first")
{
    auto const dir = syncDir("review-hello");
    auto engine = syncEngine(dir);
    engine->startSync();
    HttpServer server;
    server.start(0, [&](HttpRequest const& request) { return handleApi(*engine, request); });
    int const fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(server.port()));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    auto const packet = std::string("GET /api/v2/sync HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                    "Sec-WebSocket-Version: 13\r\n\r\n") +
                        ws::frame(ws::Text, sub(), true);
    REQUIRE(::send(fd, packet.data(), packet.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(packet.size()));
    std::string head;
    char ch = 0;
    while (head.find("\r\n\r\n") == std::string::npos && ::recv(fd, &ch, 1, 0) == 1)
    {
        head += ch;
    }
    Client client;
    client.fd = fd;
    auto const first = client.next();
    REQUIRE(first);
    CHECK(first->get("t")->text == "hello");
    auto const second = client.next();
    REQUIRE(second);
    CHECK(second->get("t")->text == "snapshot");
    server.stop();
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("review 8: a client that answers no ping is closed when the second goes out (within 2 ping intervals)")
{
    HubStore store;
    FakeSource source(store);
    sync::HubOptions options;
    options.ping = 200ms;
    TestHub hub(store, source, options);
    auto silent = connect(hub);
    silent->answerPings = false;
    silent->send(sub());
    auto const began = std::chrono::steady_clock::now();
    CHECK(silent->waitClosed(3000ms) == sync::kDead);
    CHECK(msSince(began) >= 300);
    CHECK(msSince(began) < 520);
}

TEST_CASE("review 9: after a new epoch an old connection gets no batch of it; one attached just after is not closed")
{
    HubStore store;
    FakeSource source(store);
    TestHub hub(store, source);
    auto old = connect(hub);
    old->send(sub());
    REQUIRE(old->nextOf("snapshot"));
    store.reset({{1, {plain("1", {{"live", "false"}}, true)}}}, "e2");
    commitClip(store, 1, "new epoch");
    std::this_thread::sleep_for(100ms);
    hub.epochAnswered(); // the import's answer is out: now 4006
    auto fresh = connect(hub);
    fresh->send(sub(",\"since\":{\"epoch\":\"e1\",\"rev\":1}"));
    while (true)
    {
        auto const m = old->next(1500ms);
        if (!m)
        {
            break;
        }
        CHECK_MESSAGE(m->get("t")->text != "change", canon(*m));
    }
    CHECK(old->closeCode == sync::kNewEpoch);
    auto const answer = fresh->nextOf("snapshot");
    REQUIRE(answer);
    CHECK(answer->get("epoch")->text == "e2");
    CHECK_FALSE(fresh->closed);
}

TEST_CASE("review 10: a failed tag write adds no tag; pongs do not pile up; the ring counts what it keeps")
{
    auto const dir = syncDir("review-v2-tags");
    auto engine = syncEngine(dir);
    auto const count = engine->tags().size();
    CHECK(api(*engine, "POST", "/api/v2/clips/clip-404/tags", R"({"name":"Never made"})").status == 404);
    CHECK(api(*engine, "POST", "/api/v2/clips", R"({"channel":1,"tag_ids":["tag-404"]})").status == 404);
    CHECK(engine->tags().size() == count);
    auto const clip = makeClip(*engine, 1, 4, "c");
    CHECK(api(*engine, "POST", "/api/v2/clips/" + clip + "/tags", R"({"name":"a,b"})").status == 400);
    // A clip PATCH that fails (no recorded frame at the new IN) changes no tag and no clip.
    auto const rev = engine->syncStore().rev();
    CHECK(api(*engine, "PATCH", "/api/v2/clips/" + clip, R"({"in_ns":5,"name":"Never either"})").status == 400);
    CHECK(engine->clip(clip).name == "c");
    CHECK(engine->syncStore().rev() == rev);
    CHECK(engine->tags().size() == count);
    engine.reset();
    std::filesystem::remove_all(dir);

    HubStore store;
    commitClip(store, 3);
    CHECK(store.ringBytes() >= store.batch(store.rev())->change.size());

    FakeSource source(store);
    TestHub hub(store, source);
    auto client = connect(hub, 4096, 4096);
    client->send(sub());
    REQUIRE(client->nextOf("snapshot"));
    auto const ping = ws::frame(ws::Ping, std::string(120, 'p'), true);
    for (int i = 0; i < 2000; ++i)
    {
        (void)::send(client->fd, ping.data(), ping.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
    }
    std::this_thread::sleep_for(500ms);
    int pongs = 0;
    for (int i = 0; i < 100; ++i)
    {
        client->read(20ms);
        for (auto const& m : client->inbox)
        {
            pongs += m.opcode == ws::Pong ? 1 : 0;
        }
        client->inbox.clear();
    }
    CHECK_MESSAGE(pongs < 500, pongs);
}

TEST_CASE("review: a channel locked to the first follows its pos_rate and ticks out of turn with it")
{
    auto const dir = syncDir("review-lock-channel");
    auto engine = syncEngine(dir, 50, 2);
    engine->setLock(2, true);
    engine->pause(2);
    auto const clip = makeClip(*engine, 5, 40, "c");
    (void)engine->syncCapture();
    (void)engine->cueShot(1, clip, {}, {}, true);
    auto const capture = engine->syncCapture();
    CHECK(std::any_of(capture.oot.begin(), capture.oot.end(), [](auto const& o) { return o == std::pair<int, std::string>{0, "2"}; }));
    auto const second = parsed(capture.rows[0][1].json);
    CHECK(second.items[0].text == "2");
    CHECK(second.items[2].text == "1");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("engine with the hub running: clients that subscribe, resubscribe and follow during concurrent writes end with the committed state")
{
    auto const dir = syncDir("concurrent");
    auto engine = syncEngine(dir, 30);
    engine->startSync();
    auto& store = engine->syncStore();
    std::atomic<bool> done{false};
    std::atomic<int> steps{0};
    // Writes from another thread: /api/v2 commands (each one batch) and engine calls, the hub capturing meanwhile.
    std::thread writer([&] {
        std::mt19937 random(77);
        std::vector<std::string> clips;
        for (int step = 0; step < 300; ++step)
        {
            switch (random() % 8)
            {
            case 0:
            {
                engine->setPosition(1, at(static_cast<int>(random() % 10)));
                engine->markIn(1);
                engine->setPosition(1, at(12 + static_cast<int>(random() % 10)));
                engine->markOut(1);
                auto const made = api(*engine, "POST", "/api/v2/clips", "{\"channel\":1}");
                if (made.status == 201)
                {
                    clips.push_back(test::member(made));
                    (void)api(*engine, "POST", "/api/v2/clips/" + clips.back() + "/tags", "{\"name\":\"T" + std::to_string(random() % 6) + "\"}");
                }
                break;
            }
            case 1:
                if (!clips.empty())
                {
                    (void)api(*engine, "PATCH", "/api/v2/clips/" + clips[random() % clips.size()], "{\"name\":\"n" + std::to_string(step) + "\"}");
                }
                break;
            case 2:
                if (clips.size() > 1)
                {
                    (void)api(*engine, "POST", "/api/v2/playlists",
                        "{\"entries\":[{\"clip_id\":\"" + clips[random() % clips.size()] + "\"},{\"clip_id\":\"" + clips[random() % clips.size()] + "\"}]}");
                }
                break;
            case 3:
                (void)api(*engine, "POST", "/api/v2/marks", "{\"channel\":1,\"name\":\"m" + std::to_string(step) + "\"}");
                break;
            case 4:
                (void)api(*engine, "POST", "/api/v2/channels/1/transport", random() % 2 == 0 ? R"({"command":"play"})" : R"({"command":"pause"})");
                break;
            case 5:
                engine->scrubFrames(1, 1);
                break;
            case 6:
                if (!clips.empty() && random() % 3 == 0)
                {
                    (void)api(*engine, "DELETE", "/api/v2/clips/" + clips[random() % clips.size()]);
                }
                break;
            default:
            {
                auto const tags = engine->tags();
                (void)api(*engine, "PATCH", "/api/v2/tags/" + tags[random() % tags.size()].id, "{\"colour\":\"#00000" + std::to_string(random() % 9) + "\"}");
                break;
            }
            }
            steps.fetch_add(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(random() % 4));
        }
        done.store(true);
    });
    struct Follower
    {
        std::unique_ptr<Client> client;
        Model model;
        bool answered = false;
        bool resubbed = false;
        int subAt = 0; // writer steps before it subscribes
        bool resubAt = false;
    };
    std::vector<Follower> followers(3);
    followers[0].subAt = 0;
    followers[1].subAt = 120;
    followers[2].subAt = 0;
    followers[2].resubAt = true;
    for (auto& f : followers)
    {
        f.client = connect(engine->syncHub());
    }
    auto const until = std::chrono::steady_clock::now() + 30s;
    while (std::chrono::steady_clock::now() < until)
    {
        bool caughtUp = done.load();
        for (auto& f : followers)
        {
            if (!f.client->hadSubSent && steps.load() >= f.subAt)
            {
                f.client->send(sub(",\"motion\":{\"channels\":{}}"));
                f.client->hadSubSent = true;
            }
            if (f.resubAt && !f.resubbed && f.answered && steps.load() >= 200)
            {
                // A resync with its since while changes keep coming: until the answer it applies nothing.
                f.client->send(sub(",\"motion\":{\"channels\":{}},\"since\":{\"epoch\":\"" + f.model.epoch + "\",\"rev\":" + std::to_string(f.model.rev) + "}"));
                f.resubbed = true;
                f.answered = false;
            }
            while (auto const m = f.client->next(2ms))
            {
                auto const type = m->get("t")->text;
                if (type == "snapshot")
                {
                    f.model.snapshot(*m->get("state"), m->get("epoch")->text, jsonUnsigned(*m->get("rev")).value_or(0));
                    f.answered = true;
                }
                else if (type == "changes")
                {
                    REQUIRE(m->get("from")->text == std::to_string(f.model.rev));
                    for (auto const& op : m->get("ops")->items)
                    {
                        REQUIRE(f.model.apply(op));
                    }
                    f.model.rev = jsonUnsigned(*m->get("to")).value_or(0);
                    f.answered = true;
                }
                else if (type == "change" && f.answered)
                {
                    f.model.change(*m);
                }
                else if (type == "tick" && f.answered)
                {
                    CHECK(jsonUnsigned(*m->get("rev")).value_or(0) == f.model.rev);
                }
                CHECK(type != "error");
            }
            caughtUp = caughtUp && f.answered && f.model.rev == store.rev();
        }
        if (caughtUp)
        {
            break;
        }
    }
    writer.join();
    auto const final = modelOf(store);
    for (auto& f : followers)
    {
        CHECK(f.answered);
        CHECK(f.model.rev == final.rev);
        CHECK(f.model.text() == final.text());
    }
    CHECK(followers[2].resubbed);
    CHECK(store.rev() > 100);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("channels stream: the position and countdowns are advanced to the tick's stamp; extrapolating one tick to the next never steps back")
{
    auto const dir = syncDir("advance");
    auto engine = syncEngine(dir, 600);
    auto const clip = makeClip(*engine, 5, 595, "long", {}, false);
    for (double const speed : {0.33, 0.5, 1.0, 1.5})
    {
        CAPTURE(speed);
        REQUIRE(engine->cueShot(1, clip, {}, {}, false).ok());
        // The playout thread: one grain per 20 ms on the TAI grid, as the output thread renders them.
        std::atomic<bool> stop{false};
        std::thread playout([&] {
            auto const period = std::chrono::nanoseconds(20'000'000);
            auto next = std::chrono::steady_clock::now();
            auto tai = taiNowNs() / 20'000'000 * 20'000'000;
            while (!stop.load())
            {
                (void)engine->render(1, tai);
                tai += 20'000'000;
                next += period;
                std::this_thread::sleep_until(next);
            }
        });
        REQUIRE(engine->setSpeedV2(1, speed, true).ok());
        std::this_thread::sleep_for(300ms); // past the ramp
        std::mt19937 random(static_cast<unsigned>(speed * 100));
        std::optional<std::pair<std::uint64_t, Json>> last;
        int checked = 0;
        double worst = 0;
        for (int i = 0; i < 25; ++i)
        {
            // Ticks every 40 ms with ±3 ms of jitter, not on the grain grid.
            std::this_thread::sleep_for(std::chrono::microseconds(40000 + static_cast<int>(random() % 6001) - 3000));
            auto const capture = engine->syncCapture(false);
            auto const row = parsed(capture.rows[0][0].json);
            auto const pos = static_cast<double>(jsonInt(row.items[1]).value_or(0));
            auto const rate = jsonDouble(row.items[2]).value_or(0);
            CHECK(rate == doctest::Approx(speed));
            if (last)
            {
                auto const& [stamp, before] = *last;
                // What a client shows at this stamp from the tick before: the tick's own position, to the nanosecond
                // (a grain's position is linear in its time at a steady speed; rounding only).
                auto const shown = static_cast<double>(jsonInt(before.items[1]).value_or(0)) +
                                   jsonDouble(before.items[2]).value_or(0) * static_cast<double>(static_cast<std::int64_t>(capture.taiNs - stamp));
                worst = std::max(worst, std::fabs(pos - shown));
                CHECK_MESSAGE(pos >= shown - 1000, "stepped back by " << shown - pos << " ns");
                CHECK(std::fabs(pos - shown) <= 1000);
                // The countdown goes down with the time (left_rate −1).
                CHECK(jsonInt(row.items[8]).value_or(0) <= jsonInt(before.items[8]).value_or(0));
                ++checked;
            }
            last = {capture.taiNs, row};
        }
        stop.store(true);
        playout.join();
        MESSAGE("speed " << speed << ": " << checked << " ticks, largest difference " << worst << " ns");
        CHECK(checked == 24);
    }
    engine.reset();
    std::filesystem::remove_all(dir);
}
