#include "app/workers.hpp"

#include "media/timebase.hpp"
#include "util/logging.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <fstream>
#include <sstream>

namespace replay
{
namespace
{
std::string quoted(std::string const& text)
{
    return "\"" + jsonEscape(text) + "\"";
}

std::string quotedOrNull(std::string const& text)
{
    return text.empty() ? std::string("null") : quoted(text);
}
} // namespace

WorkerPool::WorkerPool(Options options, Metrics& metrics)
    : options_(std::move(options))
    , metrics_(metrics)
    , fixed_(options_.workers)
{
    for (auto const& endpoint : options_.workers)
    {
        WorkerHealth health;
        health.name = endpoint.name;
        health.url = endpoint.url;
        health_.push_back(health);
        metrics_.set("worker_up", {{"worker", endpoint.name}}, 0);
    }
}

WorkerPool::~WorkerPool()
{
    stop();
}

void WorkerPool::start()
{
    (void)reloadFile(true);
    std::lock_guard lock{mutex_};
    if (thread_.joinable() || (options_.workers.empty() && options_.file.empty()))
    {
        return;
    }
    stop_ = false;
    thread_ = std::thread([this] { loop(); });
}

void WorkerPool::stop()
{
    {
        std::lock_guard lock{mutex_};
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable())
    {
        thread_.join();
    }
}

void WorkerPool::loop()
{
    while (true)
    {
        pollNow();
        // The file is checked every second; a change polls at once.
        auto const due = std::chrono::steady_clock::now() + std::chrono::milliseconds(options_.pollMs);
        while (true)
        {
            {
                std::unique_lock lock{mutex_};
                auto const wait = std::min(std::chrono::milliseconds(options_.file.empty() ? options_.pollMs : 1000),
                    std::chrono::duration_cast<std::chrono::milliseconds>(due - std::chrono::steady_clock::now()));
                if (cv_.wait_for(lock, std::max(wait, std::chrono::milliseconds(0)), [&] { return stop_; }))
                {
                    return;
                }
            }
            if (reloadFile() || std::chrono::steady_clock::now() >= due)
            {
                break;
            }
        }
    }
}

void WorkerPool::pollNow()
{
    std::vector<WorkerEndpoint> endpoints;
    {
        std::lock_guard lock{mutex_};
        endpoints = options_.workers;
    }
    for (auto const& endpoint : endpoints)
    {
        pollOne(endpoint);
    }
}

bool WorkerPool::empty() const
{
    std::lock_guard lock{mutex_};
    return options_.workers.empty();
}

void WorkerPool::setWorkers(std::vector<WorkerEndpoint> workers)
{
    std::lock_guard lock{mutex_};
    if (workers == options_.workers)
    {
        return;
    }
    std::vector<WorkerHealth> next;
    for (auto const& endpoint : workers)
    {
        auto const old = std::find_if(options_.workers.begin(), options_.workers.end(), [&](WorkerEndpoint const& e) { return e.name == endpoint.name; });
        auto const kept = std::find_if(health_.begin(), health_.end(), [&](WorkerHealth const& h) { return h.name == endpoint.name; });
        if (old != options_.workers.end() && *old == endpoint && kept != health_.end())
        {
            next.push_back(*kept);
            continue;
        }
        WorkerHealth health;
        health.name = endpoint.name;
        health.url = endpoint.url;
        next.push_back(health);
        metrics_.set("worker_up", {{"worker", endpoint.name}}, 0);
    }
    for (auto const& h : health_)
    {
        if (std::none_of(workers.begin(), workers.end(), [&](WorkerEndpoint const& e) { return e.name == h.name; }))
        {
            metrics_.set("worker_up", {{"worker", h.name}}, 0);
        }
    }
    std::string names;
    for (auto const& endpoint : workers)
    {
        names += (names.empty() ? "" : ",") + endpoint.name + "=" + endpoint.url; // never the token
    }
    logInfo("workers_changed", {{"workers", names}});
    metrics_.inc("worker_reconfigurations_total");
    options_.workers = std::move(workers);
    health_ = std::move(next);
}

bool WorkerPool::reloadFile(bool force)
{
    if (options_.file.empty())
    {
        return false;
    }
    std::string stamp = "-";
    std::string text;
    struct stat st{};
    if (::stat(options_.file.c_str(), &st) == 0)
    {
        stamp = std::to_string(st.st_size) + "/" + std::to_string(st.st_mtim.tv_sec) + "." + std::to_string(st.st_mtim.tv_nsec) + "/" + std::to_string(st.st_ino);
        std::ifstream in(options_.file, std::ios::binary);
        std::ostringstream all;
        all << in.rdbuf();
        text = all.str();
    }
    {
        std::lock_guard lock{mutex_};
        if (!force && stamp == fileStamp_)
        {
            return false;
        }
        fileStamp_ = stamp;
    }
    std::vector<WorkerEndpoint> fromFile;
    std::string error;
    if (!parseWorkerFile(text, fromFile, error))
    {
        // No error names a token; the workers in use stay.
        logWarn("workers_file_invalid", {{"file", options_.file}, {"error", error}});
        metrics_.inc("worker_file_errors_total");
        return false;
    }
    auto workers = fixed_;
    for (auto& endpoint : fromFile)
    {
        if (std::any_of(fixed_.begin(), fixed_.end(), [&](WorkerEndpoint const& e) { return e.name == endpoint.name; }))
        {
            logWarn("workers_file_duplicate", {{"worker", endpoint.name}});
            continue;
        }
        workers.push_back(std::move(endpoint));
    }
    bool changed = false;
    {
        std::lock_guard lock{mutex_};
        changed = workers != options_.workers;
    }
    if (changed)
    {
        setWorkers(std::move(workers));
        cv_.notify_all();
    }
    return changed;
}

void WorkerPool::pollOne(WorkerEndpoint const& endpoint)
{
    HttpUrl url;
    std::string error;
    (void)parseHttpUrl(endpoint.url, url, error); // checked by the configuration
    auto clientOptions = options_.client;
    // A poll is short: it must not hold the next one up.
    clientOptions.ioTimeoutMs = std::min(clientOptions.ioTimeoutMs, 3000);
    WorkerClient client(endpoint.name, url, endpoint.token.empty() ? options_.token : endpoint.token, clientOptions);
    worker::WorkerStatus status;
    auto const call = client.status(status);
    std::lock_guard lock{mutex_};
    // The list may have changed during the call: only a worker still there with the same URL and token.
    auto const now = std::find(options_.workers.begin(), options_.workers.end(), endpoint);
    auto const found = std::find_if(health_.begin(), health_.end(), [&](WorkerHealth const& h) { return h.name == endpoint.name; });
    if (now == options_.workers.end() || found == health_.end())
    {
        return;
    }
    auto& health = *found;
    auto const before = health.state;
    bool const answered = call.status == 200;
    health.failures = answered ? 0 : health.failures + 1;
    bool const everAnswered = health.lastSeenNs != 0 || answered;
    health.state = workerStateAfterPoll(call.status, status.protocol, status.engines, status.accepting, status.runningRenders < status.renderSlots,
        health.failures, health.state, everAnswered, status.formats);
    health.polled = true;
    if (call.status != 0)
    {
        health.lastSeenNs = taiNowNs();
    }
    if (answered)
    {
        health.protocol = status.protocol;
        health.version = status.version;
        health.gpu = status.gpuName;
        health.queueRenders = status.queuedRenders;
        health.queueExports = status.queuedExports;
        health.offersRife = std::find(status.engines.begin(), status.engines.end(), "rife") != status.engines.end();
        health.formats = status.formats;
        health.exportSlots = status.exportSlots;
        health.exportFree = status.accepting && status.runningExports < status.exportSlots;
        health.error.clear();
        if (health.state == "incompatible")
        {
            auto const major = worker::protocolMajor(status.protocol);
            health.error = !major || *major != worker::kProtocolMajor ? "protocol " + status.protocol + ", this replay speaks " + worker::kProtocolVersion
                                                                     : std::string("the worker offers neither rife nor an export format");
        }
    }
    else
    {
        health.error = call.describe();
    }
    metrics_.set("worker_up", {{"worker", health.name}}, health.usable() ? 1 : 0);
    if (health.state != before)
    {
        // The URL and the state, never the token.
        logInfo("worker_state", {{"worker", health.name}, {"url", health.url}, {"state", health.state}, {"was", before}, {"error", health.error}});
    }
}

bool WorkerPool::has(std::string const& name) const
{
    std::lock_guard lock{mutex_};
    for (auto const& endpoint : options_.workers)
    {
        if (endpoint.name == name)
        {
            return true;
        }
    }
    return false;
}

std::vector<WorkerHealth> WorkerPool::health() const
{
    std::lock_guard lock{mutex_};
    return health_;
}

std::string WorkerPool::json() const
{
    std::lock_guard lock{mutex_};
    std::ostringstream out;
    out << '[';
    bool first = true;
    for (auto const& h : health_)
    {
        out << (first ? "" : ",") << "{\"name\":" << quoted(h.name) << ",\"url\":" << quoted(h.url) << ",\"state\":" << quoted(h.state)
            << ",\"protocol\":" << quotedOrNull(h.protocol) << ",\"version\":" << quotedOrNull(h.version) << ",\"gpu\":" << quotedOrNull(h.gpu)
            << ",\"queue\":{\"renders\":" << h.queueRenders << ",\"exports\":" << h.queueExports << "},\"last_seen_ns\":"
            << (h.lastSeenNs == 0 ? std::string("null") : std::to_string(h.lastSeenNs)) << ",\"error\":" << quotedOrNull(h.error) << '}';
        first = false;
    }
    out << ']';
    return out.str();
}

std::unique_ptr<WorkerClient> WorkerPool::client(std::string const& name)
{
    std::vector<WorkerEndpoint> endpoints;
    {
        std::lock_guard lock{mutex_};
        endpoints = options_.workers;
    }
    for (auto const& endpoint : endpoints)
    {
        if (endpoint.name != name)
        {
            continue;
        }
        HttpUrl url;
        std::string error;
        (void)parseHttpUrl(endpoint.url, url, error);
        auto options = options_.client;
        options.maxUploadBytesPerSecond = options_.maxUploadBytesPerSecond;
        auto client = std::make_unique<WorkerClient>(endpoint.name, url, endpoint.token.empty() ? options_.token : endpoint.token, options);
        client->setByteCounter([this, name](bool up, std::uint64_t bytes) {
            metrics_.inc("worker_bytes_total", {{"worker", name}, {"direction", up ? "up" : "down"}}, static_cast<double>(bytes));
        });
        return client;
    }
    return nullptr;
}

void WorkerPool::markUnreachable(std::string const& name, std::string const& error)
{
    std::lock_guard lock{mutex_};
    for (auto& health : health_)
    {
        if (health.name == name)
        {
            health.state = "unreachable";
            health.error = error;
            metrics_.set("worker_up", {{"worker", name}}, 0);
        }
    }
}
} // namespace replay
