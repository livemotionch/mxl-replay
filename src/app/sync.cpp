// Instance sync in the engine (SPECIFICATION.md §14): the collections as the store sees them, the motion streams'
// rows, and the batches the engine commits on its own once per sync tick.
#include "app/engine.hpp"
#include "mxl/gpu_flows.hpp"

#include "flow/cuda_flow.hpp"
#include "media/jpeg.hpp"
#include "media/picture.hpp"
#include "media/timebase.hpp"
#include "playout/transition.hpp"
#include "util/logging.hpp"
#include "version.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <unordered_map>

namespace replay
{
namespace
{
std::string str(std::string const& text)
{
    return "\"" + jsonEscape(text) + "\"";
}

char const* boolean(bool value)
{
    return value ? "true" : "false";
}

std::string num(double value)
{
    if (!std::isfinite(value))
    {
        return "null";
    }
    std::ostringstream out;
    out << std::setprecision(15) << value;
    return out.str();
}

template <typename T>
std::string integer(T value)
{
    return std::to_string(value);
}

std::string intList(std::vector<int> const& values)
{
    std::string out = "[";
    for (std::size_t i = 0; i < values.size(); ++i)
    {
        out += (i > 0 ? "," : "") + std::to_string(values[i]);
    }
    return out + "]";
}

struct Fields
{
    std::vector<sync::Field> list;
    void add(char const* name, std::string json) { list.push_back(sync::Field{name, std::move(json), false, {}}); }
};

sync::Entity entity(std::string id, bool numeric, Fields fields)
{
    return sync::Entity{std::move(id), numeric, std::move(fields.list)};
}

std::uint64_t tagPos(std::size_t index)
{
    return static_cast<std::uint64_t>(index);
}
} // namespace

namespace
{
class EngineSource final : public sync::Source
{
public:
    explicit EngineSource(Engine& engine)
        : engine_(engine)
    {
    }
    [[nodiscard]] std::string server() const override { return std::string("mxl-replay ") + REPLAY_VERSION; }
    [[nodiscard]] std::vector<sync::Stream> streams() const override { return engine_.syncStreams(); }
    sync::Capture capture(bool slow) override { return engine_.syncCapture(slow); }

private:
    Engine& engine_;
};
} // namespace

void Engine::initSync()
{
    syncStore_ = std::make_unique<sync::Store>(std::vector<std::string>{"config", "channels", "cameras", "operators", "clips", "playlists", "tags", "marks", "audio"});
    syncSource_ = std::make_unique<EngineSource>(*this);
    syncHub_ = std::make_unique<sync::Hub>(*syncStore_, *syncSource_);
    syncStore_->setListener([hub = syncHub_.get()] { hub->committed(); });
    courseChanged_.assign(channels_.size(), false);
}

std::vector<sync::Stream> Engine::syncStreams() const
{
    return {
        {"channels", 25,
            {"pos_ns", "pos_rate", "pos_min_ns", "pos_max_ns", "speed", "target_speed", "tc", "clip_left_ns", "list_left_ns", "left_rate", "mix_done",
                "aux_pos_ns", "aux_gain_db", "aux_ducked"},
            "{\"pos_ns\":{\"rate\":\"pos_rate\",\"min\":\"pos_min_ns\",\"max\":\"pos_max_ns\"},\"clip_left_ns\":{\"rate\":\"left_rate\",\"min\":0},"
            "\"list_left_ns\":{\"rate\":\"left_rate\",\"min\":0}}"},
        {"cameras", 25, {"oldest_ns", "newest_ns", "age_s"}, {}},
        {"meters", 25, {"peaks"}, {}},
        {"picks", 25, {"pos_ns", "frame_ns", "offset_ns"}, {}},
        {"stats", 1, {"frames", "dropped", "phase_missing", "protected_bytes", "disk_bytes", "segments", "buffer_s", "space_freed_bytes", "storage_exhausted"}, {}},
        {"storage", 1, {"free_bytes", "storage_bps"}, {}},
    };
}

void Engine::startSync()
{
    std::lock_guard lock{mutex_};
    if (!syncHub_->running())
    {
        syncHub_->start();
    }
}

void Engine::stopSync()
{
    if (syncHub_)
    {
        syncHub_->stop();
    }
}

std::vector<sync::Entity> Engine::syncChannels()
{
    std::vector<sync::Entity> out;
    auto const tc = [&](std::uint64_t ns) { return str(formatTimecode(ns, config_.format.rateNum, config_.format.rateDen)); };
    for (std::size_t i = 0; i < channels_.size(); ++i)
    {
        auto const index = static_cast<int>(i) + 1;
        auto& channel = channels_[i];
        auto const& cfg = config_.channelList[i];
        auto const& list = channel.playlistId.empty() ? Catalog::Playlist{} : currentPlaylist(index);
        auto const size = static_cast<int>(list.entries.size());
        std::string entry;
        std::string next;
        if (!list.id.empty())
        {
            if (!channel.entryGone && channel.playlistIndex >= 0 && channel.playlistIndex < size)
            {
                entry = list.entries[static_cast<std::size_t>(channel.playlistIndex)].id;
            }
            // The entry Next takes: as nextPlayable, with the lengths read for the plan (-1: no clip to play).
            bool const wrap = list.loop || channel.idle;
            for (int step = 1; step <= size; ++step)
            {
                int const at = channel.playlistIndex + step;
                if (at >= size && !wrap)
                {
                    break;
                }
                auto const k = static_cast<std::size_t>(((at % size) + size) % size);
                if (k < channel.planLengths.size() && channel.planLengths[k] >= 0)
                {
                    next = list.entries[k].id;
                    break;
                }
            }
        }
        auto const owner = operators_.ownerOf(cfg.index);
        Fields f;
        f.add("label", str(cfg.label));
        f.add("operator", owner == 0 ? std::string("null") : integer(owner));
        f.add("live", boolean(channel.liveMode));
        f.add("playing", boolean(channel.scheduler.playing));
        f.add("black", boolean(channel.black));
        f.add("idle", boolean(channel.idle));
        f.add("camera", integer(channel.scheduler.camera));
        f.add("shot", str(shotStateName(channel.shot.state)));
        f.add("shot_id", str(channel.shot.clipId));
        f.add("clip", str(channel.clipId));
        f.add("playlist", str(channel.playlistId));
        f.add("entry", str(entry));
        f.add("next_entry", str(next));
        f.add("playlist_loop", boolean(!list.id.empty() && list.loop));
        f.add("in_ns", integer(channel.inNs));
        f.add("out_ns", integer(channel.outNs));
        f.add("in_tc", tc(channel.inNs));
        f.add("out_tc", tc(channel.outNs));
        f.add("has_in", boolean(channel.hasIn));
        f.add("has_out", boolean(channel.hasOut));
        f.add("rate", num(channel.scheduler.rate));
        f.add("motion", str(motionName(motionOf(index))));
        f.add("audio", str(audioModeName(audioOf(index))));
        f.add("channel_motion", str(motionName(cfg.motion)));
        f.add("channel_audio", str(audioModeName(cfg.audio)));
        f.add("flow", str(flowModuleName(cfg.flow)));
        f.add("tc_mode", str(tcModeName(cfg.timecode)));
        f.add("lock", boolean(cfg.lockToFirst));
        f.add("play_on_tally", boolean(cfg.playOnTally));
        f.add("idle_playlist", str(cfg.idlePlaylist));
        f.add("tally", integer(channel.tally.numeric()));
        f.add("tally_state", channel.tally.json());
        f.add("tally_play_ns", integer(channel.tallyPlayNs));
        f.add("own_audio", boolean(channel.ownAudio));
        f.add("transition", channel.mix.active ? std::string("{\"kind\":\"") + (channel.mix.videoFrames > 0 ? "mix" : "cut") +
                                                    "\",\"frames\":" + integer(channel.mix.videoFrames) + ",\"audio_frames\":" + integer(channel.mix.audioFrames) + "}"
                                              : std::string("null"));
        // The aux track plays while the channel plays its playlist (set by the command that plays or stops it, in its batch,
        // not by the gain's ramp at the next grains).
        bool const aux = !channel.liveMode && !list.id.empty() && !list.aux.source.empty() && channel.scheduler.playing && !channel.black;
        f.add("aux_source", str(aux ? list.aux.source : std::string{}));
        out.push_back(entity(integer(index), true, std::move(f)));
    }
    return out;
}

std::vector<sync::Entity> Engine::syncCameras() const
{
    std::vector<sync::Entity> out;
    auto const now = taiNowNs();
    for (std::size_t i = 0; i < cameras_.size() && i < config_.cameras.size(); ++i)
    {
        auto const& camera = cameras_[i];
        auto const& cfg = config_.cameras[i];
        auto const routeState = [&](int phase, bool video) {
            auto const it = routes_.find(std::to_string(cfg.index) + (video ? "v" : "a") + std::to_string(phase));
            return str(it == routes_.end() ? std::string{} : it->second.state);
        };
        std::string states = "[";
        for (int phase = 1; phase <= cfg.phases; ++phase)
        {
            states += (phase > 1 ? "," : "") + routeState(phase, true);
        }
        states += "]";
        std::vector<int> on;
        for (std::size_t c = 0; c < channels_.size(); ++c)
        {
            auto const& channel = channels_[c];
            if ((channel.rendered ? channel.renderedCamera : channel.scheduler.camera) == cfg.index)
            {
                on.push_back(static_cast<int>(c) + 1);
            }
        }
        auto const newest = camera.ring.newestNs();
        Fields f;
        f.add("label", str(cfg.label));
        f.add("colour", str(cfg.colour));
        f.add("record", boolean(cfg.record));
        f.add("audio_record", boolean(cfg.audio));
        f.add("recording", boolean(cfg.record && newest != 0 && newest + 1000000000ull >= now));
        f.add("phases", integer(cfg.phases));
        f.add("hfr_factor", num(hfrFactor(cfg.index)));
        f.add("buffer_hours", num(cfg.bufferHours));
        f.add("scaled", boolean(camera.scaled));
        f.add("video_states", states);
        f.add("audio_state", routeState(1, false));
        f.add("tally", integer(camera.tally.numeric()));
        f.add("tally_state", camera.tally.json());
        f.add("on", intList(on));
        out.push_back(entity(integer(cfg.index), true, std::move(f)));
    }
    return out;
}

std::vector<sync::Entity> Engine::syncOperators() const
{
    std::vector<sync::Entity> out;
    for (auto const& op : operators_.list())
    {
        Fields f;
        f.add("label", str(op.label));
        f.add("channels", intList(op.channels));
        f.add("controlled", intList(op.controlled));
        f.add("primary", integer(op.primary()));
        f.add("multiview", std::string("{\"enabled\":") + boolean(op.multiview) + ",\"follow\":" + integer(op.primary()) + "}");
        out.push_back(entity(integer(op.index), true, std::move(f)));
    }
    return out;
}

sync::Entity Engine::syncConfig()
{
    // The render engines look at files and workers: read at most once a second.
    auto const now = std::chrono::steady_clock::now();
    if (syncEngines_.empty() || now - syncEnginesAt_ >= std::chrono::seconds(1))
    {
        std::string list = "[";
        for (auto const& engine : renderEngines())
        {
            list += (list.size() > 1 ? "," : "") + str(engine);
        }
        syncEngines_ = list + "]";
        syncEnginesAt_ = now;
    }
    bool const gpuJpeg = config_.codec == PictureCodec::Jpeg && cudaFlowAvailable();
    Fields f;
    f.add("version", str(REPLAY_VERSION));
    f.add("mxl", str(REPLAY_MXL_REVISION));
    f.add("nmos_cpp", str(REPLAY_NMOS_CPP_REVISION));
    f.add("label", str(deviceLabel(config_)));
    f.add("format", str(config_.format.token()));
    f.add("frame_ns", integer(framePeriodNs(config_.format.rateNum, config_.format.rateDen)));
    f.add("rate_num", integer(config_.format.rateNum));
    f.add("rate_den", integer(config_.format.rateDen));
    // The timecodes' clock (REPLAY_TIMEZONE): a client formats positions as the replay does.
    f.add("tc_zone", str(timecodeZone()));
    f.add("tai_utc_s", integer(timecodeTaiMinusUtcSeconds()));
    f.add("gpu", boolean(gpuInterpolate()));
    f.add("flow", str(flowModuleName(config_.flowModule)));
    f.add("preset", str(presetName(config_.preset)));
    f.add("interp_method", str(config_.bidirectional ? "bidir" : "legacy"));
    f.add("flow_modules", std::string("[\"dis-cuda\"") + (gpuJpeg && config_.offerNvof && nvofAvailable() ? ",\"nvof\"" : "") + "]");
    f.add("render_engines", syncEngines_);
    f.add("nvof_grid", integer(nvofGridSize()));
    f.add("jpeg", str(jpegRuntimeBackend()));
    f.add("codec", str(pictureCodecName(config_.codec)));
    f.add("jpeg_bit_depth", integer(jpegStorageBitDepth()));
    f.add("audio_channels", integer(config_.audioChannels));
    f.add("local_jobs", str(localJobsName(config_.localJobs)));
    f.add("preview", previewStatusJson(config_, previewStatus_ ? previewStatus_() : PreviewStatus{}, false));
    // GPU flows and the recording budget (IMPLEMENTATION_PLAN.md 83): states only; the counters are at /api/v2/gpu-flows.
    f.add("gpu_flows", gpuFlowsStatus().stateJson());
    f.add("record_capacity", recordCapacityJson(recordCapacity()));
    return entity("replay", false, std::move(f));
}

sync::Entity Engine::syncClipEntity(ClipRef const& clip) const
{
    auto const tc = [&](std::uint64_t ns) { return str(formatTimecode(ns, config_.format.rateNum, config_.format.rateDen)); };
    std::string tags = "[";
    std::size_t start = 0;
    while (start < clip.tags.size())
    {
        auto const end = std::min(clip.tags.find(',', start), clip.tags.size());
        auto const id = clip.tags.substr(start, end - start);
        if (!id.empty())
        {
            tags += (tags.size() > 1 ? "," : "") + str(id);
        }
        start = end + 1;
    }
    tags += "]";
    Fields f;
    f.add("name", str(clip.name));
    f.add("camera", integer(clip.camera));
    f.add("in_ns", integer(clip.inNs));
    f.add("out_ns", integer(clip.outNs));
    f.add("in_tc", tc(clip.inNs));
    f.add("out_tc", tc(clip.outNs));
    f.add("speed", num(clip.speed));
    f.add("motion", str(clip.motion));
    f.add("audio", str(clip.audio));
    f.add("colour", str(clip.colour));
    f.add("tags", tags);
    f.add("end", str(endActionName(clip.end)));
    f.add("library", boolean(clip.library));
    f.add("group", str(clip.groupId));
    f.add("time_scale", num(clip.timeScale));
    f.add("post_roll", boolean(clip.postRoll));
    f.add("real_duration_ns", integer(static_cast<std::uint64_t>(static_cast<double>(clip.outNs > clip.inNs ? clip.outNs - clip.inNs : 0) * clip.timeScale)));
    return entity(clip.id, false, std::move(f));
}

sync::Entity Engine::syncPlaylistEntity(Catalog::Playlist const& playlist, std::function<ClipRef const*(std::string const&)> const& clip) const
{
    sync::Field entries{"entries", {}, true, {}};
    for (auto const& entry : playlist.entries)
    {
        entries.items.push_back({entry.id, "\"clip_id\":" + str(entry.clipId) + ",\"speed\":" + num(entry.speed) + ",\"end\":" + str(endActionName(entry.end)) +
                                               ",\"auto_advance\":" + boolean(entry.autoAdvance) + "," + entryTransitionJson(entry)});
    }
    Fields f;
    f.add("name", str(playlist.name));
    f.add("loop", boolean(playlist.loop));
    f.list.push_back(std::move(entries));
    f.add("aux", auxJson(playlist.aux));
    f.add("duration_ns", integer(playlistDurationNs(playlist.entries, clip, framePeriodNs(config_.format.rateNum, config_.format.rateDen))));
    return entity(playlist.id, false, std::move(f));
}

void Engine::syncIndexPlaylist(std::string const& id, std::vector<PlaylistEntry> const* entries)
{
    // Which playlists a clip is in (a clip's change is its playlists' duration_ns).
    if (auto const it = syncClipsOfList_.find(id); it != syncClipsOfList_.end())
    {
        for (auto const& clip : it->second)
        {
            if (auto const lists = syncListsOfClip_.find(clip); lists != syncListsOfClip_.end())
            {
                lists->second.erase(id);
                if (lists->second.empty())
                {
                    syncListsOfClip_.erase(lists);
                }
            }
        }
        syncClipsOfList_.erase(it);
    }
    if (entries == nullptr)
    {
        return;
    }
    auto& clips = syncClipsOfList_[id];
    for (auto const& entry : *entries)
    {
        clips.insert(entry.clipId);
        syncListsOfClip_[entry.clipId].insert(id);
    }
}

std::vector<sync::Entity> Engine::syncTags() const
{
    std::vector<sync::Entity> out;
    auto const tags = storedTags();
    for (std::size_t i = 0; i < tags.size(); ++i)
    {
        Fields f;
        f.add("name", str(tags[i].name));
        f.add("colour", str(tags[i].colour));
        f.add("pos", integer(tagPos(i)));
        out.push_back(entity(tags[i].id, false, std::move(f)));
    }
    return out;
}

std::vector<sync::Entity> Engine::syncMarks() const
{
    std::vector<sync::Entity> out;
    for (auto const& mark : storedMarks())
    {
        Fields f;
        f.add("name", str(mark.name));
        f.add("tai_ns", integer(mark.taiNs));
        f.add("tc", str(formatTimecode(mark.taiNs, config_.format.rateNum, config_.format.rateDen)));
        f.add("camera", integer(mark.camera));
        f.add("channel", integer(mark.channel));
        f.add("created_ns", integer(mark.createdNs));
        out.push_back(entity(mark.id, false, std::move(f)));
    }
    return out;
}

std::vector<sync::Entity> Engine::syncAudio() const
{
    std::vector<sync::Entity> out;
    for (auto const& item : catalog_.audioItems(true))
    {
        Fields f;
        f.add("name", str(item.name));
        f.add("samples", integer(item.samples));
        f.add("duration_ns", integer(item.samples * 1000000000 / 48000));
        out.push_back(entity(item.id, false, std::move(f)));
    }
    return out;
}

std::vector<sync::CollectionState> Engine::syncFull()
{
    // Every collection read now, without the caches (the reset, and the tests' fresh read).
    std::vector<sync::CollectionState> out;
    out.push_back({kSyncConfig, {syncConfig()}});
    out.push_back({kSyncChannels, syncChannels()});
    out.push_back({kSyncCameras, syncCameras()});
    out.push_back({kSyncOperators, syncOperators()});
    auto const clips = catalog_.clips(true);
    std::unordered_map<std::string, ClipRef const*> byId;
    sync::CollectionState clipState{kSyncClips, {}};
    for (auto const& clip : clips)
    {
        byId.emplace(clip.id, &clip);
        clipState.entities.push_back(syncClipEntity(clip));
    }
    out.push_back(std::move(clipState));
    auto const find = [&](std::string const& id) -> ClipRef const* {
        auto const it = byId.find(id);
        return it == byId.end() ? nullptr : it->second;
    };
    sync::CollectionState listState{kSyncPlaylists, {}};
    for (auto const& playlist : catalog_.playlists(true))
    {
        listState.entities.push_back(syncPlaylistEntity(playlist, find));
    }
    out.push_back(std::move(listState));
    out.push_back({kSyncTags, syncTags()});
    out.push_back({kSyncMarks, syncMarks()});
    out.push_back({kSyncAudio, syncAudio()});
    return out;
}

std::vector<sync::CollectionState> Engine::syncState()
{
    // Incremental (SPECIFICATION.md §14.2): channels, cameras, operators and the config compared whole (a few
    // entities); of the catalog only what it marked written since the last commit (its dirty ids), read and encoded
    // again and compared with what was committed. A playlist also when a clip of it changed (duration_ns). The tag
    // and mark lists are small: read whole when written.
    std::vector<sync::CollectionState> out;
    out.push_back({kSyncConfig, {syncConfig()}});
    out.push_back({kSyncChannels, syncChannels()});
    out.push_back({kSyncCameras, syncCameras()});
    out.push_back({kSyncOperators, syncOperators()});
    auto const find = [&](std::string const& id) -> ClipRef const* {
        auto const it = syncClipCache_.find(id);
        return it == syncClipCache_.end() ? nullptr : &it->second;
    };
    auto const clipsDirty = catalog_.takeDirty(Catalog::Part::Clips);
    auto const listsDirty = catalog_.takeDirty(Catalog::Part::Playlists);
    std::set<std::string> lists = listsDirty.ids;
    if (clipsDirty.all)
    {
        syncClipCache_.clear();
        sync::CollectionState state{kSyncClips, {}};
        for (auto& clip : catalog_.clips(true))
        {
            state.entities.push_back(syncClipEntity(clip));
            syncClipCache_.emplace(clip.id, std::move(clip));
        }
        out.push_back(std::move(state));
    }
    else if (!clipsDirty.ids.empty())
    {
        sync::CollectionState state{kSyncClips, {}, true, {}};
        for (auto const& id : clipsDirty.ids)
        {
            auto clip = catalog_.clip(id);
            if (clip.id.empty())
            {
                state.removed.push_back(id);
                syncClipCache_.erase(id);
            }
            else
            {
                state.entities.push_back(syncClipEntity(clip));
                syncClipCache_[id] = std::move(clip);
            }
            if (auto const it = syncListsOfClip_.find(id); it != syncListsOfClip_.end())
            {
                lists.insert(it->second.begin(), it->second.end());
            }
        }
        out.push_back(std::move(state));
    }
    if (listsDirty.all || clipsDirty.all)
    {
        syncClipsOfList_.clear();
        syncListsOfClip_.clear();
        sync::CollectionState state{kSyncPlaylists, {}};
        for (auto const& playlist : catalog_.playlists(true))
        {
            syncIndexPlaylist(playlist.id, &playlist.entries);
            state.entities.push_back(syncPlaylistEntity(playlist, find));
        }
        out.push_back(std::move(state));
    }
    else if (!lists.empty())
    {
        sync::CollectionState state{kSyncPlaylists, {}, true, {}};
        for (auto const& id : lists)
        {
            auto const playlist = catalog_.playlist(id);
            if (playlist.id.empty())
            {
                state.removed.push_back(id);
                syncIndexPlaylist(id, nullptr);
                continue;
            }
            syncIndexPlaylist(id, &playlist.entries);
            state.entities.push_back(syncPlaylistEntity(playlist, find));
        }
        out.push_back(std::move(state));
    }
    std::array<std::uint64_t, 5> const versions{0, 0, catalog_.stateVersion("tags"), catalog_.stateVersion("marks"), 0};
    if (versions[2] != syncVersions_[2])
    {
        out.push_back({kSyncTags, syncTags()});
    }
    if (versions[3] != syncVersions_[3])
    {
        out.push_back({kSyncMarks, syncMarks()});
    }
    syncVersions_ = versions;
    auto const audioDirty = catalog_.takeDirty(Catalog::Part::Audio);
    if (audioDirty.all)
    {
        out.push_back({kSyncAudio, syncAudio()});
    }
    else if (!audioDirty.ids.empty())
    {
        sync::CollectionState state{kSyncAudio, {}, true, {}};
        for (auto const& id : audioDirty.ids)
        {
            auto const item = catalog_.audioItem(id);
            if (item.id.empty())
            {
                state.removed.push_back(id);
                continue;
            }
            Fields f;
            f.add("name", str(item.name));
            f.add("samples", integer(item.samples));
            f.add("duration_ns", integer(item.samples * 1000000000 / 48000));
            state.entities.push_back(entity(item.id, false, std::move(f)));
        }
        out.push_back(std::move(state));
    }
    return out;
}

void Engine::resetSync()
{
    std::lock_guard lock{mutex_};
    // What was marked before is in the full read.
    for (auto const part : {Catalog::Part::Clips, Catalog::Part::Playlists, Catalog::Part::Audio})
    {
        (void)catalog_.takeDirty(part);
    }
    syncVersions_ = {0, 0, catalog_.stateVersion("tags"), catalog_.stateVersion("marks"), 0};
    syncClipCache_.clear();
    syncClipsOfList_.clear();
    syncListsOfClip_.clear();
    if (bufferReady_)
    {
        for (auto& clip : catalog_.clips(true))
        {
            syncClipCache_.emplace(clip.id, std::move(clip));
        }
        for (auto const& playlist : catalog_.playlists(true))
        {
            syncIndexPlaylist(playlist.id, &playlist.entries);
        }
    }
    syncStore_->reset(bufferReady_ ? syncFull() : std::vector<sync::CollectionState>{});
    courseChanged_.assign(channels_.size(), false);
}

Engine::Written Engine::commitSync()
{
    std::lock_guard lock{mutex_};
    if (bufferReady_)
    {
        syncStore_->commit(syncState());
    }
    std::lock_guard storeLock{syncStore_->mutex()};
    return {syncStore_->epochLocked(), syncStore_->revLocked()};
}

void Engine::courseChanged(int channel)
{
    std::lock_guard lock{mutex_};
    if (channel >= 1 && channel <= static_cast<int>(courseChanged_.size()))
    {
        courseChanged_[static_cast<std::size_t>(channel - 1)] = true;
        if (syncHub_ && syncHub_->running())
        {
            syncHub_->courseChanged();
        }
    }
}

std::vector<std::vector<sync::Row>> Engine::syncRows(bool slow, std::uint64_t stampNs)
{
    // A grain's values are advanced to the stamp only when it is at most this far from it.
    constexpr std::int64_t kAdvanceMaxNs = 100'000'000;
    std::vector<std::vector<sync::Row>> rows(6);
    auto const nsOrNull = [](std::int64_t ns) { return ns < 0 ? std::string("null") : std::to_string(ns); };
    double firstRate = 1;
    // The first channel's bounds (as JSON) and position bounds: a channel locked to it takes its position, so its bounds.
    std::string firstMin = "null";
    std::string firstMax = "null";
    // channels
    for (std::size_t i = 0; i < channels_.size(); ++i)
    {
        auto const index = static_cast<int>(i) + 1;
        auto& channel = channels_[i];
        auto const& scheduler = channel.scheduler;
        auto const& list = channel.playlistId.empty() ? Catalog::Playlist{} : currentPlaylist(index);
        std::int64_t clipLeft = -1;
        std::int64_t const listLeft = list.id.empty() ? countdowns(channel, list, std::vector<std::int64_t>{}, clipLeft)
                                                      : countdowns(channel, list, channel.planLengths, clipLeft);
        bool const ended = channel.shot.state == ShotState::Ended;
        bool const moving = scheduler.playing && !ended && !channel.black;
        // A channel locked to the first takes its position every grain (render): it moves as the first does.
        bool const locked = i > 0 && config_.channelList[i].lockToFirst && !channel.liveMode && !channel.black;
        double const rate = locked ? firstRate : channel.black ? 0.0 : channel.liveMode ? 1.0 : moving ? scheduler.speed * scheduler.rate : 0.0;
        if (i == 0)
        {
            firstRate = rate;
        }
        bool const onClip = !channel.liveMode && !channel.clipId.empty() && !locked;
        std::string maxNs = "null";
        std::string minNs = "null";
        if (onClip && moving && channel.hasOut && scheduler.speed > 0 && scheduler.positionNs <= static_cast<std::int64_t>(channel.outNs))
        {
            // Where a forward play stops: OUT, unless it plays on past it (post-roll).
            if (!postRolls(index, planClipEnd(channel, list)))
            {
                maxNs = std::to_string(channel.outNs);
            }
        }
        if (onClip && moving && channel.hasIn && scheduler.speed < 0 && scheduler.positionNs >= static_cast<std::int64_t>(channel.inNs))
        {
            // Where a backward play stops (render pauses it at IN).
            minNs = std::to_string(channel.inNs);
        }
        if (i == 0)
        {
            firstMin = minNs;
            firstMax = maxNs;
        }
        else if (locked)
        {
            minNs = firstMin;
            maxNs = firstMax;
        }
        bool const counting = onClip && moving && channel.hasOut && scheduler.targetSpeed > 0 && clipLeft > 0;
        // The values are those of the last grain, at its output time; the row is stamped with the tick's time. Advanced
        // to it, so a client extrapolating from (tai_ns, pos_ns, pos_rate) shows what the output shows (§14.5).
        // Only from a grain within kAdvanceMaxNs of the stamp: a playout that stalled (or none) is not extrapolated.
        std::int64_t dt = channel.grainNs == 0 || stampNs == 0 ? 0 : static_cast<std::int64_t>(stampNs) - static_cast<std::int64_t>(channel.grainNs);
        if (dt > kAdvanceMaxNs || dt < -kAdvanceMaxNs)
        {
            dt = 0;
        }
        std::int64_t position = scheduler.positionNs + static_cast<std::int64_t>(std::llround(rate * static_cast<double>(dt)));
        if (maxNs != "null")
        {
            position = std::min<std::int64_t>(position, std::stoll(maxNs));
        }
        if (minNs != "null")
        {
            position = std::max<std::int64_t>(position, std::stoll(minNs));
        }
        if (counting)
        {
            clipLeft = std::max<std::int64_t>(0, clipLeft - dt);
        }
        std::int64_t listLeftNow = listLeft;
        if (counting && listLeftNow >= 0)
        {
            listLeftNow = std::max<std::int64_t>(0, listLeftNow - dt);
        }
        bool const aux = !channel.auxPlaylist.empty() && channel.auxRun > 0 && !channel.aux.source.empty();
        std::string row = "[" + std::to_string(index) + "," + std::to_string(position) + "," + num(rate) + "," + minNs + "," + maxNs + "," +
                          num(scheduler.speed) + "," + num(scheduler.targetSpeed) + "," + str(channel.timecode) + "," + nsOrNull(clipLeft) + "," +
                          nsOrNull(listLeftNow) + "," + (counting ? "-1" : "0") + "," + (channel.mix.active ? std::to_string(channel.mix.done) : "null") + ",";
        if (aux)
        {
            row += std::to_string(channel.auxPosition * 1000000000 / 48000) + "," + num(std::round(channel.auxGainDb * 10) / 10) + "," +
                   boolean(channel.duck.db < -0.05);
        }
        else
        {
            row += "null,null,null";
        }
        rows[0].push_back({std::to_string(index), row + "]"});
    }
    // cameras, stats
    auto const now = taiNowNs();
    for (std::size_t i = 0; i < cameras_.size() && i < config_.cameras.size(); ++i)
    {
        auto const& camera = cameras_[i];
        auto const index = std::to_string(config_.cameras[i].index);
        auto const newest = camera.ring.newestNs();
        auto const last = std::max(newest, startedNs_);
        double const age = now > last ? static_cast<double>(now - last) / 1e9 : 0.0;
        rows[1].push_back({index, "[" + index + "," + std::to_string(camera.ring.oldestNs()) + "," + std::to_string(newest) + "," + num(std::round(age * 1000) / 1000) + "]"});
    }
    // The 1/s streams (stats, storage): read on the tick they go with (`slow`); between, the rows read then.
    if (syncSlowRows_.empty() || slow)
    {
        syncSlowRows_.assign(2, {});
        for (std::size_t i = 0; i < cameras_.size() && i < config_.cameras.size(); ++i)
        {
            auto const& camera = cameras_[i];
            auto const index = std::to_string(config_.cameras[i].index);
            syncSlowRows_[0].push_back({index, "[" + index + "," + std::to_string(camera.ring.size()) + "," + std::to_string(camera.dropped) + "," +
                                                   std::to_string(camera.phaseMissing) + "," + std::to_string(camera.ring.protectedBytes()) + "," +
                                                   std::to_string(camera.ring.diskBytes()) + "," + std::to_string(camera.ring.segmentCount()) + "," +
                                                   num(std::round(camera.ring.bufferSeconds())) + "," + std::to_string(camera.ring.spaceFreedBytes()) + "," +
                                                   boolean(camera.ring.spaceExhausted()) + "]"});
        }
        syncSlowRows_[1].push_back({"replay", "[\"replay\"," + std::to_string(freeBytes()) + "," + num(storageBps_) + "]"});
    }
    rows[4] = syncSlowRows_[0];
    rows[5] = syncSlowRows_[1];
    // meters: channels, cameras, then each operator's picks
    for (std::size_t i = 0; i < channels_.size(); ++i)
    {
        auto const id = "channel:" + std::to_string(i + 1);
        rows[2].push_back({id, "[" + str(id) + "," + meterJson(channels_[i].meter, channels_[i].meterNs) + "]"});
    }
    for (std::size_t i = 0; i < cameras_.size() && i < config_.cameras.size(); ++i)
    {
        auto const id = "camera:" + std::to_string(config_.cameras[i].index);
        rows[2].push_back({id, "[" + str(id) + "," + meterJson(cameras_[i].meter, cameras_[i].meterNs) + "]"});
    }
    for (auto const& op : operators_.list())
    {
        if (op.primary() < 1 || op.primary() > static_cast<int>(channels_.size()))
        {
            continue;
        }
        auto const& primary = channels_[static_cast<std::size_t>(op.primary() - 1)];
        std::uint64_t position = 0;
        auto const tiles = multiviewPickOf(op, position);
        for (auto const& tile : tiles)
        {
            auto const key = std::to_string(op.index) + ":" + std::to_string(tile.camera);
            rows[3].push_back({key, "[" + str(key) + "," + std::to_string(position) + "," + (tile.found ? std::to_string(tile.frameNs) : "null") + "," +
                                        (tile.found ? std::to_string(tile.offsetNs) : "null") + "]"});
            auto const i = static_cast<std::size_t>(tile.camera - 1);
            if (tile.camera < 1 || i >= cameras_.size())
            {
                continue;
            }
            auto const& camera = cameras_[i];
            auto const peaks = primary.liveMode ? meterJson(camera.meter, camera.meterNs)
                               : i < primary.pickMeters.size() ? meterJson(primary.pickMeters[i], primary.pickMetersNs)
                                                                : meterJson(PeakMeter{}, 0);
            rows[2].push_back({"pick:" + key, "[" + str("pick:" + key) + "," + peaks + "]"});
        }
    }
    return rows;
}

sync::Capture Engine::syncCapture(bool slow)
{
    std::lock_guard lock{mutex_};
    sync::Capture capture;
    if (!bufferReady_)
    {
        capture.rev = syncStore_->rev();
        capture.taiNs = taiNowNs();
        capture.rows.resize(6);
        return capture;
    }
    syncStore_->commit(syncState());
    capture.rev = syncStore_->rev();
    capture.taiNs = taiNowNs();
    capture.rows = syncRows(slow, capture.taiNs);
    // The channels locked to the first change course with it.
    if (!courseChanged_.empty() && courseChanged_[0])
    {
        for (std::size_t i = 1; i < courseChanged_.size() && i < config_.channelList.size(); ++i)
        {
            if (config_.channelList[i].lockToFirst)
            {
                courseChanged_[i] = true;
            }
        }
    }
    for (std::size_t i = 0; i < courseChanged_.size(); ++i)
    {
        if (!courseChanged_[i])
        {
            continue;
        }
        courseChanged_[i] = false;
        int const channel = static_cast<int>(i) + 1;
        capture.oot.emplace_back(0, std::to_string(channel));
        for (auto const& op : operators_.list())
        {
            if (op.primary() != channel)
            {
                continue;
            }
            for (auto const& row : capture.rows[3])
            {
                if (row.id.rfind(std::to_string(op.index) + ":", 0) == 0)
                {
                    capture.oot.emplace_back(3, row.id);
                }
            }
        }
    }
    return capture;
}

std::string Engine::syncStateJson(sync::Mask collections, std::vector<bool> const& motion)
{
    std::lock_guard lock{mutex_};
    if (bufferReady_)
    {
        syncStore_->commit(syncState());
    }
    auto const snapshot = syncStore_->snapshot(collections);
    auto const stamp = taiNowNs();
    std::string out = "{\"proto\":1,\"epoch\":" + str(snapshot.epoch) + ",\"rev\":" + std::to_string(snapshot.rev) + ",\"tai_ns\":" + std::to_string(stamp) +
                      ",\"state\":" + syncStore_->stateJson(snapshot, collections);
    if (std::any_of(motion.begin(), motion.end(), [](bool b) { return b; }))
    {
        sync::Capture capture;
        capture.rows = bufferReady_ ? syncRows(true, stamp) : std::vector<std::vector<sync::Row>>(6);
        out += ",\"motion\":" + sync::Hub::motionJson(syncStreams(), capture, motion);
    }
    return out + "}";
}

std::string Engine::syncFreshStateJson()
{
    std::lock_guard lock{mutex_};
    sync::Store scratch(syncStore_->collections());
    scratch.reset(syncFull());
    return scratch.stateJson(scratch.snapshot(sync::kAll), sync::kAll);
}
} // namespace replay
