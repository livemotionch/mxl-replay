#include "sync/store.hpp"

#include "util/logging.hpp"

#include <algorithm>
#include <random>

namespace replay::sync
{
std::string makeEpoch()
{
    std::random_device device;
    static char const hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (int i = 0; i < 4; ++i)
    {
        auto value = device();
        for (int n = 0; n < 8; ++n)
        {
            out.push_back(hex[value & 0xf]);
            value >>= 4;
        }
    }
    return out;
}

std::string idJson(std::string const& id, bool numeric)
{
    return numeric ? id : "\"" + jsonEscape(id) + "\"";
}

Store::Store(std::vector<std::string> collections, Limits limits)
    : names_(std::move(collections))
    , limits_(limits)
    , epoch_(makeEpoch())
    , colls_(names_.size())
{
}

int Store::collectionIndex(std::string const& name) const
{
    for (std::size_t i = 0; i < names_.size(); ++i)
    {
        if (names_[i] == name)
        {
            return static_cast<int>(i);
        }
    }
    return -1;
}

std::string Store::listJson(std::vector<StoredItem> const& items)
{
    std::string out = "[";
    for (std::size_t i = 0; i < items.size(); ++i)
    {
        auto const& item = items[i];
        out += (i > 0 ? ",{\"id\":" : "{\"id\":") + idJson(item.id, false) + ",\"rev\":" + std::to_string(item.rev) +
               (item.body.empty() ? "" : "," + item.body) + "}";
    }
    return out + "]";
}

void Store::fill(Stored& stored, Entity const& entity, std::uint64_t rev, Stored const* previous)
{
    stored.numeric = entity.numeric;
    stored.fields.clear();
    stored.fields.reserve(entity.fields.size());
    for (auto const& field : entity.fields)
    {
        StoredField out;
        out.name = field.name;
        out.list = field.list;
        if (!field.list)
        {
            out.json = field.json;
            stored.fields.push_back(std::move(out));
            continue;
        }
        StoredField const* before = nullptr;
        if (previous != nullptr)
        {
            for (auto const& f : previous->fields)
            {
                if (f.name == field.name && f.list)
                {
                    before = &f;
                }
            }
        }
        for (auto const& item : field.items)
        {
            StoredItem stored{item.id, rev, item.body};
            if (before != nullptr)
            {
                for (auto const& old : before->items)
                {
                    if (old.id == item.id && old.body == item.body)
                    {
                        stored.rev = old.rev;
                        break;
                    }
                }
            }
            out.items.push_back(std::move(stored));
        }
        out.json = listJson(out.items);
        stored.fields.push_back(std::move(out));
    }
}

std::shared_ptr<std::string const> Store::encode(std::string const& id, Stored const& stored) const
{
    std::string out = "{\"id\":" + idJson(id, stored.numeric) + ",\"rev\":" + std::to_string(stored.rev);
    for (auto const& field : stored.fields)
    {
        out += ",\"" + jsonEscape(field.name) + "\":" + field.json;
    }
    out += '}';
    return std::make_shared<std::string const>(std::move(out));
}

void Store::reset(std::vector<CollectionState> const& state, std::string epoch)
{
    {
        std::lock_guard lock{mu_};
        epoch_ = epoch.empty() ? makeEpoch() : std::move(epoch);
        rev_ = 1;
        ++generation_;
        total_ = 0;
        ring_.clear();
        ringBytes_ = 0;
        colls_.assign(names_.size(), Coll{});
        for (auto const& collection : state)
        {
            if (collection.collection < 0 || collection.collection >= static_cast<int>(colls_.size()))
            {
                continue;
            }
            auto& coll = colls_[static_cast<std::size_t>(collection.collection)];
            for (auto const& entity : collection.entities)
            {
                Stored stored;
                stored.rev = 1;
                stored.seq = ++seq_;
                fill(stored, entity, 1, nullptr);
                stored.json = encode(entity.id, stored);
                coll.entities[entity.id] = std::move(stored);
            }
        }
    }
    notify();
}

std::shared_ptr<Batch const> Store::commit(std::vector<CollectionState> const& state, Clock::time_point now)
{
    std::shared_ptr<Batch> batch;
    {
        std::lock_guard lock{mu_};
        auto const rev = rev_ + 1;
        auto made = std::make_shared<Batch>();
        made->rev = rev;
        made->at = now;
        std::vector<std::pair<int, std::string>> ops;
        auto const head = [&](int c, std::string const& id, bool numeric, char const* op) {
            return "{\"c\":\"" + jsonEscape(names_[static_cast<std::size_t>(c)]) + "\",\"id\":" + idJson(id, numeric) + ",\"op\":\"" + op +
                   "\",\"rev\":" + std::to_string(rev);
        };
        for (auto const& collection : state)
        {
            int const c = collection.collection;
            if (c < 0 || c >= static_cast<int>(colls_.size()))
            {
                continue;
            }
            auto& coll = colls_[static_cast<std::size_t>(c)];
            std::vector<std::string> present;
            present.reserve(collection.entities.size());
            if (collection.partial)
            {
                // Only these: the given ones compared, the removed ones deleted when they are there.
                for (auto const& id : collection.removed)
                {
                    auto const it = coll.entities.find(id);
                    if (it != coll.entities.end() &&
                        std::none_of(collection.entities.begin(), collection.entities.end(), [&](Entity const& e) { return e.id == id; }))
                    {
                        ops.push_back({c, head(c, id, it->second.numeric, "del") + "}"});
                        coll.entities.erase(it);
                    }
                }
            }
            for (auto const& entity : collection.entities)
            {
                present.push_back(entity.id);
                auto it = coll.entities.find(entity.id);
                if (it == coll.entities.end())
                {
                    Stored stored;
                    stored.rev = rev;
                    stored.seq = ++seq_;
                    fill(stored, entity, rev, nullptr);
                    stored.json = encode(entity.id, stored);
                    ops.push_back({c, head(c, entity.id, entity.numeric, "put") + ",\"v\":" + *stored.json + "}"});
                    coll.entities.emplace(entity.id, std::move(stored));
                    continue;
                }
                auto& old = it->second;
                Stored next;
                next.seq = old.seq;
                fill(next, entity, rev, &old);
                bool sameShape = next.fields.size() == old.fields.size() && next.numeric == old.numeric;
                std::string set;
                for (std::size_t f = 0; sameShape && f < next.fields.size(); ++f)
                {
                    if (next.fields[f].name != old.fields[f].name)
                    {
                        sameShape = false;
                        break;
                    }
                    if (next.fields[f].json != old.fields[f].json)
                    {
                        set += (set.empty() ? "\"" : ",\"") + jsonEscape(next.fields[f].name) + "\":" + next.fields[f].json;
                    }
                }
                if (sameShape && set.empty())
                {
                    continue;
                }
                next.rev = rev;
                next.json = encode(entity.id, next);
                if (sameShape)
                {
                    ops.push_back({c, head(c, entity.id, entity.numeric, "patch") + ",\"set\":{" + set + "}}"});
                }
                else
                {
                    ops.push_back({c, head(c, entity.id, entity.numeric, "put") + ",\"v\":" + *next.json + "}"});
                }
                old = std::move(next);
            }
            if (collection.partial)
            {
                continue;
            }
            std::sort(present.begin(), present.end());
            // Gone ones, in the order they were made.
            std::vector<std::pair<std::uint64_t, std::string>> gone;
            for (auto const& [id, stored] : coll.entities)
            {
                if (!std::binary_search(present.begin(), present.end(), id))
                {
                    gone.emplace_back(stored.seq, id);
                }
            }
            std::sort(gone.begin(), gone.end());
            for (auto const& [seq, id] : gone)
            {
                auto const numeric = coll.entities[id].numeric;
                ops.push_back({c, head(c, id, numeric, "del") + "}"});
                coll.entities.erase(id);
            }
        }
        if (ops.empty())
        {
            expireLocked(now);
            return nullptr;
        }
        rev_ = rev;
        made->change = "{\"t\":\"change\",\"rev\":" + std::to_string(rev) + ",\"ops\":[";
        for (std::size_t i = 0; i < ops.size(); ++i)
        {
            if (i > 0)
            {
                made->change += ',';
            }
            made->ops.push_back({ops[i].first, made->change.size(), ops[i].second.size()});
            made->change += ops[i].second;
        }
        made->change += "]}";
        made->bytes = made->change.size();
        total_ += made->bytes;
        made->total = total_;
        ring_.push_back(made);
        ringBytes_ += made->bytes;
        expireLocked(now);
        batch = std::move(made);
    }
    notify();
    return batch;
}

void Store::expireLocked(Clock::time_point now)
{
    // The newest batch stays however large: a client at the rev before it still resumes.
    while (ring_.size() > 1 && (ring_.size() > limits_.ringBatches || ringBytes_ > limits_.ringBytes || now - ring_.front()->at > limits_.ringAge))
    {
        ringBytes_ -= ring_.front()->bytes;
        ring_.pop_front();
    }
    if (ring_.size() == 1 && now - ring_.front()->at > limits_.ringAge)
    {
        ringBytes_ -= ring_.front()->bytes;
        ring_.pop_front();
    }
}

void Store::expire(Clock::time_point now)
{
    std::lock_guard lock{mu_};
    expireLocked(now);
}

std::string Store::epoch() const
{
    std::lock_guard lock{mu_};
    return epoch_;
}

std::uint64_t Store::rev() const
{
    std::lock_guard lock{mu_};
    return rev_;
}

std::uint64_t Store::generation() const
{
    std::lock_guard lock{mu_};
    return generation_;
}

std::size_t Store::ringSize() const
{
    std::lock_guard lock{mu_};
    return ring_.size();
}

std::size_t Store::ringBytes() const
{
    std::lock_guard lock{mu_};
    return ringBytes_;
}

std::uint64_t Store::ringOldest() const
{
    std::lock_guard lock{mu_};
    return ring_.empty() ? 0 : ring_.front()->rev;
}

std::shared_ptr<Batch const> Store::batch(std::uint64_t rev) const
{
    std::lock_guard lock{mu_};
    if (ring_.empty() || rev < ring_.front()->rev || rev > ring_.back()->rev)
    {
        return nullptr;
    }
    return ring_[static_cast<std::size_t>(rev - ring_.front()->rev)];
}

std::uint64_t Store::bytesAfter(std::uint64_t rev) const
{
    std::lock_guard lock{mu_};
    if (ring_.empty() || rev >= ring_.back()->rev)
    {
        return 0;
    }
    if (rev < ring_.front()->rev)
    {
        return ring_.back()->total - (ring_.front()->total - ring_.front()->bytes);
    }
    return ring_.back()->total - ring_[static_cast<std::size_t>(rev - ring_.front()->rev)]->total;
}

std::optional<std::vector<std::shared_ptr<Batch const>>> Store::batchesAfterLocked(std::uint64_t rev) const
{
    if (rev > rev_)
    {
        return std::nullopt;
    }
    std::vector<std::shared_ptr<Batch const>> out;
    if (rev == rev_)
    {
        return out;
    }
    if (ring_.empty() || ring_.front()->rev > rev + 1)
    {
        return std::nullopt;
    }
    for (auto i = static_cast<std::size_t>(rev + 1 - ring_.front()->rev); i < ring_.size(); ++i)
    {
        out.push_back(ring_[i]);
    }
    return out;
}

std::optional<std::vector<std::shared_ptr<Batch const>>> Store::batchesAfter(std::uint64_t rev) const
{
    std::lock_guard lock{mu_};
    return batchesAfterLocked(rev);
}

Snapshot Store::snapshotLocked(Mask collections) const
{
    Snapshot out;
    out.epoch = epoch_;
    out.rev = rev_;
    out.collections.resize(colls_.size());
    for (std::size_t c = 0; c < colls_.size(); ++c)
    {
        if ((collections & (Mask{1} << c)) == 0)
        {
            continue;
        }
        std::vector<std::pair<std::uint64_t, std::shared_ptr<std::string const>>> ordered;
        ordered.reserve(colls_[c].entities.size());
        for (auto const& [id, stored] : colls_[c].entities)
        {
            ordered.emplace_back(stored.seq, stored.json);
        }
        std::sort(ordered.begin(), ordered.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
        for (auto& [seq, json] : ordered)
        {
            out.collections[c].push_back(std::move(json));
        }
    }
    return out;
}

Snapshot Store::snapshot(Mask collections) const
{
    std::lock_guard lock{mu_};
    return snapshotLocked(collections);
}

std::string Store::entity(int collection, std::string const& id) const
{
    std::lock_guard lock{mu_};
    return entityLocked(collection, id);
}

std::string Store::entityLocked(int collection, std::string const& id) const
{
    if (collection < 0 || collection >= static_cast<int>(colls_.size()))
    {
        return {};
    }
    auto const& entities = colls_[static_cast<std::size_t>(collection)].entities;
    auto const it = entities.find(id);
    return it == entities.end() ? std::string{} : *it->second.json;
}

std::optional<Store::Found> Store::findLocked(int collection, std::string const& id, std::string const& item) const
{
    if (collection < 0 || collection >= static_cast<int>(colls_.size()))
    {
        return std::nullopt;
    }
    auto const& entities = colls_[static_cast<std::size_t>(collection)].entities;
    auto const it = entities.find(id);
    if (it == entities.end())
    {
        return std::nullopt;
    }
    if (item.empty())
    {
        return Found{it->second.rev, *it->second.json};
    }
    for (auto const& field : it->second.fields)
    {
        if (!field.list)
        {
            continue;
        }
        for (auto const& stored : field.items)
        {
            if (stored.id == item)
            {
                return Found{stored.rev, listJson({stored}).substr(1, listJson({stored}).size() - 2)};
            }
        }
    }
    return std::nullopt;
}

void Store::setListener(std::function<void()> listener)
{
    std::lock_guard lock{listenerMu_};
    listener_ = std::move(listener);
}

void Store::notify()
{
    std::function<void()> listener;
    {
        std::lock_guard lock{listenerMu_};
        listener = listener_;
    }
    if (listener)
    {
        listener();
    }
}

std::string Store::stateJson(Snapshot const& snapshot, Mask collections) const
{
    std::size_t size = 2;
    for (auto const& list : snapshot.collections)
    {
        for (auto const& entity : list)
        {
            size += entity->size() + 1;
        }
    }
    std::string out;
    out.reserve(size + 16 * names_.size());
    out += '{';
    bool first = true;
    for (std::size_t c = 0; c < names_.size() && c < snapshot.collections.size(); ++c)
    {
        if ((collections & (Mask{1} << c)) == 0)
        {
            continue;
        }
        out += (first ? "\"" : ",\"") + names_[c] + "\":[";
        first = false;
        bool firstEntity = true;
        for (auto const& entity : snapshot.collections[c])
        {
            if (!firstEntity)
            {
                out += ',';
            }
            firstEntity = false;
            out += *entity;
        }
        out += ']';
    }
    out += '}';
    return out;
}

std::string Store::opsJson(std::vector<std::shared_ptr<Batch const>> const& batches, Mask mask)
{
    std::string out;
    for (auto const& batch : batches)
    {
        for (auto const& op : batch->ops)
        {
            if ((mask & (Mask{1} << op.collection)) == 0)
            {
                continue;
            }
            if (!out.empty())
            {
                out += ',';
            }
            out += batch->json(op);
        }
    }
    return out;
}
} // namespace replay::sync
