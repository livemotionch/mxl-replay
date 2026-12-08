#include "ops/api.hpp"

#include "config/config.hpp"
#include "media/convert.hpp"
#include "media/timebase.hpp"
#include "ops/httpserver.hpp"
#include "ops/preview.hpp"
#include "playout/multiview.hpp"
#include "playout/transition.hpp"
#include "util/json.hpp"
#include "util/logging.hpp"
#include "version.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <optional>
#include <sstream>

namespace replay
{
namespace
{
// The request body as a JSON object; an empty body is an empty object.
bool parseBody(std::string const& text, Json& body)
{
    if (text.find_first_not_of(" \t\r\n") == std::string::npos)
    {
        body.kind = Json::Kind::Object;
        return true;
    }
    return parseJson(text, body) && body.kind == Json::Kind::Object;
}

// Reads the fields of a request body. Each read returns false when the field is absent;
// a field of the wrong type also sets error() (the first one wins).
class Fields
{
public:
    explicit Fields(Json const& body)
        : body_(body)
    {
    }

    [[nodiscard]] bool has(char const* key) const { return body_.get(key) != nullptr; }
    bool number(char const* key, double& value) { return read(key, value, jsonDouble, "a number"); }
    bool integer(char const* key, std::int64_t& value) { return read(key, value, jsonInt, "an integer"); }
    bool unsignedInt(char const* key, std::uint64_t& value) { return read(key, value, jsonUnsigned, "a non-negative integer"); }
    bool boolean(char const* key, bool& value) { return read(key, value, jsonBool, "true or false"); }
    bool string(char const* key, std::string& value) { return read(key, value, jsonText, "a string"); }
    void invalid(char const* key, std::string const& expected)
    {
        if (error_.empty())
        {
            error_ = std::string(key) + " must be " + expected;
        }
    }
    [[nodiscard]] std::string const& error() const { return error_; }

private:
    template <typename T, typename Convert>
    bool read(char const* key, T& value, Convert convert, char const* expected)
    {
        auto const* field = body_.get(key);
        if (field == nullptr)
        {
            return false;
        }
        auto const converted = convert(*field);
        if (!converted)
        {
            invalid(key, expected);
            return false;
        }
        value = *converted;
        return true;
    }

    Json const& body_;
    std::string error_;
};

std::string queryValue(std::string const& query, std::string const& key)
{
    std::size_t start = 0;
    while (start <= query.size())
    {
        auto const end = std::min(query.find('&', start), query.size());
        auto const item = query.substr(start, end - start);
        if (item.rfind(key + "=", 0) == 0)
        {
            // application/x-www-form-urlencoded: %XX and '+'.
            std::string value;
            for (std::size_t i = key.size() + 1; i < item.size(); ++i)
            {
                if (item[i] == '+')
                {
                    value.push_back(' ');
                }
                else if (item[i] == '%' && i + 2 < item.size() && std::isxdigit(static_cast<unsigned char>(item[i + 1])) != 0 &&
                         std::isxdigit(static_cast<unsigned char>(item[i + 2])) != 0)
                {
                    value.push_back(static_cast<char>(std::stoi(item.substr(i + 1, 2), nullptr, 16)));
                    i += 2;
                }
                else
                {
                    value.push_back(item[i]);
                }
            }
            return value;
        }
        start = end + 1;
    }
    return {};
}

int pathIndex(std::string const& path, std::string const& prefix)
{
    if (path.rfind(prefix, 0) != 0)
    {
        return 0;
    }
    try
    {
        return std::stoi(path.substr(prefix.size()));
    }
    catch (...)
    {
        return 0;
    }
}

// The path segment after `prefix` ("/api/v1/clips/" + "clip-3/export" gives "clip-3").
std::string pathId(std::string const& path, std::string const& prefix)
{
    auto id = path.substr(prefix.size());
    return id.substr(0, id.find('/'));
}

std::string suffixAfter(std::string const& path, std::string const& mark)
{
    auto const pos = path.rfind(mark);
    if (pos == std::string::npos)
    {
        return {};
    }
    return path.substr(pos + mark.size());
}

HttpResponse json(int status, std::string body)
{
    HttpResponse response;
    response.status = status;
    response.contentType = "application/json";
    response.body = std::move(body);
    return response;
}

HttpResponse error(int status, std::string const& message)
{
    return json(status, "{\"error\":\"" + jsonEscape(message) + "\"}");
}

// An /api/v2 error (SPECIFICATION.md §14.8): {"error":{"code","message"},"epoch","rev"}.
HttpResponse v2Error(Engine& engine, int status, std::string const& code, std::string const& message)
{
    return v2ErrorResponse(engine, status, code, message);
}

// A required field that is absent or of the wrong type.
HttpResponse missing(Fields const& fields, std::string const& key)
{
    return error(400, fields.error().empty() ? key + " is required" : fields.error());
}

// `maxAge` seconds of browser cache: thumbnails of a clip's IN frame do not change.
HttpResponse jpeg(std::vector<std::uint8_t> const& bytes, int maxAge = 0)
{
    if (bytes.empty())
    {
        return error(404, "no picture");
    }
    HttpResponse response;
    response.contentType = "image/jpeg";
    response.body.assign(reinterpret_cast<char const*>(bytes.data()), bytes.size());
    response.cacheControl = maxAge > 0 ? "max-age=" + std::to_string(maxAge) : "no-store";
    return response;
}

std::string timecode(Config const& cfg, std::uint64_t ns)
{
    return formatTimecode(ns, cfg.format.rateNum, cfg.format.rateDen);
}

// /api/v1 shows a clip's tags as names ("Goal, Home"), as before tag ids.
// `names`: the tag names by id (Engine::tagNameMap, once for a list); null: read for this clip.
std::string clipJson(ClipRef const& clip, Engine const& engine, std::map<std::string, std::string> const* names = nullptr)
{
    auto const& cfg = engine.config();
    auto const tags = names != nullptr ? tagNamesWith(*names, clip.tags) : engine.tagNames(clip.tags);
    std::ostringstream out;
    out << "{\"id\":\"" << jsonEscape(clip.id) << "\",\"name\":\"" << jsonEscape(clip.name) << "\",\"camera\":" << clip.camera << ",\"in_ns\":" << clip.inNs
        << ",\"out_ns\":" << clip.outNs << ",\"in_tc\":\"" << timecode(cfg, clip.inNs) << "\",\"out_tc\":\"" << timecode(cfg, clip.outNs)
        << "\",\"speed\":" << clip.speed << ",\"motion\":\"" << jsonEscape(clip.motion) << "\",\"audio\":\"" << jsonEscape(clip.audio) << "\",\"colour\":\""
        << jsonEscape(clip.colour) << "\",\"tags\":\"" << jsonEscape(tags) << "\",\"end\":\"" << endActionName(clip.end)
        << "\",\"library\":" << (clip.library ? "true" : "false") << ",\"group\":\"" << jsonEscape(clip.groupId) << "\",\"time_scale\":" << clip.timeScale
        << ",\"post_roll\":" << (clip.postRoll ? "true" : "false") << ",\"real_duration_ns\":" << static_cast<std::uint64_t>(static_cast<double>(clip.outNs - clip.inNs) * clip.timeScale) << "}";
    return out.str();
}

std::string audioItemJson(Catalog::AudioItem const& item)
{
    std::ostringstream out;
    out << "{\"id\":\"" << jsonEscape(item.id) << "\",\"name\":\"" << jsonEscape(item.name) << "\",\"samples\":" << item.samples
        << ",\"duration_ns\":" << item.samples * 1000000000 / 48000 << '}';
    return out.str();
}

// `entries`: the entry list, or only their count (the list of all playlists).
std::string playlistJson(Catalog::Playlist const& playlist, std::vector<ClipRef> const& clips, bool entries, std::int64_t framePeriod)
{
    auto const duration = playlistDurationNs(playlist.entries, clips, framePeriod);
    std::ostringstream out;
    out << "{\"id\":\"" << jsonEscape(playlist.id) << "\",\"name\":\"" << jsonEscape(playlist.name) << "\",\"loop\":" << (playlist.loop ? "true" : "false")
        << ",\"entries\":";
    if (!entries)
    {
        // The count, and the entries' clips in order (the shotbox stacks their thumbnails).
        out << playlist.entries.size() << ",\"clip_ids\":[";
        for (std::size_t i = 0; i < playlist.entries.size(); ++i)
        {
            out << (i > 0 ? "," : "") << '"' << jsonEscape(playlist.entries[i].clipId) << '"';
        }
        out << "],\"aux_source\":\"" << jsonEscape(playlist.aux.source) << '"';
    }
    else
    {
        out << '[';
        for (std::size_t i = 0; i < playlist.entries.size(); ++i)
        {
            auto const& entry = playlist.entries[i];
            out << (i > 0 ? "," : "") << "{\"id\":\"" << jsonEscape(entry.id) << "\",\"clip_id\":\"" << jsonEscape(entry.clipId) << "\",\"speed\":" << entry.speed << ",\"end\":\""
                << endActionName(entry.end) << "\",\"auto_advance\":" << (entry.autoAdvance ? "true" : "false") << ',' << entryTransitionJson(entry)
                << '}';
        }
        out << "],\"aux\":" << auxJson(playlist.aux);
    }
    out << ",\"duration_ns\":" << duration << '}';
    return out.str();
}

// Playlist entries from `entries` (objects) or `clips` (clip ids, as an array or a comma list).
bool readEntries(Json const& body, std::vector<PlaylistEntry>& entries, std::string& problem)
{
    if (auto const* list = body.get("entries"))
    {
        if (list->kind != Json::Kind::Array)
        {
            problem = "entries must be an array";
            return false;
        }
        for (auto const& item : list->items)
        {
            Fields fields(item);
            PlaylistEntry entry;
            if (item.kind != Json::Kind::Object || !fields.string("clip_id", entry.clipId) || entry.clipId.empty())
            {
                problem = fields.error().empty() ? "each entry needs a clip_id" : fields.error();
                return false;
            }
            fields.number("speed", entry.speed);
            // The entry's id (1.8.7-lm.15): an entry of the playlist keeps it; absent, the entry with that clip keeps its.
            fields.string("id", entry.id);
            std::string end;
            if (fields.string("end", end))
            {
                bool ok = false;
                entry.end = parseEndAction(end, &ok);
                if (!ok)
                {
                    fields.invalid("end", "freeze, black, loop, next or return-to-live");
                }
            }
            fields.boolean("auto_advance", entry.autoAdvance);
            if (!fields.error().empty())
            {
                problem = fields.error();
                return false;
            }
            if (!readEntryTransition(item, entry, problem))
            {
                return false;
            }
            if (entry.speed < kMinClipSpeed || entry.speed > kMaxClipSpeed)
            {
                problem = "an entry's speed must be between 0.01 and 2";
                return false;
            }
            entries.push_back(entry);
        }
        return true;
    }
    auto const* clips = body.get("clips");
    if (clips == nullptr)
    {
        return true;
    }
    std::vector<std::string> ids;
    if (clips->kind == Json::Kind::Array)
    {
        for (auto const& item : clips->items)
        {
            if (item.kind != Json::Kind::String)
            {
                problem = "clips must be clip ids";
                return false;
            }
            ids.push_back(item.text);
        }
    }
    else if (clips->kind == Json::Kind::String)
    {
        std::istringstream list(clips->text);
        std::string id;
        while (std::getline(list, id, ','))
        {
            ids.push_back(id);
        }
    }
    else
    {
        problem = "clips must be an array of clip ids";
        return false;
    }
    for (auto const& id : ids)
    {
        if (!id.empty())
        {
            PlaylistEntry entry;
            entry.clipId = id;
            entry.end = EndAction::Next;
            entry.autoAdvance = true;
            entries.push_back(entry);
        }
    }
    return true;
}

// Every clip an entry names must exist, except clips already in the playlist (`kept`): a deleted
// clip stays as an entry that is skipped, and the playlist can still be renamed or reordered.
std::string unknownClip(std::vector<PlaylistEntry> const& entries, std::vector<ClipRef> const& clips, std::vector<PlaylistEntry> const& kept = {})
{
    for (auto const& entry : entries)
    {
        bool found = false;
        for (auto const& clip : clips)
        {
            found = found || clip.id == entry.clipId;
        }
        for (auto const& old : kept)
        {
            found = found || old.clipId == entry.clipId;
        }
        if (!found)
        {
            return entry.clipId;
        }
    }
    return {};
}

std::string nmosJson(Engine& engine)
{
    auto const& cfg = engine.config();
    auto const& ids = engine.ids();
    std::ostringstream out;
    out << "{\"node_id\":\"" << ids.node << "\",\"device_id\":\"" << ids.device << "\",\"node_label\":\"" << jsonEscape(nodeLabel(cfg))
        << "\",\"device_label\":\"" << jsonEscape(deviceLabel(cfg)) << "\",\"host_address\":\"" << jsonEscape(cfg.nmosHostAddress)
        << "\",\"nmos_port\":" << cfg.nmosPort << ",\"registry\":\""
        << (cfg.nmosRegistryAddress.empty() ? std::string{} : jsonEscape(cfg.nmosRegistryAddress) + ":" + std::to_string(cfg.nmosRegistryPort))
        << "\",\"receivers\":[";
    bool first = true;
    auto const receiver = [&](CameraConfig const& camera, int phase, bool video) {
        auto const route = engine.route(camera.index, phase, video);
        out << (first ? "" : ",") << "{\"camera\":" << camera.index << ",\"label\":\"" << jsonEscape(camera.label) << "\",\"kind\":\""
            << (video ? "video" : "audio") << "\",\"phase\":" << phase << ",\"id\":\""
            << (video ? ids.videoReceiver(camera.index, phase) : ids.audioReceiver(camera.index)) << "\",\"active\":" << (route.active ? "true" : "false")
            << ",\"state\":\"" << jsonEscape(route.state) << "\",\"sender_id\":\"" << jsonEscape(route.senderId) << "\",\"flow_id\":\""
            << jsonEscape(route.flowId) << "\",\"domain_id\":\"" << jsonEscape(route.domainId) << "\"}";
        first = false;
    };
    for (auto const& camera : cfg.cameras)
    {
        for (int phase = 1; phase <= camera.phases; ++phase)
        {
            receiver(camera, phase, true);
        }
        receiver(camera, 1, false);
    }
    out << "],\"senders\":[";
    for (std::size_t i = 0; i < cfg.channelList.size(); ++i)
    {
        auto const& channel = cfg.channelList[i];
        out << (i > 0 ? "," : "") << "{\"channel\":" << channel.index << ",\"label\":\"" << jsonEscape(channel.label) << "\",\"video_sender\":\""
            << ids.videoSender(channel.index) << "\",\"video_flow\":\"" << ids.videoFlow(channel.index, cfg.format.token()) << "\",\"audio_sender\":\""
            << ids.audioSender(channel.index) << "\",\"audio_flow\":\"" << ids.audioFlow(channel.index) << "\",\"data_sender\":\""
            << ids.dataSender(channel.index) << "\",\"data_flow\":\"" << ids.dataFlow(channel.index, cfg.format.token()) << "\"}";
    }
    // The operators' multiviews (OP<n>_MULTIVIEW, docs/plans/multiview.md §3).
    out << "],\"multiview_senders\":[";
    first = true;
    for (auto const& op : cfg.operators.list())
    {
        if (op.multiview)
        {
            out << (first ? "" : ",") << "{\"operator\":" << op.index << ",\"label\":\"" << jsonEscape(op.label + " Multiview") << "\",\"video_sender\":\""
                << ids.multiviewSender(op.index) << "\",\"video_flow\":\"" << ids.multiviewFlow(op.index, cfg.format.token()) << "\"}";
            first = false;
        }
    }
    out << "],\"domain_id\":\"" << jsonEscape(cfg.outputDomainId) << "\"}";
    return out.str();
}

HttpResponse channelCommand(Engine& engine, int channel, std::string const& action, Json const& body)
{
    Fields fields(body);
    if (action == "transport")
    {
        std::string command;
        fields.string("command", command);
        if (command == "play")
        {
            engine.play(channel);
        }
        else if (command == "pause")
        {
            engine.pause(channel);
        }
        else if (command == "live")
        {
            engine.live(channel);
        }
        else if (command == "stop")
        {
            engine.stop(channel);
        }
        else if (command == "uncue")
        {
            engine.uncue(channel);
        }
        else if (command == "next")
        {
            std::string problem;
            if (!engine.nextEntry(channel, problem))
            {
                return error(409, problem);
            }
        }
        else
        {
            return error(400, "command must be play, pause, stop, live, uncue or next");
        }
    }
    else if (action == "speed")
    {
        double speed = 0;
        if (!fields.number("speed", speed))
        {
            return missing(fields, "speed");
        }
        if (speed < -1.0 || speed > 2.0)
        {
            return error(400, "speed must be between -1 and 2");
        }
        engine.setSpeed(channel, speed);
    }
    else if (action == "position")
    {
        std::int64_t frames = 0;
        double seconds = 0;
        std::uint64_t tai = 0;
        if (fields.integer("frames", frames))
        {
            engine.scrubFrames(channel, static_cast<int>(std::clamp<std::int64_t>(frames, -10000000, 10000000)));
        }
        else if (fields.number("seconds", seconds))
        {
            engine.scrubSeconds(channel, seconds);
        }
        else if (fields.unsignedInt("tai_ns", tai))
        {
            engine.setPosition(channel, tai);
        }
        else
        {
            return error(400, fields.error().empty() ? "frames, seconds or tai_ns is required" : fields.error());
        }
    }
    else if (action == "marks")
    {
        std::string which;
        fields.string("which", which);
        if (which == "in")
        {
            engine.markIn(channel);
        }
        else if (which == "out")
        {
            engine.markOut(channel);
        }
        else if (which == "clear-in")
        {
            engine.clearIn(channel);
        }
        else if (which == "clear-out")
        {
            engine.clearOut(channel);
        }
        else if (which == "goto-in")
        {
            engine.gotoIn(channel);
        }
        else if (which == "goto-out")
        {
            engine.gotoOut(channel);
        }
        else
        {
            return error(400, "which must be in, out, clear-in, clear-out, goto-in or goto-out");
        }
    }
    else if (action == "angle")
    {
        std::int64_t camera = 0;
        if (!fields.integer("camera", camera))
        {
            return missing(fields, "camera");
        }
        if (camera < 1 || camera > engine.config().inputs)
        {
            return error(400, "camera must be between 1 and " + std::to_string(engine.config().inputs));
        }
        engine.setAngle(channel, static_cast<int>(camera));
    }
    else if (action == "mode")
    {
        // Every given mode is checked before any is applied.
        std::string motion;
        std::string audio;
        std::string tc;
        bool const hasMotion = fields.string("motion", motion);
        bool const hasAudio = fields.string("audio", audio);
        bool const hasTc = fields.string("timecode", tc);
        std::string flowText;
        bool const hasFlow = fields.string("flow", flowText);
        bool flowOk = true;
        auto const flowModule = hasFlow ? parseFlowModule(flowText, &flowOk) : FlowModuleKind::DisCuda;
        if (!flowOk || (hasFlow && flowModule == FlowModuleKind::Nvof && !engine.config().offerNvof))
        {
            fields.invalid("flow", engine.config().offerNvof ? "dis-cuda or nvof" : "dis-cuda (nvof only with REPLAY_RENDER_ENGINES=all)");
        }
        bool motionOk = true;
        bool audioOk = true;
        auto const motionMode = hasMotion ? parseMotion(motion, &motionOk) : MotionMode::Repeat;
        auto const audioMode = hasAudio ? parseAudioMode(audio, &audioOk) : AudioMode::Mute;
        if (!motionOk)
        {
            fields.invalid("motion", "repeat, blend or interpolate");
        }
        if (!audioOk)
        {
            fields.invalid("audio", "mute, stretch or follow");
        }
        if (hasTc && tc != "source" && tc != "output")
        {
            fields.invalid("timecode", "source or output");
        }
        if (!fields.error().empty())
        {
            return error(400, fields.error());
        }
        if (!hasMotion && !hasAudio && !hasTc && !hasFlow)
        {
            return error(400, "motion, audio, timecode or flow is required");
        }
        if (hasFlow)
        {
            engine.setFlowModule(channel, flowModule);
        }
        if (hasMotion)
        {
            engine.setMotion(channel, motionMode);
        }
        if (hasAudio)
        {
            engine.setAudioMode(channel, audioMode);
        }
        if (hasTc)
        {
            engine.setTimecodeMode(channel, tc == "output" ? TcMode::Output : TcMode::Source);
        }
    }
    else if (action == "lock")
    {
        bool enable = false;
        if (!fields.boolean("enable", enable))
        {
            return missing(fields, "enable");
        }
        engine.setLock(channel, enable);
    }
    else if (action == "idle-playlist")
    {
        // {"playlist": "<id>"} plays it now and whenever the channel stops; "" clears it.
        std::string id;
        if (!fields.string("playlist", id))
        {
            return missing(fields, "playlist");
        }
        std::string problem;
        if (!engine.setIdlePlaylist(channel, id, problem))
        {
            return error(problem == "unknown playlist" ? 404 : 500, problem);
        }
    }
    else if (action == "play-on-tally")
    {
        bool enable = false;
        if (!fields.boolean("enable", enable))
        {
            return missing(fields, "enable");
        }
        std::string problem;
        if (!engine.setPlayOnTally(channel, enable, problem))
        {
            return error(500, problem);
        }
    }
    else
    {
        return error(404, "not found");
    }
    return json(200, engine.statusJson());
}

HttpResponse patchClipFields(Engine& engine, std::string const& id, Json const& body, std::optional<std::vector<Engine::Tag>>& tagsBefore);

// PATCH /api/v1/clips/{id}: the given fields change, the others stay.
HttpResponse patchClip(Engine& engine, std::string const& id, Json const& body)
{
    std::optional<std::vector<Engine::Tag>> tagsBefore;
    auto const answer = patchClipFields(engine, id, body, tagsBefore);
    if (answer.status >= 400 && tagsBefore)
    {
        engine.setTags(*tagsBefore);
    }
    return answer;
}

HttpResponse patchClipFields(Engine& engine, std::string const& id, Json const& body, std::optional<std::vector<Engine::Tag>>& tagsBefore)
{
    auto clip = engine.clip(id);
    if (clip.id.empty())
    {
        return error(404, "unknown clip");
    }
    Fields fields(body);
    fields.string("name", clip.name);
    fields.unsignedInt("in_ns", clip.inNs);
    fields.unsignedInt("out_ns", clip.outNs);
    fields.number("speed", clip.speed);
    // Another angle: the same range on another camera (an upload's clip stays on the library).
    std::int64_t camera = clip.camera;
    if (fields.has("camera") && (!fields.integer("camera", camera) || camera < 1 || camera > engine.config().inputs || clip.camera == kLibraryCamera))
    {
        return error(400, clip.camera == kLibraryCamera ? "an upload's clip has no other camera" : "camera must be between 1 and " + std::to_string(engine.config().inputs));
    }
    clip.camera = static_cast<int>(camera);
    fields.string("colour", clip.colour);
    // Names (any case finds a tag; a new name makes one): the clip keeps their ids. A name that is not a tag is 400;
    // when the edit fails the tags it made go again (ClipTags).
    if (std::string names; fields.string("tags", names))
    {
        if (auto const problem = engine.checkTagNames(names); !problem.empty())
        {
            return error(400, problem);
        }
        tagsBefore = engine.tags();
        clip.tags = engine.tagIdsFor(names);
    }
    bool force = false; // a longer range at the protection cap
    fields.boolean("force", force);
    fields.boolean("post_roll", clip.postRoll);
    std::string text;
    bool ok = true;
    if (fields.string("motion", text))
    {
        // Empty: the clip plays with its channel's mode.
        (void)parseMotion(text, &ok);
        if (ok || text.empty())
        {
            clip.motion = text;
        }
        else
        {
            fields.invalid("motion", "repeat, blend or interpolate, or empty for the channel's");
        }
    }
    if (fields.string("audio", text))
    {
        // Empty: the clip plays with its channel's mode.
        (void)parseAudioMode(text, &ok);
        if (ok || text.empty())
        {
            clip.audio = text;
        }
        else
        {
            fields.invalid("audio", "mute, stretch or follow, or empty for the channel's");
        }
    }
    if (fields.string("end", text))
    {
        clip.end = parseEndAction(text, &ok);
        if (!ok)
        {
            fields.invalid("end", "freeze, black, loop, next or return-to-live");
        }
    }
    if (!fields.error().empty())
    {
        return error(400, fields.error());
    }
    if (clip.outNs < clip.inNs)
    {
        return error(400, "out_ns must not be before in_ns");
    }
    // A clip plays forward: at 0 % or backwards it never reaches OUT.
    if (clip.speed < kMinClipSpeed || clip.speed > kMaxClipSpeed)
    {
        return error(400, "speed must be between 0.01 and 2");
    }
    switch (engine.updateClip(clip, force))
    {
    case ClipEdit::Ok:
        return json(200, clipJson(engine.clip(id), engine));
    case ClipEdit::Unknown:
        return error(404, "unknown clip");
    case ClipEdit::NoFrame:
        return error(400, "no recorded frame at the new IN or OUT");
    case ClipEdit::OutBeforeIn:
        return error(400, "OUT is before IN once both are on recorded frames");
    case ClipEdit::OverCap:
        return error(409, "protected ranges exceed " + std::to_string(engine.config().protectMaxPct) +
                              "% of storage; a longer clip needs force, or export or delete clips");
    }
    return error(500, "unexpected clip edit result");
}

HttpResponse respond(Engine& engine, HttpRequest const& request, std::string const& indexHtml, std::string const& operatorHtml)
{
    auto const& path = request.path;
    auto const& method = request.method;
    auto const period = framePeriodNs(engine.config().format.rateNum, engine.config().format.rateDen);
    if (path == "/livez")
    {
        return json(200, "{\"status\":\"ok\"}");
    }
    // The retained segments are indexed after HTTP starts; until then only /livez works.
    if (!engine.bufferReady())
    {
        return json(503, "{\"status\":\"indexing\"}");
    }
    if (path == "/readyz")
    {
        auto const& cfg = engine.config();
        if (cfg.nmosEnable && !cfg.nmosRegistryAddress.empty())
        {
            auto const query = "/x-nmos/query/v1.3/nodes/" + engine.ids().node;
            if (httpGetStatus(cfg.nmosQueryAddress, cfg.nmosQueryPort, query, 500) != 200)
            {
                return json(503, "{\"status\":\"registering\"}");
            }
        }
        return json(200, "{\"status\":\"ready\"}");
    }
    if (path == "/statusz" || path == "/api/v1/status")
    {
        return json(200, engine.statusJson());
    }
    if (path == "/metrics")
    {
        HttpResponse response;
        response.contentType = "text/plain; version=0.0.4";
        engine.updateMetrics();
        auto& metrics = engine.metrics();
        metrics.set("free_bytes", {}, static_cast<double>(engine.freeBytes()));
        metrics.set("storage_measured_bytes_per_second", {}, engine.storageBytesPerSecond());
        response.body = metrics.render();
        return response;
    }
    // Instance sync (SPECIFICATION.md §14.3): the WebSocket; a plain GET says which protocols it speaks.
    if (path == "/api/v2/sync")
    {
        if (!method.empty() && method != "GET")
        {
            return error(405, "GET only");
        }
        auto const upgrade = request.headers.find("upgrade");
        std::string value = upgrade == request.headers.end() ? std::string{} : upgrade->second;
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (value != "websocket")
        {
            return json(426, "{\"proto\":[1]}");
        }
        if (!engine.syncHub().running())
        {
            return v2Error(engine, 503, "not_ready", "sync is not running");
        }
        HttpResponse response;
        response.websocket = true;
        response.upgrade = [&engine](int fd, std::string leftover) { engine.syncHub().attach(fd, std::move(leftover)); };
        return response;
    }
    // The snapshot as a plain read (SPECIFICATION.md §14.7).
    if (path == "/api/v2/state" && (method.empty() || method == "GET"))
    {
        auto& store = engine.syncStore();
        sync::Mask mask = sync::kAll;
        if (auto const c = queryValue(request.query, "c"); !c.empty())
        {
            mask = 0;
            std::stringstream names(c);
            std::string name;
            while (std::getline(names, name, ','))
            {
                auto const index = store.collectionIndex(name);
                if (index < 0)
                {
                    return v2Error(engine, 400, "bad_request", "unknown collection " + name);
                }
                mask |= sync::Mask{1} << index;
            }
        }
        auto const streams = engine.syncStreams();
        std::vector<bool> motion(streams.size(), false);
        if (auto const m = queryValue(request.query, "motion"); !m.empty())
        {
            if (m == "1")
            {
                motion.assign(streams.size(), true);
            }
            else
            {
                std::stringstream names(m);
                std::string name;
                while (std::getline(names, name, ','))
                {
                    auto const it = std::find_if(streams.begin(), streams.end(), [&](sync::Stream const& s) { return s.name == name; });
                    if (it == streams.end())
                    {
                        return v2Error(engine, 400, "bad_request", "unknown stream " + name);
                    }
                    motion[static_cast<std::size_t>(it - streams.begin())] = true;
                }
            }
        }
        return json(200, engine.syncStateJson(mask, motion));
    }
    if (path.rfind("/api/v2/state/", 0) == 0 && (method.empty() || method == "GET"))
    {
        auto const rest = path.substr(std::string("/api/v2/state/").size());
        auto const slash = rest.find('/');
        auto& store = engine.syncStore();
        auto const collection = store.collectionIndex(rest.substr(0, slash));
        if (slash == std::string::npos || collection < 0)
        {
            return v2Error(engine, 404, "not_found", "unknown collection");
        }
        engine.commitSync();
        std::lock_guard lock{store.mutex()};
        auto const entity = store.entityLocked(collection, rest.substr(slash + 1));
        auto const head = "\"epoch\":\"" + store.epochLocked() + "\",\"rev\":" + std::to_string(store.revLocked());
        if (entity.empty())
        {
            return json(404, "{\"error\":{\"code\":\"not_found\",\"message\":\"no such entity\"}," + head + "}");
        }
        return json(200, "{" + head + ",\"entity\":" + entity + "}");
    }
    if (path == "/api/v1/events" && method == "GET")
    {
        HttpResponse response;
        response.websocket = true;
        return response;
    }
    if (path == "/" || path == "/index.html")
    {
        HttpResponse response;
        response.contentType = "text/html; charset=utf-8";
        response.body = indexHtml.empty()
                            ? std::string("<!doctype html><title>MXL Replay</title><h1>MXL Replay</h1><p>API at /api/v1/status</p>")
                            : indexHtml;
        return response;
    }
    if ((path == "/operator" || path == "/operator/") && (method.empty() || method == "GET"))
    {
        // The LSM operator screen (operator-ui/): one operator's channels, ?operator=<n>.
        HttpResponse response;
        response.contentType = "text/html; charset=utf-8";
        response.body = operatorHtml.empty() ? std::string("<!doctype html><title>MXL Replay</title><p>The operator screen was not embedded.</p>") : operatorHtml;
        return response;
    }
    if (path == "/api/v1/preview/map" && method == "GET")
    {
        return json(200, previewMapJson(engine.config()));
    }
    if (path == "/widgets" && method == "GET")
    {
        // A designer page on an origin WIDGET_FRAME_ANCESTORS lists may read the list itself.
        auto response = json(200, widgetsJson(engine.config()));
        auto const origin = request.headers.find("origin");
        if (origin != request.headers.end() && listedOrigin(engine.config().widgetFrameAncestors, origin->second))
        {
            response.headers.emplace_back("Access-Control-Allow-Origin", origin->second);
        }
        response.headers.emplace_back("Vary", "Origin");
        return response;
    }
    if (path.rfind("/widget/", 0) == 0 && method == "GET")
    {
        auto const id = path.substr(std::string("/widget/").size());
        auto const* widget = findWidget(id);
        if (widget == nullptr)
        {
            return error(404, "widget not found");
        }
        auto const value = [&](std::string const& key) { return queryValue(request.query, key); };
        if (auto const problem = widgetQueryError(engine.config(), *widget, value); !problem.empty())
        {
            return error(400, problem);
        }
        // The page picks the widget from its URL. Only these routes may be framed, by WIDGET_FRAME_ANCESTORS.
        HttpResponse response;
        response.contentType = "text/html; charset=utf-8";
        response.body = indexHtml.empty() ? std::string("<!doctype html><title>MXL Replay</title><p>UI was not embedded.</p>") : indexHtml;
        response.headers.emplace_back("Content-Security-Policy", "frame-ancestors " + engine.config().widgetFrameAncestors);
        return response;
    }
    // Never both (SPECIFICATION.md §8.6): with the WebRTC mosaic no live camera or channel JPEG is made. A camera's
    // stored frame at a position (?tai_ns=, the synced pick) is not in the mosaic and still answers.
    if (engine.config().previewMode == "webrtc" && suffixAfter(path, "/") == "preview.jpg" &&
        (path.rfind("/api/v1/channels/", 0) == 0 ||
         (path.rfind("/api/v1/cameras/", 0) == 0 && queryValue(request.query, "tai_ns").empty())))
    {
        return error(404, "the previews are WebRTC (REPLAY_PREVIEW_MODE=webrtc), see /api/v1/preview/map");
    }
    if (path == "/api/v1/config" && method == "GET")
    {
        return json(200, std::string("{\"export\":") + "\"" + "see /api/v1/config/export" + "\"}");
    }
    if (path == "/api/v1/config/export" && (method.empty() || method == "GET"))
    {
        return json(200, engine.exportConfigJson());
    }
    if (path == "/api/v1/config/import" && method == "POST")
    {
        auto const imported = engine.importConfigJson(request.body);
        if (!imported.ok)
        {
            return error(400, imported.error);
        }
        auto response = json(200, std::string("{\"ok\":true,\"restart_required\":") + (imported.restartRequired ? "true" : "false") + "}");
        // The import started a new epoch: the sync connections of the one before go (4006) once this answer is out.
        response.written = [&engine] { engine.syncHub().epochAnswered(); };
        return response;
    }
    if (path == "/api/v1/nmos")
    {
        return json(200, nmosJson(engine));
    }
    if (path.rfind("/api/v1/cameras/", 0) == 0 && suffixAfter(path, "/") == "preview.jpg" && method == "GET")
    {
        int const camera = pathIndex(path, "/api/v1/cameras/");
        if (camera < 1 || camera > engine.config().inputs)
        {
            return error(404, "unknown camera");
        }
        // ?tai_ns=P: the synced pick's frame (docs/plans/multiview.md §4), not the newest.
        if (auto const at = queryValue(request.query, "tai_ns"); !at.empty())
        {
            Json number;
            number.kind = Json::Kind::Number;
            number.text = at;
            auto const ns = jsonUnsigned(number);
            if (!ns)
            {
                return error(400, "tai_ns must be a non-negative integer");
            }
            return jpeg(engine.cameraPreviewJpegAt(camera, *ns));
        }
        return jpeg(engine.cameraPreviewJpeg(camera));
    }
    if (path.rfind("/api/v1/clips/", 0) == 0 && suffixAfter(path, "/") == "thumbnail.jpg" && method == "GET")
    {
        return jpeg(engine.clipThumbnailJpeg(pathId(path, "/api/v1/clips/")), 3600);
    }
    if (path.rfind("/api/v1/channels/", 0) == 0 && suffixAfter(path, "/") == "preview.jpg" && method == "GET")
    {
        int const channel = pathIndex(path, "/api/v1/channels/");
        if (channel < 1 || channel > engine.config().channels)
        {
            return error(404, "unknown channel");
        }
        return jpeg(engine.previewJpeg(channel));
    }
    if (path == "/api/v1/uploads" && method == "POST")
    {
        // The file is the whole body; its name comes from the query (?name=…). The server writes it to a
        // file as it arrives (1.8.2, bodyPath) and logs upload_started; a body in memory still works (tests,
        // other servers) and is logged here.
        std::uint64_t bytes = request.body.size();
        if (!request.bodyPath.empty())
        {
            std::error_code ec;
            bytes = std::filesystem::file_size(request.bodyPath, ec);
        }
        else if (!request.body.empty())
        {
            logUploadStarted(request, bytes);
        }
        auto const failed = [&](int status, std::string const& reason) {
            logUploadFailed(request, bytes, status, reason);
            return error(status, reason);
        };
        if (request.body.empty() && request.bodyPath.empty())
        {
            return failed(400, "the body must be the file");
        }
        std::string problem;
        auto const name = queryValue(request.query, "name");
        auto const begun = std::chrono::steady_clock::now();
        auto const id = !request.bodyPath.empty() ? engine.uploadFile(request.bodyPath, name, problem)
                                                  : engine.upload(reinterpret_cast<std::uint8_t const*>(request.body.data()), request.body.size(), name, problem);
        if (id.empty())
        {
            if (problem.rfind(kUploadBusy, 0) == 0)
            {
                return failed(409, problem.substr(std::strlen(kUploadBusy)));
            }
            return problem.rfind(kUploadTooLarge, 0) == 0 ? failed(413, problem.substr(std::strlen(kUploadTooLarge))) : failed(400, problem);
        }
        auto const convertMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begun).count();
        // An audio-only file is an audio item (1.6.0).
        bool const audio = id.rfind(kAudioItemPrefix, 0) == 0;
        std::uint64_t frames = 0;
        double seconds = 0;
        if (audio)
        {
            seconds = static_cast<double>(engine.audioItem(id).samples) / 48000.0;
        }
        else if (auto const clip = engine.clip(id); !clip.id.empty())
        {
            auto const period = static_cast<std::uint64_t>(framePeriodNs(engine.config().format.rateNum, engine.config().format.rateDen));
            frames = (clip.outNs - clip.inNs) / period + 1;
            seconds = static_cast<double>(frames * period) / 1e9;
        }
        // The process's peak resident memory so far (the 1.8.2 fix keeps it flat while an upload converts).
        rusage usage{};
        ::getrusage(RUSAGE_SELF, &usage);
        std::ostringstream secondsText;
        secondsText.setf(std::ios::fixed);
        secondsText.precision(2);
        secondsText << seconds;
        logInfo("upload_stored", {{"id", id}, {"kind", audio ? "audio" : "clip"}, {"name", name}, {"bytes", std::to_string(bytes)},
                                     {"frames", std::to_string(frames)}, {"seconds", secondsText.str()}, {"convert_ms", std::to_string(convertMs)},
                                     {"peak_rss_mb", std::to_string(usage.ru_maxrss / 1024)}});
        return json(201, std::string("{\"id\":\"") + jsonEscape(id) + "\",\"kind\":\"" + (audio ? "audio" : "clip") + "\"}");
    }

    // Everything below takes a JSON object (or nothing) as its body.
    Json body;
    if (!parseBody(request.body, body))
    {
        return error(400, "the body must be a JSON object");
    }
    Fields fields(body);
    auto const channelOf = [&](int& channel) {
        std::int64_t value = 1;
        fields.integer("channel", value);
        channel = static_cast<int>(std::clamp<std::int64_t>(value, 0, 1000));
        return fields.error().empty() && channel >= 1 && channel <= engine.config().channels;
    };

    if (path.rfind("/api/v1/channels/", 0) == 0)
    {
        int const channel = pathIndex(path, "/api/v1/channels/");
        if (channel < 1 || channel > engine.config().channels)
        {
            return error(404, "unknown channel");
        }
        if (method != "POST")
        {
            return error(404, "not found");
        }
        return channelCommand(engine, channel, suffixAfter(path, "/"), body);
    }
    if (path == "/api/v1/exports" && method == "GET")
    {
        return json(200, engine.exportsJson());
    }
    if (path.rfind("/api/v1/exports/", 0) == 0)
    {
        auto rest = path.substr(std::string("/api/v1/exports/").size());
        bool const file = rest.size() > 5 && rest.compare(rest.size() - 5, 5, "/file") == 0;
        auto const id = file ? rest.substr(0, rest.size() - 5) : rest;
        if (file && method == "GET")
        {
            std::string filePath;
            std::string name;
            if (!engine.exportFile(id, filePath, name))
            {
                return error(404, "unknown or unfinished export");
            }
            HttpResponse response;
            response.contentType = name.size() > 4 && name.compare(name.size() - 4, 4, ".mov") == 0 ? "video/quicktime" : "video/mp4";
            response.filePath = filePath;
            response.cacheControl = "no-store";
            response.headers.emplace_back("Content-Disposition", "attachment; filename=\"" + name + "\"");
            return response;
        }
        if (!file && method == "DELETE")
        {
            if (!engine.deleteExport(id))
            {
                return error(404, "unknown export");
            }
            HttpResponse response;
            response.status = 204;
            return response;
        }
        return error(404, "not found");
    }
    if (path == "/api/v1/workers" && method == "GET")
    {
        return json(200, engine.workersJson());
    }
    if (path == "/api/v1/renders" && method == "GET")
    {
        return json(200, engine.rendersJson());
    }
    if (path.rfind("/api/v1/renders/", 0) == 0 && method == "DELETE")
    {
        auto const id = path.substr(std::string("/api/v1/renders/").size());
        if (!engine.cancelRender(id))
        {
            return error(404, "unknown render");
        }
        HttpResponse response;
        response.status = 204;
        return response;
    }
    if (path == "/api/v1/operators" && method == "GET")
    {
        return json(200, engine.operatorsJson());
    }
    if (path.rfind("/api/v1/operators/", 0) == 0)
    {
        int const op = pathIndex(path, "/api/v1/operators/");
        if (engine.operators().find(op) == nullptr)
        {
            return error(404, "unknown operator");
        }
        // The exact paths only: /api/v1/operators/{o}, /control, /multiview/layout, /multiview/preview.jpg.
        auto const base = "/api/v1/operators/" + std::to_string(op);
        if (path.rfind(base, 0) != 0 || (path.size() > base.size() && path[base.size()] != '/'))
        {
            return error(404, "not found");
        }
        auto const rest = path.substr(base.size());
        if (rest.empty() && method == "GET")
        {
            return json(200, engine.operatorJson(op));
        }
        // The multiview (docs/plans/multiview.md §3): its layout for click mapping, and its picture as a JPEG.
        if (rest == "/multiview/layout" && method == "GET")
        {
            auto const operators = engine.operators();
            auto const& cfg = engine.config();
            std::vector<int> cameras;
            for (auto const& camera : cfg.cameras)
            {
                cameras.push_back(camera.index);
            }
            auto const layout = multiviewLayout(cfg.format.width, cfg.format.height, operators.find(op)->channels, cameras);
            auto const rect = [](MultiviewRect const& r) {
                return "\"x\":" + std::to_string(r.x) + ",\"y\":" + std::to_string(r.y) + ",\"w\":" + std::to_string(r.w) + ",\"h\":" + std::to_string(r.h);
            };
            std::string out = "{\"operator\":" + std::to_string(op) + ",\"enabled\":" + (operators.find(op)->multiview ? "true" : "false") +
                              ",\"width\":" + std::to_string(layout.width) + ",\"height\":" + std::to_string(layout.height) + ",\"header\":{" +
                              rect(layout.header) + "},\"tiles\":[";
            for (std::size_t i = 0; i < layout.tiles.size(); ++i)
            {
                auto const& tile = layout.tiles[i];
                out += (i > 0 ? "," : "") + std::string("{\"kind\":\"") + tile.kind + "\",\"index\":" + std::to_string(tile.index) + "," + rect(tile.rect) + "}";
            }
            return json(200, out + "]}");
        }
        if (rest == "/multiview/preview.jpg" && method == "GET")
        {
            if (!engine.operators().find(op)->multiview)
            {
                return error(404, "operator " + std::to_string(op) + " has no multiview (OP" + std::to_string(op) + "_MULTIVIEW)");
            }
            return jpeg(engine.multiviewPreviewJpeg(op));
        }
        if (rest == "/control" && method == "POST")
        {
            auto const* list = body.get("channels");
            if (list == nullptr || list->kind != Json::Kind::Array)
            {
                return error(400, "channels must be an array of channels");
            }
            std::vector<int> channels;
            for (auto const& item : list->items)
            {
                auto const channel = item.kind == Json::Kind::Number ? jsonInt(item) : std::nullopt;
                if (!channel || *channel < 1 || *channel > engine.config().channels)
                {
                    return error(400, "channels must be an array of channels");
                }
                channels.push_back(static_cast<int>(*channel));
            }
            std::string problem;
            switch (engine.setControl(op, channels, problem))
            {
            case Operators::Control::Ok:
                return json(200, engine.statusJson());
            case Operators::Control::UnknownOperator:
                return error(404, problem);
            case Operators::Control::Invalid:
                return error(400, problem);
            case Operators::Control::Unsaved:
                return error(500, problem);
            }
        }
        return error(404, "not found");
    }
    if (path == "/api/v1/clips" && method == "GET")
    {
        std::string out = "[";
        auto const names = engine.tagNameMap();
        for (auto const& clip : engine.clips())
        {
            out += (out.size() > 1 ? "," : "") + clipJson(clip, engine, &names);
        }
        return json(200, out + "]");
    }
    if (path == "/api/v1/clips" && method == "POST")
    {
        int channel = 1;
        if (!channelOf(channel))
        {
            return error(fields.error().empty() ? 404 : 400, fields.error().empty() ? "unknown channel" : fields.error());
        }
        std::string name;
        std::string colour;
        std::string tags;
        bool allAngles = false;
        bool force = false;
        fields.string("name", name);
        fields.string("colour", colour);
        fields.string("tags", tags);
        fields.boolean("all_angles", allAngles);
        fields.boolean("force", force);
        bool postRoll = true; // ON unless the request turns it off
        fields.boolean("post_roll", postRoll);
        if (!fields.error().empty())
        {
            return error(400, fields.error());
        }
        // `angles`: the cameras to clip, one clip each in one group (docs/plans/multiview.md §4).
        std::vector<int> angles;
        if (auto const* list = body.get("angles"))
        {
            if (list->kind != Json::Kind::Array)
            {
                return error(400, "angles must be an array of cameras");
            }
            for (auto const& item : list->items)
            {
                auto const camera = item.kind == Json::Kind::Number ? jsonInt(item) : std::nullopt;
                if (!camera)
                {
                    return error(400, "angles must be an array of cameras");
                }
                if (*camera < 1 || *camera > engine.config().inputs)
                {
                    return error(400, "angles: unknown camera " + std::to_string(*camera));
                }
                angles.push_back(static_cast<int>(*camera));
            }
        }
        std::string problem;
        if (auto const bad = engine.checkTagNames(tags); !bad.empty())
        {
            return error(400, bad);
        }
        // The tags it names are made only when the clip is (a failed create takes them back).
        auto const tagsBefore = engine.tags();
        auto const id = engine.createClip(channel, name, allAngles, force, problem, colour, tags.empty() ? std::string{} : engine.tagIdsFor(tags), angles, postRoll);
        if (id.empty())
        {
            engine.setTags(tagsBefore);
            // 409 only for the protection cap: the caller may retry with force.
            return error(problem.rfind("protected ranges", 0) == 0 ? 409 : 400, problem);
        }
        return json(201, std::string("{\"id\":\"") + jsonEscape(id) + "\"}");
    }
    if (path.rfind("/api/v1/clips/", 0) == 0)
    {
        auto const id = pathId(path, "/api/v1/clips/");
        auto const action = path.find('/', std::string("/api/v1/clips/").size()) == std::string::npos ? std::string{} : suffixAfter(path, "/");
        if (action.empty() && method == "GET")
        {
            auto const clip = engine.clip(id);
            return clip.id.empty() ? error(404, "unknown clip") : json(200, clipJson(clip, engine));
        }
        if (action.empty() && method == "PATCH")
        {
            return patchClip(engine, id, body);
        }
        if (action.empty() && method == "DELETE")
        {
            return engine.deleteClip(id) ? json(200, "{\"deleted\":true}") : error(404, "unknown clip");
        }
        if (action == "export" && method == "POST")
        {
            std::string problem;
            auto const dir = engine.exportClip(id, problem);
            if (dir.empty())
            {
                return error(problem == "unknown clip" ? 404 : 400, problem);
            }
            return json(200, std::string("{\"path\":\"") + jsonEscape(dir) + "\"}");
        }
        if (action == "copy" && method == "POST")
        {
            std::string name;
            fields.string("name", name);
            auto const copy = engine.copyClip(id, name);
            if (copy.empty())
            {
                return error(404, "unknown clip");
            }
            return json(201, clipJson(engine.clip(copy), engine));
        }
        if (action == "consolidate" && method == "POST")
        {
            std::string problem;
            if (!engine.consolidate(id, problem))
            {
                return error(problem == "unknown clip" ? 404 : 400, problem);
            }
            return json(200, "{\"consolidated\":true}");
        }
        if (action == "exports" && method == "POST")
        {
            // To the export archive: {format: mp4 | prores}.
            // apply_speed: played at the clip's speed (or `speed`) as playout does; else the stored frames as they are.
            std::string format = "mp4";
            fields.string("format", format);
            bool applySpeed = false;
            fields.boolean("apply_speed", applySpeed);
            double speed = 0;
            bool const hasSpeed = fields.number("speed", speed);
            if (applySpeed && !hasSpeed)
            {
                speed = engine.clip(id).speed;
            }
            if (!applySpeed && !hasSpeed)
            {
                speed = 0;
            }
            // where: auto | local | a worker's name (docs/plans/remote-workers.md §3; on a worker since phase 2).
            std::string where = "auto";
            fields.string("where", where);
            if (!fields.error().empty())
            {
                return error(400, fields.error());
            }
            std::string problem;
            auto const job = engine.startExport(id, format, speed, problem, where);
            if (job.empty())
            {
                return error(problem.rfind("not found", 0) == 0 ? 404 : 400, problem);
            }
            return json(202, engine.exportJson(job));
        }
        if (action == "render" && method == "POST")
        {
            // Render ahead: {engine: rife|nvof|dis, speed: 0.05–1, preset?: fast|balanced|quality (dis)}.
            Engine::RenderRequest render;
            render.clipId = id;
            if (!fields.string("engine", render.engine))
            {
                return error(400, "engine is required (rife, nvof or dis)");
            }
            if (!fields.number("speed", render.speed))
            {
                return error(400, "speed is required (0.05 to 1)");
            }
            std::string preset;
            if (fields.string("preset", preset))
            {
                bool ok = false;
                render.preset = parsePreset(preset, &ok);
                if (!ok)
                {
                    return error(400, "preset must be fast, balanced or quality");
                }
            }
            // where: auto (default) | local | a worker's name (docs/plans/remote-workers.md §3).
            fields.string("where", render.where);
            if (!fields.error().empty())
            {
                return error(400, fields.error());
            }
            std::string problem;
            auto const job = engine.startRender(render, problem);
            if (job.empty())
            {
                return error(problem.rfind("not found", 0) == 0 ? 404 : 400, problem);
            }
            return json(202, engine.renderJson(job));
        }
        return error(404, "not found");
    }
    if (path.rfind("/api/v1/shotbox/", 0) == 0 && method == "POST")
    {
        auto const id = pathId(path, "/api/v1/shotbox/");
        int channel = 1;
        if (!channelOf(channel))
        {
            return error(fields.error().empty() ? 404 : 400, fields.error().empty() ? "unknown channel" : fields.error());
        }
        if (engine.clip(id).id.empty() && engine.playlist(id).id.empty())
        {
            return error(404, "unknown clip or playlist");
        }
        auto const state = engine.shotClick(channel, id);
        return json(200, std::string("{\"state\":\"") + shotStateName(state) + "\"}");
    }
    // The shared tag list (docs/concepts/clip-tags.md). GET: every tag of the list or of a clip with the clips that
    // have it and its colour, most used first. POST {"name", "colour"?} adds one; PUT {"tags"} replaces the list; PUT
    // {"rename":{"from","to"}} renames one on the list and on every clip; PUT {"colour":{"name","colour"}} sets a tag's
    // colour ("#rrggbb"; "" takes it away).
    if (path == "/api/v1/tags" && (method == "GET" || method == "POST" || method == "PUT"))
    {
        auto const answer = [&](std::string const& extra = {}) {
            std::string out = "{\"tags\":[";
            bool first = true;
            for (auto const& use : engine.tagUse())
            {
                out += std::string(first ? "" : ",") + "{\"name\":\"" + jsonEscape(use.name) + "\",\"clips\":" + std::to_string(use.clips) + ",\"colour\":\"" + use.colour + "\"}";
                first = false;
            }
            return json(200, out + "]" + extra + "}");
        };
        std::string problem;
        if (method == "POST")
        {
            std::string name;
            fields.string("name", name);
            if (!engine.addTag(name, problem))
            {
                return error(400, problem);
            }
            std::string colour;
            if (fields.string("colour", colour) && !colour.empty() && !engine.setTagColour(name, colour, problem))
            {
                return error(400, problem);
            }
        }
        else if (method == "PUT")
        {
            // {"colour": {"name", "colour"}}: a tag's colour ("" takes it away).
            if (auto const* colour = body.get("colour"))
            {
                Fields parts(*colour);
                std::string name;
                std::string value;
                if (colour->kind != Json::Kind::Object || !parts.string("name", name) || !parts.string("colour", value))
                {
                    return error(400, "colour needs name and colour");
                }
                if (!engine.setTagColour(name, value, problem))
                {
                    return error(400, problem);
                }
                return answer();
            }
            if (auto const* rename = body.get("rename"))
            {
                Fields names(*rename);
                std::string from;
                std::string to;
                if (rename->kind != Json::Kind::Object || !names.string("from", from) || !names.string("to", to))
                {
                    return error(400, "rename needs from and to");
                }
                int changed = 0;
                if (!engine.renameTag(from, to, problem, changed))
                {
                    return error(400, problem);
                }
                return answer(",\"renamed\":" + std::to_string(changed));
            }
            auto const* tags = body.get("tags");
            std::vector<std::string> list;
            if (tags == nullptr || !readTagList(*tags, list, problem))
            {
                return error(400, tags == nullptr ? "tags or rename is needed" : problem);
            }
            engine.setTagList(list);
        }
        return answer();
    }
    // Marks (SPECIFICATION.md §7): {"channel": n} marks the channel's position, {"tai_ns", "camera"} a given point.
    if (path == "/api/v1/marks")
    {
        if (method == "GET")
        {
            std::string out = "[";
            for (auto const& mark : engine.marks())
            {
                out += (out.size() > 1 ? "," : "") + engine.markJson(mark);
            }
            return json(200, out + "]");
        }
        if (method == "POST")
        {
            std::string name;
            fields.string("name", name);
            std::int64_t channel = 0;
            std::uint64_t tai = 0;
            std::int64_t camera = 0;
            Engine::Mark mark;
            if (fields.integer("channel", channel))
            {
                mark = engine.addMark(static_cast<int>(channel), name);
                if (mark.id.empty())
                {
                    return error(404, "unknown channel");
                }
            }
            else if (fields.unsignedInt("tai_ns", tai) && fields.integer("camera", camera))
            {
                mark = engine.addMarkAt(tai, static_cast<int>(camera), name);
                if (mark.id.empty())
                {
                    return error(400, "unknown camera");
                }
            }
            else
            {
                return error(400, fields.error().empty() ? "channel, or tai_ns and camera, is required" : fields.error());
            }
            return json(201, engine.markJson(mark));
        }
        if (method == "DELETE")
        {
            engine.clearMarks();
            return json(200, "{\"deleted\":true}");
        }
        return error(405, "method not allowed");
    }
    if (path.rfind("/api/v1/marks/", 0) == 0)
    {
        auto const id = pathId(path, "/api/v1/marks/");
        if (method == "PUT" || method == "PATCH")
        {
            std::string name;
            if (!fields.string("name", name))
            {
                return missing(fields, "name");
            }
            if (!engine.renameMark(id, name))
            {
                return error(404, "unknown mark");
            }
            for (auto const& mark : engine.marks())
            {
                if (mark.id == id)
                {
                    return json(200, engine.markJson(mark));
                }
            }
        }
        if (method == "DELETE")
        {
            return engine.deleteMark(id) ? json(200, "{\"deleted\":true}") : error(404, "unknown mark");
        }
        return error(405, "method not allowed");
    }
    if (path == "/api/v1/audio" && method == "GET")
    {
        std::string out = "[";
        for (auto const& item : engine.audioItems())
        {
            out += (out.size() > 1 ? "," : "") + audioItemJson(item);
        }
        return json(200, out + "]");
    }
    if (path.rfind("/api/v1/audio/", 0) == 0)
    {
        auto const id = pathId(path, "/api/v1/audio/");
        auto item = engine.audioItem(id);
        if (item.id.empty())
        {
            return error(404, "unknown audio item");
        }
        if (method == "GET")
        {
            return json(200, audioItemJson(item));
        }
        if (method == "PUT")
        {
            std::string name;
            if (!fields.string("name", name) || name.empty())
            {
                return missing(fields, "name");
            }
            engine.renameAudioItem(id, name);
            return json(200, audioItemJson(engine.audioItem(id)));
        }
        if (method == "DELETE")
        {
            return engine.deleteAudioItem(id) ? json(200, "{\"deleted\":true}") : error(404, "unknown audio item");
        }
        return error(404, "not found");
    }
    if (path == "/api/v1/playlists" && method == "GET")
    {
        auto const clips = engine.clips();
        std::string out = "[";
        for (auto const& playlist : engine.playlists())
        {
            out += (out.size() > 1 ? "," : "") + playlistJson(playlist, clips, false, period);
        }
        return json(200, out + "]");
    }
    if (path == "/api/v1/playlists" && method == "POST")
    {
        std::string name;
        fields.string("name", name);
        std::vector<PlaylistEntry> entries;
        std::string problem;
        if (!fields.error().empty() || !readEntries(body, entries, problem))
        {
            return error(400, fields.error().empty() ? problem : fields.error());
        }
        if (auto const unknown = unknownClip(entries, engine.clips()); !unknown.empty())
        {
            return error(400, "unknown clip " + unknown);
        }
        bool loop = false;
        if (fields.has("loop") && !fields.boolean("loop", loop))
        {
            return error(400, fields.error());
        }
        AuxTrack aux;
        if (auto const* item = body.get("aux"); item != nullptr && !readAux(*item, aux, problem))
        {
            return error(400, problem);
        }
        if (!engine.auxSourceExists(aux.source))
        {
            return error(400, "unknown aux source " + aux.source);
        }
        auto const id = engine.createPlaylist(name, entries, loop, aux);
        return json(201, std::string("{\"id\":\"") + jsonEscape(id) + "\"}");
    }
    if (path.rfind("/api/v1/playlists/", 0) == 0)
    {
        auto const id = pathId(path, "/api/v1/playlists/");
        auto const action = path.find('/', std::string("/api/v1/playlists/").size()) == std::string::npos ? std::string{} : suffixAfter(path, "/");
        auto playlist = engine.playlist(id);
        if (playlist.id.empty())
        {
            return error(404, "unknown playlist");
        }
        if (action.empty() && method == "GET")
        {
            return json(200, playlistJson(playlist, engine.clips(), true, period));
        }
        if (action.empty() && method == "PUT")
        {
            // The given name and entries replace the stored ones.
            fields.string("name", playlist.name);
            if (fields.has("loop"))
            {
                fields.boolean("loop", playlist.loop);
            }
            std::vector<PlaylistEntry> entries;
            std::string problem;
            if (!fields.error().empty() || !readEntries(body, entries, problem))
            {
                return error(400, fields.error().empty() ? problem : fields.error());
            }
            auto const clips = engine.clips();
            if (auto const unknown = unknownClip(entries, clips, playlist.entries); !unknown.empty())
            {
                return error(400, "unknown clip " + unknown);
            }
            if (fields.has("entries") || fields.has("clips"))
            {
                playlist.entries = entries;
            }
            // A partial aux object changes only its fields; a source that is not the stored one must exist.
            if (auto const* item = body.get("aux"))
            {
                auto const before = playlist.aux.source;
                if (!readAux(*item, playlist.aux, problem))
                {
                    return error(400, problem);
                }
                if (playlist.aux.source != before && !engine.auxSourceExists(playlist.aux.source))
                {
                    return error(400, "unknown aux source " + playlist.aux.source);
                }
            }
            if (!engine.updatePlaylist(playlist))
            {
                return error(404, "unknown playlist");
            }
            return json(200, playlistJson(engine.playlist(id), clips, true, period));
        }
        if (action.empty() && method == "DELETE")
        {
            return engine.deletePlaylist(id) ? json(200, "{\"deleted\":true}") : error(404, "unknown playlist");
        }
        if ((action == "play" || action == "cue") && method == "POST")
        {
            int channel = 1;
            if (!channelOf(channel))
            {
                return error(fields.error().empty() ? 404 : 400, fields.error().empty() ? "unknown channel" : fields.error());
            }
            // `index` (optional, 0-based): from that entry instead of the first one that plays.
            std::int64_t index = -1;
            if (fields.has("index") && (!fields.integer("index", index) || index < 0 || index >= static_cast<std::int64_t>(playlist.entries.size())))
            {
                return error(400, fields.error().empty() ? "index must be an entry of the playlist" : fields.error());
            }
            if (!engine.playPlaylist(channel, id, action == "play", static_cast<int>(index)))
            {
                return error(400, index >= 0 ? "the entry's clip does not exist" : "the playlist has no clip to play");
            }
            return json(200, engine.statusJson());
        }
        return error(404, "not found");
    }
    if (path == "/api/v1/control" && method == "POST")
    {
        int channel = 1;
        if (!channelOf(channel))
        {
            return error(fields.error().empty() ? 404 : 400, fields.error().empty() ? "unknown channel" : fields.error());
        }
        std::string action;
        fields.string("action", action);
        if (action == "play")
        {
            engine.play(channel);
        }
        else if (action == "pause")
        {
            engine.pause(channel);
        }
        else if (action == "live")
        {
            engine.live(channel);
        }
        else if (action == "stop")
        {
            engine.stop(channel);
        }
        else if (action == "in")
        {
            engine.markIn(channel);
        }
        else if (action == "out")
        {
            engine.markOut(channel);
        }
        else if (action == "scrub")
        {
            std::int64_t frames = 0;
            if (!fields.integer("value", frames))
            {
                return missing(fields, "value");
            }
            engine.scrubFrames(channel, static_cast<int>(std::clamp<std::int64_t>(frames, -10000000, 10000000)));
        }
        else if (action == "speed")
        {
            double speed = 1;
            if (!fields.number("value", speed))
            {
                return missing(fields, "value");
            }
            if (speed < -1.0 || speed > 2.0)
            {
                return error(400, "value must be between -1 and 2");
            }
            engine.setSpeed(channel, speed);
        }
        else
        {
            return error(400, "action must be play, pause, stop, live, in, out, scrub or speed");
        }
        return json(200, engine.statusJson());
    }
    return error(404, "not found");
}
} // namespace

HttpResponse handleApi(Engine& engine, HttpRequest const& request, std::string const& indexHtml, std::string const& operatorHtml)
{
    // Instance sync (SPECIFICATION.md §14.2): what a write changed is one batch, committed before its answer goes. An
    // /api/v1 write of the catalog or a channel runs under the engine lock with its commit (Engine::syncWrite), so no
    // capture comes between its engine calls. Writes that take long without the engine (uploads, a clip's export or
    // consolidation, the config import) and the job lists (their own locks) are committed after their handler.
    auto const& path = request.path;
    // /api/v2 (SPECIFICATION.md §14.8): the commands and the reads that stay; the sync socket and the state below.
    if (path.rfind("/api/v2/", 0) == 0 && path != "/api/v2/sync" && path != "/api/v2/state" && path.rfind("/api/v2/state/", 0) != 0)
    {
        if (!engine.bufferReady())
        {
            return v2ErrorResponse(engine, 503, "not_ready", "the buffer is being indexed");
        }
        auto response = handleApiV2(engine, request);
        // A command (cue, play, speed, angle, mode) starts the flows of its next grains now.
        if (request.method != "GET" && !request.method.empty())
        {
            engine.planFlows();
        }
        return response;
    }
    bool const write = request.method != "GET" && !request.method.empty() && engine.bufferReady();
    auto const under = [&] {
        if (!write)
        {
            return false;
        }
        auto const tail = suffixAfter(path, "/");
        if (path.rfind("/api/v1/clips", 0) == 0)
        {
            return tail != "export" && tail != "exports" && tail != "consolidate" && tail != "render";
        }
        for (char const* prefix : {"/api/v1/playlists", "/api/v1/tags", "/api/v1/marks", "/api/v1/audio", "/api/v1/channels/", "/api/v1/control", "/api/v1/shotbox/",
                 "/api/v1/operators/"})
        {
            if (path.rfind(prefix, 0) == 0)
            {
                return true;
            }
        }
        return false;
    }();
    HttpResponse response;
    if (under)
    {
        response = engine.syncWrite([&] { return respond(engine, request, indexHtml, operatorHtml); }).first;
    }
    else
    {
        response = respond(engine, request, indexHtml, operatorHtml);
        if (write)
        {
            engine.commitSync();
        }
    }
    // A change of the lists clients show: the status says so at once (lists_version), every client reads them again.
    if (request.method != "GET" && !request.method.empty() && response.status < 400)
    {
        for (char const* prefix : {"/api/v1/clips", "/api/v1/playlists", "/api/v1/tags", "/api/v1/marks", "/api/v1/audio", "/api/v1/uploads", "/api/v1/config/import"})
        {
            if (path.rfind(prefix, 0) == 0)
            {
                engine.listsChanged();
                break;
            }
        }
    }
    // A command (cue, play, speed, angle, mode) starts the flows of its next grains now, not at the next grain.
    if (request.method != "GET" && engine.bufferReady())
    {
        engine.planFlows();
    }
    return response;
}
void logUploadStarted(HttpRequest const& request, std::uint64_t bytes)
{
    auto const type = request.headers.find("content-type");
    logInfo("upload_started", {{"name", queryValue(request.query, "name")}, {"bytes", std::to_string(bytes)},
                                  {"content_type", type == request.headers.end() ? std::string{} : type->second}});
}

void logUploadFailed(HttpRequest const& request, std::uint64_t bytes, int status, std::string const& reason)
{
    logWarn("upload_failed", {{"name", queryValue(request.query, "name")}, {"bytes", std::to_string(bytes)}, {"http_status", std::to_string(status)},
                                 {"reason", reason}});
}
} // namespace replay
