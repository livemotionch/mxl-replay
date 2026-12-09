#include "library/catalog.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <cstdlib>
#include <stdexcept>
#include <utility>

namespace replay
{
namespace
{
void exec(sqlite3* db, char const* sql)
{
    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK)
    {
        std::string message = err != nullptr ? err : "sqlite error";
        sqlite3_free(err);
        throw std::runtime_error(message);
    }
}
} // namespace

Catalog::Catalog() = default;

Catalog::~Catalog()
{
    close();
}

void Catalog::open(std::string const& path)
{
    close();
    if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK)
    {
        std::string message = sqlite3_errmsg(db_);
        sqlite3_close(db_);
        db_ = nullptr;
        throw std::runtime_error(message);
    }
    exec(db_, "PRAGMA journal_mode=WAL;");
    exec(db_,
        "CREATE TABLE IF NOT EXISTS clips ("
        "id TEXT PRIMARY KEY, name TEXT, camera INTEGER, in_ns INTEGER, out_ns INTEGER, speed REAL,"
        "motion TEXT, audio TEXT, colour TEXT, tags TEXT, end_action TEXT, group_id TEXT, library INTEGER);"
        "CREATE TABLE IF NOT EXISTS playlists (id TEXT PRIMARY KEY, name TEXT);"
        "CREATE TABLE IF NOT EXISTS playlist_entries (playlist TEXT, position INTEGER, clip_id TEXT, speed REAL, end_action TEXT, auto_advance INTEGER);"
        "CREATE TABLE IF NOT EXISTS state (key TEXT PRIMARY KEY, value TEXT);"
        "CREATE TABLE IF NOT EXISTS audio_items (id TEXT PRIMARY KEY, name TEXT, samples INTEGER, created_ns INTEGER);");
    // Columns added since 1.0 (1.6.0: a playlist can loop, transitions, own audio and the aux track): a
    // catalog from before gets them with their defaults.
    auto const addColumns = [this](char const* table, std::vector<std::pair<char const*, char const*>> const& columns) {
        std::vector<std::string> present;
        sqlite3_stmt* stmt = nullptr;
        sqlite3_prepare_v2(db_, (std::string("PRAGMA table_info(") + table + ")").c_str(), -1, &stmt, nullptr);
        while (sqlite3_step(stmt) == SQLITE_ROW)
        {
            auto const* column = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 1));
            present.emplace_back(column != nullptr ? column : "");
        }
        sqlite3_finalize(stmt);
        for (auto const& [name, type] : columns)
        {
            if (std::find(present.begin(), present.end(), name) == present.end())
            {
                exec(db_, (std::string("ALTER TABLE ") + table + " ADD COLUMN " + name + " " + type + ";").c_str());
            }
        }
    };
    addColumns("playlists", {{"loop", "INTEGER NOT NULL DEFAULT 0"}, {"aux_source", "TEXT NOT NULL DEFAULT ''"}, {"aux_level_db", "REAL NOT NULL DEFAULT 0"},
                                {"aux_loop", "INTEGER NOT NULL DEFAULT 1"}, {"aux_fade_frames", "INTEGER NOT NULL DEFAULT 50"},
                                {"aux_duck_db", "REAL NOT NULL DEFAULT -12"}, {"aux_attack_ms", "INTEGER NOT NULL DEFAULT 200"},
                                {"aux_release_ms", "INTEGER NOT NULL DEFAULT 500"}});
    addColumns("playlist_entries", {{"transition", "TEXT NOT NULL DEFAULT 'cut'"}, {"transition_frames", "INTEGER NOT NULL DEFAULT 0"},
                                       {"audio_frames", "INTEGER NOT NULL DEFAULT -1"}, {"own_audio", "INTEGER NOT NULL DEFAULT 1"},
                                       {"skip", "INTEGER NOT NULL DEFAULT 0"}, {"entry_id", "TEXT NOT NULL DEFAULT ''"}});
    // post_roll (1.8.7-lm.13): ON for every clip from before too, as for a new one.
    addColumns("clips", {{"time_scale", "REAL NOT NULL DEFAULT 1"}, {"render_state", "TEXT NOT NULL DEFAULT ''"}, {"post_roll", "INTEGER NOT NULL DEFAULT 1"}});
    // Once (user_version 1, 1.8.7-lm.4): a clip made on a channel copied the channel's modes, an upload was
    // stored with interpolate and mute, and a cue made them the channel's. A clip's modes are its own now, empty
    // plays with the channel's: clips from before get empty ones, except rendered clips (repeat, mute).
    int version = 0;
    {
        sqlite3_stmt* stmt = nullptr;
        sqlite3_prepare_v2(db_, "PRAGMA user_version;", -1, &stmt, nullptr);
        if (sqlite3_step(stmt) == SQLITE_ROW)
        {
            version = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
    }
    if (version < 1)
    {
        exec(db_, "UPDATE clips SET motion='', audio='' WHERE id NOT LIKE 'render-clip-%' AND COALESCE(tags,'') NOT LIKE 'rendered,%';"
                  "PRAGMA user_version=1;");
    }
    // Entry ids (1.8.7-lm.16, SPECIFICATION.md §14.1): the entry counter continues past every id stored, and every
    // stored entry without one gets one, playlist by playlist in the order the playlists were made, each in its order.
    std::uint64_t highest = 0;
    std::vector<sqlite3_int64> missing;
    {
        sqlite3_stmt* stmt = nullptr;
        sqlite3_prepare_v2(db_,
            "SELECT e.rowid, COALESCE(e.entry_id,'') FROM playlist_entries e LEFT JOIN playlists p ON p.id = e.playlist "
            "ORDER BY p.rowid, e.position",
            -1, &stmt, nullptr);
        while (sqlite3_step(stmt) == SQLITE_ROW)
        {
            auto const* text = sqlite3_column_text(stmt, 1);
            std::string const id = text != nullptr ? reinterpret_cast<char const*>(text) : "";
            if (id.empty())
            {
                missing.push_back(sqlite3_column_int64(stmt, 0));
            }
            else if (id.rfind("e-", 0) == 0 && id.size() > 2 && id.find_first_not_of("0123456789", 2) == std::string::npos)
            {
                highest = std::max<std::uint64_t>(highest, std::strtoull(id.c_str() + 2, nullptr, 10));
            }
        }
        sqlite3_finalize(stmt);
    }
    auto const stored = state("entry_serial");
    if (stored.empty() || std::strtoull(stored.c_str(), nullptr, 10) <= highest)
    {
        setState("entry_serial", std::to_string(std::max<std::uint64_t>(highest + 1, stored.empty() ? 1 : std::strtoull(stored.c_str(), nullptr, 10))));
    }
    if (!missing.empty())
    {
        exec(db_, "BEGIN;");
        auto serial = takeSerial("entry_serial", 1, missing.size());
        sqlite3_stmt* stmt = nullptr;
        sqlite3_prepare_v2(db_, "UPDATE playlist_entries SET entry_id=? WHERE rowid=?", -1, &stmt, nullptr);
        for (auto const rowid : missing)
        {
            auto const id = "e-" + std::to_string(serial++);
            sqlite3_reset(stmt);
            sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 2, rowid);
            sqlite3_step(stmt);
        }
        sqlite3_finalize(stmt);
        exec(db_, "COMMIT;");
    }
}

std::uint64_t Catalog::version(Part part) const
{
    std::lock_guard lock{versionMu_};
    return versions_[static_cast<int>(part)];
}

std::uint64_t Catalog::stateVersion(std::string const& key) const
{
    std::lock_guard lock{versionMu_};
    auto const it = stateVersions_.find(key);
    return it == stateVersions_.end() ? 0 : it->second;
}

void Catalog::bump(Part part, std::string const& id)
{
    std::lock_guard lock{versionMu_};
    auto const p = static_cast<int>(part);
    ++versions_[p];
    if (p < 3)
    {
        if (id.empty())
        {
            dirty_[p].all = true;
        }
        else if (!dirty_[p].all)
        {
            dirty_[p].ids.insert(id);
        }
    }
}

Catalog::Dirty Catalog::takeDirty(Part part)
{
    std::lock_guard lock{versionMu_};
    auto const p = static_cast<int>(part);
    if (p >= 3)
    {
        return {};
    }
    return std::exchange(dirty_[p], Dirty{});
}

Catalog::Transaction::Transaction(Catalog& catalog)
    : catalog_(catalog)
    , name_("t" + std::to_string(++catalog.savepoints_))
{
    exec(catalog_.db_, ("SAVEPOINT " + name_ + ";").c_str());
}

Catalog::Transaction::~Transaction()
{
    if (!done_)
    {
        char* err = nullptr;
        sqlite3_exec(catalog_.db_, ("ROLLBACK TO " + name_ + "; RELEASE " + name_ + ";").c_str(), nullptr, nullptr, &err);
        sqlite3_free(err);
        // What was marked changed inside may not have: read again (never fewer than changed).
        catalog_.bump(Part::Clips);
        catalog_.bump(Part::Playlists);
        catalog_.bump(Part::Audio);
        // And every state key (the tag list, the marks): their caches read them again.
        std::lock_guard lock{catalog_.versionMu_};
        ++catalog_.versions_[static_cast<int>(Part::State)];
        for (auto& [key, version] : catalog_.stateVersions_)
        {
            (void)key;
            ++version;
        }
    }
}

void Catalog::Transaction::commit()
{
    exec(catalog_.db_, ("RELEASE " + name_ + ";").c_str());
    done_ = true;
}

std::uint64_t Catalog::takeSerial(std::string const& key, std::uint64_t atLeast, std::uint64_t count)
{
    auto const text = state(key);
    std::uint64_t value = text.empty() ? 1 : std::strtoull(text.c_str(), nullptr, 10);
    value = std::max<std::uint64_t>({value, atLeast, 1});
    setState(key, std::to_string(value + count));
    return value;
}

std::string Catalog::nextEntryId()
{
    return "e-" + std::to_string(takeSerial("entry_serial", 1));
}

std::string Catalog::nextTagId(std::uint64_t atLeast)
{
    return "tag-" + std::to_string(takeSerial("tag_serial", atLeast));
}

void Catalog::continueIds(std::uint64_t entries, std::uint64_t tags)
{
    (void)takeSerial("entry_serial", entries, 0);
    (void)takeSerial("tag_serial", tags, 0);
}

void Catalog::close()
{
    if (db_ != nullptr)
    {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

void Catalog::upsertClip(ClipRef const& clip)
{
    sqlite3_stmt* stmt = nullptr;
    char const* sql =
        "INSERT INTO clips (id,name,camera,in_ns,out_ns,speed,motion,audio,colour,tags,end_action,group_id,library,time_scale,render_state,post_roll) "
        "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) "
        "ON CONFLICT(id) DO UPDATE SET name=excluded.name, camera=excluded.camera, in_ns=excluded.in_ns, out_ns=excluded.out_ns,"
        "speed=excluded.speed, motion=excluded.motion, audio=excluded.audio, colour=excluded.colour, tags=excluded.tags,"
        "end_action=excluded.end_action, group_id=excluded.group_id, library=excluded.library, time_scale=excluded.time_scale,"
        "render_state=excluded.render_state, post_roll=excluded.post_roll";
    sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, clip.id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, clip.name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, clip.camera);
    sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(clip.inNs));
    sqlite3_bind_int64(stmt, 5, static_cast<sqlite3_int64>(clip.outNs));
    sqlite3_bind_double(stmt, 6, clip.speed);
    sqlite3_bind_text(stmt, 7, clip.motion.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 8, clip.audio.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 9, clip.colour.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 10, clip.tags.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 11, endActionName(clip.end), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 12, clip.groupId.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 13, clip.library ? 1 : 0);
    sqlite3_bind_double(stmt, 14, clip.timeScale > 0 ? clip.timeScale : 1.0);
    sqlite3_bind_text(stmt, 15, clip.renderState.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 16, clip.postRoll ? 1 : 0);
    auto const result = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    bump(Part::Clips, clip.id);
    if (result != SQLITE_DONE)
    {
        throw std::runtime_error(std::string("the clip could not be stored: ") + sqlite3_errmsg(db_));
    }
}

void Catalog::deleteClip(std::string const& id)
{
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db_, "DELETE FROM clips WHERE id=?", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    bump(Part::Clips, id);
}

namespace
{
constexpr char const* kClipColumns = "SELECT id,name,camera,in_ns,out_ns,speed,motion,audio,colour,tags,end_action,group_id,library,time_scale,render_state,post_roll FROM clips";

// One row of kClipColumns.
ClipRef readClip(sqlite3_stmt* stmt)
{
    ClipRef clip;
    clip.id = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 0));
    clip.name = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 1));
    clip.camera = sqlite3_column_int(stmt, 2);
    clip.inNs = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 3));
    clip.outNs = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 4));
    clip.speed = sqlite3_column_double(stmt, 5);
    clip.motion = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 6));
    clip.audio = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 7));
    clip.colour = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 8));
    auto const tags = sqlite3_column_text(stmt, 9);
    clip.tags = tags != nullptr ? reinterpret_cast<char const*>(tags) : "";
    clip.end = parseEndAction(reinterpret_cast<char const*>(sqlite3_column_text(stmt, 10)));
    auto const group = sqlite3_column_text(stmt, 11);
    clip.groupId = group != nullptr ? reinterpret_cast<char const*>(group) : "";
    clip.library = sqlite3_column_int(stmt, 12) != 0;
    clip.timeScale = sqlite3_column_double(stmt, 13);
    if (!(clip.timeScale > 0))
    {
        clip.timeScale = 1.0;
    }
    auto const renderState = sqlite3_column_text(stmt, 14);
    clip.renderState = renderState != nullptr ? reinterpret_cast<char const*>(renderState) : "";
    clip.postRoll = sqlite3_column_int(stmt, 15) != 0;
    return clip;
}
} // namespace

void Catalog::setRenderState(std::string const& id, std::string const& state)
{
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db_, "UPDATE clips SET render_state=? WHERE id=?", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, state.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    bump(Part::Clips, id);
}

std::vector<ClipRef> Catalog::removeUnfinishedRenders()
{
    std::vector<ClipRef> removed;
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db_, (std::string(kClipColumns) + " WHERE render_state='rendering' ORDER BY in_ns").c_str(), -1, &stmt, nullptr);
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        removed.push_back(readClip(stmt));
    }
    sqlite3_finalize(stmt);
    for (auto const& clip : removed)
    {
        deleteClip(clip.id);
    }
    return removed;
}

std::vector<ClipRef> Catalog::clips(bool madeOrder) const
{
    std::vector<ClipRef> out;
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db_, (std::string(kClipColumns) + (madeOrder ? " ORDER BY rowid" : " ORDER BY name")).c_str(), -1, &stmt, nullptr);
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        out.push_back(readClip(stmt));
    }
    sqlite3_finalize(stmt);
    return out;
}

ClipRef Catalog::clip(std::string const& id) const
{
    ClipRef clip;
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db_, (std::string(kClipColumns) + " WHERE id=?").c_str(), -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) == SQLITE_ROW)
    {
        clip = readClip(stmt);
    }
    sqlite3_finalize(stmt);
    return clip;
}

void Catalog::upsertPlaylist(Playlist const& playlist)
{
    // The row, its entries deleted and written again, and the counter of new entry ids: all or nothing.
    Transaction transaction(*this);
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db_,
        "INSERT INTO playlists (id,name,loop,aux_source,aux_level_db,aux_loop,aux_fade_frames,aux_duck_db,aux_attack_ms,aux_release_ms) "
        "VALUES (?,?,?,?,?,?,?,?,?,?) ON CONFLICT(id) DO UPDATE SET name=excluded.name,loop=excluded.loop,aux_source=excluded.aux_source,"
        "aux_level_db=excluded.aux_level_db,aux_loop=excluded.aux_loop,aux_fade_frames=excluded.aux_fade_frames,aux_duck_db=excluded.aux_duck_db,"
        "aux_attack_ms=excluded.aux_attack_ms,aux_release_ms=excluded.aux_release_ms",
        -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, playlist.id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, playlist.name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, playlist.loop ? 1 : 0);
    sqlite3_bind_text(stmt, 4, playlist.aux.source.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_double(stmt, 5, playlist.aux.levelDb);
    sqlite3_bind_int(stmt, 6, playlist.aux.loop ? 1 : 0);
    sqlite3_bind_int(stmt, 7, playlist.aux.fadeOutFrames);
    sqlite3_bind_double(stmt, 8, playlist.aux.duckDb);
    sqlite3_bind_int(stmt, 9, playlist.aux.attackMs);
    sqlite3_bind_int(stmt, 10, playlist.aux.releaseMs);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    sqlite3_prepare_v2(db_, "DELETE FROM playlist_entries WHERE playlist=?", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, playlist.id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    // New entries' ids reserved with one write of the counter.
    auto const fresh = static_cast<std::uint64_t>(std::count_if(playlist.entries.begin(), playlist.entries.end(), [](PlaylistEntry const& e) { return e.id.empty(); }));
    auto serial = fresh > 0 ? takeSerial("entry_serial", 1, fresh) : 0;
    std::vector<std::string> ids;
    for (auto const& entry : playlist.entries)
    {
        ids.push_back(entry.id.empty() ? "e-" + std::to_string(serial++) : entry.id);
    }
    sqlite3_prepare_v2(db_, "INSERT INTO playlist_entries (playlist,position,clip_id,speed,end_action,auto_advance,transition,transition_frames,audio_frames,own_audio,skip,entry_id) "
        "VALUES (?,?,?,?,?,?,?,?,?,?,?,?)", -1, &stmt, nullptr);
    for (std::size_t i = 0; i < playlist.entries.size(); ++i)
    {
        auto const& entry = playlist.entries[i];
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
        sqlite3_bind_text(stmt, 1, playlist.id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 2, static_cast<int>(i));
        sqlite3_bind_text(stmt, 3, entry.clipId.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(stmt, 4, entry.speed);
        sqlite3_bind_text(stmt, 5, endActionName(entry.end), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 6, entry.autoAdvance ? 1 : 0);
        sqlite3_bind_text(stmt, 7, transitionName(entry.transition), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 8, entry.transitionFrames);
        sqlite3_bind_int(stmt, 9, entry.audioFrames);
        sqlite3_bind_int(stmt, 10, entry.ownAudio ? 1 : 0);
        sqlite3_bind_int(stmt, 11, entry.skip ? 1 : 0);
        sqlite3_bind_text(stmt, 12, ids[i].c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) != SQLITE_DONE)
        {
            sqlite3_finalize(stmt);
            throw std::runtime_error(std::string("the playlist could not be stored: ") + sqlite3_errmsg(db_));
        }
    }
    sqlite3_finalize(stmt);
    bump(Part::Playlists, playlist.id);
    transaction.commit();
}

void Catalog::deletePlaylist(std::string const& id)
{
    Transaction transaction(*this);
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db_, "DELETE FROM playlists WHERE id=?", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    sqlite3_prepare_v2(db_, "DELETE FROM playlist_entries WHERE playlist=?", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    bump(Part::Playlists, id);
    transaction.commit();
}

std::vector<Catalog::Playlist> Catalog::playlists(bool madeOrder) const
{
    std::vector<Playlist> out;
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db_,
        madeOrder ? "SELECT id,name,loop,aux_source,aux_level_db,aux_loop,aux_fade_frames,aux_duck_db,aux_attack_ms,aux_release_ms FROM playlists ORDER BY rowid"
                  : "SELECT id,name,loop,aux_source,aux_level_db,aux_loop,aux_fade_frames,aux_duck_db,aux_attack_ms,aux_release_ms FROM playlists ORDER BY name",
        -1, &stmt, nullptr);
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        Playlist playlist;
        playlist.id = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 0));
        playlist.name = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 1));
        playlist.loop = sqlite3_column_int(stmt, 2) != 0;
        auto const* source = sqlite3_column_text(stmt, 3);
        playlist.aux.source = source != nullptr ? reinterpret_cast<char const*>(source) : "";
        playlist.aux.levelDb = sqlite3_column_double(stmt, 4);
        playlist.aux.loop = sqlite3_column_int(stmt, 5) != 0;
        playlist.aux.fadeOutFrames = sqlite3_column_int(stmt, 6);
        playlist.aux.duckDb = sqlite3_column_double(stmt, 7);
        playlist.aux.attackMs = sqlite3_column_int(stmt, 8);
        playlist.aux.releaseMs = sqlite3_column_int(stmt, 9);
        out.push_back(std::move(playlist));
    }
    sqlite3_finalize(stmt);
    sqlite3_prepare_v2(db_, "SELECT playlist,clip_id,speed,end_action,auto_advance,transition,transition_frames,audio_frames,own_audio,skip,entry_id FROM playlist_entries ORDER BY position", -1, &stmt, nullptr);
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        std::string const id = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 0));
        PlaylistEntry entry;
        entry.clipId = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 1));
        entry.speed = sqlite3_column_double(stmt, 2);
        entry.end = parseEndAction(reinterpret_cast<char const*>(sqlite3_column_text(stmt, 3)));
        entry.autoAdvance = sqlite3_column_int(stmt, 4) != 0;
        auto const* transition = sqlite3_column_text(stmt, 5);
        entry.transition = parseTransition(transition != nullptr ? reinterpret_cast<char const*>(transition) : "cut");
        entry.transitionFrames = sqlite3_column_int(stmt, 6);
        entry.audioFrames = sqlite3_column_int(stmt, 7);
        entry.ownAudio = sqlite3_column_int(stmt, 8) != 0;
        entry.skip = sqlite3_column_int(stmt, 9) != 0;
        auto const* entryId = sqlite3_column_text(stmt, 10);
        entry.id = entryId != nullptr ? reinterpret_cast<char const*>(entryId) : "";
        for (auto& playlist : out)
        {
            if (playlist.id == id)
            {
                playlist.entries.push_back(entry);
            }
        }
    }
    sqlite3_finalize(stmt);
    return out;
}

Catalog::Playlist Catalog::playlist(std::string const& id) const
{
    Playlist out;
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db_, "SELECT id,name,loop,aux_source,aux_level_db,aux_loop,aux_fade_frames,aux_duck_db,aux_attack_ms,aux_release_ms FROM playlists WHERE id=?", -1,
        &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) == SQLITE_ROW)
    {
        out.id = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 0));
        out.name = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 1));
        out.loop = sqlite3_column_int(stmt, 2) != 0;
        auto const* source = sqlite3_column_text(stmt, 3);
        out.aux.source = source != nullptr ? reinterpret_cast<char const*>(source) : "";
        out.aux.levelDb = sqlite3_column_double(stmt, 4);
        out.aux.loop = sqlite3_column_int(stmt, 5) != 0;
        out.aux.fadeOutFrames = sqlite3_column_int(stmt, 6);
        out.aux.duckDb = sqlite3_column_double(stmt, 7);
        out.aux.attackMs = sqlite3_column_int(stmt, 8);
        out.aux.releaseMs = sqlite3_column_int(stmt, 9);
    }
    sqlite3_finalize(stmt);
    if (out.id.empty())
    {
        return out;
    }
    sqlite3_prepare_v2(db_, "SELECT clip_id,speed,end_action,auto_advance,transition,transition_frames,audio_frames,own_audio,skip,entry_id FROM playlist_entries "
                            "WHERE playlist=? ORDER BY position", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        PlaylistEntry entry;
        entry.clipId = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 0));
        entry.speed = sqlite3_column_double(stmt, 1);
        entry.end = parseEndAction(reinterpret_cast<char const*>(sqlite3_column_text(stmt, 2)));
        entry.autoAdvance = sqlite3_column_int(stmt, 3) != 0;
        auto const* transition = sqlite3_column_text(stmt, 4);
        entry.transition = parseTransition(transition != nullptr ? reinterpret_cast<char const*>(transition) : "cut");
        entry.transitionFrames = sqlite3_column_int(stmt, 5);
        entry.audioFrames = sqlite3_column_int(stmt, 6);
        entry.ownAudio = sqlite3_column_int(stmt, 7) != 0;
        entry.skip = sqlite3_column_int(stmt, 8) != 0;
        auto const* entryId = sqlite3_column_text(stmt, 9);
        entry.id = entryId != nullptr ? reinterpret_cast<char const*>(entryId) : "";
        out.entries.push_back(std::move(entry));
    }
    sqlite3_finalize(stmt);
    return out;
}

void Catalog::upsertAudioItem(AudioItem const& item)
{
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db_,
        "INSERT INTO audio_items (id,name,samples,created_ns) VALUES (?,?,?,?) ON CONFLICT(id) DO UPDATE SET name=excluded.name,samples=excluded.samples",
        -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, item.id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, item.name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, item.samples);
    sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(item.createdNs));
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    bump(Part::Audio, item.id);
}

void Catalog::deleteAudioItem(std::string const& id)
{
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db_, "DELETE FROM audio_items WHERE id=?", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    bump(Part::Audio, id);
}

std::vector<Catalog::AudioItem> Catalog::audioItems(bool madeOrder) const
{
    std::vector<AudioItem> out;
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db_, madeOrder ? "SELECT id,name,samples,created_ns FROM audio_items ORDER BY rowid" : "SELECT id,name,samples,created_ns FROM audio_items ORDER BY name",
        -1, &stmt, nullptr);
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        AudioItem item;
        item.id = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 0));
        auto const* name = sqlite3_column_text(stmt, 1);
        item.name = name != nullptr ? reinterpret_cast<char const*>(name) : "";
        item.samples = sqlite3_column_int64(stmt, 2);
        item.createdNs = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 3));
        out.push_back(std::move(item));
    }
    sqlite3_finalize(stmt);
    return out;
}

Catalog::AudioItem Catalog::audioItem(std::string const& id) const
{
    for (auto& item : audioItems())
    {
        if (item.id == id)
        {
            return item;
        }
    }
    return {};
}

void Catalog::setState(std::string const& key, std::string const& value)
{
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db_, "INSERT INTO state (key,value) VALUES (?,?) ON CONFLICT(key) DO UPDATE SET value=excluded.value", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, value.c_str(), -1, SQLITE_TRANSIENT);
    auto const result = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (result != SQLITE_DONE)
    {
        throw std::runtime_error("state " + key + " could not be stored: " + sqlite3_errmsg(db_));
    }
    std::lock_guard lock{versionMu_};
    ++versions_[static_cast<int>(Part::State)];
    ++stateVersions_[key];
}

std::string Catalog::state(std::string const& key) const
{
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db_, "SELECT value FROM state WHERE key=?", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    std::string value;
    if (sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_text(stmt, 0) != nullptr)
    {
        value = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 0));
    }
    sqlite3_finalize(stmt);
    return value;
}
} // namespace replay
