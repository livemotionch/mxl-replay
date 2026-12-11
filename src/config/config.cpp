#include "config/config.hpp"

#include "nmos/ids.hpp"
#include "util/json.hpp"
#include "util/logging.hpp"
#include "util/uuid.hpp"

#include <ifaddrs.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace replay
{
namespace
{
std::string lower(std::string text)
{
    for (char& c : text)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

bool parseBool(std::string const& text, bool* out)
{
    auto const v = lower(text);
    if (v == "true" || v == "1" || v == "yes" || v == "on")
    {
        *out = true;
        return true;
    }
    if (v == "false" || v == "0" || v == "no" || v == "off")
    {
        *out = false;
        return true;
    }
    return false;
}

int parseInt(std::string const& key, std::string const& text, int min, int max)
{
    try
    {
        std::size_t used = 0;
        int const value = std::stoi(text, &used);
        if (used != text.size() || !(value >= min && value <= max))
        {
            throw ConfigError(key + " is outside " + std::to_string(min) + ".." + std::to_string(max));
        }
        return value;
    }
    catch (ConfigError const&)
    {
        throw;
    }
    catch (...)
    {
        throw ConfigError(key + " is not an integer");
    }
}

double parseDouble(std::string const& key, std::string const& text, double min, double max)
{
    try
    {
        std::size_t used = 0;
        double const value = std::stod(text, &used);
        if (used != text.size() || !(value >= min && value <= max))
        {
            throw ConfigError(key + " is out of range");
        }
        return value;
    }
    catch (ConfigError const&)
    {
        throw;
    }
    catch (...)
    {
        throw ConfigError(key + " is not a number");
    }
}

std::string take(std::map<std::string, std::string> const& values, std::string const& key, std::string const& fallback)
{
    auto const it = values.find(key);
    return it == values.end() ? fallback : it->second;
}

// Empty, or an absolute URL of one of `schemes` with a host, an optional port, and no path other
// than "/", no credentials, query or fragment. A trailing slash is removed. (As mxl-multiviewer 1.4.0.)
std::string baseUrl(std::string const& key, std::string const& value, std::vector<std::string> const& schemes)
{
    if (value.empty())
    {
        return {};
    }
    std::string names;
    for (auto const& name : schemes)
    {
        names += (names.empty() ? "" : " or ") + name;
    }
    auto const sep = value.find("://");
    auto const scheme = sep == std::string::npos ? std::string{} : lower(value.substr(0, sep));
    if (std::find(schemes.begin(), schemes.end(), scheme) == schemes.end())
    {
        throw ConfigError(key + " must be an absolute " + names + " URL");
    }
    auto rest = value.substr(sep + 3);
    if (!rest.empty() && rest.back() == '/')
    {
        rest.pop_back();
    }
    if (rest.empty() || rest.find_first_of("/@?# ") != std::string::npos)
    {
        throw ConfigError(key + " must be an absolute " + names + " URL with a host and no path");
    }
    return scheme + "://" + rest;
}

// PREVIEW_PATH_PREFIX: MediaMTX path segments joined by '/'; outer slashes are dropped, empty is the default.
std::string pathPrefix(std::string const& value)
{
    auto const first = value.find_first_not_of('/');
    if (first == std::string::npos)
    {
        return Config{}.previewPathPrefix;
    }
    auto const prefix = value.substr(first, value.find_last_not_of('/') - first + 1);
    std::stringstream stream(prefix);
    std::string segment;
    while (std::getline(stream, segment, '/'))
    {
        if (segment.empty() || segment == "." || segment == ".." ||
            segment.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._~-") != std::string::npos)
        {
            throw ConfigError("PREVIEW_PATH_PREFIX must be path segments of letters, digits, '.', '_', '~' and '-' joined by '/'");
        }
    }
    return prefix;
}

// The built-in MediaMTX listens next to the web and NMOS ports: no two may be the same.
void checkPreviewPorts(Config const& cfg)
{
    std::vector<std::pair<std::string, int>> ports{{"WEB_PORT", cfg.webPort},
        {"MEDIAMTX_RTSP_PORT", cfg.mediamtxRtspPort},
        {"MEDIAMTX_WHEP_PORT", cfg.mediamtxWhepPort},
        {"MEDIAMTX_HLS_PORT", cfg.mediamtxHlsPort},
        {"MEDIAMTX_ICE_UDP_PORT", cfg.mediamtxIcePort}};
    if (cfg.nmosEnable)
    {
        ports.push_back({"NMOS_PORT", cfg.nmosPort});
        ports.push_back({"NMOS_PORT+1", cfg.nmosPort + 1});
    }
    for (std::size_t i = 0; i < ports.size(); ++i)
    {
        for (std::size_t j = i + 1; j < ports.size(); ++j)
        {
            if (ports[i].second != 0 && ports[i].second == ports[j].second)
            {
                throw ConfigError(ports[i].first + " collides with " + ports[j].first);
            }
        }
    }
}

bool isIndexedKey(std::string const& key, char const* prefix, int* index, std::string* field)
{
    std::string const head(prefix);
    if (key.rfind(head, 0) != 0)
    {
        return false;
    }
    auto const underscore = key.find('_');
    if (underscore == std::string::npos || underscore <= head.size())
    {
        return false;
    }
    try
    {
        std::size_t used = 0;
        int const n = std::stoi(key.substr(head.size(), underscore - head.size()), &used);
        if (used != underscore - head.size() || n < 1 || n > 16)
        {
            return false;
        }
        if (index != nullptr)
        {
            *index = n;
        }
        if (field != nullptr)
        {
            *field = key.substr(underscore + 1);
        }
        return true;
    }
    catch (...)
    {
        return false;
    }
}

bool knownIndexed(std::string const& key)
{
    int index = 0;
    std::string field;
    if (isIndexedKey(key, "CAM", &index, &field))
    {
        static std::vector<std::string> const fields = {"LABEL", "COLOUR", "COLOR", "RECORD", "AUDIO", "PHASES", "BUFFER_HOURS", "HFR_FPS"};
        return std::find(fields.begin(), fields.end(), field) != fields.end();
    }
    if (isIndexedKey(key, "CH", &index, &field))
    {
        static std::vector<std::string> const fields = {"LABEL", "IDLE", "MOTION", "AUDIO", "TC", "FLOW", "ATMOS", "LOCK", "PLAY_ON_TALLY", "IDLE_PLAYLIST"};
        return std::find(fields.begin(), fields.end(), field) != fields.end();
    }
    if (isIndexedKey(key, "OP", &index, &field))
    {
        static std::vector<std::string> const fields = {"LABEL", "CHANNELS", "MULTIVIEW", "CONTROLLED"};
        return std::find(fields.begin(), fields.end(), field) != fields.end();
    }
    return false;
}

std::uint64_t parseU64(std::string const& key, std::string const& text, std::uint64_t min, std::uint64_t max)
{
    try
    {
        std::size_t used = 0;
        unsigned long long const value = std::stoull(text, &used);
        if (used != text.size() || !(value >= min && value <= max))
        {
            throw ConfigError(key + " is out of range");
        }
        return static_cast<std::uint64_t>(value);
    }
    catch (ConfigError const&)
    {
        throw;
    }
    catch (...)
    {
        throw ConfigError(key + " is not an integer");
    }
}

std::map<std::string, std::vector<std::string>> parseNmosTags(std::string const& text)
{
    std::map<std::string, std::vector<std::string>> tags;
    if (text.empty())
    {
        return tags;
    }
    Json doc;
    if (!parseJson(text, doc) || doc.kind != Json::Kind::Object)
    {
        throw ConfigError("NMOS_TAGS must be a JSON object of string arrays");
    }
    for (auto const& [key, member] : doc.members)
    {
        if (member.kind != Json::Kind::Array ||
            !std::all_of(member.items.begin(), member.items.end(), [](Json const& item) { return item.kind == Json::Kind::String; }))
        {
            throw ConfigError("NMOS_TAGS values must be arrays of strings");
        }
        auto& values = tags[key];
        values.clear();
        for (auto const& item : member.items)
        {
            values.push_back(item.text);
        }
    }
    return tags;
}
} // namespace

std::vector<std::string> configKeys()
{
    return {"HOST_ID", "REPLAY_FORMAT", "REPLAY_INPUTS", "REPLAY_CHANNELS", "REPLAY_OPERATORS", "REPLAY_STORAGE_DIR", "REPLAY_STORAGE_STRIPES", "REPLAY_BUFFER_HOURS", "REPLAY_JPEG_QUALITY", "REPLAY_CODEC", "REPLAY_VMX_PROFILE",
        "REPLAY_VMX_QUALITY", "REPLAY_VMX_THREADS", "REPLAY_UPLOAD_MAX_MB",
        "REPLAY_PROTECT_MAX_PCT", "REPLAY_FLOW_MODULE", "REPLAY_INTERP_PRESET", "REPLAY_INTERP_METHOD", "REPLAY_RIFE_MODEL", "REPLAY_RIFE_PROVIDER", "REPLAY_GPU", "REPLAY_GPU_FLOWS", "REPLAY_RENDER_ENGINES", "REPLAY_JOBS_ON_AIR", "REPLAY_RENDER_MAX_FPS", "REPLAY_WORKERS", "REPLAY_WORKERS_FILE", "REPLAY_WORKER_TOKEN", "REPLAY_WORKER_TOKEN_FILE", "REPLAY_WORKER_TOKENS", "REPLAY_WORKER_TOKENS_FILE", "REPLAY_LOCAL_JOBS", "REPLAY_WORKER_MAX_MBPS", "REPLAY_PREVIEW_ENCODER", "REPLAY_SLOWMO_AUDIO", "REPLAY_AUDIO_CHANNELS", "REPLAY_RAMP_FRAMES", "REPLAY_HFR_SNAP",
        "REPLAY_SEGMENT_SECONDS", "REPLAY_LIVE_DELAY_FRAMES", "REPLAY_TIMEZONE", "REPLAY_OUTPUT_SLACK_GRAINS", "REPLAY_PLAYOUT_DISK_HOLD_MS", "REPLAY_ALLOW_CPU_INTERP", "REPLAY_STORAGE_MIN_MBPS", "REPLAY_WRITE_QUEUE_MB",
        "REPLAY_INPUT_STALL_S", "REPLAY_ODIRECT", "REPLAY_SYNTHETIC", "REPLAY_SYNTHETIC_FILE", "REPLAY_STATE_DIR", "MXL_DOMAIN_SCAN_PATH", "MXL_OUTPUT_DOMAIN_DIR",
        "MXL_OUTPUT_DOMAIN_ID",
        "MXL_HISTORY_DURATION", "MXL_CLEANUP_ON_EXIT", "SHUTDOWN_TIMEOUT_S", "NMOS_ENABLE", "NMOS_REGISTRY_ADDRESS", "NMOS_REGISTRY_PORT",
        "NMOS_QUERY_ADDRESS", "NMOS_QUERY_PORT", "NMOS_DNS_SD", "NMOS_PORT", "NMOS_SEED", "NMOS_LABEL", "NMOS_TAGS", "NMOS_HOST_ADDRESS", "WEB_ENABLE",
        "WEB_PORT", "LOG_LEVEL", "LOG_FORMAT", "REPLAY_CONFIG_FILE", "REPLAY_PREVIEW_MODE", "PREVIEW_PUBLISH_URL", "PREVIEW_PATH_PREFIX",
        "PREVIEW_WHEP_URL", "PREVIEW_HLS_URL", "MEDIAMTX_RTSP_PORT", "MEDIAMTX_WHEP_PORT", "MEDIAMTX_HLS_PORT", "MEDIAMTX_ICE_UDP_PORT",
        "PREVIEW_BITRATE_KBPS", "PREVIEW_MOSAIC_SCALE", "PREVIEW_OPERATOR_MOSAIC", "PREVIEW_MOSAIC_OUTPUT", "PREVIEW_MULTIVIEW_BITRATE_KBPS", "PREVIEW_MULTIVIEW_MAX_HEIGHT", "PREVIEW_MULTIVIEW_STREAMS", "TSL_ENABLE", "TSL_UDP_PORT", "TSL_TCP_PORT", "TSL_SCREEN", "TSL_MAP"};
}

std::string hostnameString()
{
    char buf[256] = {};
    if (gethostname(buf, sizeof(buf) - 1) != 0)
    {
        return "replay";
    }
    return buf;
}

bool isIpv4Literal(std::string const& text)
{
    in_addr addr{};
    return inet_pton(AF_INET, text.c_str(), &addr) == 1;
}

std::string firstNonLoopbackIpv4()
{
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0)
    {
        return {};
    }
    std::string found;
    for (auto* cursor = list; cursor != nullptr; cursor = cursor->ifa_next)
    {
        if (cursor->ifa_addr == nullptr || cursor->ifa_addr->sa_family != AF_INET)
        {
            continue;
        }
        auto const& in = reinterpret_cast<sockaddr_in const*>(cursor->ifa_addr)->sin_addr;
        char text[INET_ADDRSTRLEN] = {};
        if (inet_ntop(AF_INET, &in, text, sizeof(text)) == nullptr)
        {
            continue;
        }
        std::string const address(text);
        if (address == "0.0.0.0" || address.rfind("127.", 0) == 0)
        {
            continue;
        }
        found = address;
        break;
    }
    freeifaddrs(list);
    return found;
}

std::string stateDirectory(std::map<std::string, std::string> const& env, std::map<std::string, std::string> const& file)
{
    if (env.count("REPLAY_STATE_DIR") != 0)
    {
        return env.at("REPLAY_STATE_DIR");
    }
    if (file.count("REPLAY_STATE_DIR") != 0)
    {
        return file.at("REPLAY_STATE_DIR");
    }
    return "/config";
}

std::string nodeLabel(Config const& config)
{
    return config.nmosLabelExplicit ? config.nmosLabel : config.hostId;
}

std::string deviceLabel(Config const& config)
{
    return config.nmosLabelExplicit ? config.nmosLabel : "MXL Replay";
}

char const* idleName(IdleSource idle)
{
    switch (idle)
    {
    case IdleSource::Last:
        return "last";
    case IdleSource::Black:
        return "black";
    case IdleSource::E2e:
        return "e2e";
    }
    return "last";
}

char const* tcModeName(TcMode mode)
{
    return mode == TcMode::Output ? "output" : "source";
}

char const* flowModuleName(FlowModuleKind kind)
{
    return kind == FlowModuleKind::Ofa ? "ofa" : kind == FlowModuleKind::Nvof ? "nvof" : "dis-cuda";
}

FlowModuleKind parseFlowModule(std::string const& text, bool* ok)
{
    if (ok != nullptr)
    {
        *ok = true;
    }
    if (text == "ofa")
    {
        return FlowModuleKind::Ofa;
    }
    if (text == "nvof")
    {
        return FlowModuleKind::Nvof;
    }
    if (text != "dis-cuda" && ok != nullptr)
    {
        *ok = false;
    }
    return FlowModuleKind::DisCuda;
}

std::map<std::string, std::string> readConfigFile(std::string const& path)
{
    std::ifstream in(path);
    if (!in)
    {
        throw ConfigError("cannot read config file " + path);
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    auto const text = buffer.str();
    std::map<std::string, std::string> values;
    auto const first = text.find_first_not_of(" \t\r\n");
    if (first != std::string::npos && text[first] == '{')
    {
        // A JSON object of strings, read by the JSON parser (1.8.2): escapes such as \" and \u00e9 are
        // decoded, so a value may hold JSON itself (NMOS_TAGS).
        Json doc;
        if (!parseJson(text, doc) || doc.kind != Json::Kind::Object)
        {
            throw ConfigError("config file " + path + " is not a valid JSON object");
        }
        for (auto const& [key, member] : doc.members)
        {
            if (member.kind != Json::Kind::String)
            {
                throw ConfigError("config file " + path + ": the value of " + key + " is not a string");
            }
            values[key] = member.text;
        }
        return values;
    }
    std::string line;
    std::istringstream lines(text);
    while (std::getline(lines, line))
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#')
        {
            continue;
        }
        auto const eq = line.find('=');
        if (eq == std::string::npos)
        {
            throw ConfigError("config line is not KEY=value");
        }
        values[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return values;
}

std::string configFileJson(std::map<std::string, std::string> const& values)
{
    std::string out = "{\n";
    bool first = true;
    for (auto const& [key, value] : values)
    {
        if (!first)
        {
            out += ",\n";
        }
        first = false;
        out += "  \"" + jsonEscape(key) + "\": \"" + jsonEscape(value) + '"';
    }
    out += "\n}\n";
    return out;
}

bool writeConfigFile(std::string const& path, std::map<std::string, std::string> const& values, std::string& error)
{
    // Written next to it, synced, and renamed over it, then the directory synced: a crash or a power
    // cut leaves the old file or the new one, never an empty or half one.
    auto const temp = path + ".tmp";
    auto const text = configFileJson(values);
    int const fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    bool ok = fd >= 0;
    std::size_t done = 0;
    while (ok && done < text.size())
    {
        auto const n = ::write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        ok = n > 0;
        done += ok ? static_cast<std::size_t>(n) : 0;
    }
    ok = ok && ::fsync(fd) == 0;
    if (fd >= 0)
    {
        ok = ::close(fd) == 0 && ok;
    }
    ok = ok && ::rename(temp.c_str(), path.c_str()) == 0;
    if (!ok)
    {
        error = "cannot write " + path + ": " + std::strerror(errno);
        ::unlink(temp.c_str());
        return false;
    }
    auto const dir = std::filesystem::path(path).parent_path().string();
    int const dirFd = ::open(dir.empty() ? "." : dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd >= 0)
    {
        ::fsync(dirFd);
        ::close(dirFd);
    }
    return true;
}

LoadedConfig loadStartupConfig(std::map<std::string, std::string> const& env, std::map<std::string, std::string> const& file, std::string const& statePath)
{
    std::map<std::string, std::string> state;
    std::string problem;
    if (std::filesystem::is_regular_file(statePath))
    {
        try
        {
            // Replay never writes an empty file: an empty (or blank) one is a cut-off write.
            std::ifstream in(statePath, std::ios::binary);
            std::stringstream text;
            text << in.rdbuf();
            if (text.str().find_first_not_of(" \t\r\n") == std::string::npos)
            {
                throw ConfigError("the state file " + statePath + " is empty");
            }
            state = readConfigFile(statePath);
            auto loaded = loadConfig(env, file, state);
            if (!loaded.droppedStateKeys.empty())
            {
                // A 1.8.1 state file holds every key that was set, the environment's too: those are the
                // platform's, so they leave the file (a key later removed from env falls back to its default).
                std::string keys;
                for (auto const& key : loaded.droppedStateKeys)
                {
                    keys += (keys.empty() ? "" : ",") + key;
                }
                std::string error;
                bool const written = writeConfigFile(statePath, loaded.state, error);
                logInfo("state_config_platform_keys_dropped", {{"path", statePath}, {"keys", keys}, {"rewritten", written ? "true" : "false"}, {"error", error}});
            }
            return loaded;
        }
        catch (ConfigError const& ex)
        {
            problem = ex.what();
        }
        // Without the state file: if env and the config file load, the state file was the problem.
        // It is written by replay itself, so a broken one must not stop every start (exit 78 in a loop).
        auto loaded = loadConfig(env, file, {});
        // An older config.json.bad is kept: the new one gets the time (UTC) in its name.
        auto aside = statePath + ".bad";
        if (std::filesystem::exists(aside))
        {
            char stamp[32];
            auto const now = std::time(nullptr);
            std::tm utc{};
            gmtime_r(&now, &utc);
            std::strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &utc);
            aside = statePath + ".bad-" + stamp;
            for (int n = 2; std::filesystem::exists(aside); ++n)
            {
                aside = statePath + ".bad-" + stamp + "-" + std::to_string(n);
            }
        }
        std::error_code ec;
        std::filesystem::rename(statePath, aside, ec);
        logError("state_config_invalid", {{"path", statePath}, {"error", problem}, {"moved_to", ec ? std::string{} : aside},
                                             {"rename_error", ec ? ec.message() : std::string{}}});
        return loaded;
    }
    return loadConfig(env, file, state);
}

LoadedConfig loadConfig(std::map<std::string, std::string> const& env, std::map<std::string, std::string> const& file,
    std::map<std::string, std::string> const& state)
{
    auto const known = configKeys();
    // Settings of what was removed (the web UIs and their shotbox click, 1.8.7-lm.16; the operator mosaics' tile ring,
    // 1.8.7-lm.22): ignored where they are still set.
    static char const* const retired[] = {"WIDGET_FRAME_ANCESTORS", "REPLAY_PLAY_ON_FIRST_CLICK", "PREVIEW_OPERATOR_MOSAIC_RING_MB"};
    auto const isRetired = [](std::string const& key) { return std::any_of(std::begin(retired), std::end(retired), [&](char const* r) { return key == r; }); };
    auto rejectUnknown = [&](std::map<std::string, std::string> const& source, char const* origin) {
        for (auto const& [key, value] : source)
        {
            (void)value;
            if (std::find(known.begin(), known.end(), key) == known.end() && !knownIndexed(key) && !isRetired(key))
            {
                throw ConfigError(std::string("unknown configuration key ") + key + " in " + origin);
            }
        }
    };
    rejectUnknown(file, "the config file");
    rejectUnknown(state, "the state file");
    std::map<std::string, std::string> values = state;
    for (auto const& [key, value] : file)
    {
        values[key] = value;
    }
    auto const platformKey = [&](std::string const& key) {
        return file.count(key) != 0 || (env.count(key) != 0 && (std::find(known.begin(), known.end(), key) != known.end() || knownIndexed(key)));
    };
    for (auto const& [key, value] : env)
    {
        if (std::find(known.begin(), known.end(), key) != known.end() || knownIndexed(key))
        {
            values[key] = value;
        }
    }
    LoadedConfig loaded;
    // The state file holds what the UI set (1.8.2); a key the platform sets (env, config file) is its.
    for (auto const& [key, value] : state)
    {
        if (platformKey(key))
        {
            loaded.droppedStateKeys.push_back(key);
        }
        else
        {
            loaded.state[key] = value;
        }
    }
    Config& cfg = loaded.config;
    cfg.hostId = take(values, "HOST_ID", hostnameString());
    try
    {
        cfg.format = parseVideoFormat(take(values, "REPLAY_FORMAT", "1080p50"));
    }
    catch (std::exception const& ex)
    {
        throw ConfigError(ex.what());
    }
    cfg.inputs = parseInt("REPLAY_INPUTS", take(values, "REPLAY_INPUTS", "4"), 1, 16);
    cfg.channels = parseInt("REPLAY_CHANNELS", take(values, "REPLAY_CHANNELS", "2"), 1, 8);
    cfg.audioChannels = parseInt("REPLAY_AUDIO_CHANNELS", take(values, "REPLAY_AUDIO_CHANNELS", "2"), 1, 16);
    cfg.stateDir = take(values, "REPLAY_STATE_DIR", "/config");
    if (cfg.stateDir.empty())
    {
        throw ConfigError("REPLAY_STATE_DIR is empty");
    }
    cfg.storageDir = take(values, "REPLAY_STORAGE_DIR", "/data/replay");
    {
        // Comma-separated absolute directories, none of them REPLAY_STORAGE_DIR or inside another.
        std::stringstream list(take(values, "REPLAY_STORAGE_STRIPES", ""));
        std::string item;
        auto const trimmed = [](std::string text) {
            while (!text.empty() && text.back() == '/')
            {
                text.pop_back();
            }
            return text;
        };
        while (std::getline(list, item, ','))
        {
            auto const first = item.find_first_not_of(" \t");
            item = first == std::string::npos ? std::string{} : trimmed(item.substr(first, item.find_last_not_of(" \t") - first + 1));
            if (item.empty())
            {
                continue;
            }
            if (item.front() != '/')
            {
                throw ConfigError("REPLAY_STORAGE_STRIPES entries must be absolute directories");
            }
            for (auto const& other : [&] {
                     auto all = cfg.storageStripes;
                     all.push_back(trimmed(cfg.storageDir));
                     return all;
                 }())
            {
                if (item == other || item.rfind(other + "/", 0) == 0 || other.rfind(item + "/", 0) == 0)
                {
                    throw ConfigError("REPLAY_STORAGE_STRIPES: " + item + " overlaps " + other);
                }
            }
            cfg.storageStripes.push_back(item);
        }
        if (cfg.storageStripes.size() > 15)
        {
            throw ConfigError("REPLAY_STORAGE_STRIPES has more than 15 directories");
        }
    }
    cfg.bufferHours = parseDouble("REPLAY_BUFFER_HOURS", take(values, "REPLAY_BUFFER_HOURS", "2"), 0.01, 48);
    cfg.jpegQuality = parseInt("REPLAY_JPEG_QUALITY", take(values, "REPLAY_JPEG_QUALITY", "92"), 1, 100);
    auto const codec = lower(take(values, "REPLAY_CODEC", "jpeg"));
    if (codec == "jpeg")
    {
        cfg.codec = PictureCodec::Jpeg;
    }
    else if (codec == "vmx")
    {
        cfg.codec = PictureCodec::Vmx;
    }
    else
    {
        throw ConfigError("REPLAY_CODEC must be jpeg or vmx");
    }
    cfg.vmx.profile = parseVmxProfile(lower(take(values, "REPLAY_VMX_PROFILE", "hq")));
    if (cfg.vmx.profile < 0)
    {
        throw ConfigError("REPLAY_VMX_PROFILE must be hq, sq, lq, omt_hq, omt_sq or omt_lq");
    }
    cfg.vmx.quality = parseInt("REPLAY_VMX_QUALITY", take(values, "REPLAY_VMX_QUALITY", "0"), 0, 98);
    cfg.vmx.threads = parseInt("REPLAY_VMX_THREADS", take(values, "REPLAY_VMX_THREADS", "1"), 1, 16);
    cfg.uploadMaxMb = parseInt("REPLAY_UPLOAD_MAX_MB", take(values, "REPLAY_UPLOAD_MAX_MB", "8192"), 0, 1048576);
    cfg.protectMaxPct = parseInt("REPLAY_PROTECT_MAX_PCT", take(values, "REPLAY_PROTECT_MAX_PCT", "50"), 1, 100);
    bool flowOk = false;
    cfg.flowModule = parseFlowModule(lower(take(values, "REPLAY_FLOW_MODULE", "dis-cuda")), &flowOk);
    if (!flowOk)
    {
        throw ConfigError("REPLAY_FLOW_MODULE must be dis-cuda, nvof or ofa");
    }
    auto const method = lower(take(values, "REPLAY_INTERP_METHOD", "bidir"));
    if (method != "bidir" && method != "legacy")
    {
        throw ConfigError("REPLAY_INTERP_METHOD must be bidir or legacy");
    }
    cfg.bidirectional = method == "bidir";
    cfg.rifeModel = take(values, "REPLAY_RIFE_MODEL", "");
    cfg.rifeProvider = lower(take(values, "REPLAY_RIFE_PROVIDER", "auto"));
    if (cfg.rifeProvider != "auto" && cfg.rifeProvider != "tensorrt" && cfg.rifeProvider != "cuda")
    {
        throw ConfigError("REPLAY_RIFE_PROVIDER must be auto, tensorrt or cuda");
    }
    cfg.gpuUse = lower(take(values, "REPLAY_GPU", "all"));
    if (cfg.gpuUse != "all" && cfg.gpuUse != "rife")
    {
        throw ConfigError("REPLAY_GPU must be all or rife");
    }
    auto const gpuFlows = lower(take(values, "REPLAY_GPU_FLOWS", "auto"));
    if (gpuFlows != "auto" && gpuFlows != "off")
    {
        throw ConfigError("REPLAY_GPU_FLOWS must be auto or off");
    }
    cfg.gpuFlows = gpuFlows == "auto";
    auto const engines = lower(take(values, "REPLAY_RENDER_ENGINES", "rife"));
    if (engines != "rife" && engines != "all")
    {
        throw ConfigError("REPLAY_RENDER_ENGINES must be rife or all");
    }
    cfg.offerNvof = engines == "all";
    bool onAirOk = false;
    cfg.jobsOnAir = parseJobsOnAir(lower(take(values, "REPLAY_JOBS_ON_AIR", "throttle")), &onAirOk);
    if (!onAirOk)
    {
        throw ConfigError("REPLAY_JOBS_ON_AIR must be run, throttle or pause");
    }
    cfg.renderMaxFps = parseDouble("REPLAY_RENDER_MAX_FPS", take(values, "REPLAY_RENDER_MAX_FPS", "4"), 0, 1000);
    if (std::string problem; !parseWorkerList(take(values, "REPLAY_WORKERS", ""), cfg.workers, problem))
    {
        throw ConfigError(problem);
    }
    cfg.workersFile = take(values, "REPLAY_WORKERS_FILE", "");
    if (!cfg.workersFile.empty() && cfg.workersFile.front() != '/')
    {
        throw ConfigError("REPLAY_WORKERS_FILE must be an absolute path");
    }
    // The token is never part of an error message.
    cfg.workerToken = take(values, "REPLAY_WORKER_TOKEN", "");
    if (cfg.workerToken.find_first_of(" \t\r\n,") != std::string::npos ||
        std::any_of(cfg.workerToken.begin(), cfg.workerToken.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; }))
    {
        throw ConfigError("REPLAY_WORKER_TOKEN must not contain spaces, commas or control characters");
    }
    if (std::string problem; !parseWorkerTokenList(take(values, "REPLAY_WORKER_TOKENS", ""), cfg.workerTokens, problem))
    {
        throw ConfigError(problem);
    }
    cfg.workerTokensFile = take(values, "REPLAY_WORKER_TOKENS_FILE", "");
    cfg.workerTokenFile = take(values, "REPLAY_WORKER_TOKEN_FILE", "");
    for (auto const* file : {&cfg.workerTokensFile, &cfg.workerTokenFile})
    {
        if (!file->empty() && file->front() != '/')
        {
            throw ConfigError("REPLAY_WORKER_TOKENS_FILE and REPLAY_WORKER_TOKEN_FILE must be absolute paths");
        }
    }
    // With a token file the tokens may come later (a worker without one is refused until then).
    bool const tokenFiles = !cfg.workerTokensFile.empty() || !cfg.workerTokenFile.empty();
    if (cfg.workerToken.empty() && !tokenFiles &&
        std::any_of(cfg.workers.begin(), cfg.workers.end(), [&](WorkerEndpoint const& endpoint) { return endpoint.token.empty() && cfg.workerTokens.count(endpoint.name) == 0; }))
    {
        throw ConfigError("REPLAY_WORKER_TOKEN is required with REPLAY_WORKERS entries without their own token (name=url#token)");
    }
    bool localJobsOk = false;
    cfg.localJobs = parseLocalJobs(lower(take(values, "REPLAY_LOCAL_JOBS", "fallback")), &localJobsOk);
    if (!localJobsOk)
    {
        throw ConfigError("REPLAY_LOCAL_JOBS must be fallback or never");
    }
    cfg.workerMaxMbps = parseDouble("REPLAY_WORKER_MAX_MBPS", take(values, "REPLAY_WORKER_MAX_MBPS", "0"), 0, 1000000);
    bool presetOk = false;
    cfg.preset = parsePreset(lower(take(values, "REPLAY_INTERP_PRESET", "balanced")), &presetOk);
    if (!presetOk)
    {
        throw ConfigError("REPLAY_INTERP_PRESET must be fast, balanced or quality");
    }
    bool audioOk = false;
    cfg.slowmoAudio = parseAudioMode(lower(take(values, "REPLAY_SLOWMO_AUDIO", "mute")), &audioOk);
    if (!audioOk)
    {
        throw ConfigError("REPLAY_SLOWMO_AUDIO must be mute, stretch or follow");
    }
    cfg.rampFrames = parseInt("REPLAY_RAMP_FRAMES", take(values, "REPLAY_RAMP_FRAMES", "3"), 0, 60);
    cfg.hfrSnap = parseDouble("REPLAY_HFR_SNAP", take(values, "REPLAY_HFR_SNAP", "0.1"), 0, 1);
    cfg.segmentSeconds = parseInt("REPLAY_SEGMENT_SECONDS", take(values, "REPLAY_SEGMENT_SECONDS", "10"), 1, 120);
    cfg.liveDelayFrames = parseInt("REPLAY_LIVE_DELAY_FRAMES", take(values, "REPLAY_LIVE_DELAY_FRAMES", "2"), 0, 30);
    cfg.timezone = take(values, "REPLAY_TIMEZONE", "TAI");
    cfg.outputSlackGrains = parseInt("REPLAY_OUTPUT_SLACK_GRAINS", take(values, "REPLAY_OUTPUT_SLACK_GRAINS", "2"), 1, 25);
    cfg.playoutDiskHoldMs = parseInt("REPLAY_PLAYOUT_DISK_HOLD_MS", take(values, "REPLAY_PLAYOUT_DISK_HOLD_MS", "2000"), 0, 60000);
    cfg.inputStallS = parseDouble("REPLAY_INPUT_STALL_S", take(values, "REPLAY_INPUT_STALL_S", "2"), 0.1, 3600);
    bool flag = false;
    if (!parseBool(take(values, "REPLAY_ALLOW_CPU_INTERP", "false"), &flag))
    {
        throw ConfigError("REPLAY_ALLOW_CPU_INTERP must be a boolean");
    }
    cfg.allowCpuInterp = flag;
    cfg.storageMinMbps = parseDouble("REPLAY_STORAGE_MIN_MBPS", take(values, "REPLAY_STORAGE_MIN_MBPS", "100"), 0, 100000);
    cfg.writeQueueMb = parseInt("REPLAY_WRITE_QUEUE_MB", take(values, "REPLAY_WRITE_QUEUE_MB", "128"), 0, 65536);
    if (!parseBool(take(values, "REPLAY_ODIRECT", "false"), &flag))
    {
        throw ConfigError("REPLAY_ODIRECT must be a boolean");
    }
    cfg.odirect = flag;
    if (!parseBool(take(values, "REPLAY_SYNTHETIC", "false"), &flag))
    {
        throw ConfigError("REPLAY_SYNTHETIC must be a boolean");
    }
    cfg.synthetic = flag;
    cfg.syntheticFile = take(values, "REPLAY_SYNTHETIC_FILE", "");
    cfg.scanPath = take(values, "MXL_DOMAIN_SCAN_PATH", "/Volumes/mxl");
    cfg.historyDurationNs = parseU64("MXL_HISTORY_DURATION", take(values, "MXL_HISTORY_DURATION", "2000000000"), 1, 86400000000000ull);
    if (!parseBool(take(values, "MXL_CLEANUP_ON_EXIT", "false"), &flag))
    {
        throw ConfigError("MXL_CLEANUP_ON_EXIT must be a boolean");
    }
    cfg.cleanupOnExit = flag;
    cfg.shutdownTimeoutS = parseInt("SHUTDOWN_TIMEOUT_S", take(values, "SHUTDOWN_TIMEOUT_S", "10"), 1, 600);
    if (!parseBool(take(values, "NMOS_ENABLE", "true"), &flag))
    {
        throw ConfigError("NMOS_ENABLE must be a boolean");
    }
    cfg.nmosEnable = flag;
    cfg.nmosRegistryAddress = take(values, "NMOS_REGISTRY_ADDRESS", "");
    cfg.nmosRegistryPort = parseInt("NMOS_REGISTRY_PORT", take(values, "NMOS_REGISTRY_PORT", "3210"), 1, 65535);
    cfg.nmosQueryAddress = take(values, "NMOS_QUERY_ADDRESS", cfg.nmosRegistryAddress);
    if (values.count("NMOS_QUERY_PORT") != 0)
    {
        cfg.nmosQueryPort = parseInt("NMOS_QUERY_PORT", values.at("NMOS_QUERY_PORT"), 1, 65535);
    }
    else
    {
        if (cfg.nmosRegistryPort >= 65535)
        {
            throw ConfigError("NMOS_QUERY_PORT defaults to NMOS_REGISTRY_PORT + 1, which does not fit");
        }
        cfg.nmosQueryPort = cfg.nmosRegistryPort + 1;
    }
    if (!parseBool(take(values, "NMOS_DNS_SD", "false"), &flag))
    {
        throw ConfigError("NMOS_DNS_SD must be a boolean");
    }
    cfg.nmosDnsSd = flag;
    cfg.nmosPort = parseInt("NMOS_PORT", take(values, "NMOS_PORT", "3302"), 1, 65535);
    cfg.nmosSeed = take(values, "NMOS_SEED", cfg.hostId + "-replay");
    cfg.nmosLabelExplicit = values.count("NMOS_LABEL") != 0;
    cfg.nmosLabel = take(values, "NMOS_LABEL", "");
    try
    {
        cfg.nmosTags = parseNmosTags(take(values, "NMOS_TAGS", ""));
    }
    catch (ConfigError const&)
    {
        throw;
    }
    if (values.count("NMOS_HOST_ADDRESS") != 0)
    {
        cfg.nmosHostAddress = values.at("NMOS_HOST_ADDRESS");
    }
    else if (values.count("HOST_ID") != 0 && isIpv4Literal(values.at("HOST_ID")))
    {
        cfg.nmosHostAddress = values.at("HOST_ID");
    }
    else
    {
        cfg.nmosHostAddress = firstNonLoopbackIpv4();
    }
    if (!isIpv4Literal(cfg.nmosHostAddress) || cfg.nmosHostAddress == "0.0.0.0" || cfg.nmosHostAddress.rfind("127.", 0) == 0)
    {
        throw ConfigError("NMOS_HOST_ADDRESS must be a non-loopback IPv4 address");
    }
    if (!parseBool(take(values, "WEB_ENABLE", "true"), &flag))
    {
        throw ConfigError("WEB_ENABLE must be a boolean");
    }
    cfg.webEnable = flag;
    cfg.webPort = parseInt("WEB_PORT", take(values, "WEB_PORT", "8150"), 0, 65535);
    cfg.previewMode = lower(take(values, "REPLAY_PREVIEW_MODE", "jpeg"));
    if (cfg.previewMode.empty())
    {
        cfg.previewMode = "jpeg";
    }
    if (cfg.previewMode != "jpeg" && cfg.previewMode != "webrtc")
    {
        throw ConfigError("REPLAY_PREVIEW_MODE must be jpeg or webrtc");
    }
    cfg.previewPublishUrl = baseUrl("PREVIEW_PUBLISH_URL", take(values, "PREVIEW_PUBLISH_URL", ""), {"rtsp", "rtsps"});
    cfg.previewPathPrefix = pathPrefix(take(values, "PREVIEW_PATH_PREFIX", ""));
    cfg.previewWhepUrl = baseUrl("PREVIEW_WHEP_URL", take(values, "PREVIEW_WHEP_URL", ""), {"http", "https"});
    cfg.previewHlsUrl = baseUrl("PREVIEW_HLS_URL", take(values, "PREVIEW_HLS_URL", ""), {"http", "https"});
    cfg.mediamtxRtspPort = parseInt("MEDIAMTX_RTSP_PORT", take(values, "MEDIAMTX_RTSP_PORT", "8854"), 1, 65535);
    cfg.mediamtxWhepPort = parseInt("MEDIAMTX_WHEP_PORT", take(values, "MEDIAMTX_WHEP_PORT", "8689"), 1, 65535);
    cfg.mediamtxHlsPort = parseInt("MEDIAMTX_HLS_PORT", take(values, "MEDIAMTX_HLS_PORT", "8688"), 1, 65535);
    cfg.mediamtxIcePort = parseInt("MEDIAMTX_ICE_UDP_PORT", take(values, "MEDIAMTX_ICE_UDP_PORT", "8489"), 1, 65535);
    cfg.previewBitrateKbps = parseInt("PREVIEW_BITRATE_KBPS", take(values, "PREVIEW_BITRATE_KBPS", "5000"), 500, 50000);
    cfg.previewMosaicScale = parseInt("PREVIEW_MOSAIC_SCALE", take(values, "PREVIEW_MOSAIC_SCALE", "1"), 1, 2);
    {
        bool operatorMosaic = false;
        if (!parseBool(take(values, "PREVIEW_OPERATOR_MOSAIC", "false"), &operatorMosaic))
        {
            throw ConfigError("PREVIEW_OPERATOR_MOSAIC must be a boolean");
        }
        cfg.previewOperatorMosaic = operatorMosaic;
    }
    cfg.previewMosaicOutput = lower(take(values, "PREVIEW_MOSAIC_OUTPUT", "webrtc"));
    if (cfg.previewMosaicOutput != "webrtc" && cfg.previewMosaicOutput != "mxl")
    {
        throw ConfigError("PREVIEW_MOSAIC_OUTPUT must be webrtc or mxl");
    }
    cfg.previewMultiviewBitrateKbps = parseInt("PREVIEW_MULTIVIEW_BITRATE_KBPS", take(values, "PREVIEW_MULTIVIEW_BITRATE_KBPS", "10000"), 500, 50000);
    cfg.previewEncoder = lower(take(values, "REPLAY_PREVIEW_ENCODER", "auto"));
    if (cfg.previewEncoder != "auto" && cfg.previewEncoder != "nvenc" && cfg.previewEncoder != "x264")
    {
        throw ConfigError("REPLAY_PREVIEW_ENCODER must be auto, nvenc or x264");
    }
    cfg.previewMultiviewMaxHeight = parseInt("PREVIEW_MULTIVIEW_MAX_HEIGHT", take(values, "PREVIEW_MULTIVIEW_MAX_HEIGHT", "1080"), 360, 2160);
    {
        bool streams = true;
        if (!parseBool(take(values, "PREVIEW_MULTIVIEW_STREAMS", "true"), &streams))
        {
            throw ConfigError("PREVIEW_MULTIVIEW_STREAMS must be a boolean");
        }
        cfg.previewMultiviewStreams = streams;
    }
    if (cfg.previewMultiviewMaxHeight % 2 != 0)
    {
        throw ConfigError("PREVIEW_MULTIVIEW_MAX_HEIGHT must be even");
    }
    if (cfg.previewMode == "webrtc" && cfg.previewPublishUrl.empty())
    {
        checkPreviewPorts(cfg);
    }
    cfg.logLevel = lower(take(values, "LOG_LEVEL", "info"));
    cfg.logFormat = lower(take(values, "LOG_FORMAT", "json"));
    cfg.configFile = take(values, "REPLAY_CONFIG_FILE", "");
    cfg.outputDomainId = take(values, "MXL_OUTPUT_DOMAIN_ID", "");
    if (cfg.outputDomainId.empty())
    {
        cfg.outputDomainId = makeNmosIds(cfg.nmosSeed).domain;
    }
    else if (!isUuid(cfg.outputDomainId))
    {
        throw ConfigError("MXL_OUTPUT_DOMAIN_ID is not a UUID");
    }
    cfg.outputDomainDir = take(values, "MXL_OUTPUT_DOMAIN_DIR", cfg.scanPath + "/replay-" + shortId(cfg.outputDomainId));

    static char const* colours[] = {"#3b82f6", "#ef4444", "#22c55e", "#eab308", "#a855f7", "#f97316", "#14b8a6", "#ec4899", "#84cc16", "#06b6d4", "#f43f5e", "#6366f1"};
    for (int i = 1; i <= cfg.inputs; ++i)
    {
        CameraConfig camera;
        camera.index = i;
        camera.label = take(values, "CAM" + std::to_string(i) + "_LABEL", "Cam " + std::to_string(i));
        camera.colour = take(values, "CAM" + std::to_string(i) + "_COLOUR", take(values, "CAM" + std::to_string(i) + "_COLOR", colours[(i - 1) % 12]));
        if (!parseBool(take(values, "CAM" + std::to_string(i) + "_RECORD", "true"), &camera.record))
        {
            throw ConfigError("CAM record flag must be a boolean");
        }
        if (!parseBool(take(values, "CAM" + std::to_string(i) + "_AUDIO", "true"), &camera.audio))
        {
            throw ConfigError("CAM audio flag must be a boolean");
        }
        camera.phases = parseInt("CAM_PHASES", take(values, "CAM" + std::to_string(i) + "_PHASES", "1"), 1, 4);
        camera.bufferHours = parseDouble("CAM_BUFFER_HOURS", take(values, "CAM" + std::to_string(i) + "_BUFFER_HOURS", std::to_string(cfg.bufferHours)), 0.01, 48);
        camera.nativeFps = parseInt("CAM_HFR_FPS", take(values, "CAM" + std::to_string(i) + "_HFR_FPS", "0"), 0, 480);
        cfg.cameras.push_back(camera);
    }
    for (int i = 1; i <= cfg.channels; ++i)
    {
        ChannelConfig channel;
        channel.index = i;
        // LSM A, LSM B … (REPLAY_CHANNELS is at most 8).
        channel.label = take(values, "CH" + std::to_string(i) + "_LABEL", std::string("LSM ") + static_cast<char>('A' + i - 1));
        auto const idle = lower(take(values, "CH" + std::to_string(i) + "_IDLE", "last"));
        if (idle == "black")
        {
            channel.idle = IdleSource::Black;
        }
        else if (idle == "e2e")
        {
            channel.idle = IdleSource::E2e;
        }
        else if (idle == "last")
        {
            channel.idle = IdleSource::Last;
        }
        else
        {
            throw ConfigError("CH idle must be last, black or e2e");
        }
        bool ok = false;
        channel.motion = parseMotion(lower(take(values, "CH" + std::to_string(i) + "_MOTION", "interpolate")), &ok);
        if (!ok)
        {
            throw ConfigError("CH motion must be repeat, blend or interpolate");
        }
        channel.audio = parseAudioMode(lower(take(values, "CH" + std::to_string(i) + "_AUDIO", audioModeName(cfg.slowmoAudio))), &ok);
        if (!ok)
        {
            throw ConfigError("CH audio must be mute, stretch or follow");
        }
        auto const tc = lower(take(values, "CH" + std::to_string(i) + "_TC", "source"));
        if (tc == "output")
        {
            channel.timecode = TcMode::Output;
        }
        else if (tc == "source")
        {
            channel.timecode = TcMode::Source;
        }
        else
        {
            throw ConfigError("CH tc must be source or output");
        }
        bool moduleOk = false;
        channel.flow = parseFlowModule(lower(take(values, "CH" + std::to_string(i) + "_FLOW", flowModuleName(cfg.flowModule))), &moduleOk);
        if (!moduleOk)
        {
            throw ConfigError("CH flow must be dis-cuda, nvof or ofa");
        }
        channel.atmosCamera = parseInt("CH_ATMOS", take(values, "CH" + std::to_string(i) + "_ATMOS", "0"), 0, cfg.inputs);
        if (!parseBool(take(values, "CH" + std::to_string(i) + "_LOCK", i == 2 ? "false" : "false"), &channel.lockToFirst))
        {
            throw ConfigError("CH lock must be a boolean");
        }
        if (!parseBool(take(values, "CH" + std::to_string(i) + "_PLAY_ON_TALLY", "true"), &channel.playOnTally))
        {
            throw ConfigError("CH play on tally must be a boolean");
        }
        channel.idlePlaylist = take(values, "CH" + std::to_string(i) + "_IDLE_PLAYLIST", "");
        cfg.channelList.push_back(channel);
    }
    if (std::string problem; !Operators::parse(values, cfg.channels, cfg.operators, problem))
    {
        throw ConfigError(problem);
    }
    if (!parseBool(take(values, "TSL_ENABLE", "false"), &cfg.tslEnable))
    {
        throw ConfigError("TSL_ENABLE must be a boolean");
    }
    cfg.tslUdpPort = parseInt("TSL_UDP_PORT", take(values, "TSL_UDP_PORT", "8914"), 1, 65535);
    cfg.tslTcpPort = parseInt("TSL_TCP_PORT", take(values, "TSL_TCP_PORT", "8915"), 1, 65535);
    cfg.tslScreen = parseInt("TSL_SCREEN", take(values, "TSL_SCREEN", "-1"), -1, 65535);
    cfg.tslMap = take(values, "TSL_MAP", "");
    // display:channel pairs, display 0..65535, channel 1..REPLAY_CHANNELS.
    std::stringstream map(cfg.tslMap);
    std::string item;
    while (std::getline(map, item, ','))
    {
        auto const colon = item.find(':');
        if (colon == std::string::npos)
        {
            throw ConfigError("TSL_MAP entries must look like display:channel");
        }
        parseInt("TSL_MAP display", item.substr(0, colon), 0, 65535);
        parseInt("TSL_MAP channel", item.substr(colon + 1), 1, cfg.channels);
    }
    loaded.flat = values;
    return loaded;
}

std::string exportKeyValue(Config const& config)
{
    std::ostringstream out;
    out << "REPLAY_FORMAT=" << config.format.token() << "\n";
    out << "REPLAY_INPUTS=" << config.inputs << "\n";
    out << "REPLAY_CHANNELS=" << config.channels << "\n";
    out << "REPLAY_STORAGE_DIR=" << config.storageDir << "\n";
    if (!config.storageStripes.empty())
    {
        out << "REPLAY_STORAGE_STRIPES=";
        for (std::size_t i = 0; i < config.storageStripes.size(); ++i)
        {
            out << (i ? "," : "") << config.storageStripes[i];
        }
        out << "\n";
    }
    out << "REPLAY_BUFFER_HOURS=" << config.bufferHours << "\n";
    out << "REPLAY_JPEG_QUALITY=" << config.jpegQuality << "\n";
    out << "REPLAY_CODEC=" << pictureCodecName(config.codec) << "\n";
    out << "REPLAY_VMX_PROFILE=" << vmxProfileName(config.vmx.profile) << "\n";
    out << "REPLAY_VMX_QUALITY=" << config.vmx.quality << "\n";
    out << "REPLAY_VMX_THREADS=" << config.vmx.threads << "\n";
    out << "REPLAY_UPLOAD_MAX_MB=" << config.uploadMaxMb << "\n";
    out << "REPLAY_PROTECT_MAX_PCT=" << config.protectMaxPct << "\n";
    out << "REPLAY_FLOW_MODULE=" << flowModuleName(config.flowModule) << "\n";
    out << "REPLAY_INTERP_PRESET=" << presetName(config.preset) << "\n";
    out << "REPLAY_INTERP_METHOD=" << (config.bidirectional ? "bidir" : "legacy") << "\n";
    out << "REPLAY_RENDER_ENGINES=" << (config.offerNvof ? "all" : "rife") << "\n";
    out << "REPLAY_JOBS_ON_AIR=" << jobsOnAirName(config.jobsOnAir) << "\n";
    out << "REPLAY_RENDER_MAX_FPS=" << config.renderMaxFps << "\n";
    // REPLAY_WORKER_TOKEN and the tokens in REPLAY_WORKERS are secrets: never exported.
    if (!config.workers.empty())
    {
        std::string list;
        for (auto const& endpoint : config.workers)
        {
            list += (list.empty() ? "" : ",") + endpoint.name + "=" + endpoint.url;
        }
        out << "REPLAY_WORKERS=" << list << "\n";
    }
    out << "REPLAY_LOCAL_JOBS=" << localJobsName(config.localJobs) << "\n";
    out << "REPLAY_WORKER_MAX_MBPS=" << config.workerMaxMbps << "\n";
    out << "REPLAY_PREVIEW_ENCODER=" << config.previewEncoder << "\n";
    if (!config.rifeModel.empty())
    {
        out << "REPLAY_RIFE_MODEL=" << config.rifeModel << "\n";
    }
    out << "REPLAY_RIFE_PROVIDER=" << config.rifeProvider << "\n";
    out << "REPLAY_GPU=" << config.gpuUse << "\n";
    out << "REPLAY_GPU_FLOWS=" << (config.gpuFlows ? "auto" : "off") << "\n";
    out << "REPLAY_SLOWMO_AUDIO=" << audioModeName(config.slowmoAudio) << "\n";
    out << "MXL_DOMAIN_SCAN_PATH=" << config.scanPath << "\n";
    out << "MXL_OUTPUT_DOMAIN_DIR=" << config.outputDomainDir << "\n";
    out << "MXL_OUTPUT_DOMAIN_ID=" << config.outputDomainId << "\n";
    out << "REPLAY_STATE_DIR=" << config.stateDir << "\n";
    out << "NMOS_REGISTRY_ADDRESS=" << config.nmosRegistryAddress << "\n";
    out << "NMOS_REGISTRY_PORT=" << config.nmosRegistryPort << "\n";
    out << "NMOS_QUERY_ADDRESS=" << config.nmosQueryAddress << "\n";
    out << "NMOS_QUERY_PORT=" << config.nmosQueryPort << "\n";
    out << "NMOS_DNS_SD=" << (config.nmosDnsSd ? "true" : "false") << "\n";
    out << "NMOS_PORT=" << config.nmosPort << "\n";
    out << "NMOS_SEED=" << config.nmosSeed << "\n";
    out << "NMOS_HOST_ADDRESS=" << config.nmosHostAddress << "\n";
    if (config.nmosLabelExplicit)
    {
        out << "NMOS_LABEL=" << config.nmosLabel << "\n";
    }
    out << "MXL_HISTORY_DURATION=" << config.historyDurationNs << "\n";
    out << "MXL_CLEANUP_ON_EXIT=" << (config.cleanupOnExit ? "true" : "false") << "\n";
    out << "SHUTDOWN_TIMEOUT_S=" << config.shutdownTimeoutS << "\n";
    out << "WEB_PORT=" << config.webPort << "\n";
    for (auto const& camera : config.cameras)
    {
        out << "CAM" << camera.index << "_LABEL=" << camera.label << "\n";
        out << "CAM" << camera.index << "_COLOUR=" << camera.colour << "\n";
        out << "CAM" << camera.index << "_PHASES=" << camera.phases << "\n";
    }
    for (auto const& channel : config.channelList)
    {
        out << "CH" << channel.index << "_LABEL=" << channel.label << "\n";
        out << "CH" << channel.index << "_MOTION=" << motionName(channel.motion) << "\n";
        out << "CH" << channel.index << "_AUDIO=" << audioModeName(channel.audio) << "\n";
    }
    auto const& operators = config.operators.list();
    out << "REPLAY_OPERATORS=" << operators.size() << "\n";
    for (auto const& op : operators)
    {
        out << "OP" << op.index << "_LABEL=" << op.label << "\n";
        // One operator owning every channel (the default) is exported without the key, so it keeps following
        // REPLAY_CHANNELS; any other ownership is written out.
        bool const everyChannel = static_cast<int>(op.channels.size()) == config.channels &&
                                  std::is_sorted(op.channels.begin(), op.channels.end()) && op.channels.front() == 1 && op.channels.back() == config.channels;
        if (operators.size() > 1 || !everyChannel)
        {
            out << "OP" << op.index << "_CHANNELS=" << Operators::channelList(op.channels) << "\n";
        }
        out << "OP" << op.index << "_MULTIVIEW=" << (op.multiview ? "true" : "false") << "\n";
    }
    return out.str();
}
} // namespace replay
