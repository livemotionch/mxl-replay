#pragma once

// The replay's render and export workers (REPLAY_WORKERS; docs/plans/remote-workers.md §3, §8): each one's health,
// polled from /v1/status every 5 s on a thread of its own, the JSON of GET /api/v2/workers and the worker metrics.
// Jobs get a WorkerClient of their own from here.

#include "app/jobpolicy.hpp"
#include "ops/metrics.hpp"
#include "ops/workerclient.hpp"

#include <condition_variable>
#include <map>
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
        // REPLAY_WORKERS_FILE: more workers (name=url#token, commas or lines; lines starting with # are comments),
        // read at start and again whenever the file changes (checked every second): workers are added, changed and
        // dropped without a restart. A name REPLAY_WORKERS has already is left out.
        std::string file;
        // The shared token (REPLAY_WORKER_TOKEN) and the tokens by worker name (REPLAY_WORKER_TOKENS); an entry's
        // own #token goes first, then its name's, then the shared one.
        std::string token;
        std::map<std::string, std::string> tokens;
        // REPLAY_WORKER_TOKENS_FILE, REPLAY_WORKER_TOKEN_FILE: the same from files read again when they change; a
        // file's content replaces its variable's (the tokens file adds to and overrides REPLAY_WORKER_TOKENS by name).
        std::string tokensFile;
        std::string tokenFile;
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

    [[nodiscard]] bool empty() const;
    // The workers in use: REPLAY_WORKERS, then the file's. A worker whose URL or token changed starts over as
    // unreachable until polled; one that is gone is dropped (its jobs lose it as when it stops answering).
    void setWorkers(std::vector<WorkerEndpoint> workers);
    // Reads the files again when one changed since the last read. True when the workers or their tokens changed.
    bool reloadFile(bool force = false);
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
    void pollOne(WorkerEndpoint const& endpoint);

    Options options_;
    // From REPLAY_WORKERS (options_.workers is the list in use).
    std::vector<WorkerEndpoint> fixed_;
    // What each file had when last read (size, mtime, inode; "-" missing).
    std::map<std::string, std::string> stamps_;
    // The last good reads (a file that does not parse keeps them).
    std::vector<WorkerEndpoint> fromFile_;
    std::map<std::string, std::string> tokensFromFile_;
    std::string tokenFromFile_;
    bool tokenFileSet_ = false;
    Metrics& metrics_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::vector<WorkerHealth> health_;
    std::thread thread_;
};
} // namespace replay
