#pragma once

// A clip export made on a worker (docs/plans/remote-workers.md §4.3, §5.3, §6.3, §7; phase 2): submit the job,
// upload each frame's pictures (once per picture) and audio, follow the encode, check the free space, download the
// file with Range resume, check its size and SHA-256, and delete the job on the worker. Which stored frames make
// each output frame (the ExportSpec) stays with the caller (Engine::runExport); this only moves bytes, through
// callbacks, so it is tested against an in-process worker without an engine.

#include "app/remoterender.hpp"
#include "ops/workerclient.hpp"
#include "worker/protocol.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace replay
{
struct RemoteExportTask
{
    // `<replay node id>.<export id>`: the same for every submission of the export, on any worker.
    std::string key;
    worker::ExportSpec spec;
    // A stored picture by its source key; false when it cannot be read (the export fails).
    std::function<bool(std::string const& key, std::vector<std::uint8_t>& picture)> source;
    // Output frame n's audio (spec.audio only): interleaved float32, empty for silence; false when it cannot be read.
    std::function<bool(std::size_t frame, std::vector<float>& samples)> audio;
    // Whether a file of `bytes` may be stored: empty when it fits, else why not (the export fails with it and the
    // worker keeps the file until WORKER_KEEP_FILES_H).
    std::function<std::string(std::uint64_t bytes)> admit;
    // The download goes to `partPath` and is renamed to `finalPath` once its size and SHA-256 match.
    std::string partPath;
    std::string finalPath;
    // "sending" while sources go up, "encoding" while the worker queues or encodes, "fetching" while the file comes.
    std::function<void(char const* phase)> phase;
    // Frames encoded of the total (the worker's results_ready / results_total).
    std::function<void(std::int64_t done, std::int64_t total)> progress;
    // What encoded the video on the worker ("x264", "nvenc", "prores"), once known.
    std::function<void(std::string const& encoder)> encoder;
    std::atomic<bool> const* cancel = nullptr;
    // As a render's (§6.3): the waits before the retries of a network error, a timeout, 502, 503 or 504. Reset by
    // every sign of progress (an upload, a frame encoded, file bytes).
    std::vector<int> backoffMs{1000, 4000, 15000};
    std::size_t uploadBatchBytes = 16u << 20;
    // How often the job's status is asked while it encodes.
    int pollMs = 250;
};

struct RemoteExportOutcome
{
    using Kind = RemoteRenderOutcome::Kind;
    // Done: the file is at finalPath. Failed: the worker failed it, refused it, a source could not be read, there
    // is no room, or the file did not match. Unavailable: the retries ran out (start again elsewhere).
    Kind kind = Kind::Done;
    std::string error;
    std::string encoder;
    std::uint64_t bytes = 0;
    // Times the job was submitted again after the worker lost it (404 after a restart).
    int resubmits = 0;
    // Times the download was resumed with a Range after it was cut off.
    int resumes = 0;
    // The job was left on the worker (no free space here: it keeps the file until WORKER_KEEP_FILES_H).
    bool keptOnWorker = false;
};

// Runs the export on `client`'s worker. Ends with a DELETE of the job on the worker (best effort when the worker is
// gone), except when the file did not fit here; anything but Done removes partPath.
[[nodiscard]] RemoteExportOutcome runRemoteExport(WorkerClient& client, RemoteExportTask const& task);
} // namespace replay
