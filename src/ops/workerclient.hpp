#pragma once

// The replay's client for one render and export worker (docs/worker-protocol.md): the worker's API calls with the
// bearer token, the source upload at REPLAY_WORKER_MAX_MBPS, and the results stream decoded record by record.
// Blocking; one call at a time per WorkerClient (the health poll and each job have their own). Exports (phase 2)
// download their file with `file` (Range, Digest).

#include "ops/httpclient.hpp"
#include "worker/protocol.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace replay
{
// The outcome of one call to a worker.
struct WorkerCall
{
    // The HTTP status; 0 when no answer came (network error, timeout).
    int status = 0;
    // Why it did not succeed: the worker's `error`, or the transport's.
    std::string error;
    bool timedOut = false;
    bool cancelled = false;
    std::string body;
    [[nodiscard]] bool ok() const { return status >= 200 && status < 300; }
    // Worth trying again (docs/plans/remote-workers.md §6.3): no answer, a timeout, 502, 503 or 504.
    [[nodiscard]] bool retryable() const { return !cancelled && (status == 0 || status == 502 || status == 503 || status == 504); }
    // A short text for the job's error and the log: "HTTP 409: …" or the transport's error.
    [[nodiscard]] std::string describe() const;
};

// How a results stream ended.
struct WorkerStreamEnd
{
    WorkerCall call;
    // The End record's state ("done", "failed", "cancelled"); empty when the stream closed without one.
    std::string endState;
    // The stream's records were malformed.
    bool malformed = false;
};

// How a file download (GET /v1/jobs/{key}/file) ended.
struct WorkerFileAnswer
{
    WorkerCall call;
    // 200: the whole file from byte 0; 206: from `rangeStart` (Content-Range); 416: the range is past the end.
    std::uint64_t rangeStart = 0;
    // The whole file's size (Content-Length of a 200, the total of Content-Range), 0 when not known.
    std::uint64_t totalBytes = 0;
    // `Digest: sha-256=<base64>`: the base64, empty when absent.
    std::string sha256;
    // The body arrived in full.
    bool complete = false;
    // Body bytes handed to the sink.
    std::uint64_t bodyBytes = 0;
    // A 206 whose Content-Range does not start at `from`: nothing was handed to the sink (the caller starts over).
    bool rangeMismatch = false;
};

class WorkerClient
{
public:
    struct Options
    {
        int connectTimeoutMs = 3000;
        // Control calls (status, PUT, missing, DELETE) and the upload.
        int ioTimeoutMs = 10000;
        // A results stream: the worker sends a picture within 30 s or closes; this covers it.
        int streamTimeoutMs = 45000;
        // The upload's rate cap in bytes a second (REPLAY_WORKER_MAX_MBPS; 0: none).
        double maxUploadBytesPerSecond = 0;
    };
    // Bytes moved to and from the worker: `up` true for uploads (worker_bytes_total{direction}).
    using ByteCounter = std::function<void(bool up, std::uint64_t bytes)>;

    WorkerClient(std::string name, HttpUrl url, std::string token, Options options);
    WorkerClient(std::string name, HttpUrl url, std::string token);

    [[nodiscard]] std::string const& name() const { return name_; }
    [[nodiscard]] HttpUrl const& url() const { return url_; }
    void setByteCounter(ByteCounter counter) { counter_ = std::move(counter); }

    // GET /v1/status.
    WorkerCall status(worker::WorkerStatus& out, std::atomic<bool> const* cancel = nullptr);
    // PUT /v1/jobs/{key}: 201 created, 200 the same job again.
    WorkerCall putJob(std::string const& key, worker::JobRequest const& request, worker::JobStatus& out, std::atomic<bool> const* cancel = nullptr);
    WorkerCall job(std::string const& key, worker::JobStatus& out, std::atomic<bool> const* cancel = nullptr);
    WorkerCall missing(std::string const& key, std::vector<std::string>& out, std::atomic<bool> const* cancel = nullptr);
    // POST /v1/jobs/{key}/sources with a framed body (worker::appendFrameRecord), rate-capped.
    WorkerCall postSources(std::string const& key, std::string const& body, std::atomic<bool> const* cancel = nullptr);
    // GET /v1/jobs/{key}/results?from=n: each record to `onRecord` as it arrives (false from it stops the stream)
    // until the End record or the close.
    WorkerStreamEnd results(std::string const& key, std::int64_t from, std::function<bool(worker::FrameRecord&&)> const& onRecord,
        std::atomic<bool> const* cancel = nullptr);
    WorkerCall deleteJob(std::string const& key, std::atomic<bool> const* cancel = nullptr);
    // Takes the body of a file download piece by piece, with the answer's status (200: from byte 0, 206: from the
    // range asked); false stops the download.
    using FileSink = std::function<bool(int status, char const* data, std::size_t size)>;
    // GET /v1/jobs/{key}/file from byte `from` (a `Range: bytes=<from>-` when from > 0): the body of a 200 or a 206
    // to `sink`; an error's body is kept for the error.
    WorkerFileAnswer file(std::string const& key, std::uint64_t from, FileSink const& sink, std::atomic<bool> const* cancel = nullptr);

    // One call: `path` under the URL, with the token; the body as given. For new endpoints (phase 2).
    WorkerCall call(std::string const& method, std::string const& path, std::string const& body, std::string const& contentType, int ioTimeoutMs,
        std::atomic<bool> const* cancel, HttpClient::BodySink const& sink = {}, double maxSendBytesPerSecond = 0);

private:
    std::string name_;
    HttpUrl url_;
    std::string token_;
    Options options_;
    ByteCounter counter_;
};
} // namespace replay
