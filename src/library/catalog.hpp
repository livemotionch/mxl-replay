#pragma once

#include "playout/shotbox.hpp"

#include <cstdint>
#include <map>
#include <set>
#include <mutex>
#include <string>
#include <vector>

struct sqlite3;

namespace replay
{
class Catalog
{
public:
    Catalog();
    ~Catalog();
    Catalog(Catalog const&) = delete;
    Catalog& operator=(Catalog const&) = delete;

    void open(std::string const& path);
    void close();

    // What changed, counted per part (instance sync compares these to know which collections to read again,
    // SPECIFICATION.md §14.2): every write bumps its part.
    enum class Part
    {
        Clips,
        Playlists,
        Audio,
        State,
    };
    [[nodiscard]] std::uint64_t version(Part part) const;
    // The ids of the clips, playlists or audio items written since the last take (sync's change capture);
    // `all`: every one may have changed.
    struct Dirty
    {
        bool all = false;
        std::set<std::string> ids;
    };
    Dirty takeDirty(Part part);

    // A transaction (a savepoint, so they nest): every write inside is kept by commit(), none without it (an
    // exception, a crash).
    class Transaction
    {
    public:
        explicit Transaction(Catalog& catalog);
        ~Transaction();
        Transaction(Transaction const&) = delete;
        Transaction& operator=(Transaction const&) = delete;
        void commit();

    private:
        Catalog& catalog_;
        std::string name_;
        bool done_ = false;
    };
    // The version of one state key (marks, tags).
    [[nodiscard]] std::uint64_t stateVersion(std::string const& key) const;

    void upsertClip(ClipRef const& clip);
    void deleteClip(std::string const& id);
    // A rendered clip's render_state ("rendering", "done"), without touching its other fields.
    void setRenderState(std::string const& id, std::string const& state);
    // Deletes the clips whose render did not finish (render_state "rendering") and returns them, oldest first.
    std::vector<ClipRef> removeUnfinishedRenders();
    // By name; `madeOrder`: in the order they were stored first.
    [[nodiscard]] std::vector<ClipRef> clips(bool madeOrder = false) const;
    [[nodiscard]] ClipRef clip(std::string const& id) const;

    struct Playlist
    {
        std::string id;
        std::string name;
        std::vector<PlaylistEntry> entries;
        // After its last entry the playlist starts again at its first (SPECIFICATION.md §7).
        bool loop = false;
        // The audio aux track (1.6.0; no source: none).
        AuxTrack aux;
    };
    // Entries without an id get a new one (nextEntryId).
    void upsertPlaylist(Playlist const& playlist);
    void deletePlaylist(std::string const& id);
    // By name; `madeOrder`: in the order they were stored first.
    [[nodiscard]] std::vector<Playlist> playlists(bool madeOrder = false) const;
    // One playlist with its entries; empty id when unknown.
    [[nodiscard]] Playlist playlist(std::string const& id) const;
    // A new entry id, "e-<n>" (SPECIFICATION.md §14.1): never one used before in this catalog.
    [[nodiscard]] std::string nextEntryId();
    // A new tag id, "tag-<n>": never one used before in this catalog, and at least `atLeast`.
    [[nodiscard]] std::string nextTagId(std::uint64_t atLeast = 1);
    // The next new entry and tag ids are at least e-<entries> and tag-<tags> (an import: the counters continue past the
    // highest id imported).
    void continueIds(std::uint64_t entries, std::uint64_t tags);

    // An audio-only library item (1.6.0): 48 kHz stereo float PCM in a file of the library.
    struct AudioItem
    {
        std::string id;
        std::string name;
        // Sample frames (per channel).
        std::int64_t samples = 0;
        std::uint64_t createdNs = 0;
    };
    void upsertAudioItem(AudioItem const& item);
    void deleteAudioItem(std::string const& id);
    [[nodiscard]] std::vector<AudioItem> audioItems(bool madeOrder = false) const;
    // Empty id when unknown.
    [[nodiscard]] AudioItem audioItem(std::string const& id) const;

    void setState(std::string const& key, std::string const& value);
    [[nodiscard]] std::string state(std::string const& key) const;

private:
    // The next `count` values of the counter kept as state `key` (from at least `atLeast`), in one write: the first.
    std::uint64_t takeSerial(std::string const& key, std::uint64_t atLeast, std::uint64_t count = 1);
    void bump(Part part, std::string const& id = {});
    std::uint64_t savepoints_ = 0;

    sqlite3* db_ = nullptr;
    mutable std::mutex versionMu_;
    std::uint64_t versions_[4] = {0, 0, 0, 0};
    std::map<std::string, std::uint64_t> stateVersions_;
    Dirty dirty_[3];
};
} // namespace replay
