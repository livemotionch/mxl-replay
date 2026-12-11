// The v2 commands (SPECIFICATION.md §14.8) and what the engine does on them (§14.9): one command per user action, the
// consequences here, the same for every client, in the command's batch (the API runs each in Engine::syncWrite).
#include "app/engine.hpp"

#include "library/tags.hpp"
#include "util/json.hpp"
#include "util/logging.hpp"

#include <algorithm>
#include <cmath>

namespace replay
{
namespace
{
// IN and OUT on a loaded clip edit it when both are within this of its range (§14.9).
constexpr std::uint64_t kNearClipNs = 10'000'000'000ull;

std::string jq(std::string const& text)
{
    return "\"" + jsonEscape(text) + "\"";
}

std::string number(double value)
{
    std::string out = std::to_string(value);
    // "0.500000" → "0.5"
    if (out.find('.') != std::string::npos)
    {
        while (!out.empty() && out.back() == '0')
        {
            out.pop_back();
        }
        if (!out.empty() && out.back() == '.')
        {
            out.pop_back();
        }
    }
    return out;
}

std::vector<std::string> splitTagIds(std::string const& ids)
{
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start < ids.size())
    {
        auto const end = std::min(ids.find(',', start), ids.size());
        auto id = ids.substr(start, end - start);
        id.erase(0, id.find_first_not_of(' '));
        id.erase(id.find_last_not_of(' ') + 1);
        if (!id.empty())
        {
            out.push_back(std::move(id));
        }
        start = end + 1;
    }
    return out;
}

std::string joinTagIds(std::vector<std::string> const& ids)
{
    std::string out;
    for (auto const& id : ids)
    {
        out += (out.empty() ? "" : ",") + id;
    }
    return out;
}

int entryIndex(Catalog::Playlist const& list, std::string const& id)
{
    for (std::size_t i = 0; i < list.entries.size(); ++i)
    {
        if (list.entries[i].id == id)
        {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// The fields of an entry that change how it plays (a cued shot of it is cued again, §14.9).
bool playsDifferently(PlaylistEntry const& a, PlaylistEntry const& b)
{
    return a.clipId != b.clipId || a.speed != b.speed || a.end != b.end || a.transition != b.transition || a.transitionFrames != b.transitionFrames ||
           a.audioFrames != b.audioFrames || a.ownAudio != b.ownAudio;
}

bool playsDifferently(ClipRef const& a, ClipRef const& b)
{
    return a.inNs != b.inNs || a.outNs != b.outNs || a.camera != b.camera || a.speed != b.speed || a.end != b.end || a.motion != b.motion ||
           a.audio != b.audio || a.postRoll != b.postRoll;
}

std::uint64_t distance(std::uint64_t a, std::uint64_t b)
{
    return a > b ? a - b : b - a;
}
} // namespace

bool Engine::asCued(ChannelRuntime const& runtime, ClipRef const& clip, PlaylistEntry const* entry)
{
    return !runtime.liveMode && !runtime.black && !runtime.scheduler.playing && runtime.shot.state == ShotState::Cued && runtime.hasIn &&
           runtime.hasOut && runtime.inNs == clip.inNs && runtime.outNs == clip.outNs && runtime.scheduler.camera == clip.camera &&
           runtime.scheduler.positionNs == static_cast<std::int64_t>(clip.inNs) &&
           runtime.scheduler.targetSpeed == (entry != nullptr ? entry->speed : clip.speed);
}

bool Engine::reloadEnded(int channel)
{
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    if (runtime.liveMode || runtime.shot.state != ShotState::Ended || runtime.clipId.empty())
    {
        return false;
    }
    auto const list = runtime.playlistId.empty() || runtime.entryGone ? Catalog::Playlist{} : catalog_.playlist(runtime.playlistId);
    if (!list.id.empty() && runtime.playlistIndex >= 0 && runtime.playlistIndex < static_cast<int>(list.entries.size()))
    {
        playPlaylist(channel, list.id, true, runtime.playlistIndex);
        return true;
    }
    auto const clip = catalog_.clip(runtime.clipId);
    if (clip.id.empty())
    {
        return false;
    }
    cueClip(channel, clip, nullptr);
    runtime.auxRestart = true;
    return true;
}

Engine::Answer Engine::failed(std::string code, std::string message, std::string current)
{
    Answer answer;
    answer.code = std::move(code);
    answer.message = std::move(message);
    answer.current = std::move(current);
    return answer;
}

std::optional<std::pair<std::uint64_t, std::string>> Engine::syncFind(int collection, std::string const& id, std::string const& item)
{
    std::lock_guard lock{mutex_};
    // What clients can have seen: the engine's own changes are committed first.
    (void)commitSync();
    std::lock_guard storeLock{syncStore_->mutex()};
    auto const found = syncStore_->findLocked(collection, id, item);
    if (!found)
    {
        return std::nullopt;
    }
    return std::make_pair(found->rev, found->json);
}

void Engine::recueAfterEdit(std::set<std::string> const& clips, std::set<std::string> const& entries, int except)
{
    for (std::size_t i = 0; i < channels_.size(); ++i)
    {
        int const index = static_cast<int>(i) + 1;
        auto& runtime = channels_[i];
        if (index == except || runtime.liveMode || runtime.shot.state != ShotState::Cued || runtime.clipId.empty())
        {
            continue;
        }
        if (!runtime.playlistId.empty())
        {
            if (runtime.entryGone)
            {
                continue; // no entry: never cued again (§14.9)
            }
            auto const list = catalog_.playlist(runtime.playlistId);
            if (runtime.playlistIndex < 0 || runtime.playlistIndex >= static_cast<int>(list.entries.size()))
            {
                continue;
            }
            auto const& entry = list.entries[static_cast<std::size_t>(runtime.playlistIndex)];
            if (entries.count(entry.id) == 0 && clips.count(entry.clipId) == 0)
            {
                continue;
            }
            auto const clip = catalog_.clip(entry.clipId);
            if (clip.id.empty())
            {
                continue;
            }
            cueClip(index, clip, &entry);
        }
        else
        {
            if (clips.count(runtime.clipId) == 0)
            {
                continue;
            }
            auto const clip = catalog_.clip(runtime.clipId);
            if (clip.id.empty())
            {
                continue;
            }
            cueClip(index, clip, nullptr);
        }
        runtime.scheduler.playing = false;
        runtime.shot.state = ShotState::Cued;
        courseChanged(index);
    }
}

Engine::Answer Engine::cueShot(int channel, std::string const& clipId, std::string const& playlistId, std::string const& entryId, bool play)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return failed("not_found", "unknown channel");
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    Answer answer;
    if (!clipId.empty())
    {
        auto const clip = catalog_.clip(clipId);
        if (clip.id.empty())
        {
            return failed("not_found", "unknown clip " + clipId);
        }
        // A cue changes nothing only when the channel is as this cue would leave it (cued at IN with the clip's marks,
        // camera and speed); any jog, angle, mark or fader move since: loaded again.
        bool const same = runtime.clipId == clip.id && runtime.playlistId.empty() && asCued(runtime, clip, nullptr);
        if (!(same && !play))
        {
            runtime.playlistId.clear();
            runtime.playlistIndex = -1;
            cueClip(channel, clip, nullptr);
            runtime.auxRestart = true;
            runtime.scheduler.playing = play;
            runtime.shot.clipId = clip.id;
            runtime.shot.state = play ? ShotState::Playing : ShotState::Cued;
            courseChanged(channel);
        }
    }
    else
    {
        auto const list = catalog_.playlist(playlistId);
        if (list.id.empty())
        {
            return failed("not_found", "unknown playlist " + playlistId);
        }
        int index = -1;
        if (!entryId.empty())
        {
            index = entryIndex(list, entryId);
            if (index < 0)
            {
                return failed("not_found", "unknown entry " + entryId);
            }
            // An entry cued on purpose plays even when it is skipped; its clip must be there.
            if (catalog_.clip(list.entries[static_cast<std::size_t>(index)].clipId).id.empty())
            {
                return failed("empty", "the entry's clip is gone");
            }
        }
        else
        {
            for (std::size_t i = 0; i < list.entries.size() && index < 0; ++i)
            {
                if (!list.entries[i].skip && !catalog_.clip(list.entries[i].clipId).id.empty())
                {
                    index = static_cast<int>(i);
                }
            }
            if (index < 0)
            {
                return failed("empty", "the playlist has no clip to play");
            }
        }
        auto const& entry = list.entries[static_cast<std::size_t>(index)];
        bool const same = runtime.playlistId == list.id && !runtime.entryGone && runtime.playlistIndex == index && runtime.clipId == entry.clipId &&
                          asCued(runtime, catalog_.clip(entry.clipId), &entry);
        if (!(same && !play))
        {
            playPlaylist(channel, list.id, play, index);
        }
    }
    answer.add("shot", jq(shotStateName(runtime.shot.state)));
    return answer;
}

Engine::Answer Engine::setSpeedV2(int channel, double speed, bool play)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return failed("not_found", "unknown channel");
    }
    courseChanged(channel);
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    runtime.scheduler.setTargetSpeed(speed, config_.rampFrames);
    if (runtime.liveMode)
    {
        // Below 100 % a live channel leaves live and plays from the live picture, ramping from 100 %.
        if (speed < 1.0)
        {
            // From the live picture of the next grain, also when no grain came since live.
            followLive(runtime);
            runtime.liveMode = false;
            runtime.black = false;
            runtime.idle = false;
            runtime.scheduler.playing = true;
            runtime.shot.state = ShotState::Playing;
        }
    }
    else if (play && speed > 0 && !runtime.scheduler.playing)
    {
        // The fader's first move plays a cued, paused or ended channel (an LSM's lever). An ended shot with its clip
        // plays again from IN (as play of it): at OUT it would end again at once.
        if (reloadEnded(channel))
        {
            runtime.scheduler.setTargetSpeed(speed, config_.rampFrames);
        }
        runtime.black = false;
        runtime.scheduler.playing = true;
        runtime.shot.state = ShotState::Playing;
    }
    return {};
}

Engine::Answer Engine::marksV2(int channel, std::string const& which, bool editClip, bool force)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return failed("not_found", "unknown channel");
    }
    if (which == "in")
    {
        markIn(channel);
    }
    else if (which == "out")
    {
        markOut(channel);
    }
    else if (which == "clear-in")
    {
        clearIn(channel);
    }
    else if (which == "clear-out")
    {
        clearOut(channel);
    }
    else if (which == "goto-in")
    {
        gotoIn(channel);
    }
    else if (which == "goto-out")
    {
        gotoOut(channel);
    }
    else
    {
        return failed("bad_request", "which must be in, out, clear-in, clear-out, goto-in or goto-out");
    }
    Answer mark;
    mark.add("did", "\"mark\"");
    if (!editClip || (which != "in" && which != "out"))
    {
        return mark;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    auto const clip = runtime.liveMode || runtime.clipId.empty() ? ClipRef{} : catalog_.clip(runtime.clipId);
    auto const near = [&](std::uint64_t ns) { return ns + kNearClipNs >= clip.inNs && ns <= clip.outNs + kNearClipNs; };
    if (!clip.id.empty() && runtime.hasIn && runtime.hasOut && runtime.outNs > runtime.inNs && near(runtime.inNs) && near(runtime.outNs))
    {
        // The loaded clip takes the marks as its range (every playlist with it plays the new range).
        auto const half = static_cast<std::uint64_t>(runtime.scheduler.framePeriodNs / 2);
        if (distance(runtime.inNs, clip.inNs) <= half && distance(runtime.outNs, clip.outNs) <= half)
        {
            return mark;
        }
        auto edited = clip;
        edited.inNs = runtime.inNs;
        edited.outNs = runtime.outNs;
        switch (updateClip(edited, force))
        {
        case ClipEdit::Ok:
            break;
        case ClipEdit::Unknown:
            return failed("not_found", "unknown clip");
        case ClipEdit::NoFrame:
            return failed("no_frame", "no recorded frame at the new IN or OUT");
        case ClipEdit::OutBeforeIn:
            return failed("no_marks", "OUT is before IN once both are on recorded frames");
        case ClipEdit::OverCap:
            return failed("protect_cap", "protected ranges exceed " + std::to_string(config_.protectMaxPct) + "% of storage; again with force");
        }
        // This channel stays where the operator is; others cued on the clip follow.
        recueAfterEdit({clip.id}, {}, channel);
        Answer trim;
        trim.add("did", "\"trim\"").add("clip_id", jq(clip.id));
        return trim;
    }
    if (which == "out" && runtime.hasIn)
    {
        if (!runtime.hasOut || runtime.outNs <= runtime.inNs)
        {
            mark.add("reason", "\"OUT is not after IN\"");
            return mark;
        }
        ClipRequest request;
        request.channel = channel;
        request.force = force;
        auto made = createClipV2(request);
        if (!made.ok())
        {
            return made;
        }
        Answer created;
        created.add("did", "\"new\"");
        for (auto const& [name, value] : made.members)
        {
            if (name == "id")
            {
                created.add("clip_id", value);
            }
        }
        return created;
    }
    return mark;
}

Engine::Answer Engine::angleV2(int channel, int camera, bool editClip, bool force)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return failed("not_found", "unknown channel");
    }
    if (camera < 1 || camera > static_cast<int>(cameras_.size()))
    {
        return failed("bad_request", "camera must be between 1 and " + std::to_string(cameras_.size()));
    }
    setAngle(channel, camera);
    if (!editClip)
    {
        return {};
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    auto const clip = runtime.liveMode || runtime.clipId.empty() ? ClipRef{} : catalog_.clip(runtime.clipId);
    auto const near = [&](std::uint64_t ns) { return ns + kNearClipNs >= clip.inNs && ns <= clip.outNs + kNearClipNs; };
    if (clip.id.empty() || clip.camera == kLibraryCamera || clip.camera == camera || !runtime.hasIn || !runtime.hasOut || !near(runtime.inNs) ||
        !near(runtime.outNs))
    {
        return {};
    }
    // The same range on that angle.
    auto edited = clip;
    edited.camera = camera;
    switch (updateClip(edited, force))
    {
    case ClipEdit::Ok:
        break;
    case ClipEdit::Unknown:
        return failed("not_found", "unknown clip");
    case ClipEdit::NoFrame:
    case ClipEdit::OutBeforeIn:
        return failed("no_frame", "no recorded frame at the clip's IN or OUT on camera " + std::to_string(camera));
    case ClipEdit::OverCap:
        return failed("protect_cap", "protected ranges exceed " + std::to_string(config_.protectMaxPct) + "% of storage; again with force");
    }
    recueAfterEdit({clip.id}, {}, channel);
    Answer answer;
    answer.add("clip_id", jq(clip.id));
    return answer;
}

Engine::Answer Engine::gotoMark(int channel, std::string const& markId)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return failed("not_found", "unknown channel");
    }
    Mark mark;
    for (auto const& m : storedMarks())
    {
        if (m.id == markId)
        {
            mark = m;
        }
    }
    if (mark.id.empty())
    {
        return failed("not_found", "unknown mark " + markId);
    }
    auto const* ring = ringOf(mark.camera);
    if (ring == nullptr || ring->oldestNs() == 0 || mark.taiNs < ring->oldestNs())
    {
        return failed("gone", "the mark is no longer in the buffer");
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    if (!runtime.liveMode)
    {
        letGo(runtime); // as uncue
    }
    runtime.liveMode = false;
    runtime.black = false;
    runtime.idle = false;
    runtime.mix.active = false;
    runtime.scheduler.playing = false;
    runtime.scheduler.camera = mark.camera;
    runtime.scheduler.positionNs = static_cast<std::int64_t>(mark.taiNs);
    runtime.shot.state = ShotState::Paused;
    showCamera(runtime);
    courseChanged(channel);
    return {};
}

Engine::Answer Engine::saveSpeed(int channel)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return failed("not_found", "unknown channel");
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    if (runtime.liveMode || runtime.clipId.empty())
    {
        return failed("empty", "no clip loaded");
    }
    double const speed = std::clamp(std::round(std::fabs(runtime.scheduler.targetSpeed) * 100.0) / 100.0, kMinClipSpeed, kMaxClipSpeed);
    Answer answer;
    if (!runtime.playlistId.empty() && !runtime.entryGone)
    {
        auto list = catalog_.playlist(runtime.playlistId);
        if (runtime.playlistIndex >= 0 && runtime.playlistIndex < static_cast<int>(list.entries.size()))
        {
            auto& entry = list.entries[static_cast<std::size_t>(runtime.playlistIndex)];
            auto const entryId = entry.id;
            bool const changed = entry.speed != speed;
            entry.speed = speed;
            if (changed)
            {
                updatePlaylist(list);
                recueAfterEdit({}, {entryId}, 0);
            }
            answer.add("playlist_id", jq(list.id)).add("entry_id", jq(entryId)).add("speed", number(speed));
            return answer;
        }
    }
    auto clip = catalog_.clip(runtime.clipId);
    if (clip.id.empty())
    {
        return failed("empty", "the loaded clip is gone");
    }
    if (clip.speed != speed)
    {
        clip.speed = speed;
        (void)updateClip(clip, true);
        recueAfterEdit({clip.id}, {}, 0);
    }
    answer.add("clip_id", jq(clip.id)).add("speed", number(speed));
    return answer;
}

Engine::Answer Engine::createClipV2(ClipRequest const& request)
{
    std::lock_guard lock{mutex_};
    if (request.channel < 1 || request.channel > static_cast<int>(channels_.size()))
    {
        return failed("not_found", "unknown channel");
    }
    auto const& tags = storedTags();
    for (auto const& id : request.tagIds)
    {
        if (std::none_of(tags.begin(), tags.end(), [&](Tag const& t) { return t.id == id; }))
        {
            return failed("not_found", "unknown tag " + id);
        }
    }
    std::vector<std::string> unique;
    for (auto const& id : request.tagIds)
    {
        if (std::find(unique.begin(), unique.end(), id) == unique.end())
        {
            unique.push_back(id);
        }
    }
    auto& runtime = channels_[static_cast<std::size_t>(request.channel - 1)];
    if (!runtime.hasIn || !runtime.hasOut || runtime.outNs <= runtime.inNs)
    {
        return failed("no_marks", "mark IN and OUT first (OUT after IN)");
    }
    std::string error;
    std::vector<std::string> made;
    createClip(request.channel, request.name, request.allAngles, request.force, error, request.colour, joinTagIds(unique), request.angles, request.postRoll, &made);
    if (made.empty())
    {
        return failed(error.rfind("protected ranges", 0) == 0 ? "protect_cap" : "bad_request", error);
    }
    // `id`: the clip of the channel's camera when it is among them, else the first made.
    std::string id = made.front();
    for (auto const& each : made)
    {
        if (catalog_.clip(each).camera == runtime.scheduler.camera)
        {
            id = each;
            break;
        }
    }
    // A clip from IN and OUT lets go of the marks on a channel not live without a clip or playlist (§14.9).
    if (!request.keepMarks && !runtime.liveMode && runtime.clipId.empty() && runtime.playlistId.empty())
    {
        clearMarks(runtime);
    }
    std::string ids = "[";
    for (auto const& each : made)
    {
        ids += (ids.size() > 1 ? "," : "") + jq(each);
    }
    Answer answer;
    answer.status = 201;
    answer.add("id", jq(id)).add("ids", ids + "]");
    return answer;
}

Engine::Answer Engine::patchClipV2(ClipRef const& edited, bool force)
{
    std::lock_guard lock{mutex_};
    auto const before = catalog_.clip(edited.id);
    if (before.id.empty())
    {
        return failed("not_found", "unknown clip " + edited.id);
    }
    switch (updateClip(edited, force))
    {
    case ClipEdit::Ok:
        break;
    case ClipEdit::Unknown:
        return failed("not_found", "unknown clip " + edited.id);
    case ClipEdit::NoFrame:
        return failed("no_frame", "no recorded frame at the new IN or OUT");
    case ClipEdit::OutBeforeIn:
        return failed("bad_request", "OUT is before IN once both are on recorded frames");
    case ClipEdit::OverCap:
        return failed("protect_cap", "protected ranges exceed " + std::to_string(config_.protectMaxPct) + "% of storage; again with force");
    }
    if (playsDifferently(before, catalog_.clip(edited.id)))
    {
        recueAfterEdit({edited.id}, {}, 0);
    }
    return {};
}

Engine::Answer Engine::clipTag(std::string const& clipId, std::string const& tagId, bool add)
{
    std::lock_guard lock{mutex_};
    auto clip = catalog_.clip(clipId);
    if (clip.id.empty())
    {
        return failed("not_found", "unknown clip " + clipId);
    }
    auto const& tags = storedTags();
    if (std::none_of(tags.begin(), tags.end(), [&](Tag const& t) { return t.id == tagId; }))
    {
        return failed("not_found", "unknown tag " + tagId);
    }
    auto ids = splitTagIds(clip.tags);
    auto const it = std::find(ids.begin(), ids.end(), tagId);
    if (add == (it != ids.end()))
    {
        return {}; // it has it already / does not have it
    }
    if (add)
    {
        ids.push_back(tagId);
    }
    else
    {
        ids.erase(it);
    }
    clip.tags = joinTagIds(ids);
    catalog_.upsertClip(clip);
    ++catalogVersion_;
    return {};
}

Engine::Answer Engine::clipTagByName(std::string const& clipId, std::string const& name)
{
    std::lock_guard lock{mutex_};
    if (catalog_.clip(clipId).id.empty())
    {
        return failed("not_found", "unknown clip " + clipId);
    }
    auto tags = storedTags();
    // Trimmed as a tag is (spaces, tabs, line ends); a tag that is there is found whatever its length.
    auto const wanted = trimTag(name);
    auto it = std::find_if(tags.begin(), tags.end(), [&](Tag const& t) { return !wanted.empty() && sameTag(t.name, wanted); });
    Catalog::Transaction transaction(catalog_);
    std::string id;
    if (it != tags.end())
    {
        id = it->id;
    }
    else
    {
        auto const clean = cleanTag(name);
        if (clean.empty())
        {
            return failed("bad_request", "a tag is 1–40 characters without commas");
        }
        id = newTagId(tags);
        tags.push_back({id, clean, {}});
        storeTags(tags);
    }
    auto answer = clipTag(clipId, id, true);
    if (answer.ok())
    {
        transaction.commit();
        answer.add("id", jq(id));
    }
    return answer;
}

Engine::Answer Engine::createTag(std::string const& name, std::string const& colour)
{
    std::lock_guard lock{mutex_};
    auto const clean = cleanTag(name);
    if (clean.empty())
    {
        return failed("bad_request", "a tag is 1–40 characters without commas");
    }
    auto const value = cleanColour(colour);
    if (!colour.empty() && value.empty())
    {
        return failed("bad_request", "colour must be #rrggbb or empty");
    }
    auto tags = storedTags();
    if (auto const it = std::find_if(tags.begin(), tags.end(), [&](Tag const& t) { return sameTag(t.name, clean); }); it != tags.end())
    {
        auto const existing = syncFind(kSyncTags, it->id);
        return failed("exists", "a tag " + it->name + " is there", existing ? existing->second : std::string("null"));
    }
    auto const id = newTagId(tags);
    tags.push_back({id, clean, value});
    storeTags(tags);
    Answer answer;
    answer.status = 201;
    answer.add("id", jq(id));
    return answer;
}

Engine::Answer Engine::patchTag(std::string const& id, std::optional<std::string> const& name, std::optional<std::string> const& colour)
{
    std::lock_guard lock{mutex_};
    auto tags = storedTags();
    auto source = std::find_if(tags.begin(), tags.end(), [&](Tag const& t) { return t.id == id; });
    if (source == tags.end())
    {
        return failed("not_found", "unknown tag " + id);
    }
    std::string value;
    if (colour)
    {
        value = cleanColour(*colour);
        if (!colour->empty() && value.empty())
        {
            return failed("bad_request", "colour must be #rrggbb or empty");
        }
    }
    std::string left = id;
    // One transaction: a merge rewrites every clip with the tag (one disk sync, not one per clip).
    Catalog::Transaction transaction(catalog_);
    if (name)
    {
        auto const clean = cleanTag(*name);
        if (clean.empty())
        {
            return failed("bad_request", "a tag is 1–40 characters without commas");
        }
        auto const target = std::find_if(tags.begin(), tags.end(), [&](Tag const& t) { return t.id != id && sameTag(t.name, clean); });
        if (target == tags.end())
        {
            source->name = clean; // a plain rename (a case-only one too)
        }
        else
        {
            // Into another tag's name: the two become one. Its clips get the other, it goes; its colour goes to the
            // other when that has none.
            left = target->id;
            for (auto clip : catalog_.clips())
            {
                auto ids = splitTagIds(clip.tags);
                if (std::find(ids.begin(), ids.end(), id) == ids.end())
                {
                    continue;
                }
                std::vector<std::string> merged;
                for (auto const& each : ids)
                {
                    auto const now = each == id ? left : each;
                    if (std::find(merged.begin(), merged.end(), now) == merged.end())
                    {
                        merged.push_back(now);
                    }
                }
                clip.tags = joinTagIds(merged);
                catalog_.upsertClip(clip);
            }
            if (target->colour.empty())
            {
                target->colour = source->colour;
            }
            tags.erase(source);
        }
    }
    if (colour)
    {
        std::find_if(tags.begin(), tags.end(), [&](Tag const& t) { return t.id == left; })->colour = value;
    }
    storeTags(tags);
    transaction.commit();
    Answer answer;
    answer.add("id", jq(left));
    return answer;
}

Engine::Answer Engine::deleteTag(std::string const& id)
{
    std::lock_guard lock{mutex_};
    auto tags = storedTags();
    auto const it = std::find_if(tags.begin(), tags.end(), [&](Tag const& t) { return t.id == id; });
    if (it == tags.end())
    {
        return failed("not_found", "unknown tag " + id);
    }
    Catalog::Transaction transaction(catalog_);
    for (auto clip : catalog_.clips())
    {
        auto ids = splitTagIds(clip.tags);
        auto const at = std::find(ids.begin(), ids.end(), id);
        if (at != ids.end())
        {
            ids.erase(at);
            clip.tags = joinTagIds(ids);
            catalog_.upsertClip(clip);
        }
    }
    tags.erase(it);
    storeTags(tags);
    transaction.commit();
    return {};
}

Engine::Answer Engine::orderTags(std::vector<std::string> const& ids)
{
    std::lock_guard lock{mutex_};
    auto const tags = storedTags();
    std::vector<Tag> after;
    for (auto const& id : ids)
    {
        auto const it = std::find_if(tags.begin(), tags.end(), [&](Tag const& t) { return t.id == id; });
        if (it == tags.end() || std::any_of(after.begin(), after.end(), [&](Tag const& t) { return t.id == id; }))
        {
            return failed("bad_request", "ids must name every tag once (" + id + ")");
        }
        after.push_back(*it);
    }
    if (after.size() != tags.size())
    {
        return failed("bad_request", "ids must name every tag once");
    }
    storeTags(after);
    return {};
}

Engine::Answer Engine::addEntry(std::string const& playlistId, PlaylistEntry entry, std::optional<std::string> const& after)
{
    std::lock_guard lock{mutex_};
    auto list = catalog_.playlist(playlistId);
    if (list.id.empty())
    {
        return failed("not_found", "unknown playlist " + playlistId);
    }
    if (catalog_.clip(entry.clipId).id.empty())
    {
        return failed("not_found", "unknown clip " + entry.clipId);
    }
    std::size_t at = list.entries.size();
    if (after)
    {
        if (after->empty())
        {
            at = 0;
        }
        else
        {
            int const index = entryIndex(list, *after);
            if (index < 0)
            {
                return failed("not_found", "unknown entry " + *after);
            }
            at = static_cast<std::size_t>(index) + 1;
        }
    }
    entry.id.clear(); // the catalog gives it a new one
    list.entries.insert(list.entries.begin() + static_cast<std::ptrdiff_t>(at), entry);
    updatePlaylist(list);
    Answer answer;
    answer.status = 201;
    answer.add("id", jq(catalog_.playlist(playlistId).entries[at].id));
    return answer;
}

Engine::Answer Engine::replaceEntry(std::string const& playlistId, PlaylistEntry const& edited)
{
    std::lock_guard lock{mutex_};
    auto list = catalog_.playlist(playlistId);
    if (list.id.empty())
    {
        return failed("not_found", "unknown playlist " + playlistId);
    }
    int const index = entryIndex(list, edited.id);
    if (index < 0)
    {
        return failed("not_found", "unknown entry " + edited.id);
    }
    auto& entry = list.entries[static_cast<std::size_t>(index)];
    if (edited.clipId != entry.clipId && catalog_.clip(edited.clipId).id.empty())
    {
        return failed("not_found", "unknown clip " + edited.clipId);
    }
    bool const recue = playsDifferently(entry, edited);
    entry = edited;
    updatePlaylist(list);
    if (recue)
    {
        recueAfterEdit({}, {edited.id}, 0);
    }
    return {};
}

Engine::Answer Engine::moveEntry(std::string const& playlistId, std::string const& entryId, std::string const& after)
{
    std::lock_guard lock{mutex_};
    auto list = catalog_.playlist(playlistId);
    if (list.id.empty())
    {
        return failed("not_found", "unknown playlist " + playlistId);
    }
    int const index = entryIndex(list, entryId);
    if (index < 0)
    {
        return failed("not_found", "unknown entry " + entryId);
    }
    if (after == entryId)
    {
        return failed("bad_request", "an entry cannot go after itself");
    }
    if (!after.empty() && entryIndex(list, after) < 0)
    {
        return failed("not_found", "unknown entry " + after);
    }
    auto const entry = list.entries[static_cast<std::size_t>(index)];
    list.entries.erase(list.entries.begin() + index);
    auto const at = after.empty() ? 0 : entryIndex(list, after) + 1;
    list.entries.insert(list.entries.begin() + at, entry);
    updatePlaylist(list);
    return {};
}

Engine::Answer Engine::deleteEntry(std::string const& playlistId, std::string const& entryId)
{
    std::lock_guard lock{mutex_};
    auto list = catalog_.playlist(playlistId);
    if (list.id.empty())
    {
        return failed("not_found", "unknown playlist " + playlistId);
    }
    int const index = entryIndex(list, entryId);
    if (index < 0)
    {
        return failed("not_found", "unknown entry " + entryId);
    }
    list.entries.erase(list.entries.begin() + index);
    updatePlaylist(list);
    return {};
}

Engine::Answer Engine::editEntries(std::string const& playlistId, std::function<void(PlaylistEntry&, ClipRef const&)> const& edit)
{
    std::lock_guard lock{mutex_};
    auto list = catalog_.playlist(playlistId);
    if (list.id.empty())
    {
        return failed("not_found", "unknown playlist " + playlistId);
    }
    std::set<std::string> changed;
    for (auto& entry : list.entries)
    {
        auto const before = entry;
        edit(entry, catalog_.clip(entry.clipId));
        if (playsDifferently(before, entry))
        {
            changed.insert(entry.id);
        }
    }
    updatePlaylist(list);
    if (!changed.empty())
    {
        recueAfterEdit({}, changed, 0);
    }
    return {};
}

Engine::Answer Engine::clearEntries(std::string const& playlistId)
{
    std::lock_guard lock{mutex_};
    auto list = catalog_.playlist(playlistId);
    if (list.id.empty())
    {
        return failed("not_found", "unknown playlist " + playlistId);
    }
    list.entries.clear();
    updatePlaylist(list);
    return {};
}

Engine::Answer Engine::copyForEntry(std::string const& playlistId, std::string const& entryId, int channel, std::string const& name, bool force)
{
    std::lock_guard lock{mutex_};
    auto list = catalog_.playlist(playlistId);
    if (list.id.empty())
    {
        return failed("not_found", "unknown playlist " + playlistId);
    }
    int const index = entryIndex(list, entryId);
    if (index < 0)
    {
        return failed("not_found", "unknown entry " + entryId);
    }
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return failed("not_found", "unknown channel");
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    if (runtime.liveMode || runtime.playlistId != playlistId || runtime.entryGone || runtime.playlistIndex != index)
    {
        return failed("not_on_entry", "channel " + std::to_string(channel) + " is not on that entry");
    }
    if (!runtime.hasIn || !runtime.hasOut || runtime.outNs <= runtime.inNs)
    {
        return failed("no_marks", "mark IN and OUT first (OUT after IN)");
    }
    auto const source = catalog_.clip(list.entries[static_cast<std::size_t>(index)].clipId);
    // "<clip name without a trailing (…)> (<playlist name>)", then "(<playlist name> 2)", 3, … until no clip has it.
    auto copyName = name;
    if (copyName.empty())
    {
        auto base = source.id.empty() ? std::string("clip") : source.name;
        if (!base.empty() && base.back() == ')')
        {
            if (auto const open = base.rfind(" ("); open != std::string::npos)
            {
                base.erase(open);
            }
        }
        std::set<std::string> names;
        for (auto const& clip : catalog_.clips())
        {
            names.insert(clip.name);
        }
        copyName = base + " (" + list.name + ")";
        for (int n = 2; names.count(copyName) != 0; ++n)
        {
            copyName = base + " (" + list.name + " " + std::to_string(n) + ")";
        }
    }
    std::string error;
    std::vector<std::string> made;
    // All or nothing in the catalog: the copy, its fields and the entry.
    Catalog::Transaction transaction(catalog_);
    createClip(channel, copyName, false, force, error, source.id.empty() ? std::string{} : source.colour, source.tags, {}, source.id.empty() || source.postRoll, &made);
    if (made.empty())
    {
        return failed(error.rfind("protected ranges", 0) == 0 ? "protect_cap" : "bad_request", error);
    }
    auto copy = catalog_.clip(made.front());
    if (!source.id.empty())
    {
        copy.speed = source.speed;
        copy.end = source.end;
        copy.motion = source.motion;
        copy.audio = source.audio;
        catalog_.upsertClip(copy);
    }
    // The entry plays the copy from now on; the marks stay.
    list.entries[static_cast<std::size_t>(index)].clipId = copy.id;
    updatePlaylist(list);
    transaction.commit();
    // Unless the channel plays, it is cued again on the entry (at the copy's IN: the marks).
    if (!runtime.scheduler.playing)
    {
        playPlaylist(channel, playlistId, false, index);
    }
    recueAfterEdit({}, {entryId}, channel);
    Answer answer;
    answer.status = 201;
    answer.add("id", jq(copy.id));
    return answer;
}
} // namespace replay
