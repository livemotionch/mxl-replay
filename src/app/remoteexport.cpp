#include "app/remoteexport.hpp"

#include "util/logging.hpp"
#include "util/sha256.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <thread>
#include <utility>

namespace replay
{
using namespace worker;

namespace
{
// Waits `ms`, in short slices so a cancel is seen; false when cancelled.
bool sleepFor(int ms, std::atomic<bool> const* cancel)
{
    auto const until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until)
    {
        if (cancel != nullptr && cancel->load())
        {
            return false;
        }
        std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(until - std::chrono::steady_clock::now(), std::chrono::milliseconds(50)));
    }
    return cancel == nullptr || !cancel->load();
}

std::uint64_t sizeOf(std::string const& path)
{
    std::error_code ec;
    auto const size = std::filesystem::file_size(path, ec);
    return ec ? 0 : static_cast<std::uint64_t>(size);
}
} // namespace

RemoteExportOutcome runRemoteExport(WorkerClient& client, RemoteExportTask const& task)
{
    using Kind = RemoteExportOutcome::Kind;
    auto const& worker = client.name();
    auto const total = static_cast<std::int64_t>(task.spec.frames.size());
    RemoteExportOutcome outcome;
    auto cancelled = [&] { return task.cancel != nullptr && task.cancel->load(); };
    auto setPhase = [&](char const* phase) {
        if (task.phase)
        {
            task.phase(phase);
        }
    };
    auto removePart = [&] {
        std::error_code ec;
        std::filesystem::remove(task.partPath, ec);
    };
    // Every ending but "no room here" deletes the job on the worker (without the cancel flag, which may be what
    // ended it); every ending but Done removes the partial download.
    auto finish = [&](Kind kind, std::string error = {}, bool keepOnWorker = false) {
        outcome.kind = kind;
        outcome.error = std::move(error);
        outcome.keptOnWorker = keepOnWorker;
        if (kind != Kind::Done)
        {
            removePart();
        }
        if (!keepOnWorker)
        {
            auto const deleted = client.deleteJob(task.key);
            if (!deleted.ok() && deleted.status != 404)
            {
                logInfo("worker_delete_failed", {{"worker", worker}, {"job", task.key}, {"error", deleted.describe()}});
            }
        }
        return outcome;
    };
    auto failed = [&](std::string const& what, WorkerCall const& call) { return finish(Kind::Failed, "worker " + worker + ": " + what + ": " + call.describe()); };
    std::size_t retries = 0;
    auto backoff = [&](WorkerCall const& call, char const* what) {
        if (retries >= task.backoffMs.size())
        {
            return false;
        }
        auto const wait = task.backoffMs[retries++];
        logWarn("worker_retry", {{"worker", worker}, {"job", task.key}, {"call", what}, {"error", call.describe()}, {"attempt", std::to_string(retries)},
                                    {"wait_ms", std::to_string(wait)}});
        return sleepFor(wait, task.cancel);
    };
    auto unavailable = [&](WorkerCall const& call, char const* what) {
        return finish(Kind::Unavailable, "worker " + worker + " unavailable (" + what + ": " + call.describe() + ")");
    };
    bool submitted = false;
    bool everSubmitted = false;
    // Submissions in a row that the worker lost before it finished (it restarts again and again).
    int lost = 0;
    int digestFailures = 0;
    std::int64_t lastReady = -1;
    while (true)
    {
        if (cancelled())
        {
            return finish(Kind::Cancelled, "cancelled");
        }
        if (!submitted)
        {
            if (lost > 3)
            {
                return finish(Kind::Unavailable, "worker " + worker + " keeps losing the job");
            }
            setPhase("sending");
            JobRequest request;
            request.kind = JobKind::Export;
            request.exports = task.spec;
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
                // 400, 401, 409: a configuration or a version problem, not retried.
                return failed("submit", put);
            }
            submitted = true;
            lastReady = -1;
            ++lost;
            if (std::exchange(everSubmitted, true))
            {
                ++outcome.resubmits;
                logInfo("worker_job_resubmitted", {{"worker", worker}, {"job", task.key}, {"kind", "export"}});
                // Whatever was fetched belongs to the job that is gone (a new encode may differ, e.g. NVENC or x264).
                removePart();
            }
        }
        JobStatus status;
        auto const asked = client.job(task.key, status, task.cancel);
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
                if (!backoff(asked, "status"))
                {
                    if (cancelled())
                    {
                        continue;
                    }
                    return unavailable(asked, "status");
                }
                continue;
            }
            return failed("status", asked);
        }
        if (!status.encoder.empty() && status.encoder != outcome.encoder)
        {
            outcome.encoder = status.encoder;
            if (task.encoder)
            {
                task.encoder(outcome.encoder);
            }
        }
        if (status.state == "failed")
        {
            return finish(Kind::Failed, "worker " + worker + ": " + (status.error.empty() ? std::string("the export failed") : status.error));
        }
        if (status.state == "cancelled")
        {
            // Not by us: its lease ran out on the worker. Submit it again.
            submitted = false;
            continue;
        }
        if (status.state == "waiting")
        {
            // The sources the worker still lacks (all at first; after a broken upload the rest).
            std::vector<std::string> missing;
            auto const listed = client.missing(task.key, missing, task.cancel);
            if (listed.cancelled)
            {
                continue;
            }
            if (listed.status == 404)
            {
                submitted = false;
                continue;
            }
            if (!listed.ok())
            {
                if (listed.retryable())
                {
                    if (!backoff(listed, "missing"))
                    {
                        if (cancelled())
                        {
                            continue;
                        }
                        return unavailable(listed, "missing");
                    }
                    continue;
                }
                return failed("missing", listed);
            }
            if (missing.empty())
            {
                // Every source is there; the worker queues it in a moment.
                if (!sleepFor(task.pollMs, task.cancel))
                {
                    continue;
                }
                continue;
            }
            setPhase("sending");
            std::string body;
            WorkerCall posted;
            posted.status = 200;
            bool sent = true;
            for (std::size_t i = 0; i < missing.size() && sent; ++i)
            {
                if (cancelled())
                {
                    break;
                }
                auto const& key = missing[i];
                if (auto const frame = exportAudioFrame(key))
                {
                    std::vector<float> samples;
                    if (!task.audio || !task.audio(*frame, samples))
                    {
                        return finish(Kind::Failed, "the audio of frame " + std::to_string(*frame) + " cannot be read");
                    }
                    appendExportAudioRecord(body, *frame, samples);
                }
                else
                {
                    std::vector<std::uint8_t> picture;
                    if (!task.source(key, picture) || picture.empty())
                    {
                        return finish(Kind::Failed, "the source " + key + " cannot be read");
                    }
                    appendExportPictureRecord(body, key, picture);
                }
                if (body.size() >= task.uploadBatchBytes || i + 1 == missing.size())
                {
                    posted = client.postSources(task.key, body, task.cancel);
                    body.clear();
                    sent = posted.ok();
                    if (sent)
                    {
                        retries = 0;
                    }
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
            continue;
        }
        if (status.state != "done")
        {
            // queued or running.
            setPhase("encoding");
            if (status.resultsReady != lastReady)
            {
                if (status.resultsReady > lastReady && lastReady >= 0)
                {
                    retries = 0;
                    lost = 0;
                }
                lastReady = status.resultsReady;
                if (task.progress)
                {
                    task.progress(status.resultsReady, status.resultsTotal > 0 ? status.resultsTotal : total);
                }
            }
            (void)sleepFor(task.pollMs, task.cancel);
            continue;
        }

        // Done on the worker: the file is there with its size and digest.
        lost = 0;
        if (task.progress)
        {
            task.progress(total, total);
        }
        auto const fileBytes = static_cast<std::uint64_t>(std::max<std::int64_t>(0, status.fileBytes));
        if (fileBytes == 0 || status.fileSha256.empty())
        {
            return finish(Kind::Failed, "worker " + worker + ": the export is done but has no file size or digest");
        }
        if (task.admit)
        {
            auto const have = sizeOf(task.partPath);
            auto const reason = task.admit(fileBytes > have ? fileBytes - have : 0);
            if (!reason.empty())
            {
                logWarn("export_no_room", {{"worker", worker}, {"job", task.key}, {"bytes", std::to_string(fileBytes)}, {"error", reason}});
                return finish(Kind::Failed, reason, true);
            }
        }
        setPhase("fetching");
        auto have = sizeOf(task.partPath);
        if (have > fileBytes)
        {
            removePart();
            have = 0;
        }
        if (have < fileBytes)
        {
            if (have > 0)
            {
                ++outcome.resumes;
                logInfo("export_download_resumed", {{"worker", worker}, {"job", task.key}, {"from", std::to_string(have)}, {"bytes", std::to_string(fileBytes)}});
            }
            std::FILE* out = nullptr;
            std::string writeError;
            auto const answer = client.file(
                task.key, have,
                [&](int code, char const* data, std::size_t size) {
                    if (out == nullptr)
                    {
                        // A 200 is the whole file again: start over; a 206 continues the part.
                        out = std::fopen(task.partPath.c_str(), code == 206 ? "ab" : "wb");
                        if (out == nullptr)
                        {
                            writeError = std::strerror(errno);
                            return false;
                        }
                    }
                    if (std::fwrite(data, 1, size, out) != size)
                    {
                        writeError = std::strerror(errno);
                        return false;
                    }
                    return true;
                },
                task.cancel);
            if (out != nullptr && std::fclose(out) != 0 && writeError.empty())
            {
                writeError = std::strerror(errno);
            }
            if (!writeError.empty())
            {
                return finish(Kind::Failed, "the export cannot be written to " + task.partPath + ": " + writeError, true);
            }
            if (answer.call.cancelled || cancelled())
            {
                continue;
            }
            if (answer.call.status == 404)
            {
                // The job is gone (the worker restarted, or the file expired): export it again.
                removePart();
                submitted = false;
                continue;
            }
            if (answer.call.status == 416)
            {
                removePart();
                continue;
            }
            if (answer.rangeMismatch)
            {
                // Not the bytes after the part: the part is dropped and the file fetched from its start.
                logWarn("export_download_range", {{"worker", worker}, {"job", task.key}, {"error", answer.call.error}});
                removePart();
                continue;
            }
            if (answer.call.status == 200 || answer.call.status == 206)
            {
                if (!answer.complete)
                {
                    // Cut off: ask again from where it stopped (Range). Bytes that came count as progress.
                    if (answer.bodyBytes > 0)
                    {
                        retries = 0;
                        logWarn("export_download_cut", {{"worker", worker}, {"job", task.key}, {"at", std::to_string(sizeOf(task.partPath))},
                                                           {"error", answer.call.error}});
                        continue;
                    }
                    if (!backoff(answer.call, "file"))
                    {
                        if (cancelled())
                        {
                            continue;
                        }
                        return unavailable(answer.call, "file");
                    }
                    continue;
                }
                if (!answer.sha256.empty() && answer.sha256 != status.fileSha256)
                {
                    return finish(Kind::Failed, "worker " + worker + ": the file's Digest does not match its job status");
                }
            }
            else if (answer.call.retryable())
            {
                if (!backoff(answer.call, "file"))
                {
                    if (cancelled())
                    {
                        continue;
                    }
                    return unavailable(answer.call, "file");
                }
                continue;
            }
            else
            {
                return failed("file", answer.call);
            }
        }
        // The whole file is here: its size and SHA-256 must match.
        std::string digest;
        std::uint64_t got = 0;
        if (!sha256File(task.partPath, digest, &got) || got != fileBytes || digest != status.fileSha256)
        {
            removePart();
            if (++digestFailures > 1)
            {
                return finish(Kind::Failed, "worker " + worker + ": the downloaded file does not match its size and SHA-256 (" + std::to_string(got) + " of " +
                                                std::to_string(fileBytes) + " bytes)");
            }
            logWarn("export_digest_mismatch", {{"worker", worker}, {"job", task.key}, {"bytes", std::to_string(got)}, {"expected", std::to_string(fileBytes)}});
            continue;
        }
        std::error_code ec;
        std::filesystem::rename(task.partPath, task.finalPath, ec);
        if (ec)
        {
            return finish(Kind::Failed, "the export cannot be renamed to " + task.finalPath + ": " + ec.message(), true);
        }
        outcome.bytes = fileBytes;
        return finish(Kind::Done);
    }
}
} // namespace replay
