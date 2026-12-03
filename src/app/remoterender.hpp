#pragma once

// The in-betweens of a RIFE clip render made on a worker (docs/plans/remote-workers.md §6.2–§6.3): submit the job,
// upload the sources it needs, stream the results in order, and continue after a worker restart from the render
// head. The picking, the result clip and the library stay with the caller (Engine::runRender); this only moves
// pictures, through callbacks, so it is tested against an in-process worker without an engine.

#include "ops/workerclient.hpp"
#include "worker/protocol.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace replay
{
struct RemoteRenderTask
{
    // `<replay node id>.<render id>`: the same for every submission of the render, on any worker.
    std::string key;
    // Every in-between of the render, `index` 0, 1, … in output order. `startIndex`: the first one still needed
    // (the render head; the ones before it are in the library).
    worker::RenderSpec spec;
    // A source picture by its key (as the items name them); false when it cannot be read.
    std::function<bool(std::string const& key, std::vector<std::uint8_t>& picture)> source;
    // The next in-between, in index order, each once; false when it cannot be stored (the render fails).
    std::function<bool(std::int64_t index, std::vector<std::uint8_t>&& picture)> result;
    // "sending" while sources go up, "rendering" while the results stream.
    std::function<void(char const* phase)> phase;
    std::atomic<bool> const* cancel = nullptr;
    // The waits before the retries of a network error, a timeout, 502 or 503 (§6.3); after the last one the
    // worker counts as gone. Reset by every result that arrives.
    std::vector<int> backoffMs{1000, 4000, 15000};
    // Source uploads are split into bodies of about this size.
    std::size_t uploadBatchBytes = 16u << 20;
};

struct RemoteRenderOutcome
{
    enum class Kind
    {
        Done,        // every in-between arrived
        Failed,      // the worker failed the job, refused it (400, 401, 409, …), or a picture could not be stored
        Cancelled,   // the cancel flag
        Unavailable  // the retries ran out: continue elsewhere from `next`
    };
    Kind kind = Kind::Done;
    std::string error;
    // The first in-between not received yet.
    std::int64_t next = 0;
    // Times the job was submitted again after the worker lost it (404 after a restart).
    int resubmits = 0;
};

[[nodiscard]] char const* remoteOutcomeName(RemoteRenderOutcome::Kind kind);

// Runs the render's remaining in-betweens on `client`'s worker. Ends with a DELETE of the job on the worker in every
// case (best effort when the worker is gone).
[[nodiscard]] RemoteRenderOutcome runRemoteRender(WorkerClient& client, RemoteRenderTask const& task);
} // namespace replay
