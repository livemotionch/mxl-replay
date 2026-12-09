// /api/v2 (SPECIFICATION.md §14.8): one command per user action, answered {epoch, rev[, id …]} once its batch is
// committed (Engine::syncWrite), errors {"error":{code,message},epoch,rev[,current]}, `if_rev` on every command whose
// path names one entity or entry. The reads that stay (§14.10) answer as before, at /api/v2.
#include "ops/api.hpp"

#include "media/timebase.hpp"
#include "mxl/gpu_flows.hpp"
#include "ops/preview.hpp"
#include "playout/multiview.hpp"
#include "playout/transition.hpp"
#include "library/tags.hpp"
#include "util/json.hpp"
#include "util/logging.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <limits>
#include <cstring>
#include <filesystem>
#include <optional>
#include <sstream>

namespace replay
{
namespace
{
// A request body's fields; a field of the wrong type sets error() (the first wins).
class Fields
{
public:
    explicit Fields(Json const& body)
        : body_(body)
    {
    }
    [[nodiscard]] bool has(char const* key) const { return body_.get(key) != nullptr; }
    [[nodiscard]] bool isNull(char const* key) const
    {
        auto const* field = body_.get(key);
        return field != nullptr && field->kind == Json::Kind::Null;
    }
    // Strict: a number is a JSON number, a boolean true or false, a string a string ("0.5" is not a number).
    bool number(char const* key, double& value) { return read(key, value, jsonDouble, "a number", Json::Kind::Number); }
    bool integer(char const* key, std::int64_t& value) { return read(key, value, jsonInt, "an integer", Json::Kind::Number); }
    bool unsignedInt(char const* key, std::uint64_t& value) { return read(key, value, jsonUnsigned, "a non-negative integer", Json::Kind::Number); }
    bool boolean(char const* key, bool& value) { return read(key, value, jsonBool, "true or false", Json::Kind::Bool); }
    bool string(char const* key, std::string& value) { return read(key, value, jsonText, "a string", Json::Kind::String); }
    void invalid(std::string const& key, std::string const& expected)
    {
        if (error_.empty())
        {
            error_ = key + " must be " + expected;
        }
    }
    [[nodiscard]] std::string const& error() const { return error_; }

private:
    template <typename T, typename Convert>
    bool read(char const* key, T& value, Convert convert, char const* expected, Json::Kind kind)
    {
        auto const* field = body_.get(key);
        if (field == nullptr)
        {
            return false;
        }
        auto const converted = field->kind == kind ? convert(*field) : std::nullopt;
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

// Every string (and member name) of a parsed body is UTF-8 (a \u escape may make a lone surrogate).
bool utf8Throughout(Json const& value)
{
    if (value.kind == Json::Kind::String)
    {
        return validUtf8(value.text);
    }
    return std::all_of(value.items.begin(), value.items.end(), utf8Throughout) &&
           std::all_of(value.members.begin(), value.members.end(), [](auto const& member) { return validUtf8(member.first) && utf8Throughout(member.second); });
}

bool parseBody(std::string const& text, Json& body)
{
    if (text.find_first_not_of(" \t\r\n") == std::string::npos)
    {
        body.kind = Json::Kind::Object;
        return true;
    }
    return validUtf8(text) && parseJson(text, body) && body.kind == Json::Kind::Object && utf8Throughout(body);
}

// A command's JSON body at most (the config import, a production's whole catalog, may be larger: kImportBodyBytes).
constexpr std::size_t kBodyBytes = 1u << 20;
constexpr std::size_t kImportBodyBytes = 256u << 20;

std::string queryValue(std::string const& query, std::string const& key)
{
    std::size_t start = 0;
    while (start <= query.size())
    {
        auto const end = std::min(query.find('&', start), query.size());
        auto const item = query.substr(start, end - start);
        if (item.rfind(key + "=", 0) == 0)
        {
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

bool hasQuery(std::string const& query, std::string const& key)
{
    std::size_t start = 0;
    while (start <= query.size())
    {
        auto const end = std::min(query.find('&', start), query.size());
        auto const item = query.substr(start, end - start);
        if (item == key || item.rfind(key + "=", 0) == 0)
        {
            return true;
        }
        start = end + 1;
    }
    return false;
}

HttpResponse json(int status, std::string body)
{
    HttpResponse response;
    response.status = status;
    response.contentType = "application/json";
    response.body = std::move(body);
    return response;
}

std::string jq(std::string const& text)
{
    return "\"" + jsonEscape(text) + "\"";
}

int statusOf(std::string const& code)
{
    if (code == "bad_request" || code == "no_frame")
    {
        return 400;
    }
    if (code == "not_found")
    {
        return 404;
    }
    if (code == "too_large")
    {
        return 413;
    }
    if (code == "not_ready")
    {
        return 503;
    }
    if (code == "internal")
    {
        return 500;
    }
    return 409;
}

using Answer = Engine::Answer;

Answer bad(std::string message)
{
    return Engine::failed("bad_request", std::move(message));
}

Answer badFields(Fields const& fields, std::string const& otherwise)
{
    return bad(fields.error().empty() ? otherwise : fields.error());
}

// The answer of a command once its batch is committed.
HttpResponse finish(Answer const& answer, Engine::Written const& written)
{
    auto const head = "\"epoch\":" + jq(written.epoch) + ",\"rev\":" + std::to_string(written.rev);
    if (!answer.ok())
    {
        auto body = "{\"error\":{\"code\":" + jq(answer.code) + ",\"message\":" + jq(answer.message) + "}," + head;
        if (!answer.current.empty())
        {
            body += ",\"current\":" + answer.current;
        }
        for (auto const& [name, value] : answer.members)
        {
            body += ",\"" + name + "\":" + value;
        }
        return json(answer.status != 200 ? answer.status : statusOf(answer.code), body + "}");
    }
    auto body = "{" + head;
    for (auto const& [name, value] : answer.members)
    {
        body += ",\"" + name + "\":" + value;
    }
    return json(answer.status, body + "}");
}

std::vector<std::string> segmentsOf(std::string const& path)
{
    std::vector<std::string> out;
    std::stringstream in(path);
    std::string part;
    while (std::getline(in, part, '/'))
    {
        if (!part.empty())
        {
            out.push_back(part);
        }
    }
    return out;
}

int indexOf(std::string const& text)
{
    if (text.empty() || text.size() > 6 || text.find_first_not_of("0123456789") != std::string::npos)
    {
        return 0;
    }
    return std::stoi(text);
}

// The entity (or entry) a path names: if_rev compares with its rev.
struct Target
{
    int collection = -1;
    std::string id;
    std::string item;
};

std::optional<Target> targetOf(std::vector<std::string> const& s)
{
    if (s.size() < 2)
    {
        return std::nullopt;
    }
    auto const& c = s[0];
    if (c == "channels")
    {
        return Target{Engine::kSyncChannels, s[1], {}};
    }
    if (c == "operators")
    {
        return Target{Engine::kSyncOperators, s[1], {}};
    }
    if (c == "clips")
    {
        return Target{Engine::kSyncClips, s[1], {}};
    }
    if (c == "playlists")
    {
        if (s.size() >= 4 && s[2] == "entries")
        {
            return Target{Engine::kSyncPlaylists, s[1], s[3]};
        }
        return Target{Engine::kSyncPlaylists, s[1], {}};
    }
    if (c == "tags" && s[1] != "order")
    {
        return Target{Engine::kSyncTags, s[1], {}};
    }
    if (c == "marks")
    {
        return Target{Engine::kSyncMarks, s[1], {}};
    }
    if (c == "audio")
    {
        return Target{Engine::kSyncAudio, s[1], {}};
    }
    return std::nullopt;
}

// Entry fields (SPECIFICATION.md §14.8) onto `entry`: speed, end, auto_advance, transition, transition_frames,
// audio_frames, own_audio, skip; `clip_id` when `clip` is not null. `speedNull`: the body has "speed": null.
Answer readEntry(Json const& body, PlaylistEntry& entry, std::string* clip, bool* speedGiven, bool* speedNull)
{
    Fields fields(body);
    if (clip != nullptr && fields.has("clip_id") && (!fields.string("clip_id", *clip) || clip->empty()))
    {
        return bad("clip_id must be a clip id");
    }
    if (speedNull != nullptr)
    {
        *speedNull = fields.isNull("speed");
    }
    bool const given = !fields.isNull("speed") && fields.number("speed", entry.speed);
    if (speedGiven != nullptr)
    {
        *speedGiven = given;
    }
    if (given && (entry.speed < kMinClipSpeed || entry.speed > kMaxClipSpeed))
    {
        return bad("speed must be between 0.01 and 2");
    }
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
        return bad(fields.error());
    }
    std::string problem;
    if (!readEntryTransition(body, entry, problem))
    {
        return bad(problem);
    }
    return {};
}

// A JPEG (`maxAge` seconds of cache: a clip's IN frame does not change); 404 not_found without a picture.
HttpResponse jpeg(Engine& engine, std::vector<std::uint8_t> const& bytes, int maxAge = 0)
{
    if (bytes.empty())
    {
        return v2ErrorResponse(engine, 404, "not_found", "no picture");
    }
    HttpResponse response;
    response.contentType = "image/jpeg";
    response.body.assign(reinterpret_cast<char const*>(bytes.data()), bytes.size());
    response.cacheControl = maxAge > 0 ? "max-age=" + std::to_string(maxAge) : "no-store";
    return response;
}

// The reads that stay (§14.10): the previews, the multiview's layout and picture, an export's file, NMOS, the map.
std::optional<HttpResponse> read(Engine& engine, std::vector<std::string> const& s, HttpRequest const& request)
{
    auto const& cfg = engine.config();
    auto const& c = s[0];
    if (s.size() == 1 && c == "nmos")
    {
        return json(200, nmosJson(engine));
    }
    // GPU flows with their counters and the recording budget (IMPLEMENTATION_PLAN.md 83; the states are in the config).
    if (s.size() == 1 && c == "gpu-flows")
    {
        auto body = gpuFlowsStatus().json();
        body.insert(body.size() - 1, ",\"record_capacity\":" + recordCapacityJson(recordCapacity()));
        return json(200, body);
    }
    if (s.size() == 2 && c == "preview" && s[1] == "map")
    {
        return json(200, previewMapJson(cfg));
    }
    bool const preview = s.size() == 3 && s[2] == "preview.jpg";
    // Never both (SPECIFICATION.md §8.6): with the WebRTC mosaic no live camera or channel JPEG is made. A camera's
    // stored frame at a position (?tai_ns=, the synced pick) is not in the mosaic and still answers.
    if (preview && cfg.previewMode == "webrtc" && (c == "channels" || (c == "cameras" && queryValue(request.query, "tai_ns").empty())))
    {
        return v2ErrorResponse(engine, 404, "not_found", "the previews are WebRTC (REPLAY_PREVIEW_MODE=webrtc), see /api/v2/preview/map");
    }
    if (preview && c == "cameras")
    {
        int const camera = indexOf(s[1]);
        if (camera < 1 || camera > cfg.inputs)
        {
            return v2ErrorResponse(engine, 404, "not_found", "unknown camera");
        }
        if (auto const at = queryValue(request.query, "tai_ns"); !at.empty())
        {
            Json number;
            number.kind = Json::Kind::Number;
            number.text = at;
            auto const ns = jsonUnsigned(number);
            if (!ns)
            {
                return v2ErrorResponse(engine, 400, "bad_request", "tai_ns must be a non-negative integer");
            }
            return jpeg(engine, engine.cameraPreviewJpegAt(camera, *ns));
        }
        return jpeg(engine, engine.cameraPreviewJpeg(camera));
    }
    if (preview && c == "channels")
    {
        int const channel = indexOf(s[1]);
        if (channel < 1 || channel > cfg.channels)
        {
            return v2ErrorResponse(engine, 404, "not_found", "unknown channel");
        }
        return jpeg(engine, engine.previewJpeg(channel));
    }
    if (s.size() == 3 && c == "clips" && s[2] == "thumbnail.jpg")
    {
        return jpeg(engine, engine.clipThumbnailJpeg(s[1]), 3600);
    }
    if (s.size() == 3 && c == "exports" && s[2] == "file")
    {
        std::string filePath;
        std::string name;
        if (!engine.exportFile(s[1], filePath, name))
        {
            return v2ErrorResponse(engine, 404, "not_found", "unknown or unfinished export");
        }
        HttpResponse response;
        response.contentType = name.size() > 4 && name.compare(name.size() - 4, 4, ".mov") == 0 ? "video/quicktime" : "video/mp4";
        response.filePath = filePath;
        response.cacheControl = "no-store";
        response.headers.emplace_back("Content-Disposition", "attachment; filename=\"" + name + "\"");
        return response;
    }
    if (s.size() == 4 && c == "operators" && s[2] == "multiview")
    {
        int const op = indexOf(s[1]);
        auto const operators = engine.operators();
        auto const* found = operators.find(op);
        if (found == nullptr)
        {
            return v2ErrorResponse(engine, 404, "not_found", "unknown operator");
        }
        if (s[3] == "layout")
        {
            std::vector<int> cameras;
            for (auto const& camera : cfg.cameras)
            {
                cameras.push_back(camera.index);
            }
            auto const layout = multiviewLayout(cfg.format.width, cfg.format.height, found->channels, cameras);
            auto const rect = [](MultiviewRect const& r) {
                return "\"x\":" + std::to_string(r.x) + ",\"y\":" + std::to_string(r.y) + ",\"w\":" + std::to_string(r.w) + ",\"h\":" + std::to_string(r.h);
            };
            std::string out = "{\"operator\":" + std::to_string(op) + ",\"enabled\":" + (found->multiview ? "true" : "false") + ",\"width\":" +
                              std::to_string(layout.width) + ",\"height\":" + std::to_string(layout.height) + ",\"header\":{" + rect(layout.header) + "},\"tiles\":[";
            for (std::size_t i = 0; i < layout.tiles.size(); ++i)
            {
                auto const& tile = layout.tiles[i];
                out += (i > 0 ? "," : "") + std::string("{\"kind\":\"") + tile.kind + "\",\"index\":" + std::to_string(tile.index) + "," + rect(tile.rect) + "}";
            }
            return json(200, out + "]}");
        }
        if (s[3] == "preview.jpg")
        {
            if (!found->multiview)
            {
                return v2ErrorResponse(engine, 404, "not_found", "operator " + std::to_string(op) + " has no multiview (OP" + std::to_string(op) + "_MULTIVIEW)");
            }
            return jpeg(engine, engine.multiviewPreviewJpeg(op));
        }
    }
    return std::nullopt;
}

Answer channelCommand(Engine& engine, int channel, std::string const& action, Json const& body)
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
                return Engine::failed("no_entry", problem);
            }
        }
        else
        {
            return bad("command must be play, pause, stop, live, uncue or next");
        }
        return {};
    }
    if (action == "speed")
    {
        double speed = 0;
        if (!fields.number("speed", speed))
        {
            return badFields(fields, "speed is required");
        }
        bool play = false;
        fields.boolean("play", play);
        if (!fields.error().empty())
        {
            return bad(fields.error());
        }
        if (speed < -1.0 || speed > 2.0)
        {
            return bad("speed must be between -1 and 2");
        }
        return engine.setSpeedV2(channel, speed, play);
    }
    if (action == "position")
    {
        std::int64_t frames = 0;
        double seconds = 0;
        std::uint64_t tai = 0;
        if (fields.integer("frames", frames))
        {
            engine.scrubFrames(channel, static_cast<int>(std::clamp<std::int64_t>(frames, -10000000, 10000000)));
        }
        else if (fields.error().empty() && fields.number("seconds", seconds))
        {
            // A scrub of at most a year either way (seconds × 1e9 stays an int64).
            if (!std::isfinite(seconds) || std::fabs(seconds) > 365.0 * 86400.0)
            {
                return bad("seconds must be between -31536000 and 31536000");
            }
            engine.scrubSeconds(channel, seconds);
        }
        else if (fields.error().empty() && fields.unsignedInt("tai_ns", tai))
        {
            if (tai > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
            {
                return bad("tai_ns must be at most 9223372036854775807");
            }
            engine.setPosition(channel, tai);
        }
        else
        {
            return badFields(fields, "frames, seconds or tai_ns is required");
        }
        return {};
    }
    if (action == "marks")
    {
        std::string which;
        bool editClip = false;
        bool force = false;
        if (!fields.string("which", which))
        {
            return badFields(fields, "which is required");
        }
        fields.boolean("edit_clip", editClip);
        fields.boolean("force", force);
        if (!fields.error().empty())
        {
            return bad(fields.error());
        }
        return engine.marksV2(channel, which, editClip, force);
    }
    if (action == "angle")
    {
        std::int64_t camera = 0;
        bool editClip = false;
        bool force = false;
        if (!fields.integer("camera", camera))
        {
            return badFields(fields, "camera is required");
        }
        fields.boolean("edit_clip", editClip);
        fields.boolean("force", force);
        if (!fields.error().empty())
        {
            return bad(fields.error());
        }
        if (camera < 1 || camera > engine.config().inputs)
        {
            return bad("camera must be between 1 and " + std::to_string(engine.config().inputs));
        }
        return engine.angleV2(channel, static_cast<int>(camera), editClip, force);
    }
    if (action == "cue" || action == "play")
    {
        std::string clip;
        std::string playlist;
        std::string entry;
        fields.string("clip_id", clip);
        fields.string("playlist_id", playlist);
        fields.string("entry_id", entry);
        if (!fields.error().empty())
        {
            return bad(fields.error());
        }
        if (clip.empty() == playlist.empty() || (!clip.empty() && !entry.empty()))
        {
            return bad("clip_id, or playlist_id (and entry_id), is required");
        }
        return engine.cueShot(channel, clip, playlist, entry, action == "play");
    }
    if (action == "goto-mark")
    {
        std::string mark;
        if (!fields.string("mark_id", mark) || mark.empty())
        {
            return badFields(fields, "mark_id is required");
        }
        return engine.gotoMark(channel, mark);
    }
    if (action == "save-speed")
    {
        return engine.saveSpeed(channel);
    }
    if (action == "mode")
    {
        std::string motion;
        std::string audio;
        std::string tc;
        std::string flowText;
        bool const hasMotion = fields.string("motion", motion);
        bool const hasAudio = fields.string("audio", audio);
        bool const hasTc = fields.string("timecode", tc);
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
            return bad(fields.error());
        }
        if (!hasMotion && !hasAudio && !hasTc && !hasFlow)
        {
            return bad("motion, audio, timecode or flow is required");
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
        return {};
    }
    if (action == "lock" || action == "play-on-tally")
    {
        bool enable = false;
        if (!fields.boolean("enable", enable))
        {
            return badFields(fields, "enable is required");
        }
        if (action == "lock")
        {
            engine.setLock(channel, enable);
            return {};
        }
        std::string problem;
        return engine.setPlayOnTally(channel, enable, problem) ? Answer{} : Engine::failed("internal", problem);
    }
    if (action == "idle-playlist")
    {
        std::string id;
        if (!fields.string("playlist_id", id))
        {
            return badFields(fields, "playlist_id is required (\"\" clears it)");
        }
        std::string problem;
        if (!engine.setIdlePlaylist(channel, id, problem))
        {
            return Engine::failed(problem == "unknown playlist" ? "not_found" : "internal", problem);
        }
        return {};
    }
    return Engine::failed("not_found", "no such channel command");
}

Answer clipsCommand(Engine& engine, std::vector<std::string> const& s, std::string const& method, Json const& body)
{
    Fields fields(body);
    if (s.size() == 1 && method == "POST")
    {
        Engine::ClipRequest request;
        std::int64_t channel = 0;
        if (!fields.integer("channel", channel))
        {
            return badFields(fields, "channel is required");
        }
        if (channel < 1 || channel > engine.config().channels)
        {
            return Engine::failed("not_found", "unknown channel");
        }
        request.channel = static_cast<int>(channel);
        fields.string("name", request.name);
        if (fields.string("colour", request.colour) && !request.colour.empty())
        {
            request.colour = cleanColour(request.colour);
            if (request.colour.empty())
            {
                return bad("colour must be #rrggbb");
            }
        }
        fields.boolean("all_angles", request.allAngles);
        fields.boolean("post_roll", request.postRoll);
        fields.boolean("keep_marks", request.keepMarks);
        fields.boolean("force", request.force);
        if (!fields.error().empty())
        {
            return bad(fields.error());
        }
        if (auto const* list = body.get("tag_ids"))
        {
            for (auto const& item : list->kind == Json::Kind::Array ? list->items : std::vector<Json>{Json{}})
            {
                if (item.kind != Json::Kind::String)
                {
                    return bad("tag_ids must be an array of tag ids");
                }
                request.tagIds.push_back(item.text);
            }
        }
        if (auto const* list = body.get("angles"))
        {
            for (auto const& item : list->kind == Json::Kind::Array ? list->items : std::vector<Json>{Json{}})
            {
                auto const camera = item.kind == Json::Kind::Number ? jsonInt(item) : std::nullopt;
                if (!camera || *camera < 1 || *camera > engine.config().inputs)
                {
                    return bad("angles must be an array of cameras (1–" + std::to_string(engine.config().inputs) + ")");
                }
                request.angles.push_back(static_cast<int>(*camera));
            }
        }
        return engine.createClipV2(request);
    }
    if (s.size() < 2)
    {
        return Engine::failed("not_found", "no such command");
    }
    auto const& id = s[1];
    if (s.size() == 2 && method == "PATCH")
    {
        auto clip = engine.clip(id);
        if (clip.id.empty())
        {
            return Engine::failed("not_found", "unknown clip " + id);
        }
        fields.string("name", clip.name);
        fields.unsignedInt("in_ns", clip.inNs);
        fields.unsignedInt("out_ns", clip.outNs);
        fields.number("speed", clip.speed);
        std::int64_t camera = clip.camera;
        if (fields.has("camera"))
        {
            if (!fields.integer("camera", camera) || camera < 1 || camera > engine.config().inputs)
            {
                return badFields(fields, "camera must be between 1 and " + std::to_string(engine.config().inputs));
            }
            if (clip.camera == kLibraryCamera && camera != clip.camera)
            {
                return bad("an upload's clip has no other camera");
            }
        }
        clip.camera = static_cast<int>(camera);
        if (fields.string("colour", clip.colour))
        {
            clip.colour = cleanColour(clip.colour);
            if (clip.colour.empty())
            {
                return bad("colour must be #rrggbb");
            }
        }
        bool force = false;
        fields.boolean("force", force);
        fields.boolean("post_roll", clip.postRoll);
        std::string text;
        bool ok = true;
        if (fields.string("motion", text))
        {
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
        if (fields.has("tags"))
        {
            fields.invalid("tags", "changed with /clips/{id}/tags");
        }
        if (!fields.error().empty())
        {
            return bad(fields.error());
        }
        // A range that is given must be one (a one-frame upload keeps IN = OUT while other fields change).
        if ((fields.has("in_ns") || fields.has("out_ns")) && clip.outNs <= clip.inNs)
        {
            return bad("out_ns must be after in_ns");
        }
        if (clip.speed < kMinClipSpeed || clip.speed > kMaxClipSpeed)
        {
            return bad("speed must be between 0.01 and 2");
        }
        return engine.patchClipV2(clip, force);
    }
    if (s.size() == 2 && method == "DELETE")
    {
        return engine.deleteClip(id) ? Answer{} : Engine::failed("not_found", "unknown clip " + id);
    }
    if (s.size() == 3 && s[2] == "copy" && method == "POST")
    {
        std::string name;
        if (fields.has("name") && !fields.string("name", name))
        {
            return bad(fields.error());
        }
        auto const copy = engine.copyClip(id, name);
        if (copy.empty())
        {
            return Engine::failed("not_found", "unknown clip " + id);
        }
        Answer answer;
        answer.status = 201;
        answer.add("id", jq(copy));
        return answer;
    }
    if (s.size() == 3 && s[2] == "tags" && method == "POST")
    {
        std::string name;
        if (!fields.string("name", name))
        {
            return badFields(fields, "name is required");
        }
        return engine.clipTagByName(id, name);
    }
    if (s.size() == 4 && s[2] == "tags" && (method == "PUT" || method == "DELETE"))
    {
        return engine.clipTag(id, s[3], method == "PUT");
    }
    return Engine::failed("not_found", "no such clip command");
}

Answer playlistsCommand(Engine& engine, std::vector<std::string> const& s, std::string const& method, Json const& body)
{
    Fields fields(body);
    // A new entry from the body: its clip's speed where it gives none, else the defaults (§14.8).
    auto const newEntry = [&](Json const& item, PlaylistEntry& entry) -> Answer {
        if (item.kind != Json::Kind::Object)
        {
            return bad("an entry must be an object");
        }
        std::string clip;
        bool speedGiven = false;
        entry = PlaylistEntry{};
        if (auto answer = readEntry(item, entry, &clip, &speedGiven, nullptr); !answer.ok())
        {
            return answer;
        }
        if (clip.empty())
        {
            return bad("clip_id is required");
        }
        auto const found = engine.clip(clip);
        if (found.id.empty())
        {
            return Engine::failed("not_found", "unknown clip " + clip);
        }
        entry.clipId = clip;
        if (!speedGiven)
        {
            entry.speed = std::clamp(found.speed, kMinClipSpeed, kMaxClipSpeed);
        }
        return {};
    };
    auto const readAuxField = [&](AuxTrack& aux) -> Answer {
        auto const* item = body.get("aux");
        if (item == nullptr)
        {
            return {};
        }
        auto const before = aux.source;
        std::string problem;
        if (!readAux(*item, aux, problem))
        {
            return bad(problem);
        }
        if (aux.source != before && !engine.auxSourceExists(aux.source))
        {
            return Engine::failed("not_found", "unknown aux source " + aux.source);
        }
        return {};
    };
    if (s.size() == 1 && method == "POST")
    {
        std::string name;
        bool loop = false;
        fields.string("name", name);
        fields.boolean("loop", loop);
        if (!fields.error().empty())
        {
            return bad(fields.error());
        }
        AuxTrack aux;
        if (auto answer = readAuxField(aux); !answer.ok())
        {
            return answer;
        }
        std::vector<PlaylistEntry> entries;
        if (auto const* list = body.get("entries"))
        {
            if (list->kind != Json::Kind::Array)
            {
                return bad("entries must be an array");
            }
            for (auto const& item : list->items)
            {
                PlaylistEntry entry;
                if (auto answer = newEntry(item, entry); !answer.ok())
                {
                    return answer;
                }
                entries.push_back(entry);
            }
        }
        Answer answer;
        answer.status = 201;
        answer.add("id", jq(engine.createPlaylist(name, entries, loop, aux)));
        return answer;
    }
    if (s.size() < 2)
    {
        return Engine::failed("not_found", "no such command");
    }
    auto const& id = s[1];
    auto list = engine.playlist(id);
    if (list.id.empty())
    {
        return Engine::failed("not_found", "unknown playlist " + id);
    }
    if (s.size() == 2 && method == "PATCH")
    {
        fields.string("name", list.name);
        fields.boolean("loop", list.loop);
        if (!fields.error().empty())
        {
            return bad(fields.error());
        }
        if (auto answer = readAuxField(list.aux); !answer.ok())
        {
            return answer;
        }
        engine.updatePlaylist(list);
        return {};
    }
    if (s.size() == 2 && method == "DELETE")
    {
        engine.deletePlaylist(id);
        return {};
    }
    if (s.size() < 3 || s[2] != "entries")
    {
        return Engine::failed("not_found", "no such playlist command");
    }
    if (s.size() == 3 && method == "POST")
    {
        PlaylistEntry entry;
        if (auto answer = newEntry(body, entry); !answer.ok())
        {
            return answer;
        }
        std::optional<std::string> after;
        if (fields.isNull("after"))
        {
            after = std::string{};
        }
        else if (std::string text; fields.string("after", text))
        {
            if (text.empty())
            {
                return bad("after must be an entry id or null");
            }
            after = text;
        }
        if (!fields.error().empty())
        {
            return bad(fields.error());
        }
        return engine.addEntry(id, entry, after);
    }
    if (s.size() == 3 && method == "PATCH")
    {
        if (fields.has("clip_id"))
        {
            return bad("clip_id is changed one entry at a time");
        }
        PlaylistEntry probe;
        bool speedGiven = false;
        bool speedNull = false;
        if (auto answer = readEntry(body, probe, nullptr, &speedGiven, &speedNull); !answer.ok())
        {
            return answer;
        }
        // Every entry takes the given fields (read onto each, so a partial transition keeps the rest of each).
        return engine.editEntries(id, [&](PlaylistEntry& entry, ClipRef const& clip) {
            std::string ignored;
            (void)readEntry(body, entry, nullptr, nullptr, nullptr);
            if (speedNull)
            {
                entry.speed = clip.id.empty() ? entry.speed : std::clamp(clip.speed, kMinClipSpeed, kMaxClipSpeed);
            }
        });
    }
    if (s.size() == 3 && method == "DELETE")
    {
        return engine.clearEntries(id);
    }
    auto const& entryId = s[3];
    auto const it = std::find_if(list.entries.begin(), list.entries.end(), [&](PlaylistEntry const& e) { return e.id == entryId; });
    if (it == list.entries.end())
    {
        return Engine::failed("not_found", "unknown entry " + entryId);
    }
    if (s.size() == 4 && method == "PATCH")
    {
        auto entry = *it;
        std::string clip = entry.clipId;
        bool speedNull = false;
        if (auto answer = readEntry(body, entry, &clip, nullptr, &speedNull); !answer.ok())
        {
            return answer;
        }
        if (speedNull)
        {
            return bad("speed must be a number");
        }
        entry.clipId = clip;
        return engine.replaceEntry(id, entry);
    }
    if (s.size() == 4 && method == "DELETE")
    {
        return engine.deleteEntry(id, entryId);
    }
    if (s.size() == 5 && s[4] == "move" && method == "POST")
    {
        if (!fields.has("after"))
        {
            return bad("after is required (an entry id, or null for the start)");
        }
        std::string after;
        if (!fields.isNull("after") && (!fields.string("after", after) || after.empty()))
        {
            return bad("after must be an entry id or null");
        }
        return engine.moveEntry(id, entryId, after);
    }
    if (s.size() == 5 && s[4] == "copy" && method == "POST")
    {
        std::int64_t channel = 0;
        std::string name;
        bool force = false;
        if (!fields.integer("channel", channel))
        {
            return badFields(fields, "channel is required");
        }
        fields.string("name", name);
        fields.boolean("force", force);
        if (!fields.error().empty())
        {
            return bad(fields.error());
        }
        return engine.copyForEntry(id, entryId, static_cast<int>(channel), name, force);
    }
    return Engine::failed("not_found", "no such entry command");
}

Answer tagsCommand(Engine& engine, std::vector<std::string> const& s, std::string const& method, Json const& body)
{
    Fields fields(body);
    if (s.size() == 1 && method == "POST")
    {
        std::string name;
        std::string colour;
        if (!fields.string("name", name))
        {
            return badFields(fields, "name is required");
        }
        fields.string("colour", colour);
        if (!fields.error().empty())
        {
            return bad(fields.error());
        }
        return engine.createTag(name, colour);
    }
    if (s.size() == 2 && s[1] == "order" && method == "PUT")
    {
        auto const* list = body.get("ids");
        if (list == nullptr || list->kind != Json::Kind::Array)
        {
            return bad("ids must be an array of tag ids");
        }
        std::vector<std::string> ids;
        for (auto const& item : list->items)
        {
            if (item.kind != Json::Kind::String)
            {
                return bad("ids must be an array of tag ids");
            }
            ids.push_back(item.text);
        }
        return engine.orderTags(ids);
    }
    if (s.size() == 2 && method == "PATCH")
    {
        std::optional<std::string> name;
        std::optional<std::string> colour;
        std::string text;
        if (fields.string("name", text))
        {
            name = text;
        }
        if (fields.string("colour", text))
        {
            colour = text;
        }
        if (!fields.error().empty())
        {
            return bad(fields.error());
        }
        if (!name && !colour)
        {
            return bad("name or colour is required");
        }
        return engine.patchTag(s[1], name, colour);
    }
    if (s.size() == 2 && method == "DELETE")
    {
        return engine.deleteTag(s[1]);
    }
    return Engine::failed("not_found", "no such tag command");
}

Answer marksCommand(Engine& engine, std::vector<std::string> const& s, std::string const& method, Json const& body)
{
    Fields fields(body);
    if (s.size() == 1 && method == "POST")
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
                return Engine::failed("not_found", "unknown channel");
            }
        }
        else if (fields.error().empty() && fields.unsignedInt("tai_ns", tai) && fields.integer("camera", camera))
        {
            mark = engine.addMarkAt(tai, static_cast<int>(camera), name);
            if (mark.id.empty())
            {
                return bad("unknown camera");
            }
        }
        else
        {
            return badFields(fields, "channel, or tai_ns and camera, is required");
        }
        Answer answer;
        answer.status = 201;
        answer.add("id", jq(mark.id));
        return answer;
    }
    if (s.size() == 1 && method == "DELETE")
    {
        engine.clearMarks();
        return {};
    }
    if (s.size() == 2 && method == "PATCH")
    {
        std::string name;
        if (!fields.string("name", name))
        {
            return badFields(fields, "name is required");
        }
        return engine.renameMark(s[1], name) ? Answer{} : Engine::failed("not_found", "unknown mark " + s[1]);
    }
    if (s.size() == 2 && method == "DELETE")
    {
        return engine.deleteMark(s[1]) ? Answer{} : Engine::failed("not_found", "unknown mark " + s[1]);
    }
    return Engine::failed("not_found", "no such mark command");
}

Answer audioCommand(Engine& engine, std::vector<std::string> const& s, std::string const& method, Json const& body)
{
    Fields fields(body);
    if (s.size() != 2)
    {
        return Engine::failed("not_found", "no such audio command");
    }
    if (engine.audioItem(s[1]).id.empty())
    {
        return Engine::failed("not_found", "unknown audio item " + s[1]);
    }
    if (method == "PATCH")
    {
        std::string name;
        if (!fields.string("name", name) || name.empty())
        {
            return badFields(fields, "name is required");
        }
        engine.renameAudioItem(s[1], name);
        return {};
    }
    if (method == "DELETE")
    {
        engine.deleteAudioItem(s[1]);
        return {};
    }
    return Engine::failed("not_found", "no such audio command");
}

Answer command(Engine& engine, std::vector<std::string> const& s, std::string const& method, Json const& body)
{
    auto const& c = s[0];
    if (c == "channels" && s.size() == 3 && method == "POST")
    {
        int const channel = indexOf(s[1]);
        if (channel < 1 || channel > engine.config().channels)
        {
            return Engine::failed("not_found", "unknown channel");
        }
        return channelCommand(engine, channel, s[2], body);
    }
    if (c == "operators" && s.size() == 3 && s[2] == "control" && method == "POST")
    {
        int const op = indexOf(s[1]);
        if (engine.operators().find(op) == nullptr)
        {
            return Engine::failed("not_found", "unknown operator");
        }
        auto const* list = body.get("channels");
        if (list == nullptr || list->kind != Json::Kind::Array)
        {
            return bad("channels must be an array of channels");
        }
        std::vector<int> channels;
        for (auto const& item : list->items)
        {
            auto const channel = item.kind == Json::Kind::Number ? jsonInt(item) : std::nullopt;
            if (!channel || *channel < 1 || *channel > engine.config().channels)
            {
                return bad("channels must be an array of channels");
            }
            channels.push_back(static_cast<int>(*channel));
        }
        std::string problem;
        switch (engine.setControl(op, channels, problem))
        {
        case Operators::Control::Ok:
            return {};
        case Operators::Control::UnknownOperator:
            return Engine::failed("not_found", problem);
        case Operators::Control::Invalid:
            return bad(problem);
        case Operators::Control::Unsaved:
            return Engine::failed("internal", problem);
        }
    }
    if (c == "clips")
    {
        return clipsCommand(engine, s, method, body);
    }
    if (c == "playlists")
    {
        return playlistsCommand(engine, s, method, body);
    }
    if (c == "tags")
    {
        return tagsCommand(engine, s, method, body);
    }
    if (c == "marks")
    {
        return marksCommand(engine, s, method, body);
    }
    if (c == "audio")
    {
        return audioCommand(engine, s, method, body);
    }
    return Engine::failed("not_found", "no such command");
}

// The upload (§14.8): the file is the body; with `aux_for` the playlist's aux source is in the upload's own batch.
HttpResponse upload(Engine& engine, HttpRequest const& request)
{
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
    auto const failed = [&](int status, std::string const& code, std::string const& reason) {
        logUploadFailed(request, bytes, status, reason);
        return v2ErrorResponse(engine, status, code, reason);
    };
    if (hasQuery(request.query, "if_rev"))
    {
        return failed(400, "bad_request", "if_rev on a command that names no entity");
    }
    if (request.body.empty() && request.bodyPath.empty())
    {
        return failed(400, "bad_request", "the body must be the file");
    }
    auto const name = queryValue(request.query, "name");
    auto const auxFor = queryValue(request.query, "aux_for");
    if (!auxFor.empty() && engine.playlist(auxFor).id.empty())
    {
        return failed(404, "not_found", "unknown playlist " + auxFor);
    }
    if (!validUtf8(name) || !validUtf8(auxFor))
    {
        return failed(400, "bad_request", "name and aux_for must be UTF-8");
    }
    Engine::Written written;
    bool auxGone = false;
    // Under the engine lock, with the catalog's new id: the aux source, then the batch of both.
    auto const stored = [&](std::string const& id) {
        if (!auxFor.empty())
        {
            if (auto list = engine.playlist(auxFor); !list.id.empty())
            {
                list.aux.source = id;
                engine.updatePlaylist(list);
            }
            else
            {
                auxGone = true; // deleted while the upload ran
            }
        }
        written = engine.commitSync();
    };
    std::string problem;
    auto const begun = std::chrono::steady_clock::now();
    auto const id = !request.bodyPath.empty() ? engine.uploadFile(request.bodyPath, name, problem, stored)
                                              : engine.upload(reinterpret_cast<std::uint8_t const*>(request.body.data()), request.body.size(), name, problem, stored);
    if (id.empty())
    {
        if (problem.rfind(kUploadBusy, 0) == 0)
        {
            return failed(409, "busy", problem.substr(std::strlen(kUploadBusy)));
        }
        if (problem.rfind(kUploadTooLarge, 0) == 0)
        {
            return failed(413, "too_large", problem.substr(std::strlen(kUploadTooLarge)));
        }
        return failed(400, "bad_request", problem);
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
                                 {"peak_rss_mb", std::to_string(usage.ru_maxrss / 1024)}, {"aux_for", auxFor}});
    // The playlist of aux_for was deleted while the file was stored: 404, the upload kept (its id and kind).
    Answer answer = auxGone ? Engine::failed("not_found", "playlist " + auxFor + " was deleted during the upload; the upload is stored") : Answer{};
    answer.status = auxGone ? 404 : 201;
    answer.add("id", jq(id)).add("kind", audio ? "\"audio\"" : "\"clip\"");
    return finish(answer, written);
}
} // namespace

HttpBodyFiles uploadBodyFiles(Engine& engine)
{
    HttpBodyFiles uploads;
    uploads.match = [](std::string const& method, std::string const& path) { return method == "POST" && path == "/api/v2/uploads"; };
    uploads.directory = engine.uploadDirectory();
    uploads.maxActive = 1; // one at a time: a second one waits for no 8 GB body
    uploads.admit = [&engine](HttpRequest const&, std::uint64_t length) -> std::optional<HttpResponse> {
        auto const [status, reason] = engine.admitUpload(length);
        if (status == 0)
        {
            return std::nullopt;
        }
        return v2ErrorResponse(engine, status, "too_large", reason);
    };
    uploads.started = logUploadStarted;
    uploads.failed = logUploadFailed;
    // A JSON body larger than it may be is refused from its headers, not read: an import's above kImportBodyBytes,
    // every other one above kBodyBytes.
    uploads.maxMemoryBody = kImportBodyBytes;
    uploads.screen = [&engine](HttpRequest const& request) -> std::optional<HttpResponse> {
        if (request.path == "/api/v2/config/import")
        {
            return std::nullopt;
        }
        auto const length = request.headers.find("content-length");
        if (length == request.headers.end() || length->second.empty() || length->second.size() > 15 ||
            length->second.find_first_not_of("0123456789") != std::string::npos || std::stoull(length->second) <= kBodyBytes)
        {
            return std::nullopt;
        }
        return v2ErrorResponse(engine, 413, "too_large", "the body is larger than " + std::to_string(kBodyBytes) + " bytes");
    };
    // The server's own refusals (a bad length, chunked, a second upload, too long) in the v2 form.
    uploads.refusal = [&engine](HttpRequest const&, int status, std::string const& message) {
        auto const code = status == 409 ? "busy" : status == 411 ? "length_required" : status == 413 ? "too_large" : "bad_request";
        return v2ErrorResponse(engine, status, code, message);
    };
    return uploads;
}

HttpResponse v2ErrorResponse(Engine& engine, int status, std::string const& code, std::string const& message)
{
    auto& store = engine.syncStore();
    std::lock_guard lock{store.mutex()};
    return json(status, "{\"error\":{\"code\":" + jq(code) + ",\"message\":" + jq(message) + "},\"epoch\":" + jq(store.epochLocked()) +
                            ",\"rev\":" + std::to_string(store.revLocked()) + "}");
}

HttpResponse handleApiV2(Engine& engine, HttpRequest const& request)
{
    auto const s = segmentsOf(request.path.substr(std::strlen("/api/v2")));
    auto const method = request.method.empty() ? std::string("GET") : request.method;
    // Exact paths: no empty segment ("//", a trailing "/").
    if (s.empty() || request.path.find("//") != std::string::npos || request.path.back() == '/')
    {
        return v2ErrorResponse(engine, 404, "not_found", "no such command");
    }
    auto const& c = s[0];
    // Reads (§14.10).
    if (method == "GET")
    {
        if (s.size() == 1 && (c == "renders" || c == "workers"))
        {
            return json(200, c == "renders" ? engine.rendersJson() : engine.workersJson());
        }
        if (s.size() == 1 && c == "exports")
        {
            return json(200, engine.exportsJson());
        }
        if (s.size() == 2 && c == "config" && s[1] == "export")
        {
            return json(200, engine.exportConfigJson());
        }
        if (auto response = read(engine, s, request))
        {
            return std::move(*response);
        }
        return v2ErrorResponse(engine, 404, "not_found", "no such read (the state: GET /api/v2/state)");
    }
    if (c == "uploads" && s.size() == 1 && method == "POST")
    {
        return upload(engine, request);
    }
    bool const importing = c == "config" && s.size() == 2 && s[1] == "import" && method == "POST";
    if (request.body.size() > (importing ? kImportBodyBytes : kBodyBytes))
    {
        return v2ErrorResponse(engine, 413, "too_large", "the body is larger than " + std::to_string(importing ? kImportBodyBytes : kBodyBytes) + " bytes");
    }
    if (importing)
    {
        // UTF-8 in the bytes and in every string once its \u escapes are decoded (no lone surrogate).
        Json document;
        if (!validUtf8(request.body) || !parseJson(request.body, document) || !utf8Throughout(document))
        {
            return v2ErrorResponse(engine, 400, "bad_request", "the document must be JSON in UTF-8");
        }
        if (hasQuery(request.query, "if_rev"))
        {
            return v2ErrorResponse(engine, 400, "bad_request", "if_rev on a command that names no entity");
        }
        auto const imported = engine.importConfigJson(request.body);
        if (!imported.ok)
        {
            return v2ErrorResponse(engine, 400, "bad_request", imported.error);
        }
        Answer answer;
        answer.add("ok", "true").add("restart_required", imported.restartRequired ? "true" : "false");
        auto response = finish(answer, engine.commitSync());
        // The import started a new epoch: the sync connections of the one before go (4006) once this answer is out.
        response.written = [&engine] { engine.syncHub().epochAnswered(); };
        return response;
    }
    Json body;
    if (!parseBody(request.body, body))
    {
        return v2ErrorResponse(engine, 400, "bad_request", "the body must be a JSON object in UTF-8");
    }
    // if_rev: a body field, or the query (a command without a body: DELETE).
    std::optional<std::uint64_t> ifRev;
    if (auto const* field = body.get("if_rev"))
    {
        ifRev = jsonUnsigned(*field);
        if (!ifRev)
        {
            return v2ErrorResponse(engine, 400, "bad_request", "if_rev must be a non-negative integer");
        }
    }
    else if (hasQuery(request.query, "if_rev"))
    {
        Json value;
        value.kind = Json::Kind::Number;
        value.text = queryValue(request.query, "if_rev");
        ifRev = jsonUnsigned(value);
        if (!ifRev)
        {
            return v2ErrorResponse(engine, 400, "bad_request", "if_rev must be a non-negative integer");
        }
    }
    auto const target = targetOf(s);
    bool const job = c == "clips" && s.size() == 3 && (s[2] == "export" || s[2] == "exports" || s[2] == "consolidate" || s[2] == "render");
    bool const jobList = (c == "renders" || c == "exports") && s.size() == 2 && method == "DELETE";
    if (ifRev && (!target || jobList))
    {
        return v2ErrorResponse(engine, 400, "bad_request", "if_rev on a command that names no entity");
    }
    auto const changed = [&]() -> std::optional<Answer> {
        if (!ifRev)
        {
            return std::nullopt;
        }
        auto const found = engine.syncFind(target->collection, target->id, target->item);
        if (found && found->first == *ifRev)
        {
            return std::nullopt;
        }
        // Channels and operators are fixed: one that is not there never was (404, not a deletion).
        if (!found && (target->collection == Engine::kSyncChannels || target->collection == Engine::kSyncOperators))
        {
            return Engine::failed("not_found", "unknown " + std::string(target->collection == Engine::kSyncChannels ? "channel" : "operator"));
        }
        return Engine::failed("changed", target->item.empty() ? "it changed" : "the entry changed", found ? found->second : std::string("null"));
    };
    if (jobList)
    {
        // Jobs are not synced: their lists change, the state does not.
        bool const done = c == "renders" ? engine.cancelRender(s[1]) : engine.deleteExport(s[1]);
        return finish(done ? Answer{} : Engine::failed("not_found", "unknown " + std::string(c == "renders" ? "render " : "export ") + s[1]), engine.commitSync());
    }
    if (job)
    {
        // Long, or with locks of their own: not under the engine lock; committed after (a consolidated clip).
        if (auto answer = changed())
        {
            return finish(*answer, engine.commitSync());
        }
        Fields fields(body);
        auto const& id = s[1];
        Answer answer;
        std::string problem;
        if (s[2] == "export" && method == "POST")
        {
            auto const dir = engine.exportClip(id, problem);
            answer = dir.empty() ? Engine::failed(problem == "unknown clip" ? "not_found" : "bad_request", problem) : Answer{}.add("path", jq(dir));
        }
        else if (s[2] == "consolidate" && method == "POST")
        {
            answer = engine.consolidate(id, problem) ? Answer{} : Engine::failed(problem == "unknown clip" ? "not_found" : "bad_request", problem);
        }
        else if (s[2] == "exports" && method == "POST")
        {
            std::string format = "mp4";
            bool applySpeed = false;
            double speed = 0;
            std::string where = "auto";
            fields.string("format", format);
            fields.boolean("apply_speed", applySpeed);
            bool const hasSpeed = fields.number("speed", speed);
            fields.string("where", where);
            if (!fields.error().empty())
            {
                answer = bad(fields.error());
            }
            else
            {
                if (!hasSpeed)
                {
                    speed = applySpeed ? engine.clip(id).speed : 0;
                }
                auto const started = engine.startExport(id, format, speed, problem, where);
                answer = started.empty() ? Engine::failed(problem.rfind("not found", 0) == 0 ? "not_found" : "bad_request", problem) : Answer{};
                if (!started.empty())
                {
                    answer.status = 202;
                    answer.add("job", engine.exportJson(started));
                }
            }
        }
        else if (s[2] == "render" && method == "POST")
        {
            Engine::RenderRequest render;
            render.clipId = id;
            std::string preset;
            if (!fields.string("engine", render.engine))
            {
                answer = badFields(fields, "engine is required (rife, nvof or dis)");
            }
            else if (!fields.number("speed", render.speed))
            {
                answer = badFields(fields, "speed is required (0.05 to 1)");
            }
            else
            {
                bool ok = true;
                if (fields.string("preset", preset))
                {
                    render.preset = parsePreset(preset, &ok);
                }
                fields.string("where", render.where);
                if (!ok)
                {
                    answer = bad("preset must be fast, balanced or quality");
                }
                else if (!fields.error().empty())
                {
                    answer = bad(fields.error());
                }
                else
                {
                    auto const started = engine.startRender(render, problem);
                    answer = started.empty() ? Engine::failed(problem.rfind("not found", 0) == 0 ? "not_found" : "bad_request", problem) : Answer{};
                    if (!started.empty())
                    {
                        answer.status = 202;
                        answer.add("job", engine.renderJson(started));
                    }
                }
            }
        }
        else
        {
            answer = Engine::failed("not_found", "no such clip command");
        }
        return finish(answer, engine.commitSync());
    }
    // A command: if_rev, the command and the commit under the engine lock, so its answer's rev covers all it did.
    auto [answer, written] = engine.syncWrite([&]() -> Answer {
        if (auto stale = changed())
        {
            return *stale;
        }
        return command(engine, s, method, body);
    });
    // A deleted clip's files go after its batch, without the engine lock.
    engine.enforcePendingRetention();
    return finish(answer, written);
}
} // namespace replay
