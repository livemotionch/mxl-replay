#include "worker/protocol.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>
#include <sstream>

namespace replay::worker
{
namespace
{
void putU32(std::string& out, std::uint32_t value)
{
    for (int i = 0; i < 4; ++i)
    {
        out += static_cast<char>((value >> (8 * i)) & 0xffu);
    }
}

void putU64(std::string& out, std::uint64_t value)
{
    for (int i = 0; i < 8; ++i)
    {
        out += static_cast<char>((value >> (8 * i)) & 0xffu);
    }
}

std::uint64_t getLe(std::uint8_t const* bytes, int count)
{
    std::uint64_t value = 0;
    for (int i = 0; i < count; ++i)
    {
        value |= static_cast<std::uint64_t>(bytes[i]) << (8 * i);
    }
    return value;
}

std::string stringList(std::vector<std::string> const& items)
{
    std::string out = "[";
    for (std::size_t i = 0; i < items.size(); ++i)
    {
        out += (i > 0 ? "," : "") + jsonQuote(items[i]);
    }
    return out + "]";
}

// Field readers: false and `error` when the member is missing (unless optional) or of the wrong type.
struct Reader
{
    Json const& json;
    std::string& error;

    template <typename T, typename Parse>
    bool read(char const* name, T& out, Parse parse, bool required)
    {
        auto const* value = json.get(name);
        if (value == nullptr || value->kind == Json::Kind::Null)
        {
            if (required)
            {
                error = std::string("missing \"") + name + "\"";
                return false;
            }
            return true;
        }
        auto const parsed = parse(*value);
        if (!parsed)
        {
            error = std::string("invalid \"") + name + "\"";
            return false;
        }
        out = static_cast<T>(*parsed);
        return true;
    }
    bool integer(char const* name, std::int64_t& out, bool required = true) { return read(name, out, jsonInt, required); }
    bool integer(char const* name, int& out, bool required = true)
    {
        std::int64_t value = out;
        if (!integer(name, value, required))
        {
            return false;
        }
        if (value < INT32_MIN || value > INT32_MAX)
        {
            error = std::string("invalid \"") + name + "\"";
            return false;
        }
        out = static_cast<int>(value);
        return true;
    }
    bool unsignedInt(char const* name, std::uint64_t& out, bool required = true) { return read(name, out, jsonUnsigned, required); }
    bool number(char const* name, double& out, bool required = true) { return read(name, out, jsonDouble, required); }
    bool text(char const* name, std::string& out, bool required = true) { return read(name, out, jsonText, required); }
    bool boolean(char const* name, bool& out, bool required = true) { return read(name, out, jsonBool, required); }
    bool texts(char const* name, std::vector<std::string>& out)
    {
        auto const* value = json.get(name);
        if (value == nullptr || value->kind == Json::Kind::Null)
        {
            return true;
        }
        if (value->kind != Json::Kind::Array)
        {
            error = std::string("invalid \"") + name + "\"";
            return false;
        }
        out.clear();
        for (auto const& item : value->items)
        {
            auto const text = jsonText(item);
            if (!text)
            {
                error = std::string("invalid \"") + name + "\"";
                return false;
            }
            out.push_back(*text);
        }
        return true;
    }
};

bool parseObject(std::string const& body, Json& json, std::string& error)
{
    if (!parseJson(body, json) || json.kind != Json::Kind::Object)
    {
        error = "the body is not a JSON object";
        return false;
    }
    return true;
}
} // namespace

std::optional<int> protocolMajor(std::string const& version)
{
    auto const dot = version.find('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= version.size())
    {
        return std::nullopt;
    }
    int major = 0;
    auto const* begin = version.data();
    auto const [end, ec] = std::from_chars(begin, begin + dot, major);
    if (ec != std::errc{} || end != begin + dot || major < 0)
    {
        return std::nullopt;
    }
    int minor = 0;
    auto const [end2, ec2] = std::from_chars(begin + dot + 1, begin + version.size(), minor);
    if (ec2 != std::errc{} || end2 != begin + version.size())
    {
        return std::nullopt;
    }
    return major;
}

// ------------------------------------------------------------------------------------------------- frame records

void appendFrameRecord(std::string& out, RecordKind kind, std::string_view key, std::uint8_t const* picture, std::size_t pictureSize,
    std::uint8_t const* audio, std::size_t audioSize)
{
    out.reserve(out.size() + 20 + key.size() + pictureSize + audioSize);
    putU32(out, static_cast<std::uint32_t>(kind));
    putU32(out, static_cast<std::uint32_t>(key.size()));
    out.append(key);
    putU64(out, pictureSize);
    if (pictureSize > 0)
    {
        out.append(reinterpret_cast<char const*>(picture), pictureSize);
    }
    putU32(out, static_cast<std::uint32_t>(audioSize));
    if (audioSize > 0)
    {
        out.append(reinterpret_cast<char const*>(audio), audioSize);
    }
}

void appendFrameRecord(std::string& out, FrameRecord const& record)
{
    appendFrameRecord(out, record.kind, record.key, record.picture.data(), record.picture.size(), record.audio.data(), record.audio.size());
}

std::string encodeFrameRecord(FrameRecord const& record)
{
    std::string out;
    appendFrameRecord(out, record);
    return out;
}

std::vector<std::uint8_t> audioToBytes(std::vector<float> const& samples)
{
    std::vector<std::uint8_t> bytes(samples.size() * 4);
    for (std::size_t i = 0; i < samples.size(); ++i)
    {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &samples[i], 4);
        for (int k = 0; k < 4; ++k)
        {
            bytes[i * 4 + static_cast<std::size_t>(k)] = static_cast<std::uint8_t>((bits >> (8 * k)) & 0xffu);
        }
    }
    return bytes;
}

bool audioFromBytes(std::vector<std::uint8_t> const& bytes, std::vector<float>& samples)
{
    if (bytes.size() % 4 != 0)
    {
        return false;
    }
    samples.resize(bytes.size() / 4);
    for (std::size_t i = 0; i < samples.size(); ++i)
    {
        auto const bits = static_cast<std::uint32_t>(getLe(&bytes[i * 4], 4));
        std::memcpy(&samples[i], &bits, 4);
    }
    return true;
}

FrameRecordDecoder::FrameRecordDecoder()
    : FrameRecordDecoder(Limits{})
{
}

FrameRecordDecoder::FrameRecordDecoder(Limits limits)
    : limits_(limits)
{
}

bool FrameRecordDecoder::atBoundary() const
{
    return error_.empty() && stage_ == Stage::Kind && scratchHave_ == 0;
}

bool FrameRecordDecoder::feed(void const* data, std::size_t size, std::vector<FrameRecord>& out)
{
    if (!error_.empty())
    {
        return false;
    }
    auto const* p = static_cast<std::uint8_t const*>(data);
    auto const* const end = p + size;
    // A fixed-size field into scratch_; true once it is complete.
    auto fixed = [&](std::size_t width) {
        auto const take = std::min<std::size_t>(width - scratchHave_, static_cast<std::size_t>(end - p));
        std::memcpy(scratch_ + scratchHave_, p, take);
        scratchHave_ += take;
        p += take;
        if (scratchHave_ < width)
        {
            return false;
        }
        scratchHave_ = 0;
        return true;
    };
    // An empty key, picture or audio completes without more input: the last record of a body ends with its (often
    // empty) audio.
    auto const emptyField = [&] { return need_ == 0 && (stage_ == Stage::Key || stage_ == Stage::Picture || stage_ == Stage::Audio); };
    while (p < end || emptyField())
    {
        switch (stage_)
        {
        case Stage::Kind:
        {
            if (!fixed(4))
            {
                return true;
            }
            auto const kind = static_cast<std::uint32_t>(getLe(scratch_, 4));
            if (kind < 1 || kind > 3)
            {
                error_ = "unknown record kind " + std::to_string(kind);
                return false;
            }
            current_ = FrameRecord{};
            current_.kind = static_cast<RecordKind>(kind);
            stage_ = Stage::KeyLength;
            break;
        }
        case Stage::KeyLength:
        {
            if (!fixed(4))
            {
                return true;
            }
            need_ = getLe(scratch_, 4);
            if (need_ > limits_.maxKey)
            {
                error_ = "record key too long (" + std::to_string(need_) + " bytes)";
                return false;
            }
            stage_ = Stage::Key;
            break;
        }
        case Stage::Key:
        {
            auto const take = std::min<std::uint64_t>(need_, static_cast<std::uint64_t>(end - p));
            current_.key.append(reinterpret_cast<char const*>(p), take);
            p += take;
            need_ -= take;
            if (need_ > 0)
            {
                return true;
            }
            stage_ = Stage::PictureLength;
            break;
        }
        case Stage::PictureLength:
        {
            if (!fixed(8))
            {
                return true;
            }
            need_ = getLe(scratch_, 8);
            if (need_ > limits_.maxPicture)
            {
                error_ = "record picture too large (" + std::to_string(need_) + " bytes)";
                return false;
            }
            // Not reserved from the length: a header alone must not allocate (the vector grows as the bytes arrive).
            stage_ = Stage::Picture;
            break;
        }
        case Stage::Picture:
        {
            auto const take = std::min<std::uint64_t>(need_, static_cast<std::uint64_t>(end - p));
            current_.picture.insert(current_.picture.end(), p, p + take);
            p += take;
            need_ -= take;
            if (need_ > 0)
            {
                return true;
            }
            stage_ = Stage::AudioLength;
            break;
        }
        case Stage::AudioLength:
        {
            if (!fixed(4))
            {
                return true;
            }
            need_ = getLe(scratch_, 4);
            if (need_ > limits_.maxAudio)
            {
                error_ = "record audio too large (" + std::to_string(need_) + " bytes)";
                return false;
            }
            stage_ = Stage::Audio;
            break;
        }
        case Stage::Audio:
        {
            auto const take = std::min<std::uint64_t>(need_, static_cast<std::uint64_t>(end - p));
            current_.audio.insert(current_.audio.end(), p, p + take);
            p += take;
            need_ -= take;
            if (need_ > 0)
            {
                return true;
            }
            out.push_back(std::move(current_));
            current_ = FrameRecord{};
            stage_ = Stage::Kind;
            break;
        }
        }
    }
    return true;
}

// --------------------------------------------------------------------------------------------------- job keys

bool validJobKey(std::string_view key)
{
    if (key.empty() || key.size() > 200 || key.front() == '.' || key.find("..") != std::string_view::npos)
    {
        return false;
    }
    return std::all_of(key.begin(), key.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    });
}

bool validSourceKey(std::string_view key)
{
    if (key.empty() || key.size() > 1024)
    {
        return false;
    }
    return std::none_of(key.begin(), key.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; });
}

// -------------------------------------------------------------------------------------------------- job specs

std::string jsonQuote(std::string_view text)
{
    std::string out = "\"";
    for (char c : text)
    {
        switch (c)
        {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20)
            {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                out += buf;
            }
            else
            {
                out += c;
            }
        }
    }
    return out + "\"";
}

std::string jsonNumber(double value)
{
    if (!std::isfinite(value))
    {
        return "0";
    }
    char buf[64];
    auto const [end, ec] = std::to_chars(buf, buf + sizeof(buf), value);
    return ec == std::errc{} ? std::string(buf, end) : std::string("0");
}

std::string RenderSpec::toJson() const
{
    std::ostringstream out;
    out << "{\"engine\":" << jsonQuote(engine) << ",\"quality\":" << quality << ",\"codec\":" << jsonQuote(codec) << ",\"width\":" << width
        << ",\"height\":" << height << ",\"start_index\":" << startIndex << ",\"items\":[";
    for (std::size_t i = 0; i < items.size(); ++i)
    {
        auto const& item = items[i];
        out << (i > 0 ? "," : "") << "{\"index\":" << item.index << ",\"a\":" << jsonQuote(item.a) << ",\"b\":" << jsonQuote(item.b)
            << ",\"phase\":" << jsonNumber(item.phase) << '}';
    }
    out << "]}";
    return out.str();
}

bool RenderSpec::fromJson(Json const& json, RenderSpec& out, std::string& error)
{
    if (json.kind != Json::Kind::Object)
    {
        error = "the spec is not an object";
        return false;
    }
    RenderSpec spec;
    Reader r{json, error};
    if (!r.text("engine", spec.engine) || !r.integer("quality", spec.quality, false) || !r.text("codec", spec.codec, false) ||
        !r.integer("width", spec.width) || !r.integer("height", spec.height) || !r.integer("start_index", spec.startIndex, false))
    {
        return false;
    }
    if (spec.engine.empty())
    {
        error = "invalid \"engine\"";
        return false;
    }
    if (spec.quality < 1 || spec.quality > 100)
    {
        error = "\"quality\" must be 1–100";
        return false;
    }
    if (spec.codec != "jpeg" && spec.codec != "vmx")
    {
        error = "\"codec\" must be jpeg or vmx";
        return false;
    }
    if (spec.width < 2 || spec.height < 2 || spec.width > 16384 || spec.height > 16384 || spec.width % 2 != 0)
    {
        error = "invalid picture size";
        return false;
    }
    if (spec.startIndex < 0)
    {
        error = "\"start_index\" must be 0 or more";
        return false;
    }
    auto const* items = json.get("items");
    if (items == nullptr || items->kind != Json::Kind::Array || items->items.empty())
    {
        error = "\"items\" must be a non-empty array";
        return false;
    }
    for (auto const& itemJson : items->items)
    {
        if (itemJson.kind != Json::Kind::Object)
        {
            error = "an item is not an object";
            return false;
        }
        RenderItem item;
        Reader ir{itemJson, error};
        if (!ir.integer("index", item.index) || !ir.text("a", item.a) || !ir.text("b", item.b) || !ir.number("phase", item.phase))
        {
            error = "item " + std::to_string(spec.items.size()) + ": " + error;
            return false;
        }
        if (item.index < 0 || (!spec.items.empty() && item.index <= spec.items.back().index))
        {
            error = "item indexes must be 0 or more and ascending";
            return false;
        }
        if (!validSourceKey(item.a) || !validSourceKey(item.b))
        {
            error = "item " + std::to_string(item.index) + ": invalid source key";
            return false;
        }
        if (!(item.phase > 0.0 && item.phase < 1.0))
        {
            error = "item " + std::to_string(item.index) + ": the phase must be in (0, 1)";
            return false;
        }
        spec.items.push_back(std::move(item));
    }
    out = std::move(spec);
    return true;
}

std::vector<RenderItem> RenderSpec::pendingItems() const
{
    std::vector<RenderItem> pending;
    for (auto const& item : items)
    {
        if (item.index >= startIndex)
        {
            pending.push_back(item);
        }
    }
    return pending;
}

std::vector<std::string> RenderSpec::neededSources() const
{
    std::vector<std::string> keys;
    std::set<std::string> seen;
    for (auto const& item : items)
    {
        if (item.index < startIndex)
        {
            continue;
        }
        for (auto const* key : {&item.a, &item.b})
        {
            if (seen.insert(*key).second)
            {
                keys.push_back(*key);
            }
        }
    }
    return keys;
}

std::string ExportSpec::toJson() const
{
    std::ostringstream out;
    out << "{\"format\":" << jsonQuote(format) << ",\"width\":" << width << ",\"height\":" << height << ",\"fps_num\":" << fpsNum
        << ",\"fps_den\":" << fpsDen << ",\"audio_channels\":" << audioChannels << ",\"allow_gpu\":" << (allowGpu ? "true" : "false")
        << ",\"audio\":" << (audio ? "true" : "false") << ",\"quality\":" << quality << ",\"codec\":" << jsonQuote(codec) << ",\"frames\":[";
    for (std::size_t i = 0; i < frames.size(); ++i)
    {
        auto const& frame = frames[i];
        out << (i > 0 ? "," : "") << "{\"a\":" << jsonQuote(frame.a);
        if (frame.b)
        {
            out << ",\"b\":" << jsonQuote(*frame.b);
        }
        if (frame.phase)
        {
            out << ",\"phase\":" << jsonNumber(*frame.phase);
        }
        out << '}';
    }
    out << "]}";
    return out.str();
}

bool ExportSpec::fromJson(Json const& json, ExportSpec& out, std::string& error)
{
    if (json.kind != Json::Kind::Object)
    {
        error = "the spec is not an object";
        return false;
    }
    ExportSpec spec;
    Reader r{json, error};
    if (!r.text("format", spec.format) || !r.integer("width", spec.width) || !r.integer("height", spec.height) || !r.integer("fps_num", spec.fpsNum) ||
        !r.integer("fps_den", spec.fpsDen) || !r.integer("audio_channels", spec.audioChannels, false) || !r.boolean("allow_gpu", spec.allowGpu, false) ||
        !r.boolean("audio", spec.audio, false) || !r.integer("quality", spec.quality, false) || !r.text("codec", spec.codec, false))
    {
        return false;
    }
    if (spec.quality < 1 || spec.quality > 100)
    {
        error = "\"quality\" must be 1–100";
        return false;
    }
    if (spec.codec != "jpeg" && spec.codec != "vmx")
    {
        error = "\"codec\" must be jpeg or vmx";
        return false;
    }
    if (spec.format != "mp4" && spec.format != "prores")
    {
        error = "\"format\" must be mp4 or prores";
        return false;
    }
    if (spec.width < 2 || spec.height < 2 || spec.width > 16384 || spec.height > 16384 || spec.width % 2 != 0)
    {
        error = "invalid picture size";
        return false;
    }
    // 1–1000 frames a second, as a fraction of terms up to a million (60000/1001): a frame's audio (48000 · den / num
    // samples) and the encoder's time base stay small.
    if (spec.fpsNum <= 0 || spec.fpsDen <= 0 || spec.fpsNum > 1000000 || spec.fpsDen > 1000000 || spec.fpsNum < spec.fpsDen ||
        static_cast<std::int64_t>(spec.fpsNum) > 1000ll * spec.fpsDen)
    {
        error = "invalid frame rate (fps_num / fps_den must be 1–1000, each term 1–1000000)";
        return false;
    }
    // As the replay's REPLAY_AUDIO_CHANNELS.
    if (spec.audioChannels < 1 || spec.audioChannels > 16)
    {
        error = "\"audio_channels\" must be 1–16";
        return false;
    }
    auto const* frames = json.get("frames");
    if (frames == nullptr || frames->kind != Json::Kind::Array || frames->items.empty())
    {
        error = "\"frames\" must be a non-empty array";
        return false;
    }
    for (auto const& frameJson : frames->items)
    {
        if (frameJson.kind != Json::Kind::Object)
        {
            error = "a frame is not an object";
            return false;
        }
        ExportFrame frame;
        Reader fr{frameJson, error};
        std::string b;
        double phase = 0;
        bool const hasB = frameJson.get("b") != nullptr && frameJson.get("b")->kind != Json::Kind::Null;
        bool const hasPhase = frameJson.get("phase") != nullptr && frameJson.get("phase")->kind != Json::Kind::Null;
        if (!fr.text("a", frame.a) || !fr.text("b", b, false) || !fr.number("phase", phase, false))
        {
            error = "frame " + std::to_string(spec.frames.size()) + ": " + error;
            return false;
        }
        if (hasB != hasPhase)
        {
            error = "frame " + std::to_string(spec.frames.size()) + ": \"b\" and \"phase\" go together";
            return false;
        }
        if (!validSourceKey(frame.a) || (hasB && !validSourceKey(b)) || frame.a.rfind("audio/", 0) == 0 || (hasB && b.rfind("audio/", 0) == 0))
        {
            error = "frame " + std::to_string(spec.frames.size()) + ": invalid source key (a picture key may not start with audio/)";
            return false;
        }
        if (hasPhase && !(phase >= 0.0 && phase <= 1.0))
        {
            error = "frame " + std::to_string(spec.frames.size()) + ": the phase must be in [0, 1]";
            return false;
        }
        if (hasB)
        {
            frame.b = b;
            frame.phase = phase;
        }
        spec.frames.push_back(std::move(frame));
    }
    out = std::move(spec);
    return true;
}

std::vector<std::string> ExportSpec::neededSources() const
{
    std::vector<std::string> keys;
    std::set<std::string> seen;
    for (std::size_t n = 0; n < frames.size(); ++n)
    {
        auto const& frame = frames[n];
        if (seen.insert(frame.a).second)
        {
            keys.push_back(frame.a);
        }
        if (frame.b && seen.insert(*frame.b).second)
        {
            keys.push_back(*frame.b);
        }
        if (audio)
        {
            keys.push_back(exportAudioKey(n));
        }
    }
    return keys;
}

std::size_t ExportSpec::samplesPerFrame() const
{
    return static_cast<std::size_t>(std::llround(48000.0 * static_cast<double>(fpsDen) / static_cast<double>(std::max(1, fpsNum))));
}

std::string exportAudioKey(std::size_t frame)
{
    return "audio/" + std::to_string(frame);
}

std::optional<std::size_t> exportAudioFrame(std::string_view key)
{
    if (key.size() <= 6 || key.size() > 6 + 9 || key.substr(0, 6) != "audio/")
    {
        return std::nullopt;
    }
    std::size_t n = 0;
    for (auto c : key.substr(6))
    {
        if (c < '0' || c > '9')
        {
            return std::nullopt;
        }
        n = n * 10 + static_cast<std::size_t>(c - '0');
    }
    // One spelling per frame: "audio/7", never "audio/07".
    if (key.size() > 7 && key[6] == '0')
    {
        return std::nullopt;
    }
    return n;
}

void appendExportPictureRecord(std::string& out, std::string_view sourceKey, std::vector<std::uint8_t> const& picture)
{
    appendFrameRecord(out, RecordKind::Source, sourceKey, picture.data(), picture.size());
}

void appendExportAudioRecord(std::string& out, std::size_t frame, std::vector<float> const& samples)
{
    auto const bytes = audioToBytes(samples);
    appendFrameRecord(out, RecordKind::Source, exportAudioKey(frame), nullptr, 0, bytes.data(), bytes.size());
}

char const* jobKindName(JobKind kind)
{
    return kind == JobKind::Render ? "render" : "export";
}

bool JobRequest::operator==(JobRequest const& other) const
{
    if (kind != other.kind)
    {
        return false;
    }
    return kind == JobKind::Render ? render == other.render : exports == other.exports;
}

std::string JobRequest::toJson() const
{
    return std::string("{\"kind\":\"") + jobKindName(kind) + "\",\"spec\":" + (kind == JobKind::Render ? render.toJson() : exports.toJson()) + "}";
}

bool JobRequest::fromJson(std::string const& body, JobRequest& out, std::string& error)
{
    Json json;
    if (!parseObject(body, json, error))
    {
        return false;
    }
    auto const* kind = json.get("kind");
    auto const* spec = json.get("spec");
    auto const kindText = kind != nullptr ? jsonText(*kind) : std::nullopt;
    if (!kindText || (*kindText != "render" && *kindText != "export"))
    {
        error = "\"kind\" must be render or export";
        return false;
    }
    if (spec == nullptr)
    {
        error = "missing \"spec\"";
        return false;
    }
    JobRequest request;
    if (*kindText == "render")
    {
        request.kind = JobKind::Render;
        if (!RenderSpec::fromJson(*spec, request.render, error))
        {
            return false;
        }
    }
    else
    {
        request.kind = JobKind::Export;
        if (!ExportSpec::fromJson(*spec, request.exports, error))
        {
            return false;
        }
    }
    out = std::move(request);
    return true;
}

// ----------------------------------------------------------------------------------------------- status documents

std::string JobStatus::toJson() const
{
    std::ostringstream out;
    out << "{\"key\":" << jsonQuote(key) << ",\"kind\":\"" << jobKindName(kind) << "\",\"state\":" << jsonQuote(state) << ",\"phase\":" << jsonQuote(phase)
        << ",\"progress\":" << jsonNumber(progress) << ",\"have_sources\":" << haveSources << ",\"sources_total\":" << sourcesTotal
        << ",\"results_ready\":" << resultsReady << ",\"results_total\":" << resultsTotal << ",\"start_index\":" << startIndex
        << ",\"next_index\":" << nextIndex << ",\"error\":" << (error.empty() ? std::string("null") : jsonQuote(error))
        << ",\"lease_expires_ns\":" << leaseExpiresNs << ",\"file_bytes\":" << fileBytes
        << ",\"file_sha256\":" << (fileSha256.empty() ? std::string("null") : jsonQuote(fileSha256))
        << ",\"encoder\":" << (encoder.empty() ? std::string("null") : jsonQuote(encoder)) << ",\"file_expires_ns\":" << fileExpiresNs << '}';
    return out.str();
}

bool JobStatus::fromJson(std::string const& body, JobStatus& out, std::string& error)
{
    Json json;
    if (!parseObject(body, json, error))
    {
        return false;
    }
    JobStatus status;
    Reader r{json, error};
    std::string kind = "render";
    if (!r.text("key", status.key, false) || !r.text("kind", kind, false) || !r.text("state", status.state) || !r.text("phase", status.phase, false) ||
        !r.number("progress", status.progress, false) || !r.integer("have_sources", status.haveSources, false) ||
        !r.integer("sources_total", status.sourcesTotal, false) || !r.integer("results_ready", status.resultsReady, false) ||
        !r.integer("results_total", status.resultsTotal, false) || !r.integer("start_index", status.startIndex, false) ||
        !r.integer("next_index", status.nextIndex, false) || !r.text("error", status.error, false) ||
        !r.unsignedInt("lease_expires_ns", status.leaseExpiresNs, false) || !r.integer("file_bytes", status.fileBytes, false) ||
        !r.text("file_sha256", status.fileSha256, false) || !r.text("encoder", status.encoder, false) ||
        !r.unsignedInt("file_expires_ns", status.fileExpiresNs, false))
    {
        return false;
    }
    status.kind = kind == "export" ? JobKind::Export : JobKind::Render;
    out = std::move(status);
    return true;
}

std::string WorkerStatus::toJson() const
{
    std::ostringstream out;
    out << "{\"protocol\":" << jsonQuote(protocol) << ",\"version\":" << jsonQuote(version) << ",\"gpu\":";
    if (gpuName.empty())
    {
        out << "null";
    }
    else
    {
        out << "{\"name\":" << jsonQuote(gpuName) << ",\"memory_mb\":" << gpuMemoryMb << '}';
    }
    out << ",\"engines\":" << stringList(engines) << ",\"formats\":" << stringList(formats) << ",\"codecs\":" << stringList(codecs)
        << ",\"slots\":{\"render\":" << renderSlots << ",\"export\":" << exportSlots << "},\"queue\":{\"renders\":" << queuedRenders
        << ",\"exports\":" << queuedExports << "},\"running\":{\"renders\":" << runningRenders << ",\"exports\":" << runningExports
        << "},\"accepting\":" << (accepting ? "true" : "false") << ",\"fake_engine\":" << (fakeEngine.empty() ? std::string("null") : jsonQuote(fakeEngine))
        << '}';
    return out.str();
}

bool WorkerStatus::fromJson(std::string const& body, WorkerStatus& out, std::string& error)
{
    Json json;
    if (!parseObject(body, json, error))
    {
        return false;
    }
    WorkerStatus status;
    Reader r{json, error};
    if (!r.text("protocol", status.protocol) || !r.text("version", status.version, false) || !r.texts("engines", status.engines) ||
        !r.texts("formats", status.formats) || !r.texts("codecs", status.codecs) || !r.boolean("accepting", status.accepting, false) ||
        !r.text("fake_engine", status.fakeEngine, false))
    {
        return false;
    }
    if (auto const* gpu = json.get("gpu"); gpu != nullptr && gpu->kind == Json::Kind::Object)
    {
        Reader g{*gpu, error};
        if (!g.text("name", status.gpuName, false) || !g.integer("memory_mb", status.gpuMemoryMb, false))
        {
            return false;
        }
    }
    auto pair = [&](char const* name, char const* first, int& a, char const* second, int& b) {
        auto const* object = json.get(name);
        if (object == nullptr || object->kind != Json::Kind::Object)
        {
            return true;
        }
        Reader o{*object, error};
        return o.integer(first, a, false) && o.integer(second, b, false);
    };
    if (!pair("slots", "render", status.renderSlots, "export", status.exportSlots) ||
        !pair("queue", "renders", status.queuedRenders, "exports", status.queuedExports) ||
        !pair("running", "renders", status.runningRenders, "exports", status.runningExports))
    {
        return false;
    }
    out = std::move(status);
    return true;
}
} // namespace replay::worker
