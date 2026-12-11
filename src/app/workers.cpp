#include "app/workers.hpp"

#include "media/timebase.hpp"
#include "util/logging.hpp"

#include <algorithm>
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
    std::lock_guard lock{mutex_};
    if (thread_.joinable() || options_.workers.empty())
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
        std::unique_lock lock{mutex_};
        if (cv_.wait_for(lock, std::chrono::milliseconds(options_.pollMs), [&] { return stop_; }))
        {
            return;
        }
    }
}

void WorkerPool::pollNow()
{
    for (std::size_t i = 0; i < options_.workers.size(); ++i)
    {
        pollOne(i);
    }
}

void WorkerPool::pollOne(std::size_t index)
{
    auto const& endpoint = options_.workers[index];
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
    auto& health = health_[index];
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
    for (auto const& endpoint : options_.workers)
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
