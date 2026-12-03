#include "ops/httpclient.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>

namespace replay
{
namespace
{
using Clock = std::chrono::steady_clock;

std::string lower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

std::string trim(std::string const& text)
{
    auto const first = text.find_first_not_of(" \t");
    if (first == std::string::npos)
    {
        return {};
    }
    auto const last = text.find_last_not_of(" \t");
    return text.substr(first, last - first + 1);
}

bool cancelledNow(std::atomic<bool> const* cancel)
{
    return cancel != nullptr && cancel->load();
}

// Waits until `fd` is ready for `events`, up to `timeoutMs`, in 100 ms slices so a cancel is seen.
// 1 ready, 0 timed out, -1 error, -2 cancelled.
int waitFd(int fd, short events, int timeoutMs, std::atomic<bool> const* cancel)
{
    auto const until = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (true)
    {
        if (cancelledNow(cancel))
        {
            return -2;
        }
        auto const left = std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now()).count();
        if (left <= 0)
        {
            return 0;
        }
        pollfd p{fd, events, 0};
        int const ready = ::poll(&p, 1, static_cast<int>(std::min<long long>(left, 100)));
        if (ready < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return -1;
        }
        if (ready > 0)
        {
            return 1;
        }
    }
}

int connectTo(HttpUrl const& url, int timeoutMs, std::atomic<bool> const* cancel, std::string& error, bool& timedOut)
{
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    auto const port = std::to_string(url.port);
    int const rc = ::getaddrinfo(url.host.c_str(), port.c_str(), &hints, &found);
    if (rc != 0 || found == nullptr)
    {
        error = "cannot resolve " + url.host + ": " + ::gai_strerror(rc);
        return -1;
    }
    int fd = -1;
    for (auto* at = found; at != nullptr; at = at->ai_next)
    {
        fd = ::socket(at->ai_family, at->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, at->ai_protocol);
        if (fd < 0)
        {
            continue;
        }
        if (::connect(fd, at->ai_addr, at->ai_addrlen) == 0)
        {
            break;
        }
        if (errno == EINPROGRESS)
        {
            int const ready = waitFd(fd, POLLOUT, timeoutMs, cancel);
            int soError = 0;
            socklen_t len = sizeof(soError);
            if (ready == 1 && ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soError, &len) == 0 && soError == 0)
            {
                break;
            }
            if (ready == 0)
            {
                timedOut = true;
                error = "connect to " + url.host + ":" + port + " timed out";
            }
            else if (ready == -2)
            {
                error = "cancelled";
            }
            else
            {
                error = "connect to " + url.host + ":" + port + ": " + std::strerror(soError != 0 ? soError : errno);
            }
        }
        else
        {
            error = "connect to " + url.host + ":" + port + ": " + std::strerror(errno);
        }
        ::close(fd);
        fd = -1;
        if (cancelledNow(cancel))
        {
            break;
        }
    }
    ::freeaddrinfo(found);
    if (fd >= 0)
    {
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        error.clear();
        timedOut = false;
    }
    return fd;
}
} // namespace

bool parseHttpUrl(std::string const& url, HttpUrl& out, std::string& error)
{
    std::string const scheme = "http://";
    if (lower(url.substr(0, 8)) == "https://")
    {
        error = "https is not supported (workers are reached over plain HTTP on the LAN or host)";
        return false;
    }
    if (lower(url.substr(0, scheme.size())) != scheme)
    {
        error = "the URL must start with http://";
        return false;
    }
    auto rest = url.substr(scheme.size());
    auto const slash = rest.find('/');
    auto authority = rest.substr(0, slash);
    auto base = slash == std::string::npos ? std::string{} : rest.substr(slash);
    while (!base.empty() && base.back() == '/')
    {
        base.pop_back();
    }
    if (authority.empty() || authority.find('@') != std::string::npos || base.find_first_of("?# ") != std::string::npos)
    {
        error = "the URL needs a host, and no user, query or fragment";
        return false;
    }
    HttpUrl parsed;
    std::string portText;
    if (authority.front() == '[')
    {
        auto const close = authority.find(']');
        if (close == std::string::npos)
        {
            error = "an IPv6 host needs its closing ]";
            return false;
        }
        parsed.host = authority.substr(1, close - 1);
        if (close + 1 < authority.size())
        {
            if (authority[close + 1] != ':')
            {
                error = "the URL's host is malformed";
                return false;
            }
            portText = authority.substr(close + 2);
        }
    }
    else
    {
        auto const colon = authority.find(':');
        parsed.host = authority.substr(0, colon);
        if (colon != std::string::npos)
        {
            portText = authority.substr(colon + 1);
        }
    }
    if (parsed.host.empty() || parsed.host.find_first_of(" \t") != std::string::npos)
    {
        error = "the URL needs a host";
        return false;
    }
    if (!portText.empty() || authority.back() == ':')
    {
        if (portText.empty() || portText.size() > 5 || portText.find_first_not_of("0123456789") != std::string::npos)
        {
            error = "the URL's port must be 1 to 65535";
            return false;
        }
        parsed.port = std::stoi(portText);
        if (parsed.port < 1 || parsed.port > 65535)
        {
            error = "the URL's port must be 1 to 65535";
            return false;
        }
    }
    parsed.base = base;
    out = parsed;
    return true;
}

bool ChunkedDecoder::feed(char const* data, std::size_t size, HttpClient::BodySink const& sink)
{
    std::size_t at = 0;
    while (at < size && stage_ != Stage::Done)
    {
        switch (stage_)
        {
        case Stage::Size:
        case Stage::DataEnd:
        case Stage::Trailer:
        {
            char const c = data[at++];
            if (c != '\n')
            {
                line_ += c;
                if (line_.size() > 4096)
                {
                    error_ = "a chunk line is too long";
                    return false;
                }
                continue;
            }
            if (!line_.empty() && line_.back() == '\r')
            {
                line_.pop_back();
            }
            auto const line = std::move(line_);
            line_.clear();
            if (stage_ == Stage::DataEnd)
            {
                if (!line.empty())
                {
                    error_ = "a chunk does not end with CRLF";
                    return false;
                }
                stage_ = Stage::Size;
                continue;
            }
            if (stage_ == Stage::Trailer)
            {
                if (line.empty())
                {
                    stage_ = Stage::Done;
                }
                continue;
            }
            auto const hex = trim(line.substr(0, line.find(';')));
            if (hex.empty() || hex.size() > 15 || hex.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
            {
                error_ = "a chunk size is malformed";
                return false;
            }
            left_ = std::stoull(hex, nullptr, 16);
            stage_ = left_ == 0 ? Stage::Trailer : Stage::Data;
            break;
        }
        case Stage::Data:
        {
            auto const take = static_cast<std::size_t>(std::min<std::uint64_t>(left_, size - at));
            if (sink && !sink(data + at, take))
            {
                error_ = "stopped";
                return false;
            }
            at += take;
            left_ -= take;
            if (left_ == 0)
            {
                stage_ = Stage::DataEnd;
            }
            break;
        }
        case Stage::Done:
            break;
        }
    }
    return true;
}

HttpClient::HttpClient(HttpUrl url, HttpClientOptions options)
    : url_(std::move(url))
    , options_(options)
{
}

HttpClient::~HttpClient()
{
    close();
}

void HttpClient::close()
{
    if (fd_ >= 0)
    {
        ::close(fd_);
        fd_ = -1;
    }
}

HttpClientResult HttpClient::request(std::string const& method, std::string const& path, std::vector<std::pair<std::string, std::string>> const& headers,
    std::string const& body, BodySink const& sink, std::atomic<bool> const* cancel)
{
    HttpClientResult result;
    responseStatus_ = 0;
    responseHeaders_.clear();
    bool const reused = fd_ >= 0;
    if (fd_ < 0)
    {
        fd_ = connectTo(url_, options_.connectTimeoutMs, cancel, result.error, result.timedOut);
        if (fd_ < 0)
        {
            result.cancelled = cancelledNow(cancel);
            return result;
        }
    }
    auto fail = [&](std::string why, bool timedOut = false) {
        close();
        result.error = std::move(why);
        result.timedOut = timedOut;
        result.cancelled = cancelledNow(cancel);
        if (result.cancelled)
        {
            result.error = "cancelled";
        }
        return result;
    };
    std::string head = method + " " + url_.base + path + " HTTP/1.1\r\nHost: " + url_.host +
                       (url_.port != 80 ? ":" + std::to_string(url_.port) : std::string{}) + "\r\n";
    for (auto const& [name, value] : headers)
    {
        head += name + ": " + value + "\r\n";
    }
    if (!body.empty() || method == "POST" || method == "PUT")
    {
        head += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    head += std::string("Connection: ") + (options_.keepAlive ? "keep-alive" : "close") + "\r\n\r\n";

    // ------------------------------------------------------------------------------------------------- send
    auto sendAll = [&](char const* data, std::size_t size, bool paced, std::uint64_t& paceSent, Clock::time_point paceStart) -> bool {
        std::size_t done = 0;
        while (done < size)
        {
            std::size_t piece = size - done;
            if (paced)
            {
                piece = std::min<std::size_t>(piece, 64 * 1024);
                // Not ahead of the cap: wait until this piece's turn.
                auto const due = paceStart + std::chrono::duration_cast<Clock::duration>(
                                                 std::chrono::duration<double>(static_cast<double>(paceSent) / options_.maxSendBytesPerSecond));
                while (Clock::now() < due)
                {
                    if (cancelledNow(cancel))
                    {
                        return false;
                    }
                    std::this_thread::sleep_for(std::min<Clock::duration>(due - Clock::now(), std::chrono::milliseconds(100)));
                }
            }
            ssize_t const n = ::send(fd_, data + done, piece, MSG_NOSIGNAL);
            if (n > 0)
            {
                done += static_cast<std::size_t>(n);
                result.bytesSent += static_cast<std::uint64_t>(n);
                if (paced)
                {
                    paceSent += static_cast<std::uint64_t>(n);
                }
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            {
                int const ready = waitFd(fd_, POLLOUT, options_.ioTimeoutMs, cancel);
                if (ready == 1)
                {
                    continue;
                }
                result.timedOut = ready == 0;
                result.error = ready == 0 ? "send timed out" : ready == -2 ? "cancelled" : "send failed";
                return false;
            }
            result.error = std::string("send failed: ") + std::strerror(errno);
            return false;
        }
        return true;
    };
    std::uint64_t paceSent = 0;
    auto const paceStart = Clock::now();
    if (!sendAll(head.data(), head.size(), false, paceSent, paceStart) ||
        !sendAll(body.data(), body.size(), options_.maxSendBytesPerSecond > 0, paceSent, paceStart))
    {
        auto const why = result.error;
        auto const timedOut = result.timedOut;
        if (reused && result.bytesSent == 0 && !cancelledNow(cancel))
        {
            // The kept connection was closed by the server meanwhile: once more on a new one.
            close();
            return request(method, path, headers, body, sink, cancel);
        }
        return fail(why, timedOut);
    }

    // ---------------------------------------------------------------------------------------------- receive
    char buffer[64 * 1024];
    std::string pending;
    // Reads more into `pending`. 1 data, 0 the peer closed, -1 error or timeout (result set).
    auto readMore = [&]() -> int {
        while (true)
        {
            ssize_t const n = ::recv(fd_, buffer, sizeof(buffer), 0);
            if (n > 0)
            {
                result.bytesReceived += static_cast<std::uint64_t>(n);
                pending.append(buffer, static_cast<std::size_t>(n));
                return 1;
            }
            if (n == 0)
            {
                return 0;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            {
                int const ready = waitFd(fd_, POLLIN, options_.ioTimeoutMs, cancel);
                if (ready == 1)
                {
                    continue;
                }
                result.timedOut = ready == 0;
                result.error = ready == 0 ? "no answer for " + std::to_string(options_.ioTimeoutMs) + " ms" : ready == -2 ? "cancelled" : "receive failed";
                return -1;
            }
            result.error = std::string("receive failed: ") + std::strerror(errno);
            return -1;
        }
    };
    std::size_t headEnd = std::string::npos;
    while (true)
    {
        while ((headEnd = pending.find("\r\n\r\n")) == std::string::npos)
        {
            if (pending.size() > 64 * 1024)
            {
                return fail("the response headers are too long");
            }
            int const got = readMore();
            if (got <= 0)
            {
                if (got == 0 && reused && result.bytesReceived == 0 && !cancelledNow(cancel))
                {
                    close();
                    return request(method, path, headers, body, sink, cancel);
                }
                return fail(got == 0 ? "the connection closed before an answer" : result.error, result.timedOut);
            }
        }
        auto const statusLine = pending.substr(0, pending.find("\r\n"));
        if (statusLine.rfind("HTTP/1.", 0) != 0 || statusLine.size() < 12)
        {
            return fail("not an HTTP response");
        }
        result.status = std::atoi(statusLine.c_str() + 9);
        result.headers.clear();
        std::size_t at = statusLine.size() + 2;
        while (at < headEnd)
        {
            auto const eol = pending.find("\r\n", at);
            auto const line = pending.substr(at, eol - at);
            at = eol + 2;
            auto const colon = line.find(':');
            if (colon != std::string::npos)
            {
                result.headers[lower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
            }
        }
        pending.erase(0, headEnd + 4);
        if (result.status >= 100 && result.status < 200)
        {
            continue; // 100 Continue and the like: the real answer follows
        }
        break;
    }
    responseStatus_ = result.status;
    responseHeaders_ = result.headers;
    auto header = [&](char const* name) {
        auto const it = result.headers.find(name);
        return it == result.headers.end() ? std::string{} : it->second;
    };
    auto deliver = [&](char const* data, std::size_t size) {
        if (sink)
        {
            return sink(data, size);
        }
        result.body.append(data, size);
        return true;
    };
    bool const serverCloses = lower(header("connection")) == "close";
    bool keep = options_.keepAlive && !serverCloses;
    if (method == "HEAD" || result.status == 204 || result.status == 304)
    {
        result.complete = true;
    }
    else if (lower(header("transfer-encoding")).find("chunked") != std::string::npos)
    {
        ChunkedDecoder decoder;
        while (true)
        {
            if (!pending.empty())
            {
                if (!decoder.feed(pending.data(), pending.size(), deliver))
                {
                    return fail(decoder.error() == "stopped" ? "stopped" : "malformed chunked body: " + decoder.error());
                }
                pending.clear();
            }
            if (decoder.done())
            {
                result.complete = true;
                break;
            }
            int const got = readMore();
            if (got <= 0)
            {
                return fail(got == 0 ? "the connection closed in the middle of the body" : result.error, result.timedOut);
            }
        }
    }
    else if (auto const lengthText = header("content-length"); !lengthText.empty())
    {
        if (lengthText.find_first_not_of("0123456789") != std::string::npos || lengthText.size() > 18)
        {
            return fail("invalid Content-Length");
        }
        std::uint64_t left = std::stoull(lengthText);
        while (true)
        {
            auto const take = static_cast<std::size_t>(std::min<std::uint64_t>(left, pending.size()));
            if (take > 0 && !deliver(pending.data(), take))
            {
                return fail("stopped");
            }
            left -= take;
            pending.erase(0, take);
            if (left == 0)
            {
                result.complete = true;
                break;
            }
            int const got = readMore();
            if (got <= 0)
            {
                return fail(got == 0 ? "the connection closed in the middle of the body" : result.error, result.timedOut);
            }
        }
    }
    else
    {
        // Read to the close.
        keep = false;
        while (true)
        {
            if (!pending.empty() && !deliver(pending.data(), pending.size()))
            {
                return fail("stopped");
            }
            pending.clear();
            int const got = readMore();
            if (got == 0)
            {
                result.complete = true;
                break;
            }
            if (got < 0)
            {
                return fail(result.error, result.timedOut);
            }
        }
    }
    if (!keep)
    {
        close();
    }
    return result;
}
} // namespace replay
