#include "worker/worker.hpp"

#include "app/jobpolicy.hpp"
#include "config/config.hpp"
#include "media/picture.hpp"
#include "media/v210.hpp"
#include "media/vmx.hpp"
#include "util/logging.hpp"
#include "util/sha1.hpp"
#include "util/sha256.hpp"
#include "version.hpp"
#include "worker/exportjob.hpp"

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

namespace replay::worker
{
namespace fs = std::filesystem;

namespace
{
bool terminal(std::string const& state)
{
    return state == "done" || state == "failed" || state == "cancelled";
}

HttpResponse jsonResponse(int status, std::string body)
{
    HttpResponse response;
    response.status = status;
    response.contentType = "application/json";
    response.body = std::move(body);
    response.cacheControl = "no-store";
    return response;
}

HttpResponse errorJson(int status, std::string const& message)
{
    return jsonResponse(status, "{\"error\":" + jsonQuote(message) + "}");
}

std::string hex(std::uint8_t const* data, std::size_t size)
{
    static char const digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 2);
    for (std::size_t i = 0; i < size; ++i)
    {
        out += digits[data[i] >> 4];
        out += digits[data[i] & 15];
    }
    return out;
}

bool readFile(std::string const& path, std::vector<std::uint8_t>& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return false;
    }
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !out.empty();
}

// As readFile, but an empty file is fine (an export frame's audio record without samples: silence).
bool readFileMaybeEmpty(std::string const& path, std::vector<std::uint8_t>& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return false;
    }
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

// Written to path + ".tmp", then renamed: a reader never sees half a picture.
bool writeFile(std::string const& path, std::uint8_t const* data, std::size_t size)
{
    auto const tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<char const*>(data), static_cast<std::streamsize>(size));
        if (!out)
        {
            std::error_code ec;
            fs::remove(tmp, ec);
            return false;
        }
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

// The query parameter `name`, or nullopt.
std::optional<std::string> queryValue(std::string const& query, std::string const& name)
{
    std::size_t start = 0;
    while (start <= query.size())
    {
        auto const amp = query.find('&', start);
        auto const part = query.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
        auto const eq = part.find('=');
        if (part.substr(0, eq) == name)
        {
            return eq == std::string::npos ? std::string{} : part.substr(eq + 1);
        }
        if (amp == std::string::npos)
        {
            break;
        }
        start = amp + 1;
    }
    return std::nullopt;
}

std::uint64_t unixNs(std::chrono::steady_clock::time_point when)
{
    auto const left = when - std::chrono::steady_clock::now();
    auto const at = std::chrono::system_clock::now() + std::chrono::duration_cast<std::chrono::system_clock::duration>(left);
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count());
}

// The first GPU's model from the NVIDIA driver's procfs (no CUDA in this process); empty without one.
std::string gpuModel()
{
    std::error_code ec;
    for (auto const& entry : fs::directory_iterator("/proc/driver/nvidia/gpus", ec))
    {
        std::ifstream in(entry.path() / "information");
        std::string line;
        while (std::getline(in, line))
        {
            if (line.rfind("Model:", 0) == 0)
            {
                auto value = line.substr(6);
                value.erase(0, value.find_first_not_of(" \t"));
                return value;
            }
        }
    }
    return {};
}

int envInt(std::function<char const*(char const*)> const& getenv, char const* name, int fallback, int min, int max)
{
    char const* value = getenv(name);
    if (value == nullptr || *value == '\0')
    {
        return fallback;
    }
    std::string const text(value);
    bool const digits = !text.empty() && text.size() <= 9 && std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
    if (!digits)
    {
        throw StartupError(78, std::string(name) + " must be a whole number");
    }
    int const parsed = std::stoi(text);
    if (parsed < min || parsed > max)
    {
        throw StartupError(78, std::string(name) + " must be " + std::to_string(min) + "–" + std::to_string(max));
    }
    return parsed;
}

double envDouble(std::function<char const*(char const*)> const& getenv, char const* name, double fallback, double min, double max)
{
    char const* value = getenv(name);
    if (value == nullptr || *value == '\0')
    {
        return fallback;
    }
    std::string const text(value);
    char* end = nullptr;
    errno = 0;
    double const parsed = std::strtod(text.c_str(), &end);
    if (errno != 0 || end == text.c_str() || *end != '\0' || !(parsed >= min && parsed <= max))
    {
        std::ostringstream range;
        range << name << " must be a number " << min << "–" << max;
        throw StartupError(78, range.str());
    }
    return parsed;
}
} // namespace

// --------------------------------------------------------------------------------------------------- config

bool parseWorkerTokens(std::string const& input, std::map<std::string, std::string>& out, std::string& error, bool allowEmpty)
{
    out.clear();
    std::string text = input;
    std::replace(text.begin(), text.end(), '\n', ',');
    std::replace(text.begin(), text.end(), '\r', ',');
    std::set<std::string> names;
    std::size_t start = 0;
    while (start <= text.size())
    {
        auto const comma = text.find(',', start);
        auto entry = text.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        while (!entry.empty() && (entry.front() == ' ' || entry.front() == '\t'))
        {
            entry.erase(entry.begin());
        }
        while (!entry.empty() && (entry.back() == ' ' || entry.back() == '\t'))
        {
            entry.pop_back();
        }
        if (!entry.empty())
        {
            auto const colon = entry.find(':');
            if (colon == std::string::npos || colon == 0 || colon + 1 >= entry.size())
            {
                error = "WORKER_TOKENS entries are name:token";
                return false;
            }
            auto const name = entry.substr(0, colon);
            auto const token = entry.substr(colon + 1);
            bool const nameOk = std::all_of(name.begin(), name.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
            });
            if (!nameOk)
            {
                error = "WORKER_TOKENS: a client name may hold A–Z a–z 0–9 . _ - only";
                return false;
            }
            if (!names.insert(name).second || out.count(token) != 0)
            {
                // The message names the client, never the token.
                error = "WORKER_TOKENS: client " + name + " repeats a name or a token";
                return false;
            }
            out[token] = name;
        }
        if (comma == std::string::npos)
        {
            break;
        }
        start = comma + 1;
    }
    if (out.empty() && !allowEmpty)
    {
        error = "WORKER_TOKENS is required (name:token,…)";
        return false;
    }
    return true;
}

std::optional<std::pair<std::uint64_t, std::uint64_t>> parseByteRange(std::string const& header, std::uint64_t size, bool& unsatisfiable)
{
    unsatisfiable = false;
    std::string text = header;
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
    {
        text.erase(text.begin());
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
    {
        text.pop_back();
    }
    if (text.rfind("bytes=", 0) != 0 || text.find(',') != std::string::npos)
    {
        return std::nullopt;
    }
    auto const spec = text.substr(6);
    auto const dash = spec.find('-');
    if (dash == std::string::npos)
    {
        return std::nullopt;
    }
    auto number = [](std::string const& digits, std::uint64_t& out) {
        if (digits.empty() || digits.size() > 19 || !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }))
        {
            return false;
        }
        out = std::stoull(digits);
        return true;
    };
    auto const firstText = spec.substr(0, dash);
    auto const lastText = spec.substr(dash + 1);
    std::uint64_t first = 0;
    std::uint64_t last = 0;
    if (firstText.empty())
    {
        // The last n bytes.
        if (!number(lastText, last))
        {
            return std::nullopt;
        }
        if (last == 0 || size == 0)
        {
            unsatisfiable = true;
            return std::nullopt;
        }
        auto const length = std::min(last, size);
        return std::make_pair(size - length, length);
    }
    if (!number(firstText, first) || (!lastText.empty() && (!number(lastText, last) || last < first)))
    {
        return std::nullopt;
    }
    if (first >= size)
    {
        unsatisfiable = true;
        return std::nullopt;
    }
    auto const end = lastText.empty() ? size - 1 : std::min(last, size - 1);
    return std::make_pair(first, end - first + 1);
}

WorkerConfig workerConfigFromEnv(std::function<char const*(char const*)> const& getenv)
{
    WorkerConfig config;
    auto text = [&](char const* name) {
        char const* value = getenv(name);
        return value == nullptr ? std::string{} : std::string(value);
    };
    config.port = envInt(getenv, "WORKER_PORT", 8160, 1, 65535);
    std::string error;
    config.tokensFile = text("WORKER_TOKENS_FILE");
    if (!parseWorkerTokens(text("WORKER_TOKENS"), config.tokens, error, !config.tokensFile.empty()))
    {
        throw StartupError(78, error);
    }
    if (auto const scratch = text("WORKER_SCRATCH_DIR"); !scratch.empty())
    {
        config.scratchDir = scratch;
    }
    while (config.scratchDir.size() > 1 && config.scratchDir.back() == '/')
    {
        config.scratchDir.pop_back();
    }
    // It is wiped at start: never the root or a relative path.
    if (config.scratchDir.empty() || config.scratchDir.front() != '/' || config.scratchDir == "/")
    {
        throw StartupError(78, "WORKER_SCRATCH_DIR must be an absolute directory other than /");
    }
    config.maxRenders = envInt(getenv, "WORKER_MAX_RENDERS", 1, 1, 16);
    config.maxExports = envInt(getenv, "WORKER_MAX_EXPORTS", 1, 0, 16);
    config.leaseMs = static_cast<std::int64_t>(envInt(getenv, "WORKER_LEASE_S", 60, 5, 86400)) * 1000;
    config.keepFilesMs = static_cast<std::int64_t>(envInt(getenv, "WORKER_KEEP_FILES_H", 24, 1, 720)) * 3600 * 1000;
    if (auto const model = text("REPLAY_RIFE_MODEL"); !model.empty())
    {
        config.rifeModel = model;
    }
    if (auto const provider = text("REPLAY_RIFE_PROVIDER"); !provider.empty())
    {
        config.rifeProvider = provider;
        std::transform(config.rifeProvider.begin(), config.rifeProvider.end(), config.rifeProvider.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (config.rifeProvider != "auto" && config.rifeProvider != "tensorrt" && config.rifeProvider != "cuda")
        {
            throw StartupError(78, "REPLAY_RIFE_PROVIDER must be auto, tensorrt or cuda");
        }
    }
    config.fakeEngine = text("WORKER_FAKE_ENGINE");
    if (!config.fakeEngine.empty() && config.fakeEngine != "blend")
    {
        throw StartupError(78, "WORKER_FAKE_ENGINE must be empty or blend");
    }
    config.fakeDelayMs = envInt(getenv, "WORKER_FAKE_DELAY_MS", 0, 0, 60000);
    config.renderMaxFps = envDouble(getenv, "WORKER_RENDER_MAX_FPS", 0, 0, 1000);
    return config;
}

// ------------------------------------------------------------------------------------------------------- jobs

struct Worker::Job
{
    std::string key;
    std::string client;
    std::uint64_t serial = 0;
    JobRequest request;
    std::string dir;
    // The items rendered (index >= start_index), and the sources they need in order of need.
    std::vector<RenderItem> pending;
    std::vector<std::string> needed;
    std::set<std::string> neededSet;
    std::map<std::string, std::string> sources; // source key → file
    std::string state = "waiting";
    std::string phase = "sources";
    std::string error;
    // pending[0..ready) are rendered (the helper finishes them in order); for an export, the frames encoded.
    std::size_t ready = 0;
    // An export: what encodes the video, and the finished file (its size and SHA-256, kept until keepUntil).
    std::string encoder;
    std::string filePath;
    std::int64_t fileBytes = 0;
    std::string fileSha256;
    Clock::time_point keepUntil;
    Clock::time_point leaseUntil;
    // The kept helper rendering it (guarded by the worker's mutex), and the flag a cancel sets before it tells the
    // helper (so a cancel in the moment the render is handed over is not lost).
    RifeWorker* helper = nullptr;
    std::atomic<bool> cancelRequested{false};
    bool running = false;
    bool removed = false;
    // Requests working on the job right now (an open results stream, a source upload being stored): its lease does
    // not run out meanwhile, and starts again when the last one ends.
    int users = 0;

    [[nodiscard]] std::string sourcePath(std::string const& sourceKey) const
    {
        auto const digest = sha1(sourceKey);
        return dir + "/s-" + hex(digest.data(), digest.size()) + ".pic";
    }
    [[nodiscard]] std::string resultPath(std::int64_t index) const { return dir + "/o" + std::to_string(index) + ".pic"; }
    [[nodiscard]] bool isExport() const { return request.kind == JobKind::Export; }
    // An export whose file is ready: it outlives its lease until keepUntil.
    [[nodiscard]] bool keepsFile() const { return isExport() && state == "done" && !filePath.empty(); }
};

Worker::Worker(WorkerConfig config)
    : config_(std::move(config))
    , tokens_(config_.tokens)
{
    if (config_.rifeCache.empty())
    {
        config_.rifeCache = config_.scratchDir + "/rife-cache";
    }
    std::error_code ec;
    if (config_.fakeEngine == "blend" || (fs::exists(config_.rifeHelper, ec) && fs::exists(config_.rifeModel, ec)))
    {
        engines_.emplace_back("rife");
    }
    gpuName_ = gpuModel();
    if (config_.maxExports > 0)
    {
        formats_ = availableExportFormats();
    }
}

Worker::~Worker()
{
    stop();
}

void Worker::start()
{
    std::error_code ec;
    fs::create_directories(config_.scratchDir, ec);
    if (ec)
    {
        throw StartupError(75, "cannot create WORKER_SCRATCH_DIR " + config_.scratchDir + ": " + ec.message());
    }
    // Jobs do not survive a restart (the replay submits again): whatever is there is left over, except the helper's
    // TensorRT cache (building an engine takes minutes).
    for (auto const& entry : fs::directory_iterator(config_.scratchDir, ec))
    {
        if (entry.path() == fs::path(config_.rifeCache))
        {
            continue;
        }
        std::error_code ignored;
        fs::remove_all(entry.path(), ignored);
    }
    fs::create_directories(config_.scratchDir + "/jobs", ec);
    fs::create_directories(config_.scratchDir + "/uploads", ec);
    if (ec)
    {
        throw StartupError(75, "cannot write WORKER_SCRATCH_DIR " + config_.scratchDir + ": " + ec.message());
    }
    {
        std::lock_guard lock{mutex_};
        stopping_ = false;
        started_ = true;
    }
    helpers_.clear();
    if (config_.fakeEngine.empty())
    {
        // Started with the first job of their slot: the picture size (for --warm) comes with the jobs, and a worker
        // that only exports never loads the model.
        std::vector<std::string> const argv{config_.rifeHelper, "--serve", "--model", config_.rifeModel, "--provider", config_.rifeProvider, "--cache",
            config_.rifeCache};
        for (int i = 0; i < config_.maxRenders; ++i)
        {
            helpers_.push_back(std::make_unique<RifeWorker>(argv));
        }
    }
    for (int i = 0; i < config_.maxRenders; ++i)
    {
        runners_.emplace_back([this, i] { runnerLoop(JobKind::Render, static_cast<std::size_t>(i)); });
    }
    for (int i = 0; i < config_.maxExports; ++i)
    {
        runners_.emplace_back([this] { runnerLoop(JobKind::Export, 0); });
    }
    (void)reloadTokens(true);
    leaseThread_ = std::thread([this] { leaseLoop(); });
    std::string clientList;
    for (auto const& name : clients())
    {
        clientList += (clientList.empty() ? "" : ",") + name;
    }
    std::string formatList;
    for (auto const& format : formats_)
    {
        formatList += (formatList.empty() ? "" : ",") + format;
    }
    logInfo("worker_started", {{"version", REPLAY_VERSION},
                                  {"protocol", kProtocolVersion},
                                  {"engines", engines_.empty() ? std::string("none") : engines_.front()},
                                  {"formats", formatList.empty() ? std::string("none") : formatList},
                                  {"max_exports", std::to_string(config_.maxExports)},
                                  {"keep_files_h", std::to_string(config_.keepFilesMs / 3600000)},
                                  {"fake_engine", config_.fakeEngine},
                                  {"clients", clientList},
                                  {"scratch", config_.scratchDir},
                                  {"max_renders", std::to_string(config_.maxRenders)},
                                  {"lease_s", std::to_string(config_.leaseMs / 1000)}});
}

void Worker::listen()
{
    server_.start(config_.port, [this](HttpRequest const& request) { return handle(request); }, bodyFiles());
    logInfo("worker_listening", {{"port", std::to_string(server_.port())}});
}

int Worker::port() const
{
    return server_.port();
}

void Worker::stop()
{
    {
        std::lock_guard lock{mutex_};
        if (!started_)
        {
            return;
        }
        started_ = false;
        stopping_ = true;
        for (auto& [key, job] : jobs_)
        {
            cancelLocked(*job, "the worker stopped");
        }
    }
    cv_.notify_all();
    // Streams end on stopping_; the server joins them.
    server_.stop();
    // A helper still loading its model (or building a TensorRT engine) takes no cancel: it ends, and its render fails.
    for (auto& helper : helpers_)
    {
        helper->stop();
    }
    for (auto& runner : runners_)
    {
        if (runner.joinable())
        {
            runner.join();
        }
    }
    runners_.clear();
    helpers_.clear();
    if (leaseThread_.joinable())
    {
        leaseThread_.join();
    }
}

HttpBodyFiles Worker::bodyFiles()
{
    HttpBodyFiles files;
    files.directory = config_.scratchDir + "/uploads";
    files.match = [](std::string const& method, std::string const& path) {
        return method == "POST" && path.rfind("/v1/jobs/", 0) == 0 && path.size() > 8 && path.ends_with("/sources");
    };
    // Refused before the body arrives: no token, or no such job.
    files.admit = [this](HttpRequest const& request, std::uint64_t) -> std::optional<HttpResponse> {
        auto const client = clientOf(request);
        if (client.empty())
        {
            return errorJson(401, "unauthorized");
        }
        auto const key = request.path.substr(9, request.path.size() - 9 - 8);
        if (!validJobKey(key) || !findJob(client, key))
        {
            return errorJson(404, "no such job");
        }
        return std::nullopt;
    };
    files.stallSeconds = 30;
    // Every other body is JSON (a job spec): capped, and refused without a valid token before it is read.
    files.maxMemoryBody = kMaxJsonBody;
    files.screen = [this](HttpRequest const& request) -> std::optional<HttpResponse> {
        if (request.path.rfind("/v1/", 0) == 0 && clientOf(request).empty())
        {
            auto response = errorJson(401, "unauthorized");
            response.headers.emplace_back("WWW-Authenticate", "Bearer");
            return response;
        }
        return std::nullopt;
    };
    return files;
}

std::string Worker::clientOf(HttpRequest const& request) const
{
    auto const header = request.headers.find("authorization");
    if (header == request.headers.end())
    {
        return {};
    }
    auto const& value = header->second;
    if (value.size() <= 7 || (value.compare(0, 7, "Bearer ") != 0 && value.compare(0, 7, "bearer ") != 0))
    {
        return {};
    }
    auto token = value.substr(7);
    while (!token.empty() && (token.back() == ' ' || token.back() == '\t'))
    {
        token.pop_back();
    }
    // Every token compared in full: the time does not tell which one nearly matched.
    std::string client;
    std::lock_guard tokensLock{tokensMutex_};
    for (auto const& [known, name] : tokens_)
    {
        unsigned diff = known.size() == token.size() ? 0u : 1u;
        for (std::size_t i = 0; i < known.size(); ++i)
        {
            diff |= static_cast<unsigned char>(known[i]) ^ static_cast<unsigned char>(i < token.size() ? token[i] : 0);
        }
        if (diff == 0)
        {
            client = name;
        }
    }
    return client;
}

bool Worker::reloadTokens(bool force)
{
    std::string stamp;
    std::string text;
    if (!config_.tokensFile.empty())
    {
        struct stat st{};
        if (::stat(config_.tokensFile.c_str(), &st) != 0)
        {
            stamp = "-";
        }
        else
        {
            stamp = std::to_string(st.st_size) + "/" + std::to_string(st.st_mtim.tv_sec) + "." + std::to_string(st.st_mtim.tv_nsec) + "/" +
                    std::to_string(st.st_ino);
            std::ifstream in(config_.tokensFile, std::ios::binary);
            std::ostringstream all;
            all << in.rdbuf();
            text = all.str();
        }
    }
    {
        std::lock_guard lock{tokensMutex_};
        if (!force && stamp == tokensFileStamp_)
        {
            return false;
        }
        tokensFileStamp_ = stamp;
    }
    std::map<std::string, std::string> fromFile;
    std::string error;
    if (!parseWorkerTokens(text, fromFile, error, true))
    {
        // The message names a client at most, never a token; the tokens in use stay.
        logWarn("worker_tokens_file_invalid", {{"file", config_.tokensFile}, {"error", error}});
        metrics_.inc("worker_tokens_file_errors_total");
        return false;
    }
    // WORKER_TOKENS first; a token the file repeats keeps its WORKER_TOKENS name.
    auto merged = config_.tokens;
    for (auto const& [token, name] : fromFile)
    {
        merged.emplace(token, name);
    }
    bool changed = false;
    {
        std::lock_guard lock{tokensMutex_};
        changed = merged != tokens_;
        tokens_ = std::move(merged);
    }
    if (changed && !force)
    {
        std::string list;
        for (auto const& name : clients())
        {
            list += (list.empty() ? "" : ",") + name;
        }
        logInfo("worker_tokens", {{"clients", list}});
        metrics_.inc("worker_tokens_reloads_total");
    }
    return changed;
}

std::vector<std::string> Worker::clients() const
{
    std::vector<std::string> names;
    {
        std::lock_guard lock{tokensMutex_};
        for (auto const& [token, name] : tokens_)
        {
            names.push_back(name);
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::shared_ptr<Worker::Job> Worker::findJob(std::string const& client, std::string const& key)
{
    std::lock_guard lock{mutex_};
    auto const it = jobs_.find(key);
    if (it == jobs_.end() || it->second->client != client)
    {
        return nullptr;
    }
    renew(*it->second);
    return it->second;
}

void Worker::renew(Job& job)
{
    job.leaseUntil = Clock::now() + std::chrono::milliseconds(config_.leaseMs);
}

Worker::JobUse::JobUse(Worker& worker, std::shared_ptr<Job> job)
    : worker_(worker)
    , job_(std::move(job))
{
    std::lock_guard lock{worker_.mutex_};
    ++job_->users;
    worker_.renew(*job_);
}

Worker::JobUse::~JobUse()
{
    std::lock_guard lock{worker_.mutex_};
    --job_->users;
    worker_.renew(*job_);
}

WorkerStatus Worker::status() const
{
    WorkerStatus status;
    status.version = REPLAY_VERSION;
    status.gpuName = gpuName_;
    status.gpuMemoryMb = gpuMemoryMb_;
    status.engines = engines_;
    status.formats = formats_;
    status.codecs = {"jpeg"};
    if (vmxAvailable())
    {
        status.codecs.emplace_back("vmx");
    }
    status.renderSlots = config_.maxRenders;
    status.exportSlots = config_.maxExports;
    status.fakeEngine = config_.fakeEngine;
    std::lock_guard lock{mutex_};
    for (auto const& [key, job] : jobs_)
    {
        if (job->state == "waiting" || job->state == "queued")
        {
            ++(job->isExport() ? status.queuedExports : status.queuedRenders);
        }
    }
    status.runningRenders = runningRenders_;
    status.runningExports = runningExports_;
    // Accepting some job: a render engine or an export format.
    status.accepting = !stopping_ && (!engines_.empty() || !formats_.empty());
    return status;
}

JobStatus Worker::statusOf(Job const& job) const
{
    JobStatus status;
    status.key = job.key;
    status.kind = job.request.kind;
    status.state = job.state;
    status.phase = job.phase;
    status.error = job.error;
    status.sourcesTotal = static_cast<std::int64_t>(job.needed.size());
    status.haveSources = static_cast<std::int64_t>(job.sources.size());
    status.leaseExpiresNs = unixNs(job.leaseUntil);
    if (job.isExport())
    {
        // Frames encoded of the frames; an export has no results stream.
        auto const total = job.request.exports.frames.size();
        status.resultsTotal = static_cast<std::int64_t>(total);
        status.resultsReady = static_cast<std::int64_t>(job.ready);
        status.progress = total == 0 ? 0.0 : static_cast<double>(job.ready) / static_cast<double>(total);
        status.startIndex = 0;
        status.nextIndex = -1;
        status.encoder = job.encoder;
        if (job.keepsFile())
        {
            status.fileBytes = job.fileBytes;
            status.fileSha256 = job.fileSha256;
            status.fileExpiresNs = unixNs(job.keepUntil);
        }
        return status;
    }
    status.resultsTotal = static_cast<std::int64_t>(job.pending.size());
    status.resultsReady = static_cast<std::int64_t>(job.ready);
    status.progress = job.pending.empty() ? (job.state == "done" ? 1.0 : 0.0) : static_cast<double>(job.ready) / static_cast<double>(job.pending.size());
    status.startIndex = job.request.render.startIndex;
    status.nextIndex = job.ready < job.pending.size() ? job.pending[job.ready].index : -1;
    return status;
}

HttpResponse Worker::handle(HttpRequest const& request)
{
    auto const& path = request.path;
    if (path == "/livez")
    {
        HttpResponse response;
        response.body = "ok\n";
        return response;
    }
    if (path == "/metrics")
    {
        auto const now = status();
        metrics_.set("worker_queue", {{"kind", "render"}}, now.queuedRenders);
        metrics_.set("worker_running", {{"kind", "render"}}, now.runningRenders);
        metrics_.set("worker_slots", {{"kind", "render"}}, now.renderSlots);
        metrics_.set("worker_queue", {{"kind", "export"}}, now.queuedExports);
        metrics_.set("worker_running", {{"kind", "export"}}, now.runningExports);
        metrics_.set("worker_slots", {{"kind", "export"}}, now.exportSlots);
        metrics_.set("worker_accepting", {}, now.accepting ? 1 : 0);
        HttpResponse response;
        response.contentType = "text/plain; version=0.0.4";
        response.body = metrics_.render();
        return response;
    }
    if (path.rfind("/v1/", 0) != 0)
    {
        return errorJson(404, "not found");
    }
    auto const client = clientOf(request);
    if (client.empty())
    {
        metrics_.inc("worker_unauthorized_total");
        logWarn("worker_unauthorized", {{"method", request.method}, {"path", path}});
        auto response = errorJson(401, "unauthorized");
        response.headers.emplace_back("WWW-Authenticate", "Bearer");
        return response;
    }
    if (path == "/v1/status")
    {
        if (request.method != "GET")
        {
            return errorJson(405, "GET only");
        }
        return jsonResponse(200, status().toJson());
    }
    if (path.rfind("/v1/jobs/", 0) != 0)
    {
        return errorJson(404, "not found");
    }
    auto rest = path.substr(9);
    std::string sub;
    if (auto const slash = rest.find('/'); slash != std::string::npos)
    {
        sub = rest.substr(slash + 1);
        rest = rest.substr(0, slash);
    }
    auto const& key = rest;
    if (!validJobKey(key))
    {
        return errorJson(400, "invalid job key");
    }
    if (sub.empty() && request.method == "PUT")
    {
        return putJob(client, key, request);
    }
    auto job = findJob(client, key);
    if (!job)
    {
        return errorJson(404, "no such job");
    }
    if (sub.empty())
    {
        if (request.method == "GET")
        {
            std::lock_guard lock{mutex_};
            return jsonResponse(200, statusOf(*job).toJson());
        }
        if (request.method == "DELETE")
        {
            return deleteJob(job);
        }
        return errorJson(405, "GET, PUT or DELETE");
    }
    if (sub == "missing" && request.method == "GET")
    {
        std::lock_guard lock{mutex_};
        std::string out = "{\"missing\":[";
        bool first = true;
        for (auto const& source : job->needed)
        {
            if (job->sources.count(source) == 0)
            {
                out += (first ? "" : ",") + jsonQuote(source);
                first = false;
            }
        }
        return jsonResponse(200, out + "]}");
    }
    if (sub == "sources" && request.method == "POST")
    {
        return postSources(job, request);
    }
    if (sub == "results" && request.method == "GET")
    {
        if (job->isExport())
        {
            return errorJson(400, "an export has no results stream; GET /v1/jobs/" + key + "/file when it is done");
        }
        return results(job, request.query);
    }
    if (sub == "file")
    {
        if (request.method == "DELETE")
        {
            return deleteJob(job);
        }
        if (request.method == "GET")
        {
            return file(job, request);
        }
        return errorJson(405, "GET or DELETE");
    }
    return errorJson(404, "not found");
}

HttpResponse Worker::putJob(std::string const& client, std::string const& key, HttpRequest const& request)
{
    JobRequest spec;
    std::string error;
    if (!JobRequest::fromJson(request.body, spec, error))
    {
        return errorJson(400, error);
    }
    {
        std::lock_guard lock{mutex_};
        if (auto const it = jobs_.find(key); it != jobs_.end())
        {
            auto& existing = *it->second;
            if (existing.client != client || !(existing.request == spec))
            {
                logWarn("job_conflict", {{"client", client}, {"job", key}});
                return errorJson(409, "job " + key + " exists with another spec");
            }
            renew(existing);
            return jsonResponse(200, statusOf(existing).toJson());
        }
        if (stopping_)
        {
            return errorJson(503, "the worker is stopping");
        }
    }
    bool const isExport = spec.kind == JobKind::Export;
    auto const& render = spec.render;
    auto const& exports = spec.exports;
    if (isExport)
    {
        if (std::find(formats_.begin(), formats_.end(), exports.format) == formats_.end())
        {
            return errorJson(400, "format " + exports.format + " is not available on this worker" + (config_.maxExports == 0 ? " (WORKER_MAX_EXPORTS=0)" : ""));
        }
        if (exports.codec == "vmx" && !vmxAvailable())
        {
            return errorJson(400, "codec vmx is not available on this worker");
        }
    }
    else
    {
        if (std::find(engines_.begin(), engines_.end(), render.engine) == engines_.end())
        {
            return errorJson(400, "engine " + render.engine + " is not available on this worker");
        }
    }
    if (!isExport && render.codec != "jpeg")
    {
        // The RIFE helper (and the fake engine standing in for it) writes JPEG only.
        return errorJson(400, "codec " + render.codec + " is not supported for renders (the results are JPEG)");
    }
    auto job = std::make_shared<Job>();
    job->key = key;
    job->client = client;
    job->request = spec;
    {
        std::lock_guard lock{mutex_};
        job->serial = ++serial_;
    }
    // The key and this job's serial: a job removed earlier with the same key (its scratch deleted later, on the lease
    // thread or by its runner) never shares this directory.
    job->dir = config_.scratchDir + "/jobs/" + key + "~" + std::to_string(job->serial);
    if (isExport)
    {
        job->needed = exports.neededSources();
    }
    else
    {
        job->pending = render.pendingItems();
        job->needed = render.neededSources();
    }
    job->neededSet = std::set<std::string>(job->needed.begin(), job->needed.end());
    std::error_code ec;
    fs::remove_all(job->dir, ec);
    fs::create_directories(job->dir, ec);
    if (ec)
    {
        return errorJson(507, "cannot create the job's scratch directory: " + ec.message());
    }
    std::lock_guard lock{mutex_};
    if (auto const it = jobs_.find(key); it != jobs_.end())
    {
        // Created meanwhile by a request on another thread (the same key twice at once). This one's directory goes.
        trash_.push_back(job->dir);
        return it->second->request == spec && it->second->client == client ? jsonResponse(200, statusOf(*it->second).toJson())
                                                                              : errorJson(409, "job " + key + " exists with another spec");
    }
    renew(*job);
    if (job->needed.empty())
    {
        job->state = "queued";
        job->phase = "queued";
    }
    jobs_[key] = job;
    metrics_.inc("worker_jobs_submitted_total", {{"kind", jobKindName(spec.kind)}});
    if (isExport)
    {
        logInfo("job_submitted", {{"client", client},
                                     {"job", key},
                                     {"kind", "export"},
                                     {"format", exports.format},
                                     {"frames", std::to_string(exports.frames.size())},
                                     {"audio", exports.audio ? "true" : "false"},
                                     {"sources", std::to_string(job->needed.size())}});
    }
    else
    {
        logInfo("job_submitted", {{"client", client},
                                     {"job", key},
                                     {"kind", "render"},
                                     {"engine", render.engine},
                                     {"items", std::to_string(job->pending.size())},
                                     {"start_index", std::to_string(render.startIndex)},
                                     {"sources", std::to_string(job->needed.size())}});
    }
    cv_.notify_all();
    return jsonResponse(201, statusOf(*job).toJson());
}

HttpResponse Worker::postSources(std::shared_ptr<Job> const& job, HttpRequest const& request)
{
    // Storing a large body can take longer than a short lease.
    JobUse const use{*this, job};
    FrameRecordDecoder decoder;
    std::vector<FrameRecord> records;
    std::size_t received = 0;
    std::uint64_t bytes = 0;
    std::string error;
    // Each complete record stored at once, so a broken upload keeps what arrived (`missing` lists the rest).
    auto store = [&]() {
        for (auto& record : records)
        {
            if (record.kind != RecordKind::Source)
            {
                error = "only source records may be uploaded";
                return false;
            }
            if (job->neededSet.count(record.key) == 0)
            {
                error = "\"" + record.key + "\" is not a source this job needs";
                return false;
            }
            // An export's audio record: no picture, float32 samples by whole sample frames (none: silence).
            bool const audioRecord = job->isExport() && exportAudioFrame(record.key).has_value();
            if (audioRecord)
            {
                auto const frameBytes = 4u * static_cast<std::size_t>(std::max(1, job->request.exports.audioChannels));
                if (!record.picture.empty() || record.audio.size() % frameBytes != 0)
                {
                    error = "audio \"" + record.key + "\" must have no picture and whole float32 sample frames of " +
                            std::to_string(job->request.exports.audioChannels) + " channels";
                    return false;
                }
            }
            else if (record.picture.empty())
            {
                error = "source \"" + record.key + "\" has no picture";
                return false;
            }
            else if (job->isExport() && !record.audio.empty())
            {
                error = "source \"" + record.key + "\": an export's audio travels as audio/<n> records, not on pictures";
                return false;
            }
            auto const& content = audioRecord ? record.audio : record.picture;
            {
                std::lock_guard lock{mutex_};
                if (job->removed)
                {
                    error = "the job was cancelled";
                    return false;
                }
                if (job->sources.count(record.key) != 0)
                {
                    continue;
                }
            }
            auto const path = job->sourcePath(record.key);
            if (!writeFile(path, content.data(), content.size()))
            {
                error = "cannot write source \"" + record.key + "\"";
                return false;
            }
            std::lock_guard lock{mutex_};
            job->sources[record.key] = path;
            ++received;
        }
        records.clear();
        return true;
    };
    bool ok = true;
    if (!request.bodyPath.empty())
    {
        std::ifstream in(request.bodyPath, std::ios::binary);
        std::vector<char> chunk(1 << 20);
        while (ok && in)
        {
            in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            auto const got = static_cast<std::size_t>(in.gcount());
            if (got == 0)
            {
                break;
            }
            bytes += got;
            ok = decoder.feed(chunk.data(), got, records) && store();
        }
    }
    else
    {
        bytes = request.body.size();
        ok = decoder.feed(request.body.data(), request.body.size(), records) && store();
    }
    if (ok && !decoder.atBoundary())
    {
        ok = false;
        error = "the body ends inside a record";
    }
    if (!ok && error.empty())
    {
        error = decoder.error();
    }
    metrics_.inc("worker_bytes_total", {{"direction", "in"}}, static_cast<double>(bytes));
    std::lock_guard lock{mutex_};
    renew(*job);
    if (job->state == "waiting" && job->sources.size() == job->needed.size())
    {
        job->state = "queued";
        job->phase = "queued";
        cv_.notify_all();
    }
    if (!ok)
    {
        logWarn("job_sources_refused", {{"client", job->client}, {"job", job->key}, {"error", error}, {"stored", std::to_string(received)}});
        return errorJson(job->removed ? 404 : 400, error);
    }
    return jsonResponse(200, statusOf(*job).toJson());
}

HttpResponse Worker::results(std::shared_ptr<Job> const& job, std::string const& query)
{
    std::int64_t from = 0;
    if (auto const value = queryValue(query, "from"); value)
    {
        Json number;
        auto const parsed = parseJson(*value, number) ? jsonInt(number) : std::nullopt;
        if (!parsed || *parsed < 0)
        {
            return errorJson(400, "from must be 0 or more");
        }
        from = *parsed;
    }
    HttpResponse response;
    response.contentType = kFramesContentType;
    response.cacheControl = "no-store";
    response.stream = [this, job, from](HttpResponse::StreamWriter const& write) {
        // The job's lease does not run out while its stream is open (it may idle for resultsIdleMs, longer than a
        // short WORKER_LEASE_S, while the job is queued behind others).
        JobUse const use{*this, job};
        // The first pending item at or after `from`.
        std::size_t pos = 0;
        {
            std::lock_guard lock{mutex_};
            while (pos < job->pending.size() && job->pending[pos].index < from)
            {
                ++pos;
            }
        }
        auto const idle = std::chrono::milliseconds(config_.resultsIdleMs);
        auto lastPicture = Clock::now();
        std::string chunk;
        while (true)
        {
            std::vector<std::pair<std::int64_t, std::string>> batch;
            std::string end;
            {
                std::unique_lock lock{mutex_};
                cv_.wait_until(lock, lastPicture + idle,
                    [&] { return stopping_ || job->removed || job->ready > pos || terminal(job->state); });
                if (job->removed)
                {
                    // Deleted or its lease expired: its files are going.
                    end = terminal(job->state) ? job->state : std::string("cancelled");
                }
                else if (job->ready > pos)
                {
                    for (auto i = pos; i < job->ready; ++i)
                    {
                        batch.emplace_back(job->pending[i].index, job->resultPath(job->pending[i].index));
                    }
                    renew(*job);
                }
                else if (terminal(job->state))
                {
                    end = job->state;
                }
                else if (stopping_ || Clock::now() >= lastPicture + idle)
                {
                    // No End record: the client asks again.
                    return;
                }
                else
                {
                    continue;
                }
            }
            if (!end.empty())
            {
                chunk.clear();
                appendFrameRecord(chunk, RecordKind::End, end, nullptr, 0);
                write(chunk.data(), chunk.size());
                return;
            }
            for (auto const& [index, path] : batch)
            {
                std::vector<std::uint8_t> picture;
                if (!readFile(path, picture))
                {
                    std::lock_guard lock{mutex_};
                    end = job->removed ? (terminal(job->state) ? job->state : std::string("cancelled")) : std::string("failed");
                    break;
                }
                chunk.clear();
                appendFrameRecord(chunk, RecordKind::Result, std::to_string(index), picture.data(), picture.size());
                if (!write(chunk.data(), chunk.size()))
                {
                    return;
                }
                metrics_.inc("worker_bytes_total", {{"direction", "out"}}, static_cast<double>(chunk.size()));
                ++pos;
                lastPicture = Clock::now();
            }
            if (!end.empty())
            {
                chunk.clear();
                appendFrameRecord(chunk, RecordKind::End, end, nullptr, 0);
                write(chunk.data(), chunk.size());
                return;
            }
        }
    };
    return response;
}

HttpResponse Worker::deleteJob(std::shared_ptr<Job> const& job)
{
    std::lock_guard lock{mutex_};
    cancelLocked(*job, "cancelled");
    removeLocked(job);
    logInfo("job_deleted", {{"client", job->client}, {"job", job->key}, {"state", job->state}});
    cv_.notify_all();
    return jsonResponse(200, statusOf(*job).toJson());
}

HttpResponse Worker::file(std::shared_ptr<Job> const& job, HttpRequest const& request)
{
    std::string path;
    std::string digest;
    std::uint64_t size = 0;
    {
        std::lock_guard lock{mutex_};
        if (!job->isExport())
        {
            return errorJson(400, "a render has no file; GET /v1/jobs/" + job->key + "/results");
        }
        if (!job->keepsFile())
        {
            return errorJson(409, "the export is " + job->state + (job->error.empty() ? std::string{} : " (" + job->error + ")") + ", no file");
        }
        path = job->filePath;
        digest = "sha-256=" + job->fileSha256;
        size = static_cast<std::uint64_t>(job->fileBytes);
    }
    HttpResponse response;
    response.contentType = job->request.exports.format == "prores" ? "video/quicktime" : "video/mp4";
    response.cacheControl = "no-store";
    response.filePath = path;
    response.headers.emplace_back("Accept-Ranges", "bytes");
    // The digest of the whole file, on a range answer too (the client checks it after the last range).
    response.headers.emplace_back("Digest", digest);
    std::uint64_t sent = size;
    if (auto const header = request.headers.find("range"); header != request.headers.end())
    {
        bool unsatisfiable = false;
        auto const range = parseByteRange(header->second, size, unsatisfiable);
        if (unsatisfiable)
        {
            auto refused = errorJson(416, "the range is outside the file (" + std::to_string(size) + " bytes)");
            refused.headers.emplace_back("Content-Range", "bytes */" + std::to_string(size));
            return refused;
        }
        if (range)
        {
            response.status = 206;
            response.fileOffset = range->first;
            response.fileLength = range->second;
            response.headers.emplace_back("Content-Range", "bytes " + std::to_string(range->first) + "-" +
                                                               std::to_string(range->first + range->second - 1) + "/" + std::to_string(size));
            sent = range->second;
        }
    }
    metrics_.inc("worker_bytes_total", {{"direction", "out"}}, static_cast<double>(sent));
    logInfo("job_file_sent", {{"client", job->client}, {"job", job->key}, {"bytes", std::to_string(sent)}, {"of", std::to_string(size)}});
    return response;
}

void Worker::cancelLocked(Job& job, std::string const& why)
{
    if (terminal(job.state))
    {
        return;
    }
    job.state = "cancelled";
    job.phase = "done";
    job.error = why;
    job.cancelRequested = true;
    if (job.helper != nullptr)
    {
        job.helper->cancel();
    }
    metrics_.inc("worker_jobs_total", {{"kind", jobKindName(job.request.kind)}, {"result", "cancelled"}});
}

void Worker::removeLocked(std::shared_ptr<Job> const& job)
{
    if (job->removed)
    {
        return;
    }
    job->removed = true;
    if (auto const it = jobs_.find(job->key); it != jobs_.end() && it->second == job)
    {
        jobs_.erase(it);
    }
    // A running job's runner deletes its scratch when the engine has stopped.
    if (!job->running)
    {
        trash_.push_back(job->dir);
    }
}

void Worker::expireLeases()
{
    std::vector<std::shared_ptr<Job>> expired;
    {
        std::lock_guard lock{mutex_};
        auto const now = Clock::now();
        std::vector<std::shared_ptr<Job>> filesDue;
        for (auto const& [key, job] : jobs_)
        {
            if (job->keepsFile())
            {
                // A finished export outlives its lease: the file waits for the replay (WORKER_KEEP_FILES_H).
                if (job->keepUntil < now)
                {
                    filesDue.push_back(job);
                }
            }
            else if (job->leaseUntil < now && job->users == 0)
            {
                expired.push_back(job);
            }
        }
        for (auto const& job : filesDue)
        {
            removeLocked(job);
            metrics_.inc("worker_files_expired_total");
            logInfo("job_file_expired", {{"client", job->client}, {"job", job->key}, {"bytes", std::to_string(job->fileBytes)}});
        }
        for (auto const& job : expired)
        {
            cancelLocked(*job, "the lease expired (no request for " + std::to_string(config_.leaseMs / 1000) + " s)");
            removeLocked(job);
            metrics_.inc("worker_leases_expired_total");
            logWarn("job_lease_expired", {{"client", job->client}, {"job", job->key}, {"state", job->state}});
        }
    }
    if (!expired.empty())
    {
        cv_.notify_all();
    }
    collectTrash();
}

void Worker::collectTrash()
{
    std::vector<std::string> dirs;
    {
        std::lock_guard lock{mutex_};
        dirs.swap(trash_);
    }
    for (auto const& dir : dirs)
    {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
}

void Worker::leaseLoop()
{
    std::unique_lock lock{mutex_};
    int ticks = 0;
    while (!stopping_)
    {
        cv_.wait_for(lock, std::chrono::milliseconds(250), [&] { return stopping_; });
        if (stopping_)
        {
            break;
        }
        lock.unlock();
        expireLeases();
        if (++ticks % 4 == 0)
        {
            (void)reloadTokens();
        }
        lock.lock();
    }
    lock.unlock();
    collectTrash();
}

// --------------------------------------------------------------------------------------------------- runners

std::shared_ptr<Worker::Job> Worker::nextJobLocked(JobKind kind)
{
    // Round-robin per client: the next client after the last one served that has a queued job, its oldest job.
    std::map<std::string, std::shared_ptr<Job>> oldest;
    for (auto const& [key, job] : jobs_)
    {
        if (job->state != "queued" || job->request.kind != kind)
        {
            continue;
        }
        auto& slot = oldest[job->client];
        if (!slot || job->serial < slot->serial)
        {
            slot = job;
        }
    }
    if (oldest.empty())
    {
        return nullptr;
    }
    auto it = oldest.upper_bound(lastClient_[static_cast<int>(kind)]);
    if (it == oldest.end())
    {
        it = oldest.begin();
    }
    return it->second;
}

void Worker::runnerLoop(JobKind kind, std::size_t slot)
{
    bool const exporter = kind == JobKind::Export;
    if (exporter)
    {
        // Encoding loses to everything else on this host (the RIFE helper is niced the same way).
        ::setpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)), 10);
        prepareExportThread();
    }
    while (true)
    {
        std::shared_ptr<Job> job;
        {
            std::unique_lock lock{mutex_};
            cv_.wait(lock, [&] { return stopping_ || nextJobLocked(kind) != nullptr; });
            if (stopping_)
            {
                return;
            }
            job = nextJobLocked(kind);
            lastClient_[static_cast<int>(kind)] = job->client;
            job->state = "running";
            job->phase = exporter ? "encoding" : "rendering";
            job->running = true;
            ++(exporter ? runningExports_ : runningRenders_);
        }
        runJob(job, slot);
        {
            std::lock_guard lock{mutex_};
            job->running = false;
            --(exporter ? runningExports_ : runningRenders_);
            if (job->removed)
            {
                trash_.push_back(job->dir);
            }
        }
        cv_.notify_all();
    }
}

void Worker::runJob(std::shared_ptr<Job> const& job, std::size_t slot)
{
    auto const started = Clock::now();
    bool const exporter = job->isExport();
    char const* kind = jobKindName(job->request.kind);
    logInfo("job_started", {{"client", job->client},
                               {"job", job->key},
                               {"kind", kind},
                               {"engine", exporter ? job->request.exports.format : config_.fakeEngine.empty() ? "rife" : "fake-" + config_.fakeEngine}});
    std::string error;
    bool ok = false;
    // Nothing a job does may end the process (an allocation that fails, an encoder that throws): the job fails.
    try
    {
        if (config_.beforeRun)
        {
            config_.beforeRun(job->key);
        }
        ok = exporter ? runExport(job, error) : config_.fakeEngine == "blend" ? runBlend(job, error) : runRife(job, slot, error);
    }
    catch (std::exception const& ex)
    {
        ok = false;
        error = std::string("the job failed: ") + ex.what();
    }
    catch (...)
    {
        ok = false;
        error = "the job failed (unknown exception)";
    }
    // An export's file: its size and SHA-256 before it is announced done (the replay checks both after the download).
    std::string digest;
    std::uint64_t bytes = 0;
    bool const hashed = ok && exporter && sha256File(job->filePath, digest, &bytes);
    if (ok && exporter)
    {
        // The sources are not needed any more; only the file stays.
        std::error_code ec;
        for (auto const& entry : fs::directory_iterator(job->dir, ec))
        {
            if (entry.path().string() != job->filePath)
            {
                std::error_code ignored;
                fs::remove(entry.path(), ignored);
            }
        }
    }
    auto const seconds = std::chrono::duration<double>(Clock::now() - started).count();
    std::lock_guard lock{mutex_};
    if (job->state == "cancelled")
    {
        logInfo("job_cancelled", {{"client", job->client}, {"job", job->key}, {"kind", kind}, {"done", std::to_string(job->ready)}});
    }
    else if (ok && (!exporter || hashed))
    {
        if (exporter)
        {
            job->fileBytes = static_cast<std::int64_t>(bytes);
            job->fileSha256 = digest;
            job->keepUntil = Clock::now() + std::chrono::milliseconds(config_.keepFilesMs);
        }
        job->state = "done";
        job->phase = "done";
        metrics_.inc("worker_jobs_total", {{"kind", kind}, {"result", "done"}});
        logInfo("job_done", {{"client", job->client},
                                {"job", job->key},
                                {"kind", kind},
                                {exporter ? "frames" : "pictures", std::to_string(job->ready)},
                                {"bytes", std::to_string(bytes)},
                                {"encoder", job->encoder},
                                {"seconds", std::to_string(seconds)},
                                {"fps", std::to_string(seconds > 0 ? static_cast<double>(job->ready) / seconds : 0.0)}});
    }
    else
    {
        if (ok)
        {
            error = "cannot read the exported file back for its digest";
        }
        job->state = "failed";
        job->phase = "done";
        job->error = error;
        job->filePath.clear();
        metrics_.inc("worker_jobs_total", {{"kind", kind}, {"result", "failed"}});
        logWarn("job_failed", {{"client", job->client}, {"job", job->key}, {"kind", kind}, {"error", error}});
    }
}

bool Worker::runExport(std::shared_ptr<Job> const& job, std::string& error)
{
    auto const& spec = job->request.exports;
    auto const path = job->dir + "/" + job->key + "." + exportFileExtension(spec.format);
    {
        std::lock_guard lock{mutex_};
        job->filePath = path;
    }
    ExportSourceReader read = [&job](std::string const& key, std::vector<std::uint8_t>& out) {
        return readFileMaybeEmpty(job->sourcePath(key), out);
    };
    ExportRun run;
    run.keepGoing = [&] {
        std::unique_lock lock{mutex_};
        if (config_.fakeDelayMs > 0 && job->ready > 0)
        {
            // Tests: a pause between frames, cut short by a cancel.
            cv_.wait_for(lock, std::chrono::milliseconds(config_.fakeDelayMs), [&] { return job->state == "cancelled" || stopping_; });
        }
        return job->state != "cancelled";
    };
    run.opened = [&](std::string const& encoder) {
        std::lock_guard lock{mutex_};
        job->encoder = encoder;
    };
    run.progress = [&](std::size_t done) {
        {
            std::lock_guard lock{mutex_};
            job->ready = done;
        }
        metrics_.inc("worker_frames_total", {{"format", spec.format}});
    };
    return runExportJob(spec, path, read, exportGpuAvailable(), job->key, run, error);
}

bool Worker::runBlend(std::shared_ptr<Job> const& job, std::string& error)
{
    auto const& spec = job->request.render;
    PictureSettings settings;
    settings.codec = spec.codec == "vmx" ? PictureCodec::Vmx : PictureCodec::Jpeg;
    settings.jpegQuality = spec.quality;
    for (std::size_t i = 0; i < job->pending.size(); ++i)
    {
        {
            std::lock_guard lock{mutex_};
            if (job->state == "cancelled")
            {
                error = "cancelled";
                return false;
            }
        }
        auto const& item = job->pending[i];
        std::vector<std::uint8_t> bytesA;
        std::vector<std::uint8_t> bytesB;
        Frame10 a;
        Frame10 b;
        if (!readFile(job->sourcePath(item.a), bytesA) || !readFile(job->sourcePath(item.b), bytesB) ||
            !decodePicture422(bytesA.data(), bytesA.size(), a) || !decodePicture422(bytesB.data(), bytesB.size(), b) || a.width != b.width ||
            a.height != b.height)
        {
            error = "cannot read the sources of item " + std::to_string(item.index);
            return false;
        }
        blendInto(a, b, item.phase);
        std::vector<std::uint8_t> picture;
        try
        {
            picture = encodePicture422(a, settings);
        }
        catch (std::exception const& ex)
        {
            error = std::string("cannot encode item ") + std::to_string(item.index) + ": " + ex.what();
            return false;
        }
        if (picture.empty() || !writeFile(job->resultPath(item.index), picture.data(), picture.size()))
        {
            error = "cannot write item " + std::to_string(item.index);
            return false;
        }
        std::unique_lock lock{mutex_};
        if (config_.fakeDelayMs > 0)
        {
            cv_.wait_for(lock, std::chrono::milliseconds(config_.fakeDelayMs), [&] { return job->state == "cancelled"; });
        }
        if (job->state == "cancelled")
        {
            error = "cancelled";
            return false;
        }
        job->ready = i + 1;
        metrics_.inc("worker_pictures_total", {{"engine", "fake-blend"}});
        lock.unlock();
        cv_.notify_all();
    }
    return true;
}

bool Worker::runRife(std::shared_ptr<Job> const& job, std::size_t slot, std::string& error)
{
    if (job->pending.empty())
    {
        return true;
    }
    if (slot >= helpers_.size())
    {
        error = "no RIFE helper for this slot";
        return false;
    }
    auto const manifestPath = job->dir + "/manifest.txt";
    {
        std::ofstream manifest(manifestPath);
        for (auto const& item : job->pending)
        {
            manifest << job->sourcePath(item.a) << ' ' << job->sourcePath(item.b) << ' ' << jsonNumber(item.phase) << ' ' << job->resultPath(item.index)
                     << '\n';
        }
        if (!manifest)
        {
            error = "cannot write the manifest";
            return false;
        }
    }
    // The slot's kept helper (mxl-replay-rife --serve: nice 10, ends with the worker, its descriptors close-on-exec).
    auto& helper = *helpers_[slot];
    {
        std::lock_guard lock{mutex_};
        if (job->state == "cancelled")
        {
            error = "cancelled";
            return false;
        }
        job->helper = &helper;
    }
    RifeWorker::Control control;
    control.cancelled = &job->cancelRequested;
    control.quality = job->request.render.quality;
    // WORKER_RENDER_MAX_FPS: each picture written takes its slot of the pace and the helper is held ("pause")
    // until the last one's slot, as the replay paces its own renders (REPLAY_RENDER_MAX_FPS). The pictures already
    // on their way when it is held still finish (a few at most).
    using Clock = std::chrono::steady_clock;
    JobPacer pacer(config_.renderMaxFps);
    Clock::time_point resumeAt{};
    Clock::time_point lastTick = Clock::now();
    int written = 0;
    auto const seconds = [](Clock::time_point t) { return std::chrono::duration<double>(t.time_since_epoch()).count(); };
    if (config_.renderMaxFps > 0)
    {
        control.tick = [&] {
            auto const now = Clock::now();
            if (helper.paused())
            {
                metrics_.inc("worker_render_held_seconds_total", {}, std::chrono::duration<double>(now - lastTick).count());
            }
            lastTick = now;
            helper.pause(!job->cancelRequested.load() && now < resumeAt);
        };
        // Fine enough to pace a few dozen pictures a second.
        control.tickMs = 10;
    }
    // "progress <done> <total>": in-between `done` is written, the stream sends it.
    auto const result = helper.render(
        manifestPath,
        [&](int done) {
            if (done <= 0)
            {
                return;
            }
            {
                std::lock_guard lock{mutex_};
                job->ready = std::max(job->ready, std::min(static_cast<std::size_t>(done), job->pending.size()));
            }
            metrics_.inc("worker_pictures_total", {{"engine", "rife"}});
            cv_.notify_all();
            if (config_.renderMaxFps > 0)
            {
                auto const at = Clock::now();
                for (; written < done; ++written)
                {
                    resumeAt = at + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(pacer.next(seconds(at))));
                }
            }
        },
        control);
    bool cancelled = false;
    {
        std::lock_guard lock{mutex_};
        job->helper = nullptr;
        cancelled = job->state == "cancelled";
    }
    if (cancelled)
    {
        error = "cancelled";
        return false;
    }
    if (result.outcome != RifeWorker::Outcome::Done)
    {
        error = result.outcome == RifeWorker::Outcome::Cancelled ? std::string("the RIFE helper cancelled the render")
                                                                  : "RIFE: " + result.error + " (see the worker log)";
        return false;
    }
    std::lock_guard lock{mutex_};
    if (job->ready != job->pending.size())
    {
        error = "the RIFE helper ended after " + std::to_string(job->ready) + " of " + std::to_string(job->pending.size()) + " pictures";
        return false;
    }
    return true;
}
} // namespace replay::worker
