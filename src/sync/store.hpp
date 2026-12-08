#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Instance sync (SPECIFICATION.md §14.2; the stack's docs/ui-and-widgets.md §4.4): the committed state of every
// collection, its revisions and the ring of recent batches. Generic: it knows collections, entities and fields, not
// what a replay is. The engine hands it what its collections hold now; the store compares that with what it last
// committed and makes the ops (`put`, `patch` of the top-level fields that changed, `del`) of one batch.
namespace replay::sync
{
// An item of a keyed list (a playlist's entries): its id and its other fields as JSON members without braces
// ("\"clip_id\":\"clip-3\",\"speed\":0.5"). The store gives each item the rev of its own last change.
struct Item
{
    std::string id;
    std::string body;
};

// A top-level field: its JSON value, or a keyed list (`list` true, `items`).
struct Field
{
    std::string name;
    std::string json;
    bool list = false;
    std::vector<Item> items;
};

// An entity as its collection holds it now. `numeric`: the id is written as a JSON number (a channel's index).
struct Entity
{
    std::string id;
    bool numeric = false;
    std::vector<Field> fields;
};

// What a collection holds now, in the order its entities were made (the snapshot keeps that order). `partial`: only
// the entities that may have changed (the others stay as committed), and `removed` the ids that may be gone.
struct CollectionState
{
    int collection = 0;
    std::vector<Entity> entities;
    bool partial = false;
    std::vector<std::string> removed;
};

// An op of a batch: its collection and where its JSON is in the batch's `change`.
struct Op
{
    int collection = 0;
    std::size_t at = 0;
    std::size_t size = 0;
};

struct Batch
{
    std::uint64_t rev = 0;
    std::chrono::steady_clock::time_point at{};
    std::vector<Op> ops;
    // {"t":"change","rev":N,"ops":[…every op…]}: the batch's only copy of its ops.
    std::string change;
    // The bytes kept (`change`); `total`: the bytes of every batch committed up to this one (this epoch).
    std::size_t bytes = 0;
    std::uint64_t total = 0;
    [[nodiscard]] std::string_view json(Op const& op) const { return std::string_view(change).substr(op.at, op.size); }
    [[nodiscard]] std::string_view json(std::size_t i) const { return json(ops[i]); }
};

struct Limits
{
    std::chrono::milliseconds ringAge{10000};
    std::size_t ringBatches = 4096;
    std::size_t ringBytes = 8u << 20;
};

// Each collection's entities, encoded ({"id":…,"rev":…,…}), in the order they were made.
struct Snapshot
{
    std::string epoch;
    std::uint64_t rev = 0;
    std::vector<std::vector<std::shared_ptr<std::string const>>> collections;
};

// A bit per collection.
using Mask = std::uint64_t;
constexpr Mask kAll = ~Mask{0};

[[nodiscard]] std::string makeEpoch();
// A JSON id: the number as it is, else a JSON string.
[[nodiscard]] std::string idJson(std::string const& id, bool numeric);

class Store
{
public:
    using Clock = std::chrono::steady_clock;

    explicit Store(std::vector<std::string> collections, Limits limits = {});

    [[nodiscard]] std::vector<std::string> const& collections() const { return names_; }
    // -1 when unknown.
    [[nodiscard]] int collectionIndex(std::string const& name) const;
    [[nodiscard]] Limits const& limits() const { return limits_; }

    // A new epoch (`epoch` empty: a random one) at rev 1: the state given is the state as loaded, every entity at
    // rev 1, the ring empty. Collections not given are empty.
    void reset(std::vector<CollectionState> const& state, std::string epoch = {});
    // One batch: the collections given are compared with what was last committed (a collection not given did not
    // change). Null when nothing changed (no batch, no rev). Expires the ring at `now`.
    std::shared_ptr<Batch const> commit(std::vector<CollectionState> const& state, Clock::time_point now = Clock::now());
    // Drops the batches older than the ring's age.
    void expire(Clock::time_point now = Clock::now());

    [[nodiscard]] std::string epoch() const;
    [[nodiscard]] std::uint64_t rev() const;
    // Bumped by every reset (a new epoch).
    [[nodiscard]] std::uint64_t generation() const;
    [[nodiscard]] std::size_t ringSize() const;
    [[nodiscard]] std::size_t ringBytes() const;
    // The oldest rev the ring has (0: empty).
    [[nodiscard]] std::uint64_t ringOldest() const;

    // The batch of `rev`; null when the ring does not have it (gone, or not made yet).
    [[nodiscard]] std::shared_ptr<Batch const> batch(std::uint64_t rev) const;
    // The bytes of the batches after `rev` (`rev` at most the newest; the ring must still have rev + 1 when there is
    // one, else it counts the ring only).
    [[nodiscard]] std::uint64_t bytesAfter(std::uint64_t rev) const;
    // The batches after `rev` up to the newest, when the ring has every one of them (always for the newest rev).
    [[nodiscard]] std::optional<std::vector<std::shared_ptr<Batch const>>> batchesAfter(std::uint64_t rev) const;
    [[nodiscard]] Snapshot snapshot(Mask collections = kAll) const;
    // One entity encoded; empty when unknown.
    [[nodiscard]] std::string entity(int collection, std::string const& id) const;

    // The lock commits and the readers above take: hold it to read several of them at one rev (a sub's answer and
    // the attach to the batches after it).
    [[nodiscard]] std::mutex& mutex() const { return mu_; }
    // The same reads with mutex() held by the caller.
    [[nodiscard]] std::uint64_t revLocked() const { return rev_; }
    [[nodiscard]] std::string const& epochLocked() const { return epoch_; }
    [[nodiscard]] std::uint64_t generationLocked() const { return generation_; }
    [[nodiscard]] std::optional<std::vector<std::shared_ptr<Batch const>>> batchesAfterLocked(std::uint64_t rev) const;
    [[nodiscard]] Snapshot snapshotLocked(Mask collections) const;
    [[nodiscard]] std::string entityLocked(int collection, std::string const& id) const;
    // The rev and JSON of an entity, or (`item` not empty) of the item `item` of one of its keyed lists (a playlist's
    // entry, {"id","rev",…}); null when there is none. Lock held.
    struct Found
    {
        std::uint64_t rev = 0;
        std::string json;
    };
    [[nodiscard]] std::optional<Found> findLocked(int collection, std::string const& id, std::string const& item = {}) const;

    // Called after every commit and reset, without the lock (the sync hub wakes up).
    void setListener(std::function<void()> listener);

    // Encodes a snapshot: {"name":[…],…} of the collections it has.
    [[nodiscard]] std::string stateJson(Snapshot const& snapshot, Mask collections) const;
    // The ops of `batches` of the collections in `mask`, comma-separated (no brackets).
    [[nodiscard]] static std::string opsJson(std::vector<std::shared_ptr<Batch const>> const& batches, Mask mask);

private:
    struct StoredItem
    {
        std::string id;
        std::uint64_t rev = 0;
        std::string body;
    };
    struct StoredField
    {
        std::string name;
        std::string json; // as sent (a list: with each item's id and rev)
        bool list = false;
        std::vector<StoredItem> items;
    };
    struct Stored
    {
        std::uint64_t rev = 0;
        std::uint64_t seq = 0;
        bool numeric = false;
        std::vector<StoredField> fields;
        std::shared_ptr<std::string const> json;
    };
    struct Coll
    {
        std::map<std::string, Stored> entities;
    };

    static std::string listJson(std::vector<StoredItem> const& items);
    std::shared_ptr<std::string const> encode(std::string const& id, Stored const& stored) const;
    // Fills `stored` from `entity` at `rev` (items keep the rev they had in `previous` when unchanged).
    static void fill(Stored& stored, Entity const& entity, std::uint64_t rev, Stored const* previous);
    void expireLocked(Clock::time_point now);
    void notify();

    std::vector<std::string> names_;
    Limits limits_;
    mutable std::mutex mu_;
    std::string epoch_;
    std::uint64_t rev_ = 1;
    std::uint64_t generation_ = 0;
    std::uint64_t seq_ = 0;
    std::uint64_t total_ = 0;
    std::vector<Coll> colls_;
    std::deque<std::shared_ptr<Batch const>> ring_;
    std::size_t ringBytes_ = 0;
    std::mutex listenerMu_;
    std::function<void()> listener_;
};
} // namespace replay::sync
