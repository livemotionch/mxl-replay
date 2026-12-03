// The replay's side of the export workers (docs/plans/remote-workers.md phase 2): runRemoteExport against an
// in-process worker (x264), the download resumed with Range, the digest and free-space checks, a worker restart,
// cancel, the export routing, the shared blend in Engine::runExport, and an Engine exporting a recorded clip on a
// worker: the same frames as a local export, the sidecar's worker, a lost worker, cancel.
#include <doctest/doctest.h>

#include "app/engine.hpp"
#include "app/jobpolicy.hpp"
#include "app/remoteexport.hpp"
#include "config/config.hpp"
#include "media/picture.hpp"
#include "media/v210.hpp"
#include "media/vmx.hpp"
#include "ops/workerclient.hpp"
#include "util/json.hpp"
#include "util/sha256.hpp"
#include "worker/exportjob.hpp"
#include "worker/protocol.hpp"
#include "worker/worker.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/pixdesc.h>
}

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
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

HttpUrl localUrl(int port)
{
    HttpUrl url;
    url.host = "127.0.0.1";
    url.port = port;
    return url;
}

bool x264Here()
{
    return avcodec_find_encoder_by_name("libx264") != nullptr;
}

std::vector<std::uint8_t> testPicture(int n)
{
    // A gradient that moves with n, so x264 has something to code and frames differ.
    Frame10 frame;
    frame.allocate(64, 32);
    for (int y = 0; y < 32; ++y)
    {
        for (int x = 0; x < 64; ++x)
        {
            frame.y[static_cast<std::size_t>(y * 64 + x)] = static_cast<std::uint16_t>(64 + ((x * 11 + y * 5 + n * 37) % 800));
        }
        for (int x = 0; x < 32; ++x)
        {
            frame.cb[static_cast<std::size_t>(y * 32 + x)] = static_cast<std::uint16_t>(400 + (n * 23 + x) % 200);
            frame.cr[static_cast<std::size_t>(y * 32 + x)] = static_cast<std::uint16_t>(500 + (n * 13 + y) % 150);
        }
    }
    PictureSettings settings;
    return encodePicture422(frame, settings);
}

// An in-process worker (exports through the real ClipExporter), on 127.0.0.1.
struct LiveWorker
{
    std::filesystem::path dir;
    std::unique_ptr<Worker> worker;
    int port = 0;

    explicit LiveWorker(std::filesystem::path scratch, int delayMs = 0, int atPort = 0, int maxExports = 1)
        : dir(std::move(scratch))
    {
        start(delayMs, atPort, maxExports);
    }
    void start(int delayMs, int atPort, int maxExports = 1)
    {
        WorkerConfig config;
        config.port = atPort;
        config.tokens = {{"secret-a", "replay-a"}};
        config.scratchDir = dir.string();
        config.fakeEngine = "blend";
        config.fakeDelayMs = delayMs;
        config.maxExports = maxExports;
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
    ~LiveWorker()
    {
        if (worker)
        {
            kill();
        }
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    LiveWorker(LiveWorker const&) = delete;
    LiveWorker& operator=(LiveWorker const&) = delete;
};

// A TCP proxy in front of a worker that spoils the first `spoil` file downloads: cut after `cutAfter` bytes of the
// answer, or flip a byte of the body.
class SpoilingProxy
{
public:
    enum class Mode
    {
        Cut,
        Corrupt
    };
    SpoilingProxy(int upstream, Mode mode, int spoil, std::size_t cutAfter = 0)
        : upstream_(upstream)
        , mode_(mode)
        , spoil_(spoil)
        , cutAfter_(cutAfter)
    {
        listen_ = ::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        ::setsockopt(listen_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::bind(listen_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(::listen(listen_, 16) == 0);
        socklen_t len = sizeof(addr);
        ::getsockname(listen_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this] { acceptLoop(); });
    }
    ~SpoilingProxy()
    {
        stop_ = true;
        ::shutdown(listen_, SHUT_RDWR);
        ::close(listen_);
        thread_.join();
        std::lock_guard lock{mutex_};
        for (auto& t : connections_)
        {
            t.join();
        }
    }
    [[nodiscard]] int port() const { return port_; }
    [[nodiscard]] int spoiled() const { return spoiled_.load(); }

private:
    void acceptLoop()
    {
        while (!stop_)
        {
            int const client = ::accept(listen_, nullptr, nullptr);
            if (client < 0)
            {
                return;
            }
            std::lock_guard lock{mutex_};
            connections_.emplace_back([this, client] { serve(client); });
        }
    }
    void serve(int client)
    {
        int const up = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<std::uint16_t>(upstream_));
        if (::connect(up, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
        {
            ::close(up);
            ::close(client);
            return;
        }
        bool spoilThis = false;
        bool decided = false;
        std::string request;
        std::size_t answered = 0;
        std::string head;
        bool inBody = false;
        std::size_t bodyAt = 0;
        char buffer[4096];
        while (true)
        {
            pollfd fds[2] = {{client, POLLIN, 0}, {up, POLLIN, 0}};
            if (::poll(fds, 2, 5000) <= 0)
            {
                break;
            }
            if ((fds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
            {
                auto const n = ::recv(client, buffer, sizeof(buffer), 0);
                if (n <= 0)
                {
                    break;
                }
                if (!decided)
                {
                    request.append(buffer, static_cast<std::size_t>(n));
                    if (request.find("\r\n") != std::string::npos)
                    {
                        decided = true;
                        if (request.find("/file ") != std::string::npos && spoiled_.load() < spoil_)
                        {
                            spoilThis = true;
                            ++spoiled_;
                        }
                    }
                }
                if (::send(up, buffer, static_cast<std::size_t>(n), MSG_NOSIGNAL) != n)
                {
                    break;
                }
            }
            if ((fds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
            {
                auto n = ::recv(up, buffer, sizeof(buffer), 0);
                if (n <= 0)
                {
                    break;
                }
                if (spoilThis && mode_ == Mode::Cut)
                {
                    auto const left = cutAfter_ - answered;
                    if (static_cast<std::size_t>(n) >= left)
                    {
                        (void)::send(client, buffer, left, MSG_NOSIGNAL);
                        break;
                    }
                }
                if (spoilThis && mode_ == Mode::Corrupt)
                {
                    for (ssize_t i = 0; i < n; ++i)
                    {
                        if (!inBody)
                        {
                            head += buffer[i];
                            if (head.size() >= 4 && head.compare(head.size() - 4, 4, "\r\n\r\n") == 0)
                            {
                                inBody = true;
                            }
                            continue;
                        }
                        if (bodyAt++ == 100)
                        {
                            buffer[i] = static_cast<char>(buffer[i] ^ 0x5a);
                        }
                    }
                }
                answered += static_cast<std::size_t>(n);
                if (::send(client, buffer, static_cast<std::size_t>(n), MSG_NOSIGNAL) != n)
                {
                    break;
                }
            }
        }
        ::close(up);
        ::shutdown(client, SHUT_RDWR);
        ::close(client);
    }

    int upstream_;
    Mode mode_;
    int spoil_;
    std::size_t cutAfter_;
    int listen_ = -1;
    int port_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<int> spoiled_{0};
    std::thread thread_;
    std::mutex mutex_;
    std::vector<std::thread> connections_;
};

// An export of `frames` output frames over sources "1:<n>": every third frame a blend at 0.25 or 0.5, one at 0.99
// (B), the others stored frames, with audio on even frames and silence (an empty record) on odd ones.
struct ExportFixture
{
    ExportSpec spec;
    std::map<std::string, std::vector<std::uint8_t>> pictures;
    std::vector<std::vector<float>> audio;

    explicit ExportFixture(int frames, bool withAudio = true)
    {
        spec.format = "mp4";
        spec.width = 64;
        spec.height = 32;
        spec.fpsNum = 50;
        spec.fpsDen = 1;
        spec.audioChannels = 2;
        spec.allowGpu = false;
        spec.audio = withAudio;
        for (int n = 0; n < frames; ++n)
        {
            ExportFrame frame;
            frame.a = "1:" + std::to_string(n / 2);
            if (n % 3 == 1)
            {
                frame.b = "1:" + std::to_string(n / 2 + 1);
                frame.phase = n % 2 == 0 ? 0.25 : 0.5;
            }
            if (n == 5)
            {
                frame.b = "1:" + std::to_string(n / 2 + 1);
                frame.phase = 0.99;
            }
            for (auto const& key : {std::optional<std::string>(frame.a), frame.b})
            {
                if (key)
                {
                    pictures.try_emplace(*key, testPicture(std::stoi(key->substr(2))));
                }
            }
            spec.frames.push_back(frame);
            std::vector<float> samples;
            if (n % 2 == 0)
            {
                samples.resize(960 * 2);
                for (std::size_t i = 0; i < samples.size(); ++i)
                {
                    samples[i] = 0.25f * std::sin(static_cast<float>(i + static_cast<std::size_t>(n) * 960) * 0.05f);
                }
            }
            audio.push_back(std::move(samples));
        }
    }
    ExportSourceReader reader() const
    {
        return [this](std::string const& key, std::vector<std::uint8_t>& out) {
            if (auto const frame = exportAudioFrame(key))
            {
                out = audioToBytes(audio.at(*frame));
                return true;
            }
            auto const it = pictures.find(key);
            if (it == pictures.end())
            {
                return false;
            }
            out = it->second;
            return true;
        };
    }
    RemoteExportTask task(std::string key, std::filesystem::path const& dir, std::atomic<bool> const* cancel = nullptr) const
    {
        RemoteExportTask t;
        t.key = std::move(key);
        t.spec = spec;
        t.source = [this](std::string const& k, std::vector<std::uint8_t>& picture) {
            auto const it = pictures.find(k);
            if (it == pictures.end())
            {
                return false;
            }
            picture = it->second;
            return true;
        };
        t.audio = [this](std::size_t n, std::vector<float>& samples) {
            if (n >= audio.size())
            {
                return false;
            }
            samples = audio[n];
            return true;
        };
        t.partPath = (dir / (t.key + ".mp4.part")).string();
        t.finalPath = (dir / (t.key + ".mp4")).string();
        t.cancel = cancel;
        t.backoffMs = {100, 200, 400};
        t.pollMs = 30;
        return t;
    }
};

std::vector<std::uint8_t> readFile(std::string const& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// The SHA-256 (base64) of every decoded video frame's planes, and the count of audio packets; {} when the file
// does not open.
struct Decoded
{
    std::vector<std::string> video;
    int audioPackets = 0;
    std::string audioHash;
};

Decoded decodeFile(std::string const& path)
{
    Decoded out;
    AVFormatContext* context = nullptr;
    if (avformat_open_input(&context, path.c_str(), nullptr, nullptr) < 0)
    {
        return out;
    }
    avformat_find_stream_info(context, nullptr);
    int const videoIndex = av_find_best_stream(context, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    REQUIRE(videoIndex >= 0);
    auto const* par = context->streams[videoIndex]->codecpar;
    AVCodec const* codec = avcodec_find_decoder(par->codec_id);
    REQUIRE(codec != nullptr);
    AVCodecContext* decoder = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(decoder, par);
    decoder->thread_count = 1;
    REQUIRE(avcodec_open2(decoder, codec, nullptr) >= 0);
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    Sha256 audio;
    auto drain = [&] {
        while (avcodec_receive_frame(decoder, frame) == 0)
        {
            Sha256 hash;
            auto const* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
            int const bytesPerSample = desc->comp[0].depth > 8 ? 2 : 1;
            for (int plane = 0; plane < 3 && frame->data[plane] != nullptr; ++plane)
            {
                int const h = plane == 0 ? frame->height : AV_CEIL_RSHIFT(frame->height, desc->log2_chroma_h);
                int const w = (plane == 0 ? frame->width : AV_CEIL_RSHIFT(frame->width, desc->log2_chroma_w)) * bytesPerSample;
                for (int y = 0; y < h; ++y)
                {
                    hash.update(frame->data[plane] + static_cast<std::ptrdiff_t>(y) * frame->linesize[plane], static_cast<std::size_t>(w));
                }
            }
            auto const digest = hash.finish();
            out.video.emplace_back(reinterpret_cast<char const*>(digest.data()), digest.size());
            av_frame_unref(frame);
        }
    };
    while (av_read_frame(context, packet) >= 0)
    {
        if (packet->stream_index == videoIndex)
        {
            avcodec_send_packet(decoder, packet);
            drain();
        }
        else if (context->streams[packet->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
        {
            ++out.audioPackets;
            audio.update(packet->data, static_cast<std::size_t>(packet->size));
        }
        av_packet_unref(packet);
    }
    avcodec_send_packet(decoder, nullptr);
    drain();
    auto const digest = audio.finish();
    out.audioHash.assign(reinterpret_cast<char const*>(digest.data()), digest.size());
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&decoder);
    avformat_close_input(&context);
    return out;
}

// The same export made by the worker's own code here (what a local export of these frames writes). It blends where the
// worker does: on the GPU when one is visible (Worker::runExport passes exportGpuAvailable()), else on the CPU.
std::string localExport(ExportFixture const& fixture, std::filesystem::path const& dir)
{
    auto const path = (dir / "local.mp4").string();
    std::string error;
    REQUIRE_MESSAGE(runExportJob(fixture.spec, path, fixture.reader(), exportGpuAvailable(), "local", ExportRun{}, error), error);
    return path;
}
} // namespace

// ------------------------------------------------------------------------------------------------ the shared blend

TEST_CASE("export blend: blendPictures422 is byte for byte the decode, blendInto and encode Engine::runExport did")
{
    auto const a = testPicture(1);
    auto const b = testPicture(9);
    for (double phase : {0.03, 0.25, 0.5, 0.97})
    {
        CAPTURE(phase);
        PictureSettings jpeg;
        jpeg.jpegQuality = 85;
        Frame10 fa;
        Frame10 fb;
        REQUIRE(decodePicture422(a.data(), a.size(), fa));
        REQUIRE(decodePicture422(b.data(), b.size(), fb));
        blendInto(fa, fb, phase);
        CHECK(blendPictures422(a.data(), a.size(), b.data(), b.size(), phase, jpeg) == encodePicture422(fa, jpeg));
        if (vmxAvailable())
        {
            PictureSettings vmx;
            vmx.codec = PictureCodec::Vmx;
            auto const va = encodePicture422(fa, vmx);
            auto const vb = encodePicture422(fb, vmx);
            Frame10 da;
            Frame10 db;
            REQUIRE(decodePicture422(va.data(), va.size(), da));
            REQUIRE(decodePicture422(vb.data(), vb.size(), db));
            blendInto(da, db, phase);
            // Coded like A (its quality), not at the quality this thread's rate-controlled encoder reached: va
            // and vb come from that encoder, which raises the quality by a step per picture here.
            auto const mixed = blendPictures422(va.data(), va.size(), vb.data(), vb.size(), phase, vmx);
            CHECK(mixed == encodeVmx422Like(da, va.data(), va.size(), vmx.vmx));
            int qualityA = 0;
            int qualityMixed = 0;
            int dcShift = 0;
            REQUIRE(vmxPictureCoding(va.data(), va.size(), qualityA, dcShift));
            REQUIRE(vmxPictureCoding(mixed.data(), mixed.size(), qualityMixed, dcShift));
            CHECK(qualityMixed == qualityA);
            // The same bytes on another thread (a worker's job thread), whatever its encoders did.
            std::vector<std::uint8_t> elsewhere;
            std::thread([&] {
                (void)encodePicture422(fb, vmx);
                elsewhere = blendPictures422(va.data(), va.size(), vb.data(), vb.size(), phase, vmx);
            }).join();
            CHECK(elsewhere == mixed);
        }
    }
    CHECK(blendPick(0.02) == BlendPick::A);
    CHECK(blendPick(0.021) == BlendPick::Blend);
    CHECK(blendPick(0.98) == BlendPick::B);
    // A picture that does not decode: empty (runExport keeps A).
    std::vector<std::uint8_t> const junk{1, 2, 3};
    PictureSettings jpeg;
    CHECK(blendPictures422(junk.data(), junk.size(), b.data(), b.size(), 0.5, jpeg).empty());
}

// ---------------------------------------------------------------------------------------------------- routing

TEST_CASE("job routing: exports need the format and export slots")
{
    auto health = [](std::string name, std::vector<std::string> formats, int slots, bool free, int queue = 0, bool rife = true) {
        WorkerHealth h;
        h.name = std::move(name);
        h.state = "ok";
        h.polled = true;
        h.formats = std::move(formats);
        h.exportSlots = slots;
        h.exportFree = free;
        h.queueExports = queue;
        h.offersRife = rife;
        return h;
    };
    using K = JobRoute::Kind;
    auto const ex = JobKind::Export;
    std::vector<WorkerHealth> const workers{health("busy", {"mp4", "prores"}, 1, false, 0), health("free", {"mp4"}, 1, true, 3),
        health("none", {}, 0, false, 0, true)};
    auto r = routeJob("auto", workers, LocalJobs::Fallback, true, {}, ex, "mp4");
    CHECK(r.kind == K::Remote);
    CHECK(r.worker == "free");
    r = routeJob("auto", workers, LocalJobs::Fallback, true, {}, ex, "prores");
    CHECK(r.kind == K::Remote);
    CHECK(r.worker == "busy");
    CHECK(routeJob("auto", workers, LocalJobs::Fallback, true, {"busy"}, ex, "prores").kind == K::Local);
    CHECK(routeJob("auto", workers, LocalJobs::Never, true, {"busy"}, ex, "prores").kind == K::Wait);
    // A named worker without the format or export slots fails.
    r = routeJob("none", workers, LocalJobs::Fallback, true, {}, ex, "mp4");
    CHECK(r.kind == K::Fail);
    CHECK(r.reason.find("mp4 exports") != std::string::npos);
    CHECK(routeJob("free", workers, LocalJobs::Fallback, true, {}, ex, "prores").kind == K::Fail);
    // An export-only worker: no renders, but exports.
    std::vector<WorkerHealth> const exportOnly{health("x", {"mp4"}, 1, true, 0, false)};
    CHECK(routeJob("auto", exportOnly, LocalJobs::Fallback, true).kind == K::Local);
    CHECK(routeJob("x", exportOnly, LocalJobs::Fallback, true).kind == K::Fail);
    CHECK(routeJob("x", exportOnly, LocalJobs::Fallback, true, {}, ex, "mp4").kind == K::Remote);
    // The poll: a worker with formats and no rife is ok, with neither incompatible.
    CHECK(workerStateAfterPoll(200, "1.0", {}, true, true, 0, "ok", true, {"mp4"}) == "ok");
    CHECK(workerStateAfterPoll(200, "1.0", {}, true, true, 0, "ok", true, {}) == "incompatible");
}

// ----------------------------------------------------------------------------------------------- remote export

TEST_CASE("remote export: x264 on the worker is the same file as here, with blends, audio and silence")
{
    if (!x264Here())
    {
        MESSAGE("FFmpeg has no libx264 here: skipped");
        return;
    }
    auto const dir = freshDir("mxl-replay-rexport");
    LiveWorker live(dir / "worker");
    WorkerClient client("w", localUrl(live.port), "secret-a");
    std::uint64_t up = 0;
    std::uint64_t down = 0;
    client.setByteCounter([&](bool isUp, std::uint64_t bytes) { (isUp ? up : down) += bytes; });
    ExportFixture const fixture(24);
    auto task = fixture.task("node.export-1", dir);
    std::vector<std::string> phases;
    std::int64_t lastDone = -1;
    std::string encoder;
    std::uint64_t admitted = 0;
    task.phase = [&](char const* phase) {
        if (phases.empty() || phases.back() != phase)
        {
            phases.emplace_back(phase);
        }
    };
    task.progress = [&](std::int64_t done, std::int64_t total) {
        CHECK(total == 24);
        CHECK(done >= lastDone);
        lastDone = done;
    };
    task.encoder = [&](std::string const& e) { encoder = e; };
    task.admit = [&](std::uint64_t bytes) {
        admitted = bytes;
        return std::string{};
    };
    auto const outcome = runRemoteExport(client, task);
    REQUIRE_MESSAGE(outcome.kind == RemoteExportOutcome::Kind::Done, outcome.error);
    CHECK(outcome.encoder == "x264");
    CHECK(encoder == "x264");
    CHECK(lastDone == 24);
    CHECK(outcome.resubmits == 0);
    CHECK(outcome.resumes == 0);
    CHECK(admitted == outcome.bytes);
    CHECK(phases == std::vector<std::string>{"sending", "encoding", "fetching"});
    CHECK_FALSE(std::filesystem::exists(task.partPath));
    REQUIRE(std::filesystem::exists(task.finalPath));
    CHECK(std::filesystem::file_size(task.finalPath) == outcome.bytes);
    CHECK(up > 0);
    CHECK(down >= outcome.bytes);
    // Deleted on the worker once checked.
    JobStatus status;
    CHECK(client.job("node.export-1", status).status == 404);

    auto const local = localExport(fixture, dir);
    auto const remote = decodeFile(task.finalPath);
    auto const here = decodeFile(local);
    REQUIRE(remote.video.size() == 24);
    CHECK(remote.video == here.video);
    CHECK(remote.audioPackets == here.audioPackets);
    CHECK(remote.audioHash == here.audioHash);
    // x264 and the muxer are deterministic here: the very same bytes.
    CHECK(readFile(task.finalPath) == readFile(local));

    // Without audio: silence on every frame, still the same as here.
    ExportFixture silent(10, false);
    auto silentTask = silent.task("node.export-2", dir);
    auto const second = runRemoteExport(client, silentTask);
    REQUIRE_MESSAGE(second.kind == RemoteExportOutcome::Kind::Done, second.error);
    std::filesystem::remove(dir / "local.mp4");
    CHECK(readFile(silentTask.finalPath) == readFile(localExport(silent, dir)));
    std::filesystem::remove_all(dir);
}

TEST_CASE("remote export: a download cut off resumes with Range; a digest mismatch fails")
{
    if (!x264Here())
    {
        MESSAGE("FFmpeg has no libx264 here: skipped");
        return;
    }
    auto const dir = freshDir("mxl-replay-rexport-range");
    LiveWorker live(dir / "worker");
    ExportFixture const fixture(30);
    {
        SpoilingProxy proxy(live.port, SpoilingProxy::Mode::Cut, 1, 700);
        WorkerClient client("w", localUrl(proxy.port()), "secret-a");
        auto const task = fixture.task("node.export-1", dir);
        auto const outcome = runRemoteExport(client, task);
        REQUIRE_MESSAGE(outcome.kind == RemoteExportOutcome::Kind::Done, outcome.error);
        CHECK(proxy.spoiled() == 1);
        CHECK(outcome.resumes == 1);
        CHECK(readFile(task.finalPath) == readFile(localExport(fixture, dir)));
    }
    {
        SpoilingProxy proxy(live.port, SpoilingProxy::Mode::Corrupt, 100);
        WorkerClient client("w", localUrl(proxy.port()), "secret-a");
        auto const task = fixture.task("node.export-2", dir);
        auto const outcome = runRemoteExport(client, task);
        CHECK(outcome.kind == RemoteExportOutcome::Kind::Failed);
        CHECK(outcome.error.find("SHA-256") != std::string::npos);
        // Fetched twice (one more try), then given up: nothing left here, the job deleted on the worker.
        CHECK(proxy.spoiled() == 2);
        CHECK_FALSE(std::filesystem::exists(task.partPath));
        CHECK_FALSE(std::filesystem::exists(task.finalPath));
        WorkerClient direct("w", localUrl(live.port), "secret-a");
        JobStatus status;
        CHECK(direct.job("node.export-2", status).status == 404);
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("remote export: no room here fails with the reason and leaves the file on the worker")
{
    if (!x264Here())
    {
        MESSAGE("FFmpeg has no libx264 here: skipped");
        return;
    }
    auto const dir = freshDir("mxl-replay-rexport-room");
    LiveWorker live(dir / "worker");
    WorkerClient client("w", localUrl(live.port), "secret-a");
    ExportFixture const fixture(8);
    auto task = fixture.task("node.export-1", dir);
    task.admit = [](std::uint64_t bytes) { return "not enough free storage for " + std::to_string(bytes) + " bytes"; };
    auto const outcome = runRemoteExport(client, task);
    CHECK(outcome.kind == RemoteExportOutcome::Kind::Failed);
    CHECK(outcome.error.find("not enough free storage") != std::string::npos);
    CHECK(outcome.keptOnWorker);
    CHECK_FALSE(std::filesystem::exists(task.partPath));
    CHECK_FALSE(std::filesystem::exists(task.finalPath));
    JobStatus status;
    REQUIRE(client.job("node.export-1", status).status == 200);
    CHECK(status.state == "done");
    CHECK(status.fileBytes > 0);
    std::filesystem::remove_all(dir);
}

TEST_CASE("remote export: a worker restart in the middle submits it again and it completes")
{
    if (!x264Here())
    {
        MESSAGE("FFmpeg has no libx264 here: skipped");
        return;
    }
    auto const dir = freshDir("mxl-replay-rexport-restart");
    LiveWorker live(dir / "worker", 40);
    int const port = live.port;
    WorkerClient client("w", localUrl(port), "secret-a");
    ExportFixture const fixture(30);
    auto task = fixture.task("node.export-1", dir);
    std::atomic<std::int64_t> done{0};
    task.progress = [&](std::int64_t d, std::int64_t) { done = d; };
    task.backoffMs = {200, 400, 800};
    std::thread restarter([&] {
        waitUntil([&] { return done.load() >= 5; }, 10000);
        live.kill();
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        live.start(5, port);
    });
    auto const outcome = runRemoteExport(client, task);
    restarter.join();
    REQUIRE_MESSAGE(outcome.kind == RemoteExportOutcome::Kind::Done, outcome.error);
    CHECK(outcome.resubmits >= 1);
    CHECK(readFile(task.finalPath) == readFile(localExport(fixture, dir)));
    std::filesystem::remove_all(dir);
}

TEST_CASE("remote export: cancel deletes the job on the worker and leaves no file")
{
    if (!x264Here())
    {
        MESSAGE("FFmpeg has no libx264 here: skipped");
        return;
    }
    auto const dir = freshDir("mxl-replay-rexport-cancel");
    LiveWorker live(dir / "worker", 100);
    WorkerClient client("w", localUrl(live.port), "secret-a");
    ExportFixture const fixture(40);
    std::atomic<bool> cancel{false};
    auto task = fixture.task("node.export-1", dir, &cancel);
    task.progress = [&](std::int64_t d, std::int64_t) {
        if (d >= 2)
        {
            cancel = true;
        }
    };
    auto const started = Clock::now();
    auto const outcome = runRemoteExport(client, task);
    CHECK(outcome.kind == RemoteExportOutcome::Kind::Cancelled);
    CHECK(Clock::now() - started < std::chrono::seconds(4));
    JobStatus status;
    CHECK(waitUntil([&] { return client.job("node.export-1", status).status == 404; }, 2000));
    CHECK(waitUntil([&] { return live.worker->status().runningExports == 0; }, 3000));
    CHECK_FALSE(std::filesystem::exists(task.partPath));
    CHECK_FALSE(std::filesystem::exists(task.finalPath));
    std::filesystem::remove_all(dir);
}

TEST_CASE("remote export: 401 fails at once, an unreachable worker is given up")
{
    auto const dir = freshDir("mxl-replay-rexport-errors");
    ExportFixture const fixture(4);
    {
        LiveWorker live(dir / "worker");
        WorkerClient wrong("w", localUrl(live.port), "nope");
        auto const outcome = runRemoteExport(wrong, fixture.task("node.export-1", dir));
        CHECK(outcome.kind == RemoteExportOutcome::Kind::Failed);
        CHECK(outcome.error.find("401") != std::string::npos);
    }
    {
        // The worker is gone: nobody listens on its port any more.
        int port = 0;
        {
            LiveWorker gone(dir / "worker2");
            port = gone.port;
        }
        WorkerClient client("w", localUrl(port), "secret-a");
        auto const outcome = runRemoteExport(client, fixture.task("node.export-2", dir));
        CHECK(outcome.kind == RemoteExportOutcome::Kind::Unavailable);
    }
    std::filesystem::remove_all(dir);
}

// --------------------------------------------------------------------------------------------- engine end to end

namespace
{
struct ExportRig
{
    std::filesystem::path dir;
    std::map<std::string, std::string> env;
    std::unique_ptr<Engine> engine;
    std::string clipId;
    static constexpr std::uint64_t kBase = 1000ull * 1000000000ull;
    static constexpr std::uint64_t kPeriod = 20000000ull;

    ExportRig(std::string const& name, std::map<std::string, std::string> extra, int frames = 10)
        : dir(freshDir(name))
    {
        env = {{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
            {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"},
            {"REPLAY_PROTECT_MAX_PCT", "90"}, {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}, {"REPLAY_WORKER_TOKEN", "secret-a"},
            {"REPLAY_PREVIEW_ENCODER", "x264"}};
        for (auto const& [k, v] : extra)
        {
            env[k] = v;
        }
        open();
        // Frames of camera 1 with a moving gradient; audio on even frames only (odd ones export as silence).
        for (int i = 0; i < frames; ++i)
        {
            auto const tai = kBase + static_cast<std::uint64_t>(i) * kPeriod;
            if (i % 2 == 0)
            {
                std::vector<float> audio(960 * 2);
                for (std::size_t s = 0; s < audio.size(); ++s)
                {
                    audio[s] = 0.2f * std::sin(static_cast<float>(s + static_cast<std::size_t>(i) * 1920) * 0.03f);
                }
                engine->ingestAudio(1, tai, std::move(audio), 2);
            }
            auto const picture = testPicture(i);
            Frame10 frame;
            REQUIRE(decodePicture422(picture.data(), picture.size(), frame));
            engine->ingestVideo(1, 1, tai, std::move(frame));
        }
        engine->pause(1);
        engine->setPosition(1, kBase + kPeriod);
        engine->markIn(1);
        engine->setPosition(1, kBase + 7 * kPeriod);
        engine->markOut(1);
        std::string error;
        clipId = engine->createClip(1, "goal", true, false, error);
        REQUIRE(error.empty());
        REQUIRE_FALSE(clipId.empty());
    }
    void open()
    {
        auto const loaded = loadConfig(env, {});
        engine = std::make_unique<Engine>(loaded.config, loaded.flat, std::map<std::string, std::string>{});
        engine->openBuffer();
        engine->setWorkerRetryBackoff({100, 200, 300});
    }
    ~ExportRig()
    {
        engine.reset();
        std::filesystem::remove_all(dir);
    }
    [[nodiscard]] Json job(std::string const& id) const
    {
        Json json;
        REQUIRE(parseJson(engine->exportJson(id), json));
        return json;
    }
    [[nodiscard]] std::string field(std::string const& id, char const* key) const
    {
        auto const json = job(id);
        auto const* value = json.get(key);
        REQUIRE(value != nullptr);
        if (value->kind == Json::Kind::Null)
        {
            return "null";
        }
        if (value->kind == Json::Kind::Number)
        {
            return std::to_string(static_cast<long long>(jsonDouble(*value).value_or(-1)));
        }
        return value->text;
    }
    std::string start(std::string const& where, double speed = 0)
    {
        std::string error;
        auto const id = engine->startExport(clipId, "mp4", speed, error, where);
        INFO(error);
        REQUIRE_FALSE(id.empty());
        return id;
    }
    bool waitEnd(std::string const& id, int ms)
    {
        return waitUntil([&] {
            auto const state = field(id, "state");
            return state != "queued" && state != "running";
        }, ms);
    }
    [[nodiscard]] std::string file(std::string const& id) const
    {
        std::string path;
        std::string name;
        REQUIRE(engine->exportFile(id, path, name));
        return path;
    }
};
} // namespace

TEST_CASE("engine: an export on a worker decodes to the same frames as one here, at 100 % and at a speed")
{
    if (!x264Here())
    {
        MESSAGE("FFmpeg has no libx264 here: skipped");
        return;
    }
    LiveWorker live(freshDir("mxl-replay-eexport-worker"));
    ExportRig rig("mxl-replay-eexport", {{"REPLAY_WORKERS", "w1=http://127.0.0.1:" + std::to_string(live.port)}});
    rig.engine->pollWorkers();
    Json workers;
    REQUIRE(parseJson(rig.engine->workersJson(), workers));
    CHECK(workers.items[0].get("state")->text == "ok");
    for (double speed : {0.0, 0.5, 0.3})
    {
        CAPTURE(speed);
        auto const here = rig.start("local", speed);
        REQUIRE(rig.waitEnd(here, 20000));
        REQUIRE(rig.field(here, "state") == "done");
        CHECK(rig.field(here, "where") == "local");
        CHECK(rig.field(here, "worker") == "null");
        auto const there = rig.start("auto", speed);
        REQUIRE(rig.waitEnd(there, 20000));
        INFO(rig.field(there, "error"));
        REQUIRE(rig.field(there, "state") == "done");
        CHECK(rig.field(there, "where") == "w1");
        CHECK(rig.field(there, "worker") == "w1");
        CHECK(rig.field(there, "phase") == "done");
        CHECK(rig.field(there, "encoder") == "x264");
        CHECK(rig.field(there, "frames_done") == rig.field(there, "frames_total"));
        CHECK(rig.field(there, "frames_total") == rig.field(here, "frames_total"));
        auto const a = decodeFile(rig.file(here));
        auto const b = decodeFile(rig.file(there));
        CHECK(a.video.size() == static_cast<std::size_t>(std::stoi(rig.field(here, "frames_total"))));
        CHECK(a.video == b.video);
        CHECK(a.audioHash == b.audioHash);
        CHECK(readFile(rig.file(here)) == readFile(rig.file(there)));
    }
    auto const metrics = rig.engine->metrics().render();
    CHECK(metrics.find("mxl_replay_worker_jobs_total{kind=\"export\",result=\"done\",worker=\"w1\"} 3") != std::string::npos);
    CHECK(metrics.find("mxl_replay_worker_bytes_total{direction=\"down\",worker=\"w1\"}") != std::string::npos);
    CHECK(metrics.find("mxl_replay_worker_bytes_total{direction=\"up\",worker=\"w1\"}") != std::string::npos);
    // Nothing left on the worker.
    CHECK(live.worker->status().queuedExports == 0);
}

TEST_CASE("engine: the sidecar of a remote export names its worker, and reads back after a restart")
{
    if (!x264Here())
    {
        MESSAGE("FFmpeg has no libx264 here: skipped");
        return;
    }
    LiveWorker live(freshDir("mxl-replay-eexport-sidecar-worker"));
    ExportRig rig("mxl-replay-eexport-sidecar", {{"REPLAY_WORKERS", "w1=http://127.0.0.1:" + std::to_string(live.port)}});
    rig.engine->pollWorkers();
    auto const id = rig.start("w1");
    REQUIRE(rig.waitEnd(id, 20000));
    REQUIRE(rig.field(id, "state") == "done");
    auto const bytes = rig.field(id, "bytes");
    Json sidecar;
    std::ifstream in(rig.dir / "media" / "exports" / (id + ".json"));
    std::string const text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    REQUIRE(parseJson(text, sidecar));
    REQUIRE(sidecar.get("worker") != nullptr);
    CHECK(sidecar.get("worker")->text == "w1");
    CHECK(sidecar.get("encoder")->text == "x264");
    // No .part left behind.
    for (auto const& entry : std::filesystem::directory_iterator(rig.dir / "media" / "exports"))
    {
        CHECK(entry.path().extension() != ".part");
    }
    rig.engine.reset();
    rig.open();
    CHECK(rig.field(id, "state") == "done");
    CHECK(rig.field(id, "where") == "w1");
    CHECK(rig.field(id, "worker") == "w1");
    CHECK(rig.field(id, "bytes") == bytes);
}

TEST_CASE("engine: a worker lost in the middle of an export starts it again here (fallback)")
{
    if (!x264Here())
    {
        MESSAGE("FFmpeg has no libx264 here: skipped");
        return;
    }
    LiveWorker live(freshDir("mxl-replay-eexport-lost-worker"), 150);
    ExportRig rig("mxl-replay-eexport-lost", {{"REPLAY_WORKERS", "w1=http://127.0.0.1:" + std::to_string(live.port)}});
    rig.engine->pollWorkers();
    auto const id = rig.start("auto", 0.3);
    REQUIRE(waitUntil([&] { return std::stoi(rig.field(id, "frames_done")) >= 2; }, 10000));
    CHECK(rig.field(id, "phase") == "encoding");
    CHECK(rig.field(id, "where") == "w1");
    live.kill();
    REQUIRE(rig.waitEnd(id, 20000));
    INFO(rig.field(id, "error"));
    CHECK(rig.field(id, "state") == "done");
    CHECK(rig.field(id, "where") == "local");
    CHECK(rig.field(id, "worker") == "null");
    CHECK(rig.field(id, "frames_done") == rig.field(id, "frames_total"));
    auto const metrics = rig.engine->metrics().render();
    CHECK(metrics.find("mxl_replay_worker_fallbacks_total{kind=\"export\"} 1") != std::string::npos);
    CHECK(metrics.find("mxl_replay_worker_jobs_total{kind=\"export\",result=\"unavailable\",worker=\"w1\"} 1") != std::string::npos);
}

TEST_CASE("engine: a lost worker with REPLAY_LOCAL_JOBS=never fails the export; with never and no worker it stays queued")
{
    if (!x264Here())
    {
        MESSAGE("FFmpeg has no libx264 here: skipped");
        return;
    }
    LiveWorker live(freshDir("mxl-replay-eexport-never-worker"), 150);
    ExportRig rig("mxl-replay-eexport-never", {{"REPLAY_WORKERS", "w1=http://127.0.0.1:" + std::to_string(live.port)}, {"REPLAY_LOCAL_JOBS", "never"}});
    rig.engine->pollWorkers();
    auto const id = rig.start("auto", 0.3);
    REQUIRE(waitUntil([&] { return std::stoi(rig.field(id, "frames_done")) >= 2; }, 10000));
    live.kill();
    REQUIRE(rig.waitEnd(id, 20000));
    CHECK(rig.field(id, "state") == "failed");
    CHECK(rig.field(id, "error").find("REPLAY_LOCAL_JOBS=never") != std::string::npos);
    for (auto const& entry : std::filesystem::directory_iterator(rig.dir / "media" / "exports"))
    {
        CHECK(entry.path().extension() != ".part");
    }
    // The worker is unreachable now: the next export waits.
    auto const queued = rig.start("auto");
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    CHECK(rig.field(queued, "state") == "queued");
    CHECK(rig.field(queued, "where") == "null");
    CHECK(rig.engine->deleteExport(queued));
}

TEST_CASE("engine: cancelling a remote export deletes its job on the worker")
{
    if (!x264Here())
    {
        MESSAGE("FFmpeg has no libx264 here: skipped");
        return;
    }
    LiveWorker live(freshDir("mxl-replay-eexport-cancel-worker"), 150);
    ExportRig rig("mxl-replay-eexport-cancel", {{"REPLAY_WORKERS", "w1=http://127.0.0.1:" + std::to_string(live.port)}});
    rig.engine->pollWorkers();
    auto const id = rig.start("w1", 0.3);
    REQUIRE(waitUntil([&] { return std::stoi(rig.field(id, "frames_done")) >= 1; }, 10000));
    CHECK(rig.engine->deleteExport(id));
    CHECK(waitUntil([&] { return live.worker->status().runningExports == 0 && live.worker->status().queuedExports == 0; }, 3000));
    CHECK(waitUntil([&] {
        for (auto const& entry : std::filesystem::directory_iterator(rig.dir / "media" / "exports"))
        {
            if (entry.path().extension() == ".part" || entry.path().extension() == ".mp4")
            {
                return false;
            }
        }
        return true;
    }, 3000));
}
