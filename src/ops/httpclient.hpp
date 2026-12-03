#pragma once

// A small blocking HTTP/1.1 client over POSIX sockets, for the render and export workers
// (docs/plans/remote-workers.md §6). Plain HTTP only: workers run on the same LAN or host (decision §11.3), and
// cpprestsdk is linked only with nmos-cpp, not in the CPU and unit-test builds. One request at a time per client;
// bodies with Content-Length, chunked or read to the close; connect and read timeouts; an upload rate cap; a
// cancel flag checked while waiting.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace replay
{
struct HttpUrl
{
    std::string host;
    int port = 80;
    // The path prefix without the trailing '/' ("" for the root).
    std::string base;
};

// "http://host[:port][/base]" → HttpUrl; false and `error` for anything else (https included: not supported).
[[nodiscard]] bool parseHttpUrl(std::string const& url, HttpUrl& out, std::string& error);

struct HttpClientOptions
{
    int connectTimeoutMs = 3000;
    // The longest wait for the next bytes of a response (or for the socket to take more of a request).
    int ioTimeoutMs = 10000;
    // The request body's send rate in bytes a second (0: no cap). The headers are not counted.
    double maxSendBytesPerSecond = 0;
    // Keep the connection for the next request when the server allows it.
    bool keepAlive = false;
};

struct HttpClientResult
{
    // The HTTP status; 0 when no response came (`error` says why).
    int status = 0;
    std::string error;
    // True when the request ended because a timeout ran out, and when it was cancelled.
    bool timedOut = false;
    bool cancelled = false;
    // Header names in lower case.
    std::map<std::string, std::string> headers;
    // The body, unless a body sink took it.
    std::string body;
    // Bytes sent (request line, headers, body) and received (everything).
    std::uint64_t bytesSent = 0;
    std::uint64_t bytesReceived = 0;
    // The body ended as its framing says (Content-Length reached, the last chunk, or the close for a body
    // without either). False: the connection broke or a timeout ran out in the middle.
    bool complete = false;
};

class HttpClient
{
public:
    // Takes each piece of a response body as it arrives; returns false to stop reading (the connection closes).
    using BodySink = std::function<bool(char const* data, std::size_t size)>;

    explicit HttpClient(HttpUrl url, HttpClientOptions options = {});
    ~HttpClient();
    HttpClient(HttpClient const&) = delete;
    HttpClient& operator=(HttpClient const&) = delete;

    // `path` is appended to the URL's base (it starts with '/', and may carry a query). `headers` are sent as
    // given (Host, Content-Length and Connection are added). With `sink`, the body goes there piece by piece
    // instead of into the result. A set `cancel` ends the request within about 100 ms (result.cancelled).
    HttpClientResult request(std::string const& method, std::string const& path, std::vector<std::pair<std::string, std::string>> const& headers = {},
        std::string const& body = {}, BodySink const& sink = {}, std::atomic<bool> const* cancel = nullptr);

    // Closes a kept connection.
    void close();
    [[nodiscard]] HttpUrl const& url() const { return url_; }
    [[nodiscard]] HttpClientOptions const& options() const { return options_; }
    // The status of the response being read: set before its body reaches the sink (0 before a head).
    [[nodiscard]] int responseStatus() const { return responseStatus_; }
    // A header of the response being read (lower-case name), also before its body reaches the sink; empty when absent.
    [[nodiscard]] std::string responseHeader(std::string const& name) const
    {
        auto const it = responseHeaders_.find(name);
        return it == responseHeaders_.end() ? std::string{} : it->second;
    }

private:
    HttpUrl url_;
    HttpClientOptions options_;
    int fd_ = -1;
    int responseStatus_ = 0;
    std::map<std::string, std::string> responseHeaders_;
};

// Decodes a chunked body cut anywhere: each piece of data comes out through `sink` as it is complete.
class ChunkedDecoder
{
public:
    // False when the framing is malformed (error()) or the sink stopped.
    bool feed(char const* data, std::size_t size, HttpClient::BodySink const& sink);
    // The last (empty) chunk and its trailer were read.
    [[nodiscard]] bool done() const { return stage_ == Stage::Done; }
    [[nodiscard]] std::string const& error() const { return error_; }

private:
    enum class Stage
    {
        Size,
        Data,
        DataEnd,
        Trailer,
        Done
    };
    Stage stage_ = Stage::Size;
    std::string line_;
    std::uint64_t left_ = 0;
    std::string error_;
};
} // namespace replay
