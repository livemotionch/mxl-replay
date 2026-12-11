// The replay's side of the render workers (docs/plans/remote-workers.md Phase 1): the HTTP client, the worker
// configuration, the health states and the routing decision, the remote render against an in-process worker with the
// fake blend engine, and an Engine rendering a clip on a worker that restarts in the middle.
#include <doctest/doctest.h>

#include "app/engine.hpp"
#include "app/jobpolicy.hpp"
#include "app/remoterender.hpp"
#include "app/workers.hpp"
#include "config/config.hpp"
#include "media/picture.hpp"
#include "media/v210.hpp"
#include "ops/httpclient.hpp"
#include "ops/httpserver.hpp"
#include "ops/workerclient.hpp"
#include "util/json.hpp"
#include "worker/protocol.hpp"
#include "worker/worker.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace replay;
using namespace replay::worker;

namespace
{
using Clock = std::chrono::steady_clock;

std::filesystem::path freshDir(std::string const& name)
{
    std::random_device random;
    auto const dir = std::filesystem::temp_directory_path() / (name + "-" + std::to_string(::getpid()) + "-" + std::to_string(random()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

// A TCP port nobody listens on (bound, then closed).
int closedPort()
{
    int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    socklen_t len = sizeof(addr);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    ::close(fd);
    return ntohs(addr.sin_port);
}

HttpUrl localUrl(int port)
{
    HttpUrl url;
    url.host = "127.0.0.1";
    url.port = port;
    return url;
}

std::vector<std::uint8_t> greyPicture(std::uint16_t y, int quality = 92)
{
    Frame10 frame;
    frame.allocate(64, 32);
    frame.fill(y, 512, 512);
    PictureSettings settings;
    settings.jpegQuality = quality;
    return encodePicture422(frame, settings);
}

// What the fake engine makes of A and B at `phase`.
std::vector<std::uint8_t> fakeBlend(std::vector<std::uint8_t> const& a, std::vector<std::uint8_t> const& b, double phase, int quality)
{
    Frame10 fa;
    Frame10 fb;
    REQUIRE(decodePicture422(a.data(), a.size(), fa));
    REQUIRE(decodePicture422(b.data(), b.size(), fb));
    blendInto(fa, fb, phase);
    PictureSettings settings;
    settings.jpegQuality = quality;
    return encodePicture422(fa, settings);
}

// An in-process worker with the fake blend engine, listening on 127.0.0.1 (a given port to come back on it).
struct LiveWorker
{
    std::filesystem::path dir;
    std::unique_ptr<Worker> worker;
    int port = 0;

    explicit LiveWorker(std::filesystem::path scratch, int delayMs = 0, int atPort = 0)
        : dir(std::move(scratch))
    {
        start(delayMs, atPort);
    }
    void start(int delayMs, int atPort)
    {
        WorkerConfig config;
        config.port = atPort;
        config.tokens = {{"secret-a", "replay-a"}, {"secret-b", "replay-b"}};
        config.scratchDir = dir.string();
        config.fakeEngine = "blend";
        config.fakeDelayMs = delayMs;
        config.resultsIdleMs = 2000;
        worker = std::make_unique<Worker>(config);
        worker->start();
        worker->listen();
        port = worker->port();
    }
    void kill()
    {
        worker->stop();
        worker.reset();
    }
};

// An HTTP server for the client tests.
struct TestServer
{
    HttpServer server;
    explicit TestServer(HttpHandler handler) { server.start(0, std::move(handler)); }
    ~TestServer() { server.stop(); }
    [[nodiscard]] int port() const { return server.port(); }
};

RenderSpec spec(int items, std::int64_t startIndex = 0)
{
    RenderSpec s;
    s.width = 64;
    s.height = 32;
    s.quality = 92;
    s.startIndex = startIndex;
    for (int i = 0; i < items; ++i)
    {
        s.items.push_back(RenderItem{i, "1:" + std::to_string(i / 3), "1:" + std::to_string(i / 3 + 1), (i % 3 + 1) * 0.25});
    }
    return s;
}

// Sources "1:n" with luma 100 + 60·n.
std::map<std::string, std::vector<std::uint8_t>> sourcesFor(RenderSpec const& s)
{
    std::map<std::string, std::vector<std::uint8_t>> sources;
    for (auto const& item : s.items)
    {
        for (auto const& key : {item.a, item.b})
        {
            sources.try_emplace(key, greyPicture(static_cast<std::uint16_t>(100 + 60 * std::stoi(key.substr(2)))));
        }
    }
    return sources;
}

struct Collected
{
    std::vector<std::int64_t> indexes;
    std::map<std::int64_t, std::vector<std::uint8_t>> pictures;
    std::vector<std::string> phases;
};

RemoteRenderTask task(std::string key, RenderSpec const& s, std::map<std::string, std::vector<std::uint8_t>> const& sources, Collected& out,
    std::atomic<bool> const* cancel = nullptr)
{
    RemoteRenderTask t;
    t.key = std::move(key);
    t.spec = s;
    t.source = [&sources](std::string const& k, std::vector<std::uint8_t>& picture) {
        auto const it = sources.find(k);
        if (it == sources.end())
        {
            return false;
        }
        picture = it->second;
        return true;
    };
    t.result = [&out](std::int64_t index, std::vector<std::uint8_t>&& picture) {
        out.indexes.push_back(index);
        out.pictures[index] = std::move(picture);
        return true;
    };
    t.phase = [&out](char const* phase) {
        if (out.phases.empty() || out.phases.back() != phase)
        {
            out.phases.emplace_back(phase);
        }
    };
    t.cancel = cancel;
    t.backoffMs = {100, 200, 400};
    return t;
}

template <typename Pred>
bool waitUntil(Pred pred, int ms)
{
    auto const until = Clock::now() + std::chrono::milliseconds(ms);
    while (Clock::now() < until)
    {
        if (pred())
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}
} // namespace

// ------------------------------------------------------------------------------------------------- HTTP client

TEST_CASE("http client: URLs")
{
    HttpUrl url;
    std::string error;
    CHECK(parseHttpUrl("http://gpu-2:8160", url, error));
    CHECK(url.host == "gpu-2");
    CHECK(url.port == 8160);
    CHECK(url.base.empty());
    CHECK(parseHttpUrl("http://10.0.0.5/workers/a/", url, error));
    CHECK(url.port == 80);
    CHECK(url.base == "/workers/a");
    CHECK(parseHttpUrl("HTTP://[::1]:9000", url, error));
    CHECK(url.host == "::1");
    CHECK(url.port == 9000);
    for (char const* bad : {"https://gpu-2:8160", "gpu-2:8160", "http://", "http://a:0", "http://a:70000", "http://a:x", "http://u@a", "http://a/?q=1", "ftp://a"})
    {
        CAPTURE(bad);
        CHECK_FALSE(parseHttpUrl(bad, url, error));
    }
    CHECK_FALSE(parseHttpUrl("https://a", url, error));
    CHECK(error.find("https") != std::string::npos);
}

TEST_CASE("http client: chunked bodies decode when cut anywhere")
{
    std::string const wire = "4;ext=1\r\nWiki\r\n6\r\npedia \r\nE\r\nin \r\n\r\nchunks.\r\n0\r\nTrailer: x\r\n\r\n";
    for (std::size_t piece : {std::size_t{1}, std::size_t{2}, std::size_t{5}, wire.size()})
    {
        ChunkedDecoder decoder;
        std::string out;
        HttpClient::BodySink sink = [&](char const* d, std::size_t n) {
            out.append(d, n);
            return true;
        };
        for (std::size_t at = 0; at < wire.size(); at += piece)
        {
            REQUIRE(decoder.feed(wire.data() + at, std::min(piece, wire.size() - at), sink));
        }
        CHECK(decoder.done());
        CHECK(out == "Wikipedia in \r\n\r\nchunks.");
    }
    ChunkedDecoder bad;
    CHECK_FALSE(bad.feed("zz\r\n", 4, {}));
    ChunkedDecoder noCrlf;
    CHECK_FALSE(noCrlf.feed("1\r\nab\r\n", 7, {}));
}

TEST_CASE("http client: Content-Length, chunked streams and headers against HttpServer")
{
    std::string seenAuth;
    std::string seenBody;
    TestServer server([&](HttpRequest const& request) {
        HttpResponse response;
        if (request.path == "/plain")
        {
            seenAuth = request.headers.count("authorization") != 0U ? request.headers.at("authorization") : "";
            seenBody = request.body;
            response.body = "hello " + request.query;
            return response;
        }
        if (request.path == "/stream")
        {
            response.stream = [](HttpResponse::StreamWriter const& write) {
                for (int i = 0; i < 5; ++i)
                {
                    auto const piece = "piece" + std::to_string(i) + ";";
                    if (!write(piece.data(), piece.size()))
                    {
                        return;
                    }
                }
            };
            return response;
        }
        response.status = 404;
        response.body = "{\"error\":\"nope\"}";
        return response;
    });
    HttpClient client(localUrl(server.port()));
    auto const plain = client.request("POST", "/plain?x=1", {{"Authorization", "Bearer t"}}, "body!");
    CHECK(plain.status == 200);
    CHECK(plain.complete);
    CHECK(plain.body == "hello x=1");
    CHECK(seenAuth == "Bearer t");
    CHECK(seenBody == "body!");
    CHECK(plain.bytesSent > 5);
    CHECK(plain.bytesReceived > plain.body.size());

    std::vector<std::string> pieces;
    auto const streamed = client.request("GET", "/stream", {}, {}, [&](char const* d, std::size_t n) {
        pieces.emplace_back(d, n);
        return true;
    });
    CHECK(streamed.status == 200);
    CHECK(streamed.complete);
    std::string joined;
    for (auto const& p : pieces)
    {
        joined += p;
    }
    CHECK(joined == "piece0;piece1;piece2;piece3;piece4;");
    CHECK(streamed.headers.at("transfer-encoding") == "chunked");

    auto const missing = client.request("GET", "/other");
    CHECK(missing.status == 404);
    CHECK(missing.body == "{\"error\":\"nope\"}");
}

TEST_CASE("http client: connection refused, read timeout, cancel, upload rate cap")
{
    HttpClientOptions fast;
    fast.ioTimeoutMs = 200;
    fast.connectTimeoutMs = 500;
    HttpClient refused(localUrl(closedPort()), fast);
    auto const r = refused.request("GET", "/");
    CHECK(r.status == 0);
    CHECK_FALSE(r.error.empty());
    CHECK_FALSE(r.timedOut);

    std::atomic<bool> release{false};
    TestServer server([&](HttpRequest const& request) {
        HttpResponse response;
        if (request.path == "/slow")
        {
            // Holds the answer well past the client's read timeout.
            waitUntil([&] { return release.load(); }, 1500);
            response.body = "late";
            return response;
        }
        if (request.path == "/drip")
        {
            response.stream = [](HttpResponse::StreamWriter const& write) {
                for (int i = 0; i < 100; ++i)
                {
                    if (!write("x", 1))
                    {
                        return;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                }
            };
            return response;
        }
        response.body = std::to_string(request.body.size());
        return response;
    });
    {
        HttpClient client(localUrl(server.port()), fast);
        auto const started = Clock::now();
        auto const slow = client.request("GET", "/slow");
        CHECK(slow.status == 0);
        CHECK(slow.timedOut);
        CHECK(Clock::now() - started < std::chrono::milliseconds(1200));
        release = true;
    }
    {
        HttpClientOptions options;
        options.ioTimeoutMs = 5000;
        HttpClient client(localUrl(server.port()), options);
        std::atomic<bool> cancel{false};
        std::thread canceller([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            cancel = true;
        });
        auto const started = Clock::now();
        std::size_t got = 0;
        auto const dripped = client.request("GET", "/drip", {}, {}, [&](char const*, std::size_t n) {
            got += n;
            return true;
        }, &cancel);
        canceller.join();
        CHECK(dripped.cancelled);
        CHECK_FALSE(dripped.complete);
        CHECK(got > 0);
        CHECK(Clock::now() - started < std::chrono::milliseconds(1000));
    }
    {
        HttpClientOptions capped;
        capped.maxSendBytesPerSecond = 1e6; // 1 MB/s
        HttpClient client(localUrl(server.port()), capped);
        std::string const body(300 * 1000, 'b');
        auto const started = Clock::now();
        auto const posted = client.request("POST", "/upload", {}, body);
        auto const seconds = std::chrono::duration<double>(Clock::now() - started).count();
        CHECK(posted.status == 200);
        CHECK(posted.body == "300000");
        // 300 KB at 1 MB/s: the last 64 KiB piece may go at 0.24 s.
        CHECK(seconds >= 0.2);
        CHECK(seconds < 2.0);
    }
}

// ------------------------------------------------------------------------------------------------ configuration

TEST_CASE("worker settings: REPLAY_WORKERS, REPLAY_WORKER_TOKEN, REPLAY_LOCAL_JOBS, REPLAY_WORKER_MAX_MBPS")
{
    std::map<std::string, std::string> env{{"NMOS_HOST_ADDRESS", "10.0.0.1"}};
    auto const defaults = loadConfig(env, {}).config;
    CHECK(defaults.workers.empty());
    CHECK(defaults.workerToken.empty());
    CHECK(defaults.localJobs == LocalJobs::Fallback);
    CHECK(defaults.workerMaxMbps == 0);
    CHECK(exportKeyValue(defaults).find("REPLAY_WORKERS=") == std::string::npos);

    env["REPLAY_WORKERS"] = "gpu-2=http://10.0.0.7:8160, local_gpu1=http://127.0.0.1:8161/";
    env["REPLAY_WORKER_TOKEN"] = "s3cr3t-token";
    env["REPLAY_LOCAL_JOBS"] = "NEVER";
    env["REPLAY_WORKER_MAX_MBPS"] = "400";
    auto const set = loadConfig(env, {});
    REQUIRE(set.config.workers.size() == 2);
    CHECK(set.config.workers[0] == WorkerEndpoint{"gpu-2", "http://10.0.0.7:8160"});
    CHECK(set.config.workers[1] == WorkerEndpoint{"local_gpu1", "http://127.0.0.1:8161/"});
    CHECK(set.config.workerToken == "s3cr3t-token");
    CHECK(set.config.localJobs == LocalJobs::Never);
    CHECK(set.config.workerMaxMbps == doctest::Approx(400));
    auto const exported = exportKeyValue(set.config);
    CHECK(exported.find("REPLAY_WORKERS=gpu-2=http://10.0.0.7:8160,local_gpu1=http://127.0.0.1:8161/\n") != std::string::npos);
    CHECK(exported.find("REPLAY_LOCAL_JOBS=never\n") != std::string::npos);
    CHECK(exported.find("REPLAY_WORKER_MAX_MBPS=400\n") != std::string::npos);
    CHECK(exported.find("s3cr3t") == std::string::npos);

    auto invalid = [&](std::string const& key, std::string const& value) {
        auto bad = env;
        bad[key] = value;
        CAPTURE(key);
        CAPTURE(value);
        CHECK_THROWS_AS((void)loadConfig(bad, {}), ConfigError);
    };
    invalid("REPLAY_WORKERS", "gpu-2");
    invalid("REPLAY_WORKERS", "gpu-2=https://10.0.0.7:8160");
    invalid("REPLAY_WORKERS", "gpu 2=http://a:1");
    invalid("REPLAY_WORKERS", "a=http://x:1,a=http://y:1");
    invalid("REPLAY_WORKERS", "local=http://x:1");
    invalid("REPLAY_WORKERS", "auto=http://x:1");
    invalid("REPLAY_WORKERS", "a=http://x:99999");
    invalid("REPLAY_WORKERS", "a=http://x:1,");
    invalid("REPLAY_WORKER_TOKEN", "");
    invalid("REPLAY_WORKER_TOKEN", "two words");
    invalid("REPLAY_LOCAL_JOBS", "sometimes");
    invalid("REPLAY_WORKER_MAX_MBPS", "-1");
    invalid("REPLAY_WORKER_MAX_MBPS", "fast");
    // A token is never in the message of an error.
    try
    {
        auto bad = env;
        bad["REPLAY_WORKERS"] = "x";
        (void)loadConfig(bad, {});
    }
    catch (ConfigError const& ex)
    {
        CHECK(std::string(ex.what()).find("s3cr3t") == std::string::npos);
    }
    auto const keys = configKeys();
    for (char const* key : {"REPLAY_WORKERS", "REPLAY_WORKER_TOKEN", "REPLAY_LOCAL_JOBS", "REPLAY_WORKER_MAX_MBPS"})
    {
        CHECK(std::find(keys.begin(), keys.end(), key) != keys.end());
    }
}

TEST_CASE("worker settings: a token per worker (name=url#token)")
{
    std::map<std::string, std::string> env{{"NMOS_HOST_ADDRESS", "10.0.0.1"},
        {"REPLAY_WORKERS", "io1=http://10.20.0.21:8160#tok-io1, here=http://127.0.0.1:8161"}, {"REPLAY_WORKER_TOKEN", "tok-shared"}};
    auto const set = loadConfig(env, {});
    REQUIRE(set.config.workers.size() == 2);
    CHECK(set.config.workers[0] == WorkerEndpoint{"io1", "http://10.20.0.21:8160", "tok-io1"});
    CHECK(set.config.workers[1] == WorkerEndpoint{"here", "http://127.0.0.1:8161", ""});
    auto const exported = exportKeyValue(set.config);
    CHECK(exported.find("REPLAY_WORKERS=io1=http://10.20.0.21:8160,here=http://127.0.0.1:8161\n") != std::string::npos);
    CHECK(exported.find("tok-") == std::string::npos);

    // Every worker with its own token: no REPLAY_WORKER_TOKEN needed.
    std::map<std::string, std::string> own{{"NMOS_HOST_ADDRESS", "10.0.0.1"}, {"REPLAY_WORKERS", "io1=http://10.20.0.21:8160#tok-io1"}};
    CHECK(loadConfig(own, {}).config.workerToken.empty());
    own["REPLAY_WORKERS"] = "io1=http://10.20.0.21:8160#tok-io1,io2=http://10.20.0.22:8160";
    CHECK_THROWS_AS((void)loadConfig(own, {}), ConfigError);

    for (char const* bad : {"io1=http://x:1#", "io1=http://x:1#a b", "io1=http://x:1#a#b", "io1=http://x:99999#tok-secret"})
    {
        CAPTURE(bad);
        own["REPLAY_WORKERS"] = bad;
        try
        {
            (void)loadConfig(own, {});
            FAIL("accepted");
        }
        catch (ConfigError const& ex)
        {
            CHECK(std::string(ex.what()).find("tok-secret") == std::string::npos);
        }
    }

    CHECK(workerListWithoutTokens("a=http://x:1#t1, b=http://y:2,c=http://z:3 #t3") == "a=http://x:1,b=http://y:2,c=http://z:3");
    CHECK(workerListWithoutTokens("a=http://x:1") == "a=http://x:1");
    CHECK(keepWorkerTokens("a=http://x:1,b=http://y:2,c=http://z:3", "a=http://x:1#t1,b=http://other:2#t2") == "a=http://x:1#t1,b=http://y:2,c=http://z:3");
    CHECK(keepWorkerTokens("a=http://x:1#new", "a=http://x:1#t1") == "a=http://x:1#new");
    CHECK(keepWorkerTokens("", "a=http://x:1#t1").empty());
}

TEST_CASE("worker pool: REPLAY_WORKERS_FILE adds, changes and drops workers without a restart")
{
    std::vector<WorkerEndpoint> list;
    std::string error;
    CHECK(parseWorkerFile("# paired by the stack\nio1=http://10.0.0.1:8160#tok-1\n\n io2=http://10.0.0.2:8160 \r\n", list, error));
    REQUIRE(list.size() == 2);
    CHECK(list[0] == WorkerEndpoint{"io1", "http://10.0.0.1:8160", "tok-1"});
    CHECK(list[1] == WorkerEndpoint{"io2", "http://10.0.0.2:8160", ""});
    CHECK(parseWorkerFile("", list, error));
    CHECK(list.empty());
    CHECK_FALSE(parseWorkerFile("io1=ftp://x:1#tok-secret", list, error));
    CHECK(error.find("tok-secret") == std::string::npos);

    LiveWorker live(freshDir("mxl-replay-pool-file"));
    auto const dir = freshDir("mxl-replay-pool-file-cfg");
    std::filesystem::create_directories(dir);
    auto const path = dir / "workers";
    auto write = [&](std::string const& text) {
        auto const tmp = dir / "workers.tmp";
        std::ofstream(tmp, std::ios::binary | std::ios::trunc) << text;
        std::filesystem::rename(tmp, path);
    };
    auto const url = "http://127.0.0.1:" + std::to_string(live.port);
    Metrics metrics;
    WorkerPool::Options options;
    options.file = path.string();
    WorkerPool pool(options, metrics);
    CHECK(pool.empty());
    CHECK_FALSE(pool.reloadFile());
    write("paired=" + url + "#secret-b\n");
    CHECK(pool.reloadFile());
    CHECK(pool.has("paired"));
    pool.pollNow();
    REQUIRE(pool.health().size() == 1);
    CHECK(pool.health()[0].state == "ok");
    CHECK(pool.json().find("secret-b") == std::string::npos);
    CHECK(pool.client("paired") != nullptr);
    // Another token for it: polled again from scratch, refused.
    write("paired=" + url + "#not-a-token\nsecond=" + url + "#secret-a\n");
    CHECK(pool.reloadFile());
    pool.pollNow();
    REQUIRE(pool.health().size() == 2);
    CHECK(pool.health()[0].state == "unauthorized");
    CHECK(pool.health()[1].state == "ok");
    // A file that does not parse keeps the workers in use.
    write("nonsense");
    CHECK_FALSE(pool.reloadFile());
    CHECK(pool.health().size() == 2);
    // Dropped.
    write("second=" + url + "#secret-a");
    CHECK(pool.reloadFile());
    CHECK_FALSE(pool.has("paired"));
    CHECK(pool.client("paired") == nullptr);
    CHECK(pool.health().size() == 1);
    std::filesystem::remove(path);
    CHECK(pool.reloadFile());
    CHECK(pool.empty());
    std::filesystem::remove_all(dir);
}

TEST_CASE("worker tokens by name: REPLAY_WORKER_TOKENS and the token files")
{
    std::map<std::string, std::string> tokens;
    std::string error;
    CHECK(parseWorkerTokenList("# paired\nio1:tok-1\nio2:tok-2,io3:tok-3", tokens, error));
    CHECK(tokens == std::map<std::string, std::string>{{"io1", "tok-1"}, {"io2", "tok-2"}, {"io3", "tok-3"}});
    CHECK(parseWorkerTokenList("", tokens, error));
    CHECK(tokens.empty());
    for (char const* bad : {"io1", "io1:", "io 1:tok-secret", "io1:a b", "io1:tok-secret,io1:tok-secret"})
    {
        CAPTURE(bad);
        CHECK_FALSE(parseWorkerTokenList(bad, tokens, error));
        CHECK(error.find("tok-secret") == std::string::npos);
    }
    auto const resolved = withWorkerTokens({{"a", "http://x:1", "own"}, {"b", "http://y:2", ""}, {"c", "http://z:3", ""}}, {{"a", "named-a"}, {"b", "named-b"}}, "shared");
    CHECK(resolved[0].token == "own");
    CHECK(resolved[1].token == "named-b");
    CHECK(resolved[2].token == "shared");

    // The environment: a worker with a token by name needs no REPLAY_WORKER_TOKEN.
    std::map<std::string, std::string> env{{"NMOS_HOST_ADDRESS", "10.0.0.1"}, {"REPLAY_WORKERS", "io1=http://10.0.0.1:8160"}, {"REPLAY_WORKER_TOKENS", "io1:tok-io1"}};
    auto const loaded = loadConfig(env, {});
    CHECK(loaded.config.workerTokens.at("io1") == "tok-io1");
    CHECK(exportKeyValue(loaded.config).find("tok-io1") == std::string::npos);
    env["REPLAY_WORKERS"] = "io1=http://10.0.0.1:8160,io2=http://10.0.0.2:8160";
    CHECK_THROWS_AS((void)loadConfig(env, {}), ConfigError);
    env["REPLAY_WORKER_TOKENS_FILE"] = "/run/livemixer/REPLAY_WORKER_TOKENS";
    CHECK_NOTHROW((void)loadConfig(env, {}));

    // Files, as the stack writes them (verbatim settings): the pool takes a token change live.
    LiveWorker live(freshDir("mxl-replay-pool-tokens"));
    auto const dir = freshDir("mxl-replay-pool-tokens-cfg");
    std::filesystem::create_directories(dir);
    auto write = [&](std::string const& name, std::string const& text) {
        auto const tmp = dir / (name + ".tmp");
        std::ofstream(tmp, std::ios::binary | std::ios::trunc) << text;
        std::filesystem::rename(tmp, dir / name);
    };
    auto const url = "http://127.0.0.1:" + std::to_string(live.port);
    Metrics metrics;
    WorkerPool::Options options;
    options.file = (dir / "REPLAY_WORKERS").string();
    options.tokensFile = (dir / "REPLAY_WORKER_TOKENS").string();
    options.tokenFile = (dir / "REPLAY_WORKER_TOKEN").string();
    WorkerPool pool(options, metrics);
    write("REPLAY_WORKERS", "paired=" + url + ",picked=" + url);
    write("REPLAY_WORKER_TOKENS", "paired:secret-b");
    write("REPLAY_WORKER_TOKEN", "secret-a\n");
    CHECK(pool.reloadFile());
    pool.pollNow();
    REQUIRE(pool.health().size() == 2);
    CHECK(pool.health()[0].state == "ok");
    CHECK(pool.health()[1].state == "ok");
    // Paired again with another token: only that worker starts over.
    write("REPLAY_WORKER_TOKENS", "paired:not-a-token");
    CHECK(pool.reloadFile());
    pool.pollNow();
    CHECK(pool.health()[0].state == "unauthorized");
    CHECK(pool.health()[1].state == "ok");
    CHECK(pool.json().find("secret") == std::string::npos);
    CHECK_FALSE(pool.reloadFile());
    std::filesystem::remove_all(dir);
}

TEST_CASE("the config export leaves the worker token out")
{
    auto const dir = freshDir("mxl-replay-worker-token");
    std::map<std::string, std::string> const env{{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"},
        {"REPLAY_BUFFER_HOURS", "0.01"}, {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()},
        {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"},
        {"REPLAY_WORKERS", "w1=http://127.0.0.1:" + std::to_string(closedPort())}, {"REPLAY_WORKER_TOKEN", "tok-very-secret"}, {"REPLAY_WORKER_TOKENS", "w1:tok-named-secret"}};
    auto const loaded = loadConfig(env, {});
    {
        Engine engine(loaded.config, loaded.flat, {});
        auto const exported = engine.exportConfigJson();
        CHECK(exported.find("tok-very-secret") == std::string::npos);
        CHECK(exported.find("REPLAY_WORKER_TOKEN") == std::string::npos);
        CHECK(exported.find("tok-named-secret") == std::string::npos);
        CHECK(exported.find("\"REPLAY_WORKERS\"") != std::string::npos);
        auto const status = engine.statusJson();
        CHECK(status.find("tok-very-secret") == std::string::npos);
        CHECK(status.find("\"local_jobs\":\"fallback\"") != std::string::npos);
        CHECK(engine.workersJson().find("tok-very-secret") == std::string::npos);
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("the config export leaves the tokens in REPLAY_WORKERS out, its import keeps them")
{
    auto const dir = freshDir("mxl-replay-worker-own-token");
    auto const workers = "w1=http://127.0.0.1:" + std::to_string(closedPort()) + "#tok-own-secret";
    std::map<std::string, std::string> const env{{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"},
        {"REPLAY_BUFFER_HOURS", "0.01"}, {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()},
        {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}, {"REPLAY_WORKERS", workers}};
    auto const loaded = loadConfig(env, {});
    {
        Engine engine(loaded.config, loaded.flat, {});
        auto const exported = engine.exportConfigJson();
        CHECK(exported.find("tok-own-secret") == std::string::npos);
        CHECK(exported.find("\"REPLAY_WORKERS\":\"w1=http://127.0.0.1:") != std::string::npos);
        CHECK(engine.statusJson().find("tok-own-secret") == std::string::npos);
        CHECK(engine.workersJson().find("tok-own-secret") == std::string::npos);
        // Importing the export: the worker keeps its token (no error for a missing REPLAY_WORKER_TOKEN, no restart).
        auto const result = engine.importConfigJson(exported);
        CHECK(result.error.empty());
        CHECK_FALSE(result.restartRequired);
        CHECK(engine.exportConfigJson().find("tok-own-secret") == std::string::npos);
    }
    std::filesystem::remove_all(dir);
}

// ------------------------------------------------------------------------------------------ health and routing

TEST_CASE("worker health: the state after a poll")
{
    std::vector<std::string> const rife{"rife"};
    CHECK(workerStateAfterPoll(200, "1.0", rife, true, true, 0, "unreachable", true) == "ok");
    CHECK(workerStateAfterPoll(200, "1.3", rife, true, false, 0, "ok", true) == "busy");
    CHECK(workerStateAfterPoll(200, "1.0", rife, false, true, 0, "ok", true) == "busy");
    CHECK(workerStateAfterPoll(200, "2.0", rife, true, true, 0, "ok", true) == "incompatible");
    CHECK(workerStateAfterPoll(200, "1.0", {}, true, true, 0, "ok", true) == "incompatible");
    CHECK(workerStateAfterPoll(401, "", {}, false, false, 1, "ok", true) == "unauthorized");
    // Three failed polls in a row; before that the last state stands.
    CHECK(workerStateAfterPoll(0, "", {}, false, false, 1, "ok", true) == "ok");
    CHECK(workerStateAfterPoll(0, "", {}, false, false, 2, "busy", true) == "busy");
    CHECK(workerStateAfterPoll(0, "", {}, false, false, 3, "ok", true) == "unreachable");
    CHECK(workerStateAfterPoll(500, "", {}, false, false, 3, "ok", true) == "unreachable");
    // Never answered: unreachable at once.
    CHECK(workerStateAfterPoll(0, "", {}, false, false, 1, "unreachable", false) == "unreachable");
}

TEST_CASE("job routing: where a job runs")
{
    auto health = [](std::string name, std::string state, int queue = 0, bool polled = true) {
        WorkerHealth h;
        h.name = std::move(name);
        h.state = std::move(state);
        h.queueRenders = queue;
        h.polled = polled;
        return h;
    };
    using K = JobRoute::Kind;
    // No workers: here, as always.
    CHECK(routeJob("auto", {}, LocalJobs::Fallback, true).kind == K::Local);
    CHECK(routeJob("auto", {}, LocalJobs::Never, true).kind == K::Local);
    CHECK(routeJob("auto", {}, LocalJobs::Fallback, false).kind == K::Fail);
    std::vector<WorkerHealth> const two{health("a", "busy", 2), health("b", "ok", 5)};
    // auto: a free slot first, then the shortest queue.
    auto r = routeJob("auto", two, LocalJobs::Fallback, true);
    CHECK(r.kind == K::Remote);
    CHECK(r.worker == "b");
    CHECK(routeJob("auto", {health("a", "busy", 2), health("b", "busy", 1)}, LocalJobs::Never, true).worker == "b");
    CHECK(routeJob("auto", two, LocalJobs::Fallback, true, {"b"}).worker == "a");
    // None usable: here with fallback (and a reason, counted as a fallback), else wait.
    std::vector<WorkerHealth> const down{health("a", "unreachable"), health("b", "incompatible")};
    r = routeJob("auto", down, LocalJobs::Fallback, true);
    CHECK(r.kind == K::Local);
    CHECK_FALSE(r.reason.empty());
    CHECK(routeJob("auto", down, LocalJobs::Never, true).kind == K::Wait);
    CHECK(routeJob("auto", down, LocalJobs::Fallback, false).kind == K::Wait);
    CHECK(routeJob("auto", two, LocalJobs::Never, true, {"a", "b"}).kind == K::Wait);
    // Not polled yet: wait for the first poll.
    CHECK(routeJob("auto", {health("a", "unreachable", 0, false)}, LocalJobs::Fallback, true).kind == K::Wait);
    // local: here, even with never.
    CHECK(routeJob("local", two, LocalJobs::Never, true).kind == K::Local);
    CHECK(routeJob("local", two, LocalJobs::Never, false).kind == K::Fail);
    // A name: that worker; unauthorized or incompatible fails; unreachable as auto without a worker.
    r = routeJob("a", two, LocalJobs::Never, true);
    CHECK(r.kind == K::Remote);
    CHECK(r.worker == "a");
    CHECK(routeJob("b", down, LocalJobs::Fallback, true).kind == K::Fail);
    CHECK(routeJob("a", {health("a", "unauthorized")}, LocalJobs::Fallback, true).kind == K::Fail);
    CHECK(routeJob("a", down, LocalJobs::Fallback, true).kind == K::Local);
    CHECK(routeJob("a", down, LocalJobs::Never, true).kind == K::Wait);
    CHECK(routeJob("zzz", two, LocalJobs::Fallback, true).kind == K::Fail);
}

TEST_CASE("worker pool: health over HTTP, the JSON and the metrics")
{
    LiveWorker live(freshDir("mxl-replay-pool"));
    Metrics metrics;
    WorkerPool::Options options;
    int const deadPort = closedPort();
    options.workers = {{"good", "http://127.0.0.1:" + std::to_string(live.port)}, {"again", "http://127.0.0.1:" + std::to_string(live.port)},
        {"gone", "http://127.0.0.1:" + std::to_string(deadPort)}};
    options.token = "secret-a";
    WorkerPool pool(options, metrics);
    pool.pollNow();
    auto health = pool.health();
    REQUIRE(health.size() == 3);
    CHECK(health[0].state == "ok");
    CHECK(health[0].protocol == "1.0");
    CHECK(health[0].lastSeenNs > 0);
    CHECK(health[1].state == "ok");
    CHECK(health[2].state == "unreachable");
    CHECK_FALSE(health[2].error.empty());
    CHECK(pool.has("good"));
    CHECK_FALSE(pool.has("other"));
    Json json;
    REQUIRE(parseJson(pool.json(), json));
    REQUIRE(json.items.size() == 3);
    auto const& first = json.items[0];
    for (char const* key : {"name", "url", "state", "protocol", "version", "gpu", "queue", "last_seen_ns", "error"})
    {
        CAPTURE(key);
        CHECK(first.get(key) != nullptr);
    }
    CHECK(first.get("queue")->get("renders") != nullptr);
    CHECK(first.get("queue")->get("exports") != nullptr);
    CHECK(json.items[2].get("last_seen_ns")->kind == Json::Kind::Null);
    auto const text = metrics.render();
    CHECK(text.find("mxl_replay_worker_up{worker=\"good\"} 1") != std::string::npos);
    CHECK(text.find("mxl_replay_worker_up{worker=\"gone\"} 0") != std::string::npos);

    WorkerPool::Options wrong = options;
    wrong.token = "not-a-token";
    wrong.workers.resize(1);
    WorkerPool unauthorized(wrong, metrics);
    unauthorized.pollNow();
    CHECK(unauthorized.health()[0].state == "unauthorized");

    // A worker's own token (name=url#token) goes before REPLAY_WORKER_TOKEN.
    WorkerPool::Options own = wrong;
    own.workers = {{"paired", "http://127.0.0.1:" + std::to_string(live.port), "secret-b"},
        {"shared", "http://127.0.0.1:" + std::to_string(live.port), ""}};
    WorkerPool mixed(own, metrics);
    mixed.pollNow();
    CHECK(mixed.health()[0].state == "ok");
    CHECK(mixed.health()[1].state == "unauthorized");
    CHECK(mixed.json().find("secret-b") == std::string::npos);
}

// -------------------------------------------------------------------------------------------- remote render

TEST_CASE("remote render: the in-betweens come back in order and equal the fake blend")
{
    LiveWorker live(freshDir("mxl-replay-remote"));
    WorkerClient client("w", localUrl(live.port), "secret-a");
    std::uint64_t up = 0;
    std::uint64_t down = 0;
    client.setByteCounter([&](bool isUp, std::uint64_t bytes) { (isUp ? up : down) += bytes; });
    auto const s = spec(7);
    auto const sources = sourcesFor(s);
    Collected got;
    auto const outcome = runRemoteRender(client, task("node.render-1", s, sources, got));
    CHECK(outcome.kind == RemoteRenderOutcome::Kind::Done);
    CHECK(outcome.next == 7);
    CHECK(outcome.resubmits == 0);
    CHECK(got.indexes == std::vector<std::int64_t>{0, 1, 2, 3, 4, 5, 6});
    for (auto const& item : s.items)
    {
        CHECK(got.pictures[item.index] == fakeBlend(sources.at(item.a), sources.at(item.b), item.phase, 92));
    }
    CHECK(got.phases.front() == "sending");
    CHECK(got.phases.back() == "rendering");
    CHECK(up > 0);
    CHECK(down > 0);
    // The job is gone on the worker.
    JobStatus status;
    CHECK(client.job("node.render-1", status).status == 404);

    // From a start index: only the rest.
    Collected rest;
    auto const second = runRemoteRender(client, task("node.render-2", spec(7, 4), sources, rest));
    CHECK(second.kind == RemoteRenderOutcome::Kind::Done);
    CHECK(rest.indexes == std::vector<std::int64_t>{4, 5, 6});
}

TEST_CASE("remote render: 401 and 409 are not retried, an unreachable worker is given up")
{
    LiveWorker live(freshDir("mxl-replay-remote-errors"));
    auto const s = spec(3);
    auto const sources = sourcesFor(s);
    {
        WorkerClient wrong("w", localUrl(live.port), "nope");
        Collected got;
        auto const started = Clock::now();
        auto const outcome = runRemoteRender(wrong, task("node.render-1", s, sources, got));
        CHECK(outcome.kind == RemoteRenderOutcome::Kind::Failed);
        CHECK(outcome.error.find("401") != std::string::npos);
        CHECK(Clock::now() - started < std::chrono::milliseconds(500));
    }
    {
        // Another replay's job under the same key: 409.
        WorkerClient other("w", localUrl(live.port), "secret-b");
        JobRequest request;
        request.render = spec(2);
        JobStatus status;
        REQUIRE(other.putJob("node.render-9", request, status).status == 201);
        WorkerClient client("w", localUrl(live.port), "secret-b");
        Collected got;
        auto const outcome = runRemoteRender(client, task("node.render-9", s, sources, got));
        CHECK(outcome.kind == RemoteRenderOutcome::Kind::Failed);
        CHECK(outcome.error.find("409") != std::string::npos);
    }
    {
        WorkerClient gone("w", localUrl(closedPort()), "secret-a");
        Collected got;
        auto const outcome = runRemoteRender(gone, task("node.render-3", s, sources, got));
        CHECK(outcome.kind == RemoteRenderOutcome::Kind::Unavailable);
        CHECK(outcome.next == 0);
        CHECK(got.indexes.empty());
    }
}

TEST_CASE("remote render: cancel deletes the job on the worker")
{
    LiveWorker live(freshDir("mxl-replay-remote-cancel"), 150);
    WorkerClient client("w", localUrl(live.port), "secret-a");
    auto const s = spec(20);
    auto const sources = sourcesFor(s);
    Collected got;
    std::atomic<bool> cancel{false};
    auto t = task("node.render-1", s, sources, got, &cancel);
    auto const inner = t.result;
    t.result = [&](std::int64_t index, std::vector<std::uint8_t>&& picture) {
        if (index == 1)
        {
            cancel = true;
        }
        return inner(index, std::move(picture));
    };
    auto const started = Clock::now();
    auto const outcome = runRemoteRender(client, t);
    CHECK(outcome.kind == RemoteRenderOutcome::Kind::Cancelled);
    CHECK(Clock::now() - started < std::chrono::seconds(2));
    JobStatus status;
    CHECK(waitUntil([&] { return client.job("node.render-1", status).status == 404; }, 2000));
}

TEST_CASE("remote render: a worker restart in the middle resubmits from the render head")
{
    auto const scratch = freshDir("mxl-replay-remote-restart");
    LiveWorker live(scratch, 40);
    int const port = live.port;
    WorkerClient client("w", localUrl(port), "secret-a");
    auto const s = spec(12);
    auto const sources = sourcesFor(s);
    Collected got;
    std::thread restarter([&] {
        waitUntil([&] { return got.indexes.size() >= 4; }, 5000);
        live.kill();
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        live.start(40, port);
    });
    auto t = task("node.render-1", s, sources, got);
    t.backoffMs = {200, 400, 800};
    auto const outcome = runRemoteRender(client, t);
    restarter.join();
    CHECK(outcome.kind == RemoteRenderOutcome::Kind::Done);
    CHECK(outcome.resubmits >= 1);
    std::vector<std::int64_t> expected(12);
    for (int i = 0; i < 12; ++i)
    {
        expected[static_cast<std::size_t>(i)] = i;
    }
    CHECK(got.indexes == expected);
    for (auto const& item : s.items)
    {
        CHECK(got.pictures[item.index] == fakeBlend(sources.at(item.a), sources.at(item.b), item.phase, 92));
    }
}

// --------------------------------------------------------------------------------------------- engine end to end

namespace
{
struct EngineRig
{
    std::filesystem::path dir;
    std::unique_ptr<Engine> engine;
    std::string clipId;
    static constexpr std::uint64_t kBase = 1000ull * 1000000000ull;
    static constexpr std::uint64_t kPeriod = 20000000ull;

    EngineRig(std::string const& name, std::map<std::string, std::string> extra)
        : dir(freshDir(name))
    {
        std::map<std::string, std::string> env{{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"},
            {"REPLAY_BUFFER_HOURS", "0.01"}, {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()},
            {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"REPLAY_PROTECT_MAX_PCT", "90"}, {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"},
            {"REPLAY_WORKER_TOKEN", "secret-a"}};
        for (auto const& [k, v] : extra)
        {
            env[k] = v;
        }
        auto const loaded = loadConfig(env, {});
        engine = std::make_unique<Engine>(loaded.config, loaded.flat, std::map<std::string, std::string>{});
        engine->openBuffer();
        engine->setWorkerRetryBackoff({100, 300, 600});
        // Ten frames of camera 1, each a flat grey a step lighter.
        for (int i = 0; i < 10; ++i)
        {
            Frame10 frame;
            frame.allocate(64, 32);
            frame.fill(static_cast<std::uint16_t>(100 + 60 * i), 512, 512);
            engine->ingestVideo(1, 1, kBase + static_cast<std::uint64_t>(i) * kPeriod, std::move(frame));
        }
        engine->pause(1);
        engine->setPosition(1, kBase);
        engine->markIn(1);
        engine->setPosition(1, kBase + 4 * kPeriod);
        engine->markOut(1);
        std::string error;
        clipId = engine->createClip(1, "goal", true, false, error);
        REQUIRE(error.empty());
        REQUIRE_FALSE(clipId.empty());
    }
    ~EngineRig()
    {
        engine.reset();
        std::filesystem::remove_all(dir);
    }
    Json job(std::string const& id) const
    {
        Json json;
        REQUIRE(parseJson(engine->renderJson(id), json));
        return json;
    }
    std::string field(std::string const& id, char const* key) const
    {
        auto const json = job(id);
        auto const* value = json.get(key);
        REQUIRE(value != nullptr);
        return value->kind == Json::Kind::Null ? std::string("null") : value->text;
    }
    std::string render(std::string const& where = "auto")
    {
        Engine::RenderRequest request;
        request.clipId = clipId;
        request.engine = "rife";
        request.speed = 0.25;
        request.where = where;
        std::string error;
        auto const id = engine->startRender(request, error);
        INFO(error);
        REQUIRE_FALSE(id.empty());
        return id;
    }
    bool waitState(std::string const& id, std::string const& state, int ms)
    {
        return waitUntil([&] { return field(id, "state") == state; }, ms);
    }
    // The result clip's frames: one per period from its IN, stored pictures where the pick is exact, else the fake
    // blend of the pair at the phase.
    void checkResult(std::string const& id)
    {
        auto const resultId = field(id, "result_clip_id");
        auto const result = engine->clip(resultId);
        REQUIRE(result.id == resultId);
        CHECK(result.renderState == "done");
        auto const source = engine->clip(clipId);
        auto const frames = engine->storedFrames(kLibraryCamera, result.inNs, result.outNs);
        auto const sources = engine->storedFrames(1, kBase, kBase + 9 * kPeriod);
        REQUIRE(sources.size() == 10);
        auto const total = static_cast<std::size_t>((source.outNs - source.inNs) / (kPeriod / 4)) + 1;
        REQUIRE(frames.size() == total);
        for (std::size_t n = 0; n < frames.size(); ++n)
        {
            CAPTURE(n);
            CHECK(frames[n].taiNs == result.inNs + n * kPeriod);
            auto const a = (source.inNs - kBase) / kPeriod + n / 4;
            auto const phase = static_cast<double>(static_cast<float>((n % 4) * 0.25));
            if (n % 4 == 0)
            {
                CHECK(frames[n].jpeg == sources[a].jpeg);
            }
            else
            {
                CHECK(frames[n].jpeg == fakeBlend(sources[a].jpeg, sources[a + 1].jpeg, phase, 92));
            }
        }
    }
};
} // namespace

TEST_CASE("engine: a RIFE render on a worker that restarts in the middle completes with no gap or duplicate")
{
    auto const scratch = freshDir("mxl-replay-engine-worker");
    LiveWorker live(scratch, 60);
    int const port = live.port;
    EngineRig rig("mxl-replay-engine-remote", {{"REPLAY_WORKERS", "w1=http://127.0.0.1:" + std::to_string(port)}});
    rig.engine->pollWorkers();
    Json workers;
    REQUIRE(parseJson(rig.engine->workersJson(), workers));
    REQUIRE(workers.items.size() == 1);
    CHECK(workers.items[0].get("state")->text == "ok");
    // Status: the same array and the local-jobs mode.
    CHECK(rig.engine->statusJson().find("\"workers\":[{\"name\":\"w1\"") != std::string::npos);

    auto const id = rig.render();
    REQUIRE(waitUntil([&] { return std::stoi(rig.field(id, "frames_done")) >= 6; }, 10000));
    CHECK(rig.field(id, "where") == "w1");
    CHECK(rig.field(id, "worker") == "w1");
    CHECK(rig.field(id, "phase") == "rendering");
    live.kill();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    live.start(60, port);
    REQUIRE(rig.waitState(id, "done", 20000));
    CHECK(rig.field(id, "phase") == "done");
    CHECK(rig.field(id, "where") == "w1");
    CHECK(rig.field(id, "frames_done") == rig.field(id, "frames_total"));
    rig.checkResult(id);
    auto const metrics = rig.engine->metrics().render();
    CHECK(metrics.find("mxl_replay_worker_jobs_total{kind=\"render\",result=\"done\",worker=\"w1\"} 1") != std::string::npos);
    CHECK(metrics.find("mxl_replay_worker_bytes_total{direction=\"up\",worker=\"w1\"}") != std::string::npos);
}

TEST_CASE("engine: where is checked, exports carry where, worker and phase")
{
    LiveWorker live(freshDir("mxl-replay-engine-where"));
    EngineRig rig("mxl-replay-engine-where-rig", {{"REPLAY_WORKERS", "w1=http://127.0.0.1:" + std::to_string(live.port)}});
    Engine::RenderRequest request;
    request.clipId = rig.clipId;
    request.engine = "rife";
    request.speed = 0.5;
    request.where = "nobody";
    std::string error;
    CHECK(rig.engine->startRender(request, error).empty());
    CHECK(error.find("unknown worker") != std::string::npos);
    // No RIFE here (no GPU in the tests): local is refused.
    request.where = "local";
    error.clear();
    CHECK(rig.engine->startRender(request, error).empty());
    CHECK_FALSE(error.empty());
    error.clear();
    CHECK(rig.engine->startExport(rig.clipId, "mp4", 0, error, "nobody").empty());
    CHECK(error.find("unknown worker") != std::string::npos);
    error.clear();
    auto const exportId = rig.engine->startExport(rig.clipId, "mp4", 0, error, "w1");
    REQUIRE_FALSE(exportId.empty());
    Json exported;
    REQUIRE(parseJson(rig.engine->exportJson(exportId), exported));
    CHECK(exported.get("phase") != nullptr);
    CHECK(exported.get("where") != nullptr);
    CHECK(exported.get("worker") != nullptr);
    REQUIRE(waitUntil([&] {
        Json j;
        return parseJson(rig.engine->exportJson(exportId), j) && j.get("state") != nullptr && j.get("state")->text != "queued" &&
               j.get("state")->text != "running";
    }, 20000));
    Json finished;
    REQUIRE(parseJson(rig.engine->exportJson(exportId), finished));
    // Exports run on the worker now (phase 2; tests/unit/test_remoteexport.cpp has the details).
    CHECK(finished.get("where")->text == "w1");
    CHECK(finished.get("worker")->text == "w1");
    CHECK(finished.get("phase")->text == finished.get("state")->text);
}

TEST_CASE("engine: REPLAY_LOCAL_JOBS=never keeps a render queued while no worker answers")
{
    EngineRig rig("mxl-replay-engine-never", {{"REPLAY_WORKERS", "w1=http://127.0.0.1:" + std::to_string(closedPort())}, {"REPLAY_LOCAL_JOBS", "never"}});
    auto const id = rig.render();
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    CHECK(rig.field(id, "state") == "queued");
    CHECK(rig.field(id, "phase") == "queued");
    CHECK(rig.field(id, "where") == "null");
    CHECK(rig.field(id, "worker") == "null");
    CHECK(rig.field(id, "result_clip_id") == "null");
    CHECK(rig.engine->workersJson().find("\"state\":\"unreachable\"") != std::string::npos);
    CHECK(rig.engine->cancelRender(id));
}

TEST_CASE("engine: a worker lost in the middle with no other and no local RIFE fails the render and removes its clip")
{
    LiveWorker live(freshDir("mxl-replay-engine-lost"), 80);
    EngineRig rig("mxl-replay-engine-lost-rig", {{"REPLAY_WORKERS", "w1=http://127.0.0.1:" + std::to_string(live.port)}, {"REPLAY_LOCAL_JOBS", "never"}});
    rig.engine->pollWorkers();
    auto const id = rig.render();
    REQUIRE(waitUntil([&] { return std::stoi(rig.field(id, "frames_done")) >= 3; }, 10000));
    auto const resultId = rig.field(id, "result_clip_id");
    live.kill();
    REQUIRE(rig.waitState(id, "failed", 15000));
    CHECK(rig.field(id, "phase") == "failed");
    CHECK(rig.field(id, "error").find("REPLAY_LOCAL_JOBS=never") != std::string::npos);
    CHECK(rig.engine->clip(resultId).id.empty());
    auto const metrics = rig.engine->metrics().render();
    // Nowhere to go on: no fallback counted.
    CHECK(metrics.find("worker_fallbacks_total") == std::string::npos);
    CHECK(metrics.find("result=\"unavailable\"") != std::string::npos);
}

TEST_CASE("engine: cancelling a remote render deletes its job on the worker and its clip")
{
    LiveWorker live(freshDir("mxl-replay-engine-cancel"), 100);
    EngineRig rig("mxl-replay-engine-cancel-rig", {{"REPLAY_WORKERS", "w1=http://127.0.0.1:" + std::to_string(live.port)}});
    rig.engine->pollWorkers();
    auto const id = rig.render();
    REQUIRE(waitUntil([&] { return std::stoi(rig.field(id, "frames_done")) >= 2; }, 10000));
    auto const resultId = rig.field(id, "result_clip_id");
    CHECK(rig.engine->cancelRender(id));
    REQUIRE(waitUntil([&] { return rig.engine->clip(resultId).id.empty(); }, 3000));
    CHECK(waitUntil([&] { return live.worker->status().queuedRenders == 0 && live.worker->status().runningRenders == 0; }, 3000));
}

TEST_CASE("engine: a worker lost in the middle hands the rest of the render to the next healthy worker")
{
    LiveWorker first(freshDir("mxl-replay-engine-first"), 80);
    LiveWorker second(freshDir("mxl-replay-engine-second"), 10);
    EngineRig rig("mxl-replay-engine-handover", {{"REPLAY_WORKERS", "w1=http://127.0.0.1:" + std::to_string(first.port) +
                                                                     ",w2=http://127.0.0.1:" + std::to_string(second.port)},
                                                    {"REPLAY_LOCAL_JOBS", "never"}});
    rig.engine->pollWorkers();
    auto const id = rig.render("w1");
    REQUIRE(waitUntil([&] { return std::stoi(rig.field(id, "frames_done")) >= 4; }, 10000));
    CHECK(rig.field(id, "worker") == "w1");
    first.kill();
    REQUIRE(rig.waitState(id, "done", 15000));
    CHECK(rig.field(id, "where") == "w2");
    CHECK(rig.field(id, "worker") == "w2");
    rig.checkResult(id);
    auto const metrics = rig.engine->metrics().render();
    CHECK(metrics.find("mxl_replay_worker_fallbacks_total{kind=\"render\"} 1") != std::string::npos);
    CHECK(metrics.find("mxl_replay_worker_jobs_total{kind=\"render\",result=\"unavailable\",worker=\"w1\"} 1") != std::string::npos);
    CHECK(metrics.find("mxl_replay_worker_jobs_total{kind=\"render\",result=\"done\",worker=\"w2\"} 1") != std::string::npos);
}

TEST_CASE("http server: the listening socket and accepted connections are close-on-exec")
{
    // The open descriptors, without the one that reads the directory.
    auto openFds = [] {
        std::set<int> fds;
        DIR* dir = ::opendir("/proc/self/fd");
        REQUIRE(dir != nullptr);
        while (auto const* entry = ::readdir(dir))
        {
            if (entry->d_name[0] != '.' && std::atoi(entry->d_name) != ::dirfd(dir))
            {
                fds.insert(std::atoi(entry->d_name));
            }
        }
        ::closedir(dir);
        return fds;
    };
    auto const before = openFds();
    std::atomic<bool> release{false};
    TestServer server([&](HttpRequest const&) {
        HttpResponse response;
        // Holds the connection open while the test looks at the descriptors.
        response.stream = [&](HttpResponse::StreamWriter const& write) {
            while (!release.load())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            write("x", 1);
        };
        return response;
    });
    std::thread client([&] {
        HttpClient http(localUrl(server.port()));
        (void)http.request("GET", "/hold");
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    int checked = 0;
    for (int fd : openFds())
    {
        if (before.count(fd) != 0U)
        {
            continue;
        }
        char link[256] = {};
        auto const n = ::readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), link, sizeof(link) - 1);
        if (n <= 0 || std::string(link, static_cast<std::size_t>(n)).rfind("socket:", 0) != 0)
        {
            continue;
        }
        int const flags = ::fcntl(fd, F_GETFD);
        CAPTURE(fd);
        CHECK((flags >= 0 && (flags & FD_CLOEXEC) != 0));
        ++checked;
    }
    // The listening socket, the client's and the accepted connection.
    CHECK(checked >= 3);
    release.store(true);
    client.join();
}

TEST_CASE("worker client: a 206 that does not continue the part is not written, the caller starts over")
{
    std::string const file = "0123456789abcdefghij";
    TestServer server([&](HttpRequest const& request) {
        HttpResponse response;
        response.status = 206;
        // Asked from byte 10, answers from byte 5.
        response.headers.emplace_back("Content-Range", "bytes 5-19/20");
        response.body = file.substr(5);
        (void)request;
        return response;
    });
    WorkerClient client("w1", localUrl(server.port()), "secret-a");
    std::size_t written = 0;
    auto const answer = client.file("n.export-1", 10, [&](int, char const*, std::size_t size) {
        written += size;
        return true;
    });
    CHECK(answer.rangeMismatch);
    CHECK(written == 0);
    CHECK(answer.bodyBytes == 0);
    CHECK(answer.call.error.find("does not start at byte 10") != std::string::npos);
}
