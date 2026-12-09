#pragma once

// The replay's render and export workers (REPLAY_WORKERS; docs/plans/remote-workers.md §3, §8): each one's health,
// polled from /v1/status every 5 s on a thread of its own, the JSON of GET /api/v2/workers and the worker metrics.
// Jobs get a WorkerClient of their own from here.

#include "app/jobpolicy.hpp"
#include "ops/metrics.hpp"
#include "ops/workerclient.hpp"

#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace replay
{
class WorkerPool
{
public:
    struct Options
    {
        std::vector<WorkerEndpoint> workers;
        std::string token;
        // REPLAY_WORKER_MAX_MBPS in bytes a second (0: no cap).
        double maxUploadBytesPerSecond = 0;
        int pollMs = 5000;
        WorkerClient::Options client;
    };
    WorkerPool(Options options, Metrics& metrics);
    ~WorkerPool();
    WorkerPool(WorkerPool const&) = delete;
    WorkerPool& operator=(WorkerPool const&) = delete;

    // Starts the health thread (it polls at once, then every pollMs).
    void start();
    void stop();
    // Polls every worker once now, on the calling thread.
    void pollNow();

    [[nodiscard]] bool empty() const { return options_.workers.empty(); }
    [[nodiscard]] bool has(std::string const& name) const;
    [[nodiscard]] std::vector<WorkerHealth> health() const;
    // [{"name","url","state","protocol","version","gpu","queue":{"renders","exports"},"last_seen_ns","error"}]
    [[nodiscard]] std::string json() const;
    // A client for one job on `name` (null when unknown), counting its bytes into worker_bytes_total.
    [[nodiscard]] std::unique_ptr<WorkerClient> client(std::string const& name);
    // A job lost `name` (its retries ran out): unreachable until the next poll answers, so routing passes it by.
    void markUnreachable(std::string const& name, std::string const& error);

private:
    void loop();
    void pollOne(std::size_t index);

    Options options_;
    Metrics& metrics_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::vector<WorkerHealth> health_;
    std::thread thread_;
};
} // namespace replay
