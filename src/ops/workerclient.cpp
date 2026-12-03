#include "ops/workerclient.hpp"

#include "util/json.hpp"

namespace replay
{
using namespace worker;

std::string WorkerCall::describe() const
{
    if (status == 0)
    {
        return error.empty() ? std::string("no answer") : error;
    }
    return "HTTP " + std::to_string(status) + (error.empty() ? std::string{} : ": " + error);
}

WorkerClient::WorkerClient(std::string name, HttpUrl url, std::string token, Options options)
    : name_(std::move(name))
    , url_(std::move(url))
    , token_(std::move(token))
    , options_(options)
{
}

WorkerClient::WorkerClient(std::string name, HttpUrl url, std::string token)
    : WorkerClient(std::move(name), std::move(url), std::move(token), Options{})
{
}

WorkerCall WorkerClient::call(std::string const& method, std::string const& path, std::string const& body, std::string const& contentType, int ioTimeoutMs,
    std::atomic<bool> const* cancel, HttpClient::BodySink const& sink, double maxSendBytesPerSecond)
{
    HttpClientOptions options;
    options.connectTimeoutMs = options_.connectTimeoutMs;
    options.ioTimeoutMs = ioTimeoutMs;
    options.maxSendBytesPerSecond = maxSendBytesPerSecond;
    HttpClient client(url_, options);
    std::vector<std::pair<std::string, std::string>> headers{{"Authorization", "Bearer " + token_}};
    if (!contentType.empty())
    {
        headers.emplace_back("Content-Type", contentType);
    }
    auto const result = client.request(method, path, headers, body, sink, cancel);
    if (counter_)
    {
        if (result.bytesSent > 0)
        {
            counter_(true, result.bytesSent);
        }
        if (result.bytesReceived > 0)
        {
            counter_(false, result.bytesReceived);
        }
    }
    WorkerCall out;
    out.status = result.status;
    out.timedOut = result.timedOut;
    out.cancelled = result.cancelled;
    out.body = result.body;
    if (result.status == 0 || !result.complete)
    {
        // No answer, or one cut off: as no answer (retried).
        out.status = result.status != 0 && !sink ? 0 : result.status;
        out.error = result.error.empty() ? std::string("the answer was cut off") : result.error;
        return out;
    }
    if (!out.ok())
    {
        Json json;
        if (parseJson(result.body, json) && json.kind == Json::Kind::Object)
        {
            if (auto const* error = json.get("error"); error != nullptr && error->kind == Json::Kind::String)
            {
                out.error = error->text;
            }
        }
        if (out.error.empty())
        {
            out.error = result.body.substr(0, 200);
        }
    }
    return out;
}

WorkerCall WorkerClient::status(WorkerStatus& out, std::atomic<bool> const* cancel)
{
    auto result = call("GET", "/v1/status", {}, {}, options_.ioTimeoutMs, cancel);
    std::string error;
    if (result.ok() && !WorkerStatus::fromJson(result.body, out, error))
    {
        result.status = 0;
        result.error = "an invalid status: " + error;
    }
    return result;
}

WorkerCall WorkerClient::putJob(std::string const& key, JobRequest const& request, JobStatus& out, std::atomic<bool> const* cancel)
{
    auto result = call("PUT", "/v1/jobs/" + key, request.toJson(), "application/json", options_.ioTimeoutMs, cancel);
    std::string error;
    if (result.ok() && !JobStatus::fromJson(result.body, out, error))
    {
        result.status = 0;
        result.error = "an invalid job status: " + error;
    }
    return result;
}

WorkerCall WorkerClient::job(std::string const& key, JobStatus& out, std::atomic<bool> const* cancel)
{
    auto result = call("GET", "/v1/jobs/" + key, {}, {}, options_.ioTimeoutMs, cancel);
    std::string error;
    if (result.ok() && !JobStatus::fromJson(result.body, out, error))
    {
        result.status = 0;
        result.error = "an invalid job status: " + error;
    }
    return result;
}

WorkerCall WorkerClient::missing(std::string const& key, std::vector<std::string>& out, std::atomic<bool> const* cancel)
{
    auto result = call("GET", "/v1/jobs/" + key + "/missing", {}, {}, options_.ioTimeoutMs, cancel);
    if (!result.ok())
    {
        return result;
    }
    Json json;
    Json const* list = nullptr;
    if (!parseJson(result.body, json) || (list = json.get("missing")) == nullptr || list->kind != Json::Kind::Array)
    {
        result.status = 0;
        result.error = "an invalid missing list";
        return result;
    }
    out.clear();
    for (auto const& item : list->items)
    {
        out.push_back(item.text);
    }
    return result;
}

WorkerCall WorkerClient::postSources(std::string const& key, std::string const& body, std::atomic<bool> const* cancel)
{
    return call("POST", "/v1/jobs/" + key + "/sources", body, kFramesContentType, options_.ioTimeoutMs, cancel, {}, options_.maxUploadBytesPerSecond);
}

WorkerStreamEnd WorkerClient::results(std::string const& key, std::int64_t from, std::function<bool(FrameRecord&&)> const& onRecord, std::atomic<bool> const* cancel)
{
    WorkerStreamEnd end;
    FrameRecordDecoder decoder;
    std::vector<FrameRecord> records;
    bool stopped = false;
    // Only a 200's body is records; an error's body is JSON (kept for the error).
    bool records200 = false;
    std::string errorBody;
    auto sink = [&](char const* data, std::size_t size) {
        if (!records200)
        {
            errorBody.append(data, size);
            return errorBody.size() < 64 * 1024;
        }
        if (!end.endState.empty())
        {
            return true; // nothing comes after End; ignored
        }
        records.clear();
        if (!decoder.feed(data, size, records))
        {
            end.malformed = true;
            return false;
        }
        for (auto& record : records)
        {
            if (record.kind == RecordKind::End)
            {
                end.endState = record.key;
                break;
            }
            if (!onRecord(std::move(record)))
            {
                stopped = true;
                return false;
            }
        }
        return true;
    };
    HttpClientOptions options;
    options.connectTimeoutMs = options_.connectTimeoutMs;
    options.ioTimeoutMs = options_.streamTimeoutMs;
    HttpClient client(url_, options);
    std::vector<std::pair<std::string, std::string>> headers{{"Authorization", "Bearer " + token_}};
    auto const path = "/v1/jobs/" + key + "/results?from=" + std::to_string(from);
    auto const result = client.request("GET", path, headers, {},
        [&](char const* data, std::size_t size) {
            records200 = client.responseStatus() == 200;
            return sink(data, size);
        },
        cancel);
    if (counter_ && result.bytesReceived > 0)
    {
        counter_(false, result.bytesReceived);
    }
    if (counter_ && result.bytesSent > 0)
    {
        counter_(true, result.bytesSent);
    }
    end.call.status = result.status;
    end.call.timedOut = result.timedOut;
    end.call.cancelled = result.cancelled;
    if (result.status != 200)
    {
        if (result.status != 0)
        {
            Json json;
            if (parseJson(errorBody, json) && json.kind == Json::Kind::Object && json.get("error") != nullptr)
            {
                end.call.error = json.get("error")->text;
            }
        }
        else
        {
            end.call.error = result.error;
        }
        return end;
    }
    if (end.malformed)
    {
        end.call.error = "a malformed results stream: " + decoder.error();
        return end;
    }
    if (stopped)
    {
        end.call.error = "stopped";
        return end;
    }
    if (end.endState.empty() && !result.complete)
    {
        // Cut off: as a stream that closed without End (the caller asks again).
        end.call.error = result.error;
    }
    return end;
}

WorkerCall WorkerClient::deleteJob(std::string const& key, std::atomic<bool> const* cancel)
{
    return call("DELETE", "/v1/jobs/" + key, {}, {}, options_.ioTimeoutMs, cancel);
}
} // namespace replay
