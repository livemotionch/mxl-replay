#include "app/composer.hpp"
#include "app/operator_mosaic.hpp"
#include "app/mosaic_output.hpp"
#include "app/engine.hpp"
#include "config/config.hpp"
#include "domain/scan.hpp"
#include "flow/cuda_flow.hpp"
#include "media/mosaic.hpp"
#include "media/timebase.hpp"
#include "media/v210.hpp"
#include "media/vmx.hpp"
#include "mxl/io.hpp"
#include "nmos/node.hpp"
#include "ops/api.hpp"
#include "ops/child.hpp"
#include "ops/httpserver.hpp"
#include "ops/preview.hpp"
#include "ops/publisher.hpp"
#include "tally/tsl.hpp"
#include "util/logging.hpp"
#include "version.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <sys/resource.h>
#include <pthread.h>
#include <thread>
#include <vector>

extern char** environ;

namespace
{
std::atomic<bool> gStop{false};
std::atomic<int> gSignal{0};

void onSignal(int signal)
{
    gSignal.store(signal);
    gStop.store(true);
}

std::map<std::string, std::string> environmentMap()
{
    std::map<std::string, std::string> env;
    for (char** cursor = environ; cursor != nullptr && *cursor != nullptr; ++cursor)
    {
        std::string entry(*cursor);
        auto const eq = entry.find('=');
        if (eq != std::string::npos)
        {
            env.emplace(entry.substr(0, eq), entry.substr(eq + 1));
        }
    }
    return env;
}
} // namespace

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0)
        {
            std::cout << "mxl-replay " << REPLAY_VERSION << "\nMXL pin " << REPLAY_MXL_REVISION << "\nUsage: mxl-replay [--config FILE]\n";
            return 0;
        }
    }
    // Every MXL flow keeps one descriptor per grain (50 for 1 s at 50p): four cameras
    // and four channels (video, audio, ANC each) pass Docker's default soft limit of
    // 1024, and further readers then fail with "Too many open files".
    rlimit files{};
    if (getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < files.rlim_max)
    {
        files.rlim_cur = files.rlim_max;
        setrlimit(RLIMIT_NOFILE, &files);
    }
    auto env = environmentMap();
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--config") == 0 && i + 1 < argc && env.count("REPLAY_CONFIG_FILE") == 0)
        {
            env["REPLAY_CONFIG_FILE"] = argv[++i];
        }
    }
    replay::setLogFormatJson(true);
    try
    {
        std::map<std::string, std::string> file;
        auto const configPath = env.count("REPLAY_CONFIG_FILE") ? env["REPLAY_CONFIG_FILE"] : std::string{};
        if (!configPath.empty())
        {
            file = replay::readConfigFile(configPath);
        }
        auto const stateDir = replay::stateDirectory(env, file);
        auto loaded = replay::loadStartupConfig(env, file, stateDir + "/config.json");
        replay::setLogLevel(replay::parseLogLevel(loaded.config.logLevel));
        replay::setLogFormatJson(loaded.config.logFormat != "text");
        // REPLAY_GPU=rife: before anything here touches CUDA (the RIFE helper is its own process and keeps the GPU).
        replay::setReplayGpuOff(loaded.config.gpuUse == "rife");
        auto const flat = loaded.flat;
        // Previews (SPECIFICATION.md §8.6): JPEG on request, or one WebRTC mosaic. In own mode the image's
        // MediaMTX runs as a supervised child, started while this process is still small (fork).
        auto const preview = replay::previewPlan(loaded.config);
        replay::ChildProcess mediamtx("mediamtx");
        if (preview.ownMediamtx)
        {
            auto const path = loaded.config.stateDir + "/mediamtx.yml";
            std::filesystem::create_directories(loaded.config.stateDir);
            std::ofstream yml(path, std::ios::binary | std::ios::trunc);
            yml << replay::renderMediamtxConfig(loaded.config);
            if (!yml.flush())
            {
                replay::logError("mediamtx_config_failed", {{"path", path}});
                return 75;
            }
            mediamtx.start({"mediamtx", path});
        }
        if (loaded.config.codec == replay::PictureCodec::Vmx && !replay::vmxAvailable())
        {
            throw replay::StartupError(78, "REPLAY_CODEC=vmx needs an x86-64 CPU with AVX2 and BMI2 (and a build with VMX)");
        }
        if (!replay::setTimecodeZone(loaded.config.timezone))
        {
            replay::logWarn("timezone_unknown", {{"zone", loaded.config.timezone}, {"using", "UTC"}});
        }
        replay::Engine engine(std::move(loaded.config), flat, loaded.state);
        // The camera tiles' decoded stored frames, shared by the multiview composers and the operators' mosaics; made
        // before them, so it outlives both.
        replay::MultiviewTileCache tileCache;
        // The mosaic and its encoder outlive the reader and playout threads that draw into it.
        std::unique_ptr<replay::PreviewMosaic> mosaic;
        std::unique_ptr<replay::PreviewPublisher> publisher;
        // The operators' multiview streams (WebRTC mode, OP<n>_MULTIVIEW): one publisher each, made with the composers
        // below. Each owns its source, which shares its composer: no order of destruction leaves one reading a
        // composer that is gone.
        struct MultiviewStream
        {
            int op = 0;
            std::unique_ptr<replay::MultiviewPreviewSource> source;
            std::unique_ptr<replay::PreviewPublisher> publisher;
        };
        std::vector<MultiviewStream> multiviewStreams;
        // Each operator's mosaic (PREVIEW_OPERATOR_MOSAIC): the shared canvas with its camera tiles at the operator's
        // synced pick, published instead of the shared mosaic. Declared after the mosaic: destroyed before it.
        struct OperatorMosaicStream
        {
            int op = 0;
            std::unique_ptr<replay::OperatorMosaic> source;
            std::unique_ptr<replay::PreviewPublisher> publisher;
        };
        std::vector<OperatorMosaicStream> operatorMosaics;
        // PREVIEW_MOSAIC_OUTPUT=mxl: each mosaic an MXL sender (made once the MXL bridge runs; stopped before it).
        // Declared after the mosaics: destroyed before them.
        std::vector<std::unique_ptr<replay::MosaicMxlOutput>> mosaicOutputs;
        if (preview.webrtc)
        {
            auto const& cfg = engine.config();
            // With VMX the pictures never pass through the GPU: the tiles are drawn on the CPU. As MXL senders the
            // mosaics are written from host memory: the canvas is there too.
            mosaic = std::make_unique<replay::PreviewMosaic>(replay::mosaicLayout(cfg),
                !preview.mxl && replay::cudaFlowAvailable() && cfg.codec == replay::PictureCodec::Jpeg);
            replay::PreviewPublisher::Options options;
            options.bitrate = std::int64_t{cfg.previewBitrateKbps} * 1000;
            options.encoder = cfg.previewEncoder;
            engine.setPreviewMosaic(mosaic.get());
            if (preview.sharedPublished() && !preview.mxl)
            {
                publisher = std::make_unique<replay::PreviewPublisher>(*mosaic, preview.publishUrl, cfg.format.rateNum, cfg.format.rateDen * replay::mosaicStep(cfg), options);
                publisher->start([&engine](double seconds) { engine.metrics().observe("preview_encode_seconds", {}, seconds); });
            }
            // The synced tiles on the GPU when there is one and the frames are JPEG, also when the shared canvas is in
            // host memory (an MXL sender): copyTo then downloads only the tiles.
            bool const operatorMosaicsOnGpu = !preview.operatorMosaics.empty() && replay::cudaFlowAvailable() && cfg.codec == replay::PictureCodec::Jpeg;
            // The tile ring (PREVIEW_OPERATOR_MOSAIC_RING_MB): the recorded grains scaled to the camera tile while they
            // are on the GPU, so the operators' mosaics copy recent positions instead of decoding them.
            std::shared_ptr<replay::GpuTileRing> tileRing;
            auto const firstCamera = std::find_if(mosaic->layout().tiles.begin(), mosaic->layout().tiles.end(), [](auto const& t) { return t.kind == "camera"; });
            if (operatorMosaicsOnGpu && engine.recordsOnGpu() && cfg.previewOperatorMosaicRingMb > 0 && firstCamera != mosaic->layout().tiles.end())
            {
                auto const slotBytes = static_cast<std::int64_t>(firstCamera->w) * firstCamera->h * 3 / 2;
                auto const cameras = static_cast<std::int64_t>(cfg.cameras.size());
                auto const slots = static_cast<int>(std::int64_t{cfg.previewOperatorMosaicRingMb} * 1024 * 1024 / (slotBytes * std::max<std::int64_t>(1, cameras)));
                if (slots > 0)
                {
                    tileRing = replay::gpuTileRingCreate(static_cast<int>(cameras), slots, firstCamera->w, firstCamera->h);
                }
                // The ring holds the grains on the mosaic grid: every mosaicStep-th one.
                auto const seconds = static_cast<double>(slots) * replay::mosaicStep(cfg) * cfg.format.rateDen / std::max(1, cfg.format.rateNum);
                if (tileRing)
                {
                    engine.setTileRing(tileRing);
                    replay::logInfo("operator_mosaic_ring", {{"cameras", std::to_string(cameras)}, {"slots", std::to_string(slots)}, {"seconds", std::to_string(seconds)},
                                                              {"tile", std::to_string(firstCamera->w) + "x" + std::to_string(firstCamera->h)},
                                                              {"mb", std::to_string(cfg.previewOperatorMosaicRingMb)}});
                }
                else
                {
                    replay::logWarn("operator_mosaic_ring_unavailable", {{"mb", std::to_string(cfg.previewOperatorMosaicRingMb)}, {"slots", std::to_string(slots)}});
                }
            }
            for (auto const& planned : preview.operatorMosaics)
            {
                OperatorMosaicStream made;
                made.op = planned.op;
                made.source = std::make_unique<replay::OperatorMosaic>(engine, planned.op, *mosaic, tileCache, -1, operatorMosaicsOnGpu, tileRing);
                if (!preview.mxl)
                {
                    auto own = options;
                    own.threadName = "rp-ompub-" + std::to_string(planned.op);
                    made.publisher = std::make_unique<replay::PreviewPublisher>(*made.source, planned.publishUrl, cfg.format.rateNum, cfg.format.rateDen * replay::mosaicStep(cfg), own);
                    replay::Labels const labels{{"operator", std::to_string(planned.op)}};
                    made.publisher->start([&engine, labels](double seconds) { engine.metrics().observe("preview_encode_seconds", labels, seconds); });
                }
                replay::logInfo("preview_operator_mosaic", {{"operator", std::to_string(planned.op)}, {"url", preview.mxl ? std::string("mxl") : planned.publishUrl},
                                                               {"composed_on", made.source->composedOnDevice() ? "gpu" : "cpu"}});
                operatorMosaics.push_back(std::move(made));
            }
            replay::logInfo("preview", {{"mode", "webrtc"}, {"publish", preview.mxl ? "mxl" : preview.ownMediamtx ? "own" : "shared"}, {"url", preview.mxl ? std::string() : preview.publishUrl},
                                           {"canvas", std::to_string(mosaic->layout().width) + "x" + std::to_string(mosaic->layout().height)},
                                           {"composed_on", mosaic->onDevice() ? "gpu" : "cpu"}});
        }
        engine.setPreviewStatus([&publisher, &mediamtx, &multiviewStreams, &operatorMosaics, &mosaicOutputs] {
            // As MXL senders: the first one stands for "the mosaic", each operator's as its own.
            if (!mosaicOutputs.empty())
            {
                auto status = mosaicOutputs.front()->status();
                for (auto const& output : mosaicOutputs)
                {
                    if (output->op() != 0)
                    {
                        auto const published = output->status();
                        status.operatorMosaics.push_back({output->op(), published.state, published.error, published.encoder, published.frames});
                    }
                }
                return status;
            }
            // Without the shared mosaic's publisher: operator 1's mosaic stands for "the mosaic".
            auto status = publisher ? publisher->status() : !operatorMosaics.empty() && operatorMosaics.front().publisher ? operatorMosaics.front().publisher->status() : replay::PreviewStatus{};
            for (auto const& stream : operatorMosaics)
            {
                if (!stream.publisher)
                {
                    continue;
                }
                auto const published = stream.publisher->status();
                status.operatorMosaics.push_back({stream.op, published.state, published.error, published.encoder, published.frames});
            }
            status.mediamtxRunning = mediamtx.running();
            status.mediamtxRestarts = mediamtx.restarts();
            for (auto const& stream : multiviewStreams)
            {
                auto const published = stream.publisher->status();
                status.multiview.push_back({stream.op, published.state, published.error, published.encoder, published.frames});
            }
            return status;
        });
        replay::HttpServer server;
        // HTTP first: /livez answers while the retained segments are indexed (minutes for
        // hours of buffer); /readyz and the API answer 503 until the buffer is open.
        if (engine.config().webEnable)
        {
            // Upload bodies go to a file in the storage directory as they arrive, not into memory (1.8.2).
            server.start(
                engine.config().webPort, [&](replay::HttpRequest const& request) { return replay::handleApi(engine, request); }, replay::uploadBodyFiles(engine));
            replay::logInfo("web_listen", {{"port", std::to_string(server.port())}});
        }
        engine.openBuffer();
        // Instance sync (/api/v2/sync): the hub's thread commits the engine's own changes and ticks every 40 ms.
        engine.startSync();
        engine.startRenderWorker();
        // The operators' mosaics refresh their synced tiles once the buffer is open.
        for (auto& stream : operatorMosaics)
        {
            stream.source->start();
        }
        // TSL UMD 5.0 tally (SPECIFICATION.md §8.8): a rising red plays a Cued or Paused channel.
        replay::TslListener tsl;
        if (engine.config().tslEnable)
        {
            auto const udp = engine.config().tslUdpPort;
            auto const tcp = engine.config().tslTcpPort;
            if (!tsl.start(udp, tcp, [&engine](replay::TslMessage const& message) { engine.applyTally(message); }))
            {
                throw replay::StartupError(75, "cannot bind the TSL ports " + std::to_string(udp) + "/udp and " + std::to_string(tcp) + "/tcp");
            }
            replay::logInfo("tsl_listening", {{"udp", std::to_string(udp)}, {"tcp", std::to_string(tcp)}});
        }
        replay::NmosNode node(engine.config(), engine);
        node.start();
        replay::MxlBridge bridge(engine);
        bridge.start();
        if (preview.mxl && mosaic)
        {
            for (int const op : preview.mxlMosaics)
            {
                replay::PreviewSource const* source = mosaic.get();
                for (auto const& stream : operatorMosaics)
                {
                    if (stream.op == op)
                    {
                        source = stream.source.get();
                    }
                }
                mosaicOutputs.push_back(std::make_unique<replay::MosaicMxlOutput>(engine, bridge, *source, op, preview.mxlFormat));
                mosaicOutputs.back()->start();
            }
        }
        std::signal(SIGTERM, onSignal);
        std::signal(SIGINT, onSignal);
        auto const period = std::chrono::nanoseconds(replay::framePeriodNs(engine.config().format.rateNum, engine.config().format.rateDen));
        // Each operator with OP<n>_MULTIVIEW composes its multiview on its own thread and output grid, as a channel's
        // playout (docs/plans/multiview.md §3): nobody waits for it, it waits for nobody. The decoded camera tiles are
        // shared between the operators. Made before any thread starts: an exception here must not unwind past
        // joinable threads (std::terminate).
        std::vector<std::shared_ptr<replay::MultiviewComposer>> composers;
        for (auto const& op : engine.config().operators.list())
        {
            if (op.multiview)
            {
                composers.push_back(std::make_shared<replay::MultiviewComposer>(engine, op.index, tileCache));
            }
        }
        // WebRTC mode: each multiview is also a stream (SPECIFICATION.md §8.9), at the composer's rate. The composer hands
        // its latest picture over after each compose and goes on; the publisher's own thread (nice +10, as the composer)
        // fits it into PREVIEW_MULTIVIEW_MAX_HEIGHT, converts and encodes it with libx264 at PREVIEW_MULTIVIEW_BITRATE_KBPS (a
        // host picture: no NVENC).
        for (auto const& stream : preview.multiview)
        {
            auto const found = std::find_if(composers.begin(), composers.end(), [&](auto const& c) { return c->op() == stream.op; });
            if (found == composers.end())
            {
                continue;
            }
            auto const& cfg = engine.config();
            MultiviewStream made;
            made.op = stream.op;
            // On the GPU (scaled there, NVENC) unless the encoder is x264 or there is no device.
            bool const onGpu = cfg.previewEncoder != "x264" && replay::cudaFlowAvailable();
            made.source = std::make_unique<replay::MultiviewPreviewSource>(*found, stream.width, stream.height, onGpu);
            replay::PreviewPublisher::Options options;
            options.driven = true;
            options.threadName = "rp-mvpub-" + std::to_string(stream.op);
            options.nice = 10;
            options.threads = 4;
            options.bitrate = std::int64_t{cfg.previewMultiviewBitrateKbps} * 1000;
            options.encoder = cfg.previewEncoder;
            made.publisher = std::make_unique<replay::PreviewPublisher>(*made.source, stream.publishUrl, cfg.format.rateNum, cfg.format.rateDen * replay::mosaicStep(cfg), options);
            (*found)->onComposed([publisher = made.publisher.get()](std::uint64_t tai) { publisher->picture(tai); });
            replay::Labels const labels{{"operator", std::to_string(stream.op)}};
            made.publisher->start([&engine, labels](double seconds) { engine.metrics().observe("preview_multiview_encode_seconds", labels, seconds); });
            replay::logInfo("preview_multiview", {{"operator", std::to_string(stream.op)}, {"url", stream.publishUrl},
                                                     {"size", std::to_string(stream.width) + "x" + std::to_string(stream.height)}});
            multiviewStreams.push_back(std::move(made));
        }
        // Each channel renders and writes on its own thread. One thread rendering every
        // channel in turn made four channels late while the GPU was far from busy.
        std::vector<std::thread> playout;
        for (int channel = 1; channel <= engine.config().channels; ++channel)
        {
            playout.emplace_back([&engine, &bridge, channel] {
                pthread_setname_np(pthread_self(), ("rp-out-" + std::to_string(channel)).c_str());
                // The playout's GPU stream is above the flows computed ahead, the recording and the previews.
                replay::gpuPrepareThread(replay::GpuPriority::Playout);
                // One grain per house period on the TAI grid, rendered for the grain's own time.
                // Rendering for the wake-up time put live playout between two source frames
                // (interpolated, or flipping between them) and could write a grain index twice.
                auto const num = engine.config().format.rateNum;
                auto const den = engine.config().format.rateDen;
                replay::Labels const labels{{"channel", std::to_string(channel)}};
                replay::Labels const renderLabels{{"channel", std::to_string(channel)}, {"stage", "render"}};
                replay::Labels const publishLabels{{"channel", std::to_string(channel)}, {"stage", "publish"}};
                engine.metrics().inc("output_resyncs_total", labels, 0);
                replay::PlayoutGrid grid;
                grid.slack = static_cast<std::uint64_t>(engine.config().outputSlackGrains);
                while (!gStop.load())
                {
                    // Start, or more than two grains late: continue at the current grain (a resync).
                    bool resynced = false;
                    auto const index = grid.take(replay::timestampToIndex(num, den, replay::taiNowNs()), resynced);
                    if (resynced)
                    {
                        engine.metrics().inc("output_resyncs_total", labels);
                    }
                    if (auto const count = grid.toLog(replay::taiNowNs()); count != 0)
                    {
                        replay::logWarn("output_resync", {{"channel", std::to_string(channel)}, {"resyncs", std::to_string(count)},
                                                             {"jumped_grains", std::to_string(grid.lastJump)}});
                    }
                    auto const tai = replay::indexToTimestamp(num, den, index);
                    // How long a grain takes to render and to write (1.8.3): over a period on average, the output falls
                    // behind and resyncs.
                    auto const began = std::chrono::steady_clock::now();
                    // The audio goes out as soon as render has it, before the picture (1.8.7).
                    auto rendered = engine.render(channel, tai, [&bridge, channel, tai](std::vector<float> const& audio) {
                        bridge.publishAudio(channel, audio, tai);
                    });
                    auto const renderedAt = std::chrono::steady_clock::now();
                    bridge.publish(channel, rendered, tai);
                    engine.metrics().observe("playout_seconds", renderLabels, std::chrono::duration<double>(renderedAt - began).count());
                    engine.metrics().observe("playout_seconds", publishLabels, std::chrono::duration<double>(std::chrono::steady_clock::now() - renderedAt).count());
                    auto const wait = static_cast<std::int64_t>(replay::indexToTimestamp(num, den, grid.next)) - static_cast<std::int64_t>(replay::taiNowNs());
                    if (wait > 0)
                    {
                        std::this_thread::sleep_for(std::chrono::nanoseconds(wait));
                    }
                }
            });
        }
        // The composers' threads start after the channels'. Two per operator: its composer composes on the tile grid
        // at a lower CPU priority (MultiviewComposer::run); its output thread writes the latest finished picture on
        // every house grain and never waits for a compose (a slow compose only repeats a picture).
        for (auto& owned : composers)
        {
            playout.emplace_back([composer = owned.get()] { composer->run(gStop); });
            playout.emplace_back([&engine, &bridge, composer = owned.get()] {
                auto const op = composer->op();
                pthread_setname_np(pthread_self(), ("rp-mv-" + std::to_string(op)).c_str());
                auto const num = engine.config().format.rateNum;
                auto const den = engine.config().format.rateDen;
                replay::Labels const labels{{"operator", std::to_string(op)}};
                replay::PlayoutGrid grid;
                while (!gStop.load())
                {
                    bool resynced = false;
                    auto const index = grid.take(replay::timestampToIndex(num, den, replay::taiNowNs()), resynced);
                    if (resynced)
                    {
                        engine.metrics().inc("multiview_late_total", labels);
                    }
                    if (auto const count = grid.toLog(replay::taiNowNs()); count != 0)
                    {
                        replay::logWarn("multiview_resync", {{"operator", std::to_string(op)}, {"resyncs", std::to_string(count)},
                                                                {"jumped_grains", std::to_string(grid.lastJump)}});
                    }
                    auto const tai = replay::indexToTimestamp(num, den, index);
                    bridge.publishMultiview(op, *composer->latest(), tai);
                    auto const wait = static_cast<std::int64_t>(replay::indexToTimestamp(num, den, grid.next)) - static_cast<std::int64_t>(replay::taiNowNs());
                    if (wait > 0)
                    {
                        std::this_thread::sleep_for(std::chrono::nanoseconds(wait));
                    }
                    else
                    {
                        // Written after the next grain began: late (a resync follows when it falls two grains behind).
                        engine.metrics().inc("multiview_late_total", labels);
                    }
                }
            });
        }
        if (!composers.empty())
        {
            replay::logInfo("multiview", {{"operators", std::to_string(composers.size())}, {"overlay", replay::overlayUsesBlend2d() ? "blend2d" : "bitmap"}});
        }
        // REPLAY_SYNTHETIC_FILE: real pictures for measurements without MXL. One thread per camera,
        // like the MXL readers, each hands the engine one picture (and a grain of silence) per grain,
        // on the TAI grid, each camera from another place in the file.
        std::vector<std::thread> feeders;
        std::vector<std::uint8_t> syntheticPictures;
        if (engine.config().synthetic && !engine.config().syntheticFile.empty())
        {
            auto const& cfg = engine.config();
            auto const frameBytes = replay::v210Size(cfg.format.width, cfg.format.height);
            std::ifstream in(cfg.syntheticFile, std::ios::binary);
            syntheticPictures.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            auto const count = frameBytes == 0 ? 0 : syntheticPictures.size() / frameBytes;
            if (count == 0)
            {
                throw replay::StartupError(78, "REPLAY_SYNTHETIC_FILE holds no " + cfg.format.token() + " v210 picture: " + cfg.syntheticFile);
            }
            replay::logInfo("synthetic_file", {{"file", cfg.syntheticFile}, {"pictures", std::to_string(count)}});
            for (auto const& camera : cfg.cameras)
            {
                feeders.emplace_back([&engine, &syntheticPictures, frameBytes, count, index = camera.index] {
                    pthread_setname_np(pthread_self(), ("rp-cam-" + std::to_string(index)).c_str());
                    auto const& c = engine.config();
                    auto const num = c.format.rateNum;
                    auto const den = c.format.rateDen;
                    auto const offset = static_cast<std::uint64_t>(index - 1) * count / static_cast<std::uint64_t>(std::max<std::size_t>(1, c.cameras.size()));
                    auto grain = replay::timestampToIndex(num, den, replay::taiNowNs()) + 1;
                    while (!gStop.load())
                    {
                        auto const tai = replay::indexToTimestamp(num, den, grain);
                        auto const wait = static_cast<std::int64_t>(tai) - static_cast<std::int64_t>(replay::taiNowNs());
                        if (wait > 0)
                        {
                            std::this_thread::sleep_for(std::chrono::nanoseconds(wait));
                        }
                        auto const samples = replay::audioSamplesForFrame(grain, num, den);
                        engine.ingestAudio(index, tai, std::vector<float>(static_cast<std::size_t>(samples) * 2u, 0.0f), 2);
                        auto const* picture = syntheticPictures.data() + ((grain + offset) % count) * frameBytes;
                        engine.ingestV210(index, 1, tai, picture, frameBytes);
                        // A late grain is skipped, like a reader that fell behind its flow.
                        grain = std::max(grain + 1, replay::timestampToIndex(num, den, replay::taiNowNs()));
                    }
                });
            }
        }
        auto next = std::chrono::steady_clock::now();
        // The status goes to the UIs ten times a second; every frame was 50 messages a second
        // per browser for a UI that draws at 10 Hz.
        std::uint64_t synthetic = 0;
        std::uint64_t lastSyntheticGrain = 0;
        while (!gStop.load())
        {
            auto const tai = replay::taiNowNs();
            // Stamped on the grain grid, as MXL grains are: the synced pick (docs/plans/multiview.md §2) looks
            // within half a period of a grid position. Consecutive grains, so a late loop catches up instead of
            // leaving holes; more than a few grains behind, it jumps to now.
            auto const nowGrain = replay::timestampToIndex(engine.config().format.rateNum, engine.config().format.rateDen, tai);
            if (engine.config().synthetic && engine.config().syntheticFile.empty() && nowGrain > lastSyntheticGrain)
            {
                lastSyntheticGrain = lastSyntheticGrain == 0 || nowGrain - lastSyntheticGrain > 5 ? nowGrain : lastSyntheticGrain + 1;
                auto const grainTai = replay::indexToTimestamp(engine.config().format.rateNum, engine.config().format.rateDen, lastSyntheticGrain);
                for (auto const& camera : engine.config().cameras)
                {
                    replay::Frame10 frame;
                    frame.allocate(engine.config().format.width, engine.config().format.height);
                    frame.fill(static_cast<std::uint16_t>(64 + (synthetic + static_cast<std::uint64_t>(camera.index) * 40) % 800), 512, 512);
                    engine.ingestVideo(camera.index, 1, grainTai, std::move(frame));
                }
                ++synthetic;
            }
            next += period;
            std::this_thread::sleep_until(next);
        }
        for (auto& thread : playout)
        {
            thread.join();
        }
        for (auto& thread : feeders)
        {
            thread.join();
        }
        tsl.stop();
        for (auto& output : mosaicOutputs)
        {
            output->stop();
        }
        bridge.stop();
        bool const nmosStopped = node.stop();
        if (engine.config().cleanupOnExit)
        {
            std::string error;
            if (!replay::removeOwnDomain(engine.config().outputDomainDir, engine.config().outputDomainId, error))
            {
                replay::logError("mxl_cleanup_refused", {{"dir", engine.config().outputDomainDir}, {"error", error}});
            }
        }
        engine.stopUploads();
        engine.stopRenders();
        engine.stopExports();
        server.stop();
        engine.stopSync();
        if (publisher)
        {
            publisher->stop();
        }
        for (auto& stream : multiviewStreams)
        {
            stream.publisher->stop();
        }
        for (auto& stream : operatorMosaics)
        {
            if (stream.publisher)
            {
                stream.publisher->stop();
            }
        }
        mosaicOutputs.clear();
        operatorMosaics.clear();
        mediamtx.stop();
        if (gSignal.load() == SIGTERM)
        {
            if (!nmosStopped)
            {
                std::_Exit(143);
            }
            return 143;
        }
        return 0;
    }
    catch (replay::ConfigError const& ex)
    {
        replay::logError("config", {{"error", ex.what()}});
        return 78;
    }
    catch (replay::StartupError const& ex)
    {
        replay::logError("startup", {{"error", ex.what()}});
        return ex.code();
    }
    catch (std::exception const& ex)
    {
        replay::logError("fatal", {{"error", ex.what()}});
        return 75;
    }
}
