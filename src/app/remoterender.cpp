#include "app/remoterender.hpp"

#include "util/logging.hpp"

#include <chrono>
#include <thread>

namespace replay
{
using namespace worker;

char const* remoteOutcomeName(RemoteRenderOutcome::Kind kind)
{
    switch (kind)
    {
    case RemoteRenderOutcome::Kind::Done:
        return "done";
    case RemoteRenderOutcome::Kind::Failed:
        return "failed";
    case RemoteRenderOutcome::Kind::Cancelled:
        return "cancelled";
    case RemoteRenderOutcome::Kind::Unavailable:
        break;
    }
    return "unavailable";
}

RemoteRenderOutcome runRemoteRender(WorkerClient& client, RemoteRenderTask const& task)
{
    using Kind = RemoteRenderOutcome::Kind;
    auto const total = static_cast<std::int64_t>(task.spec.items.size());
    auto const& worker = client.name();
    RemoteRenderOutcome outcome;
    outcome.next = task.spec.startIndex;
    auto cancelled = [&] { return task.cancel != nullptr && task.cancel->load(); };
    auto setPhase = [&](char const* phase) {
        if (task.phase)
        {
            task.phase(phase);
        }
    };
    // The job goes on the worker in every case; without the cancel flag, which may be what ended it.
    auto finish = [&](Kind kind, std::string error = {}) {
        outcome.kind = kind;
        outcome.error = std::move(error);
        auto const deleted = client.deleteJob(task.key);
        if (!deleted.ok() && deleted.status != 404)
        {
            logInfo("worker_delete_failed", {{"worker", worker}, {"job", task.key}, {"error", deleted.describe()}});
        }
        return outcome;
    };
    auto failed = [&](std::string const& what, WorkerCall const& call) { return finish(Kind::Failed, "worker " + worker + ": " + what + ": " + call.describe()); };
    std::size_t retries = 0;
    // Waits before the next try; false when the retries ran out or the render was cancelled meanwhile.
    auto backoff = [&](WorkerCall const& call, char const* what) {
        if (retries >= task.backoffMs.size())
        {
            return false;
        }
        auto const wait = task.backoffMs[retries++];
        logWarn("worker_retry", {{"worker", worker}, {"job", task.key}, {"call", what}, {"error", call.describe()}, {"attempt", std::to_string(retries)},
                                    {"wait_ms", std::to_string(wait)}});
        auto const until = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait);
        while (std::chrono::steady_clock::now() < until)
        {
            if (cancelled())
            {
                return false;
            }
            std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(until - std::chrono::steady_clock::now(), std::chrono::milliseconds(50)));
        }
        return !cancelled();
    };
    // When a call could not be made: the cancel, the next try, or the worker counts as gone.
    auto unavailable = [&](WorkerCall const& call, char const* what) {
        return finish(Kind::Unavailable, "worker " + worker + " unavailable (" + what + ": " + call.describe() + ")");
    };
    bool submitted = false;
    // Submissions in a row that the worker lost before a result came (it restarts again and again).
    int lost = 0;
    // `End done` seen while results were still missing: the job on the worker is not the one needed.
    int shortDone = 0;
    while (true)
    {
        if (cancelled())
        {
            return finish(Kind::Cancelled, "cancelled");
        }
        if (outcome.next >= total)
        {
            return finish(Kind::Done);
        }
        if (!submitted)
        {
            if (lost > 3)
            {
                return finish(Kind::Unavailable, "worker " + worker + " keeps losing the job");
            }
            setPhase("sending");
            JobRequest request;
            request.kind = JobKind::Render;
            request.render = task.spec;
            request.render.startIndex = outcome.next;
            JobStatus status;
            auto const put = client.putJob(task.key, request, status, task.cancel);
            if (put.cancelled)
            {
                continue;
            }
            if (!put.ok())
            {
                if (put.retryable())
                {
                    if (!backoff(put, "submit"))
                    {
                        if (cancelled())
                        {
                            continue;
                        }
                        return unavailable(put, "submit");
                    }
                    continue;
                }
                // 400, 401, 409, 501: a configuration or a version problem, not retried.
                return failed("submit", put);
            }
            submitted = true;
            ++lost;
            if (outcome.next > task.spec.startIndex || outcome.resubmits > 0 || lost > 1)
            {
                ++outcome.resubmits;
                logInfo("worker_job_resubmitted", {{"worker", worker}, {"job", task.key}, {"start_index", std::to_string(outcome.next)}});
            }
        }
        // The sources the worker still lacks (all of them at first; after a restart only the rest's).
        std::vector<std::string> missing;
        auto const asked = client.missing(task.key, missing, task.cancel);
        if (asked.cancelled)
        {
            continue;
        }
        if (asked.status == 404)
        {
            submitted = false;
            continue;
        }
        if (!asked.ok())
        {
            if (asked.retryable())
            {
                if (!backoff(asked, "missing"))
                {
                    if (cancelled())
                    {
                        continue;
                    }
                    return unavailable(asked, "missing");
                }
                continue;
            }
            return failed("missing", asked);
        }
        if (!missing.empty())
        {
            setPhase("sending");
            std::string body;
            WorkerCall posted;
            posted.status = 200;
            auto post = [&] {
                posted = client.postSources(task.key, body, task.cancel);
                body.clear();
                return posted.ok();
            };
            bool sent = true;
            for (std::size_t i = 0; i < missing.size() && sent; ++i)
            {
                std::vector<std::uint8_t> picture;
                if (!task.source(missing[i], picture) || picture.empty())
                {
                    return finish(Kind::Failed, "the source " + missing[i] + " cannot be read");
                }
                appendFrameRecord(body, RecordKind::Source, missing[i], picture.data(), picture.size());
                if (body.size() >= task.uploadBatchBytes || i + 1 == missing.size())
                {
                    sent = post();
                }
            }
            if (!sent)
            {
                if (posted.cancelled)
                {
                    continue;
                }
                if (posted.status == 404)
                {
                    submitted = false;
                    continue;
                }
                if (posted.retryable())
                {
                    if (!backoff(posted, "sources"))
                    {
                        if (cancelled())
                        {
                            continue;
                        }
                        return unavailable(posted, "sources");
                    }
                    continue;
                }
                return failed("sources", posted);
            }
        }
        setPhase("rendering");
        bool storeFailed = false;
        bool outOfOrder = false;
        auto const before = outcome.next;
        auto const end = client.results(
            task.key, outcome.next,
            [&](FrameRecord&& record) {
                if (record.kind != RecordKind::Result)
                {
                    return true;
                }
                std::int64_t index = -1;
                try
                {
                    index = std::stoll(record.key);
                }
                catch (...)
                {
                    outOfOrder = true;
                    return false;
                }
                if (index < outcome.next)
                {
                    return true; // already stored (a stream asked again)
                }
                if (index != outcome.next)
                {
                    outOfOrder = true;
                    return false;
                }
                if (!task.result(index, std::move(record.picture)))
                {
                    storeFailed = true;
                    return false;
                }
                ++outcome.next;
                retries = 0;
                lost = 0;
                return true;
            },
            task.cancel);
        if (storeFailed)
        {
            return finish(Kind::Failed, "the rendered clip could not be stored");
        }
        if (cancelled() || end.call.cancelled)
        {
            continue;
        }
        if (outOfOrder || end.malformed)
        {
            return finish(Kind::Failed, "worker " + worker + ": the results stream is malformed or out of order");
        }
        if (end.endState == "done")
        {
            if (outcome.next >= total)
            {
                continue; // finish(Done) at the top
            }
            if (++shortDone > 2)
            {
                return finish(Kind::Failed, "worker " + worker + ": the job ended at in-between " + std::to_string(outcome.next) + " of " + std::to_string(total));
            }
            continue;
        }
        if (end.endState == "failed")
        {
            JobStatus status;
            auto const got = client.job(task.key, status);
            return finish(Kind::Failed, "worker " + worker + ": " + (got.ok() && !status.error.empty() ? status.error : std::string("the render failed")));
        }
        if (end.endState == "cancelled")
        {
            // Not by us: the job was deleted or its lease ran out on the worker. Submit it again.
            submitted = false;
            continue;
        }
        if (end.call.status == 404)
        {
            submitted = false;
            continue;
        }
        if (end.call.status == 200)
        {
            // Closed without End: nothing new for 30 s, or the worker stops. Ask again; a stream cut off with no
            // picture counts against the retries.
            if (outcome.next == before && !end.call.error.empty() && !backoff(end.call, "results"))
            {
                if (cancelled())
                {
                    continue;
                }
                return unavailable(end.call, "results");
            }
            continue;
        }
        if (end.call.retryable())
        {
            if (!backoff(end.call, "results"))
            {
                if (cancelled())
                {
                    continue;
                }
                return unavailable(end.call, "results");
            }
            continue;
        }
        return failed("results", end.call);
    }
}
} // namespace replay
