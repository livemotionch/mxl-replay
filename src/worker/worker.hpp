#pragma once

// mxl-replay-worker: runs RIFE clip renders and clip exports for replays (docs/plans/remote-workers.md, phases 1
// and 2; docs/worker-protocol.md). The replay submits a job, uploads the source pictures (and an export's audio)
// and pulls the rendered pictures or the exported file; the worker never connects anywhere.

#include "app/rife_worker.hpp"
#include "ops/httpserver.hpp"
#include "ops/metrics.hpp"
#include "worker/protocol.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace replay::worker
{
struct WorkerConfig
{
    int port = 8160;
    // token → client name (WORKER_TOKENS=name:token,…).
    std::map<std::string, std::string> tokens;
    // WORKER_TOKENS_FILE: more name:token entries (commas or lines), read at start and again whenever the file
    // changes (checked every second), so a replay is paired or unpaired without a restart. With it WORKER_TOKENS may
    // be empty; a missing or empty file is no tokens (every /v1 request 401) until it has some.
    std::string tokensFile;
    std::string scratchDir = "/data/worker";
    int maxRenders = 1;
    int maxExports = 1;
    // No request for a job for this long cancels it and deletes its scratch (WORKER_LEASE_S).
    std::int64_t leaseMs = 60000;
    // A finished export's file is kept this long after the job ended, whatever its lease (WORKER_KEEP_FILES_H).
    std::int64_t keepFilesMs = 24ll * 3600 * 1000;
    std::string rifeHelper = "/usr/local/bin/mxl-replay-rife";
    std::string rifeModel = "/usr/local/share/mxl-replay/rife.onnx";
    // REPLAY_RIFE_PROVIDER, as in the replay: auto, tensorrt or cuda.
    std::string rifeProvider = "auto";
    // The helper's TensorRT engines and timings (empty: <scratchDir>/rife-cache). Kept when the scratch directory is
    // wiped at start, so only the first job after an update (per picture size) builds an engine.
    std::string rifeCache;
    // "blend": no helper, a CPU blend of A and B at the phase stands in for RIFE (tests, CI).
    std::string fakeEngine;
    int fakeDelayMs = 0;
    // WORKER_RENDER_MAX_FPS: a RIFE render's in-betweens a second (0: no cap). The helper is held between pictures,
    // so a worker on a GPU it shares (an I/O server's) leaves the rest of the GPU to the live work.
    double renderMaxFps = 0;
    // A results stream ends after this long without a new picture; the client asks again.
    std::int64_t resultsIdleMs = 30000;
    // Tests: called on the runner thread as a job starts, inside the job's exception guard (it may throw).
    std::function<void(std::string const& key)> beforeRun;
};

// A request body that is not a source upload (a job spec as JSON) may have this many bytes (413 beyond). An
// export's spec has about 90 bytes per frame: 64 MiB is over 700 000 frames (about 4 hours at 50p).
inline constexpr std::uint64_t kMaxJsonBody = 64ull << 20;

// The configuration from the environment (WORKER_*, REPLAY_RIFE_MODEL). Throws StartupError(78) when invalid.
[[nodiscard]] WorkerConfig workerConfigFromEnv(std::function<char const*(char const*)> const& getenv);
// A `Range` header against a file of `size` bytes (RFC 9110 §14.1.2, one range: "bytes=a-b", "bytes=a-",
// "bytes=-n"). Returns {first, length}; nullopt when the header is absent, malformed or names several ranges (the
// whole file is sent then), and sets `unsatisfiable` when it is a valid range outside the file (416).
[[nodiscard]] std::optional<std::pair<std::uint64_t, std::uint64_t>> parseByteRange(std::string const& header, std::uint64_t size, bool& unsatisfiable);
// "name:token,name:token" → token → name; false and `error` when malformed, a name or token repeats or is empty.
// `allowEmpty`: an empty text is no tokens instead of an error (the tokens file). Lines count as commas.
[[nodiscard]] bool parseWorkerTokens(std::string const& text, std::map<std::string, std::string>& out, std::string& error, bool allowEmpty = false);

class Worker
{
public:
    explicit Worker(WorkerConfig config);
    ~Worker();
    Worker(Worker const&) = delete;
    Worker& operator=(Worker const&) = delete;

    // Wipes the scratch directory and starts the job threads. Throws StartupError(75) when scratch is not usable.
    void start();
    // Also serves HTTP on config.port (0: any free port, see port()). Throws StartupError(75) when it cannot bind.
    void listen();
    [[nodiscard]] int port() const;
    // Cancels every job, ends the streams, stops the server and the threads.
    void stop();

    // One request (the HTTP server calls this; tests call it directly). A results request answers with
    // HttpResponse::stream set.
    [[nodiscard]] HttpResponse handle(HttpRequest const& request);
    // What HttpServer needs to write source uploads to files (POST /v1/jobs/{key}/sources).
    [[nodiscard]] HttpBodyFiles bodyFiles();

    [[nodiscard]] WorkerStatus status() const;
    // Runs the lease check now (the lease thread does every 250 ms).
    void expireLeases();
    // Reads WORKER_TOKENS_FILE again when it changed since the last read (the lease thread does every second).
    // True when the tokens changed. A file that does not parse keeps the tokens in use (logged once per change).
    bool reloadTokens(bool force = false);
    // The client names the tokens in use belong to, sorted.
    [[nodiscard]] std::vector<std::string> clients() const;

private:
    struct Job;
    using Clock = std::chrono::steady_clock;
    // A request working on a job (Job::users) for its lifetime: the lease is held, and renewed at the end.
    class JobUse
    {
    public:
        JobUse(Worker& worker, std::shared_ptr<Job> job);
        ~JobUse();
        JobUse(JobUse const&) = delete;
        JobUse& operator=(JobUse const&) = delete;

    private:
        Worker& worker_;
        std::shared_ptr<Job> job_;
    };

    [[nodiscard]] std::string clientOf(HttpRequest const& request) const;
    HttpResponse putJob(std::string const& client, std::string const& key, HttpRequest const& request);
    HttpResponse postSources(std::shared_ptr<Job> const& job, HttpRequest const& request);
    HttpResponse results(std::shared_ptr<Job> const& job, std::string const& query);
    HttpResponse deleteJob(std::shared_ptr<Job> const& job);
    HttpResponse file(std::shared_ptr<Job> const& job, HttpRequest const& request);
    std::shared_ptr<Job> findJob(std::string const& client, std::string const& key);

    JobStatus statusOf(Job const& job) const;
    void renew(Job& job);
    void cancelLocked(Job& job, std::string const& why);
    void removeLocked(std::shared_ptr<Job> const& job);
    // `slot`: the render runner's place (its kept RIFE helper); 0 for the export runners.
    void runnerLoop(JobKind kind, std::size_t slot);
    std::shared_ptr<Job> nextJobLocked(JobKind kind);
    void runJob(std::shared_ptr<Job> const& job, std::size_t slot);
    bool runExport(std::shared_ptr<Job> const& job, std::string& error);
    bool runRife(std::shared_ptr<Job> const& job, std::size_t slot, std::string& error);
    bool runBlend(std::shared_ptr<Job> const& job, std::string& error);
    void leaseLoop();
    void collectTrash();

    WorkerConfig config_;
    std::vector<std::string> engines_;
    // The export formats offered (none with WORKER_MAX_EXPORTS=0).
    std::vector<std::string> formats_;
    std::string gpuName_;
    std::int64_t gpuMemoryMb_ = 0;
    Metrics metrics_;
    HttpServer server_;

    // The tokens in use (WORKER_TOKENS, then the file's): token → client name. Read on every request.
    mutable std::mutex tokensMutex_;
    std::map<std::string, std::string> tokens_;
    std::string tokensFileStamp_; // size and mtime of the file last read ("" none yet, "-" missing)

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool stopping_ = false;
    bool started_ = false;
    std::map<std::string, std::shared_ptr<Job>> jobs_;
    std::uint64_t serial_ = 0;
    // The client served last, per kind (render, export): the round-robin's place.
    std::string lastClient_[2];
    int runningRenders_ = 0;
    int runningExports_ = 0;
    // Scratch directories to delete (on the lease thread, not on a request).
    std::vector<std::string> trash_;
    std::vector<std::thread> runners_;
    // One kept RIFE helper (mxl-replay-rife --serve) per render runner, started with its first job and kept for the
    // next ones (the model, and TensorRT's engine, stay loaded). None with the fake engine.
    std::vector<std::unique_ptr<RifeWorker>> helpers_;
    std::thread leaseThread_;
};
} // namespace replay::worker
