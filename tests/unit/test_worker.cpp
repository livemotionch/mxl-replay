#include <doctest/doctest.h>

#include "config/config.hpp"
#include "media/picture.hpp"
#include "util/sha256.hpp"
#include "util/sha1.hpp"
#include "worker/exportjob.hpp"
#include "worker/protocol.hpp"
#include "worker/worker.hpp"

extern "C" {
#include <libavformat/avformat.h>
}

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <new>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace replay;
using namespace replay::worker;

namespace
{
std::vector<std::uint8_t> bytesOf(std::string const& text)
{
    return {text.begin(), text.end()};
}

FrameRecord record(RecordKind kind, std::string key, std::string picture, std::string audio = {})
{
    FrameRecord r;
    r.kind = kind;
    r.key = std::move(key);
    r.picture = bytesOf(picture);
    r.audio = bytesOf(audio);
    return r;
}

bool sameRecord(FrameRecord const& a, FrameRecord const& b)
{
    return a.kind == b.kind && a.key == b.key && a.picture == b.picture && a.audio == b.audio;
}

// A flat grey JPEG picture with luma `y`.
std::vector<std::uint8_t> greyPicture(std::uint16_t y, int width = 64, int height = 32)
{
    Frame10 frame;
    frame.allocate(width, height);
    frame.fill(y, 512, 512);
    PictureSettings settings;
    settings.jpegQuality = 95;
    return encodePicture422(frame, settings);
}

std::string sourcesBody(std::vector<std::pair<std::string, std::vector<std::uint8_t>>> const& sources)
{
    std::string body;
    for (auto const& [key, picture] : sources)
    {
        appendFrameRecord(body, RecordKind::Source, key, picture.data(), picture.size());
    }
    return body;
}

RenderSpec renderSpec(int items, std::int64_t startIndex = 0)
{
    RenderSpec spec;
    spec.width = 64;
    spec.height = 32;
    spec.quality = 95;
    spec.startIndex = startIndex;
    for (int i = 0; i < items; ++i)
    {
        // Two in-betweens per pair: s0-s1, s0-s1, s1-s2, s1-s2, …
        spec.items.push_back(RenderItem{i, "cam1:" + std::to_string(i / 2), "cam1:" + std::to_string(i / 2 + 1), i % 2 == 0 ? 0.25 : 0.75});
    }
    return spec;
}

std::string renderBody(RenderSpec const& spec)
{
    JobRequest request;
    request.kind = JobKind::Render;
    request.render = spec;
    return request.toJson();
}

struct TempDir
{
    std::filesystem::path path;
    TempDir()
    {
        std::random_device random;
        path = std::filesystem::temp_directory_path() / ("mxl-replay-worker-test-" + std::to_string(random()) + std::to_string(::getpid()));
        std::filesystem::create_directories(path);
    }
    ~TempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

struct Fixture
{
    TempDir dir;
    std::unique_ptr<Worker> worker;

    explicit Fixture(std::function<void(WorkerConfig&)> const& adjust = {})
    {
        WorkerConfig config;
        config.port = 0;
        config.tokens = {{"secret-a", "replay-a"}, {"secret-b", "replay-b"}};
        config.scratchDir = dir.path.string();
        config.fakeEngine = "blend";
        config.resultsIdleMs = 2000;
        if (adjust)
        {
            adjust(config);
        }
        worker = std::make_unique<Worker>(config);
        worker->start();
    }

    // The job's scratch directory (`jobs/<key>~<serial>`); a path that does not exist when there is none.
    std::filesystem::path jobDir(std::string const& key) const
    {
        std::error_code ec;
        for (auto const& entry : std::filesystem::directory_iterator(dir.path / "jobs", ec))
        {
            auto const name = entry.path().filename().string();
            if (name.rfind(key + "~", 0) == 0 && name.find('~', key.size() + 1) == std::string::npos)
            {
                return entry.path();
            }
        }
        return dir.path / "jobs" / key;
    }

    HttpResponse call(std::string const& method, std::string const& path, std::string body = {}, std::string const& token = "secret-a")
    {
        HttpRequest request;
        request.method = method;
        auto const q = path.find('?');
        request.path = path.substr(0, q);
        request.query = q == std::string::npos ? std::string{} : path.substr(q + 1);
        request.body = std::move(body);
        if (!token.empty())
        {
            request.headers["authorization"] = "Bearer " + token;
        }
        return worker->handle(request);
    }

    JobStatus jobStatus(std::string const& key, std::string const& token = "secret-a")
    {
        auto const response = call("GET", "/v1/jobs/" + key, {}, token);
        JobStatus status;
        std::string error;
        status.state = "<" + std::to_string(response.status) + ">";
        if (response.status == 200)
        {
            CHECK(JobStatus::fromJson(response.body, status, error));
        }
        return status;
    }

    // Reads a results stream to its end, the records as they came.
    std::vector<FrameRecord> results(std::string const& key, std::int64_t from = 0, std::string const& token = "secret-a")
    {
        auto const response = call("GET", "/v1/jobs/" + key + "/results?from=" + std::to_string(from), {}, token);
        std::vector<FrameRecord> out;
        REQUIRE(response.stream);
        FrameRecordDecoder decoder;
        response.stream([&](char const* data, std::size_t size) {
            // Fed in odd pieces, as from a socket.
            for (std::size_t at = 0; at < size; at += 7)
            {
                REQUIRE(decoder.feed(data + at, std::min<std::size_t>(7, size - at), out));
            }
            return true;
        });
        CHECK(decoder.atBoundary());
        return out;
    }

    void waitFor(std::string const& key, std::string const& state, int ms = 5000)
    {
        auto const until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (jobStatus(key).state != state && std::chrono::steady_clock::now() < until)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(jobStatus(key).state == state);
    }

    std::string uploadAll(std::string const& key, RenderSpec const& spec)
    {
        std::vector<std::pair<std::string, std::vector<std::uint8_t>>> sources;
        for (auto const& source : spec.neededSources())
        {
            // cam1:n has luma 100 + 100·n.
            auto const n = std::stoi(source.substr(5));
            sources.emplace_back(source, greyPicture(static_cast<std::uint16_t>(100 + 100 * n)));
        }
        auto const response = call("POST", "/v1/jobs/" + key + "/sources", sourcesBody(sources));
        CHECK(response.status == 200);
        return response.body;
    }
};

// A raw HTTP/1.1 exchange on 127.0.0.1: the status and the body (de-chunked when chunked).
std::pair<int, std::string> rawHttp(int port, std::string const& request)
{
    int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    std::size_t sent = 0;
    while (sent < request.size())
    {
        auto const n = ::send(fd, request.data() + sent, request.size() - sent, MSG_NOSIGNAL);
        REQUIRE(n > 0);
        sent += static_cast<std::size_t>(n);
    }
    std::string response;
    char buf[65536];
    ssize_t n = 0;
    while ((n = ::recv(fd, buf, sizeof(buf), 0)) > 0)
    {
        response.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    auto const headEnd = response.find("\r\n\r\n");
    REQUIRE(headEnd != std::string::npos);
    auto const head = response.substr(0, headEnd);
    int const status = std::atoi(response.c_str() + response.find(' ') + 1);
    auto body = response.substr(headEnd + 4);
    if (head.find("Transfer-Encoding: chunked") != std::string::npos)
    {
        std::string plain;
        std::size_t at = 0;
        while (true)
        {
            auto const eol = body.find("\r\n", at);
            REQUIRE(eol != std::string::npos);
            auto const size = std::stoul(body.substr(at, eol - at), nullptr, 16);
            if (size == 0)
            {
                break;
            }
            plain += body.substr(eol + 2, size);
            at = eol + 2 + size + 2;
        }
        body = plain;
    }
    return {status, body};
}
} // namespace

// ------------------------------------------------------------------------------------------------ frame records

TEST_CASE("frame records: encode and decode, split at every byte")
{
    std::vector<FrameRecord> const input = {
        record(RecordKind::Source, "cam1:1000", "picture-one", "audio-bytes!"),
        record(RecordKind::Source, "", "", ""),
        record(RecordKind::Result, "17", std::string(3000, 'x')),
        record(RecordKind::End, "done", ""),
    };
    std::string stream;
    for (auto const& r : input)
    {
        appendFrameRecord(stream, r);
    }
    // The layout: u32 kind | u32 key length | key | u64 picture bytes | picture | u32 audio bytes | audio, little endian.
    CHECK(stream.substr(0, 8) == std::string("\x01\x00\x00\x00\x09\x00\x00\x00", 8));
    CHECK(stream.substr(8, 9) == "cam1:1000");
    CHECK(stream.substr(17, 8) == std::string("\x0b\x00\x00\x00\x00\x00\x00\x00", 8));
    CHECK(encodeFrameRecord(input[0]).size() == 4 + 4 + 9 + 8 + 11 + 4 + 12);

    SUBCASE("whole")
    {
        FrameRecordDecoder decoder;
        std::vector<FrameRecord> out;
        REQUIRE(decoder.feed(stream.data(), stream.size(), out));
        REQUIRE(out.size() == input.size());
        for (std::size_t i = 0; i < input.size(); ++i)
        {
            CHECK(sameRecord(out[i], input[i]));
        }
        CHECK(decoder.atBoundary());
    }
    SUBCASE("one byte at a time")
    {
        FrameRecordDecoder decoder;
        std::vector<FrameRecord> out;
        for (char c : stream)
        {
            REQUIRE(decoder.feed(&c, 1, out));
        }
        REQUIRE(out.size() == input.size());
        for (std::size_t i = 0; i < input.size(); ++i)
        {
            CHECK(sameRecord(out[i], input[i]));
        }
    }
    SUBCASE("every two-piece split")
    {
        for (std::size_t cut = 0; cut <= stream.size(); ++cut)
        {
            FrameRecordDecoder decoder;
            std::vector<FrameRecord> out;
            REQUIRE(decoder.feed(stream.data(), cut, out));
            REQUIRE(decoder.feed(stream.data() + cut, stream.size() - cut, out));
            REQUIRE(out.size() == input.size());
            CHECK(sameRecord(out[2], input[2]));
            CHECK(decoder.atBoundary());
        }
    }
    SUBCASE("a stream cut inside a record is not at a boundary")
    {
        FrameRecordDecoder decoder;
        std::vector<FrameRecord> out;
        REQUIRE(decoder.feed(stream.data(), 20, out));
        CHECK(out.empty());
        CHECK_FALSE(decoder.atBoundary());
    }
}

TEST_CASE("frame records: malformed streams fail")
{
    std::vector<FrameRecord> out;
    {
        FrameRecordDecoder decoder;
        std::string bad("\x09\x00\x00\x00", 4);
        CHECK_FALSE(decoder.feed(bad.data(), bad.size(), out));
        CHECK(decoder.error().find("kind") != std::string::npos);
        // Stays failed.
        auto const good = encodeFrameRecord(record(RecordKind::Source, "a", "b"));
        CHECK_FALSE(decoder.feed(good.data(), good.size(), out));
    }
    {
        FrameRecordDecoder::Limits limits;
        limits.maxPicture = 10;
        FrameRecordDecoder decoder(limits);
        auto const big = encodeFrameRecord(record(RecordKind::Source, "a", std::string(11, 'p')));
        CHECK_FALSE(decoder.feed(big.data(), big.size(), out));
    }
    {
        FrameRecordDecoder::Limits limits;
        limits.maxKey = 4;
        FrameRecordDecoder decoder(limits);
        auto const longKey = encodeFrameRecord(record(RecordKind::Source, "abcde", "p"));
        CHECK_FALSE(decoder.feed(longKey.data(), longKey.size(), out));
    }
    CHECK(out.empty());
}

TEST_CASE("frame records: audio as float32 bytes")
{
    std::vector<float> const samples = {0.f, -1.f, 0.5f, 1e-7f, 123.25f};
    auto const bytes = audioToBytes(samples);
    CHECK(bytes.size() == 20);
    CHECK(bytes[4] == 0x00);
    CHECK(bytes[7] == 0xbf); // -1.0f = 0xbf800000, little endian
    std::vector<float> back;
    CHECK(audioFromBytes(bytes, back));
    CHECK(back == samples);
    CHECK_FALSE(audioFromBytes(std::vector<std::uint8_t>(3), back));
}

// ----------------------------------------------------------------------------------------------- specs and keys

TEST_CASE("protocol: job keys and versions")
{
    CHECK(validJobKey("3f2a9c1e-1111-4222-8333-444455556666.render-12"));
    CHECK(validJobKey("a"));
    CHECK_FALSE(validJobKey(""));
    CHECK_FALSE(validJobKey(".hidden"));
    CHECK_FALSE(validJobKey("a..b"));
    CHECK_FALSE(validJobKey("a/b"));
    CHECK_FALSE(validJobKey("a b"));
    CHECK_FALSE(validJobKey(std::string(201, 'a')));
    CHECK(validSourceKey("cam1:1700000000000000000"));
    CHECK_FALSE(validSourceKey(""));
    CHECK_FALSE(validSourceKey("a\nb"));
    CHECK(protocolMajor("1.0") == 1);
    CHECK(protocolMajor("2.13") == 2);
    CHECK_FALSE(protocolMajor("1"));
    CHECK_FALSE(protocolMajor("x.0"));
    CHECK(protocolMajor(kProtocolVersion) == kProtocolMajor);
}

TEST_CASE("protocol: render spec JSON round trip and validation")
{
    auto spec = renderSpec(5, 2);
    spec.items[1].phase = 0.1 + 0.2; // not a short decimal: must come back exactly
    spec.codec = "vmx";
    spec.engine = "rife";
    Json json;
    REQUIRE(parseJson(spec.toJson(), json));
    RenderSpec back;
    std::string error;
    REQUIRE(RenderSpec::fromJson(json, back, error));
    CHECK(back == spec);

    auto const pending = spec.pendingItems();
    REQUIRE(pending.size() == 3);
    CHECK(pending.front().index == 2);
    // Items 2, 3, 4 need pairs 1-2 and 2-3.
    CHECK(spec.neededSources() == std::vector<std::string>{"cam1:1", "cam1:2", "cam1:3"});
    CHECK(renderSpec(4).neededSources() == std::vector<std::string>{"cam1:0", "cam1:1", "cam1:2"});

    auto refuse = [](std::string const& text) {
        Json j;
        REQUIRE(parseJson(text, j));
        RenderSpec s;
        std::string e;
        CHECK_FALSE(RenderSpec::fromJson(j, s, e));
        CHECK_FALSE(e.empty());
    };
    refuse(R"({"engine":"rife","width":64,"height":32,"items":[]})");
    refuse(R"({"engine":"rife","width":64,"height":32,"items":[{"index":0,"a":"x","b":"y","phase":0}]})");
    refuse(R"({"engine":"rife","width":64,"height":32,"items":[{"index":0,"a":"x","b":"y","phase":1}]})");
    refuse(R"({"engine":"rife","width":64,"height":32,"items":[{"index":1,"a":"x","b":"y","phase":0.5},{"index":1,"a":"x","b":"y","phase":0.5}]})");
    refuse(R"({"engine":"rife","width":64,"height":32,"codec":"png","items":[{"index":0,"a":"x","b":"y","phase":0.5}]})");
    refuse(R"({"engine":"rife","width":63,"height":32,"items":[{"index":0,"a":"x","b":"y","phase":0.5}]})");
    refuse(R"({"engine":"rife","height":32,"items":[{"index":0,"a":"x","b":"y","phase":0.5}]})");
    refuse(R"({"engine":"rife","width":64,"height":32,"start_index":-1,"items":[{"index":0,"a":"x","b":"y","phase":0.5}]})");
    refuse(R"({"engine":"rife","width":64,"height":32,"items":[{"index":0,"a":"","b":"y","phase":0.5}]})");
    // Defaults: quality 92, codec jpeg, start_index 0.
    Json minimal;
    REQUIRE(parseJson(R"({"engine":"rife","width":64,"height":32,"items":[{"index":0,"a":"x","b":"y","phase":0.5}]})", minimal));
    RenderSpec defaults;
    REQUIRE(RenderSpec::fromJson(minimal, defaults, error));
    CHECK(defaults.quality == 92);
    CHECK(defaults.codec == "jpeg");
    CHECK(defaults.startIndex == 0);
}

TEST_CASE("protocol: export spec and job request JSON round trip")
{
    ExportSpec spec;
    spec.quality = 80;
    spec.codec = "vmx";
    spec.format = "prores";
    spec.fpsNum = 60000;
    spec.fpsDen = 1001;
    spec.audioChannels = 8;
    spec.allowGpu = false;
    spec.audio = true;
    spec.frames.push_back(ExportFrame{"cam1:0", std::nullopt, std::nullopt});
    spec.frames.push_back(ExportFrame{"cam1:0", std::string("cam1:1"), 0.5});
    spec.frames.push_back(ExportFrame{"cam1:1", std::nullopt, std::nullopt});
    JobRequest request;
    request.kind = JobKind::Export;
    request.exports = spec;
    JobRequest back;
    std::string error;
    REQUIRE(JobRequest::fromJson(request.toJson(), back, error));
    CHECK(back.kind == JobKind::Export);
    CHECK(back.exports == spec);
    CHECK(back == request);
    CHECK(spec.neededSources() == std::vector<std::string>{"cam1:0", "audio/0", "cam1:1", "audio/1", "audio/2"});

    JobRequest render;
    render.render = renderSpec(3);
    REQUIRE(JobRequest::fromJson(render.toJson(), back, error));
    CHECK(back == render);
    CHECK_FALSE(back == request);

    CHECK_FALSE(JobRequest::fromJson(R"({"kind":"export","spec":{"format":"mp4","width":64,"height":32,"fps_num":50,"fps_den":1,"frames":[{"a":"x","b":"y"}]}})", back, error));
    CHECK_FALSE(JobRequest::fromJson(R"({"kind":"export","spec":{"format":"avi","width":64,"height":32,"fps_num":50,"fps_den":1,"frames":[{"a":"x"}]}})", back, error));
    CHECK_FALSE(JobRequest::fromJson(R"({"kind":"film","spec":{}})", back, error));
    // quality and codec are optional; a picture key may not look like an audio key.
    REQUIRE(JobRequest::fromJson(R"({"kind":"export","spec":{"format":"mp4","width":64,"height":32,"fps_num":50,"fps_den":1,"frames":[{"a":"x"}]}})", back, error));
    CHECK(back.exports.quality == 92);
    CHECK(back.exports.codec == "jpeg");
    CHECK_FALSE(JobRequest::fromJson(R"({"kind":"export","spec":{"format":"mp4","width":64,"height":32,"fps_num":50,"fps_den":1,"frames":[{"a":"audio/0"}]}})", back, error));
    CHECK_FALSE(JobRequest::fromJson(R"({"kind":"export","spec":{"format":"mp4","width":64,"height":32,"fps_num":50,"fps_den":1,"codec":"png","frames":[{"a":"x"}]}})", back, error));
    CHECK_FALSE(JobRequest::fromJson(R"({"kind":"export","spec":{"format":"mp4","width":64,"height":32,"fps_num":50,"fps_den":1,"quality":0,"frames":[{"a":"x"}]}})", back, error));

    CHECK_FALSE(JobRequest::fromJson("not json", back, error));
}

TEST_CASE("protocol: status documents round trip")
{
    JobStatus status;
    status.key = "node.render-1";
    status.state = "running";
    status.phase = "rendering";
    status.progress = 0.25;
    status.haveSources = 3;
    status.sourcesTotal = 3;
    status.resultsReady = 2;
    status.resultsTotal = 8;
    status.startIndex = 4;
    status.nextIndex = 6;
    status.error = "a \"quoted\" reason";
    status.leaseExpiresNs = 1764000000123456789ull;
    JobStatus back;
    std::string error;
    REQUIRE(JobStatus::fromJson(status.toJson(), back, error));
    CHECK(back == status);
    status.kind = JobKind::Export;
    status.fileBytes = 123456789012;
    status.fileSha256 = "47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU=";
    status.encoder = "x264";
    status.fileExpiresNs = 1764000000999999999ull;
    REQUIRE(JobStatus::fromJson(status.toJson(), back, error));
    CHECK(back == status);

    WorkerStatus worker;
    worker.version = "1.8.7";
    worker.gpuName = "NVIDIA RTX A4000";
    worker.gpuMemoryMb = 16376;
    worker.engines = {"rife"};
    worker.codecs = {"jpeg", "vmx"};
    worker.renderSlots = 2;
    worker.queuedRenders = 3;
    worker.runningRenders = 1;
    worker.formats = {"mp4", "prores"};
    worker.exportSlots = 2;
    worker.queuedExports = 4;
    worker.runningExports = 2;
    worker.accepting = false;
    worker.fakeEngine = "blend";
    WorkerStatus workerBack;
    REQUIRE(WorkerStatus::fromJson(worker.toJson(), workerBack, error));
    CHECK(workerBack == worker);
    WorkerStatus noGpu;
    REQUIRE(WorkerStatus::fromJson(WorkerStatus{}.toJson(), noGpu, error));
    CHECK(noGpu.gpuName.empty());
}

// -------------------------------------------------------------------------------------------------- config

TEST_CASE("worker tokens file: read again when it changes, no restart")
{
    TempDir files;
    auto const path = files.path / "tokens";
    auto write = [&](std::string const& text) {
        // As the stack writes it: a new file renamed over the old one.
        auto const tmp = files.path / "tokens.tmp";
        std::ofstream(tmp, std::ios::binary | std::ios::trunc) << text;
        std::filesystem::rename(tmp, path);
    };
    Fixture f([&](WorkerConfig& c) {
        c.tokens = {{"secret-a", "replay-a"}};
        c.tokensFile = path.string();
    });
    // No file yet: WORKER_TOKENS only.
    CHECK(f.call("GET", "/v1/status").status == 200);
    CHECK(f.call("GET", "/v1/status", {}, "paired-token-1").status == 401);
    write("replay1:paired-token-1\nreplay2:paired-token-2\n");
    CHECK(f.worker->reloadTokens());
    CHECK(f.call("GET", "/v1/status", {}, "paired-token-1").status == 200);
    CHECK(f.call("GET", "/v1/status", {}, "paired-token-2").status == 200);
    CHECK(f.call("GET", "/v1/status").status == 200);
    CHECK(f.worker->clients() == std::vector<std::string>{"replay-a", "replay1", "replay2"});
    CHECK_FALSE(f.worker->reloadTokens()); // unchanged
    // Unpaired: its token stops working at once.
    write("replay2:paired-token-2");
    CHECK(f.worker->reloadTokens());
    CHECK(f.call("GET", "/v1/status", {}, "paired-token-1").status == 401);
    CHECK(f.call("GET", "/v1/status", {}, "paired-token-2").status == 200);
    // A file that does not parse keeps the tokens in use.
    write("garbage without colon");
    CHECK_FALSE(f.worker->reloadTokens());
    CHECK(f.call("GET", "/v1/status", {}, "paired-token-2").status == 200);
    // Gone: WORKER_TOKENS only again.
    std::filesystem::remove(path);
    CHECK(f.worker->reloadTokens());
    CHECK(f.call("GET", "/v1/status", {}, "paired-token-2").status == 401);
    CHECK(f.call("GET", "/v1/status").status == 200);
}

TEST_CASE("worker config: tokens and environment")
{
    std::map<std::string, std::string> tokens;
    std::string error;
    CHECK(parseWorkerTokens("replay-a:abc, replay-b:def", tokens, error));
    CHECK(tokens == std::map<std::string, std::string>{{"abc", "replay-a"}, {"def", "replay-b"}});
    CHECK_FALSE(parseWorkerTokens("", tokens, error));
    CHECK_FALSE(parseWorkerTokens("nocolon", tokens, error));
    CHECK_FALSE(parseWorkerTokens("a:x,a:y", tokens, error));
    CHECK_FALSE(parseWorkerTokens("a:x,b:x", tokens, error));
    CHECK(error.find('x') == std::string::npos); // never the token
    CHECK_FALSE(parseWorkerTokens("a b:x", tokens, error));

    std::map<std::string, std::string> env{{"WORKER_TOKENS", "r1:t1"}};
    auto get = [&](char const* name) -> char const* {
        auto const it = env.find(name);
        return it == env.end() ? nullptr : it->second.c_str();
    };
    auto const config = workerConfigFromEnv(get);
    CHECK(config.port == 8160);
    CHECK(config.scratchDir == "/data/worker");
    CHECK(config.maxRenders == 1);
    CHECK(config.maxExports == 1);
    CHECK(config.leaseMs == 60000);
    CHECK(config.keepFilesMs == 24ll * 3600 * 1000);
    CHECK(config.fakeEngine.empty());

    auto exitCode = [&](std::string const& name, std::string const& value) {
        auto saved = env;
        env[name] = value;
        int code = 0;
        try
        {
            (void)workerConfigFromEnv(get);
        }
        catch (StartupError const& e)
        {
            code = e.code();
        }
        env = saved;
        return code;
    };
    CHECK(exitCode("WORKER_TOKENS", "") == 78);
    // With a tokens file WORKER_TOKENS may be empty (the file brings them, live).
    env["WORKER_TOKENS_FILE"] = "/run/livemixer/worker-tokens";
    CHECK(exitCode("WORKER_TOKENS", "") == 0);
    CHECK(workerConfigFromEnv(get).tokensFile == "/run/livemixer/worker-tokens");
    env.erase("WORKER_TOKENS_FILE");
    CHECK(exitCode("WORKER_PORT", "0") == 78);
    CHECK(exitCode("WORKER_PORT", "http") == 78);
    CHECK(exitCode("WORKER_SCRATCH_DIR", "/") == 78);
    CHECK(exitCode("WORKER_SCRATCH_DIR", "relative") == 78);
    CHECK(exitCode("WORKER_MAX_RENDERS", "0") == 78);
    CHECK(exitCode("WORKER_LEASE_S", "1") == 78);
    CHECK(exitCode("WORKER_FAKE_ENGINE", "rife") == 78);
    CHECK(exitCode("WORKER_FAKE_ENGINE", "blend") == 0);
    CHECK(exitCode("WORKER_LEASE_S", "30") == 0);
    CHECK(exitCode("WORKER_KEEP_FILES_H", "0") == 78);
    CHECK(exitCode("WORKER_MAX_EXPORTS", "0") == 0);
    CHECK(exitCode("WORKER_RENDER_MAX_FPS", "fast") == 78);
    CHECK(exitCode("WORKER_RENDER_MAX_FPS", "-1") == 78);
    CHECK(exitCode("WORKER_RENDER_MAX_FPS", "12x") == 78);
    CHECK(exitCode("WORKER_RENDER_MAX_FPS", "1001") == 78);
    CHECK(exitCode("WORKER_RENDER_MAX_FPS", "0") == 0);
    CHECK(workerConfigFromEnv(get).renderMaxFps == 0);
    env["WORKER_RENDER_MAX_FPS"] = "12.5";
    CHECK(workerConfigFromEnv(get).renderMaxFps == 12.5);
    env["WORKER_KEEP_FILES_H"] = "2";
    CHECK(workerConfigFromEnv(get).keepFilesMs == 2ll * 3600 * 1000);
}

// -------------------------------------------------------------------------------------------- the worker

TEST_CASE("worker: authentication")
{
    Fixture f;
    CHECK(f.call("GET", "/livez", {}, "").status == 200);
    CHECK(f.call("GET", "/metrics", {}, "").status == 200);
    auto const anonymous = f.call("GET", "/v1/status", {}, "");
    CHECK(anonymous.status == 401);
    CHECK(f.call("GET", "/v1/status", {}, "wrong").status == 401);
    CHECK(f.call("GET", "/v1/status", {}, "secret-a-longer").status == 401);
    CHECK(f.call("PUT", "/v1/jobs/n.render-1", renderBody(renderSpec(2)), "").status == 401);
    auto const ok = f.call("GET", "/v1/status");
    REQUIRE(ok.status == 200);
    WorkerStatus status;
    std::string error;
    REQUIRE(WorkerStatus::fromJson(ok.body, status, error));
    CHECK(status.protocol == "1.0");
    CHECK(status.engines == std::vector<std::string>{"rife"});
    CHECK(status.fakeEngine == "blend");
    CHECK(status.accepting);
    CHECK(f.call("GET", "/metrics", {}, "").body.find("mxl_replay_worker_unauthorized_total 4") != std::string::npos);

    // A job belongs to its client: another client neither sees it nor takes its key.
    CHECK(f.call("PUT", "/v1/jobs/n.render-1", renderBody(renderSpec(2))).status == 201);
    CHECK(f.call("GET", "/v1/jobs/n.render-1", {}, "secret-b").status == 404);
    CHECK(f.call("DELETE", "/v1/jobs/n.render-1", {}, "secret-b").status == 404);
    CHECK(f.call("PUT", "/v1/jobs/n.render-1", renderBody(renderSpec(2)), "secret-b").status == 409);
    CHECK(f.jobStatus("n.render-1").state == "waiting");
}

TEST_CASE("worker: submit, idempotent resubmit, conflict, missing sources, render with the fake engine")
{
    Fixture f;
    auto const spec = renderSpec(6);
    auto const body = renderBody(spec);
    CHECK(f.call("PUT", "/v1/jobs/bad key", body).status == 400);
    CHECK(f.call("PUT", "/v1/jobs/n.render-1", "{\"kind\":\"render\",\"spec\":{}}").status == 400);
    auto const created = f.call("PUT", "/v1/jobs/n.render-1", body);
    REQUIRE(created.status == 201);
    JobStatus status;
    std::string error;
    REQUIRE(JobStatus::fromJson(created.body, status, error));
    CHECK(status.state == "waiting");
    CHECK(status.sourcesTotal == 4);
    CHECK(status.resultsTotal == 6);
    CHECK(status.leaseExpiresNs > 0);

    CHECK(f.call("PUT", "/v1/jobs/n.render-1", body).status == 200);
    auto other = spec;
    other.items[0].phase = 0.3;
    CHECK(f.call("PUT", "/v1/jobs/n.render-1", renderBody(other)).status == 409);

    auto missing = f.call("GET", "/v1/jobs/n.render-1/missing");
    CHECK(missing.body == R"({"missing":["cam1:0","cam1:1","cam1:2","cam1:3"]})");
    // Part of the sources: the job waits.
    auto const part = sourcesBody({{"cam1:0", greyPicture(100)}, {"cam1:1", greyPicture(200)}});
    CHECK(f.call("POST", "/v1/jobs/n.render-1/sources", part).status == 200);
    CHECK(f.call("GET", "/v1/jobs/n.render-1/missing").body == R"({"missing":["cam1:2","cam1:3"]})");
    CHECK(f.jobStatus("n.render-1").state == "waiting");
    // A key the job does not need, and a truncated body, are refused.
    CHECK(f.call("POST", "/v1/jobs/n.render-1/sources", sourcesBody({{"cam9:9", greyPicture(100)}})).status == 400);
    auto truncated = sourcesBody({{"cam1:2", greyPicture(300)}});
    truncated.resize(truncated.size() - 3);
    CHECK(f.call("POST", "/v1/jobs/n.render-1/sources", truncated).status == 400);

    // The rest (again with the first two: stored once), from a body file as HttpServer hands it over.
    auto const all = sourcesBody(
        {{"cam1:0", greyPicture(100)}, {"cam1:1", greyPicture(200)}, {"cam1:2", greyPicture(300)}, {"cam1:3", greyPicture(400)}});
    auto const file = f.dir.path / "body";
    std::ofstream(file, std::ios::binary) << all;
    HttpRequest upload;
    upload.method = "POST";
    upload.path = "/v1/jobs/n.render-1/sources";
    upload.headers["authorization"] = "Bearer secret-a";
    upload.bodyPath = file.string();
    CHECK(f.worker->handle(upload).status == 200);
    CHECK(f.call("GET", "/v1/jobs/n.render-1/missing").body == R"({"missing":[]})");

    auto const records = f.results("n.render-1");
    REQUIRE(records.size() == 7);
    for (int i = 0; i < 6; ++i)
    {
        CHECK(records[static_cast<std::size_t>(i)].kind == RecordKind::Result);
        CHECK(records[static_cast<std::size_t>(i)].key == std::to_string(i));
        Frame10 frame;
        auto const& picture = records[static_cast<std::size_t>(i)].picture;
        REQUIRE(decodePicture422(picture.data(), picture.size(), frame));
        CHECK(frame.width == 64);
        CHECK(frame.height == 32);
        // Item i blends cam1:i/2 (luma 100 + 100·(i/2)) toward the next by 0.25 or 0.75.
        double const expected = 100 + 100 * (i / 2) + (i % 2 == 0 ? 25 : 75);
        CHECK(std::abs(frame.y[frame.y.size() / 2] - expected) < 6);
    }
    CHECK(records.back().kind == RecordKind::End);
    CHECK(records.back().key == "done");
    status = f.jobStatus("n.render-1");
    CHECK(status.state == "done");
    CHECK(status.progress == 1.0);
    CHECK(status.nextIndex == -1);

    // Continue from the middle: only the rest.
    auto const tail = f.results("n.render-1", 4);
    REQUIRE(tail.size() == 3);
    CHECK(tail[0].key == "4");
    CHECK(tail[1].key == "5");

    // Done, then deleted: the scratch goes.
    CHECK(f.call("DELETE", "/v1/jobs/n.render-1").status == 200);
    CHECK(f.call("GET", "/v1/jobs/n.render-1").status == 404);
    f.worker->expireLeases();
    CHECK_FALSE(std::filesystem::exists(f.jobDir("n.render-1")));
    // The key is free again.
    CHECK(f.call("PUT", "/v1/jobs/n.render-1", renderBody(other)).status == 201);
}

TEST_CASE("worker: start_index renders only the rest")
{
    Fixture f;
    auto const spec = renderSpec(6, 3);
    REQUIRE(f.call("PUT", "/v1/jobs/n.render-2", renderBody(spec)).status == 201);
    // Items 3, 4, 5: pairs 1-2 and 2-3.
    CHECK(f.call("GET", "/v1/jobs/n.render-2/missing").body == R"({"missing":["cam1:1","cam1:2","cam1:3"]})");
    f.uploadAll("n.render-2", spec);
    auto const records = f.results("n.render-2", 0);
    REQUIRE(records.size() == 4);
    CHECK(records[0].key == "3");
    CHECK(records[1].key == "4");
    CHECK(records[2].key == "5");
    CHECK(records[3].key == "done");
    auto const status = f.jobStatus("n.render-2");
    CHECK(status.startIndex == 3);
    CHECK(status.resultsReady == 3);
    CHECK(status.resultsTotal == 3);
}

TEST_CASE("worker: cancel stops the render and ends the stream")
{
    Fixture f([](WorkerConfig& c) { c.fakeDelayMs = 100; });
    auto const spec = renderSpec(40);
    REQUIRE(f.call("PUT", "/v1/jobs/n.render-3", renderBody(spec)).status == 201);
    f.uploadAll("n.render-3", spec);
    f.waitFor("n.render-3", "running");
    std::vector<FrameRecord> records;
    std::thread reader([&] { records = f.results("n.render-3"); });
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    auto const deleted = f.call("DELETE", "/v1/jobs/n.render-3");
    CHECK(deleted.status == 200);
    JobStatus status;
    std::string error;
    REQUIRE(JobStatus::fromJson(deleted.body, status, error));
    CHECK(status.state == "cancelled");
    reader.join();
    REQUIRE_FALSE(records.empty());
    CHECK(records.size() < 41);
    CHECK(records.back().kind == RecordKind::End);
    CHECK(records.back().key == "cancelled");
    CHECK(f.call("GET", "/v1/jobs/n.render-3").status == 404);
    // The runner stops and the scratch goes.
    auto const until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::filesystem::exists(f.jobDir("n.render-3")) && std::chrono::steady_clock::now() < until)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK_FALSE(std::filesystem::exists(f.jobDir("n.render-3")));
    CHECK(f.worker->status().runningRenders == 0);
}

TEST_CASE("worker: the lease expires without requests")
{
    Fixture f([](WorkerConfig& c) {
        c.leaseMs = 300;
        c.fakeDelayMs = 50;
    });
    auto const spec = renderSpec(100);
    REQUIRE(f.call("PUT", "/v1/jobs/n.render-4", renderBody(spec)).status == 201);
    // Requests renew it.
    for (int i = 0; i < 4; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        CHECK(f.jobStatus("n.render-4").state == "waiting");
    }
    f.uploadAll("n.render-4", spec);
    f.waitFor("n.render-4", "running");
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    CHECK(f.call("GET", "/v1/jobs/n.render-4").status == 404);
    auto const until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::filesystem::exists(f.jobDir("n.render-4")) && std::chrono::steady_clock::now() < until)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK_FALSE(std::filesystem::exists(f.jobDir("n.render-4")));
    CHECK(f.call("GET", "/metrics", {}, "").body.find("mxl_replay_worker_leases_expired_total 1") != std::string::npos);
}

TEST_CASE("worker: a results stream ends after the idle time without an End record")
{
    Fixture f([](WorkerConfig& c) { c.resultsIdleMs = 150; });
    REQUIRE(f.call("PUT", "/v1/jobs/n.render-5", renderBody(renderSpec(2))).status == 201);
    auto const started = std::chrono::steady_clock::now();
    auto const records = f.results("n.render-5");
    CHECK(records.empty());
    CHECK(std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(140));
    CHECK(f.call("GET", "/v1/jobs/n.render-5/results?from=x").status == 400);
}

TEST_CASE("worker: queued jobs are taken round-robin per client")
{
    Fixture f([](WorkerConfig& c) { c.fakeDelayMs = 150; });
    auto const spec = renderSpec(1);
    REQUIRE(f.call("PUT", "/v1/jobs/a.render-1", renderBody(spec)).status == 201);
    f.uploadAll("a.render-1", spec);
    f.waitFor("a.render-1", "running");
    // While a.render-1 runs: a second job of replay-a, then one of replay-b.
    REQUIRE(f.call("PUT", "/v1/jobs/a.render-2", renderBody(spec)).status == 201);
    f.uploadAll("a.render-2", spec);
    REQUIRE(f.call("PUT", "/v1/jobs/b.render-1", renderBody(spec), "secret-b").status == 201);
    auto const sources = sourcesBody({{"cam1:0", greyPicture(100)}, {"cam1:1", greyPicture(200)}});
    REQUIRE(f.call("POST", "/v1/jobs/b.render-1/sources", sources, "secret-b").status == 200);
    CHECK(f.worker->status().queuedRenders == 2);
    // replay-b's job goes before replay-a's second one.
    auto const until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::string first;
    while (first.empty() && std::chrono::steady_clock::now() < until)
    {
        if (f.jobStatus("b.render-1", "secret-b").state != "queued")
        {
            first = "b";
        }
        else if (f.jobStatus("a.render-2").state != "queued")
        {
            first = "a";
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(first == "b");
    f.waitFor("a.render-2", "done");
}

TEST_CASE("worker: over HTTP, chunked results and a source upload to a body file")
{
    Fixture f;
    f.worker->listen();
    int const port = f.worker->port();
    REQUIRE(port > 0);
    CHECK(httpGetStatus("127.0.0.1", port, "/livez", 2000) == 200);
    CHECK(httpGetStatus("127.0.0.1", port, "/v1/status", 2000) == 401);

    auto const spec = renderSpec(3);
    auto const body = renderBody(spec);
    auto const auth = "Authorization: Bearer secret-a\r\n";
    auto put = rawHttp(port, "PUT /v1/jobs/n.render-6 HTTP/1.1\r\nHost: x\r\n" + std::string(auth) + "Content-Type: application/json\r\nContent-Length: " +
                                 std::to_string(body.size()) + "\r\n\r\n" + body);
    CHECK(put.first == 201);
    // Without a token the upload is refused before its body is read.
    auto const sources = sourcesBody({{"cam1:0", greyPicture(100)}, {"cam1:1", greyPicture(200)}, {"cam1:2", greyPicture(300)}});
    auto refused = rawHttp(port, "POST /v1/jobs/n.render-6/sources HTTP/1.1\r\nHost: x\r\nContent-Length: " + std::to_string(sources.size()) +
                                     "\r\nExpect: 100-continue\r\n\r\n");
    CHECK(refused.first == 401);
    auto posted = rawHttp(port, "POST /v1/jobs/n.render-6/sources HTTP/1.1\r\nHost: x\r\n" + std::string(auth) + "Content-Type: " + kFramesContentType +
                                    "\r\nContent-Length: " + std::to_string(sources.size()) + "\r\n\r\n" + sources);
    CHECK(posted.first == 200);
    auto results = rawHttp(port, "GET /v1/jobs/n.render-6/results?from=0 HTTP/1.1\r\nHost: x\r\n" + std::string(auth) + "\r\n");
    CHECK(results.first == 200);
    FrameRecordDecoder decoder;
    std::vector<FrameRecord> records;
    REQUIRE(decoder.feed(results.second.data(), results.second.size(), records));
    REQUIRE(records.size() == 4);
    CHECK(records[2].key == "2");
    CHECK(records[3].kind == RecordKind::End);
    CHECK(records[3].key == "done");
    // Nothing left in the uploads directory.
    CHECK(std::filesystem::is_empty(f.dir.path / "uploads"));
}

TEST_CASE("worker: the RIFE path renders on the slot's kept helper and follows its progress")
{
    TempDir tools;
    auto const helper = tools.path / "fake-rife.sh";
    auto const model = tools.path / "rife.onnx";
    auto const argsLog = tools.path / "args";
    auto const fdsLog = tools.path / "fds";
    auto const commandLog = tools.path / "commands";
    auto const startsLog = tools.path / "starts";
    // What the next render does at picture <n>: "die <n>" ends the helper, "fail <n>" answers "failed", "hold <n>" waits
    // for "cancel" there.
    auto const mode = tools.path / "mode";
    std::ofstream(model) << "model";
    // mxl-replay-rife --serve's protocol: "ready", then per "render <manifest>" a "progress <done> <total>" line per
    // picture (A copied to the output) and "done"; "quality <q>" before it.
    std::ofstream(helper) << "#!/bin/sh\n"
                             "echo \"$@\" > '" << argsLog.string() << "'\n"
                             "echo start >> '" << startsLog.string() << "'\n"
                             "ls -l /proc/$$/fd | cat > '" << fdsLog.string() << "'\n"
                             "echo ready fake\n"
                             "while read cmd arg; do\n"
                             "  echo \"$cmd $arg\" >> '" << commandLog.string() << "'\n"
                             "  [ \"$cmd\" = render ] || continue\n"
                             "  read what at 2>/dev/null < '" << mode.string() << "' || { what=none; at=-1; }\n"
                             "  rm -f '" << mode.string() << "'\n"
                             "  total=$(wc -l < \"$arg\")\n"
                             "  n=0\n"
                             "  result=\"done $total 0.1\"\n"
                             "  exec 3< \"$arg\"\n"
                             "  while read a b phase out <&3; do\n"
                             "    if [ \"$at\" = \"$n\" ]; then\n"
                             "      [ \"$what\" = die ] && exit 3\n"
                             "      if [ \"$what\" = fail ]; then result=\"failed broken picture\"; break; fi\n"
                             "      if [ \"$what\" = hold ]; then\n"
                             "        read next rest\n"
                             "        echo \"$next $rest\" >> '" << commandLog.string() << "'\n"
                             "        if [ \"$next\" = cancel ]; then result=cancelled; else result=\"failed expected cancel\"; fi\n"
                             "        break\n"
                             "      fi\n"
                             "    fi\n"
                             "    cp \"$a\" \"$out\" || { result=\"failed cannot write\"; break; }\n"
                             "    n=$((n+1)); echo \"progress $n $total\"\n"
                             "  done\n"
                             "  exec 3<&-\n"
                             "  echo \"$result\"\n"
                             "done\n";
    std::filesystem::permissions(helper, std::filesystem::perms::owner_all);
    Fixture f([&](WorkerConfig& c) {
        c.fakeEngine.clear();
        c.rifeHelper = helper.string();
        c.rifeModel = model.string();
        c.rifeProvider = "cuda";
    });
    CHECK(f.worker->status().engines == std::vector<std::string>{"rife"});
    // Listening, so a socket that leaked into the helper would show. The helper lists its descriptors through a pipe:
    // a redirect of the shell's own stdout would show the shell's saved copy of it.
    f.worker->listen();
    auto const spec = renderSpec(5, 1);
    REQUIRE(f.call("PUT", "/v1/jobs/n.rife-1", renderBody(spec)).status == 201);
    f.uploadAll("n.rife-1", spec);
    auto const records = f.results("n.rife-1");
    REQUIRE(records.size() == 5);
    CHECK(records[0].key == "1");
    CHECK(records[3].key == "4");
    // Item 1 is cam1:0's picture copied: luma 100.
    Frame10 frame;
    REQUIRE(decodePicture422(records[0].picture.data(), records[0].picture.size(), frame));
    CHECK(std::abs(frame.y[0] - 100) < 4);
    CHECK(records[4].key == "done");
    auto const lines = [](std::filesystem::path const& path) {
        std::vector<std::string> out;
        std::ifstream in(path);
        std::string line;
        while (std::getline(in, line))
        {
            out.push_back(line);
        }
        return out;
    };
    auto const args = lines(argsLog);
    REQUIRE(args.size() == 1);
    CHECK(args[0] == "--serve --model " + model.string() + " --provider cuda --cache " + (f.dir.path / "rife-cache").string());
    // The job's quality goes with its render.
    auto const commands = lines(commandLog);
    REQUIRE(commands.size() == 2);
    CHECK(commands[0] == "quality 95");
    CHECK(commands[1].rfind("render " + f.dir.path.string() + "/jobs/n.rife-1~", 0) == 0);
    // Nothing but its stdin and stdout (and its own files) is open in the helper: no socket of the server, no pipe.
    std::ifstream fds(fdsLog);
    std::string fdLine;
    int listed = 0;
    while (std::getline(fds, fdLine))
    {
        // "lrwx------ 1 user group 64 date 1 -> pipe:[…]": the descriptor before " -> ", its target after.
        auto const arrow = fdLine.find(" -> ");
        if (arrow == std::string::npos)
        {
            continue;
        }
        auto const space = fdLine.rfind(' ', arrow - 1);
        int const fd = std::atoi(fdLine.c_str() + space + 1);
        auto const target = fdLine.substr(arrow + 4);
        ++listed;
        if (fd <= 2)
        {
            continue;
        }
        CAPTURE(fdLine);
        CHECK(target.rfind("socket:", 0) != 0);
        CHECK(target.rfind("pipe:", 0) != 0);
    }
    CHECK(listed >= 3);

    // A render the helper fails: the job fails with its reason after what was ready; the helper stays.
    std::ofstream(mode) << "fail 2\n";
    REQUIRE(f.call("PUT", "/v1/jobs/n.rife-2", renderBody(spec)).status == 201);
    f.uploadAll("n.rife-2", spec);
    auto const failed = f.results("n.rife-2");
    REQUIRE(failed.size() == 3);
    CHECK(failed[1].key == "2");
    CHECK(failed[2].kind == RecordKind::End);
    CHECK(failed[2].key == "failed");
    CHECK(f.jobStatus("n.rife-2").error.find("broken picture") != std::string::npos);

    // A helper that ends mid-render: the job fails, the next job starts a new helper.
    std::ofstream(mode) << "die 1\n";
    REQUIRE(f.call("PUT", "/v1/jobs/n.rife-3", renderBody(spec)).status == 201);
    f.uploadAll("n.rife-3", spec);
    auto const died = f.results("n.rife-3");
    REQUIRE(died.size() == 2);
    CHECK(died[1].key == "failed");
    CHECK(f.jobStatus("n.rife-3").error.find("helper stopped") != std::string::npos);
    CHECK(lines(startsLog).size() == 1);

    // A cancel while the helper renders goes to it as a command; the helper stays for the next job.
    std::ofstream(mode) << "hold 1\n";
    REQUIRE(f.call("PUT", "/v1/jobs/n.rife-4", renderBody(spec)).status == 201);
    f.uploadAll("n.rife-4", spec);
    auto const until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (f.jobStatus("n.rife-4").resultsReady < 1 && std::chrono::steady_clock::now() < until)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(f.jobStatus("n.rife-4").resultsReady == 1);
    CHECK(f.call("DELETE", "/v1/jobs/n.rife-4").status == 200);
    auto const cancelUntil = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto const sawCancel = [&] {
        auto const seen = lines(commandLog);
        return std::find(seen.begin(), seen.end(), "cancel ") != seen.end();
    };
    while (!sawCancel() && std::chrono::steady_clock::now() < cancelUntil)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(f.call("PUT", "/v1/jobs/n.rife-5", renderBody(spec)).status == 201);
    f.uploadAll("n.rife-5", spec);
    auto const again = f.results("n.rife-5");
    REQUIRE(again.size() == 5);
    CHECK(again[4].key == "done");
    CHECK(sawCancel());
    // Started twice in all: once, and again after it died; not for the cancel.
    CHECK(lines(startsLog).size() == 2);
}

TEST_CASE("worker: without the helper or the fake engine it offers no engine")
{
    Fixture f([](WorkerConfig& c) {
        c.fakeEngine.clear();
        c.rifeHelper = "/nonexistent/mxl-replay-rife";
        c.maxExports = 0;
    });
    auto const status = f.worker->status();
    CHECK(status.engines.empty());
    CHECK(status.formats.empty());
    CHECK_FALSE(status.accepting);
    CHECK(f.call("PUT", "/v1/jobs/n.render-1", renderBody(renderSpec(2))).status == 400);
}

// ---------------------------------------------------------------------------------------------------- exports

namespace
{
std::string hexOf(std::uint8_t const* data, std::size_t size)
{
    static char const digits[] = "0123456789abcdef";
    std::string out;
    for (std::size_t i = 0; i < size; ++i)
    {
        out += digits[data[i] >> 4];
        out += digits[data[i] & 15];
    }
    return out;
}

bool x264Available()
{
    auto const formats = availableExportFormats();
    return std::find(formats.begin(), formats.end(), "mp4") != formats.end();
}

// An export of `frames` output frames over sources cam1:0…: stored frames, then blends at 0.5, 0.01 (A) and
// 0.99 (B), repeating.
ExportSpec exportSpec(int frames, bool audio)
{
    ExportSpec spec;
    spec.format = "mp4";
    spec.width = 64;
    spec.height = 32;
    spec.fpsNum = 50;
    spec.fpsDen = 1;
    spec.audioChannels = 2;
    spec.allowGpu = false;
    spec.audio = audio;
    spec.quality = 95;
    for (int n = 0; n < frames; ++n)
    {
        auto const a = "cam1:" + std::to_string(n / 4);
        auto const b = "cam1:" + std::to_string(n / 4 + 1);
        switch (n % 4)
        {
        case 0:
            spec.frames.push_back(ExportFrame{a, std::nullopt, std::nullopt});
            break;
        case 1:
            spec.frames.push_back(ExportFrame{a, b, 0.5});
            break;
        case 2:
            spec.frames.push_back(ExportFrame{a, b, 0.01});
            break;
        default:
            spec.frames.push_back(ExportFrame{a, b, 0.99});
            break;
        }
    }
    return spec;
}

std::string exportBody(ExportSpec const& spec)
{
    JobRequest request;
    request.kind = JobKind::Export;
    request.exports = spec;
    return request.toJson();
}

// Every source an export needs: cam1:n is grey with luma 100 + 100·n; frame n's audio is a ramp (frame 2's empty:
// silence).
std::string exportSources(ExportSpec const& spec)
{
    std::string body;
    for (auto const& key : spec.neededSources())
    {
        if (auto const frame = exportAudioFrame(key))
        {
            std::vector<float> samples;
            if (*frame != 2)
            {
                for (std::size_t i = 0; i < spec.samplesPerFrame() * 2; ++i)
                {
                    samples.push_back(static_cast<float>(i % 100) / 200.f);
                }
            }
            appendExportAudioRecord(body, *frame, samples);
        }
        else
        {
            appendExportPictureRecord(body, key, greyPicture(static_cast<std::uint16_t>(100 + 100 * std::stoi(key.substr(5)))));
        }
    }
    return body;
}

// Packets per stream type in a media file (FFmpeg): {video, audio}; {-1, -1} when it does not open.
std::pair<int, int> countPackets(std::string const& path)
{
    AVFormatContext* context = nullptr;
    if (avformat_open_input(&context, path.c_str(), nullptr, nullptr) < 0)
    {
        return {-1, -1};
    }
    avformat_find_stream_info(context, nullptr);
    int video = 0;
    int audio = 0;
    AVPacket* packet = av_packet_alloc();
    while (av_read_frame(context, packet) >= 0)
    {
        auto const type = context->streams[packet->stream_index]->codecpar->codec_type;
        video += type == AVMEDIA_TYPE_VIDEO ? 1 : 0;
        audio += type == AVMEDIA_TYPE_AUDIO ? 1 : 0;
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&context);
    return {video, audio};
}

std::string headerOf(HttpResponse const& response, std::string const& name)
{
    for (auto const& [key, value] : response.headers)
    {
        if (key == name)
        {
            return value;
        }
    }
    return {};
}

std::string fileText(std::filesystem::path const& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// A raw HTTP exchange, the head kept.
std::pair<std::string, std::string> rawHttpWithHead(int port, std::string const& request)
{
    int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    REQUIRE(::send(fd, request.data(), request.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(request.size()));
    std::string response;
    char buf[65536];
    ssize_t n = 0;
    while ((n = ::recv(fd, buf, sizeof(buf), 0)) > 0)
    {
        response.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    auto const headEnd = response.find("\r\n\r\n");
    REQUIRE(headEnd != std::string::npos);
    return {response.substr(0, headEnd), response.substr(headEnd + 4)};
}
} // namespace

TEST_CASE("sha256: FIPS 180 vectors, streamed in odd pieces")
{
    auto hexDigest = [](std::array<std::uint8_t, 32> const& d) { return hexOf(d.data(), d.size()); };
    CHECK(hexDigest(sha256("")) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(hexDigest(sha256("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(hexDigest(sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    Sha256 streamed;
    std::string const chunk(997, 'a');
    std::size_t left = 1000000;
    while (left > 0)
    {
        auto const n = std::min(left, chunk.size());
        streamed.update(chunk.data(), n);
        left -= n;
    }
    CHECK(hexDigest(streamed.finish()) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    auto const abc = sha256("abc");
    CHECK(base64Encode(abc.data(), abc.size()) == "ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0=");
}

TEST_CASE("protocol: export audio keys and records")
{
    CHECK(exportAudioKey(0) == "audio/0");
    CHECK(exportAudioKey(1234) == "audio/1234");
    CHECK(exportAudioFrame("audio/17") == std::optional<std::size_t>(17));
    CHECK(exportAudioFrame("audio/0") == std::optional<std::size_t>(0));
    CHECK_FALSE(exportAudioFrame("audio/"));
    CHECK_FALSE(exportAudioFrame("audio/07"));
    CHECK_FALSE(exportAudioFrame("audio/1x"));
    CHECK_FALSE(exportAudioFrame("cam1:1700000000"));
    ExportSpec spec;
    CHECK(spec.samplesPerFrame() == 960);
    spec.fpsNum = 60000;
    spec.fpsDen = 1001;
    CHECK(spec.samplesPerFrame() == 801);

    std::string body;
    appendExportPictureRecord(body, "cam1:5", bytesOf("JPEG"));
    appendExportAudioRecord(body, 3, {0.5f, -0.25f});
    appendExportAudioRecord(body, 4, {});
    FrameRecordDecoder decoder;
    std::vector<FrameRecord> records;
    REQUIRE(decoder.feed(body.data(), body.size(), records));
    REQUIRE(records.size() == 3);
    CHECK(records[0].key == "cam1:5");
    CHECK(records[0].audio.empty());
    CHECK(records[1].key == "audio/3");
    CHECK(records[1].picture.empty());
    std::vector<float> samples;
    REQUIRE(audioFromBytes(records[1].audio, samples));
    CHECK(samples == std::vector<float>{0.5f, -0.25f});
    CHECK(records[2].key == "audio/4");
    CHECK(records[2].audio.empty());
}

TEST_CASE("worker: byte ranges")
{
    bool unsatisfiable = false;
    using Range = std::optional<std::pair<std::uint64_t, std::uint64_t>>;
    CHECK(parseByteRange("bytes=0-99", 1000, unsatisfiable) == Range({0, 100}));
    CHECK(parseByteRange("bytes=100-", 1000, unsatisfiable) == Range({100, 900}));
    CHECK(parseByteRange("bytes=-10", 1000, unsatisfiable) == Range({990, 10}));
    CHECK(parseByteRange("bytes=-5000", 1000, unsatisfiable) == Range({0, 1000}));
    CHECK(parseByteRange("bytes=900-5000", 1000, unsatisfiable) == Range({900, 100}));
    CHECK(parseByteRange(" bytes=999-999 ", 1000, unsatisfiable) == Range({999, 1}));
    CHECK_FALSE(unsatisfiable);
    // Not understood: the whole file.
    CHECK_FALSE(parseByteRange("bytes=0-1,5-6", 1000, unsatisfiable));
    CHECK_FALSE(parseByteRange("items=0-1", 1000, unsatisfiable));
    CHECK_FALSE(parseByteRange("bytes=5-1", 1000, unsatisfiable));
    CHECK_FALSE(parseByteRange("bytes=a-", 1000, unsatisfiable));
    CHECK_FALSE(parseByteRange("bytes=", 1000, unsatisfiable));
    CHECK_FALSE(unsatisfiable);
    CHECK_FALSE(parseByteRange("bytes=1000-", 1000, unsatisfiable));
    CHECK(unsatisfiable);
    CHECK_FALSE(parseByteRange("bytes=-0", 1000, unsatisfiable));
    CHECK(unsatisfiable);
}

TEST_CASE("export frames: A, the blend at the phase, B, and audio or silence")
{
    std::map<std::string, std::vector<std::uint8_t>> sources{{"a", greyPicture(100)}, {"b", greyPicture(300)}};
    sources[exportAudioKey(0)] = audioToBytes({0.25f, 0.5f});
    sources[exportAudioKey(1)] = {};
    sources[exportAudioKey(2)] = {1, 2, 3};
    auto read = [&](std::string const& key, std::vector<std::uint8_t>& out) {
        auto const it = sources.find(key);
        if (it == sources.end())
        {
            return false;
        }
        out = it->second;
        return true;
    };
    ExportSpec spec;
    spec.width = 64;
    spec.height = 32;
    spec.audio = true;
    spec.quality = 95;
    spec.frames = {ExportFrame{"a", std::nullopt, std::nullopt}, ExportFrame{"a", std::string("b"), 0.5}, ExportFrame{"a", std::string("b"), 0.02},
        ExportFrame{"a", std::string("b"), 0.98}, ExportFrame{"missing", std::nullopt, std::nullopt}};
    CHECK(blendPick(0.0) == BlendPick::A);
    CHECK(blendPick(0.02) == BlendPick::A);
    CHECK(blendPick(0.021) == BlendPick::Blend);
    CHECK(blendPick(0.979) == BlendPick::Blend);
    CHECK(blendPick(0.98) == BlendPick::B);
    ExportFrameBuilder builder(spec, read, false, "job");
    std::vector<std::uint8_t> picture;
    std::string error;
    REQUIRE(builder.picture(0, picture, error));
    CHECK(picture == sources["a"]);
    REQUIRE(builder.picture(1, picture, error));
    Frame10 mixed;
    REQUIRE(decodePicture422(picture.data(), picture.size(), mixed));
    CHECK(std::abs(static_cast<int>(mixed.y[mixed.y.size() / 2]) - 200) <= 3);
    PictureSettings settings;
    settings.jpegQuality = 95;
    // The same function the CPU path uses: the same bytes.
    CHECK(picture == blendPictures422(sources["a"].data(), sources["a"].size(), sources["b"].data(), sources["b"].size(), 0.5, settings));
    REQUIRE(builder.picture(2, picture, error));
    CHECK(picture == sources["a"]);
    REQUIRE(builder.picture(3, picture, error));
    CHECK(picture == sources["b"]);
    CHECK_FALSE(builder.picture(4, picture, error));
    CHECK(error.find("missing") != std::string::npos);
    CHECK(builder.blendFallbacks() == 0);

    std::vector<float> audio;
    REQUIRE(builder.audio(0, audio, error));
    CHECK(audio == std::vector<float>{0.25f, 0.5f});
    REQUIRE(builder.audio(1, audio, error));
    CHECK(audio.size() == 960 * 2);
    CHECK(std::all_of(audio.begin(), audio.end(), [](float v) { return v == 0.f; }));
    CHECK_FALSE(builder.audio(2, audio, error));
    CHECK_FALSE(builder.audio(3, audio, error));
    spec.audio = false;
    ExportFrameBuilder silent(spec, read, false, "job");
    REQUIRE(silent.audio(0, audio, error));
    CHECK(audio.size() == 960 * 2);
}

TEST_CASE("worker: an export runs through x264, with its file, size and digest")
{
    if (!x264Available())
    {
        MESSAGE("FFmpeg has no libx264 here: the export test is skipped");
        return;
    }
    Fixture f;
    auto const status = f.worker->status();
    CHECK(std::find(status.formats.begin(), status.formats.end(), "mp4") != status.formats.end());
    CHECK(status.exportSlots == 1);
    auto const spec = exportSpec(24, true);
    auto const put = f.call("PUT", "/v1/jobs/n.export-1", exportBody(spec));
    REQUIRE(put.status == 201);
    CHECK(f.call("PUT", "/v1/jobs/n.export-1", exportBody(spec)).status == 200);
    auto other = spec;
    other.quality = 50;
    CHECK(f.call("PUT", "/v1/jobs/n.export-1", exportBody(other)).status == 409);
    CHECK(f.worker->status().queuedExports == 1);
    // Not done yet: no file, and an export has no results stream.
    CHECK(f.call("GET", "/v1/jobs/n.export-1/file").status == 409);
    CHECK(f.call("GET", "/v1/jobs/n.export-1/results").status == 400);
    auto missing = f.call("GET", "/v1/jobs/n.export-1/missing");
    CHECK(missing.body.find("\"audio/23\"") != std::string::npos);
    CHECK(f.call("POST", "/v1/jobs/n.export-1/sources", exportSources(spec)).status == 200);
    f.waitFor("n.export-1", "done", 20000);
    auto const done = f.jobStatus("n.export-1");
    CHECK(done.phase == "done");
    CHECK(done.progress == 1.0);
    CHECK(done.resultsReady == 24);
    CHECK(done.resultsTotal == 24);
    CHECK(done.encoder == "x264");
    CHECK(done.fileBytes > 0);
    CHECK(done.fileExpiresNs > done.leaseExpiresNs);

    auto const file = f.call("GET", "/v1/jobs/n.export-1/file");
    REQUIRE(file.status == 200);
    CHECK(file.contentType == "video/mp4");
    REQUIRE_FALSE(file.filePath.empty());
    CHECK(static_cast<std::int64_t>(std::filesystem::file_size(file.filePath)) == done.fileBytes);
    std::string digest;
    REQUIRE(sha256File(file.filePath, digest));
    CHECK(digest == done.fileSha256);
    CHECK(headerOf(file, "Digest") == "sha-256=" + digest);
    CHECK(headerOf(file, "Accept-Ranges") == "bytes");
    auto const packets = countPackets(file.filePath);
    CHECK(packets.first == 24);
    CHECK(packets.second > 0);
    // Only the file is left in the job's scratch; no .part.
    std::vector<std::string> left;
    for (auto const& entry : std::filesystem::directory_iterator(f.jobDir("n.export-1")))
    {
        left.push_back(entry.path().filename().string());
    }
    CHECK(left == std::vector<std::string>{"n.export-1.mp4"});

    auto const metrics = f.call("GET", "/metrics", {}, "").body;
    CHECK(metrics.find("mxl_replay_worker_jobs_total{kind=\"export\",result=\"done\"} 1") != std::string::npos);
    CHECK(f.call("DELETE", "/v1/jobs/n.export-1/file").status == 200);
    CHECK(f.call("GET", "/v1/jobs/n.export-1").status == 404);
    f.worker->expireLeases();
    CHECK_FALSE(std::filesystem::exists(f.jobDir("n.export-1")));
}

TEST_CASE("worker: export sources are checked by kind")
{
    if (!x264Available())
    {
        return;
    }
    Fixture f;
    auto const spec = exportSpec(2, true);
    REQUIRE(f.call("PUT", "/v1/jobs/n.export-2", exportBody(spec)).status == 201);
    std::string body;
    appendFrameRecord(body, RecordKind::Source, "audio/0", greyPicture(100).data(), greyPicture(100).size());
    CHECK(f.call("POST", "/v1/jobs/n.export-2/sources", body).status == 400);
    body.clear();
    auto const picture = greyPicture(100);
    auto const audio = audioToBytes({0.f, 0.f});
    appendFrameRecord(body, RecordKind::Source, "cam1:0", picture.data(), picture.size(), audio.data(), audio.size());
    CHECK(f.call("POST", "/v1/jobs/n.export-2/sources", body).status == 400);
    body.clear();
    auto const odd = audioToBytes({0.f, 0.f, 0.f});
    appendFrameRecord(body, RecordKind::Source, "audio/0", nullptr, 0, odd.data(), odd.size());
    CHECK(f.call("POST", "/v1/jobs/n.export-2/sources", body).status == 400);
    body.clear();
    appendExportAudioRecord(body, 7, {});
    CHECK(f.call("POST", "/v1/jobs/n.export-2/sources", body).status == 400);
    CHECK(f.jobStatus("n.export-2").haveSources == 0);
    // A format the worker lacks, or exports switched off.
    Fixture none([](WorkerConfig& c) { c.maxExports = 0; });
    CHECK(none.worker->status().formats.empty());
    CHECK(none.call("PUT", "/v1/jobs/n.export-3", exportBody(spec)).status == 400);
}

TEST_CASE("worker: an export is cancelled mid-way and its scratch goes")
{
    if (!x264Available())
    {
        return;
    }
    Fixture f([](WorkerConfig& c) { c.fakeDelayMs = 50; });
    auto const spec = exportSpec(200, false);
    REQUIRE(f.call("PUT", "/v1/jobs/n.export-4", exportBody(spec)).status == 201);
    REQUIRE(f.call("POST", "/v1/jobs/n.export-4/sources", exportSources(spec)).status == 200);
    f.waitFor("n.export-4", "running");
    auto const until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (f.jobStatus("n.export-4").resultsReady < 2 && std::chrono::steady_clock::now() < until)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    auto const running = f.jobStatus("n.export-4");
    CHECK(running.phase == "encoding");
    CHECK(running.progress > 0);
    CHECK(running.progress < 1);
    CHECK(f.worker->status().runningExports == 1);
    auto const deleted = f.call("DELETE", "/v1/jobs/n.export-4");
    REQUIRE(deleted.status == 200);
    JobStatus status;
    std::string error;
    REQUIRE(JobStatus::fromJson(deleted.body, status, error));
    CHECK(status.state == "cancelled");
    CHECK(f.call("GET", "/v1/jobs/n.export-4/file").status == 404);
    auto const gone = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::filesystem::exists(f.jobDir("n.export-4")) && std::chrono::steady_clock::now() < gone)
    {
        f.worker->expireLeases();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK_FALSE(std::filesystem::exists(f.jobDir("n.export-4")));
    CHECK(f.worker->status().runningExports == 0);
}

TEST_CASE("worker: a finished export's file outlives its lease, then expires")
{
    if (!x264Available())
    {
        return;
    }
    Fixture f([](WorkerConfig& c) {
        c.leaseMs = 200;
        c.keepFilesMs = 1500;
    });
    auto const spec = exportSpec(4, false);
    REQUIRE(f.call("PUT", "/v1/jobs/n.export-5", exportBody(spec)).status == 201);
    REQUIRE(f.call("POST", "/v1/jobs/n.export-5/sources", exportSources(spec)).status == 200);
    f.waitFor("n.export-5", "done", 10000);
    // Well past the lease: still there.
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    CHECK(f.jobStatus("n.export-5").state == "done");
    CHECK(f.call("GET", "/v1/jobs/n.export-5/file").status == 200);
    // Past WORKER_KEEP_FILES_H: gone, with the file.
    auto const until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (f.call("GET", "/v1/jobs/n.export-5").status != 404 && std::chrono::steady_clock::now() < until)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    CHECK(f.call("GET", "/v1/jobs/n.export-5").status == 404);
    auto const gone = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::filesystem::exists(f.jobDir("n.export-5")) && std::chrono::steady_clock::now() < gone)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK_FALSE(std::filesystem::exists(f.jobDir("n.export-5")));
    CHECK(f.call("GET", "/metrics", {}, "").body.find("mxl_replay_worker_files_expired_total 1") != std::string::npos);

    // An unfinished export still goes with its lease.
    REQUIRE(f.call("PUT", "/v1/jobs/n.export-6", exportBody(spec)).status == 201);
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    CHECK(f.call("GET", "/v1/jobs/n.export-6").status == 404);
}

TEST_CASE("worker: over HTTP, the export file with Range, Content-Range and Digest")
{
    if (!x264Available())
    {
        return;
    }
    Fixture f;
    f.worker->listen();
    int const port = f.worker->port();
    auto const spec = exportSpec(12, true);
    REQUIRE(f.call("PUT", "/v1/jobs/n.export-7", exportBody(spec)).status == 201);
    auto const sources = exportSources(spec);
    auto const auth = std::string("Authorization: Bearer secret-a\r\n");
    auto posted = rawHttp(port, "POST /v1/jobs/n.export-7/sources HTTP/1.1\r\nHost: x\r\n" + auth + "Content-Type: " + kFramesContentType +
                                    "\r\nContent-Length: " + std::to_string(sources.size()) + "\r\n\r\n" + sources);
    CHECK(posted.first == 200);
    f.waitFor("n.export-7", "done", 20000);
    auto const status = f.jobStatus("n.export-7");
    auto const full = fileText(f.jobDir("n.export-7") / "n.export-7.mp4");
    REQUIRE(static_cast<std::int64_t>(full.size()) == status.fileBytes);
    auto const digest = sha256(full);
    REQUIRE(base64Encode(digest.data(), digest.size()) == status.fileSha256);

    auto whole = rawHttpWithHead(port, "GET /v1/jobs/n.export-7/file HTTP/1.1\r\nHost: x\r\n" + auth + "\r\n");
    CHECK(whole.first.rfind("HTTP/1.1 200", 0) == 0);
    CHECK(whole.first.find("Content-Length: " + std::to_string(full.size())) != std::string::npos);
    CHECK(whole.first.find("Digest: sha-256=" + status.fileSha256) != std::string::npos);
    CHECK(whole.first.find("Accept-Ranges: bytes") != std::string::npos);
    CHECK(whole.second == full);

    // A download resumed in three ranges, the last open-ended.
    auto const cut1 = full.size() / 3;
    auto const cut2 = 2 * full.size() / 3;
    std::string joined;
    auto part = [&](std::string const& range) {
        auto answer = rawHttpWithHead(port, "GET /v1/jobs/n.export-7/file HTTP/1.1\r\nHost: x\r\n" + auth + "Range: " + range + "\r\n\r\n");
        CHECK(answer.first.rfind("HTTP/1.1 206", 0) == 0);
        CHECK(answer.first.find("Content-Length: " + std::to_string(answer.second.size())) != std::string::npos);
        CHECK(answer.first.find("Digest: sha-256=" + status.fileSha256) != std::string::npos);
        return answer;
    };
    auto first = part("bytes=0-" + std::to_string(cut1 - 1));
    CHECK(first.first.find("Content-Range: bytes 0-" + std::to_string(cut1 - 1) + "/" + std::to_string(full.size())) != std::string::npos);
    joined += first.second;
    joined += part("bytes=" + std::to_string(cut1) + "-" + std::to_string(cut2 - 1)).second;
    auto last = part("bytes=" + std::to_string(cut2) + "-");
    CHECK(last.first.find("Content-Range: bytes " + std::to_string(cut2) + "-" + std::to_string(full.size() - 1) + "/" + std::to_string(full.size())) !=
          std::string::npos);
    joined += last.second;
    CHECK(joined == full);
    auto suffix = part("bytes=-100");
    CHECK(suffix.second == full.substr(full.size() - 100));

    auto refused = rawHttpWithHead(port, "GET /v1/jobs/n.export-7/file HTTP/1.1\r\nHost: x\r\n" + auth + "Range: bytes=" + std::to_string(full.size()) + "-\r\n\r\n");
    CHECK(refused.first.rfind("HTTP/1.1 416", 0) == 0);
    CHECK(refused.first.find("Content-Range: bytes */" + std::to_string(full.size())) != std::string::npos);
    CHECK(rawHttp(port, "GET /v1/jobs/n.export-7/file HTTP/1.1\r\nHost: x\r\n\r\n").first == 401);
    CHECK(rawHttp(port, "GET /v1/jobs/n.export-7/file HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer secret-b\r\n\r\n").first == 404);
}

// ------------------------------------------------------------------------------------------- review fixes

TEST_CASE("protocol: an export spec's frame rate, audio channels and size are bounded")
{
    auto parse = [](std::string const& fields) {
        JobRequest request;
        std::string error;
        bool const ok = JobRequest::fromJson(R"({"kind":"export","spec":{"format":"mp4",)" + fields + R"(,"frames":[{"a":"x"}]}})", request, error);
        if (!ok)
        {
            CHECK_FALSE(error.empty());
        }
        return ok;
    };
    CHECK(parse(R"("width":64,"height":32,"fps_num":50,"fps_den":1)"));
    CHECK(parse(R"("width":64,"height":32,"fps_num":60000,"fps_den":1001,"audio_channels":16)"));
    CHECK(parse(R"("width":64,"height":32,"fps_num":1,"fps_den":1,"audio_channels":1)"));
    CHECK(parse(R"("width":64,"height":32,"fps_num":1000,"fps_den":1)"));
    // 48000 · den / num samples a frame: a tiny frame rate asked for gigabytes of silence and aborted the worker.
    CHECK_FALSE(parse(R"("width":64,"height":32,"fps_num":1,"fps_den":2000000000)"));
    CHECK_FALSE(parse(R"("width":64,"height":32,"fps_num":1,"fps_den":2)"));
    CHECK_FALSE(parse(R"("width":64,"height":32,"fps_num":1001,"fps_den":1)"));
    CHECK_FALSE(parse(R"("width":64,"height":32,"fps_num":2000000,"fps_den":2000000)"));
    CHECK_FALSE(parse(R"("width":64,"height":32,"fps_num":0,"fps_den":1)"));
    CHECK_FALSE(parse(R"("width":64,"height":32,"fps_num":50,"fps_den":1,"audio_channels":0)"));
    CHECK_FALSE(parse(R"("width":64,"height":32,"fps_num":50,"fps_den":1,"audio_channels":17)"));
    CHECK_FALSE(parse(R"("width":32768,"height":32,"fps_num":50,"fps_den":1)"));
    CHECK_FALSE(parse(R"("width":64,"height":32,"fps_num":50,"fps_den":1,"quality":101)"));
    ExportSpec spec;
    spec.fpsNum = 1;
    spec.fpsDen = 1;
    CHECK(spec.samplesPerFrame() == 48000);
}

TEST_CASE("worker: a job that throws fails, the worker goes on")
{
    Fixture f([](WorkerConfig& c) {
        c.beforeRun = [](std::string const& key) {
            if (key == "n.throws")
            {
                throw std::bad_alloc();
            }
        };
    });
    auto const spec = renderSpec(2);
    REQUIRE(f.call("PUT", "/v1/jobs/n.throws", renderBody(spec)).status == 201);
    f.uploadAll("n.throws", spec);
    f.waitFor("n.throws", "failed");
    CHECK(f.jobStatus("n.throws").error.find("the job failed") == 0);
    CHECK(f.worker->status().runningRenders == 0);
    // The runner is still there.
    REQUIRE(f.call("PUT", "/v1/jobs/n.after", renderBody(spec)).status == 201);
    f.uploadAll("n.after", spec);
    f.waitFor("n.after", "done");
}

TEST_CASE("worker: a render spec with codec vmx is refused")
{
    Fixture f;
    auto spec = renderSpec(2);
    spec.codec = "vmx";
    auto const put = f.call("PUT", "/v1/jobs/n.vmx", renderBody(spec));
    CHECK(put.status == 400);
    CHECK(put.body.find("JPEG") != std::string::npos);
}

TEST_CASE("worker: an open results stream holds a queued job's lease")
{
    // No render slot: the job stays queued, as behind other jobs. The lease (300 ms here; WORKER_LEASE_S is 5 s at
    // least) is far shorter than the stream's idle time.
    Fixture f([](WorkerConfig& c) {
        c.leaseMs = 300;
        c.maxRenders = 0;
        c.resultsIdleMs = 1500;
    });
    auto const spec = renderSpec(2);
    REQUIRE(f.call("PUT", "/v1/jobs/n.held", renderBody(spec)).status == 201);
    f.uploadAll("n.held", spec);
    std::vector<FrameRecord> records;
    std::thread reader([&] { records = f.results("n.held"); });
    // Without any other request (status() renews nothing), well past the lease.
    for (int i = 0; i < 10; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        f.worker->expireLeases();
        CHECK(f.worker->status().queuedRenders == 1);
    }
    reader.join();
    // The stream idled out (no End record): the job is still there, its lease starting again from the stream's end.
    CHECK(records.empty());
    CHECK(f.jobStatus("n.held").state == "queued");
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    f.worker->expireLeases();
    CHECK(f.worker->status().queuedRenders == 0);
    CHECK(f.call("GET", "/v1/jobs/n.held").status == 404);
}

TEST_CASE("worker: a removed job's late cleanup leaves a new job with the same key alone")
{
    Fixture f([](WorkerConfig& c) { c.fakeDelayMs = 150; });
    auto const spec = renderSpec(6);
    REQUIRE(f.call("PUT", "/v1/jobs/n.again", renderBody(spec)).status == 201);
    f.uploadAll("n.again", spec);
    f.waitFor("n.again", "running");
    auto const first = f.jobDir("n.again");
    REQUIRE(std::filesystem::exists(first));
    // Deleted while it runs (its runner deletes its scratch when it stops), then submitted again at once.
    REQUIRE(f.call("DELETE", "/v1/jobs/n.again").status == 200);
    REQUIRE(f.call("PUT", "/v1/jobs/n.again", renderBody(spec)).status == 201);
    f.uploadAll("n.again", spec);
    auto const until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::filesystem::exists(first) && std::chrono::steady_clock::now() < until)
    {
        f.worker->expireLeases();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK_FALSE(std::filesystem::exists(first));
    auto const second = f.jobDir("n.again");
    CHECK(second != first);
    CHECK(std::filesystem::exists(second));
    auto const records = f.results("n.again");
    REQUIRE(records.size() == 7);
    CHECK(records.back().key == "done");
}

TEST_CASE("worker: over HTTP, a JSON body without a token or over the cap is refused before it is read")
{
    Fixture f;
    f.worker->listen();
    int const port = f.worker->port();
    std::string const body(1 << 20, ' ');
    auto const unauthorized = rawHttp(port, "PUT /v1/jobs/n.x HTTP/1.1\r\nHost: x\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
    CHECK(unauthorized.first == 401);
    // Too long: answered from the headers (the client waits for 100 Continue and never sends it).
    auto const tooLong = rawHttp(port, "PUT /v1/jobs/n.x HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer secret-a\r\nContent-Length: " +
                                           std::to_string(kMaxJsonBody + 1) + "\r\nExpect: 100-continue\r\n\r\n");
    CHECK(tooLong.first == 413);
    // /livez and a valid request as before.
    CHECK(httpGetStatus("127.0.0.1", port, "/livez", 2000) == 200);
    auto const spec = renderBody(renderSpec(2));
    auto const put = rawHttp(port, "PUT /v1/jobs/n.x HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer secret-a\r\nContent-Length: " + std::to_string(spec.size()) +
                                       "\r\n\r\n" + spec);
    CHECK(put.first == 201);
}
