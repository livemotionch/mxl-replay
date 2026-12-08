#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace replay
{
struct HttpRequest
{
    std::string method;
    std::string path;
    std::string query;
    std::string body;
    std::map<std::string, std::string> headers;
    // A body that went to a file (HttpBodyFiles): `body` is empty, the file is removed after the handler.
    std::string bodyPath;
};

struct HttpResponse
{
    int status = 200;
    std::string contentType = "text/plain; charset=utf-8";
    std::string body;
    // Sent as Cache-Control when not empty.
    std::string cacheControl;
    // More header lines (the widget routes' CSP, CORS).
    std::vector<std::pair<std::string, std::string>> headers;
    bool websocket = false;
    // With `websocket`: after the 101 the socket is handed over (taken out of the server, not closed) with the bytes
    // that came after the request (the sync hub, SPECIFICATION.md §14.3). Unset: the server keeps it for broadcast().
    std::function<void(int fd, std::string leftover)> upgrade;
    // Called once the answer is written (the import's 4006 to the sync connections, SPECIFICATION.md §14.12).
    std::function<void()> written;
    // A file sent as the body (a download): streamed from disk on a thread of its own, so a large one does not hold
    // the server; `body` is ignored. Content-Length is the file's size.
    std::string filePath;
    // With filePath: only `fileLength` bytes from `fileOffset` (a Range answer; the handler sets status 206 and
    // Content-Range). Content-Length is then fileLength. Unset: the whole file.
    std::uint64_t fileOffset = 0;
    std::optional<std::uint64_t> fileLength;
    // A body produced while it is sent (the worker's result stream): `stream` runs on a thread of its own and calls
    // `write` with each piece, sent with Transfer-Encoding: chunked; the body ends when it returns. `write` returns
    // false once the client is gone (or stopped reading for 30 s). `body` and `filePath` are ignored.
    using StreamWriter = std::function<bool(char const* data, std::size_t size)>;
    std::function<void(StreamWriter const& write)> stream;
};

using HttpHandler = std::function<HttpResponse(HttpRequest const&)>;

// Requests whose body is written to a file in `directory` as it arrives, instead of memory (1.8.2:
// uploads). Their handler runs on a thread of its own, so the other requests are answered meanwhile.
// Such a request needs a Content-Length (else 411). `admit` may refuse it from its headers and length
// (a response, e.g. 413 or 507); more than `maxActive` at a time (0: no limit) get 409. A refused body
// is read and dropped, then answered, unless the client sent `Expect: 100-continue` (answered at once).
// A body that stops arriving for `stallSeconds` (0: never) is dropped with its file.
struct HttpBodyFiles
{
    std::function<bool(std::string const& method, std::string const& path)> match;
    std::string directory;
    std::function<std::optional<HttpResponse>(HttpRequest const& request, std::uint64_t length)> admit;
    std::size_t maxActive = 0;
    int stallSeconds = 30;
    // Called on the server thread when a body is accepted and starts to arrive (`length` bytes), and when one
    // is answered without the handler (`status` 400, 409, 411, the admit's answer, 500 when it cannot be
    // written) or dropped (`status` 0: it stopped arriving).
    std::function<void(HttpRequest const& request, std::uint64_t length)> started;
    std::function<void(HttpRequest const& request, std::uint64_t length, int status, std::string const& reason)> failed;
    // Requests whose body goes to memory (not matched above), checked from their headers before the body is read:
    // longer than `maxMemoryBody` bytes (0: no limit) is 413, and `screen` may refuse one (e.g. 401 without a
    // token). A refused body is read and dropped as a refused body file's (or answered at once on Expect:
    // 100-continue); `failed` is not called for these. Unset: as before (the replay).
    std::uint64_t maxMemoryBody = 0;
    std::function<std::optional<HttpResponse>(HttpRequest const& request)> screen;
    // The answer of a refusal the server makes itself (400 bad length, 409 busy, 411 chunked, 413 too long); unset: the
    // plain {"error": message}.
    std::function<HttpResponse(HttpRequest const& request, int status, std::string const& message)> refusal;
};

[[nodiscard]] int httpGetStatus(std::string const& host, int port, std::string const& path, int timeoutMs);

class HttpServer
{
public:
    HttpServer();
    ~HttpServer();
    HttpServer(HttpServer const&) = delete;
    HttpServer& operator=(HttpServer const&) = delete;

    void start(int port, HttpHandler handler, HttpBodyFiles bodyFiles = {});
    void stop();
    [[nodiscard]] int port() const;
    void broadcast(std::string const& text);

private:
    struct Impl;
    Impl* impl_ = nullptr;
};
} // namespace replay
