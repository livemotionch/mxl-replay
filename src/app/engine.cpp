#include "app/engine.hpp"
#include "app/remoteexport.hpp"
#include "app/remoterender.hpp"

#include "version.hpp"

#include "flow/cuda_flow.hpp"
#include "media/anc.hpp"
#include "media/audio.hpp"
#include "media/convert.hpp"
#include "media/jpeg.hpp"
#include "media/picture.hpp"
#include "media/scale.hpp"
#include "media/timebase.hpp"
#include "media/v210.hpp"
#include "mxl/gpu_flows.hpp"
#include "ops/exporter.hpp"
#include "playout/multiview.hpp"
#include "record/hfr.hpp"
#include "util/json.hpp"
#include "util/logging.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <utility>

namespace replay
{
namespace
{
std::vector<std::string> rifeHelperArgs(Config const& config);
} // namespace

namespace
{
// A flow cached ahead is the module's: switching a channel's module does not reuse the other's flows.
std::string moduleFlowKey(FlowModuleKind module, int camera, std::uint64_t taiA, std::uint64_t taiB)
{
    auto key = flowKey(camera, taiA, taiB);
    if (module == FlowModuleKind::Nvof)
    {
        key += ":nvof";
    }
    return key;
}

PictureSettings picturesOf(Config const& config)
{
    return PictureSettings{config.codec, config.jpegQuality, config.vmx};
}

// nvJPEG decodes, interpolates and encodes JPEG pictures only: with VMX the pictures are coded on
// the CPU, and `interpolate` blends (interpolation runs only on the GPU, IMPLEMENTATION_PLAN.md deviation 96).
bool gpuPictures(Config const& config)
{
    return config.codec == PictureCodec::Jpeg && cudaFlowAvailable();
}
} // namespace

namespace
{
// A UI preview `previewWidth` pixels wide, point-sampled from a v210 grain (no full-size 16-bit frame).
Frame10 sampleV210(std::uint8_t const* v210, int width, int height, int previewWidth)
{
    Frame10 small;
    int const outWidth = std::max(2, std::min(previewWidth, width) & ~1);
    small.allocate(outWidth, std::max(1, height * outWidth / width));
    auto const rowBytes = v210RowBytes(width);
    for (int oy = 0; oy < small.height; ++oy)
    {
        auto const* line = v210 + static_cast<std::size_t>(oy * height / small.height) * rowBytes;
        for (int ox = 0; ox < small.width; ++ox)
        {
            int const x = (ox * width / small.width) & ~1; // even: the pixel that carries the chroma
            std::uint32_t w[4];
            std::memcpy(w, line + static_cast<std::size_t>(x / 6) * 16u, sizeof(w));
            auto const s = [&](int word, int shift) { return static_cast<std::uint16_t>((w[word] >> shift) & 0x3ffu); };
            // Pixels 0, 2, 4 of a group: Y and the Cb/Cr pair they carry.
            static constexpr int kY[3][2] = {{0, 10}, {1, 20}, {3, 0}};
            static constexpr int kCb[3][2] = {{0, 0}, {1, 10}, {2, 20}};
            static constexpr int kCr[3][2] = {{0, 20}, {2, 0}, {3, 10}};
            int const k = (x % 6) / 2;
            small.y[static_cast<std::size_t>(oy * small.width + ox)] = s(kY[k][0], kY[k][1]);
            if ((ox & 1) == 0)
            {
                small.cb[static_cast<std::size_t>(oy * (small.width / 2) + ox / 2)] = s(kCb[k][0], kCb[k][1]);
                small.cr[static_cast<std::size_t>(oy * (small.width / 2) + ox / 2)] = s(kCr[k][0], kCr[k][1]);
            }
        }
    }
    return small;
}

constexpr int kPreviewQuality = 80;

// How many grains ahead a channel's flows are computed (SPECIFICATION.md §5.3).
constexpr int kFlowAheadGrains = 8;

// Decoded ahead (SPECIFICATION.md §5.1): the stored pictures of the next 2 grains, and how long the playout
// waits for one the worker is still decoding before it decodes the picture itself.
constexpr int kDecodeAheadGrains = 2;
// Around a transition (1.8.6): the first frames of the clip after OUT, and in a mix the incoming entry's frames that
// far ahead. A mix needs two new pictures a grain; frames decoded in the grains before it, when the worker has time
// for more than one, keep it ahead.
constexpr int kDecodeAheadNext = 6;
constexpr std::chrono::milliseconds kDecodeAheadWait{5};

// The synced pick of a live channel (docs/plans/multiview.md §2): a camera's newest frame up to this many house
// grains before the position stands in for the one the recorder has not stored yet.
constexpr std::int64_t kMultiviewLiveSlackFrames = 4;

std::string jsonString(std::string const& text)
{
    return "\"" + jsonEscape(text) + "\"";
}

// Empty id when there is no playlist `id`.
Catalog::Playlist findPlaylist(Catalog const& catalog, std::string const& id)
{
    for (auto& playlist : catalog.playlists())
    {
        if (playlist.id == id)
        {
            return playlist;
        }
    }
    return {};
}

// The clip an entry plays through: none when it is skipped or its clip was deleted.
ClipRef entryClip(Catalog const& catalog, PlaylistEntry const& entry)
{
    return entry.skip ? ClipRef{} : catalog.clip(entry.clipId);
}

// The first entry of the playlist that plays (not skipped, its clip still exists); -1 when there is none.
int firstPlayable(Catalog const& catalog, Catalog::Playlist const& playlist, ClipRef& clip)
{
    for (std::size_t i = 0; i < playlist.entries.size(); ++i)
    {
        clip = entryClip(catalog, playlist.entries[i]);
        if (!clip.id.empty())
        {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// Seconds from a camera's newest recorded frame to `nowNs`, counted from the start at most (a
// camera that has recorded nothing since the start, or nothing at all).
double lastFrameAge(std::uint64_t newestNs, std::uint64_t startedNs, std::uint64_t nowNs)
{
    auto const last = std::max(newestNs, startedNs);
    return nowNs > last ? static_cast<double>(nowNs - last) / 1e9 : 0.0;
}
} // namespace

// A grain's lookups of the pictures its channel's worker decoded ahead (frame 0: A, 1: B): the slot of a hit
// whose stored frame is the one the grain shows, else -1 (decode it here). For gpuRenderFromJpeg and v210At.
class AheadTaker final : public GpuAhead
{
public:
    explicit AheadTaker(DecodeAhead& ahead) : ahead_(ahead)
    {
    }
    std::array<AheadFrame, 2> frames{};
    std::array<std::uint64_t, 2> stored{};
    std::array<DecodeAhead::Take, 2> taken{};
    std::array<bool, 2> asked{};
    // The v210 slots (no GPU).
    std::array<std::vector<std::uint8_t>, DecodeAhead::kSlots> const* v210 = nullptr;

    int take(int frame) override
    {
        auto& result = taken[static_cast<std::size_t>(frame)];
        result = ahead_.take(frames[static_cast<std::size_t>(frame)], kDecodeAheadWait);
        asked[static_cast<std::size_t>(frame)] = true;
        if (result.result == DecodeAhead::Result::Hit && result.storedNs != stored[static_cast<std::size_t>(frame)])
        {
            // Another stored frame than the grain's (the ring changed in between): decoded here.
            ahead_.give(result.slot);
            result.result = DecodeAhead::Result::Miss;
            result.slot = -1;
        }
        return result.slot;
    }
    void give(int index) override
    {
        ahead_.give(index);
    }

private:
    DecodeAhead& ahead_;
};

Engine::CameraRuntime::CameraRuntime(FrameRing buffer)
    : ring(std::move(buffer))
{
}

Engine::Engine(Config config, std::map<std::string, std::string> settings, std::map<std::string, std::string> state)
    : config_(std::move(config))
    , settings_(std::move(state))
    , effective_(std::move(settings))
    , ids_(makeNmosIds(config_.nmosSeed))
    , operators_(config_.operators)
    , startedNs_(taiNowNs())
{
    {
        std::random_device random;
        auto const nonce = (static_cast<std::uint64_t>(random()) << 32) ^ static_cast<std::uint64_t>(random()) ^ static_cast<std::uint64_t>(startedNs_);
        char text[17];
        std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(nonce));
        bootNonce_ = text;
    }
    rifeWorker_ = std::make_unique<RifeWorker>(rifeHelperArgs(config_), &lowerChildPriority);
    std::error_code ec;
    std::filesystem::create_directories(config_.stateDir, ec);
    if (ec)
    {
        throw StartupError(75, "cannot create state directory " + config_.stateDir + ": " + ec.message());
    }
    for (auto const& root : storageRoots())
    {
        std::filesystem::create_directories(root, ec);
        if (ec)
        {
            throw StartupError(75, "cannot create storage directory " + root + ": " + ec.message());
        }
    }
    auto const catalogPath = config_.stateDir + "/index.sqlite";
    auto const legacyCatalog = config_.storageDir + "/index.sqlite";
    if (!std::filesystem::exists(catalogPath, ec) && std::filesystem::exists(legacyCatalog, ec))
    {
        std::filesystem::copy_file(legacyCatalog, catalogPath, ec);
        if (!ec)
        {
            logInfo("catalog_migrated", {{"from", legacyCatalog}, {"to", catalogPath}});
        }
    }
    catalog_.open(catalogPath);
    continueSerial();
    migrateTags();
    removeStaleCameras();
    // Free space and speed per volume: stripes on one filesystem count once.
    std::uint64_t freeBytes = 0;
    std::set<dev_t> volumes;
    std::vector<std::string> volumeRoots;
    for (auto const& root : storageRoots())
    {
        struct statvfs st{};
        struct stat rootStat{};
        if (statvfs(root.c_str(), &st) != 0 || ::stat(root.c_str(), &rootStat) != 0)
        {
            throw StartupError(75, "cannot stat storage directory " + root);
        }
        if (volumes.insert(rootStat.st_dev).second)
        {
            freeBytes += static_cast<std::uint64_t>(st.f_bavail) * static_cast<std::uint64_t>(st.f_frsize);
            volumeRoots.push_back(root);
        }
        else
        {
            logWarn("storage_stripe_same_volume", {{"directory", root}});
        }
        for (auto const& camera : config_.cameras)
        {
            freeBytes += segmentBytes(root + "/cam" + std::to_string(camera.index));
        }
    }
    // What the buffer takes with detailed pictures (the estimate) and the floor below which it is
    // refused (the estimate before lm.36). In between it starts and warns: the pictures decide, and a
    // full volume shortens the buffer instead of stopping the recording (REPLAY_STORAGE_MIN_FREE_MB).
    double required = 0;
    double floor = 0;
    double hours = 0;
    cameraBudgetBytes_ = 0;
    for (auto const& camera : config_.cameras)
    {
        int const fpsNum = camera.nativeFps > 0 ? camera.nativeFps : config_.format.rateNum;
        int const fpsDen = camera.nativeFps > 0 ? 1 : config_.format.rateDen;
        double const audio = 48000.0 * 2.0 * 4.0 * 3600.0 * camera.bufferHours;
        required += pictureBytesPerHourEstimate(config_.format.width, config_.format.height, fpsNum, fpsDen, picturesOf(config_)) * camera.bufferHours + audio;
        floor += pictureBytesPerHourFloor(config_.format.width, config_.format.height, fpsNum, fpsDen, picturesOf(config_)) * camera.bufferHours + audio;
        hours = std::max(hours, camera.bufferHours);
    }
    auto const where = config_.storageDir + (config_.storageStripes.empty() ? "" : " and its stripes");
    if (static_cast<double>(freeBytes) < floor)
    {
        throw StartupError(78, "buffer does not fit on " + where + ": need " + std::to_string(static_cast<std::uint64_t>(floor)) + " bytes at the least (" +
                                    std::to_string(static_cast<std::uint64_t>(required)) + " with detailed pictures), have " + std::to_string(freeBytes));
    }
    if (static_cast<double>(freeBytes) < required)
    {
        char fits[32];
        std::snprintf(fits, sizeof fits, "%.2f", hours * static_cast<double>(freeBytes) / required);
        logWarn("storage_estimate_short", {{"directory", where}, {"need_bytes", std::to_string(static_cast<std::uint64_t>(required))},
                                              {"have_bytes", std::to_string(freeBytes)}, {"buffer_hours", std::to_string(hours)}, {"fits_hours", fits},
                                              {"reason", "with detailed pictures the storage fills before the buffer is full; the cameras then shorten the buffer"}});
    }
    // What the buffers take at most: the estimate, or what the storage has.
    cameraBudgetBytes_ = static_cast<std::uint64_t>(std::min(required, static_cast<double>(freeBytes)));
    storageBps_ = 0;
    for (auto const& root : volumeRoots)
    {
        storageBps_ += measureWriteThroughput(root, 1 << 20);
    }
    double const mbps = storageBps_ * 8.0 / 1e6;
    if (mbps < config_.storageMinMbps)
    {
        logWarn("storage_slow", {{"mbps", std::to_string(mbps)}, {"min", std::to_string(config_.storageMinMbps)}});
    }
    libraryDir_ = config_.storageDir + "/library";
    std::filesystem::create_directories(libraryDir_, ec);
    // Upload bodies a crash (or an OOM kill) left behind.
    std::filesystem::remove_all(uploadDirectory(), ec);
    std::filesystem::create_directories(uploadDirectory(), ec);
    loadRoutes();
    if (!config_.workers.empty() || !config_.workersFile.empty() || !config_.workerTokensFile.empty() || !config_.workerTokenFile.empty())
    {
        // Render and export workers (REPLAY_WORKERS, REPLAY_WORKERS_FILE): their health from here on. Without any,
        // nothing of this runs.
        WorkerPool::Options workers;
        workers.workers = config_.workers;
        workers.file = config_.workersFile;
        workers.token = config_.workerToken;
        workers.tokens = config_.workerTokens;
        workers.tokensFile = config_.workerTokensFile;
        workers.tokenFile = config_.workerTokenFile;
        workers.maxUploadBytesPerSecond = config_.workerMaxMbps * 1e6 / 8;
        workers_ = std::make_unique<WorkerPool>(std::move(workers), metrics_);
        workers_->start();
        std::string names;
        for (auto const& endpoint : config_.workers)
        {
            names += (names.empty() ? "" : ",") + endpoint.name + "=" + endpoint.url;
        }
        logInfo("workers", {{"workers", names}, {"file", config_.workersFile}, {"local_jobs", localJobsName(config_.localJobs)}, {"max_mbps", std::to_string(config_.workerMaxMbps)}});
    }
    gpu_ = gpuPictures(config_);
    auto const period = framePeriodNs(config_.format.rateNum, config_.format.rateDen);
    if (config_.odirect)
    {
        logWarn("odirect_ignored", {{"reason", "the buffer writes buffered and drops finished segments from the page cache"}});
    }
    Frame10 black;
    black.allocate(config_.format.width, config_.format.height);
    black.fill(64, 512, 512);
    {
        auto blackV210 = std::make_shared<std::vector<std::uint8_t>>(v210Size(black.width, black.height));
        packV210(black, blackV210->data(), 0);
        blackV210_ = std::move(blackV210);
    }
    for (auto const& channel : config_.channelList)
    {
        ChannelRuntime runtime;
        runtime.scheduler.framePeriodNs = period;
        runtime.scheduler.camera = 1;
        runtime.scheduler.rampFrames = config_.rampFrames;
        runtime.last = black;
        runtime.lastV210 = blackV210_;
        // Its flows are computed ahead on a worker whose GPU stream is below the playout's and the recording's.
        int const index = static_cast<int>(channels_.size()) + 1;
        runtime.ahead = std::make_unique<FlowAhead>([this, index](FlowAhead::Pair const& pair) { return computeFlow(pair, index); },
            [] { gpuPrepareThread(GpuPriority::Flow); });
        // Its next pictures are decoded ahead on a worker whose GPU stream has the playout's priority (set up at
        // its first decode: a channel that never plays a stored picture has no GPU state for it).
        runtime.pictures = std::make_shared<AheadPictures>();
        if (gpuPictures(config_))
        {
            runtime.pictures->gpu = gpuPicturesCreate(DecodeAhead::kSlots);
        }
        runtime.decodeAhead = std::make_unique<DecodeAhead>(
            [this, pictures = runtime.pictures](AheadFrame const& frame, int slot, std::uint64_t& storedNs) {
                return decodeAheadFrame(*pictures, frame, slot, storedNs);
            });
        for (char const* result : {"hit", "late", "miss"})
        {
            metrics_.inc("decode_ahead_frames_total", {{"channel", std::to_string(index)}, {"result", result}}, 0);
        }
        metrics_.inc("interpolation_fallbacks_total", {{"channel", std::to_string(index)}}, 0);
        metrics_.inc("live_raw_pictures_total", {{"channel", std::to_string(index)}}, 0);
        metrics_.inc("tally_plays_total", {{"channel", std::to_string(index)}, {"path", "is07"}}, 0);
        metrics_.inc("transitions_total", {{"channel", std::to_string(index)}, {"kind", "cut"}}, 0);
        metrics_.inc("transitions_total", {{"channel", std::to_string(index)}, {"kind", "mix"}}, 0);
        metrics_.inc("read_ahead_bytes_total", {{"channel", std::to_string(index)}}, 0);
        metrics_.inc("playout_disk_holds_total", {{"channel", std::to_string(index)}}, 0);
        metrics_.inc("playout_disk_hold_grains_total", {{"channel", std::to_string(index)}}, 0);
        metrics_.inc("playout_aux_holds_total", {{"channel", std::to_string(index)}}, 0);
        metrics_.inc("playout_aux_hold_grains_total", {{"channel", std::to_string(index)}}, 0);
        (void)channel;
        channels_.push_back(std::move(runtime));
    }
    metrics_.inc("jobs_held_seconds_total", {{"kind", "render"}}, 0);
    metrics_.inc("jobs_held_seconds_total", {{"kind", "export"}}, 0);
    // IS-07 tally: creation_timestamp to receipt (the stack's docs/tally-is07.md §4.3).
    metrics_.setBounds("tally_latency_seconds", {0.001, 0.002, 0.005, 0.01, 0.02, 0.04, 0.08, 0.16, 0.5, 1});
    if (effective_.empty())
    {
        std::istringstream lines(exportKeyValue(config_));
        std::string line;
        while (std::getline(lines, line))
        {
            auto const eq = line.find('=');
            if (eq != std::string::npos)
            {
                effective_[line.substr(0, eq)] = line.substr(eq + 1);
            }
        }
    }
    // The rings are set once by openBuffer, before any channel plays: the loader reads them without the engine lock.
    readAhead_ = std::make_unique<ReadAhead>([this](ReadAhead::Request const& request) {
        std::uint64_t bytes = 0;
        if (!request.file.empty())
        {
            // An audio item (the aux track, 1.8.7-lm.30): opened here, not on the output thread, and its bytes read
            // into the page cache.
            auto const file = openAuxFile(request.file);
            if (file->fd >= 0 && request.toNs > request.fromNs)
            {
                auto const length = request.toNs - request.fromNs;
                ::posix_fadvise(file->fd, static_cast<off_t>(request.fromNs), static_cast<off_t>(length), POSIX_FADV_WILLNEED);
                std::vector<char> buffer(static_cast<std::size_t>(std::min<std::uint64_t>(length, 1u << 20)));
                for (std::uint64_t at = request.fromNs; at < request.toNs;)
                {
                    auto const want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), request.toNs - at));
                    auto const got = ::pread(file->fd, buffer.data(), want, static_cast<off_t>(at));
                    if (got < 0 && errno == EINTR)
                    {
                        continue;
                    }
                    if (got <= 0)
                    {
                        break;
                    }
                    at += static_cast<std::uint64_t>(got);
                    bytes += static_cast<std::uint64_t>(got);
                }
            }
        }
        else if (auto const* ring = ringOf(request.camera); ring != nullptr)
        {
            bytes = request.audioOnly ? ring->prefetchAudio(request.fromNs, request.toNs) : ring->prefetch(request.fromNs, request.toNs);
        }
        metrics_.inc("read_ahead_bytes_total", {{"channel", std::to_string(request.channel)}}, static_cast<double>(bytes));
        std::lock_guard lock{readAheadMutex_};
        if (readAheadObserver_)
        {
            readAheadObserver_(request, bytes);
        }
    });
    // Instance sync (SPECIFICATION.md §14): the store at rev 1 until the buffer is indexed (openBuffer loads it).
    initSync();
    logInfo("replay_ready", {{"storage", config_.storageDir}, {"stripes", std::to_string(config_.storageStripes.size())}, {"state", config_.stateDir}, {"inputs", std::to_string(config_.inputs)},
        {"channels", std::to_string(config_.channels)}});
}

Engine::~Engine()
{
    // First: the hub's thread captures from the engine.
    stopSync();
    stopRenders();
    stopExports();
    if (workers_)
    {
        workers_->stop();
    }
}

void Engine::setReadAheadObserver(std::function<void(ReadAhead::Request const&, std::uint64_t)> observer)
{
    std::lock_guard lock{readAheadMutex_};
    readAheadObserver_ = std::move(observer);
}

void Engine::openBuffer()
{
    auto const started = std::chrono::steady_clock::now();
    // Indexing reads the retained segments' index files (or their record headers): no engine
    // lock here, and the cameras in parallel.
    std::vector<std::future<FrameRing>> rings;
    rings.reserve(config_.cameras.size());
    for (auto const& camera : config_.cameras)
    {
        auto const retention = static_cast<std::uint64_t>(camera.bufferHours * 3600.0 * 1e9);
        rings.push_back(std::async(std::launch::async, [dirs = cameraDirs(camera.index), retention, segmentSeconds = config_.segmentSeconds,
                                                           queue = static_cast<std::uint64_t>(config_.writeQueueMb) << 20,
                                                           minFree = static_cast<std::uint64_t>(config_.storageMinFreeMb) << 20]() mutable {
            auto const first = dirs.front();
            FrameRing ring(first, retention, segmentSeconds, queue, std::vector<std::string>(dirs.begin() + 1, dirs.end()));
            // A full volume costs the oldest unprotected frames, not the recording (1.8.7-lm.33).
            ring.setFreeSpaceFloor(minFree);
            return ring;
        }));
    }
    std::vector<CameraRuntime> cameras;
    cameras.reserve(config_.cameras.size());
    for (std::size_t i = 0; i < rings.size(); ++i)
    {
        cameras.emplace_back(rings[i].get());
        cameras.back().phases.resize(static_cast<std::size_t>(config_.cameras[i].phases));
    }
    // A retention of 1 ns keeps only the segments a clip touches (and the open one).
    auto library = std::make_unique<FrameRing>(libraryDir_ + "/frames", 1, config_.segmentSeconds);
    std::lock_guard lock{mutex_};
    cameras_ = std::move(cameras);
    library_ = std::move(library);
    // Renders cut off by the last stop leave nothing behind (docs/plans/remote-workers.md §5.3).
    removeUnfinishedRenders();
    // Nor do remote exports' downloads (exports are kept in memory: none of them continues after a restart).
    {
        std::error_code ec;
        for (auto const& entry : std::filesystem::directory_iterator(exportDir(), ec))
        {
            if (entry.path().extension() == ".part")
            {
                std::error_code removeError;
                std::filesystem::remove(entry.path(), removeError);
                logInfo("export_part_removed", {{"file", entry.path().filename().string()}});
            }
        }
    }
    // Clips keep their frames: protect them again before old segments expire. A clip
    // consolidated out of a camera buffer released its range.
    for (auto const& clip : catalog_.clips())
    {
        auto* ring = holdsRange(clip) ? ringOf(clip.camera) : nullptr;
        if (ring != nullptr)
        {
            ring->protect(clip.inNs, clip.outNs);
        }
    }
    for (auto& camera : cameras_)
    {
        camera.ring.enforceRetention();
    }
    library_->enforceRetention();
    // A channel with an idle playlist starts with it (SPECIFICATION.md §7).
    for (int channel = 1; channel <= static_cast<int>(channels_.size()); ++channel)
    {
        startIdle(channel);
    }
    bufferReady_ = true;
    // The state as loaded is rev 1 of a new epoch.
    resetSync();
    auto const seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    logInfo("buffer_ready", {{"cameras", std::to_string(cameras_.size())}, {"seconds", std::to_string(seconds)}});
}

FrameRing const* Engine::ringOf(int camera) const
{
    if (camera == kLibraryCamera)
    {
        return library_.get();
    }
    if (camera < 1 || camera > static_cast<int>(cameras_.size()))
    {
        return nullptr;
    }
    return &cameras_[static_cast<std::size_t>(camera - 1)].ring;
}

FrameRing* Engine::ringOf(int camera)
{
    return const_cast<FrameRing*>(std::as_const(*this).ringOf(camera));
}

void Engine::continueSerial()
{
    // Ids end in "-<serial>" (clip-, upload-, group-, playlist-, audio-). Continue after the catalog's:
    // starting at 1 again after a restart replaced the clips that already had those ids.
    auto const serialOf = [](std::string const& id) -> std::uint64_t {
        auto const dash = id.rfind('-');
        if (dash == std::string::npos || dash + 1 >= id.size() || id.find_first_not_of("0123456789", dash + 1) != std::string::npos)
        {
            return 0;
        }
        return std::strtoull(id.c_str() + dash + 1, nullptr, 10);
    };
    for (auto const& clip : catalog_.clips())
    {
        clipSerial_ = std::max({clipSerial_, serialOf(clip.id) + 1, serialOf(clip.groupId) + 1});
    }
    for (auto const& playlist : catalog_.playlists())
    {
        clipSerial_ = std::max(clipSerial_, serialOf(playlist.id) + 1);
    }
    // Audio items too: a new upload must not take an existing item's id (and replace its file).
    for (auto const& item : catalog_.audioItems())
    {
        clipSerial_ = std::max(clipSerial_, serialOf(item.id) + 1);
        // Opened now: the aux track reads it on the output thread, which must not wait for an open (1.8.7-lm.30).
        (void)openAuxFile(audioItemPath(item.id));
    }
}

void Engine::removeStaleCameras()
{
    std::set<int> configured;
    for (auto const& camera : config_.cameras)
    {
        configured.insert(camera.index);
    }
    std::set<int> clipped;
    for (auto const& clip : catalog_.clips())
    {
        clipped.insert(clip.camera);
    }
    std::error_code ec;
    for (auto const& root : storageRoots())
    {
    for (auto const& item : std::filesystem::directory_iterator(root, ec))
    {
        auto const name = item.path().filename().string();
        std::error_code typeError;
        if (!item.is_directory(typeError) || name.size() < 4 || name.rfind("cam", 0) != 0 ||
            name.find_first_not_of("0123456789", 3) != std::string::npos)
        {
            continue;
        }
        int const camera = std::atoi(name.c_str() + 3);
        if (configured.count(camera) != 0)
        {
            continue;
        }
        auto const bytes = segmentBytes(item.path().string());
        if (clipped.count(camera) != 0)
        {
            logWarn("removed_camera_kept", {{"camera", std::to_string(camera)}, {"bytes", std::to_string(bytes)}, {"reason", "clips use it"}});
            continue;
        }
        // Only the buffer's own files go; anything else keeps the directory.
        for (auto const& file : std::filesystem::directory_iterator(item.path(), ec))
        {
            auto const fileName = file.path().filename().string();
            auto const extension = fileName.size() > 4 ? fileName.substr(fileName.size() - 4) : std::string{};
            if ((extension == ".bin" && (fileName.rfind("seg-", 0) == 0 || fileName.rfind("cam", 0) == 0)) ||
                (extension == ".idx" && fileName.rfind("seg-", 0) == 0))
            {
                std::error_code removeError;
                std::filesystem::remove(file.path(), removeError);
            }
        }
        std::error_code dirError;
        std::filesystem::remove(item.path(), dirError);
        logInfo("removed_camera_deleted", {{"camera", std::to_string(camera)}, {"bytes", std::to_string(bytes)}, {"directory", item.path().string()}});
    }
    }
}

std::vector<std::string> Engine::storageRoots() const
{
    std::vector<std::string> roots{config_.storageDir};
    roots.insert(roots.end(), config_.storageStripes.begin(), config_.storageStripes.end());
    return roots;
}

std::vector<std::string> Engine::cameraDirs(int index) const
{
    auto const roots = storageRoots();
    std::vector<std::string> dirs;
    for (std::size_t k = 0; k < roots.size(); ++k)
    {
        dirs.push_back(roots[(static_cast<std::size_t>(std::max(index - 1, 0)) + k) % roots.size()] + "/cam" + std::to_string(index));
    }
    return dirs;
}

std::uint64_t Engine::cameraGrowthOnPrimary() const
{
    // What the camera buffers still grow into: a camera that has recorded a minute or more grows at the rate
    // it wrote (its bytes over the buffer's length, to its buffer hours; none once its buffer is full), the
    // others into their share of the budget (the estimate). The segments rotate over the roots, so
    // REPLAY_STORAGE_DIR takes about its share of the growth.
    auto const roots = storageRoots().size();
    double growth = 0;
    std::uint64_t unmeasuredBytes = 0;
    std::size_t unmeasured = 0;
    for (std::size_t i = 0; i < config_.cameras.size(); ++i)
    {
        auto const& camera = config_.cameras[i];
        std::uint64_t bytes = 0;
        for (auto const& dir : cameraDirs(camera.index))
        {
            bytes += segmentBytes(dir);
        }
        double const covered = i < cameras_.size() ? cameras_[i].ring.bufferSeconds() : 0.0;
        if (covered >= 60.0)
        {
            growth += static_cast<double>(bytes) * std::max(0.0, camera.bufferHours * 3600.0 / covered - 1.0);
        }
        else
        {
            unmeasuredBytes += bytes;
            ++unmeasured;
        }
    }
    if (unmeasured > 0 && !config_.cameras.empty())
    {
        auto const share = static_cast<double>(cameraBudgetBytes_) * static_cast<double>(unmeasured) / static_cast<double>(config_.cameras.size());
        growth += std::max(0.0, share - static_cast<double>(unmeasuredBytes));
    }
    return static_cast<std::uint64_t>(growth / static_cast<double>(roots));
}

double Engine::hfrFactor(int camera) const
{
    if (camera < 1 || camera > static_cast<int>(config_.cameras.size()))
    {
        return 1;
    }
    auto const& cfg = config_.cameras[static_cast<std::size_t>(camera - 1)];
    double const house = static_cast<double>(config_.format.rateNum) / static_cast<double>(config_.format.rateDen);
    if (cfg.nativeFps > 0)
    {
        return static_cast<double>(cfg.nativeFps) / house;
    }
    return static_cast<double>(std::max(1, cfg.phases));
}

std::uint64_t Engine::sourcePeriod(int camera) const
{
    double const factor = std::max(1.0, hfrFactor(camera));
    return static_cast<std::uint64_t>(static_cast<double>(framePeriodNs(config_.format.rateNum, config_.format.rateDen)) / factor);
}

void Engine::storeFrame(CameraRuntime& camera, std::uint64_t taiNs, Frame10 const& frame, std::vector<float> const& audio, std::vector<StoredFrame>& pending)
{
    StoredFrame stored;
    stored.taiNs = taiNs;
    if (gpuPictures(config_))
    {
        stored.jpeg = gpuEncodeFrame10(frame, config_.jpegQuality);
    }
    if (stored.jpeg.empty())
    {
        stored.jpeg = encodePicture422(frame, picturesOf(config_));
    }
    stored.audio = audio;
    pending.push_back(std::move(stored));
}

void Engine::pushFrames(CameraRuntime& camera, std::vector<StoredFrame> frames)
{
    // The ring has its own lock: a slow disk stalls this camera only, not the channels.
    std::uint64_t recorded = 0;
    std::uint64_t bytes = 0;
    for (auto& frame : frames)
    {
        auto const size = frame.jpeg.size() + frame.audio.size() * sizeof(float);
        if (camera.ring.push(std::move(frame)))
        {
            ++recorded;
            bytes += size;
        }
    }
    std::lock_guard lock{mutex_};
    camera.recorded += recorded;
    camera.dropped += frames.size() - recorded;
    writtenBytes_ += bytes;
}

void Engine::flushHouse(CameraRuntime& camera, CameraConfig const& cfg, std::vector<StoredFrame>& pending)
{
    if (!camera.houseOpen)
    {
        return;
    }
    std::vector<PhaseGrain> grains;
    for (int phase = 0; phase < cfg.phases; ++phase)
    {
        PhaseGrain grain;
        grain.phase = phase;
        grain.present = camera.phases[static_cast<std::size_t>(phase)].present;
        grain.grainTaiNs = camera.phases[static_cast<std::size_t>(phase)].taiNs;
        grain.payload = phase;
        grains.push_back(grain);
    }
    auto const house = framePeriodNs(config_.format.rateNum, config_.format.rateDen);
    auto const interleaved = interleavePhases(grains, cfg.phases, static_cast<std::uint64_t>(house));
    camera.phaseMissing += static_cast<std::uint64_t>(interleaved.missing);
    for (auto const& item : interleaved.frames)
    {
        int const phase = std::clamp(item.phase, 0, cfg.phases - 1);
        auto const& slot = camera.phases[static_cast<std::size_t>(phase)];
        if (!slot.present && !item.repeated)
        {
            continue;
        }
        Frame10 const& picture = slot.present ? slot.frame : camera.phases[static_cast<std::size_t>(phase)].frame;
        if (picture.empty() && slot.present == false)
        {
            continue;
        }
        std::vector<float> audio;
        if (phase == 0)
        {
            audio = camera.audio;
        }
        storeFrame(camera, item.timeNs, picture.empty() ? slot.frame : picture, audio, pending);
    }
    for (auto& slot : camera.phases)
    {
        slot.present = false;
    }
    camera.audio.clear();
    camera.houseOpen = false;
}

bool Engine::recordsOnGpu() const
{
    return gpuPictures(config_);
}

bool Engine::stageDeviceGrain(std::uint64_t address)
{
    if (!gpuPictures(config_))
    {
        return false;
    }
    return gpuUnpackV210Device(address, config_.format.width, config_.format.height, static_cast<int>(v210RowBytes(config_.format.width)));
}

bool Engine::ingestStaged(int camera, int phase, std::uint64_t taiNs)
{
    auto jpeg = gpuEncodeLast(config_.jpegQuality);
    if (jpeg.empty())
    {
        return false;
    }
    // The camera's preview tile (phase 1) from the picture on the GPU; without a device canvas (the mosaics as MXL
    // senders) sampled on the CPU from it, downloaded (there is no host grain).
    if (mosaic_ != nullptr && phase <= 1 && camera >= 1 && mosaicDue(taiNs) && !mosaic_->drawGpuPicture(config_.channels + camera - 1))
    {
        auto const v210 = gpuDownloadLast();
        if (!v210.empty())
        {
            mosaic_->drawV210(config_.channels + camera - 1, v210.data(), config_.format.width, config_.format.height);
        }
    }
    std::vector<StoredFrame> pending(1);
    pending[0].taiNs = taiNs;
    pending[0].jpeg = std::move(jpeg);
    CameraRuntime* runtime = nullptr;
    {
        std::lock_guard lock{mutex_};
        if (camera < 1 || camera > static_cast<int>(cameras_.size()) || !config_.cameras[static_cast<std::size_t>(camera - 1)].record)
        {
            return true;
        }
        runtime = &cameras_[static_cast<std::size_t>(camera - 1)];
        if (phase <= 1)
        {
            pending[0].audio = std::move(runtime->audio);
            runtime->audio.clear();
        }
    }
    pushFrames(*runtime, std::move(pending));
    return true;
}

void Engine::ingestV210(int camera, int phase, std::uint64_t taiNs, std::uint8_t const* packed, std::size_t bytes, bool lockHost)
{
    if (packed == nullptr || bytes < v210Size(config_.format.width, config_.format.height))
    {
        return;
    }
    auto const rowBytes = static_cast<int>(v210RowBytes(config_.format.width));
    std::vector<std::uint8_t> jpeg;
    if (gpuPictures(config_))
    {
        jpeg = gpuEncodeV210(packed, config_.format.width, config_.format.height, rowBytes, config_.jpegQuality, lockHost);
    }
    // The camera's preview tile (phase 1): from the grain on the GPU, or sampled on the CPU below.
    bool const drawTile = mosaic_ != nullptr && phase <= 1 && camera >= 1 && mosaicDue(taiNs);
    // Without a device canvas (the mosaics as MXL senders) the grain is sampled on the CPU.
    if (drawTile && !jpeg.empty() && !mosaic_->drawGpuPicture(config_.channels + camera - 1))
    {
        mosaic_->drawV210(config_.channels + camera - 1, packed, config_.format.width, config_.format.height);
    }
    if (jpeg.empty())
    {
        // CPU: a camera with one phase encodes here, without the engine lock, like the GPU path
        // (under the lock every camera waited for the others' encodes). HFR phases are
        // interleaved under the lock.
        bool single = false;
        bool wantRaw = false;
        {
            std::lock_guard lock{mutex_};
            single = camera >= 1 && camera <= static_cast<int>(cameras_.size()) && config_.cameras[static_cast<std::size_t>(camera - 1)].phases <= 1;
            // Live on it, or live with it as the channel's audio (atmos) camera.
            for (std::size_t i = 0; i < channels_.size() && single && !wantRaw; ++i)
            {
                auto const& c = channels_[i];
                wantRaw = c.liveMode && (c.scheduler.camera == camera || config_.channelList[i].atmosCamera == camera);
            }
            if (!wantRaw && single && cameras_[static_cast<std::size_t>(camera - 1)].raw[0].v210)
            {
                // No channel live on it any more: the grains go.
                auto& runtime = cameras_[static_cast<std::size_t>(camera - 1)];
                runtime.raw = {};
                runtime.rawNext = 0;
            }
        }
        if (wantRaw)
        {
            // Copied (the grain's memory is the input's) and kept with the camera before the picture is stored, so a
            // live channel finds it once the stored frame is there.
            auto grain = std::make_shared<std::vector<std::uint8_t> const>(packed, packed + v210Size(config_.format.width, config_.format.height));
            std::lock_guard lock{mutex_};
            auto& runtime = cameras_[static_cast<std::size_t>(camera - 1)];
            // The input hands this grain's audio over just before its picture (MxlInputs, one thread per camera): it
            // is the audio the stored frame gets after the encode below.
            runtime.raw[runtime.rawNext] = {taiNs, std::move(grain), runtime.audio};
            runtime.rawNext = (runtime.rawNext + 1) % runtime.raw.size();
            rawArrived_.notify_all();
        }
        if (!single)
        {
            Frame10 frame;
            frame.allocate(config_.format.width, config_.format.height);
            unpackV210(packed, rowBytes, frame);
            ingestVideo(camera, phase, taiNs, std::move(frame));
            return;
        }
        jpeg = encodePictureV210(packed, config_.format.width, config_.format.height, rowBytes, picturesOf(config_));
        if (drawTile)
        {
            mosaic_->drawV210(config_.channels + camera - 1, packed, config_.format.width, config_.format.height);
        }
    }
    std::vector<StoredFrame> pending(1);
    pending[0].taiNs = taiNs;
    pending[0].jpeg = std::move(jpeg);
    CameraRuntime* runtime = nullptr;
    {
        std::lock_guard lock{mutex_};
        if (camera < 1 || camera > static_cast<int>(cameras_.size()) || !config_.cameras[static_cast<std::size_t>(camera - 1)].record)
        {
            return;
        }
        runtime = &cameras_[static_cast<std::size_t>(camera - 1)];
        // The camera's audio arrives with phase 1 (SPECIFICATION.md §4.2).
        if (phase <= 1)
        {
            pending[0].audio = std::move(runtime->audio);
            runtime->audio.clear();
        }
    }
    pushFrames(*runtime, std::move(pending));
}

void Engine::countDropped(int camera, std::uint64_t grains)
{
    std::lock_guard lock{mutex_};
    if (camera >= 1 && camera <= static_cast<int>(cameras_.size()))
    {
        cameras_[static_cast<std::size_t>(camera - 1)].dropped += grains;
    }
}

void Engine::ingestVideo(int camera, int phase, std::uint64_t taiNs, Frame10 frame)
{
    if (mosaic_ != nullptr && phase <= 1 && camera >= 1 && mosaicDue(taiNs))
    {
        mosaic_->drawFrame(config_.channels + camera - 1, frame);
    }
    std::vector<StoredFrame> pending;
    CameraRuntime* target = nullptr;
    {
        std::lock_guard lock{mutex_};
        if (camera < 1 || camera > static_cast<int>(cameras_.size()))
        {
            return;
        }
        auto& runtime = cameras_[static_cast<std::size_t>(camera - 1)];
        auto const& cfg = config_.cameras[static_cast<std::size_t>(camera - 1)];
        if (!cfg.record)
        {
            return;
        }
        target = &runtime;
        if (frame.width != config_.format.width || frame.height != config_.format.height)
        {
            Frame10 scaled;
            scaled.allocate(config_.format.width, config_.format.height);
            scaleFrame(frame, scaled, ScaleFilter::Bicubic);
            frame = std::move(scaled);
            runtime.scaled = true;
        }
        if (cfg.phases <= 1)
        {
            storeFrame(runtime, taiNs, frame, runtime.audio, pending);
            runtime.audio.clear();
        }
        else
        {
            auto const houseIndex = timestampToIndex(config_.format.rateNum, config_.format.rateDen, taiNs);
            if (runtime.houseOpen && houseIndex != runtime.openHouse)
            {
                flushHouse(runtime, cfg, pending);
            }
            runtime.houseOpen = true;
            runtime.openHouse = houseIndex;
            if (phase >= 1 && phase <= cfg.phases)
            {
                auto& slot = runtime.phases[static_cast<std::size_t>(phase - 1)];
                slot.present = true;
                slot.frame = std::move(frame);
                slot.taiNs = taiNs;
            }
            bool full = true;
            for (auto const& slot : runtime.phases)
            {
                full = full && slot.present;
            }
            if (full)
            {
                flushHouse(runtime, cfg, pending);
            }
        }
    }
    if (!pending.empty())
    {
        pushFrames(*target, std::move(pending));
    }
}

double Engine::samplesPerFrame() const
{
    return 48000.0 * static_cast<double>(config_.format.rateDen) / static_cast<double>(config_.format.rateNum);
}

std::vector<float> Engine::fitStoredAudio(std::vector<float> const& stored) const
{
    return remapChannels(stored, storedAudioChannels(stored.size(), samplesPerFrame()), config_.audioChannels);
}

void Engine::ingestAudio(int camera, std::uint64_t taiNs, std::vector<float> audio, int channels)
{
    (void)taiNs;
    std::lock_guard lock{mutex_};
    if (camera < 1 || camera > static_cast<int>(cameras_.size()))
    {
        return;
    }
    auto& runtime = cameras_[static_cast<std::size_t>(camera - 1)];
    // Stored with REPLAY_AUDIO_CHANNELS channels, whatever the reader gave.
    if (channels != config_.audioChannels && !audio.empty())
    {
        audio = remapChannels(audio, channels, config_.audioChannels);
    }
    runtime.audioChannels = config_.audioChannels;
    runtime.meter.feed(audio, config_.audioChannels);
    runtime.meterNs = taiNowNs();
    runtime.audio = std::move(audio);
}

Frame10 Engine::frameAt(int camera, std::uint64_t taiNs, bool* found) const
{
    Frame10 frame;
    if (found != nullptr)
    {
        *found = false;
    }
    auto const* ring = ringOf(camera);
    if (ring == nullptr)
    {
        return frame;
    }
    auto const stored = ring->findNearest(taiNs);
    if (!stored)
    {
        return frame;
    }
    if (!decodePicture422(stored->jpeg.data(), stored->jpeg.size(), frame))
    {
        return frame;
    }
    if (found != nullptr)
    {
        *found = true;
    }
    return frame;
}

bool Engine::decodedV210(int camera, std::uint64_t taiNs, bool* found, DecodedPicture& last, bool* repeated, AheadTaker* ahead, int which,
    DecodedPicture* other) const
{
    *found = false;
    *repeated = false;
    auto const* ring = ringOf(camera);
    if (ring == nullptr)
    {
        return false;
    }
    auto stored = ring->findNearest(taiNs);
    if (!stored)
    {
        return false;
    }
    *found = true;
    auto const bytes = v210Size(config_.format.width, config_.format.height);
    if (last.v210.size() == bytes && stored->jpeg == last.jpeg)
    {
        *repeated = true; // the previous grain's picture (1.8.3)
        return true;
    }
    if (other != nullptr && other->v210.size() == bytes && stored->jpeg == other->jpeg)
    {
        // The channel's other decoded picture (a blend's B is the next grain's A): the two change places.
        std::swap(last, *other);
        return true;
    }
    last.key.clear();
    last.v210.resize(bytes);
    bool ok = false;
    if (ahead != nullptr && ahead->v210 != nullptr)
    {
        auto const index = static_cast<std::size_t>(which);
        ahead->frames[index] = {camera, taiNs};
        ahead->stored[index] = stored->taiNs;
        if (int const slot = ahead->take(which); slot >= 0)
        {
            auto const& picture = (*ahead->v210)[static_cast<std::size_t>(slot)];
            ok = picture.size() == bytes;
            if (ok)
            {
                std::memcpy(last.v210.data(), picture.data(), bytes);
            }
            ahead->give(slot);
        }
    }
    if (!ok)
    {
        ok = decodePictureToV210(stored->jpeg.data(), stored->jpeg.size(), config_.format.width, config_.format.height, 0, last.v210.data());
    }
    if (ok)
    {
        last.jpeg = std::move(stored->jpeg);
    }
    else
    {
        last.jpeg.clear();
        last.v210.clear();
    }
    return ok;
}

namespace
{
// The raw grain nearest `taiNs` within half a frame, or null.
template <typename Grains>
auto const* nearestRawGrain(Grains const& grains, std::uint64_t taiNs, std::uint64_t periodNs)
{
    decltype(&grains[0]) best = nullptr;
    std::uint64_t bestDistance = periodNs / 2 + 1;
    for (auto const& grain : grains)
    {
        if (!grain.v210)
        {
            continue;
        }
        auto const distance = grain.taiNs > taiNs ? grain.taiNs - taiNs : taiNs - grain.taiNs;
        if (distance < bestDistance)
        {
            best = &grain;
            bestDistance = distance;
        }
    }
    return best;
}
} // namespace

std::uint64_t Engine::newestRawNs(int camera) const
{
    if (camera < 1 || camera > static_cast<int>(cameras_.size()))
    {
        return 0;
    }
    std::uint64_t newest = 0;
    for (auto const& raw : cameras_[static_cast<std::size_t>(camera - 1)].raw)
    {
        if (raw.v210)
        {
            newest = std::max(newest, raw.taiNs);
        }
    }
    return newest;
}

bool Engine::liveRawAudio(int camera, std::uint64_t taiNs, std::vector<float>& audio) const
{
    if (camera < 1 || camera > static_cast<int>(cameras_.size()))
    {
        return false;
    }
    auto const period = static_cast<std::uint64_t>(framePeriodNs(config_.format.rateNum, config_.format.rateDen));
    auto const* grain = nearestRawGrain(cameras_[static_cast<std::size_t>(camera - 1)].raw, taiNs, period);
    if (grain == nullptr || grain->audio.empty())
    {
        return false;
    }
    audio = grain->audio;
    return true;
}

bool Engine::liveRaw(int camera, std::uint64_t taiNs, std::vector<std::uint8_t>& v210) const
{
    std::shared_ptr<std::vector<std::uint8_t> const> picture;
    {
        std::lock_guard lock{mutex_};
        if (camera < 1 || camera > static_cast<int>(cameras_.size()))
        {
            return false;
        }
        auto const period = static_cast<std::uint64_t>(framePeriodNs(config_.format.rateNum, config_.format.rateDen));
        if (auto const* grain = nearestRawGrain(cameras_[static_cast<std::size_t>(camera - 1)].raw, taiNs, period))
        {
            picture = grain->v210;
        }
    }
    if (!picture || picture->size() != v210Size(config_.format.width, config_.format.height))
    {
        return false;
    }
    v210.resize(picture->size());
    std::memcpy(v210.data(), picture->data(), picture->size());
    return true;
}

bool Engine::v210At(int camera, std::uint64_t taiNs, std::vector<std::uint8_t>& v210, bool* found, DecodedPicture& last, bool* repeated,
    AheadTaker* ahead, int which, DecodedPicture* other) const
{
    if (!decodedV210(camera, taiNs, found, last, repeated, ahead, which, other))
    {
        return false;
    }
    v210.resize(last.v210.size());
    std::memcpy(v210.data(), last.v210.data(), v210.size());
    return true;
}

RenderedFrame Engine::render(int channel, std::uint64_t outputTaiNs, AudioReady const& audioReady)
{
    std::unique_lock lock{mutex_};
    RenderedFrame rendered;
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return rendered;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    runtime.grainNs = outputTaiNs;
    auto const& cfg = config_.channelList[static_cast<std::size_t>(channel - 1)];
    AudioMode const audioMode = audioOf(channel);
    auto const period = runtime.scheduler.framePeriodNs;
    if (cfg.lockToFirst && channel > 1)
    {
        runtime.scheduler.positionNs = channels_[0].scheduler.positionNs;
    }
    if (runtime.liveMode)
    {
        runtime.scheduler.positionNs = static_cast<std::int64_t>(outputTaiNs) - liveDelayFrames(runtime.scheduler.camera) * period;
        runtime.scheduler.speed = 1;
    }
    // A frame this grain needs that the disk still reads (1.8.7-lm.26): the channel holds where it is and shows its
    // last picture again, silent, instead of waiting for the read and jumping ahead after it (a resync).
    runtime.diskHolding = holdForDisk(channel, outputTaiNs);
    if (runtime.diskHolding)
    {
        return heldGrain(channel, outputTaiNs, audioReady, lock);
    }
    // Where this grain steps from (a backward play that crosses IN stops there, below).
    std::int64_t const stepFrom = runtime.scheduler.positionNs;
    if (!runtime.liveMode && runtime.scheduler.playing)
    {
        runtime.scheduler.step();
        // The outgoing entry of a transition plays on to its OUT and holds there.
        if (runtime.mix.active)
        {
            runtime.mix.scheduler.step();
            runtime.mix.scheduler.positionNs = std::min(runtime.mix.scheduler.positionNs, static_cast<std::int64_t>(runtime.mix.outNs));
        }
        maybeStartTransition(channel);
    }
    // Not ahead of live: a play faster than 100 % that catches up follows live at 100 % from here.
    if (clampToLive(runtime, outputTaiNs) && runtime.scheduler.playing)
    {
        runtime.scheduler.speed = 1;
    }
    if (!runtime.clipId.empty() && runtime.hasOut && runtime.scheduler.positionNs >= static_cast<std::int64_t>(runtime.outNs) && runtime.scheduler.playing)
    {
        finishClip(channel);
    }
    // A backward play that reaches IN from the clip stops there, paused (SPECIFICATION.md §14.5: pos_min_ns); one
    // that starts behind IN plays on.
    else if (!runtime.liveMode && !runtime.clipId.empty() && runtime.hasIn && runtime.scheduler.playing &&
             runtime.scheduler.speed < 0 && runtime.scheduler.positionNs < stepFrom && stepFrom >= static_cast<std::int64_t>(runtime.inNs) &&
             runtime.scheduler.positionNs <= static_cast<std::int64_t>(runtime.inNs))
    {
        runtime.scheduler.positionNs = static_cast<std::int64_t>(runtime.inNs);
        runtime.scheduler.playing = false;
        runtime.shot.state = ShotState::Paused;
        courseChanged(channel);
    }
    readAhead(channel);
    int camera = runtime.scheduler.camera;
    int const scheduledCamera = camera;
    auto position = static_cast<std::uint64_t>(std::max<std::int64_t>(0, runtime.scheduler.positionNs));
    // A clip still being rendered ahead plays while it renders: beyond the frames rendered so far (a grain needs the
    // frame after its own too) the source shows, blended, at the moment the rendered frame will show.
    if (camera == kLibraryCamera && !runtime.clipId.empty())
    {
        if (auto const link = renderLinks_.find(runtime.clipId); link != renderLinks_.end())
        {
            auto const& l = link->second;
            if (position >= l.origin && (!l.any || position + static_cast<std::uint64_t>(period) > l.headNs))
            {
                camera = l.sourceCamera;
                position = l.sourceInNs + static_cast<std::uint64_t>(std::llround(static_cast<double>(position - l.origin) * l.speed));
            }
        }
    }
    // What the multiview follows (docs/plans/multiview.md §2): the grain's position, and live the stored frame it shows.
    std::uint64_t followNs = position;
    int const audioCamera = cfg.atmosCamera > 0 ? cfg.atmosCamera : camera;
    // Live: the recorder stores frame M-2 just as grain M starts. Wait briefly for it instead of
    // showing the frame before (and skipping it on the next grain). A camera that is not
    // recording close to live is not waited for.
    if (auto const* ring = ringOf(camera); runtime.liveMode && ring != nullptr)
    {
        auto const slack = 3 * static_cast<std::uint64_t>(period);
        auto const half = static_cast<std::uint64_t>(period) / 2;
        auto const waitStart = std::chrono::steady_clock::now();
        // On the CPU with raw grains kept (picture and audio): wait for the grain as it arrives, not for the stored
        // frame (that comes after its JPEG is coded, ~10 ms later on the CPU).
        bool const raw = !gpuPictures(config_) && newestRawNs(camera) != 0 && (audioCamera == camera || newestRawNs(audioCamera) != 0);
        if (raw)
        {
            auto const arrived = [&] {
                return newestRawNs(camera) + half >= position && (audioCamera == camera || newestRawNs(audioCamera) + half >= position);
            };
            if (!arrived() && newestRawNs(camera) + slack >= position)
            {
                rawArrived_.wait_for(lock, std::chrono::nanoseconds(half), arrived);
            }
        }
        else if (auto const newest = ring->newestNs(); newest < position && newest + slack >= position)
        {
            lock.unlock();
            ring->waitFor(position, std::chrono::nanoseconds(period / 2));
            lock.lock();
        }
        metrics_.observe("live_wait_seconds", {{"channel", std::to_string(channel)}, {"source", raw ? "raw" : "stored"}},
            std::chrono::duration<double>(std::chrono::steady_clock::now() - waitStart).count());
        // The frame this grain shows (the nearest stored one, or the raw grain), when it is near: the other cameras are
        // picked at it.
        auto shown = ring->nearestNs(position);
        if (raw)
        {
            auto const& grains = cameras_[static_cast<std::size_t>(camera - 1)].raw;
            if (auto const* grain = nearestRawGrain(grains, position, static_cast<std::uint64_t>(period)))
            {
                shown = grain->taiNs;
            }
        }
        if (shown != 0 && (shown > position ? shown - position : position - shown) <= slack)
        {
            followNs = shown;
        }
    }
    // A command that changed the angle while this grain waited without the lock set what the channel shows (cameras.on in
    // its batch): this grain of the old angle does not undo it.
    if (runtime.scheduler.camera == scheduledCamera)
    {
        runtime.rendered = true;
        runtime.renderedNs = followNs;
        runtime.renderedCamera = camera;
    }
    // The grain's audio comes first (1.8.7): it needs only the position, not the picture, so it goes
    // out before the picture is rendered (10–20 ms on a busy GPU) and is no longer late by that much.
    int const samples = audioSamplesForFrame(timestampToIndex(config_.format.rateNum, config_.format.rateDen, outputTaiNs), config_.format.rateNum,
        config_.format.rateDen, 48000);
    double const speed = std::fabs(runtime.scheduler.speed);
    // A channel that stands still (paused, cued, at a clip's end, black, or at speed 0) is silent: its position
    // does not move, and its frame's samples repeated every grain are a buzz. Slow motion in `mute` is silent too.
    bool const still = !runtime.liveMode && (!runtime.scheduler.playing || runtime.black || speed <= 0.01);
    // A playlist entry whose own audio is off is silent too (its aux track plays, 1.6.0).
    bool const silent = still || (!runtime.liveMode && speed < 0.999 && audioMode == AudioMode::Mute) || (!runtime.liveMode && !runtime.ownAudio);
    auto const ac = config_.audioChannels;
    std::vector<float> pcm(static_cast<std::size_t>(samples) * static_cast<std::size_t>(ac), 0.f);
    if (auto const* ring = ringOf(audioCamera))
    {
        // Audio is stored with the frames on house times (phase 1 of an HFR camera).
        auto const house = static_cast<std::uint64_t>(std::max<std::int64_t>(1, period));
        auto at = (position + house / 2) / house * house;
        // A channel that just stopped fades out over the audio after the grain it played last (no splice, no click),
        // not over its frame again.
        if (still && runtime.fadeFramesLeft < 2 && runtime.audioNs != 0)
        {
            at = runtime.audioNs + house;
        }
        runtime.audioNs = at;
        // Live on the CPU: the audio kept with the raw grain (the frame may not be stored yet).
        std::vector<float> rawAudio;
        bool const fromRaw = runtime.liveMode && !gpuPictures(config_) && liveRawAudio(audioCamera, at, rawAudio);
        lock.unlock();
        auto audio = fitStoredAudio(fromRaw ? rawAudio : ring->findNearestAudio(at));
        lock.lock();
        if (!audio.empty())
        {
            audio.resize(pcm.size(), 0.f);
            pcm = std::move(audio);
        }
    }
    if (!silent && !runtime.liveMode && speed < 0.999)
    {
        if (audioMode == AudioMode::Stretch)
        {
            pcm = timeStretch(pcm, ac, speed).samples;
            pcm.resize(static_cast<std::size_t>(samples) * static_cast<std::size_t>(ac), 0.f);
        }
        else if (audioMode == AudioMode::Follow)
        {
            pcm = resampleLinear(pcm, ac, speed);
            pcm.resize(static_cast<std::size_t>(samples) * static_cast<std::size_t>(ac), 0.f);
        }
    }
    // Two-grain fades: out into silence, in when the channel plays (or goes live) again.
    if (silent)
    {
        if (runtime.fadeFramesLeft < 2)
        {
            applyMuteFade(pcm, runtime.fadeFramesLeft, 2);
            ++runtime.fadeFramesLeft;
        }
        else
        {
            std::fill(pcm.begin(), pcm.end(), 0.f);
        }
    }
    else if (runtime.fadeFramesLeft > 0)
    {
        applyFadeIn(pcm, 2 - runtime.fadeFramesLeft, 2);
        --runtime.fadeFramesLeft;
    }
    // The audio crossfade of a transition (equal power): the outgoing entry's audio at its own position, faded out
    // under the incoming's. A channel that stops ends it with a one-grain fade.
    bool outgoingAudible = false;
    if (runtime.mix.active && runtime.mix.audioSamples < runtime.mix.audioTotal)
    {
        auto& mix = runtime.mix;
        double const outSpeed = std::fabs(mix.scheduler.speed);
        bool const outMuted = !mix.ownAudio || (outSpeed < 0.999 && mix.audio == AudioMode::Mute);
        std::vector<float> outPcm(pcm.size(), 0.f);
        int const outAudioCamera = cfg.atmosCamera > 0 ? cfg.atmosCamera : mix.scheduler.camera;
        if (auto const* ring = ringOf(outAudioCamera); ring != nullptr && !outMuted)
        {
            auto const house = static_cast<std::uint64_t>(std::max<std::int64_t>(1, period));
            auto const outPosition = static_cast<std::uint64_t>(std::max<std::int64_t>(0, mix.scheduler.positionNs));
            auto at = (outPosition + house / 2) / house * house;
            // Held at its OUT: the audio after it, not the same frame again.
            if (mix.audioNs != 0 && at <= mix.audioNs)
            {
                at = mix.audioNs + house;
            }
            mix.audioNs = at;
            lock.unlock();
            auto audio = fitStoredAudio(ring->findNearestAudio(at));
            lock.lock();
            if (!audio.empty())
            {
                audio.resize(outPcm.size(), 0.f);
                outPcm = std::move(audio);
            }
            if (outSpeed < 0.999 && mix.audio == AudioMode::Stretch)
            {
                outPcm = timeStretch(outPcm, ac, outSpeed).samples;
                outPcm.resize(pcm.size(), 0.f);
            }
            else if (outSpeed < 0.999 && mix.audio == AudioMode::Follow)
            {
                outPcm = resampleLinear(outPcm, ac, outSpeed);
                outPcm.resize(pcm.size(), 0.f);
            }
        }
        if (still)
        {
            applyMuteFade(outPcm, 0, 1);
        }
        auto const step = static_cast<std::size_t>(ac);
        std::size_t const frames = pcm.size() / step;
        for (std::size_t i = 0; i < frames; ++i)
        {
            auto const gains = still ? CrossfadeGains{1.f, 1.f} : crossfadeGains(mix.audioSamples + static_cast<std::int64_t>(i), mix.audioTotal);
            for (std::size_t c = 0; c < step; ++c)
            {
                pcm[step * i + c] = pcm[step * i + c] * gains.in + outPcm[step * i + c] * gains.out;
            }
        }
        mix.audioSamples = still ? mix.audioTotal : mix.audioSamples + static_cast<std::int64_t>(frames);
        outgoingAudible = !outMuted;
    }
    mixAux(channel, lock, pcm, still, !silent || outgoingAudible, outputTaiNs);
    runtime.meter.feed(pcm, ac);
    runtime.meterNs = taiNowNs();
    if (audioReady)
    {
        lock.unlock();
        audioReady(pcm);
        lock.lock();
    }
    // An upload has no TAI relation to the cameras: the pick shows NO FRAME and its meters are silent.
    feedPickMeters(channel, lock, followNs, still || camera == kLibraryCamera);
    MotionMode motion = motionOf(channel);
    if (motion == MotionMode::Interpolate && !gpuInterpolate())
    {
        motion = MotionMode::Blend;
    }
    auto const pick = pickSource(static_cast<std::int64_t>(position), 0, period, hfrFactor(camera), config_.hfrSnap, motion);
    auto const periodSrc = sourcePeriod(camera);
    std::uint64_t const taiA = static_cast<std::uint64_t>(pick.frameA) * periodSrc;
    std::uint64_t const taiB = static_cast<std::uint64_t>(pick.frameB) * periodSrc;
    planFlows(channel);
    planDecodes(channel, pick, motion);
    bool const wantFlow = motion == MotionMode::Interpolate && pick.kind == SourcePick::Kind::Interpolate;
    // A grain that interpolates: with its flow (a hit), or blended because the flow is not ready yet (a
    // fallback, logged at most every 10 s). Lock held.
    auto const countFlow = [&](bool ready) {
        Labels const labels{{"channel", std::to_string(channel)}};
        if (ready)
        {
            metrics_.inc("flow_cache_hits_total", labels);
            return;
        }
        metrics_.inc("interpolation_fallbacks_total", labels);
        ++runtime.fallbackLog.unlogged;
        if (auto const count = runtime.fallbackLog.toLog(taiNowNs()); count != 0)
        {
            logWarn("interpolation_fallback", {{"channel", std::to_string(channel)}, {"fallbacks", std::to_string(count)},
                                                  {"flow_ms", std::to_string(std::lround(runtime.ahead->flowSeconds() * 1000))}});
        }
    };
    bool exact = pick.kind == SourcePick::Kind::Exact;
    bool renderedOnGpu = false;
    // The output grain is this thread's last GPU picture (the preview tile is drawn from it there).
    bool devicePicture = false;
    // A video mix (SPECIFICATION.md §7, 1.6.0): the outgoing entry's and the incoming entry's nearest frames,
    // blended at the mix weight on the GPU (the blend path without a flow) or on the CPU.
    bool mixed = false;
    // A CPU mix blended in v210 straight into rendered.v210.
    bool mixedV210 = false;
    Frame10 mixPicture;
    if (runtime.mix.active && runtime.mix.done < runtime.mix.videoFrames && !runtime.black)
    {
        int const outCamera = runtime.mix.scheduler.camera;
        auto const* ringOut = ringOf(outCamera);
        auto const* ringIn = ringOf(camera);
        auto const nearest = [&](std::int64_t positionNs, int cam) {
            auto const p = pickSource(std::max<std::int64_t>(0, positionNs), 0, period, hfrFactor(cam), config_.hfrSnap, MotionMode::Repeat);
            return static_cast<std::uint64_t>(p.frameA) * sourcePeriod(cam);
        };
        auto const taiOut = nearest(runtime.mix.scheduler.positionNs, outCamera);
        auto const taiIn = nearest(runtime.scheduler.positionNs, camera);
        double const weight = mixWeight(runtime.mix.done, runtime.mix.videoFrames);
        bool const gpu = gpuPictures(config_);
        if (ringOut != nullptr && ringIn != nullptr)
        {
            lock.unlock();
            auto const storedOut = ringOut->findNearest(taiOut);
            auto const storedIn = ringIn->findNearest(taiIn);
            GpuPicture gpuPicture;
            if (storedOut && storedIn && !storedOut->jpeg.empty() && !storedIn->jpeg.empty())
            {
                // Both entries' frames from the decode worker when it has them (1.8.6).
                AheadTaker taker(*runtime.decodeAhead);
                taker.pictures = runtime.pictures->gpu.get();
                taker.v210 = runtime.pictures->gpu == nullptr ? &runtime.pictures->v210 : nullptr;
                taker.frames = {AheadFrame{outCamera, taiOut}, AheadFrame{camera, taiIn}};
                taker.stored = {storedOut->taiNs, storedIn->taiNs};
                bool const onGpu = gpu &&
                                   gpuRenderFromJpeg(storedOut->jpeg.data(), storedOut->jpeg.size(), std::to_string(outCamera) + ":" + std::to_string(storedOut->taiNs),
                                       storedIn->jpeg.data(), storedIn->jpeg.size(), std::to_string(camera) + ":" + std::to_string(storedIn->taiNs),
                                       static_cast<float>(weight), nullptr, config_.format.width, config_.format.height, gpuPicture,
                                       taker.pictures != nullptr ? &taker : nullptr);
                countDecodeAhead(channel, taker);
                if (onGpu)
                {
                    rendered.v210 = std::move(gpuPicture.v210);
                    rendered.deviceSerial = gpuPicture.serial;
                    renderedOnGpu = true;
                    devicePicture = true;
                    mixed = true;
                }
                else if (!gpu)
                {
                    // CPU: both entries' pictures in v210 (from the decode worker when it has them) and blended
                    // there; no 16-bit frames, no packing.
                    auto const bytes = v210Size(config_.format.width, config_.format.height);
                    auto picture = [&](int which, StoredFrame const& stored, std::vector<std::uint8_t>& out) {
                        out.resize(bytes);
                        if (taker.v210 != nullptr)
                        {
                            if (int const slot = taker.take(which); slot >= 0)
                            {
                                auto const& ahead = (*taker.v210)[static_cast<std::size_t>(slot)];
                                bool const ok = ahead.size() == bytes;
                                if (ok)
                                {
                                    std::memcpy(out.data(), ahead.data(), bytes);
                                }
                                taker.give(slot);
                                if (ok)
                                {
                                    return true;
                                }
                            }
                        }
                        return decodePictureToV210(stored.jpeg.data(), stored.jpeg.size(), config_.format.width, config_.format.height, 0, out.data());
                    };
                    if (picture(0, *storedOut, rendered.v210) && picture(1, *storedIn, runtime.blendB))
                    {
                        blendV210(rendered.v210.data(), runtime.blendB.data(), rendered.v210.data(), bytes, blendWeight1024(weight));
                        mixed = true;
                        mixedV210 = true;
                    }
                    else
                    {
                        rendered.v210.clear();
                    }
                }
                if (!mixed && !onGpu)
                {
                    // A picture not in the house format: 16-bit frames, scaled by the decoder's size check.
                    Frame10 frameIn;
                    if (decodePicture422(storedOut->jpeg.data(), storedOut->jpeg.size(), mixPicture) &&
                        decodePicture422(storedIn->jpeg.data(), storedIn->jpeg.size(), frameIn) && mixPicture.width == frameIn.width &&
                        mixPicture.height == frameIn.height)
                    {
                        blendInto(mixPicture, frameIn, weight);
                        mixed = true;
                    }
                }
            }
            lock.lock();
            if (renderedOnGpu || mixedV210)
            {
                runtime.lastV210 = std::make_shared<std::vector<std::uint8_t> const>(rendered.v210);
            }
        }
    }
    if (auto const* ring = ringOf(camera); !mixed && !runtime.black && gpuPictures(config_) && ring != nullptr)
    {
        // Read, decode, interpolate and download without the engine lock, so channels and
        // the recorder do not wait for each other's disk or GPU work.
        bool const wantB = pick.kind != SourcePick::Kind::Exact && pick.kind != SourcePick::Kind::Repeat;
        auto& ahead = *runtime.ahead;
        lock.unlock();
        auto storedA = ring->findNearest(taiA);
        auto const storedB = wantB ? ring->findNearest(taiB) : std::nullopt;
        bool const second = storedB && storedA && storedB->taiNs != storedA->taiNs;
        GpuPicture gpuPicture;
        // Held until the picture is done.
        auto const flow = wantFlow && second ? ahead.find(moduleFlowKey(cfg.flow, camera, taiA, taiB)).gpu : nullptr;
        bool onGpu = false;
        if (storedA && !storedA->jpeg.empty())
        {
            // The previous grain's picture keeps its key, so the decoder does not decode it again (1.8.3).
            auto& last = runtime.decoded;
            bool const repeated = !last.key.empty() && storedA->jpeg == last.jpeg;
            auto const keyA = repeated ? last.key : std::to_string(camera) + ":" + std::to_string(storedA->taiNs);
            auto const keyB = second ? std::to_string(camera) + ":" + std::to_string(storedB->taiNs) : std::string{};
            // A frame the GPU does not hold from the last grain comes from the decode worker when it has it.
            AheadTaker taker(*runtime.decodeAhead);
            taker.pictures = runtime.pictures->gpu.get();
            taker.frames = {AheadFrame{camera, taiA}, AheadFrame{camera, taiB}};
            taker.stored = {storedA->taiNs, second ? storedB->taiNs : 0};
            onGpu = gpuRenderFromJpeg(storedA->jpeg.data(), storedA->jpeg.size(), keyA, second ? storedB->jpeg.data() : nullptr, second ? storedB->jpeg.size() : 0,
                keyB, static_cast<float>(pick.phase), flow.get(), config_.format.width, config_.format.height, gpuPicture,
                taker.pictures != nullptr ? &taker : nullptr);
            countDecodeAhead(channel, taker);
            if (onGpu && repeated)
            {
                metrics_.inc("playout_repeated_pictures_total", {{"channel", std::to_string(channel)}});
            }
            else if (onGpu)
            {
                last.jpeg = std::move(storedA->jpeg);
                last.key = keyA;
                last.v210.clear();
            }
        }
        lock.lock();
        if (onGpu)
        {
            rendered.v210 = std::move(gpuPicture.v210);
            rendered.deviceSerial = gpuPicture.serial;
            runtime.lastV210 = std::make_shared<std::vector<std::uint8_t> const>(rendered.v210);
            renderedOnGpu = true;
            devicePicture = true;
            if (wantFlow)
            {
                countFlow(!second || flow != nullptr);
            }
        }
    }
    bool foundA = false;
    bool foundB = false;
    Frame10 frameA;
    Frame10 frameB;
    Frame10 picture;
    // CPU: an exact frame is decoded straight into the output grain; only blends and
    // interpolation need the 16-bit frames, and only they need frame B.
    bool directV210 = false;
    bool blendedV210 = false;
    if (renderedOnGpu || mixed)
    {
        foundA = true;
    }
    else
    {
        bool const needB = pick.kind != SourcePick::Kind::Exact && pick.kind != SourcePick::Kind::Repeat && std::fabs(pick.phase) >= 1e-6;
        bool const black = runtime.black;
        bool const live = runtime.liveMode;
        lock.unlock();
        bool decoded = false;
        bool repeated = false;
        // A blend on the CPU: both frames in v210 (from the worker, or the picture the grain before decoded)
        // and blended there. 1.8.7 decoded both into 16-bit frames on this thread, blended and packed them.
        bool const v210Blend = needB && !black && runtime.pictures->gpu == nullptr &&
                               (pick.kind == SourcePick::Kind::Blend || motion == MotionMode::Blend);
        if (v210Blend)
        {
            AheadTaker taker(*runtime.decodeAhead);
            taker.v210 = &runtime.pictures->v210;
            // A and B stay where they were decoded (runtime.decoded, runtime.decodedB); only the blend writes the
            // grain.
            bool repeatedB = false;
            bool const okA = decodedV210(camera, taiA, &foundA, runtime.decoded, &repeated, &taker, 0, &runtime.decodedB);
            bool const okB = okA && decodedV210(camera, taiB, &foundB, runtime.decodedB, &repeatedB, &taker, 1, &runtime.decoded);
            countDecodeAhead(channel, taker);
            auto const& pictureA = runtime.decoded.v210;
            if (okA && okB)
            {
                rendered.v210.resize(pictureA.size());
                blendV210(pictureA.data(), runtime.decodedB.v210.data(), rendered.v210.data(), pictureA.size(), blendWeight1024(pick.phase));
                decoded = true;
                blendedV210 = true;
                repeated = false; // frame A again, but a new picture out

            }
            else if (okA && !foundB)
            {
                // No frame B (yet): frame A alone, as the 16-bit path shows it.
                rendered.v210 = pictureA;
                decoded = true;
                directV210 = true;
            }
            else
            {
                // Not the house format: the 16-bit path below.
                foundB = false;
                repeated = false;
            }
        }
        // Live on the CPU: the camera's grain as it arrived, not the stored picture decoded again.
        if (!needB && !black && live)
        {
            if (liveRaw(camera, taiA, rendered.v210))
            {
                decoded = true;
                directV210 = true;
                foundA = true;
                metrics_.inc("live_raw_pictures_total", {{"channel", std::to_string(channel)}});
            }
        }
        if (!needB && !black && !decoded)
        {
            AheadTaker taker(*runtime.decodeAhead);
            taker.v210 = runtime.pictures->gpu == nullptr ? &runtime.pictures->v210 : nullptr;
            // A slow motion's exact grain shows the frame the blend before took as B.
            decoded = v210At(camera, taiA, rendered.v210, &foundA, runtime.decoded, &repeated, &taker, 0, &runtime.decodedB);
            countDecodeAhead(channel, taker);
            directV210 = decoded;
        }
        // A black channel shows no frame; a frame not in the house format takes the 16-bit path.
        if (!decoded && !black && (needB || foundA))
        {
            frameA = frameAt(camera, taiA, &foundA);
            if (needB)
            {
                frameB = frameAt(camera, taiB, &foundB);
            }
        }
        lock.lock();
        if (repeated)
        {
            metrics_.inc("playout_repeated_pictures_total", {{"channel", std::to_string(channel)}});
        }
    }
    // Black is one cached grain: filling, packing and thumbnailing a black frame for every
    // grain made idle channels cost about as much as playing ones.
    bool blackFrame = false;
    if (runtime.black || (!foundA && !foundB))
    {
        if (!runtime.black && cfg.idle == IdleSource::Last && runtime.lastV210 && !runtime.lastV210->empty())
        {
            rendered.v210 = *runtime.lastV210;
            renderedOnGpu = true;
        }
        else if (!runtime.black && cfg.idle == IdleSource::Last && !runtime.last.empty())
        {
            picture = runtime.last;
        }
        else if (!runtime.black && cfg.idle == IdleSource::E2e)
        {
            lock.unlock();
            picture = frameAt(camera, outputTaiNs, &foundA);
            lock.lock();
            blackFrame = !foundA;
        }
        else
        {
            blackFrame = true;
        }
        rendered.black = !renderedOnGpu && (runtime.black || (!foundA && !foundB));
    }
    else if (mixed)
    {
        exact = false;
        if (!renderedOnGpu && !mixedV210)
        {
            picture = std::move(mixPicture);
        }
    }
    else if (blendedV210)
    {
        exact = false;
    }
    else if (renderedOnGpu || directV210)
    {
        exact = pick.kind == SourcePick::Kind::Exact || pick.kind == SourcePick::Kind::Repeat || directV210;
    }
    else if (!foundB || pick.kind == SourcePick::Kind::Exact || pick.kind == SourcePick::Kind::Repeat || std::fabs(pick.phase) < 1e-6)
    {
        picture = foundA ? std::move(frameA) : std::move(frameB);
        exact = true;
    }
    else if (pick.kind == SourcePick::Kind::Blend || motion == MotionMode::Blend)
    {
        // The frames are local copies: blend without the engine lock (the recorders wait for it).
        lock.unlock();
        blendInto(frameA, frameB, pick.phase);
        lock.lock();
        picture = std::move(frameA);
    }
    else
    {
        // Interpolate, but the GPU did not render the grain (a bitstream nvJPEG rejects): blended here and counted
        // as a fallback. Interpolation runs only on the GPU (deviation 96).
        lock.unlock();
        blendInto(frameA, frameB, pick.phase);
        lock.lock();
        picture = std::move(frameA);
        countFlow(false);
    }
    if (blackFrame)
    {
        rendered.v210 = *blackV210_;
        rendered.deviceSerial = 0;
        runtime.lastV210 = blackV210_;
    }
    else if (directV210 || blendedV210)
    {
        runtime.lastV210 = std::make_shared<std::vector<std::uint8_t> const>(rendered.v210);
    }
    else if (!renderedOnGpu && !mixedV210)
    {
        rendered.v210.resize(v210Size(picture.width, picture.height));
        packV210(picture, rendered.v210.data(), 0);
        runtime.lastV210 = std::make_shared<std::vector<std::uint8_t> const>(rendered.v210);
        runtime.last = std::move(picture);
    }
    rendered.positionNs = position;
    rendered.speed = runtime.scheduler.speed;
    rendered.motion = mixed ? "mix" : motionName(exact && motion == MotionMode::Interpolate ? MotionMode::Repeat : motion);
    rendered.exact = exact;
    rendered.camera = camera;
    stampTimecode(rendered, runtime, cfg, position, outputTaiNs);

    if (runtime.mix.active && runtime.scheduler.playing)
    {
        ++runtime.mix.done;
        if (runtime.mix.done >= std::max(runtime.mix.videoFrames, runtime.mix.audioFrames) && runtime.mix.audioSamples >= runtime.mix.audioTotal)
        {
            runtime.mix.active = false;
        }
    }
    rendered.audio = std::move(pcm);
    metrics_.set("channel_speed", {{"channel", std::to_string(channel)}}, runtime.scheduler.speed);
    metrics_.set("channel_state", {{"channel", std::to_string(channel)}}, runtime.liveMode ? 0 : runtime.scheduler.playing ? 1 : 2);
    if (mosaic_ != nullptr && mosaicDue(outputTaiNs) && rendered.v210.size() >= v210Size(config_.format.width, config_.format.height))
    {
        // The channel's preview tile, without the engine lock (the tile is this channel's alone).
        lock.unlock();
        if (!devicePicture || !mosaic_->drawGpuPicture(channel - 1))
        {
            // On the mosaic's thread: the conversion never delays this channel's grain.
            mosaic_->drawV210Later(channel - 1, rendered.v210.data(), config_.format.width, config_.format.height);
        }
    }
    return rendered;
}

void Engine::stampTimecode(RenderedFrame& rendered, ChannelRuntime& runtime, ChannelConfig const& cfg, std::uint64_t position, std::uint64_t outputTaiNs) const
{
    auto const tcTai = cfg.timecode == TcMode::Source ? position : outputTaiNs;
    auto const tc = timecodeFromTai(tcTai, config_.format.rateNum, config_.format.rateDen, false);
    rendered.timecode = tc.format();
    runtime.timecode = rendered.timecode;
    AncPacket packet;
    packet.tc = tc;
    rendered.anc = encodeAncGrain(packet);
    if (config_.format.interlaced)
    {
        // One grain per field at the field rate, F bits 0b10 and 0b11, the same timecode in both.
        packet.interlaced = true;
        packet.thirtyFrame = config_.format.rateNum == 30000 && config_.format.rateDen == 1001;
        rendered.anc = encodeAncGrain(packet);
        packet.tc.field = 1;
        packet.line = 572;
        rendered.ancSecond = encodeAncGrain(packet);
    }
}

bool Engine::holdForDisk(int channel, std::uint64_t outputTaiNs)
{
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    auto const& cfg = config_.channelList[static_cast<std::size_t>(channel - 1)];
    auto const stopHolding = [&] {
        runtime.diskHoldSinceNs = 0;
        return false;
    };
    // A channel locked to the first (it takes channel 1's position) holds when channel 1 does (1.8.7-lm.42): channel 1
    // holds for the locked channels' frames too, so they wait together, and a locked channel shows its last picture,
    // silent, instead of the same position's audio again. Channel 1's last grain counts when it is at most two grains
    // old (the channels' grains are rendered on their own threads).
    if (cfg.lockToFirst && channel > 1)
    {
        auto const& first = channels_[0];
        auto const period = static_cast<std::uint64_t>(std::max<std::int64_t>(1, runtime.scheduler.framePeriodNs));
        runtime.diskHoldSinceNs = 0;
        return config_.playoutDiskHoldMs > 0 && !runtime.liveMode && !runtime.black && runtime.lastV210 && !runtime.lastV210->empty() &&
               first.diskHolding && first.grainNs + 2 * period >= outputTaiNs;
    }
    // Live and black never hold; nor does a channel without a picture to show again (its first grain), or a clip still
    // being rendered ahead (it plays its source).
    if (config_.playoutDiskHoldMs <= 0 || runtime.liveMode || runtime.black || !runtime.lastV210 ||
        runtime.lastV210->empty() || (runtime.scheduler.camera == kLibraryCamera && renderLinks_.count(runtime.clipId) != 0))
    {
        return stopHolding();
    }
    // Where the grain will be after its step, on a copy: the frames it shows and the audio it plays there.
    Scheduler next = runtime.scheduler;
    if (next.playing)
    {
        (void)next.step();
    }
    int const camera = next.camera;
    auto const period = std::max<std::int64_t>(1, next.framePeriodNs);
    auto const position = static_cast<std::uint64_t>(std::max<std::int64_t>(0, next.positionNs));
    struct Wanted
    {
        int camera = 0;
        std::uint64_t taiNs = 0;
    };
    std::vector<Wanted> missing;
    auto const check = [&](int cam, std::uint64_t tai, bool withJpeg) {
        if (auto const* ring = ringOf(cam); ring != nullptr && !ring->resident(tai, withJpeg))
        {
            missing.push_back({cam, tai});
        }
    };
    auto const house = static_cast<std::uint64_t>(period);
    // The frames (A, and B unless exact or repeated) and the audio channel `ch` shows from `cam` at `position`.
    auto const checkChannel = [&](int ch, int cam) {
        MotionMode motion = motionOf(ch);
        if (motion == MotionMode::Interpolate && !gpuInterpolate())
        {
            motion = MotionMode::Blend;
        }
        auto const pick = pickSource(static_cast<std::int64_t>(position), 0, period, hfrFactor(cam), config_.hfrSnap, motion);
        auto const periodSrc = sourcePeriod(cam);
        check(cam, static_cast<std::uint64_t>(std::max<std::int64_t>(0, pick.frameA)) * periodSrc, true);
        if (pick.kind != SourcePick::Kind::Exact && pick.kind != SourcePick::Kind::Repeat)
        {
            check(cam, static_cast<std::uint64_t>(std::max<std::int64_t>(0, pick.frameB)) * periodSrc, true);
        }
        auto const atmos = config_.channelList[static_cast<std::size_t>(ch - 1)].atmosCamera;
        check(atmos > 0 ? atmos : cam, (position + house / 2) / house * house, false);
    };
    checkChannel(channel, camera);
    // The channels locked to this one (1.8.7-lm.42): they take its position and never hold themselves, so it holds
    // for their frames too; both then move on together, and a locked channel never waits for the disk.
    if (channel == 1)
    {
        for (std::size_t c = 1; c < channels_.size(); ++c)
        {
            auto const& locked = channels_[c];
            if (config_.channelList[c].lockToFirst && !locked.liveMode && !locked.black)
            {
                checkChannel(static_cast<int>(c) + 1, locked.scheduler.camera);
            }
        }
    }
    if (runtime.mix.active)
    {
        Scheduler out = runtime.mix.scheduler;
        if (out.playing)
        {
            (void)out.step();
        }
        auto const outNs = static_cast<std::int64_t>(runtime.mix.outNs);
        check(out.camera, static_cast<std::uint64_t>(std::clamp<std::int64_t>(out.positionNs, 0, std::max<std::int64_t>(0, outNs))), true);
    }
    if (missing.empty())
    {
        return stopHolding();
    }
    if (runtime.diskHoldSinceNs == 0)
    {
        runtime.diskHoldSinceNs = outputTaiNs;
        runtime.diskHoldAskedNs = 0;
        metrics_.inc("playout_disk_holds_total", {{"channel", std::to_string(channel)}});
        ++runtime.diskHoldLog.unlogged;
        if (auto const count = runtime.diskHoldLog.toLog(taiNowNs()); count != 0)
        {
            logWarn("playout_disk_hold", {{"channel", std::to_string(channel)}, {"holds", std::to_string(count)}, {"camera", std::to_string(missing.front().camera)}});
        }
    }
    // Held long enough: the grain reads as before (waits for the disk). The hold stays started, so the grains after
    // it read too until the frames are in memory.
    if (outputTaiNs - runtime.diskHoldSinceNs >= static_cast<std::uint64_t>(config_.playoutDiskHoldMs) * 1'000'000ull)
    {
        return false;
    }
    // The missing frames and the frames after them, before anything queued; again every 250 ms while it holds.
    if (runtime.diskHoldAskedNs == 0 || outputTaiNs - runtime.diskHoldAskedNs >= 250'000'000ull)
    {
        runtime.diskHoldAskedNs = outputTaiNs;
        auto const reach = static_cast<std::uint64_t>(static_cast<double>(kReadAheadNs) * std::max(1.0, std::fabs(next.speed)));
        bool const back = next.speed < 0;
        for (auto const& wanted : missing)
        {
            auto const from = back ? wanted.taiNs - std::min(wanted.taiNs, reach) : wanted.taiNs;
            auto const to = back ? wanted.taiNs : wanted.taiNs + reach;
            readAhead_->request({channel, wanted.camera, from, to}, true);
        }
    }
    return true;
}

RenderedFrame Engine::heldGrain(int channel, std::uint64_t outputTaiNs, AudioReady const& audioReady, std::unique_lock<std::recursive_mutex>& lock)
{
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    auto const& cfg = config_.channelList[static_cast<std::size_t>(channel - 1)];
    RenderedFrame rendered;
    metrics_.inc("playout_disk_hold_grains_total", {{"channel", std::to_string(channel)}});
    // Silent; the audio fades in again over two grains when the channel moves on.
    int const samples = audioSamplesForFrame(timestampToIndex(config_.format.rateNum, config_.format.rateDen, outputTaiNs), config_.format.rateNum,
        config_.format.rateDen, 48000);
    auto const ac = config_.audioChannels;
    std::vector<float> pcm(static_cast<std::size_t>(samples) * static_cast<std::size_t>(ac), 0.f);
    runtime.fadeFramesLeft = 2;
    runtime.meter.feed(pcm, ac);
    runtime.meterNs = taiNowNs();
    if (audioReady)
    {
        lock.unlock();
        audioReady(pcm);
        lock.lock();
    }
    rendered.v210 = *runtime.lastV210;
    auto const position = static_cast<std::uint64_t>(std::max<std::int64_t>(0, runtime.scheduler.positionNs));
    rendered.positionNs = position;
    rendered.speed = runtime.scheduler.speed;
    rendered.motion = motionName(MotionMode::Repeat);
    rendered.exact = true;
    rendered.camera = runtime.renderedCamera;
    stampTimecode(rendered, runtime, cfg, position, outputTaiNs);
    rendered.audio = std::move(pcm);
    return rendered;
}

void Engine::planFlows()
{
    std::lock_guard lock{mutex_};
    for (std::size_t i = 0; i < channels_.size(); ++i)
    {
        planFlows(static_cast<int>(i) + 1);
    }
}

void Engine::planFlows(int channel)
{
    // None while the channel is live, black or does not interpolate, and none whose frame B is not recorded
    // yet (close to live). A locked channel moves with channel 1.
    auto const& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    auto const& cfg = config_.channelList[static_cast<std::size_t>(channel - 1)];
    int const camera = runtime.scheduler.camera;
    auto const* ring = ringOf(camera);
    std::vector<FlowAhead::Pair> plan;
    if (motionOf(channel) == MotionMode::Interpolate && gpuInterpolate() && !runtime.liveMode && !runtime.black && ring != nullptr)
    {
        auto const periodSrc = sourcePeriod(camera);
        auto const newest = ring->newestNs();
        auto const now = FlowAhead::Clock::now();
        auto const& moving = cfg.lockToFirst && channel > 1 ? channels_[0].scheduler : runtime.scheduler;
        for (auto const& pair : pairsAhead(moving, hfrFactor(camera), config_.hfrSnap, kFlowAheadGrains))
        {
            auto const a = static_cast<std::uint64_t>(pair.frameA) * periodSrc;
            auto const b = static_cast<std::uint64_t>(pair.frameB) * periodSrc;
            if (b <= newest)
            {
                plan.push_back({moduleFlowKey(cfg.flow, camera, a, b), camera, a, b, now + std::chrono::nanoseconds(pair.last * moving.framePeriodNs)});
            }
        }
    }
    runtime.ahead->plan(std::move(plan));
}

AheadFlow Engine::computeFlow(FlowAhead::Pair const& pair, int channel)
{
    // On the channel's worker, without the engine lock: the rings have their own.
    AheadFlow flow;
    FlowModuleKind module = FlowModuleKind::DisCuda;
    {
        std::lock_guard lock{mutex_};
        if (channel >= 1 && channel <= static_cast<int>(config_.channelList.size()))
        {
            module = config_.channelList[static_cast<std::size_t>(channel - 1)].flow;
        }
    }
    auto const op = flowOperatingPoint(module, config_.preset);
    auto const* ring = ringOf(pair.camera);
    if (ring == nullptr)
    {
        return flow;
    }
    if (gpuPictures(config_))
    {
        auto const a = ring->findNearest(pair.taiA);
        auto const b = ring->findNearest(pair.taiB);
        if (!a || !b || a->taiNs == b->taiNs)
        {
            return flow;
        }
        double gpuSeconds = 0;
        flow.gpu = gpuComputeFlow(a->jpeg.data(), a->jpeg.size(), std::to_string(pair.camera) + ":" + std::to_string(a->taiNs), b->jpeg.data(), b->jpeg.size(),
            std::to_string(pair.camera) + ":" + std::to_string(b->taiNs), op, config_.format.width, config_.format.height, gpuSeconds);
        if (flow.gpu)
        {
            metrics_.observe("frame_gpu_seconds", {{"channel", std::to_string(channel)}, {"stage", "flow"}}, gpuSeconds);
        }
        return flow;
    }
    // No flow without the GPU: interpolation runs only there (deviation 96).
    return flow;
}

void Engine::planDecodes(int channel, SourcePick const& current, MotionMode motion)
{
    // None while black, and none not recorded yet (close to live: those are decoded on the output thread). A
    // locked channel moves at channel 1's speed. Lock held, no reads, no allocation.
    auto const& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    auto const& cfg = config_.channelList[static_cast<std::size_t>(channel - 1)];
    // Both frames of a grain between two (on the CPU for a blend), and both entries of a mix.
    bool const gpu = runtime.pictures->gpu != nullptr;
    auto const source = [&](Scheduler const& scheduler, SourcePick const& pick, MotionMode mode) {
        AheadSource ahead;
        ahead.scheduler = scheduler;
        ahead.current = pick;
        ahead.camera = scheduler.camera;
        ahead.periodNs = sourcePeriod(scheduler.camera);
        ahead.hfrFactor = hfrFactor(scheduler.camera);
        ahead.hfrSnap = config_.hfrSnap;
        ahead.motion = mode;
        // The CPU blends in v210 too (frame B from the worker); its interpolation uses 16-bit frames.
        ahead.withB = gpu || mode == MotionMode::Blend;
        return ahead;
    };
    std::array<AheadSource, 2> sources{};
    int count = 0;
    std::array<AheadFrame, kDecodeAheadNext> next{};
    int nextCount = 0;
    if (runtime.black)
    {
    }
    else if (runtime.mix.active && runtime.mix.done < runtime.mix.videoFrames)
    {
        // A mix (1.8.6): the incoming and the outgoing entry's nearest frames (render's mix), the outgoing one
        // holding at its OUT. On the CPU too: its mix is in v210.
        {
            auto const nearest = [&](Scheduler const& scheduler) {
                return pickSource(std::max<std::int64_t>(0, scheduler.positionNs), 0, scheduler.framePeriodNs, hfrFactor(scheduler.camera), config_.hfrSnap,
                    MotionMode::Repeat);
            };
            auto incoming = source(runtime.scheduler, nearest(runtime.scheduler), MotionMode::Repeat);
            incoming.grains = kDecodeAheadNext;
            sources[static_cast<std::size_t>(count++)] = incoming;
            auto outgoing = source(runtime.mix.scheduler, nearest(runtime.mix.scheduler), MotionMode::Repeat);
            outgoing.untilNs = runtime.mix.outNs;
            sources[static_cast<std::size_t>(count++)] = outgoing;
        }
    }
    else
    {
        Scheduler moving = cfg.lockToFirst && channel > 1 ? channels_[0].scheduler : runtime.scheduler;
        moving.positionNs = runtime.scheduler.positionNs;
        moving.camera = runtime.scheduler.camera;
        if (runtime.liveMode)
        {
            moving.playing = true;
            moving.speed = 1;
            moving.targetSpeed = 1;
            moving.rampLeft = 0;
        }
        auto main = source(moving, current, motion);
        // Before OUT (1.8.6): the next clip's first kDecodeAheadNext frames, from twice that many grains before the
        // longest transition starts (a mix shows the incoming IN on its first grain). The frames after OUT are not
        // shown.
        double const speed = runtime.scheduler.speed;
        auto const position = runtime.scheduler.positionNs;
        auto const transition = runtime.playlistId.empty() ? 0 : runtime.planMaxTransition;
        auto const window = static_cast<double>(transition + 2 * kDecodeAheadNext) * speed * static_cast<double>(runtime.scheduler.framePeriodNs);
        if (runtime.nextStart.valid && !runtime.clipId.empty() && runtime.hasOut && runtime.scheduler.playing && speed >= kMinClipSpeed &&
            position < static_cast<std::int64_t>(runtime.outNs) && static_cast<double>(static_cast<std::int64_t>(runtime.outNs) - position) <= window)
        {
            main.untilNs = runtime.outNs;
            // The next clip from its IN at its speed, as cueClip and the steps after it put it.
            Scheduler start;
            start.framePeriodNs = runtime.scheduler.framePeriodNs;
            start.camera = runtime.nextStart.camera;
            start.positionNs = static_cast<std::int64_t>(runtime.nextStart.inNs);
            start.setTargetSpeed(runtime.nextStart.speed, 0);
            auto const periodNext = sourcePeriod(start.camera);
            for (int grain = 0; grain < 2 * kDecodeAheadNext && nextCount < kDecodeAheadNext; ++grain)
            {
                auto const pick = pickSource(std::max<std::int64_t>(0, start.positionNs), 0, start.framePeriodNs, hfrFactor(start.camera), config_.hfrSnap,
                    MotionMode::Repeat);
                AheadFrame const frame{start.camera, static_cast<std::uint64_t>(std::max<std::int64_t>(0, pick.frameA)) * periodNext};
                if (nextCount == 0 || !(next[static_cast<std::size_t>(nextCount - 1)] == frame))
                {
                    next[static_cast<std::size_t>(nextCount++)] = frame;
                }
                start.playing = true;
                start.step();
            }
        }
        sources[static_cast<std::size_t>(count++)] = main;
    }
    auto plan = planAhead(sources.data(), count, next.data(), nextCount, kDecodeAheadGrains);
    // Only recorded frames.
    int kept = 0;
    for (int i = 0; i < plan.count; ++i)
    {
        auto const& frame = plan.frames[static_cast<std::size_t>(i)];
        auto const* ring = ringOf(frame.camera);
        if (ring != nullptr && frame.taiNs <= ring->newestNs())
        {
            plan.frames[static_cast<std::size_t>(kept++)] = frame;
        }
    }
    runtime.decodeAhead->plan(plan.frames.data(), kept, plan.keep.data(), plan.keepCount);
}

bool Engine::decodeAheadFrame(AheadPictures& pictures, AheadFrame const& frame, int slot, std::uint64_t& storedNs) const
{
    // On the channel's decode worker, without the engine lock: the rings have their own.
    auto const* ring = ringOf(frame.camera);
    if (ring == nullptr)
    {
        return false;
    }
    auto const stored = ring->findNearest(frame.taiNs);
    if (!stored || stored->jpeg.empty())
    {
        return false;
    }
    storedNs = stored->taiNs;
    // The same picture as the frame before it (a repeated source frame of an upload, a still camera): the
    // playout shows it without decoding (1.8.3), so it is not decoded here either.
    if (stored->jpeg == pictures.lastJpeg)
    {
        return false;
    }
    pictures.lastJpeg.assign(stored->jpeg.begin(), stored->jpeg.end());
    int const width = config_.format.width;
    int const height = config_.format.height;
    if (pictures.gpu)
    {
        gpuPrepareThread(GpuPriority::Playout);
        return gpuDecodePicture(*pictures.gpu, slot, stored->jpeg.data(), stored->jpeg.size(), width, height);
    }
    auto& v210 = pictures.v210[static_cast<std::size_t>(slot)];
    v210.resize(v210Size(width, height));
    return decodePictureToV210(stored->jpeg.data(), stored->jpeg.size(), width, height, 0, v210.data());
}

void Engine::countDecodeAhead(int channel, AheadTaker const& taker)
{
    for (std::size_t i = 0; i < taker.asked.size(); ++i)
    {
        if (!taker.asked[i])
        {
            continue;
        }
        auto const& taken = taker.taken[i];
        auto const result = taken.result == DecodeAhead::Result::Hit ? "hit" : taken.result == DecodeAhead::Result::Late ? "late" : "miss";
        metrics_.inc("decode_ahead_frames_total", {{"channel", std::to_string(channel)}, {"result", result}});
        if (taken.planned)
        {
            metrics_.observe("decode_ahead_wait_seconds", {{"channel", std::to_string(channel)}}, std::chrono::duration<double>(taken.waited).count());
        }
    }
}

Engine::ClipEnd Engine::planClipEnd(ChannelRuntime const& runtime, Catalog::Playlist const& list) const
{
    ClipEnd plan;
    // The idle playlist plays every entry on and starts again after the last (SPECIFICATION.md §7).
    if (runtime.idle && !list.id.empty())
    {
        std::vector<bool> present;
        for (auto const& item : list.entries)
        {
            present.push_back(!entryClip(catalog_, item).id.empty());
        }
        int const next = idleNext(present, runtime.playlistIndex);
        if (next >= 0)
        {
            plan.action = EndAction::Next;
            plan.idleNext = true;
            plan.next = next;
            plan.nextClip = entryClip(catalog_, list.entries[static_cast<std::size_t>(next)]);
            plan.autoAdvance = true;
            return plan;
        }
    }
    // The playing entry was removed: the entry now in its place follows, and plays on.
    if (runtime.entryGone && !list.id.empty())
    {
        plan.action = EndAction::Next;
        plan.autoAdvance = true;
        plan.next = nextPlayable(list, runtime.playlistIndex, list.loop);
        if (plan.next >= 0)
        {
            plan.nextClip = entryClip(catalog_, list.entries[static_cast<std::size_t>(plan.next)]);
        }
        return plan;
    }
    // A playlist entry has its own end action and auto-advance.
    PlaylistEntry const* entry = nullptr;
    if (runtime.playlistIndex >= 0 && runtime.playlistIndex < static_cast<int>(list.entries.size()))
    {
        entry = &list.entries[static_cast<std::size_t>(runtime.playlistIndex)];
    }
    auto action = entry != nullptr ? entry->end : EndAction::Freeze;
    if (entry == nullptr)
    {
        auto const clip = catalog_.clip(runtime.clipId);
        action = clip.id.empty() ? runtime.shot.end : clip.end;
    }
    // A looped playlist plays over and over: its last playable entry's freeze or black wraps to the
    // first entry and plays on. An entry's own loop and return-to-live still win (SPECIFICATION §7).
    bool wraps = false;
    if (entry != nullptr && list.loop && (action == EndAction::Freeze || action == EndAction::Black))
    {
        int later = playlistNext(list.entries, runtime.playlistIndex);
        while (later >= 0 && entryClip(catalog_, list.entries[static_cast<std::size_t>(later)]).id.empty())
        {
            later = playlistNext(list.entries, later);
        }
        if (later < 0)
        {
            action = EndAction::Next;
            wraps = true;
        }
    }
    plan.action = action;
    if (action == EndAction::Next && entry != nullptr)
    {
        // The next entry whose clip still exists; auto-advance plays it, otherwise it is cued. A looped
        // playlist starts again at its first.
        plan.autoAdvance = entry->autoAdvance || wraps;
        int next = playlistNext(list.entries, runtime.playlistIndex);
        ClipRef nextClip;
        while (next >= 0 && (nextClip = entryClip(catalog_, list.entries[static_cast<std::size_t>(next)])).id.empty())
        {
            next = playlistNext(list.entries, next);
        }
        if (next < 0 && list.loop)
        {
            next = firstPlayable(catalog_, list, nextClip);
        }
        if (next >= 0)
        {
            plan.next = next;
            plan.nextClip = nextClip;
        }
    }
    return plan;
}

bool Engine::postRolls(int channel, ClipEnd const& plan) const
{
    auto const& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    // Only where the end is a freeze: a clip's or a last entry's freeze (or a `next` with no entry left). Black, loop,
    // a next entry played or cued, return to live, a looped playlist's wrap and the idle playlist keep their end.
    bool const freezes = !plan.idleNext && (plan.action == EndAction::Freeze || (plan.action == EndAction::Next && plan.next < 0));
    if (!freezes || runtime.clipId.empty() || !runtime.hasOut || runtime.liveMode || runtime.black || runtime.scheduler.speed <= 0)
    {
        return false;
    }
    // An idle playlist that would start at the freeze plays instead.
    if (auto const& idleId = config_.channelList[static_cast<std::size_t>(channel - 1)].idlePlaylist; !idleId.empty())
    {
        ClipRef first;
        if (firstPlayable(catalog_, findPlaylist(catalog_, idleId), first) >= 0)
        {
            return false;
        }
    }
    auto const clip = catalog_.clip(runtime.clipId);
    int const camera = runtime.scheduler.camera;
    if (clip.id.empty() || !clip.postRoll || clip.camera == kLibraryCamera || camera == kLibraryCamera)
    {
        return false;
    }
    // The recording goes on after OUT: the frame after it is stored (index only, no read).
    auto const* ring = ringOf(camera);
    if (ring == nullptr)
    {
        return false;
    }
    auto const period = sourcePeriod(camera);
    auto const after = runtime.outNs + period;
    auto const nearest = ring->nearestNs(after);
    return ring->newestNs() > runtime.outNs && nearest > runtime.outNs && nearest - runtime.outNs <= 2 * period;
}

void Engine::setRecordBehind(int camera, int grains)
{
    if (camera >= 1 && camera < static_cast<int>(recordBehindExtra_.size()))
    {
        recordBehindExtra_[static_cast<std::size_t>(camera)].store(std::max(0, grains - 2), std::memory_order_relaxed);
    }
}

std::int64_t Engine::liveDelayFrames(int camera) const
{
    std::int64_t extra = 0;
    if (camera >= 1 && camera < static_cast<int>(recordBehindExtra_.size()))
    {
        extra = recordBehindExtra_[static_cast<std::size_t>(camera)].load(std::memory_order_relaxed);
    }
    return static_cast<std::int64_t>(config_.liveDelayFrames) + extra;
}

bool Engine::clampToLive(ChannelRuntime& runtime, std::uint64_t grainNs) const
{
    auto const period = runtime.scheduler.framePeriodNs;
    if (runtime.liveMode || runtime.scheduler.camera == kLibraryCamera || period <= 0)
    {
        return false;
    }
    if (grainNs == 0)
    {
        if (runtime.grainNs == 0)
        {
            return false;
        }
        grainNs = runtime.grainNs + static_cast<std::uint64_t>(period);
    }
    auto live = static_cast<std::int64_t>(grainNs) - liveDelayFrames(runtime.scheduler.camera) * period;
    // Or the camera's newest stored frame when that is later (a clock behind the recording).
    if (auto const* ring = ringOf(runtime.scheduler.camera); ring != nullptr)
    {
        live = std::max(live, static_cast<std::int64_t>(ring->newestNs()));
    }
    if (runtime.scheduler.positionNs <= live)
    {
        return false;
    }
    runtime.scheduler.positionNs = live;
    return true;
}

void Engine::letGo(ChannelRuntime& runtime)
{
    runtime.mix.active = false;
    runtime.idle = false;
    runtime.black = false;
    runtime.clipId.clear();
    runtime.playlistId.clear();
    runtime.playlistIndex = -1;
    runtime.shot.clipId.clear();
    clearMarks(runtime);
}

void Engine::finishClip(int channel)
{
    // A clip at OUT changes course whatever follows (SPECIFICATION.md §14.6).
    courseChanged(channel);
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    auto const list = runtime.playlistId.empty() ? Catalog::Playlist{} : findPlaylist(catalog_, runtime.playlistId);
    auto const plan = planClipEnd(runtime, list);
    if (postRolls(channel, plan))
    {
        // Post-roll: on through the recording at the same speed, as if the clip had been uncued here.
        logInfo("post_roll", {{"channel", std::to_string(channel)}, {"clip", runtime.clipId}});
        letGo(runtime);
        runtime.scheduler.playing = true;
        runtime.shot.state = ShotState::Playing;
        return;
    }
    if (plan.idleNext)
    {
        runtime.playlistIndex = plan.next;
        cueClip(channel, plan.nextClip, &list.entries[static_cast<std::size_t>(plan.next)]);
        runtime.idle = true;
        runtime.scheduler.playing = true;
        runtime.shot.state = ShotState::Playing;
        return;
    }
    runtime.shot.end = plan.action;
    runtime.shot.finished();
    // The clip or the playlist ends here: the idle playlist plays, else the end action (freeze or black) stays.
    auto const ended = [&](bool black) {
        if (startIdle(channel))
        {
            return;
        }
        runtime.scheduler.playing = false;
        if (black)
        {
            runtime.black = true;
        }
        else
        {
            runtime.scheduler.positionNs = static_cast<std::int64_t>(runtime.outNs);
        }
    };
    if (plan.action == EndAction::Loop)
    {
        // From IN; with IN cleared (clear-in), from the clip's.
        runtime.scheduler.positionNs = static_cast<std::int64_t>(runtime.hasIn ? runtime.inNs : catalog_.clip(runtime.clipId).inNs);
        runtime.scheduler.playing = true;
        runtime.shot.state = ShotState::Playing;
    }
    else if (plan.action == EndAction::Black)
    {
        ended(true);
    }
    else if (plan.action == EndAction::ReturnToLive)
    {
        goLive(runtime);
    }
    else if (plan.action == EndAction::Next && plan.next >= 0)
    {
        runtime.playlistIndex = plan.next;
        cueClip(channel, plan.nextClip, &list.entries[static_cast<std::size_t>(plan.next)]);
        runtime.scheduler.playing = plan.autoAdvance;
        runtime.shot.state = plan.autoAdvance ? ShotState::Playing : ShotState::Cued;
    }
    else
    {
        ended(false);
    }
}

void Engine::readAhead(int channel)
{
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    // Live and black read nothing old: the newest frames are still in the page cache.
    if (runtime.liveMode || runtime.black)
    {
        runtime.readAheadCamera = -1;
        runtime.readAheadNext.clear();
        runtime.nextStart.valid = false;
        return;
    }
    auto const post = [&](int camera, std::uint64_t from, std::uint64_t to) { readAhead_->request({channel, camera, from, to}); };
    // A channel locked to the first moves at channel 1's speed (its position is channel 1's).
    bool const locked = config_.channelList[static_cast<std::size_t>(channel - 1)].lockToFirst && channel > 1;
    double const speed = locked ? channels_[0].scheduler.speed : runtime.scheduler.speed;
    auto const span = static_cast<std::uint64_t>(static_cast<double>(kReadAheadNs) * std::max(1.0, std::fabs(speed)));
    auto const position = static_cast<std::uint64_t>(std::max<std::int64_t>(0, runtime.scheduler.positionNs));
    int const camera = runtime.scheduler.camera;
    // The frames ahead of the position (behind it backwards), read again when half of them are played.
    bool const back = speed < 0;
    std::uint64_t const from = back ? position - std::min(position, span) : position;
    std::uint64_t const to = back ? position : position + span;
    if (camera != runtime.readAheadCamera || position < runtime.readAheadFrom || position > runtime.readAheadTo)
    {
        post(camera, from, to);
        runtime.readAheadCamera = camera;
        runtime.readAheadFrom = from;
        runtime.readAheadTo = to;
    }
    else if (!back && to > runtime.readAheadTo + span / 2)
    {
        post(camera, runtime.readAheadTo, to);
        runtime.readAheadTo = to;
    }
    else if (back && from + span / 2 < runtime.readAheadFrom)
    {
        post(camera, from, runtime.readAheadFrom);
        runtime.readAheadFrom = from;
    }
    // The first frames of the clip after OUT (the next entry, the idle playlist's, a loop's IN), once OUT is near:
    // kReadAheadLeadNs before the playlist's longest transition starts.
    if (runtime.clipId.empty() || !runtime.hasOut || !runtime.scheduler.playing || speed < kMinClipSpeed || position >= runtime.outNs)
    {
        return;
    }
    auto const transition = runtime.playlistId.empty() ? 0 : currentPlaylist(channel).id.empty() ? 0 : runtime.planMaxTransition;
    auto const lead = static_cast<double>(kReadAheadLeadNs) + static_cast<double>(transition) * static_cast<double>(runtime.scheduler.framePeriodNs);
    if (static_cast<double>(runtime.outNs - position) / speed > lead)
    {
        return;
    }
    auto const& idleId = config_.channelList[static_cast<std::size_t>(channel - 1)].idlePlaylist;
    auto const key = runtime.clipId + "#" + runtime.playlistId + "#" + std::to_string(runtime.playlistIndex) + "#" + idleId + "#" +
                     std::to_string(catalogVersion_) + "#" + std::to_string(runtime.outNs);
    if (key == runtime.readAheadNext)
    {
        return;
    }
    runtime.readAheadNext = key;
    runtime.nextStart.valid = false;
    auto const& list = currentPlaylist(channel);
    auto const plan = planClipEnd(runtime, list);
    if (postRolls(channel, plan))
    {
        // Post-roll: the recording after OUT plays on. Its first second is read now; nextStart stays unset, so
        // planDecodes decodes on past OUT as for any other position.
        post(camera, runtime.outNs, runtime.outNs + span);
        return;
    }
    // The clip after OUT: its first second read, its first frames decoded ahead at its speed (planDecodes).
    auto const next = [&](int nextCamera, std::uint64_t inNs, double nextSpeed) {
        post(nextCamera, inNs, inNs + kReadAheadNs);
        runtime.nextStart.valid = true;
        runtime.nextStart.camera = nextCamera;
        runtime.nextStart.inNs = inNs;
        runtime.nextStart.speed = nextSpeed;
    };
    if (plan.idleNext || (plan.action == EndAction::Next && plan.next >= 0))
    {
        next(plan.nextClip.camera, plan.nextClip.inNs,
            plan.next >= 0 && plan.next < static_cast<int>(list.entries.size()) ? list.entries[static_cast<std::size_t>(plan.next)].speed : 1.0);
    }
    else if (plan.action == EndAction::Loop)
    {
        next(camera, runtime.hasIn ? runtime.inNs : catalog_.clip(runtime.clipId).inNs, runtime.scheduler.targetSpeed);
    }
    else if (plan.action != EndAction::ReturnToLive && !idleId.empty())
    {
        ClipRef first;
        auto const idle = findPlaylist(catalog_, idleId);
        if (int const index = firstPlayable(catalog_, idle, first); index >= 0)
        {
            next(first.camera, first.inNs, idle.entries[static_cast<std::size_t>(index)].speed);
        }
    }
}

bool Engine::startIdle(int channel)
{
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    auto const& id = config_.channelList[static_cast<std::size_t>(channel - 1)].idlePlaylist;
    if (id.empty())
    {
        return false;
    }
    auto const list = findPlaylist(catalog_, id);
    ClipRef clip;
    int const first = firstPlayable(catalog_, list, clip);
    if (first < 0)
    {
        return false;
    }
    runtime.playlistId = list.id;
    runtime.playlistIndex = first;
    cueClip(channel, clip, &list.entries[static_cast<std::size_t>(first)]);
    runtime.auxRestart = true;
    runtime.idle = true;
    runtime.scheduler.playing = true;
    runtime.shot.clipId = list.id;
    runtime.shot.state = ShotState::Playing;
    logInfo("idle_playlist", {{"channel", std::to_string(channel)}, {"playlist", list.id}});
    courseChanged(channel);
    return true;
}

void Engine::stop(int channel)
{
    std::lock_guard lock{mutex_};
    // Out of turn (SPECIFICATION.md §14.6): taken after this command, under the same lock.
    courseChanged(channel);
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    if (runtime.idle)
    {
        // The idle playlist is what a stopped channel plays: a paused one plays on.
        runtime.black = false;
        runtime.scheduler.playing = true;
        runtime.shot.state = ShotState::Playing;
        return;
    }
    if (startIdle(channel) || runtime.liveMode)
    {
        return;
    }
    // A transition in progress ends with the stop (no blend held on the output).
    runtime.mix.active = false;
    runtime.scheduler.playing = false;
    runtime.shot.state = ShotState::Ended;
}

void Engine::uncue(int channel)
{
    std::lock_guard lock{mutex_};
    // Out of turn (SPECIFICATION.md §14.6): taken after this command, under the same lock.
    courseChanged(channel);
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    if (runtime.liveMode)
    {
        return;
    }
    letGo(runtime);
    runtime.shot.state = runtime.scheduler.playing ? ShotState::Playing : ShotState::Paused;
}

void Engine::clearMarks(ChannelRuntime& runtime)
{
    // IN and OUT were the clip's: letting go of it lets go of them (an LSM's uncue clears its IN and OUT).
    runtime.hasIn = false;
    runtime.hasOut = false;
    runtime.inNs = 0;
    runtime.outNs = 0;
}

bool Engine::setIdlePlaylist(int channel, std::string const& id, std::string& error)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        error = "unknown channel";
        return false;
    }
    if (!id.empty() && findPlaylist(catalog_, id).id.empty())
    {
        error = "unknown playlist";
        return false;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    config_.channelList[static_cast<std::size_t>(channel - 1)].idlePlaylist = id;
    auto const key = "CH" + std::to_string(channel) + "_IDLE_PLAYLIST";
    if (id.empty())
    {
        settings_.erase(key);
        effective_.erase(key);
        // The playlist plays on as an ordinary one.
        runtime.idle = false;
    }
    else
    {
        settings_[key] = id;
        effective_[key] = id;
        // It takes over only an idle channel: one that plays its idle playlist, or one stopped or
        // ended (frozen or black). A live, scrubbed, playing, cued or paused channel arms it: it
        // starts at the next clip end, stop or playlist end.
        bool const idle = runtime.idle || (!runtime.liveMode && !runtime.scheduler.playing && runtime.shot.state == ShotState::Ended);
        if (idle && !(runtime.idle && runtime.playlistId == id))
        {
            startIdle(channel);
        }
    }
    return saveSettings(error);
}

void Engine::play(int channel)
{
    std::lock_guard lock{mutex_};
    // Out of turn (SPECIFICATION.md §14.6): taken after this command, under the same lock.
    courseChanged(channel);
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    // An ended shot plays again from IN (at OUT it would end again at once).
    (void)reloadEnded(channel);
    runtime.liveMode = false;
    runtime.black = false;
    runtime.scheduler.playing = true;
    runtime.shot.state = ShotState::Playing;
}

void Engine::pause(int channel)
{
    std::lock_guard lock{mutex_};
    // Out of turn (SPECIFICATION.md §14.6): taken after this command, under the same lock.
    courseChanged(channel);
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    runtime.liveMode = false;
    runtime.scheduler.playing = false;
    runtime.shot.state = ShotState::Paused;
}

void Engine::live(int channel)
{
    std::lock_guard lock{mutex_};
    // Out of turn (SPECIFICATION.md §14.6): taken after this command, under the same lock.
    courseChanged(channel);
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    goLive(runtime);
    runtime.shot.state = ShotState::Idle;
}

void Engine::goLive(ChannelRuntime& runtime)
{
    runtime.liveMode = true;
    runtime.black = false;
    runtime.idle = false;
    runtime.mix.active = false;
    runtime.scheduler.playing = false;
    runtime.scheduler.rate = 1.0;
    if (runtime.scheduler.camera == kLibraryCamera)
    {
        runtime.scheduler.camera = 1;
    }
    // Live uncues a loaded clip or playlist, its IN and OUT too. Marks made in the buffer without a clip stay: OUT can
    // still be marked on live.
    if (!runtime.clipId.empty() || !runtime.playlistId.empty())
    {
        clearMarks(runtime);
    }
    runtime.clipId.clear();
    runtime.playlistId.clear();
    runtime.playlistIndex = -1;
    followLive(runtime);
}

void Engine::followLive(ChannelRuntime& runtime) const
{
    auto const period = runtime.scheduler.framePeriodNs;
    if (!runtime.liveMode || period <= 0)
    {
        return;
    }
    if (runtime.grainNs != 0)
    {
        runtime.scheduler.positionNs = static_cast<std::int64_t>(runtime.grainNs) + period - liveDelayFrames(runtime.scheduler.camera) * period;
    }
    else if (auto const* ring = ringOf(runtime.scheduler.camera); ring != nullptr && ring->newestNs() != 0)
    {
        runtime.scheduler.positionNs = static_cast<std::int64_t>(ring->newestNs());
    }
}

bool Engine::protectionFull() const
{
    std::uint64_t budget = 0;
    std::uint64_t protectedBytes = 0;
    for (std::size_t i = 0; i < cameras_.size(); ++i)
    {
        double const fps = static_cast<double>(config_.format.rateNum) / static_cast<double>(config_.format.rateDen) * hfrFactor(static_cast<int>(i + 1));
        budget += static_cast<std::uint64_t>(pictureBytesPerFrameEstimate(config_.format.width, config_.format.height, picturesOf(config_)) * fps * 3600.0 *
                                              config_.cameras[i].bufferHours);
        protectedBytes += cameras_[i].ring.protectedBytes();
    }
    return budget > 0 && (100.0 * static_cast<double>(protectedBytes) / static_cast<double>(budget)) >= config_.protectMaxPct;
}

void Engine::setSpeed(int channel, double speed)
{
    std::lock_guard lock{mutex_};
    // Out of turn (SPECIFICATION.md §14.6): taken after this command, under the same lock.
    courseChanged(channel);
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    followLive(runtime);
    runtime.scheduler.setTargetSpeed(speed, config_.rampFrames);
}

void Engine::scrubFrames(int channel, int frames)
{
    std::lock_guard lock{mutex_};
    // Out of turn (SPECIFICATION.md §14.6): taken after this command, under the same lock.
    courseChanged(channel);
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    followLive(runtime);
    runtime.liveMode = false;
    runtime.scheduler.playing = false;
    runtime.scheduler.scrubFrames(frames);
    clampToLive(runtime);
    leaveCued(runtime);
}

void Engine::scrubSeconds(int channel, double seconds)
{
    std::lock_guard lock{mutex_};
    // Out of turn (SPECIFICATION.md §14.6): taken after this command, under the same lock.
    courseChanged(channel);
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    followLive(runtime);
    runtime.liveMode = false;
    runtime.scheduler.playing = false;
    runtime.scheduler.scrubSeconds(seconds);
    clampToLive(runtime);
    leaveCued(runtime);
}

void Engine::setPosition(int channel, std::uint64_t taiNs)
{
    std::lock_guard lock{mutex_};
    // Out of turn (SPECIFICATION.md §14.6): taken after this command, under the same lock.
    courseChanged(channel);
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    runtime.liveMode = false;
    runtime.scheduler.positionNs = static_cast<std::int64_t>(taiNs);
    clampToLive(runtime);
    leaveCued(runtime);
}

void Engine::markIn(int channel)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    runtime.hasIn = true;
    runtime.inNs = static_cast<std::uint64_t>(std::max<std::int64_t>(0, runtime.scheduler.positionNs));
}

void Engine::markOut(int channel)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    runtime.hasOut = true;
    runtime.outNs = static_cast<std::uint64_t>(std::max<std::int64_t>(0, runtime.scheduler.positionNs));
}

void Engine::clearIn(int channel)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    runtime.hasIn = false;
    runtime.inNs = 0;
}

void Engine::clearOut(int channel)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    runtime.hasOut = false;
    runtime.outNs = 0;
}

void Engine::gotoIn(int channel)
{
    std::lock_guard lock{mutex_};
    // Out of turn (SPECIFICATION.md §14.6): taken after this command, under the same lock.
    courseChanged(channel);
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    if (runtime.hasIn)
    {
        runtime.liveMode = false;
        runtime.scheduler.playing = false;
        runtime.scheduler.positionNs = static_cast<std::int64_t>(runtime.inNs);
        leaveCued(runtime);
    }
}

void Engine::gotoOut(int channel)
{
    std::lock_guard lock{mutex_};
    // Out of turn (SPECIFICATION.md §14.6): taken after this command, under the same lock.
    courseChanged(channel);
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    if (runtime.hasOut)
    {
        runtime.liveMode = false;
        runtime.scheduler.playing = false;
        runtime.scheduler.positionNs = static_cast<std::int64_t>(runtime.outNs);
        leaveCued(runtime);
    }
}

void Engine::setAngle(int channel, int camera)
{
    std::lock_guard lock{mutex_};
    // Out of turn (SPECIFICATION.md §14.6): taken after this command, under the same lock.
    courseChanged(channel);
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return;
    }
    if (camera < 1 || camera > static_cast<int>(cameras_.size()))
    {
        return;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    runtime.scheduler.camera = camera;
    leaveCued(runtime);
    showCamera(runtime);
}

void Engine::leaveCued(ChannelRuntime& runtime)
{
    if (runtime.shot.state == ShotState::Cued)
    {
        runtime.shot.state = ShotState::Paused;
    }
}

void Engine::showCamera(ChannelRuntime& runtime)
{
    if (!runtime.rendered)
    {
        return;
    }
    runtime.renderedCamera = runtime.scheduler.camera;
    // A clip still being rendered ahead shows its source (render) until its frames are there.
    if (runtime.scheduler.camera == kLibraryCamera && !runtime.clipId.empty())
    {
        if (auto const link = renderLinks_.find(runtime.clipId); link != renderLinks_.end())
        {
            runtime.renderedCamera = link->second.sourceCamera;
        }
    }
}

void Engine::setMotion(int channel, MotionMode mode)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(config_.channelList.size()))
    {
        return;
    }
    config_.channelList[static_cast<std::size_t>(channel - 1)].motion = mode;
    // What plays now is the operator's choice, also on a clip with a motion of its own.
    channels_[static_cast<std::size_t>(channel - 1)].clipMotion.reset();
}

MotionMode Engine::motionOf(int channel) const
{
    auto const& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    return runtime.clipMotion && runtime.clipModesFor == runtime.clipId && !runtime.clipId.empty()
               ? *runtime.clipMotion
               : config_.channelList[static_cast<std::size_t>(channel - 1)].motion;
}

AudioMode Engine::audioOf(int channel) const
{
    auto const& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    return runtime.clipAudio && runtime.clipModesFor == runtime.clipId && !runtime.clipId.empty()
               ? *runtime.clipAudio
               : config_.channelList[static_cast<std::size_t>(channel - 1)].audio;
}

void Engine::setFlowModule(int channel, FlowModuleKind module)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(config_.channelList.size()))
    {
        return;
    }
    config_.channelList[static_cast<std::size_t>(channel - 1)].flow = module;
}

OperatingPoint Engine::flowOperatingPoint(FlowModuleKind module, InterpPreset preset) const
{
    auto op = operatingPoint(preset);
    op.bidirectional = config_.bidirectional;
    // NVOF when the channel asks for it and this GPU has it; DIS otherwise (ofa is still DIS).
    op.source = module == FlowModuleKind::Nvof && nvofAvailable() ? OperatingPoint::Source::Nvof : OperatingPoint::Source::Dis;
    return op;
}

void Engine::setAudioMode(int channel, AudioMode mode)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(config_.channelList.size()))
    {
        return;
    }
    config_.channelList[static_cast<std::size_t>(channel - 1)].audio = mode;
    channels_[static_cast<std::size_t>(channel - 1)].clipAudio.reset();
}

void Engine::setTimecodeMode(int channel, TcMode mode)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(config_.channelList.size()))
    {
        return;
    }
    config_.channelList[static_cast<std::size_t>(channel - 1)].timecode = mode;
}

void Engine::setLock(int channel, bool enabled)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(config_.channelList.size()))
    {
        return;
    }
    config_.channelList[static_cast<std::size_t>(channel - 1)].lockToFirst = enabled;
    courseChanged(channel);
}

bool Engine::setPlayOnTally(int channel, bool enabled, std::string& error)
{
    std::lock_guard lock{mutex_};
    if (channel < 1 || channel > static_cast<int>(config_.channelList.size()))
    {
        error = "unknown channel";
        return false;
    }
    config_.channelList[static_cast<std::size_t>(channel - 1)].playOnTally = enabled;
    settings_["CH" + std::to_string(channel) + "_PLAY_ON_TALLY"] = enabled ? "true" : "false";
    effective_["CH" + std::to_string(channel) + "_PLAY_ON_TALLY"] = enabled ? "true" : "false";
    return saveSettings(error);
}

Operators::Control Engine::setControl(int op, std::vector<int> const& channels, std::string& error)
{
    std::lock_guard lock{mutex_};
    auto const result = operators_.setControl(op, channels, error);
    if (result != Operators::Control::Ok)
    {
        return result;
    }
    auto const key = Operators::controlledKey(op);
    settings_[key] = Operators::channelList(channels);
    effective_[key] = settings_[key];
    return saveSettings(error) ? result : Operators::Control::Unsaved;
}

Operators Engine::operators() const
{
    std::lock_guard lock{mutex_};
    return operators_;
}

void Engine::writeOperator(std::ostream& out, Operator const& op) const
{
    auto const list = [](std::vector<int> const& channels) { return "[" + Operators::channelList(channels) + "]"; };
    out << "{\"index\":" << op.index << ",\"label\":" << jsonString(op.label) << ",\"channels\":" << list(op.channels)
        << ",\"controlled\":" << list(op.controlled) << ",\"primary\":" << op.primary();
    // The synced pick (docs/plans/multiview.md §2): every camera at the primary's position at its last grain.
    auto const& primary = channels_[static_cast<std::size_t>(op.primary() - 1)];
    std::uint64_t position = 0;
    auto const tiles = multiviewPickOf(op, position);
    out << ",\"multiview\":{\"enabled\":" << (op.multiview ? "true" : "false") << ",\"follow\":" << op.primary() << ",\"position_ns\":" << position
        << ",\"live\":" << (primary.liveMode ? "true" : "false") << ",\"cameras\":[";
    bool first = true;
    for (auto const& tile : tiles)
    {
        out << (first ? "" : ",") << "{\"camera\":" << tile.camera;
        first = false;
        if (tile.found)
        {
            out << ",\"frame_ns\":" << tile.frameNs << ",\"offset_ns\":" << tile.offsetNs << ",\"tc\":"
                << jsonString(formatTimecode(tile.frameNs, config_.format.rateNum, config_.format.rateDen));
        }
        else
        {
            out << ",\"frame_ns\":null,\"offset_ns\":null,\"tc\":null";
        }
        // The camera's audio at the pick: live its input's meter, else its stored audio at the primary's position
        // (silent while the primary stands still; render).
        if (auto const i = static_cast<std::size_t>(tile.camera - 1); tile.camera >= 1 && i < cameras_.size())
        {
            auto const& camera = cameras_[i];
            out << ",\"audio_peak_db\":"
                << (primary.liveMode                 ? meterJson(camera.meter, camera.meterNs)
                    : i < primary.pickMeters.size() ? meterJson(primary.pickMeters[i], primary.pickMetersNs)
                                                     : meterJson(PeakMeter{}, 0));
        }
        // Every channel showing this camera now, whoever owns it.
        out << ",\"on\":[";
        bool firstOn = true;
        for (std::size_t c = 0; c < channels_.size(); ++c)
        {
            auto const& channel = channels_[c];
            if ((channel.rendered ? channel.renderedCamera : channel.scheduler.camera) == tile.camera)
            {
                out << (firstOn ? "" : ",") << c + 1;
                firstOn = false;
            }
        }
        out << "]}";
    }
    out << "]}}";
}

std::vector<MultiviewTile> Engine::multiviewPickOf(Operator const& op, std::uint64_t& positionNs) const
{
    auto const& primary = channels_[static_cast<std::size_t>(op.primary() - 1)];
    positionNs = primary.rendered ? primary.renderedNs : static_cast<std::uint64_t>(std::max<std::int64_t>(0, primary.scheduler.positionNs));
    int const followed = primary.rendered ? primary.renderedCamera : primary.scheduler.camera;
    std::vector<MultiviewSource> sources;
    for (std::size_t i = 0; i < cameras_.size(); ++i)
    {
        auto const* ring = &cameras_[i].ring;
        sources.push_back({config_.cameras[i].index, sourcePeriod(config_.cameras[i].index), [ring](std::uint64_t ns) { return ring->nearestNs(ns); },
            [ring] { return ring->newestNs(); }});
    }
    // Live, a camera the recorder has not stored the position's frame of yet shows its newest frame of the last few
    // grains; a replay keeps the strict rule.
    auto const slack = primary.liveMode ? kMultiviewLiveSlackFrames * framePeriodNs(config_.format.rateNum, config_.format.rateDen) : 0;
    return multiviewPick(sources, positionNs, followed, static_cast<std::uint64_t>(slack));
}

bool Engine::multiviewState(int op, MultiviewState& state, std::vector<std::shared_ptr<std::vector<std::uint8_t> const>>* pictures) const
{
    std::lock_guard lock{mutex_};
    auto const* found = operators_.find(op);
    if (found == nullptr || found->primary() < 1)
    {
        return false;
    }
    auto const& primary = channels_[static_cast<std::size_t>(found->primary() - 1)];
    // The synced pick, as the status's (writeOperator).
    std::uint64_t position = 0;
    auto const tiles = multiviewPickOf(*found, position);
    state.label = found->label;
    state.follow = found->primary();
    state.followLabel = config_.channelList[static_cast<std::size_t>(found->primary() - 1)].label;
    state.positionNs = position;
    // LIVE, PLAY, PAUSE, CUE, END or BLACK, as its tile shows it.
    auto const stateOf = [](ChannelRuntime const& runtime) {
        return runtime.liveMode                          ? "LIVE"
               : runtime.black                           ? "BLACK"
               : runtime.shot.state == ShotState::Cued  ? "CUE"
               : runtime.shot.state == ShotState::Ended ? "END"
               : runtime.scheduler.playing               ? "PLAY"
                                                         : "PAUSE";
    };
    state.live = primary.liveMode;
    state.state = stateOf(primary);
    state.speed = primary.liveMode ? 1.0 : primary.scheduler.speed;
    state.channels.clear();
    if (pictures != nullptr)
    {
        pictures->resize(found->channels.size());
    }
    auto const pictureBytes = v210Size(config_.format.width, config_.format.height);
    for (std::size_t i = 0; i < found->channels.size(); ++i)
    {
        int const index = found->channels[i];
        auto const& runtime = channels_[static_cast<std::size_t>(index - 1)];
        MultiviewState::Channel channel;
        channel.index = index;
        channel.label = config_.channelList[static_cast<std::size_t>(index - 1)].label;
        channel.state = stateOf(runtime);
        channel.speed = runtime.liveMode ? 1.0 : runtime.scheduler.speed;
        channel.timecode = runtime.timecode;
        channel.tally = runtime.tally.numeric();
        channel.controlled = std::find(found->controlled.begin(), found->controlled.end(), index) != found->controlled.end();
        channel.primary = index == found->primary();
        channel.hasPicture = runtime.lastV210 && runtime.lastV210->size() >= pictureBytes;
        if (pictures != nullptr)
        {
            // A reference: the picture is replaced each grain, never written into.
            (*pictures)[i] = channel.hasPicture ? runtime.lastV210 : nullptr;
        }
        state.channels.push_back(std::move(channel));
    }
    state.cameras.clear();
    for (std::size_t i = 0; i < tiles.size(); ++i)
    {
        auto const& tile = tiles[i];
        MultiviewState::Camera camera;
        camera.index = tile.camera;
        camera.label = config_.cameras[i].label;
        camera.colour = config_.cameras[i].colour;
        camera.found = tile.found;
        camera.frameNs = tile.frameNs;
        if (tile.found)
        {
            camera.timecode = formatTimecode(tile.frameNs, config_.format.rateNum, config_.format.rateDen);
        }
        for (std::size_t c = 0; c < channels_.size(); ++c)
        {
            auto const& channel = channels_[c];
            if ((channel.rendered ? channel.renderedCamera : channel.scheduler.camera) == tile.camera)
            {
                camera.on.push_back({static_cast<int>(c) + 1, config_.channelList[c].label, channel.tally.numeric() == 1});
            }
        }
        state.cameras.push_back(std::move(camera));
    }
    return true;
}

std::optional<StoredFrame> Engine::previewStoredFrame(int camera, std::uint64_t frameNs, bool* unread) const
{
    FrameRing const* ring = nullptr;
    {
        std::lock_guard lock{mutex_};
        ring = ringOf(camera);
    }
    // The ring has its own lock; the read runs without the engine lock.
    if (ring == nullptr)
    {
        return std::nullopt;
    }
    if (unread == nullptr)
    {
        return ring->findNearest(frameNs);
    }
    auto stored = ring->findNearestCached(frameNs, *unread);
    previewReadAhead(camera, frameNs, *unread);
    return stored;
}

void Engine::previewReadAhead(int camera, std::uint64_t frameNs, bool unread) const
{
    if (camera < 1 || camera > static_cast<int>(cameras_.size()) || !readAhead_)
    {
        return;
    }
    auto const now = std::chrono::steady_clock::now();
    std::uint64_t from = 0;
    std::uint64_t to = 0;
    {
        std::lock_guard lock{previewAheadMutex_};
        if (previewAhead_.size() < cameras_.size())
        {
            previewAhead_.resize(cameras_.size());
        }
        auto& ahead = previewAhead_[static_cast<std::size_t>(camera - 1)];
        // The direction the previews move in: backwards when this frame is before the last one asked for.
        bool const back = ahead.lastNs != 0 && frameNs < ahead.lastNs;
        ahead.lastNs = frameNs;
        bool const outside = ahead.toNs == 0 || frameNs < ahead.fromNs || frameNs > ahead.toNs;
        bool const half = back ? frameNs < ahead.fromNs + kPreviewReadAheadNs / 2 : frameNs + kPreviewReadAheadNs / 2 > ahead.toNs;
        // Not read although asked for: again, at most every 500 ms (it may have been dropped from the queue).
        bool const again = unread && now - ahead.askedAt >= std::chrono::milliseconds(500);
        if (!outside && !half && !again)
        {
            return;
        }
        from = back ? frameNs - std::min(frameNs, kPreviewReadAheadNs) : frameNs;
        to = back ? frameNs : frameNs + kPreviewReadAheadNs;
        ahead.fromNs = from;
        ahead.toNs = to;
        ahead.askedAt = now;
    }
    // Channel 0: the previews.
    readAhead_->request({0, camera, from, to, false, {}, ReadAhead::Priority::Preview});
}

bool Engine::decodeStoredFrame(int camera, std::uint64_t frameNs, int minWidth, Frame10& frame, bool* unread) const
{
    // The decode runs without the engine lock.
    auto const stored = previewStoredFrame(camera, frameNs, unread);
    return stored && !stored->jpeg.empty() && decodePicturePreview(stored->jpeg.data(), stored->jpeg.size(), minWidth, frame);
}

bool Engine::storedPicture(int camera, std::uint64_t frameNs, std::vector<std::uint8_t>& bytes, bool* unread) const
{
    auto stored = previewStoredFrame(camera, frameNs, unread);
    if (!stored || stored->jpeg.empty())
    {
        return false;
    }
    bytes = std::move(stored->jpeg);
    return true;
}

void Engine::keepMultiviewPicture(int op, std::shared_ptr<std::vector<std::uint8_t> const> v210)
{
    std::lock_guard lock{multiviewMutex_};
    multiviewPictures_[op] = std::move(v210);
}

std::vector<std::uint8_t> Engine::multiviewPreviewJpeg(int op) const
{
    auto const key = "multiview:" + std::to_string(op);
    if (auto cached = recentPreview(key, std::chrono::milliseconds(150)); !cached.empty())
    {
        return cached;
    }
    {
        std::lock_guard lock{mutex_};
        auto const* found = operators_.find(op);
        if (found == nullptr || !found->multiview)
        {
            return {};
        }
    }
    std::shared_ptr<std::vector<std::uint8_t> const> picture;
    {
        std::lock_guard lock{multiviewMutex_};
        auto const it = multiviewPictures_.find(op);
        if (it != multiviewPictures_.end())
        {
            picture = it->second;
        }
    }
    // The composer never writes into a picture it handed over: it is read here without a lock.
    if (!picture || picture->size() < v210Size(config_.format.width, config_.format.height))
    {
        return {};
    }
    auto jpeg = encodeJpeg422(sampleV210(picture->data(), config_.format.width, config_.format.height, 1280), kPreviewQuality);
    keepPreview(key, jpeg);
    return jpeg;
}

bool Engine::saveSettings(std::string& error) const
{
    return writeConfigFile(config_.stateDir + "/config.json", settings_, error);
}

bool Engine::playOnTally(int channel, char const* path, char const* key, std::string const& value)
{
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    auto const& cfg = config_.channelList[static_cast<std::size_t>(channel - 1)];
    auto const shot = runtime.shot.state;
    if (!cfg.playOnTally || runtime.liveMode || (shot != ShotState::Cued && shot != ShotState::Paused))
    {
        return false;
    }
    play(channel);
    runtime.tallyPlayNs = taiNowNs();
    metrics_.inc("tally_plays_total", {{"channel", std::to_string(channel)}, {"path", path}});
    logInfo("tally_play", {{"channel", std::to_string(channel)}, {"label", cfg.label}, {"path", path}, {key, value}, {"shot", shotStateName(shot)},
                              {"clip", runtime.shot.clipId}});
    return true;
}

void Engine::applyTallyInput(bool camera, int index, TallyKind kind, bool value, TallyLink link, std::int64_t originNs, std::int64_t creationNs)
{
    if (link == TallyLink::Ok && creationNs > 0)
    {
        auto const now = static_cast<std::int64_t>(taiNowNs());
        metrics_.observe("tally_latency_seconds", {}, static_cast<double>(std::max<std::int64_t>(0, now - creationNs)) / 1e9);
    }
    bool played = false;
    {
        std::lock_guard lock{mutex_};
        if (camera)
        {
            for (std::size_t i = 0; i < config_.cameras.size(); ++i)
            {
                if (config_.cameras[i].index == index && i < cameras_.size())
                {
                    cameras_[i].tally.applyIs07(kind, value, link);
                }
            }
            return;
        }
        if (index < 1 || index > static_cast<int>(channels_.size()))
        {
            return;
        }
        auto& runtime = channels_[static_cast<std::size_t>(index - 1)];
        auto const was = runtime.tally.link() + "/" + runtime.tally.path();
        if (runtime.tally.applyIs07(kind, value, link))
        {
            played = playOnTally(index, "is07", "origin_ns", std::to_string(originNs));
        }
        if (auto const now = runtime.tally.link() + "/" + runtime.tally.path(); now != was)
        {
            logInfo("tally_link", {{"channel", std::to_string(index)}, {"link", runtime.tally.link()}, {"path", runtime.tally.path()},
                                      {"was", was}});
        }
    }
    if (played && bufferReady_)
    {
        planFlows();
    }
}

std::string Engine::createClip(int channel, std::string const& name, bool allAngles, bool force, std::string& error, std::string const& colour,
    std::string const& tags, std::vector<int> const& angles, bool postRoll, std::vector<std::string>* made)
{
    std::lock_guard lock{mutex_};
    error.clear();
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        error = "unknown channel";
        return {};
    }
    auto const& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    if (!runtime.hasIn || !runtime.hasOut || runtime.outNs <= runtime.inNs)
    {
        error = "mark IN and OUT first";
        return {};
    }
    if (!force && protectionFull())
    {
        error = "protected ranges exceed " + std::to_string(config_.protectMaxPct) + "% of storage; export or delete clips, or pass force";
        return {};
    }
    // All angles, the chosen angles (each once, in order), or the channel's camera.
    std::vector<int> cameras;
    if (allAngles)
    {
        for (int camera = 1; camera <= static_cast<int>(cameras_.size()); ++camera)
        {
            cameras.push_back(camera);
        }
    }
    else if (!angles.empty())
    {
        for (int const camera : angles)
        {
            if (camera < 1 || camera > static_cast<int>(cameras_.size()))
            {
                error = "unknown camera " + std::to_string(camera);
                return {};
            }
            if (std::find(cameras.begin(), cameras.end(), camera) == cameras.end())
            {
                cameras.push_back(camera);
            }
        }
    }
    else
    {
        cameras.push_back(runtime.scheduler.camera);
    }
    bool const grouped = allAngles || !angles.empty();
    auto const group = "group-" + std::to_string(clipSerial_);
    std::string first;
    for (int const camera : cameras)
    {
        // Null for kLibraryCamera: a clip marked while an upload plays.
        auto const* cameraCfg = camera >= 1 && camera <= static_cast<int>(config_.cameras.size()) ? &config_.cameras[static_cast<std::size_t>(camera - 1)] : nullptr;
        ClipRef clip;
        clip.id = "clip-" + std::to_string(clipSerial_++);
        clip.name = name.empty() ? clip.id : name;
        if (grouped && cameraCfg != nullptr)
        {
            clip.name += " " + cameraCfg->label;
        }
        clip.camera = camera;
        clip.inNs = runtime.inNs;
        clip.outNs = runtime.outNs;
        // The speed the operator set (a ramp only runs while playing). A clip plays forward:
        // from a paused (0) or reverse setting it plays at 100 %.
        double const speed = runtime.scheduler.targetSpeed;
        clip.speed = speed >= kMinClipSpeed && speed <= kMaxClipSpeed ? speed : 1.0;
        // No motion or audio of its own: it plays with the modes of the channel it is on.
        if (!colour.empty())
        {
            clip.colour = colour;
        }
        else if (cameraCfg != nullptr)
        {
            clip.colour = cameraCfg->colour;
        }
        clip.tags = tags;
        clip.end = EndAction::Freeze;
        clip.postRoll = postRoll;
        clip.groupId = grouped ? group : "";
        catalog_.upsertClip(clip);
        ++catalogVersion_;
        if (auto* ring = ringOf(camera))
        {
            ring->protect(clip.inNs, clip.outNs);
        }
        if (first.empty())
        {
            first = clip.id;
        }
        if (made != nullptr)
        {
            made->push_back(clip.id);
        }
    }
    return first;
}

ClipEdit Engine::updateClip(ClipRef clip, bool force)
{
    std::lock_guard lock{mutex_};
    auto const existing = clip.id.empty() ? ClipRef{} : catalog_.clip(clip.id);
    if (existing.id.empty())
    {
        return ClipEdit::Unknown;
    }
    if (clip.name.empty())
    {
        clip.name = existing.name;
    }
    bool const moved = existing.camera != clip.camera || existing.inNs != clip.inNs || existing.outNs != clip.outNs;
    if (moved)
    {
        // A new IN or OUT needs a recorded frame within one frame period and lands on it (an
        // index lookup, no read): no range outside the buffer that retention could never free.
        auto const* ring = ringOf(clip.camera);
        auto const period = sourcePeriod(clip.camera);
        auto const snap = [&](std::uint64_t& ns) {
            auto const nearest = ring != nullptr ? ring->nearestNs(ns) : 0;
            if (nearest == 0 || (nearest > ns ? nearest - ns : ns - nearest) > period)
            {
                return false;
            }
            ns = nearest;
            return true;
        };
        if ((clip.inNs != existing.inNs && !snap(clip.inNs)) || (clip.outNs != existing.outNs && !snap(clip.outNs)))
        {
            return ClipEdit::NoFrame;
        }
        if (clip.outNs < clip.inNs)
        {
            return ClipEdit::OutBeforeIn;
        }
        bool const grows = existing.camera != clip.camera || clip.inNs < existing.inNs || clip.outNs > existing.outNs;
        if (grows && holdsRange(existing) && !force && protectionFull())
        {
            return ClipEdit::OverCap;
        }
    }
    catalog_.upsertClip(clip);
    ++catalogVersion_;
    if (moved && holdsRange(existing))
    {
        // The new range first: frames both ranges share stay protected throughout.
        if (auto* ring = ringOf(clip.camera))
        {
            ring->protect(clip.inNs, clip.outNs);
        }
        if (auto* ring = ringOf(existing.camera))
        {
            ring->unprotect(existing.inNs, existing.outNs);
        }
    }
    return ClipEdit::Ok;
}

bool Engine::deleteClip(std::string const& id)
{
    std::lock_guard lock{mutex_};
    auto clip = catalog_.clip(id);
    if (clip.id.empty())
    {
        return false;
    }
    catalog_.deleteClip(id);
    ++catalogVersion_;
    // A consolidated clip released its range already; releasing it again could remove
    // another clip's identical range.
    auto* ring = holdsRange(clip) ? ringOf(clip.camera) : nullptr;
    if (ring != nullptr)
    {
        ring->unprotect(clip.inNs, clip.outNs);
        // Camera rings drop expired segments when they rotate; the library ring only when asked (files: not under
        // the engine lock).
        pendingRetention_.push_back(ring);
    }
    return true;
}

void Engine::enforcePendingRetention()
{
    std::vector<FrameRing*> rings;
    {
        std::lock_guard lock{mutex_};
        rings.swap(pendingRetention_);
    }
    std::sort(rings.begin(), rings.end());
    rings.erase(std::unique(rings.begin(), rings.end()), rings.end());
    for (auto* ring : rings)
    {
        if (retentionObserver_)
        {
            retentionObserver_();
        }
        ring->enforceRetention();
    }
}

std::string Engine::copyClip(std::string const& id, std::string const& name)
{
    std::lock_guard lock{mutex_};
    auto clip = catalog_.clip(id);
    if (clip.id.empty())
    {
        return {};
    }
    clip.name = name.empty() ? clip.name + " (copy)" : name;
    clip.id = "clip-" + std::to_string(clipSerial_++);
    clip.groupId.clear();
    // A copy is a plain clip, not a render: the restart clean-up never removes it.
    clip.renderState.clear();
    catalog_.upsertClip(clip);
    ++catalogVersion_;
    // The same frames: one more protected range over them, so deleting either clip keeps the other's.
    if (holdsRange(clip))
    {
        if (auto* ring = ringOf(clip.camera))
        {
            ring->protect(clip.inNs, clip.outNs);
        }
    }
    return clip.id;
}

namespace
{
// Before 1.8.7-lm.16: the list as an array of names, the colours by lower-case name.
constexpr char const* kTagListKey = "tag_list";
constexpr char const* kTagColoursKey = "tag_colours";

std::vector<std::string> storedTagList(Catalog const& catalog)
{
    auto const text = catalog.state(kTagListKey);
    Json doc;
    std::vector<std::string> tags;
    std::string ignored;
    if (text.empty() || !parseJson(text, doc) || !readTagList(doc, tags, ignored))
    {
        return defaultTagList();
    }
    return tags;
}

TagColours storedTagColours(Catalog const& catalog)
{
    auto const text = catalog.state(kTagColoursKey);
    Json doc;
    if (text.empty() || !parseJson(text, doc))
    {
        return {};
    }
    return readTagColours(doc);
}

// The tag list with ids (1.8.7-lm.16, SPECIFICATION.md §14.1): [{"id","name","colour"}] in list order.
constexpr char const* kTagsKey = "tags";

std::string tagsJson(std::vector<Engine::Tag> const& tags)
{
    std::string out = "[";
    for (auto const& tag : tags)
    {
        out += (out.size() > 1 ? "," : "") + std::string("{\"id\":") + jsonString(tag.id) + ",\"name\":" + jsonString(tag.name) + ",\"colour\":" + jsonString(tag.colour) + "}";
    }
    return out + "]";
}

// The serial of "tag-<n>" (0: not one).
std::uint64_t tagSerial(std::string const& id)
{
    if (id.rfind("tag-", 0) != 0 || id.size() <= 4 || id.find_first_not_of("0123456789", 4) != std::string::npos)
    {
        return 0;
    }
    return std::strtoull(id.c_str() + 4, nullptr, 10);
}

std::vector<std::string> splitIds(std::string const& ids)
{
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start < ids.size())
    {
        auto const end = std::min(ids.find(',', start), ids.size());
        auto id = ids.substr(start, end - start);
        while (!id.empty() && id.front() == ' ')
        {
            id.erase(id.begin());
        }
        while (!id.empty() && id.back() == ' ')
        {
            id.pop_back();
        }
        if (!id.empty())
        {
            out.push_back(std::move(id));
        }
        start = end + 1;
    }
    return out;
}

std::string joinIds(std::vector<std::string> const& ids)
{
    std::string out;
    for (auto const& id : ids)
    {
        out += (out.empty() ? "" : ",") + id;
    }
    return out;
}
} // namespace

std::vector<Engine::Tag> const& Engine::storedTags() const
{
    // Kept parsed until the catalog writes the list again.
    auto const version = catalog_.stateVersion(kTagsKey);
    if (tagsCached_ && version == tagsVersion_)
    {
        return tagsCache_;
    }
    tagsCached_ = true;
    tagsVersion_ = version;
    auto& out = tagsCache_;
    out.clear();
    Json doc;
    if (!parseJson(catalog_.state(kTagsKey), doc) || doc.kind != Json::Kind::Array)
    {
        return out;
    }
    for (auto const& item : doc.items)
    {
        auto const text = [&](char const* key) {
            auto const* field = item.get(key);
            return field != nullptr ? jsonText(*field).value_or("") : std::string{};
        };
        Tag tag{text("id"), text("name"), text("colour")};
        if (!tag.id.empty() && !tag.name.empty())
        {
            out.push_back(std::move(tag));
        }
    }
    return out;
}

void Engine::storeTags(std::vector<Tag> const& tags)
{
    catalog_.setState(kTagsKey, tagsJson(tags));
    ++catalogVersion_;
}

std::string Engine::newTagId(std::vector<Tag> const& tags)
{
    std::uint64_t highest = 0;
    for (auto const& tag : tags)
    {
        highest = std::max(highest, tagSerial(tag.id));
    }
    return catalog_.nextTagId(highest + 1);
}

void Engine::migrateTags()
{
    if (!catalog_.state(kTagsKey).empty())
    {
        return;
    }
    // The first start of 1.8.7-lm.16 (SPECIFICATION.md §14.1): the list's tags get ids in list order; a clip's tag not
    // on the list (without case) joins it at the end, in the order the clips are stored; each clip's names become
    // ids (a name twice on a clip: once); the colours kept by lower-case name go to their tags. One transaction: a
    // crash or a failed write leaves the names (the next start migrates them), never ids without their list. A
    // tag of a clip longer than a new one may be (40 characters) is kept as it is.
    Catalog::Transaction transaction(catalog_);
    std::vector<Tag> tags;
    auto const find = [&](std::string const& name) {
        return std::find_if(tags.begin(), tags.end(), [&](Tag const& t) { return sameTag(t.name, name); });
    };
    auto const add = [&](std::string const& name) {
        auto it = find(name);
        if (it == tags.end())
        {
            tags.push_back({newTagId(tags), name, {}});
            it = tags.end() - 1;
        }
        return it->id;
    };
    for (auto const& name : storedTagList(catalog_))
    {
        add(name);
    }
    auto clips = catalog_.clips(true);
    for (auto& clip : clips)
    {
        std::vector<std::string> ids;
        for (auto const& tag : splitTags(clip.tags))
        {
            auto const id = add(tag);
            if (std::find(ids.begin(), ids.end(), id) == ids.end())
            {
                ids.push_back(id);
            }
        }
        auto const joined = joinIds(ids);
        if (joined != clip.tags)
        {
            clip.tags = joined;
            catalog_.upsertClip(clip);
        }
    }
    auto const colours = storedTagColours(catalog_);
    for (auto& tag : tags)
    {
        tag.colour = colourOf(colours, tag.name);
    }
    storeTags(tags);
    transaction.commit();
    logInfo("tags_migrated", {{"tags", std::to_string(tags.size())}, {"clips", std::to_string(clips.size())}});
}

std::vector<Engine::Tag> Engine::tags() const
{
    std::lock_guard lock{mutex_};
    return storedTags();
}

std::string Engine::tagIdsFor(std::string const& names)
{
    std::lock_guard lock{mutex_};
    auto tags = storedTags();
    bool made = false;
    std::vector<std::string> ids;
    for (auto const& raw : splitTags(names))
    {
        // splitTags trims; a name of a tag that is there finds it whatever its length.
        auto it = std::find_if(tags.begin(), tags.end(), [&](Tag const& t) { return sameTag(t.name, raw); });
        auto const name = it != tags.end() ? raw : cleanTag(raw);
        if (name.empty())
        {
            continue;
        }
        if (it == tags.end())
        {
            tags.push_back({newTagId(tags), name, {}});
            it = tags.end() - 1;
            made = true;
        }
        if (std::find(ids.begin(), ids.end(), it->id) == ids.end())
        {
            ids.push_back(it->id);
        }
    }
    if (made)
    {
        storeTags(tags);
    }
    return joinIds(ids);
}

std::vector<ClipRef> Engine::clips() const
{
    std::lock_guard lock{mutex_};
    return catalog_.clips();
}

ClipRef Engine::clip(std::string const& id) const
{
    std::lock_guard lock{mutex_};
    return catalog_.clip(id);
}

void Engine::cueClip(int channel, ClipRef const& clip, PlaylistEntry const* entry)
{
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    runtime.liveMode = false;
    runtime.black = false;
    runtime.idle = false;
    runtime.mix.active = false;
    runtime.ownAudio = entry == nullptr || entry->ownAudio;
    runtime.entryGone = false;
    runtime.clipId = clip.id;
    runtime.hasIn = true;
    runtime.hasOut = true;
    runtime.inNs = clip.inNs;
    runtime.outNs = clip.outNs;
    runtime.scheduler.camera = clip.camera;
    showCamera(runtime);
    // A clip rendered ahead in slow motion is stepped through faster: the operator's speeds stay real time.
    runtime.scheduler.rate = clip.timeScale > 0 && clip.timeScale < 1 ? 1.0 / clip.timeScale : 1.0;
    runtime.scheduler.positionNs = static_cast<std::int64_t>(clip.inNs);
    runtime.scheduler.setTargetSpeed(entry != nullptr ? entry->speed : clip.speed, 0);
    runtime.scheduler.playing = false;
    runtime.shot.end = entry != nullptr ? entry->end : clip.end;
    // The cued frame, and the first one a play steps to (a cue that plays at once shows that one), are decoded on
    // the worker from now, not on the next grain's output thread (1.8.6); the next grain's plan keeps them.
    std::array<AheadFrame, 2> cued{};
    int count = 0;
    auto const periodSrc = sourcePeriod(clip.camera);
    auto const* ring = ringOf(clip.camera);
    for (auto const positionNs : {static_cast<std::int64_t>(clip.inNs),
             static_cast<std::int64_t>(clip.inNs) +
                 static_cast<std::int64_t>(std::llround(runtime.scheduler.targetSpeed * runtime.scheduler.rate * static_cast<double>(runtime.scheduler.framePeriodNs)))})
    {
        auto const pick = pickSource(std::max<std::int64_t>(0, positionNs), 0, runtime.scheduler.framePeriodNs, hfrFactor(clip.camera), config_.hfrSnap,
            MotionMode::Repeat);
        AheadFrame const frame{clip.camera, static_cast<std::uint64_t>(std::max<std::int64_t>(0, pick.frameA)) * periodSrc};
        if (ring != nullptr && frame.taiNs <= ring->newestNs() && (count == 0 || !(cued[0] == frame)))
        {
            cued[static_cast<std::size_t>(count++)] = frame;
        }
    }
    runtime.decodeAhead->plan(cued.data(), count);
    // A clip's own motion and audio apply while it is on the channel; the channel's modes stay as they are (they
    // were overwritten until 1.8.7-lm.4, so an upload left its channel interpolating).
    bool ok = false;
    runtime.clipModesFor = clip.id;
    runtime.clipMotion.reset();
    runtime.clipAudio.reset();
    if (auto const motion = parseMotion(clip.motion, &ok); !clip.motion.empty() && ok)
    {
        runtime.clipMotion = motion;
    }
    if (auto const audio = parseAudioMode(clip.audio, &ok); !clip.audio.empty() && ok)
    {
        runtime.clipAudio = audio;
    }
}

std::string Engine::createPlaylist(std::string const& name, std::vector<PlaylistEntry> const& entries, bool loop, AuxTrack const& aux)
{
    std::lock_guard lock{mutex_};
    Catalog::Playlist playlist;
    playlist.id = "playlist-" + std::to_string(clipSerial_++);
    playlist.name = name.empty() ? playlist.id : name;
    playlist.entries = entries;
    // Every entry of a new playlist is new: the catalog gives each an id never used before.
    for (auto& entry : playlist.entries)
    {
        entry.id.clear();
    }
    playlist.loop = loop;
    playlist.aux = aux;
    catalog_.upsertPlaylist(playlist);
    ++catalogVersion_;
    return playlist.id;
}

bool Engine::updatePlaylist(Catalog::Playlist const& playlist)
{
    std::lock_guard lock{mutex_};
    auto const before = findPlaylist(catalog_, playlist.id);
    if (before.id.empty())
    {
        return false;
    }
    auto stored = playlist;
    if (stored.name.empty())
    {
        stored.name = stored.id;
    }
    // Entry ids (SPECIFICATION.md §14.1): an entry keeps the id it names when the playlist has it (once); one without
    // one is new and the catalog gives it a new id.
    std::set<std::string> taken;
    for (auto& entry : stored.entries)
    {
        bool const known = !entry.id.empty() && taken.count(entry.id) == 0 &&
                           std::any_of(before.entries.begin(), before.entries.end(), [&](PlaylistEntry const& old) { return old.id == entry.id; });
        if (known)
        {
            taken.insert(entry.id);
        }
        else
        {
            entry.id.clear();
        }
    }
    catalog_.upsertPlaylist(stored);
    ++catalogVersion_;
    // A channel playing the playlist stays on its entry (by its id); one whose entry went keeps the entry that followed.
    int const size = static_cast<int>(stored.entries.size());
    for (auto& runtime : channels_)
    {
        if (runtime.playlistId != stored.id)
        {
            continue;
        }
        std::string const entryId = !runtime.entryGone && runtime.playlistIndex >= 0 && runtime.playlistIndex < static_cast<int>(before.entries.size())
                                        ? before.entries[static_cast<std::size_t>(runtime.playlistIndex)].id
                                        : std::string{};
        int best = -1;
        for (int i = 0; i < size && !entryId.empty(); ++i)
        {
            if (stored.entries[static_cast<std::size_t>(i)].id == entryId)
            {
                best = i;
            }
        }
        // The entry of `before` that follows position `from` and is still in the playlist (by id); empty: none.
        auto const followingFrom = [&](int from) {
            for (int i = std::max(from, -1) + 1; i < static_cast<int>(before.entries.size()); ++i)
            {
                auto const& id = before.entries[static_cast<std::size_t>(i)].id;
                if (std::any_of(stored.entries.begin(), stored.entries.end(), [&](PlaylistEntry const& e) { return !id.empty() && e.id == id; }))
                {
                    return id;
                }
            }
            return std::string{};
        };
        auto const indexOf = [&](std::string const& id) {
            for (int i = 0; i < size; ++i)
            {
                if (!id.empty() && stored.entries[static_cast<std::size_t>(i)].id == id)
                {
                    return i;
                }
            }
            return -1;
        };
        if (best >= 0)
        {
            runtime.playlistIndex = best;
            runtime.entryGone = false;
        }
        else if (size == 0)
        {
            runtime.playlistIndex = -1;
            runtime.playlistId.clear();
            runtime.entryGone = false;
            leaveCued(runtime);
        }
        else
        {
            // The playing entry was removed: it plays on to its OUT, then the entry that followed it (kept by its id
            // through inserts and moves; when that goes too, the one after it). The channel keeps its clip, position
            // and shot; a cued one is paused (SPECIFICATION.md §14.9: it has no entry to cue again).
            if (!runtime.entryGone)
            {
                runtime.entryGone = true;
                runtime.goneNext = followingFrom(runtime.playlistIndex);
                leaveCued(runtime);
            }
            else if (!runtime.goneNext.empty() && indexOf(runtime.goneNext) < 0)
            {
                int at = -1;
                for (int i = 0; i < static_cast<int>(before.entries.size()); ++i)
                {
                    at = before.entries[static_cast<std::size_t>(i)].id == runtime.goneNext ? i : at;
                }
                runtime.goneNext = at >= 0 ? followingFrom(at) : std::string{};
            }
            int const next = indexOf(runtime.goneNext);
            runtime.playlistIndex = next >= 0 ? next - 1 : size - 1;
        }
    }
    return true;
}

bool Engine::deletePlaylist(std::string const& id)
{
    std::lock_guard lock{mutex_};
    if (findPlaylist(catalog_, id).id.empty())
    {
        return false;
    }
    catalog_.deletePlaylist(id);
    ++catalogVersion_;
    // A channel whose idle playlist it was has none any more.
    bool changed = false;
    for (std::size_t i = 0; i < channels_.size(); ++i)
    {
        auto& cfg = config_.channelList[i];
        if (cfg.idlePlaylist == id)
        {
            cfg.idlePlaylist.clear();
            settings_.erase("CH" + std::to_string(i + 1) + "_IDLE_PLAYLIST");
            effective_.erase("CH" + std::to_string(i + 1) + "_IDLE_PLAYLIST");
            changed = true;
        }
        if (channels_[i].playlistId == id)
        {
            channels_[i].idle = false;
        }
    }
    std::string problem;
    if (changed && !saveSettings(problem))
    {
        logWarn("settings_not_saved", {{"error", problem}});
    }
    return true;
}

std::vector<Catalog::Playlist> Engine::playlists() const
{
    std::lock_guard lock{mutex_};
    return catalog_.playlists();
}

Catalog::Playlist Engine::playlist(std::string const& id) const
{
    std::lock_guard lock{mutex_};
    return findPlaylist(catalog_, id);
}

bool Engine::playPlaylist(int channel, std::string const& id, bool play, int from)
{
    std::lock_guard lock{mutex_};
    // Out of turn (SPECIFICATION.md §14.6): taken after this command, under the same lock.
    courseChanged(channel);
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        return false;
    }
    auto const list = findPlaylist(catalog_, id);
    ClipRef clip;
    int first = -1;
    if (from >= 0)
    {
        if (from >= static_cast<int>(list.entries.size()))
        {
            return false;
        }
        clip = catalog_.clip(list.entries[static_cast<std::size_t>(from)].clipId);
        first = clip.id.empty() ? -1 : from;
    }
    else
    {
        first = firstPlayable(catalog_, list, clip);
    }
    if (first < 0)
    {
        return false;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    runtime.playlistId = id;
    runtime.playlistIndex = first;
    cueClip(channel, clip, &list.entries[static_cast<std::size_t>(first)]);
    runtime.auxRestart = true;
    runtime.scheduler.playing = play;
    runtime.shot.clipId = id;
    runtime.shot.state = play ? ShotState::Playing : ShotState::Cued;
    return true;
}

int Engine::nextPlayable(Catalog::Playlist const& list, int index, bool wrap) const
{
    int const size = static_cast<int>(list.entries.size());
    for (int step = 1; step <= size; ++step)
    {
        int const i = index + step;
        if (i >= size && !wrap)
        {
            return -1;
        }
        int const at = ((i % size) + size) % size;
        if (!entryClip(catalog_, list.entries[static_cast<std::size_t>(at)]).id.empty())
        {
            return at;
        }
    }
    return -1;
}

bool Engine::nextEntry(int channel, std::string& error)
{
    std::lock_guard lock{mutex_};
    // Out of turn (SPECIFICATION.md §14.6): taken after this command, under the same lock.
    courseChanged(channel);
    if (channel < 1 || channel > static_cast<int>(channels_.size()))
    {
        error = "unknown channel";
        return false;
    }
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    auto const list = runtime.liveMode || runtime.playlistId.empty() ? Catalog::Playlist{} : findPlaylist(catalog_, runtime.playlistId);
    if (list.id.empty())
    {
        error = "the channel is not on a playlist";
        return false;
    }
    int const next = nextPlayable(list, runtime.playlistIndex, list.loop || runtime.idle);
    if (next < 0)
    {
        error = "no entry after this one";
        return false;
    }
    bool const playing = runtime.scheduler.playing;
    bool const idle = runtime.idle;
    auto const& entry = list.entries[static_cast<std::size_t>(next)];
    runtime.playlistIndex = next;
    cueClip(channel, entryClip(catalog_, entry), &entry);
    runtime.idle = idle;
    runtime.scheduler.playing = playing;
    runtime.shot.state = playing ? ShotState::Playing : ShotState::Cued;
    return true;
}

namespace
{
constexpr char const* kMarksKey = "marks";
} // namespace

std::vector<Engine::Mark> Engine::storedMarks() const
{
    std::vector<Mark> out;
    Json doc;
    if (!parseJson(catalog_.state(kMarksKey), doc) || doc.kind != Json::Kind::Array)
    {
        return out;
    }
    for (auto const& item : doc.items)
    {
        Mark mark;
        auto const text = [&](char const* key) {
            auto const* field = item.get(key);
            return field != nullptr ? jsonText(*field).value_or("") : std::string{};
        };
        auto const number = [&](char const* key) {
            auto const* field = item.get(key);
            return field != nullptr ? jsonUnsigned(*field).value_or(0) : std::uint64_t{0};
        };
        mark.id = text("id");
        mark.name = text("name");
        mark.taiNs = number("tai_ns");
        mark.camera = static_cast<int>(number("camera"));
        mark.channel = static_cast<int>(number("channel"));
        mark.createdNs = number("created_ns");
        if (!mark.id.empty())
        {
            out.push_back(mark);
        }
    }
    return out;
}

void Engine::storeMarks(std::vector<Mark> const& marks)
{
    std::ostringstream out;
    out << '[';
    for (std::size_t i = 0; i < marks.size(); ++i)
    {
        auto const& m = marks[i];
        out << (i > 0 ? "," : "") << "{\"id\":" << jsonString(m.id) << ",\"name\":" << jsonString(m.name) << ",\"tai_ns\":" << m.taiNs
            << ",\"camera\":" << m.camera << ",\"channel\":" << m.channel << ",\"created_ns\":" << m.createdNs << '}';
    }
    out << ']';
    catalog_.setState(kMarksKey, out.str());
}

Engine::Mark Engine::addMarkAt(std::uint64_t taiNs, int camera, std::string const& name)
{
    std::lock_guard lock{mutex_};
    if (ringOf(camera) == nullptr)
    {
        return {};
    }
    auto marks = storedMarks();
    int serial = 0;
    for (auto const& m : marks)
    {
        if (m.id.rfind("mark-", 0) == 0)
        {
            serial = std::max(serial, std::atoi(m.id.c_str() + 5));
        }
    }
    Mark mark;
    mark.id = "mark-" + std::to_string(serial + 1);
    mark.name = name.empty() ? "M" + std::to_string(serial + 1) : name.substr(0, 60);
    mark.taiNs = taiNs;
    mark.camera = camera;
    mark.createdNs = taiNowNs();
    marks.push_back(mark);
    if (marks.size() > kMaxMarks)
    {
        marks.erase(marks.begin(), marks.begin() + static_cast<std::ptrdiff_t>(marks.size() - kMaxMarks));
    }
    storeMarks(marks);
    return mark;
}

Engine::Mark Engine::addMark(int channel, std::string const& name)
{
    std::uint64_t taiNs = 0;
    int camera = 0;
    {
        std::lock_guard lock{mutex_};
        if (channel < 1 || channel > static_cast<int>(channels_.size()))
        {
            return {};
        }
        auto const& runtime = channels_[static_cast<std::size_t>(channel - 1)];
        taiNs = static_cast<std::uint64_t>(std::max<std::int64_t>(0, runtime.scheduler.positionNs));
        camera = runtime.scheduler.camera;
    }
    auto mark = addMarkAt(taiNs, camera, name);
    if (!mark.id.empty())
    {
        std::lock_guard lock{mutex_};
        auto marks = storedMarks();
        for (auto& m : marks)
        {
            if (m.id == mark.id)
            {
                m.channel = mark.channel = channel;
            }
        }
        storeMarks(marks);
    }
    return mark;
}

std::vector<Engine::Mark> Engine::marks() const
{
    std::lock_guard lock{mutex_};
    return storedMarks();
}

bool Engine::renameMark(std::string const& id, std::string const& name)
{
    std::lock_guard lock{mutex_};
    auto marks = storedMarks();
    for (auto& m : marks)
    {
        if (m.id == id)
        {
            m.name = name.substr(0, 60);
            storeMarks(marks);
            return true;
        }
    }
    return false;
}

bool Engine::deleteMark(std::string const& id)
{
    std::lock_guard lock{mutex_};
    auto marks = storedMarks();
    auto const before = marks.size();
    std::erase_if(marks, [&](Mark const& m) { return m.id == id; });
    if (marks.size() == before)
    {
        return false;
    }
    storeMarks(marks);
    return true;
}

void Engine::clearMarks()
{
    std::lock_guard lock{mutex_};
    storeMarks({});
}

std::string Engine::upload(std::uint8_t const* data, std::size_t size, std::string const& name, std::string& error, Stored const& stored)
{
    return storeUpload(UploadSource{{}, data, size}, name, error, stored);
}

std::string Engine::uploadFile(std::string const& path, std::string const& name, std::string& error, Stored const& stored)
{
    return storeUpload(UploadSource{path, nullptr, 0}, name, error, stored);
}

std::string Engine::storeUpload(UploadSource const& source, std::string const& name, std::string& error, Stored const& stored)
{
    // One upload at a time: its frames go to the library ring while the file is read (1.8.2), on the
    // frame grid after the ring's newest frame (a camera ring only appends, so frames older than its
    // live recording would be refused).
    // A render takes the library for as long as it runs, and uploads wait for it (66). While the on-air policy holds that
    // render (a channel plays), it may not end for a long time: the upload gives up after kUploadHeldWait of that.
    std::unique_lock serial{uploadMutex_, std::defer_lock};
    {
        std::optional<std::chrono::steady_clock::time_point> heldSince;
        while (!serial.try_lock_for(std::chrono::milliseconds(50)))
        {
            if (uploadsStopped_.load())
            {
                error = "shutting down";
                return {};
            }
            auto const now = std::chrono::steady_clock::now();
            if (!libraryHeld_.load())
            {
                heldSince.reset();
            }
            else if (!heldSince)
            {
                heldSince = now;
            }
            else if (now - *heldSince >= kUploadHeldWait)
            {
                error = std::string(kUploadBusy) + "a render held back while a channel plays (REPLAY_JOBS_ON_AIR) holds the library; try again when it is done or nothing plays";
                return {};
            }
        }
    }
    auto const period = static_cast<std::uint64_t>(framePeriodNs(config_.format.rateNum, config_.format.rateDen));
    auto const origin = (library_->newestNs() / period + 1) * period;
    // Protected from the first frame on (the library keeps only segments a clip touches); the end is
    // known when the file is read.
    constexpr std::uint64_t kOpenEnd = std::numeric_limits<std::uint64_t>::max();
    library_->protect(origin, kOpenEnd);
    std::string audioId;
    std::string audioPath;
    std::ofstream audioFile;
    std::string problem;
    std::vector<std::uint8_t> jpeg;
    std::uint32_t encoded = 0;
    bool haveJpeg = false;
    UploadSink sink;
    sink.frame = [&](std::uint64_t n, std::uint32_t sourceFrame, Frame10 const& picture, std::vector<float> const& audio) {
        if (uploadsStopped_.load())
        {
            problem = "shutting down";
            return false;
        }
        // House frame n shows source frame `sourceFrame`; a repeated source frame is encoded once (1.8.1).
        if (!haveJpeg || sourceFrame != encoded)
        {
            jpeg = gpuPictures(config_) ? gpuEncodeFrame10(picture, config_.jpegQuality) : std::vector<std::uint8_t>{};
            if (jpeg.empty())
            {
                jpeg = encodePicture422(picture, picturesOf(config_));
            }
            encoded = sourceFrame;
            haveJpeg = true;
        }
        StoredFrame frame;
        frame.taiNs = origin + n * period;
        frame.jpeg = jpeg;
        frame.audio = audio;
        if (!library_->push(std::move(frame)))
        {
            problem = "upload could not be stored (frame " + std::to_string(n) + ")";
            return false;
        }
        return true;
    };
    sink.audio = [&](float const* samples, std::size_t count) {
        if (uploadsStopped_.load())
        {
            problem = "shutting down";
            return false;
        }
        // An audio item (1.6.0): 48 kHz stereo float, written to a file of the library and read per grain.
        if (audioId.empty())
        {
            {
                std::lock_guard lock{mutex_};
                audioId = std::string(kAudioItemPrefix) + std::to_string(clipSerial_++);
            }
            std::error_code ec;
            std::filesystem::create_directories(libraryDir_ + "/audio", ec);
            audioPath = audioItemPath(audioId);
            audioFile.open(audioPath + ".tmp", std::ios::binary | std::ios::trunc);
        }
        audioFile.write(reinterpret_cast<char const*>(samples), static_cast<std::streamsize>(count * sizeof(float)));
        if (!audioFile)
        {
            problem = "audio could not be stored";
            return false;
        }
        return true;
    };
    auto const result = streamUpload(source, config_.format, sink);
    std::error_code ec;
    if (result.audioOnly)
    {
        library_->unprotect(origin, kOpenEnd);
        audioFile.close();
        if (result.stopped || !result.error.empty() || result.audioSamples == 0 || !audioFile)
        {
            if (!audioPath.empty())
            {
                std::filesystem::remove(audioPath + ".tmp", ec);
            }
            error = !problem.empty() ? problem : !result.error.empty() ? result.error : "audio could not be stored";
            return {};
        }
        std::filesystem::rename(audioPath + ".tmp", audioPath, ec);
        if (ec)
        {
            error = "audio could not be stored";
            return {};
        }
        (void)openAuxFile(audioPath);
        Catalog::AudioItem item;
        item.id = audioId;
        item.name = name.empty() ? audioId : name;
        item.samples = static_cast<std::int64_t>(result.audioSamples);
        item.createdNs = taiNowNs();
        std::lock_guard lock{mutex_};
        catalog_.upsertAudioItem(item);
        ++catalogVersion_;
        error.clear();
        if (stored)
        {
            stored(audioId);
        }
        return audioId;
    }
    if (result.stopped || result.frames == 0 || (!result.error.empty() && result.error != "scaled"))
    {
        // The frames already stored are removed with their segments (not kept until the next upload).
        library_->unprotect(origin, kOpenEnd);
        library_->discardFrom(origin);
        error = !problem.empty() ? problem : !result.error.empty() ? result.error : "upload failed";
        return {};
    }
    error.clear();
    ClipRef clip;
    clip.camera = kLibraryCamera;
    clip.inNs = origin;
    clip.outNs = origin + (result.frames - 1) * period;
    library_->protect(clip.inNs, clip.outNs);
    library_->unprotect(origin, kOpenEnd);
    std::lock_guard lock{mutex_};
    clip.id = "upload-" + std::to_string(clipSerial_++);
    clip.name = name.empty() ? clip.id : name;
    clip.speed = 1;
    clip.library = true;
    clip.end = EndAction::Freeze;
    catalog_.upsertClip(clip);
    ++catalogVersion_;
    if (stored)
    {
        stored(clip.id);
    }
    return clip.id;
}

bool Engine::auxSourceExists(std::string const& source) const
{
    std::lock_guard lock{mutex_};
    if (source.empty())
    {
        return true;
    }
    return source.rfind(kAudioItemPrefix, 0) == 0 ? !catalog_.audioItem(source).id.empty() : !catalog_.clip(source).id.empty();
}

std::vector<Catalog::AudioItem> Engine::audioItems() const
{
    std::lock_guard lock{mutex_};
    return catalog_.audioItems();
}

Catalog::AudioItem Engine::audioItem(std::string const& id) const
{
    std::lock_guard lock{mutex_};
    return catalog_.audioItem(id);
}

bool Engine::renameAudioItem(std::string const& id, std::string const& name)
{
    std::lock_guard lock{mutex_};
    auto item = catalog_.audioItem(id);
    if (item.id.empty())
    {
        return false;
    }
    item.name = name;
    catalog_.upsertAudioItem(item);
    ++catalogVersion_;
    return true;
}

bool Engine::deleteAudioItem(std::string const& id)
{
    std::lock_guard lock{mutex_};
    if (catalog_.audioItem(id).id.empty())
    {
        return false;
    }
    catalog_.deleteAudioItem(id);
    // The playlists that used it lose their aux track.
    for (auto playlist : catalog_.playlists())
    {
        if (playlist.aux.source == id)
        {
            playlist.aux.source.clear();
            catalog_.upsertPlaylist(playlist);
        }
    }
    ++catalogVersion_;
    closeAuxFile(audioItemPath(id));
    std::error_code ec;
    std::filesystem::remove(audioItemPath(id), ec);
    return true;
}

std::string Engine::exportClip(std::string const& id, std::string& error)
{
    ClipRef clip;
    std::uint64_t period = 0;
    FrameRing const* ring = nullptr;
    {
        std::lock_guard lock{mutex_};
        clip = catalog_.clip(id);
        if (clip.id.empty())
        {
            error = "unknown clip";
            return {};
        }
        period = sourcePeriod(clip.camera);
        ring = ringOf(clip.camera);
    }
    if (ring == nullptr)
    {
        error = "the clip's camera is not configured";
        return {};
    }
    // Reads, decoding and file writes run without the engine lock (the ring has its own).
    auto const dir = libraryDir_ + "/" + id;
    std::filesystem::create_directories(dir);
    std::vector<float> audio;
    int index = 0;
    for (std::uint64_t tai = clip.inNs; tai <= clip.outNs; tai += period)
    {
        auto const stored = ring->findNearest(tai);
        Frame10 frame;
        if (!stored || !decodePicture422(stored->jpeg.data(), stored->jpeg.size(), frame))
        {
            continue;
        }
        auto const jpeg = encodeJpeg422(frame, config_.jpegQuality);
        std::ofstream out(dir + "/frame_" + std::to_string(index) + ".jpg", std::ios::binary);
        out.write(reinterpret_cast<char const*>(jpeg.data()), static_cast<std::streamsize>(jpeg.size()));
        auto const fitted = fitStoredAudio(stored->audio);
        audio.insert(audio.end(), fitted.begin(), fitted.end());
        ++index;
    }
    auto const wav = writeWav(audio, config_.audioChannels, 48000);
    std::ofstream wavOut(dir + "/audio.wav", std::ios::binary);
    wavOut.write(reinterpret_cast<char const*>(wav.data()), static_cast<std::streamsize>(wav.size()));
    return dir;
}

bool Engine::consolidate(std::string const& id, std::string& error)
{
    auto const dir = exportClip(id, error);
    if (dir.empty())
    {
        return false;
    }
    std::lock_guard lock{mutex_};
    auto clip = catalog_.clip(id);
    // Released once: a second consolidate would remove another clip's identical range.
    if (clip.id.empty() || clip.library)
    {
        return true;
    }
    clip.library = true;
    catalog_.upsertClip(clip);
    ++catalogVersion_;
    if (clip.camera >= 1 && clip.camera <= static_cast<int>(cameras_.size()))
    {
        cameras_[static_cast<std::size_t>(clip.camera - 1)].ring.unprotect(clip.inNs, clip.outNs);
    }
    return true;
}

std::string Engine::routesPath() const
{
    return config_.stateDir + "/routes.json";
}

void Engine::loadRoutes()
{
    std::ifstream in(routesPath());
    if (!in)
    {
        return;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    auto const body = buffer.str();
    std::size_t cursor = 0;
    while (true)
    {
        auto const start = body.find('{', cursor);
        if (start == std::string::npos)
        {
            break;
        }
        auto const end = body.find('}', start);
        if (end == std::string::npos)
        {
            break;
        }
        auto const item = body.substr(start, end - start + 1);
        cursor = end + 1;
        auto field = [&](char const* key) {
            auto const needle = std::string("\"") + key + "\"";
            auto const pos = item.find(needle);
            if (pos == std::string::npos)
            {
                return std::string{};
            }
            auto const colon = item.find(':', pos + needle.size());
            if (colon == std::string::npos)
            {
                return std::string{};
            }
            auto i = colon + 1;
            while (i < item.size() && item[i] == ' ')
            {
                ++i;
            }
            if (i < item.size() && item[i] == '"')
            {
                auto const stop = item.find('"', i + 1);
                return stop == std::string::npos ? std::string{} : item.substr(i + 1, stop - i - 1);
            }
            auto stop = i;
            while (stop < item.size() && item[stop] != ',' && item[stop] != '}')
            {
                ++stop;
            }
            return item.substr(i, stop - i);
        };
        int const camera = std::atoi(field("camera").c_str());
        int const phase = std::atoi(field("phase").c_str());
        bool const video = field("video") != "false";
        Route route;
        route.active = field("active") == "true";
        route.domainId = field("domain_id");
        route.flowId = field("flow_id");
        route.senderId = field("sender_id");
        route.state = field("state").empty() ? (route.active ? "running" : "waiting") : field("state");
        if (camera > 0 && phase > 0)
        {
            routes_[std::to_string(camera) + (video ? "v" : "a") + std::to_string(phase)] = route;
        }
    }
}

void Engine::saveRoutes() const
{
    std::ofstream out(routesPath());
    if (!out)
    {
        return;
    }
    out << '[';
    bool first = true;
    for (auto const& [key, route] : routes_)
    {
        if (key.size() < 3)
        {
            continue;
        }
        bool const video = key.find('v') != std::string::npos;
        auto const mark = key.find(video ? 'v' : 'a');
        int const camera = std::atoi(key.substr(0, mark).c_str());
        int const phase = std::atoi(key.substr(mark + 1).c_str());
        if (!first)
        {
            out << ',';
        }
        first = false;
        out << "{\"camera\":" << camera << ",\"phase\":" << phase << ",\"video\":" << (video ? "true" : "false") << ",\"active\":"
            << (route.active ? "true" : "false") << ",\"domain_id\":\"" << jsonEscape(route.domainId) << "\",\"flow_id\":\"" << jsonEscape(route.flowId)
            << "\",\"sender_id\":\"" << jsonEscape(route.senderId) << "\",\"state\":\"" << jsonEscape(route.state) << "\"}";
    }
    out << "]\n";
}

void Engine::setRoute(int camera, int phase, bool video, Route route, bool persist)
{
    std::lock_guard lock{mutex_};
    routes_[std::to_string(camera) + (video ? "v" : "a") + std::to_string(phase)] = std::move(route);
    if (persist)
    {
        saveRoutes();
    }
}

bool Engine::setRouteState(int camera, int phase, bool video, Route const& expected, std::string const& state)
{
    std::lock_guard lock{mutex_};
    auto const it = routes_.find(std::to_string(camera) + (video ? "v" : "a") + std::to_string(phase));
    if (it == routes_.end() || !it->second.active || it->second.domainId != expected.domainId || it->second.flowId != expected.flowId ||
        it->second.senderId != expected.senderId)
    {
        return false;
    }
    it->second.state = state;
    return true;
}


std::string Engine::exportConfigJson() const
{
    std::lock_guard lock{mutex_};
    std::ostringstream out;
    out << "{\"version\":2,\"secrets\":false,\"settings\":{";
    bool first = true;
    for (auto const& [key, value] : effective_)
    {
        if (key == "REPLAY_WORKER_TOKEN" || key == "REPLAY_WORKER_TOKENS")
        {
            continue; // secrets: write-only (docs/plans/remote-workers.md §6.4)
        }
        if (!first)
        {
            out << ',';
        }
        first = false;
        // The tokens of REPLAY_WORKERS (name=url#token) are secrets too.
        out << '"' << jsonEscape(key) << "\":\"" << jsonEscape(key == "REPLAY_WORKERS" ? workerListWithoutTokens(value) : value) << '"';
    }
    out << "},\"clips\":[";
    first = true;
    for (auto const& clip : catalog_.clips())
    {
        if (!first)
        {
            out << ',';
        }
        first = false;
        out << "{\"id\":\"" << jsonEscape(clip.id) << "\",\"name\":\"" << jsonEscape(clip.name) << "\",\"camera\":" << clip.camera << ",\"in_ns\":" << clip.inNs
            << ",\"out_ns\":" << clip.outNs << ",\"speed\":" << clip.speed << ",\"motion\":\"" << jsonEscape(clip.motion) << "\",\"audio\":\""
            << jsonEscape(clip.audio) << "\",\"colour\":\"" << jsonEscape(clip.colour) << "\",\"tags\":";
        // The tag ids, as the sync's clips have them.
        out << '[';
        bool firstTag = true;
        for (auto const& id : splitIds(clip.tags))
        {
            out << (firstTag ? "" : ",") << jsonString(id);
            firstTag = false;
        }
        out << ']';
        out << ",\"end\":\""
            << endActionName(clip.end) << "\",\"library\":" << (clip.library ? "true" : "false") << ",\"group\":\"" << jsonEscape(clip.groupId)
            << "\",\"time_scale\":" << clip.timeScale << ",\"post_roll\":" << (clip.postRoll ? "true" : "false") << "}";
    }
    out << "],\"playlists\":[";
    first = true;
    for (auto const& playlist : catalog_.playlists())
    {
        if (!first)
        {
            out << ',';
        }
        first = false;
        out << "{\"id\":\"" << jsonEscape(playlist.id) << "\",\"name\":\"" << jsonEscape(playlist.name) << "\",\"loop\":" << (playlist.loop ? "true" : "false")
            << ",\"entries\":[";
        bool entryFirst = true;
        for (auto const& entry : playlist.entries)
        {
            if (!entryFirst)
            {
                out << ',';
            }
            entryFirst = false;
            out << "{\"id\":" << jsonString(entry.id) << ',';
            out << "\"clip_id\":\"" << jsonEscape(entry.clipId) << "\",\"speed\":" << entry.speed << ",\"end\":\"" << endActionName(entry.end)
                << "\",\"auto_advance\":" << (entry.autoAdvance ? "true" : "false") << ',' << entryTransitionJson(entry) << '}';
        }
        out << "],\"aux\":" << auxJson(playlist.aux) << '}';
    }
    // The tags with their ids, in list order.
    out << "],\"tags\":" << tagsJson(storedTags()) << '}';
    return out.str();
}

Engine::ImportResult Engine::importConfigJson(std::string const& body)
{
    ImportResult result;
    Json doc;
    if (!parseJson(body, doc) || doc.kind != Json::Kind::Object)
    {
        result.error = "the document must be a JSON object";
        return result;
    }
    try
    {
        // An exported document, or a flat object of settings.
        auto const* settings = doc.get("settings");
        bool const flat = settings == nullptr && doc.get("clips") == nullptr && doc.get("playlists") == nullptr;
        // `merged`: the effective settings after the import (checked); `state`: what the UI set, saved.
        auto merged = effective_;
        auto state = settings_;
        if (settings != nullptr || flat)
        {
            auto const& object = settings != nullptr ? *settings : doc;
            bool const strings = object.kind == Json::Kind::Object &&
                                 std::all_of(object.members.begin(), object.members.end(), [](auto const& member) { return member.second.kind == Json::Kind::String; });
            if (!strings)
            {
                result.error = "settings must be an object of strings";
                return result;
            }
            for (auto const& [key, value] : object.members)
            {
                if (retiredConfigKey(key))
                {
                    continue; // an older export's setting of something removed (TSL_ENABLE, …)
                }
                // An export has no worker tokens: a worker listed with the same name and URL keeps its own.
                auto const text = key == "REPLAY_WORKERS" && effective_.count(key) ? keepWorkerTokens(value.text, effective_.at(key)) : value.text;
                merged[key] = text;
                state[key] = text;
            }
        }
        auto const loaded = loadConfig({}, {}, merged);
        static char const* restartKeys[] = {"REPLAY_FORMAT", "REPLAY_INPUTS", "REPLAY_CHANNELS", "REPLAY_STORAGE_DIR", "REPLAY_STATE_DIR", "WEB_PORT",
            "NMOS_PORT", "NMOS_SEED", "NMOS_LABEL", "NMOS_HOST_ADDRESS", "MXL_OUTPUT_DOMAIN_DIR", "MXL_OUTPUT_DOMAIN_ID", "NMOS_REGISTRY_ADDRESS",
            "NMOS_REGISTRY_PORT", "NMOS_QUERY_ADDRESS", "NMOS_QUERY_PORT", "REPLAY_PREVIEW_MODE", "PREVIEW_PUBLISH_URL", "PREVIEW_PATH_PREFIX",
            "PREVIEW_WHEP_URL", "PREVIEW_HLS_URL", "MEDIAMTX_RTSP_PORT", "MEDIAMTX_WHEP_PORT", "MEDIAMTX_HLS_PORT", "MEDIAMTX_ICE_UDP_PORT",
            "PREVIEW_BITRATE_KBPS", "PREVIEW_MOSAIC_SCALE", "PREVIEW_OPERATOR_MOSAIC", "PREVIEW_MULTIVIEW_BITRATE_KBPS", "PREVIEW_MULTIVIEW_MAX_HEIGHT",
            "REPLAY_WORKERS", "REPLAY_WORKERS_FILE", "REPLAY_WORKER_TOKEN", "REPLAY_WORKER_TOKEN_FILE", "REPLAY_WORKER_TOKENS", "REPLAY_WORKER_TOKENS_FILE", "REPLAY_LOCAL_JOBS", "REPLAY_WORKER_MAX_MBPS", "REPLAY_GPU_FLOWS"};
        for (auto const* key : restartKeys)
        {
            auto const before = effective_.count(key) ? effective_.at(key) : std::string{};
            auto const after = merged.count(key) ? merged.at(key) : std::string{};
            if (before != after)
            {
                result.restartRequired = true;
            }
        }
        std::lock_guard lock{mutex_};
        // The catalog part of the import (clips, playlists, tags, the id counters) is one transaction: one disk sync,
        // and all or nothing.
        Catalog::Transaction transaction(catalog_);
        // Operator count, ownership and multiview senders need a restart; labels and control apply at once.
        if (!loaded.config.operators.sameLayout(operators_))
        {
            result.restartRequired = true;
        }
        else
        {
            for (auto const& op : loaded.config.operators.list())
            {
                std::string ignored;
                operators_.setControl(op.index, op.controlled, ignored);
                // The status and the overlay show a new label at once; the multiview sender's MXL flow and NMOS
                // labels are made at start.
                if (auto const* now = operators_.find(op.index); now != nullptr && now->multiview && now->label != op.label)
                {
                    result.restartRequired = true;
                }
            }
            operators_.setLabels(loaded.config.operators);
        }
        effective_ = merged;
        settings_ = state;
        if (loaded.config.inputs == config_.inputs)
        {
            for (std::size_t i = 0; i < config_.cameras.size(); ++i)
            {
                config_.cameras[i].label = loaded.config.cameras[i].label;
                config_.cameras[i].colour = loaded.config.cameras[i].colour;
            }
        }
        if (loaded.config.channels == config_.channels)
        {
            for (std::size_t i = 0; i < config_.channelList.size(); ++i)
            {
                config_.channelList[i].label = loaded.config.channelList[i].label;
                config_.channelList[i].motion = loaded.config.channelList[i].motion;
                config_.channelList[i].audio = loaded.config.channelList[i].audio;
                config_.channelList[i].idle = loaded.config.channelList[i].idle;
                config_.channelList[i].timecode = loaded.config.channelList[i].timecode;
                config_.channelList[i].playOnTally = loaded.config.channelList[i].playOnTally;
                config_.channelList[i].idlePlaylist = loaded.config.channelList[i].idlePlaylist;
            }
        }
        if (!saveSettings(result.error))
        {
            return result;
        }
        auto const text = [](Json const& item, char const* key) {
            auto const* field = item.get(key);
            return field != nullptr ? jsonText(*field).value_or(std::string{}) : std::string{};
        };
        // Version 2 (SPECIFICATION.md §14.12): tags with ids, clip tags as ids, entries with ids. The imported tags take
        // their place in the list in their order (a tag of the same id takes the imported name and colour); a tag
        // that was there with the name of an imported one becomes that one on every clip; the others stay after.
        auto const* versionField = doc.get("version");
        bool const v2 = versionField != nullptr && jsonInt(*versionField).value_or(1) >= 2;
        std::uint64_t highestEntry = 0;
        std::uint64_t highestTag = 0;
        auto const serialOf = [](std::string const& id, char const* prefix) -> std::uint64_t {
            auto const n = std::strlen(prefix);
            if (id.rfind(prefix, 0) != 0 || id.size() <= n || id.find_first_not_of("0123456789", n) != std::string::npos)
            {
                return 0;
            }
            return std::strtoull(id.c_str() + n, nullptr, 10);
        };
        std::set<std::string> knownTags;
        if (auto const* tags = doc.get("tags"); v2 && tags != nullptr && tags->kind == Json::Kind::Array)
        {
            auto const before = storedTags();
            std::vector<Tag> after;
            for (auto const& item : tags->items)
            {
                Tag tag{text(item, "id"), text(item, "name"), cleanColour(text(item, "colour"))};
                auto const name = tag.name;
                bool const taken = std::any_of(after.begin(), after.end(), [&](Tag const& t) { return t.id == tag.id || sameTag(t.name, name); });
                if (serialOf(tag.id, "tag-") == 0 || tag.name.empty() || tag.name.find(',') != std::string::npos || taken)
                {
                    continue;
                }
                highestTag = std::max(highestTag, serialOf(tag.id, "tag-"));
                after.push_back(tag);
            }
            std::map<std::string, std::string> remap;
            for (auto const& tag : before)
            {
                if (std::any_of(after.begin(), after.end(), [&](Tag const& t) { return t.id == tag.id; }))
                {
                    continue;
                }
                auto const same = std::find_if(after.begin(), after.end(), [&](Tag const& t) { return sameTag(t.name, tag.name); });
                if (same != after.end())
                {
                    remap[tag.id] = same->id;
                }
                else
                {
                    after.push_back(tag);
                }
            }
            if (!remap.empty())
            {
                Catalog::Transaction remapping(catalog_);
                for (auto clip : catalog_.clips())
                {
                    std::vector<std::string> ids;
                    for (auto const& id : splitIds(clip.tags))
                    {
                        auto const now = remap.count(id) != 0 ? remap.at(id) : id;
                        if (std::find(ids.begin(), ids.end(), now) == ids.end())
                        {
                            ids.push_back(now);
                        }
                    }
                    if (joinIds(ids) != clip.tags)
                    {
                        clip.tags = joinIds(ids);
                        catalog_.upsertClip(clip);
                    }
                }
                remapping.commit();
            }
            storeTags(after);
            for (auto const& tag : after)
            {
                knownTags.insert(tag.id);
            }
        }
        else if (v2)
        {
            for (auto const& tag : storedTags())
            {
                knownTags.insert(tag.id);
            }
        }
        auto const* clips = doc.get("clips");
        for (auto const& item : clips != nullptr ? clips->items : std::vector<Json>{})
        {
            ClipRef clip;
            clip.id = text(item, "id");
            if (clip.id.empty())
            {
                continue;
            }
            clip.name = text(item, "name");
            auto const* field = item.get("camera");
            clip.camera = static_cast<int>(field != nullptr ? jsonInt(*field).value_or(clip.camera) : clip.camera);
            field = item.get("in_ns");
            clip.inNs = field != nullptr ? jsonUnsigned(*field).value_or(0) : 0;
            field = item.get("out_ns");
            clip.outNs = field != nullptr ? jsonUnsigned(*field).value_or(clip.inNs) : clip.inNs;
            field = item.get("speed");
            clip.speed = field != nullptr ? jsonDouble(*field).value_or(clip.speed) : clip.speed;
            clip.motion = text(item, "motion");
            clip.audio = text(item, "audio");
            clip.colour = text(item, "colour");
            if (v2)
            {
                // Tag ids on the list (others left out), each once.
                std::vector<std::string> ids;
                auto const* list = item.get("tags");
                for (auto const& tag : list != nullptr && list->kind == Json::Kind::Array ? list->items : std::vector<Json>{})
                {
                    if (tag.kind == Json::Kind::String && knownTags.count(tag.text) != 0 && std::find(ids.begin(), ids.end(), tag.text) == ids.end())
                    {
                        ids.push_back(tag.text);
                    }
                }
                clip.tags = joinIds(ids);
            }
            else
            {
                // Names (an export of version 1) become tags as at the first start (SPECIFICATION.md §14.1).
                clip.tags = tagIdsFor(text(item, "tags"));
            }
            bool endOk = false;
            clip.end = parseEndAction(text(item, "end"), &endOk);
            if (!endOk)
            {
                clip.end = EndAction::Freeze;
            }
            field = item.get("library");
            clip.library = field != nullptr && jsonBool(*field).value_or(false);
            clip.groupId = text(item, "group");
            // An export from before post-roll has none: ON, as for a new clip.
            field = item.get("post_roll");
            clip.postRoll = field == nullptr || jsonBool(*field).value_or(true);
            // The imported range is protected now, not at the next start; a clip it replaces
            // releases its own (after: frames both ranges share stay protected).
            auto const previous = catalog_.clip(clip.id);
            catalog_.upsertClip(clip);
            ++catalogVersion_;
            if (auto* ring = holdsRange(clip) ? ringOf(clip.camera) : nullptr)
            {
                ring->protect(clip.inNs, clip.outNs);
            }
            if (auto* ring = !previous.id.empty() && holdsRange(previous) ? ringOf(previous.camera) : nullptr)
            {
                ring->unprotect(previous.inNs, previous.outNs);
            }
        }
        auto const* playlists = doc.get("playlists");
        // Version 2: an entry keeps its id unless another playlist (not imported) or an earlier imported entry has it.
        std::set<std::string> entryIds;
        if (v2)
        {
            std::set<std::string> imported;
            for (auto const& item : playlists != nullptr ? playlists->items : std::vector<Json>{})
            {
                imported.insert(text(item, "id"));
            }
            for (auto const& playlist : catalog_.playlists())
            {
                if (imported.count(playlist.id) == 0)
                {
                    for (auto const& entry : playlist.entries)
                    {
                        entryIds.insert(entry.id);
                    }
                }
            }
        }
        for (auto const& item : playlists != nullptr ? playlists->items : std::vector<Json>{})
        {
            Catalog::Playlist playlist;
            playlist.id = text(item, "id");
            playlist.name = text(item, "name");
            if (playlist.id.empty())
            {
                continue;
            }
            auto const* loop = item.get("loop");
            playlist.loop = loop != nullptr && jsonBool(*loop).value_or(false);
            auto const* entries = item.get("entries");
            for (auto const& entryItem : entries != nullptr ? entries->items : std::vector<Json>{})
            {
                PlaylistEntry entry;
                entry.clipId = text(entryItem, "clip_id");
                if (auto const id = text(entryItem, "id"); v2 && serialOf(id, "e-") > 0 && entryIds.insert(id).second)
                {
                    entry.id = id;
                    highestEntry = std::max(highestEntry, serialOf(id, "e-"));
                }
                auto const* field = entryItem.get("speed");
                entry.speed = field != nullptr ? jsonDouble(*field).value_or(entry.speed) : entry.speed;
                bool endOk = false;
                entry.end = parseEndAction(text(entryItem, "end"), &endOk);
                if (!endOk)
                {
                    entry.end = EndAction::Next;
                }
                field = entryItem.get("auto_advance");
                entry.autoAdvance = field == nullptr || jsonBool(*field).value_or(true);
                // Transition fields that do not read keep their defaults (as the other entry fields).
                std::string ignored;
                auto copy = entry;
                if (readEntryTransition(entryItem, copy, ignored))
                {
                    entry = copy;
                }
                playlist.entries.push_back(entry);
            }
            if (auto const* aux = item.get("aux"))
            {
                std::string ignored;
                auto copy = playlist.aux;
                if (readAux(*aux, copy, ignored))
                {
                    playlist.aux = copy;
                }
            }
            catalog_.upsertPlaylist(playlist);
            ++catalogVersion_;
        }
        // The tag list, when the export has one that reads: its names first in its order (a tag of that name keeps its
        // id), then the tags only clips have. The colours by name.
        if (auto const* tags = doc.get("tags"); tags != nullptr && !v2)
        {
            std::vector<std::string> list;
            std::string ignored;
            if (readTagList(*tags, list, ignored))
            {
                auto const before = storedTags();
                std::vector<Tag> after;
                for (auto const& name : list)
                {
                    auto const it = std::find_if(before.begin(), before.end(), [&](Tag const& t) { return sameTag(t.name, name); });
                    after.push_back(it != before.end() ? Tag{it->id, name, it->colour} : Tag{newTagId(before), name, {}});
                }
                for (auto const& tag : before)
                {
                    if (std::none_of(after.begin(), after.end(), [&](Tag const& t) { return t.id == tag.id; }))
                    {
                        after.push_back(tag);
                    }
                }
                storeTags(after);
            }
        }
        if (auto const* colours = doc.get("tag_colours"); colours != nullptr && !v2)
        {
            auto const read = readTagColours(*colours);
            auto tags = storedTags();
            for (auto& tag : tags)
            {
                tag.colour = colourOf(read, tag.name);
            }
            storeTags(tags);
        }
        // The id counters continue past the highest id imported.
        catalog_.continueIds(highestEntry + 1, highestTag + 1);
        transaction.commit();
        continueSerial();
        // An import replaces the state (SPECIFICATION.md §14.12): a new epoch, every sync connection closed (4006).
        resetSync();
        result.ok = true;
        return result;
    }
    catch (ConfigError const& ex)
    {
        result.error = ex.what();
        return result;
    }
    catch (std::exception const& ex)
    {
        result.error = ex.what();
        return result;
    }
}

Route Engine::route(int camera, int phase, bool video) const
{
    std::lock_guard lock{mutex_};
    auto const it = routes_.find(std::to_string(camera) + (video ? "v" : "a") + std::to_string(phase));
    if (it == routes_.end())
    {
        return {};
    }
    return it->second;
}

std::vector<std::uint8_t> Engine::recentPreview(std::string const& key, std::chrono::milliseconds maxAge) const
{
    std::lock_guard lock{previewMutex_};
    auto const it = previews_.find(key);
    if (it == previews_.end() || (maxAge.count() > 0 && std::chrono::steady_clock::now() - it->second.made > maxAge))
    {
        return {};
    }
    return it->second.jpeg;
}

void Engine::keepPreview(std::string const& key, std::vector<std::uint8_t> const& jpeg) const
{
    std::lock_guard lock{previewMutex_};
    // Thumbnails of old IN points pile up: start over now and then.
    if (previews_.size() > 512)
    {
        previews_.clear();
    }
    previews_[key] = Preview{std::chrono::steady_clock::now(), jpeg};
}

std::vector<std::uint8_t> Engine::previewJpeg(int channel) const
{
    auto const key = "channel:" + std::to_string(channel);
    if (auto cached = recentPreview(key, std::chrono::milliseconds(150)); !cached.empty())
    {
        return cached;
    }
    std::shared_ptr<std::vector<std::uint8_t> const> v210;
    {
        // A reference under the lock; the sampling and the encode run without it (the picture is never written into).
        std::lock_guard lock{mutex_};
        if (channel < 1 || channel > static_cast<int>(channels_.size()))
        {
            return {};
        }
        v210 = channels_[static_cast<std::size_t>(channel - 1)].lastV210;
    }
    if (!v210 || v210->size() < v210Size(config_.format.width, config_.format.height))
    {
        return {};
    }
    auto const small = sampleV210(v210->data(), config_.format.width, config_.format.height, 640);
    auto jpeg = encodeJpeg422(small, kPreviewQuality);
    keepPreview(key, jpeg);
    return jpeg;
}

std::vector<std::uint8_t> Engine::storedPreview(int camera, std::uint64_t taiNs) const
{
    FrameRing const* ring = nullptr;
    {
        std::lock_guard lock{mutex_};
        ring = ringOf(camera);
    }
    // The ring has its own lock; the read and the decode run without the engine lock. The
    // decode is DCT-scaled (a quarter of 1080p), not a full-size decode.
    auto const stored = ring != nullptr ? ring->findNearest(taiNs) : std::nullopt;
    Frame10 small;
    if (!stored || stored->jpeg.empty() || !decodePicturePreview(stored->jpeg.data(), stored->jpeg.size(), 384, small))
    {
        return {};
    }
    return encodeJpeg422(small, kPreviewQuality);
}

std::vector<std::uint8_t> Engine::cameraPreviewJpeg(int camera) const
{
    if (camera < 1)
    {
        return {};
    }
    auto const key = "camera:" + std::to_string(camera);
    if (auto cached = recentPreview(key, std::chrono::seconds(1)); !cached.empty())
    {
        return cached;
    }
    std::uint64_t newest = 0;
    {
        std::lock_guard lock{mutex_};
        auto const* ring = ringOf(camera);
        newest = ring != nullptr ? ring->newestNs() : 0;
    }
    auto jpeg = newest == 0 ? std::vector<std::uint8_t>{} : storedPreview(camera, newest);
    if (!jpeg.empty())
    {
        keepPreview(key, jpeg);
    }
    return jpeg;
}

std::vector<std::uint8_t> Engine::cameraPreviewJpegAt(int camera, std::uint64_t taiNs) const
{
    std::uint64_t frame = 0;
    {
        std::lock_guard lock{mutex_};
        if (camera < 1 || camera > static_cast<int>(cameras_.size()))
        {
            return {};
        }
        auto const* ring = &cameras_[static_cast<std::size_t>(camera - 1)].ring;
        auto const tiles = multiviewPick({{camera, sourcePeriod(camera), [ring](std::uint64_t ns) { return ring->nearestNs(ns); }}}, taiNs, camera);
        frame = tiles.front().found ? tiles.front().frameNs : 0;
    }
    if (frame == 0)
    {
        return {};
    }
    // A stored frame does not change: every UI asking for a position near it gets this one. Kept in a small cache of
    // its own (the newest few frames per camera), so a playing channel's synced row does not push the clip
    // thumbnails out of previews_.
    {
        std::lock_guard lock{previewMutex_};
        for (auto const& [ns, jpeg] : syncedPreviews_[camera])
        {
            if (ns == frame)
            {
                return jpeg;
            }
        }
    }
    auto jpeg = storedPreview(camera, frame);
    if (!jpeg.empty())
    {
        std::lock_guard lock{previewMutex_};
        auto& kept = syncedPreviews_[camera];
        kept.emplace_back(frame, jpeg);
        while (kept.size() > kSyncedPreviewsPerCamera)
        {
            kept.pop_front();
        }
    }
    return jpeg;
}

std::size_t Engine::previewCacheSize() const
{
    std::lock_guard lock{previewMutex_};
    return previews_.size();
}

std::vector<std::uint8_t> Engine::clipThumbnailJpeg(std::string const& id) const
{
    std::uint64_t frame = 0;
    int camera = 0;
    {
        // The IN frame itself, or one within a frame period; not a distant one when IN is gone.
        std::lock_guard lock{mutex_};
        auto const clip = catalog_.clip(id);
        auto const* ring = clip.id.empty() ? nullptr : ringOf(clip.camera);
        auto const nearest = ring != nullptr ? ring->nearestNs(clip.inNs) : 0;
        if (nearest == 0 || (nearest > clip.inNs ? nearest - clip.inNs : clip.inNs - nearest) > sourcePeriod(clip.camera))
        {
            return {};
        }
        frame = nearest;
        camera = clip.camera;
    }
    auto const key = "clip:" + id + ":" + std::to_string(camera) + ":" + std::to_string(frame);
    if (auto cached = recentPreview(key, std::chrono::milliseconds(0)); !cached.empty())
    {
        return cached;
    }
    auto jpeg = storedPreview(camera, frame);
    if (!jpeg.empty())
    {
        keepPreview(key, jpeg);
    }
    return jpeg;
}

void Engine::setPreviewMosaic(PreviewMosaic* mosaic)
{
    mosaic_ = mosaic;
    mosaicStep_ = static_cast<std::uint64_t>(mosaicStep(config_));
}

void Engine::setPreviewStatus(std::function<PreviewStatus()> status)
{
    previewStatus_ = std::move(status);
}

bool Engine::mosaicDue(std::uint64_t taiNs) const
{
    return timestampToIndex(config_.format.rateNum, config_.format.rateDen, taiNs) % mosaicStep_ == 0;
}

bool Engine::gpuInterpolate() const
{
    // Only on the GPU (JPEG pictures): elsewhere `interpolate` blends (deviation 96).
    return gpu_;
}

void Engine::updateMetrics(std::chrono::steady_clock::time_point now)
{
    std::lock_guard lock{mutex_};
    if (auto const elapsed = std::chrono::duration<double>(now - rateAt_).count(); elapsed >= 1)
    {
        writeBps_ = static_cast<double>(writtenBytes_ - rateBytes_) / elapsed;
        rateBytes_ = writtenBytes_;
        rateAt_ = now;
    }
    metrics_.set("write_bytes_per_second", {}, writeBps_);
    auto const tai = taiNowNs();
    for (std::size_t i = 0; i < cameras_.size(); ++i)
    {
        auto const& camera = cameras_[i];
        Labels const labels{{"camera", std::to_string(config_.cameras[i].index)}};
        metrics_.set("record_frames_total", labels, static_cast<double>(camera.recorded));
        metrics_.set("record_last_frame_age_seconds", labels, lastFrameAge(camera.ring.newestNs(), startedNs_, tai));
        metrics_.set("record_dropped_total", labels, static_cast<double>(camera.dropped));
        metrics_.set("phase_missing_total", labels, static_cast<double>(camera.phaseMissing));
        // Frames lost to a full disk or an I/O error (also part of record_dropped_total).
        metrics_.set("storage_write_failed_total", labels, static_cast<double>(camera.ring.writeFailures()));
        metrics_.set("storage_write_queue_bytes", labels, static_cast<double>(camera.ring.queuedBytes()));
        metrics_.set("storage_write_queue_peak_bytes", labels, static_cast<double>(camera.ring.queuePeakBytes()));
        metrics_.set("storage_write_queue_full_total", labels, static_cast<double>(camera.ring.queueDropped()));
        metrics_.set("storage_write_max_seconds", labels, static_cast<double>(camera.ring.maxWriteSeconds()));
        metrics_.set("protected_bytes", labels, static_cast<double>(camera.ring.protectedBytes()));
        metrics_.set("disk_bytes", labels, static_cast<double>(camera.ring.diskBytes()));
        // Free space (1.8.7-lm.33): the buffer as it reaches back now, and what a full volume took from it.
        metrics_.set("buffer_seconds", labels, camera.ring.bufferSeconds());
        metrics_.set("storage_space_freed_segments_total", labels, static_cast<double>(camera.ring.spaceFreedSegments()));
        metrics_.set("storage_space_freed_bytes_total", labels, static_cast<double>(camera.ring.spaceFreedBytes()));
        metrics_.set("storage_space_retries_total", labels, static_cast<double>(camera.ring.spaceRetries()));
        metrics_.set("storage_space_exhausted", labels, camera.ring.spaceExhausted() ? 1 : 0);
    }
    // The preview mode, and in WebRTC mode where and how the mosaic is published.
    auto const plan = previewPlan(config_);
    metrics_.set("preview_mode", {{"mode", "jpeg"}}, plan.webrtc ? 0 : 1);
    metrics_.set("preview_mode", {{"mode", "webrtc"}}, plan.webrtc ? 1 : 0);
    if (plan.webrtc)
    {
        auto const preview = previewStatus_ ? previewStatus_() : PreviewStatus{};
        metrics_.set("preview_publish_mode", {{"mode", "own"}}, plan.ownMediamtx ? 1 : 0);
        metrics_.set("preview_publish_mode", {{"mode", "shared"}}, plan.ownMediamtx ? 0 : 1);
        for (char const* state : {"connecting", "publishing", "error"})
        {
            metrics_.set("preview_publish_state", {{"stream", plan.path}, {"state", state}}, preview.state == state ? 1 : 0);
        }
        for (char const* encoder : {"nvenc", "x264"})
        {
            metrics_.set("preview_encoder", {{"encoder", encoder}}, preview.encoder == encoder ? 1 : 0);
        }
        metrics_.set("preview_frames_total", {}, static_cast<double>(preview.frames));
        // The operators' multiview streams.
        for (auto const& stream : plan.multiview)
        {
            PreviewStatus::Stream shown;
            for (auto const& s : preview.multiview)
            {
                if (s.op == stream.op)
                {
                    shown = s;
                }
            }
            for (char const* state : {"connecting", "publishing", "error"})
            {
                metrics_.set("preview_publish_state", {{"stream", stream.path}, {"state", state}}, shown.state == state ? 1 : 0);
            }
            metrics_.set("preview_multiview_frames_total", {{"operator", std::to_string(stream.op)}}, static_cast<double>(shown.frames));
        }
        if (plan.ownMediamtx)
        {
            metrics_.set("preview_mediamtx_restarts_total", {}, static_cast<double>(preview.mediamtxRestarts));
        }
    }
}

std::pair<int, std::string> Engine::admitUpload(std::uint64_t bytes) const
{
    auto const cap = static_cast<std::uint64_t>(config_.uploadMaxMb) * 1024 * 1024;
    if (cap > 0 && bytes > cap)
    {
        return {413, "the upload is larger than " + std::to_string(config_.uploadMaxMb) + " MB (REPLAY_UPLOAD_MAX_MB)"};
    }
    // The body, its JPEG frames (estimated), what the camera buffers still grow into, and a reserve:
    // an upload must not take the disk the recording needs.
    auto const cameraGrowth = cameraGrowthOnPrimary();
    auto const need = bytes * (1 + kUploadExpansion) + cameraGrowth + kUploadReserveBytes;
    auto const free = freeBytes();
    if (free < need)
    {
        auto const gb = [](std::uint64_t value) { return std::to_string(value / 1000000000ull) + "." + std::to_string(value / 100000000ull % 10); };
        return {507, "not enough free storage for this upload: about " + gb(need) + " GB needed (the file, its frames, the camera buffers' growth, a reserve), " +
                         gb(free) + " GB free"};
    }
    return {0, {}};
}

std::string Engine::admitExportFile(std::uint64_t bytes) const
{
    auto const cameraGrowth = cameraGrowthOnPrimary();
    auto const need = bytes + cameraGrowth + kUploadReserveBytes;
    auto const free = freeBytes();
    if (free < need)
    {
        auto const gb = [](std::uint64_t value) { return std::to_string(value / 1000000000ull) + "." + std::to_string(value / 100000000ull % 10); };
        return "not enough free storage for the exported file: about " + gb(need) + " GB needed (the file, the camera buffers' growth, a reserve), " + gb(free) +
               " GB free; the worker keeps the file for WORKER_KEEP_FILES_H";
    }
    return {};
}

std::uint64_t Engine::freeBytes() const
{
    struct statvfs st{};
    if (statvfs(config_.storageDir.c_str(), &st) != 0)
    {
        return 0;
    }
    return static_cast<std::uint64_t>(st.f_bavail) * static_cast<std::uint64_t>(st.f_frsize);
}

Catalog::Playlist const& Engine::currentPlaylist(int channel)
{
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    auto const key = runtime.playlistId + "#" + std::to_string(catalogVersion_);
    if (key != runtime.planKey)
    {
        runtime.planKey = key;
        runtime.plan = runtime.playlistId.empty() ? Catalog::Playlist{} : findPlaylist(catalog_, runtime.playlistId);
        runtime.planLengths.clear();
        runtime.planMaxTransition = 0;
        for (auto const& entry : runtime.plan.entries)
        {
            auto const clip = entryClip(catalog_, entry);
            runtime.planLengths.push_back(clip.id.empty() ? -1 : remainingNs(static_cast<std::int64_t>(clip.inNs), clip.outNs, entry.speed / (clip.timeScale > 0 ? clip.timeScale : 1.0)));
            runtime.planMaxTransition = std::max(runtime.planMaxTransition, transitionPlan(entry).length());
        }
        runtime.planAuxLength = runtime.plan.aux.source.empty() ? 0 : auxLength(runtime.plan.aux.source);
    }
    return runtime.plan;
}

void Engine::feedPickMeters(int channel, std::unique_lock<std::recursive_mutex>& lock, std::uint64_t positionNs, bool still)
{
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    auto const& ops = operators_.list();
    bool const primary = std::any_of(ops.begin(), ops.end(), [&](Operator const& op) { return op.primary() == channel; });
    if (!primary || runtime.liveMode)
    {
        // Live, the pick's meters are the cameras' own (writeOperator).
        runtime.pickMetersNs = 0;
        return;
    }
    auto const n = cameras_.size();
    runtime.pickMeters.resize(n);
    std::vector<std::vector<float>> levels(n);
    if (!still)
    {
        // Each camera's stored audio on the house frame of the position, from a frame within half a frame of it
        // (as the pick's own rule: a camera that recorded nothing there is silent).
        auto const period = std::max<std::int64_t>(1, framePeriodNs(config_.format.rateNum, config_.format.rateDen));
        auto const house = static_cast<std::uint64_t>(period);
        auto const at = (positionNs + house / 2) / house * house;
        std::vector<FrameRing const*> rings(n, nullptr);
        for (std::size_t i = 0; i < n; ++i)
        {
            if (config_.cameras[i].record)
            {
                rings[i] = &cameras_[i].ring;
            }
        }
        // The output thread never waits for the disk for a meter (1.8.7-lm.29): a camera whose audio there is not
        // read yet keeps its meter this grain, and the loader reads that camera's audio ahead (only the audio).
        runtime.pickAudioAhead.resize(n);
        double const speed = runtime.scheduler.speed;
        auto const span = static_cast<std::uint64_t>(static_cast<double>(kReadAheadNs) * std::max(1.0, std::fabs(speed)));
        bool const back = speed < 0;
        std::vector<bool> fed(n, true);
        lock.unlock();
        std::vector<std::size_t> unread;
        for (std::size_t i = 0; i < n; ++i)
        {
            if (rings[i] == nullptr)
            {
                continue;
            }
            auto const ns = rings[i]->nearestNs(at);
            if (ns != 0 && (ns > at ? ns - at : at - ns) <= house / 2)
            {
                if (rings[i]->resident(ns, false))
                {
                    levels[i] = rings[i]->findNearestAudio(ns);
                }
                else
                {
                    fed[i] = false;
                    unread.push_back(i);
                }
            }
        }
        lock.lock();
        for (std::size_t i = 0; i < n; ++i)
        {
            auto& ahead = runtime.pickAudioAhead[i];
            // Ahead of the position as the channel's own read-ahead, again when half of it is played; at once for a
            // camera whose audio was not there.
            bool const unreadHere = std::find(unread.begin(), unread.end(), i) != unread.end();
            bool const outside = at < ahead.first || at > ahead.second;
            bool const half = back ? at < ahead.first + span / 2 : at + span / 2 > ahead.second;
            if (rings[i] != nullptr && (unreadHere || outside || half) && (unreadHere || runtime.scheduler.playing))
            {
                auto const from = back ? at - std::min(at, span) : at;
                auto const to = back ? at : at + span;
                ahead = {from, to};
                readAhead_->request({channel, static_cast<int>(i) + 1, from, to, true, {}, ReadAhead::Priority::Meter});
            }
        }
        auto const ac = config_.audioChannels;
        for (std::size_t i = 0; i < n; ++i)
        {
            if (fed[i])
            {
                // Frames keep the channels of their time: the meter takes REPLAY_AUDIO_CHANNELS.
                runtime.pickMeters[i].feed(levels[i].empty() ? levels[i] : fitStoredAudio(levels[i]), ac);
            }
        }
        runtime.pickMetersNs = taiNowNs();
        return;
    }
    auto const ac = config_.audioChannels;
    for (std::size_t i = 0; i < n; ++i)
    {
        // Frames keep the channels of their time: the meter takes REPLAY_AUDIO_CHANNELS.
        runtime.pickMeters[i].feed(levels[i].empty() ? levels[i] : fitStoredAudio(levels[i]), ac);
    }
    runtime.pickMetersNs = taiNowNs();
}

void Engine::maybeStartTransition(int channel)
{
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    if (runtime.mix.active || runtime.liveMode || runtime.black || !runtime.scheduler.playing || runtime.playlistId.empty() || runtime.clipId.empty() ||
        !runtime.hasOut || runtime.entryGone)
    {
        return;
    }
    auto const period = runtime.scheduler.framePeriodNs;
    double const speed = runtime.scheduler.speed;
    auto const position = runtime.scheduler.positionNs;
    auto const out = static_cast<std::int64_t>(runtime.outNs);
    if (speed < kMinClipSpeed || period <= 0 || position >= out)
    {
        return; // at OUT finishClip cuts
    }
    // The grains that still show the outgoing entry, this one included.
    auto const left = static_cast<std::int64_t>(std::ceil(static_cast<double>(out - position) / (speed * static_cast<double>(period))));
    if (left > kMaxTransitionFrames)
    {
        return;
    }
    // Nothing to look up in a playlist without transitions, or long before its longest one.
    (void)currentPlaylist(channel);
    if (left > runtime.planMaxTransition)
    {
        return;
    }
    auto const list = runtime.plan;
    int const index = runtime.playlistIndex;
    if (list.id.empty() || index < 0 || index >= static_cast<int>(list.entries.size()))
    {
        return;
    }
    auto const& entry = list.entries[static_cast<std::size_t>(index)];
    auto const exists = [&](int i) { return !entryClip(catalog_, list.entries[static_cast<std::size_t>(i)]).id.empty(); };
    // The entry finishClip plays next: the idle playlist plays every entry on; otherwise `next` (or a looped
    // playlist's wrap) with auto-advance.
    int next = -1;
    if (runtime.idle)
    {
        std::vector<bool> present;
        for (int i = 0; i < static_cast<int>(list.entries.size()); ++i)
        {
            present.push_back(exists(i));
        }
        next = idleNext(present, index);
    }
    else
    {
        int later = playlistNext(list.entries, index);
        while (later >= 0 && !exists(later))
        {
            later = playlistNext(list.entries, later);
        }
        bool const wraps = list.loop && later < 0 && (entry.end == EndAction::Freeze || entry.end == EndAction::Black);
        bool const advances = (entry.end == EndAction::Next && entry.autoAdvance) || wraps;
        if (!advances)
        {
            return;
        }
        next = later;
        if (next < 0 && list.loop)
        {
            ClipRef first;
            next = firstPlayable(catalog_, list, first);
        }
    }
    if (next < 0)
    {
        return;
    }
    auto const& incoming = list.entries[static_cast<std::size_t>(next)];
    auto plan = transitionPlan(incoming);
    // A transition must complete before the incoming entry reaches its own OUT (finishClip there would cut the
    // mix off mid-crossfade): it takes at most the incoming entry's length less the default cut crossfade (so the
    // join after it still gets one), and at most the outgoing grains left when it starts late.
    if (auto const nextClip = catalog_.clip(incoming.clipId); !nextClip.id.empty() && nextClip.outNs > nextClip.inNs)
    {
        double const nextSpeed = std::max(kMinClipSpeed, incoming.speed);
        auto const frames = static_cast<int>(std::floor(static_cast<double>(nextClip.outNs - nextClip.inNs) / (nextSpeed * static_cast<double>(period))));
        int const most = std::max(1, std::min(frames - kDefaultCutAudioFrames, static_cast<int>(left)));
        plan.videoFrames = std::min(plan.videoFrames, most);
        plan.audioFrames = std::min(plan.audioFrames, most);
    }
    if (plan.length() == 0 || left > plan.length())
    {
        return;
    }
    ChannelRuntime::Mix mix;
    mix.scheduler = runtime.scheduler;
    mix.outNs = runtime.outNs;
    mix.videoFrames = plan.videoFrames;
    mix.audioFrames = plan.audioFrames;
    mix.audioTotal = static_cast<std::int64_t>(std::llround(static_cast<double>(plan.audioFrames) * 48000.0 * config_.format.rateDen / config_.format.rateNum));
    mix.ownAudio = runtime.ownAudio;
    mix.audio = audioOf(channel);
    mix.audioNs = runtime.audioNs;
    auto const outgoingClip = runtime.clipId;
    finishClip(channel);
    if (runtime.playlistIndex != next || !runtime.scheduler.playing || runtime.liveMode)
    {
        return;
    }
    mix.active = true;
    runtime.mix = mix;
    metrics_.inc("transitions_total", {{"channel", std::to_string(channel)}, {"kind", plan.videoFrames > 0 ? "mix" : "cut"}});
    logInfo("transition", {{"channel", std::to_string(channel)}, {"playlist", runtime.playlistId}, {"from", outgoingClip}, {"to", runtime.clipId},
                              {"frames", std::to_string(plan.videoFrames)}, {"audio_frames", std::to_string(plan.audioFrames)}});
}

std::string Engine::audioItemPath(std::string const& id) const
{
    return libraryDir_ + "/audio/" + id + ".f32";
}

std::int64_t Engine::auxLength(std::string const& source) const
{
    if (source.rfind(kAudioItemPrefix, 0) == 0)
    {
        return catalog_.audioItem(source).samples;
    }
    auto const clip = catalog_.clip(source);
    if (clip.id.empty() || clip.outNs < clip.inNs)
    {
        return 0;
    }
    auto const period = static_cast<std::uint64_t>(framePeriodNs(config_.format.rateNum, config_.format.rateDen));
    auto const first = clip.inNs / period;
    auto const frames = (clip.outNs - clip.inNs) / period + 1;
    return static_cast<std::int64_t>(audioSamplesUntil(first + frames, config_.format.rateNum, config_.format.rateDen) -
                                     audioSamplesUntil(first, config_.format.rateNum, config_.format.rateDen));
}

Engine::AuxFile::~AuxFile()
{
    if (fd >= 0)
    {
        ::close(fd);
    }
}

std::shared_ptr<Engine::AuxFile> Engine::openAuxFile(std::string const& path)
{
    {
        std::lock_guard lock{auxFilesMutex_};
        if (auto const it = auxFiles_.find(path); it != auxFiles_.end() && it->second->fd >= 0)
        {
            return it->second;
        }
    }
    // Opened without the lock: an open on a network volume can take a while, the output thread looks files up.
    auto file = std::make_shared<AuxFile>(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    std::lock_guard lock{auxFilesMutex_};
    auto& kept = auxFiles_[path];
    if (!kept || kept->fd < 0)
    {
        kept = file;
    }
    return kept;
}

std::shared_ptr<Engine::AuxFile> Engine::auxFile(std::string const& path, bool& known) const
{
    std::lock_guard lock{auxFilesMutex_};
    auto const it = auxFiles_.find(path);
    known = it != auxFiles_.end();
    return known ? it->second : nullptr;
}

void Engine::closeAuxFile(std::string const& path)
{
    std::lock_guard lock{auxFilesMutex_};
    auxFiles_.erase(path); // closed when the last reader lets go of it
}

namespace
{
// Reads `size` bytes at `offset` from the page cache only (RWF_NOWAIT): false when a page is not read from the disk
// yet. Past the end the rest stays as it is (zeros). A kernel that cannot be asked (EOPNOTSUPP) reads as before.
bool readCached(int fd, char* data, std::size_t size, std::uint64_t offset)
{
    std::size_t done = 0;
    while (done < size)
    {
        iovec io{data + done, size - done};
        auto n = ::preadv2(fd, &io, 1, static_cast<off_t>(offset + done), RWF_NOWAIT);
        if (n < 0 && errno == EOPNOTSUPP)
        {
            n = ::pread(fd, data + done, size - done, static_cast<off_t>(offset + done));
        }
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n < 0)
        {
            return errno != EAGAIN;
        }
        if (n == 0)
        {
            return true;
        }
        done += static_cast<std::size_t>(n);
    }
    return true;
}
} // namespace

bool Engine::readAuxSamples(std::string const& source, ClipRef const& clip, std::int64_t position, std::int64_t count, float* out) const
{
    // Called without the engine lock: the caller read the clip from the catalog; the rings have their own lock.
    if (count <= 0 || position < 0)
    {
        return true;
    }
    if (source.rfind(kAudioItemPrefix, 0) == 0)
    {
        bool known = false;
        auto const file = auxFile(audioItemPath(source), known);
        if (!known)
        {
            return false; // not opened yet: the loader opens it
        }
        if (file->fd < 0)
        {
            return true; // could not be opened: silence, as a short read
        }
        auto const bytes = static_cast<std::size_t>(count) * 2 * sizeof(float);
        thread_local std::vector<float> scratch;
        float* into = out;
        if (into == nullptr)
        {
            scratch.resize(static_cast<std::size_t>(count) * 2);
            into = scratch.data();
        }
        return readCached(file->fd, reinterpret_cast<char*>(into), bytes, static_cast<std::uint64_t>(position) * 2 * sizeof(float));
    }
    auto const* ring = clip.id.empty() ? nullptr : ringOf(clip.camera);
    if (ring == nullptr)
    {
        return true;
    }
    // The clip's frames carry the audio of their house frame (audioSamplesForFrame); sample frame `s` of the clip
    // is in clip frame f with U(f) <= s < U(f+1), U counted from the clip's IN frame.
    auto const num = config_.format.rateNum;
    auto const den = config_.format.rateDen;
    auto const period = static_cast<std::uint64_t>(framePeriodNs(num, den));
    auto const first = clip.inNs / period;
    auto const until = [&](std::int64_t f) {
        return static_cast<std::int64_t>(audioSamplesUntil(first + static_cast<std::uint64_t>(f), num, den) - audioSamplesUntil(first, num, den));
    };
    auto const frames = static_cast<std::int64_t>((clip.outNs - clip.inNs) / period + 1);
    auto f = static_cast<std::int64_t>(static_cast<double>(position) * num / (48000.0 * den));
    while (f > 0 && until(f) > position)
    {
        --f;
    }
    while (until(f + 1) <= position)
    {
        ++f;
    }
    // First whether every frame's audio is in memory: nothing is read when one is not.
    auto const firstFrame = f;
    for (auto g = f; g < frames && until(g) < position + count; ++g)
    {
        if (!ring->resident(clip.inNs + static_cast<std::uint64_t>(g) * period, false))
        {
            return false;
        }
    }
    if (out == nullptr)
    {
        return true;
    }
    f = firstFrame;
    std::int64_t done = 0;
    while (done < count && f < frames)
    {
        auto const start = until(f);
        auto const size = until(f + 1) - start;
        // The aux track is a stereo pair (mixAux puts it on the output's first two channels).
        auto const stored = ring->findNearestAudio(clip.inNs + static_cast<std::uint64_t>(f) * period);
        auto const audio = remapChannels(stored, storedAudioChannels(stored.size(), samplesPerFrame()), 2);
        for (auto s = position + done - start; s < size && done < count; ++s, ++done)
        {
            auto const i = static_cast<std::size_t>(s) * 2;
            auto const o = static_cast<std::size_t>(done) * 2;
            out[o] = i < audio.size() ? audio[i] : 0.f;
            out[o + 1] = i + 1 < audio.size() ? audio[i + 1] : 0.f;
        }
        ++f;
    }
    return true;
}

void Engine::requestAuxAhead(int channel, std::string const& source, ClipRef const& clip, std::int64_t from, std::int64_t to, bool urgent)
{
    if (to <= from || from < 0)
    {
        return;
    }
    ReadAhead::Request request;
    request.channel = channel;
    request.priority = ReadAhead::Priority::Aux;
    if (source.rfind(kAudioItemPrefix, 0) == 0)
    {
        request.file = audioItemPath(source);
        request.fromNs = static_cast<std::uint64_t>(from) * 2 * sizeof(float);
        request.toNs = static_cast<std::uint64_t>(to) * 2 * sizeof(float);
    }
    else
    {
        if (clip.id.empty())
        {
            return;
        }
        // The frames whose audio holds the samples: a frame early (a frame's samples start before its time).
        auto const period = static_cast<std::uint64_t>(framePeriodNs(config_.format.rateNum, config_.format.rateDen));
        auto const ns = [](std::int64_t samples) { return static_cast<std::uint64_t>(static_cast<double>(samples) * 1e9 / 48000.0); };
        request.camera = clip.camera;
        request.audioOnly = true;
        request.fromNs = clip.inNs + ns(from) - std::min(clip.inNs + ns(from), period);
        request.toNs = std::min(clip.outNs, clip.inNs + ns(to) + period);
    }
    readAhead_->request(std::move(request), urgent);
}

void Engine::mixAux(int channel, std::unique_lock<std::recursive_mutex>& lock, std::vector<float>& pcm, bool still, bool ownAudible, std::uint64_t outputTaiNs)
{
    auto& runtime = channels_[static_cast<std::size_t>(channel - 1)];
    auto const& list = currentPlaylist(channel);
    bool const onList = !runtime.liveMode && !runtime.playlistId.empty() && !list.id.empty() && !list.aux.source.empty();
    if (onList && (runtime.auxPlaylist != list.id || runtime.auxRestart || runtime.aux.source != list.aux.source))
    {
        // A playlist that starts (or another aux source): the aux starts at its beginning, faded in.
        runtime.auxPlaylist = list.id;
        runtime.auxPosition = 0;
        runtime.auxRun = 0;
        runtime.duck = {};
        runtime.auxGate = 1;
        runtime.auxHoldSinceNs = 0;
    }
    runtime.auxRestart = false;
    if (onList)
    {
        runtime.aux = list.aux;
    }
    bool const wanted = onList && !still;
    if ((!wanted && runtime.auxRun <= 0) || runtime.aux.source.empty())
    {
        runtime.auxRun = 0;
        runtime.auxHoldSinceNs = 0;
        runtime.auxGainDb = -120;
        if (!onList)
        {
            runtime.auxPlaylist.clear();
        }
        return;
    }
    auto const aux = runtime.aux;
    auto const length = aux.source == list.aux.source ? runtime.planAuxLength : auxLength(aux.source);
    auto const clip = aux.source.rfind(kAudioItemPrefix, 0) == 0 ? ClipRef{} : catalog_.clip(aux.source);
    // The time to the playlist's end (its countdown) for the end fade: none when it does not end. A looped or
    // idle playlist does not end: its countdown is only the end of this pass (no fade, no jump back at the wrap).
    std::int64_t remaining = -1;
    if (aux.fadeOutFrames > 0 && onList && !list.loop && !runtime.idle)
    {
        std::int64_t clipLeft = -1;
        remaining = countdowns(runtime, list, runtime.planLengths, clipLeft);
    }
    auto const fadeNs = static_cast<std::int64_t>(aux.fadeOutFrames) * framePeriodNs(config_.format.rateNum, config_.format.rateDen);
    auto const ac = static_cast<std::size_t>(config_.audioChannels);
    auto const frames = static_cast<std::int64_t>(pcm.size() / ac);
    auto const start = runtime.auxPosition;
    // The samples read ahead (1.8.7-lm.30): kReadAheadNs from the position, again when half of it is played, from
    // the start too when the aux loops past its end.
    auto const span = static_cast<std::int64_t>(kReadAheadNs / 1000000ull) * 48;
    if (length > 0 && (runtime.auxAheadSource != aux.source || start < runtime.auxAheadFrom || start + span / 2 > runtime.auxAheadTo))
    {
        runtime.auxAheadSource = aux.source;
        runtime.auxAheadFrom = start;
        runtime.auxAheadTo = start + span;
        requestAuxAhead(channel, aux.source, clip, start, std::min(length, start + span), false);
        if (aux.loop && start + span > length)
        {
            requestAuxAhead(channel, aux.source, clip, 0, std::min(length, start + span - length), false);
        }
    }
    lock.unlock();
    // `count` samples from `from`, from the source's start again when it loops: part(position, n, offset) for each
    // piece, false as soon as one is.
    auto const walk = [&](std::int64_t from, std::int64_t count, auto&& part) {
        std::int64_t done = 0;
        while (done < count && length > 0 && (from < length || aux.loop))
        {
            if (from >= length)
            {
                from = 0;
            }
            auto const n = std::min(count - done, length - from);
            if (!part(from, n, done))
            {
                return false;
            }
            done += n;
            from += n;
        }
        return true;
    };
    // The samples of this grain, read from memory only: the output thread never waits for the disk for them.
    std::vector<float> samples(static_cast<std::size_t>(frames) * 2, 0.f);
    std::vector<std::int64_t> where(static_cast<std::size_t>(frames), -1);
    auto position = start;
    bool const read = walk(start, frames, [&](std::int64_t at, std::int64_t n, std::int64_t offset) {
        if (!readAuxSamples(aux.source, clip, at, n, samples.data() + offset * 2))
        {
            return false;
        }
        for (std::int64_t i = 0; i < n; ++i)
        {
            where[static_cast<std::size_t>(offset + i)] = at + i;
        }
        position = at + n;
        return true;
    });
    // And whether the next grain's are there: when not, this grain fades the aux out, so a hold starts silent.
    bool const nextRead = read && walk(position, frames, [&](std::int64_t at, std::int64_t n, std::int64_t) { return readAuxSamples(aux.source, clip, at, n, nullptr); });
    if (!read)
    {
        std::fill(samples.begin(), samples.end(), 0.f);
        std::fill(where.begin(), where.end(), -1);
    }
    lock.lock();
    auto& rt = channels_[static_cast<std::size_t>(channel - 1)];
    // Samples not read yet: the aux holds its position (silent) and asks for them before anything queued, as the
    // played frames do (holdForDisk). After REPLAY_PLAYOUT_DISK_HOLD_MS (0: at once) it goes on silent instead, so
    // it does not fall behind the playlist; it never waits for the read.
    if (!read && length > 0)
    {
        position = start;
        if (rt.auxHoldSinceNs == 0)
        {
            rt.auxHoldSinceNs = outputTaiNs;
            rt.auxHoldAskedNs = 0;
            metrics_.inc("playout_aux_holds_total", {{"channel", std::to_string(channel)}});
            ++rt.auxHoldLog.unlogged;
            if (auto const count = rt.auxHoldLog.toLog(taiNowNs()); count != 0)
            {
                logWarn("playout_aux_hold", {{"channel", std::to_string(channel)}, {"holds", std::to_string(count)}, {"source", aux.source}});
            }
        }
        // Again every 250 ms while it holds (a queued request can be pushed out).
        if (rt.auxHoldAskedNs == 0 || outputTaiNs - rt.auxHoldAskedNs >= 250'000'000ull)
        {
            rt.auxHoldAskedNs = outputTaiNs;
            requestAuxAhead(channel, aux.source, clip, start, std::min(length, start + span), true);
        }
        metrics_.inc("playout_aux_hold_grains_total", {{"channel", std::to_string(channel)}});
        if (outputTaiNs - rt.auxHoldSinceNs >= static_cast<std::uint64_t>(config_.playoutDiskHoldMs) * 1'000'000ull)
        {
            position = start;
            (void)walk(start, frames, [&](std::int64_t at, std::int64_t n, std::int64_t) {
                position = at + n;
                return true;
            });
            rt.auxAheadSource.clear(); // read ahead from where it goes on
        }
    }
    else
    {
        rt.auxHoldSinceNs = 0;
    }
    double const gateFrom = read ? rt.auxGate : 0.0;
    double const gateTo = read && nextRead ? 1.0 : 0.0;
    rt.auxGate = gateTo;
    double const level = dbToGain(aux.levelDb);
    double const runStep = 1.0 / (2.0 * static_cast<double>(std::max<std::int64_t>(1, frames)));
    double const attack = aux.attackMs * 48.0;
    double const release = aux.releaseMs * 48.0;
    double duckGain = 1;
    double end = 1;
    for (std::int64_t i = 0; i < frames; ++i)
    {
        rt.auxRun = wanted ? std::min(1.0, rt.auxRun + runStep) : std::max(0.0, rt.auxRun - runStep);
        duckGain = rt.duck.next(ownAudible, aux.duckDb, attack, release);
        end = endFadeGain(remaining < 0 ? -1 : std::max<std::int64_t>(0, remaining - i * 1000000000 / 48000), fadeNs);
        auto const at = where[static_cast<std::size_t>(i)];
        double const edge = at < 0 ? 0.0 : edgeGain(at, length);
        double const gate = gateFrom + (gateTo - gateFrom) * static_cast<double>(i + 1) / static_cast<double>(frames);
        auto const gain = static_cast<float>(level * duckGain * end * edge * gate * rt.auxRun);
        auto const l = samples[static_cast<std::size_t>(2 * i)] * gain;
        auto const r = samples[static_cast<std::size_t>(2 * i + 1)] * gain;
        auto* o = pcm.data() + static_cast<std::size_t>(i) * ac;
        if (ac == 1)
        {
            o[0] += 0.5f * (l + r);
        }
        else
        {
            o[0] += l;
            o[1] += r;
        }
    }
    rt.auxPosition = aux.loop && length > 0 ? position % length : std::min(position, length);
    double const steady = level * duckGain * end;
    rt.auxGainDb = steady > 1e-6 ? 20.0 * std::log10(steady) : -120;
    (void)outputTaiNs;
}

std::int64_t Engine::countdowns(ChannelRuntime const& channel, Catalog::Playlist const& list, std::int64_t& clipLeft) const
{
    std::vector<std::int64_t> lengths;
    for (auto const& entry : list.entries)
    {
        auto const clip = entryClip(catalog_, entry);
        lengths.push_back(clip.id.empty() ? -1 : remainingNs(static_cast<std::int64_t>(clip.inNs), clip.outNs, entry.speed / (clip.timeScale > 0 ? clip.timeScale : 1.0)));
    }
    return countdowns(channel, list, lengths, clipLeft);
}

std::int64_t Engine::countdowns(ChannelRuntime const& channel, Catalog::Playlist const& list, std::vector<std::int64_t> const& lengths, std::int64_t& clipLeft) const
{
    clipLeft = -1;
    std::int64_t listLeft = -1;
    bool const onClip = !channel.liveMode && !channel.clipId.empty() && channel.hasOut;
    if (onClip)
    {
        clipLeft = channel.shot.state == ShotState::Ended || channel.black ? 0 : remainingNs(channel.scheduler.positionNs, channel.outNs, channel.scheduler.targetSpeed * channel.scheduler.rate);
    }
    if (onClip && !list.id.empty())
    {
        auto entries = list.entries;
        for (auto& entry : entries)
        {
            // The idle playlist plays every entry on.
            if (channel.idle)
            {
                entry.end = EndAction::Next;
            }
        }
        // An ended shot (stopped, or the playlist's last clip at its end) has nothing left.
        listLeft = clipLeft == 0 && channel.shot.state == ShotState::Ended
                       ? 0
                       : playlistRemainingNs(entries, lengths, channel.playlistIndex, clipLeft, framePeriodNs(config_.format.rateNum, config_.format.rateDen));
    }
    return listLeft;
}

std::string Engine::meterJson(PeakMeter const& meter, std::uint64_t fedNs) const
{
    // The peak of about the last 150 ms per side in dBFS; the floor once no grain came for half a second.
    auto const grains = meterGrains(framePeriodNs(config_.format.rateNum, config_.format.rateDen));
    auto db = fedNs != 0 && fedNs + 500000000ull >= taiNowNs() ? meter.peakDb(grains) : std::vector<float>{};
    db.resize(static_cast<std::size_t>(config_.audioChannels), PeakMeter::kFloorDb);
    std::ostringstream m;
    m << '[';
    for (std::size_t c = 0; c < db.size(); ++c)
    {
        m << (c != 0 ? "," : "") << std::round(db[c] * 10) / 10;
    }
    m << ']';
    return m.str();
}

std::string Engine::statusJson() const
{
    std::lock_guard lock{mutex_};
    std::ostringstream out;
    auto const period = framePeriodNs(config_.format.rateNum, config_.format.rateDen);
    auto const now = taiNowNs();
    auto const tc = [&](std::int64_t ns) {
        return jsonString(formatTimecode(static_cast<std::uint64_t>(std::max<std::int64_t>(0, ns)), config_.format.rateNum, config_.format.rateDen));
    };
    auto const routeState = [&](int camera, int phase, bool video) {
        auto const it = routes_.find(std::to_string(camera) + (video ? "v" : "a") + std::to_string(phase));
        return jsonString(it == routes_.end() ? std::string{} : it->second.state);
    };
    out << "{\"version\":\"" << REPLAY_VERSION << "\",\"mxl\":\"" << REPLAY_MXL_REVISION << "\",\"nmos_cpp\":\"" << REPLAY_NMOS_CPP_REVISION
        << "\",\"label\":" << jsonString(deviceLabel(config_)) << ",\"tai_ns\":" << now
        << ",\"frame_ns\":" << period
        << ",\"format\":" << jsonString(config_.format.token()) << ",\"gpu\":" << (gpuInterpolate() ? "true" : "false")
        << ",\"flow\":" << jsonString(flowModuleName(config_.flowModule)) << ",\"preset\":" << jsonString(presetName(config_.preset))
        << ",\"interp_method\":" << jsonString(config_.bidirectional ? "bidir" : "legacy") << ",\"flow_modules\":[\"dis-cuda\""
        << (gpuPictures(config_) && config_.offerNvof && nvofAvailable() ? ",\"nvof\"" : "") << "],\"nvof_grid\":" << nvofGridSize() << ",\"render_engines\":[" << [&] {
               std::string list;
               for (auto const& engine : renderEngines())
               {
                   list += (list.empty() ? "" : ",") + jsonString(engine);
               }
               return list;
           }() << "]"
        << ",\"storage_bps\":" << storageBps_ << ",\"free_bytes\":" << freeBytes() << ",\"jpeg\":\"" << jpegRuntimeBackend()
        << "\",\"jpeg_bit_depth\":" << jpegStorageBitDepth() << ",\"codec\":\"" << pictureCodecName(config_.codec) << "\"" << ",\"gpu_flows\":" << gpuFlowsStatus().json() << ",\"audio_channels\":" << config_.audioChannels
        << ",\"cameras\":[";
    for (std::size_t i = 0; i < cameras_.size(); ++i)
    {
        if (i != 0)
        {
            out << ',';
        }
        auto const& camera = cameras_[i];
        auto const& cfg = config_.cameras[i];
        out << "{\"index\":" << cfg.index << ",\"label\":" << jsonString(cfg.label) << ",\"colour\":" << jsonString(cfg.colour)
            << ",\"record\":" << (cfg.record ? "true" : "false") << ",\"phases\":" << cfg.phases << ",\"hfr_factor\":" << hfrFactor(cfg.index)
            << ",\"frames\":" << camera.ring.size() << ",\"dropped\":" << camera.dropped << ",\"phase_missing\":" << camera.phaseMissing
            << ",\"scaled\":" << (camera.scaled ? "true" : "false") << ",\"protected_bytes\":" << camera.ring.protectedBytes()
            << ",\"disk_bytes\":" << camera.ring.diskBytes() << ",\"segments\":" << camera.ring.segmentCount()
            << ",\"buffer_s\":" << camera.ring.bufferSeconds() << ",\"space_freed_bytes\":" << camera.ring.spaceFreedBytes()
            << ",\"storage_exhausted\":" << (camera.ring.spaceExhausted() ? "true" : "false")
            << ",\"tally\":" << camera.tally.numeric() << ",\"tally_state\":" << camera.tally.json();
        // The buffer on the timeline; recording: a frame within the last second.
        auto const newest = camera.ring.newestNs();
        out << ",\"oldest_ns\":" << camera.ring.oldestNs() << ",\"newest_ns\":" << newest << ",\"buffer_hours\":" << cfg.bufferHours
            << ",\"recording\":" << (cfg.record && newest != 0 && newest + 1000000000ull >= now ? "true" : "false")
            << ",\"last_frame_age_s\":" << lastFrameAge(newest, startedNs_, now)
            << ",\"audio_record\":" << (cfg.audio ? "true" : "false") << ",\"video_states\":[";
        for (int phase = 1; phase <= cfg.phases; ++phase)
        {
            out << (phase > 1 ? "," : "") << routeState(cfg.index, phase, true);
        }
        out << "],\"audio_state\":" << routeState(cfg.index, 1, false) << ",\"audio_peak_db\":" << meterJson(camera.meter, camera.meterNs) << '}';
    }
    out << "],\"channels\":[";
    for (std::size_t i = 0; i < channels_.size(); ++i)
    {
        if (i != 0)
        {
            out << ',';
        }
        auto const& channel = channels_[i];
        auto const& cfg = config_.channelList[i];
        out << "{\"index\":" << cfg.index << ",\"label\":" << jsonString(cfg.label) << ",\"live\":" << (channel.liveMode ? "true" : "false")
            << ",\"playing\":" << (channel.scheduler.playing ? "true" : "false") << ",\"speed\":" << channel.scheduler.speed
            << ",\"target_speed\":" << channel.scheduler.targetSpeed
            << ",\"position_ns\":" << channel.scheduler.positionNs << ",\"camera\":" << channel.scheduler.camera
            << ",\"motion\":" << jsonString(motionName(motionOf(static_cast<int>(i) + 1))) << ",\"flow\":" << jsonString(flowModuleName(cfg.flow)) << ",\"rate\":" << channel.scheduler.rate << ",\"audio\":" << jsonString(audioModeName(audioOf(static_cast<int>(i) + 1)))
            << ",\"channel_motion\":" << jsonString(motionName(cfg.motion)) << ",\"channel_audio\":" << jsonString(audioModeName(cfg.audio))
            << ",\"shot\":" << jsonString(shotStateName(channel.shot.state)) << ",\"clip\":" << jsonString(channel.clipId)
            << ",\"in_ns\":" << channel.inNs << ",\"out_ns\":" << channel.outNs << ",\"lock\":" << (cfg.lockToFirst ? "true" : "false")
            << ",\"has_in\":" << (channel.hasIn ? "true" : "false") << ",\"has_out\":" << (channel.hasOut ? "true" : "false")
            << ",\"black\":" << (channel.black ? "true" : "false") << ",\"timecode\":" << jsonString(channel.timecode)
            << ",\"tc_mode\":" << jsonString(tcModeName(cfg.timecode)) << ",\"position_tc\":" << tc(channel.scheduler.positionNs)
            << ",\"in_tc\":" << tc(static_cast<std::int64_t>(channel.inNs)) << ",\"out_tc\":" << tc(static_cast<std::int64_t>(channel.outNs))
            << ",\"shot_id\":" << jsonString(channel.shot.clipId) << ",\"playlist\":" << jsonString(channel.playlistId)
            << ",\"playlist_index\":" << (channel.entryGone ? -1 : channel.playlistIndex) << ",\"play_on_tally\":" << (cfg.playOnTally ? "true" : "false")
            << ",\"tally\":" << channel.tally.numeric() << ",\"tally_state\":" << channel.tally.json() << ",\"tally_play_ns\":" << channel.tallyPlayNs
            << ",\"idle_playlist\":" << jsonString(cfg.idlePlaylist) << ",\"idle\":" << (channel.idle ? "true" : "false");
        auto const owner = operators_.ownerOf(cfg.index);
        out << ",\"operator\":" << (owner == 0 ? std::string("null") : std::to_string(owner));
        // Shotbox countdowns (SPECIFICATION.md §8.1): playing time to OUT and to the playlist's end at the speed set; null
        // without a clip, or when the speed never gets there.
        std::int64_t clipLeft = -1;
        bool const onClip = !channel.liveMode && !channel.clipId.empty() && channel.hasOut;
        auto const list = onClip && !channel.playlistId.empty() ? findPlaylist(catalog_, channel.playlistId) : Catalog::Playlist{};
        std::int64_t const listLeft = countdowns(channel, list, clipLeft);
        // The entry Next (and the end of this one, when it goes on) takes; -1: none.
        out << ",\"playlist_next\":" << (list.id.empty() ? -1 : nextPlayable(list, channel.playlistIndex, list.loop || channel.idle));
        // A transition into the current entry (1.6.0) and the aux track.
        out << ",\"own_audio\":" << (channel.ownAudio ? "true" : "false") << ",\"transition\":";
        if (channel.mix.active)
        {
            out << "{\"kind\":\"" << (channel.mix.videoFrames > 0 ? "mix" : "cut") << "\",\"frames\":" << channel.mix.videoFrames
                << ",\"audio_frames\":" << channel.mix.audioFrames << ",\"done\":" << channel.mix.done << '}';
        }
        else
        {
            out << "null";
        }
        out << ",\"aux\":";
        if (!channel.auxPlaylist.empty() && channel.auxRun > 0 && !channel.aux.source.empty())
        {
            out << "{\"source\":" << jsonString(channel.aux.source) << ",\"gain_db\":" << std::round(channel.auxGainDb * 10) / 10
                << ",\"ducked\":" << (channel.duck.db < -0.05 ? "true" : "false") << ",\"position_ns\":" << channel.auxPosition * 1000000000 / 48000 << '}';
        }
        else
        {
            out << "null";
        }
        auto const nsOrNull = [](std::int64_t ns) { return ns < 0 ? std::string("null") : std::to_string(ns); };
        out << ",\"clip_remaining_ns\":" << nsOrNull(clipLeft) << ",\"playlist_remaining_ns\":" << nsOrNull(listLeft)
            << ",\"playlist_loop\":" << (list.loop ? "true" : "false") << ",\"audio_peak_db\":" << meterJson(channel.meter, channel.meterNs) << '}';
    }
    out << "],\"operators\":[";
    for (auto const& op : operators_.list())
    {
        out << (op.index > 1 ? "," : "");
        writeOperator(out, op);
    }
    out << "],\"preview\":" << previewStatusJson(config_, previewStatus_ ? previewStatus_() : PreviewStatus{})
        << ",\"workers\":" << workersJson() << ",\"local_jobs\":" << jsonString(localJobsName(config_.localJobs)) << '}';
    return out.str();
}
// ------------------------------------------------------------------------------------------- render ahead
// A clip's range at `speed`, rendered into a library clip (SPECIFICATION.md §7.4). Output picture n shows the
// clip at in + n · speed · period: an exact stored frame where that falls on one (copied as stored), else the
// pair around it at a phase, interpolated by the job's engine.

struct Engine::RenderJob
{
    std::string id;
    std::string clipId;
    std::string clipName;
    std::string engine;
    double speed = 0.25;
    InterpPreset preset = InterpPreset::Quality;
    std::string state = "queued";
    int framesDone = 0;
    int framesTotal = 0;
    std::string resultClipId;
    std::string error;
    std::uint64_t createdNs = 0;
    std::chrono::steady_clock::time_point started{};
    std::chrono::steady_clock::time_point finished{};
    std::atomic<bool> cancelled{false};
    // Held back by the on-air policy ("on_air") or not (empty); guarded by renderMutex_.
    std::string held;
    // Where it was asked to run: auto, local or a worker's name.
    std::string requestedWhere = "auto";
    // Where it runs: "local", a worker's name, or empty while queued; `worker` the worker's name or empty. Guarded by
    // renderMutex_.
    std::string where;
    std::string worker;
    // queued, sending, rendering, done, failed, cancelled; guarded by renderMutex_.
    std::string phase = "queued";
};

namespace
{
constexpr char const* kRifeHelper = "/usr/local/bin/mxl-replay-rife";
constexpr char const* kRifeModel = "/usr/local/share/mxl-replay/rife.onnx";

std::string rifeModelPath(Config const& config)
{
    return config.rifeModel.empty() ? std::string(kRifeModel) : config.rifeModel;
}

// The kept helper: the model loaded (and run once) at the house picture size, TensorRT engines cached with the
// recordings, so only the first start after an update builds one (minutes; renders fall back to waiting for it).
std::vector<std::string> rifeHelperArgs(Config const& config)
{
    return {kRifeHelper, "--serve", "--model", rifeModelPath(config), "--quality", std::to_string(config.jpegQuality), "--provider",
        config.rifeProvider, "--cache", config.storageDir + "/rife-cache", "--warm",
        std::to_string(config.format.width) + "x" + std::to_string(config.format.height)};
}

std::string engineLabel(std::string const& engine)
{
    return engine == "rife" ? "RIFE" : engine == "nvof" ? "NVOF" : "DIS";
}

using JobClock = std::chrono::steady_clock;

double clockSeconds(JobClock::time_point t)
{
    return std::chrono::duration<double>(t.time_since_epoch()).count();
}

// The on-air policy's decision for one job, asked at most every 100 ms (it takes the engine lock). A throttle
// without a rate (REPLAY_RENDER_MAX_FPS=0) holds nothing.
class HoldWatch
{
public:
    HoldWatch(std::function<JobHold()> query, double throttleFps)
        : query_(std::move(query))
        , fps_(throttleFps)
    {
    }
    JobHold at(JobClock::time_point now)
    {
        if (!asked_ || now - askedAt_ >= std::chrono::milliseconds(100))
        {
            asked_ = true;
            askedAt_ = now;
            hold_ = query_();
            if (hold_ == JobHold::Throttle && !(fps_ > 0))
            {
                hold_ = JobHold::None;
            }
        }
        return hold_;
    }
    [[nodiscard]] double fps() const { return fps_; }

private:
    std::function<JobHold()> query_;
    double fps_ = 0;
    bool asked_ = false;
    JobClock::time_point askedAt_{};
    JobHold hold_ = JobHold::None;
};

// Before each unit (a picture) of a job running on its own thread: waits as the on-air policy says. Pause waits
// while a channel plays; throttle waits out the pacer. `setHeld` shows the hold in the job, `addHeld` counts the time
// waited. False: the job was cancelled meanwhile.
bool waitOnAir(HoldWatch& watch, JobPacer& pacer, std::atomic<bool> const& cancelled, std::function<void(bool)> const& setHeld,
    std::function<void(double)> const& addHeld)
{
    bool paced = false;
    JobClock::time_point until{};
    while (true)
    {
        if (cancelled.load())
        {
            return false;
        }
        auto const now = JobClock::now();
        auto const hold = watch.at(now);
        setHeld(hold != JobHold::None);
        if (hold == JobHold::None)
        {
            pacer.reset();
            return true;
        }
        if (hold == JobHold::Throttle)
        {
            if (!paced)
            {
                paced = true;
                until = now + std::chrono::duration_cast<JobClock::duration>(std::chrono::duration<double>(pacer.next(clockSeconds(now))));
            }
            if (now >= until)
            {
                return true;
            }
        }
        else
        {
            // Paused: the pace starts again when it runs.
            pacer.reset();
            paced = false;
        }
        auto step = std::chrono::duration_cast<JobClock::duration>(std::chrono::milliseconds(100));
        if (hold == JobHold::Throttle)
        {
            step = std::min(step, until - now);
        }
        std::this_thread::sleep_for(step);
        addHeld(std::chrono::duration<double>(JobClock::now() - now).count());
    }
}
} // namespace

JobHold Engine::jobHold(std::string const& ownClipId) const
{
    if (config_.jobsOnAir == JobsOnAir::Run)
    {
        return JobHold::None;
    }
    std::vector<ChannelActivity> channels;
    {
        std::lock_guard lock{mutex_};
        channels.reserve(channels_.size());
        for (auto const& channel : channels_)
        {
            channels.push_back(ChannelActivity{channel.liveMode, channel.scheduler.playing, channel.black, channel.clipId, channel.playlistId});
        }
    }
    return onAirHold(config_.jobsOnAir, channels, ownClipId);
}

void Engine::removeUnfinishedRenders()
{
    // Under mutex_, with the library open. A render holds the library's tail from its clip's IN while it runs, so
    // the frames from there on are its own; they are discarded unless another library clip reaches there (kept then).
    auto const removed = catalog_.removeUnfinishedRenders();
    if (removed.empty())
    {
        return;
    }
    ++catalogVersion_;
    auto const clips = catalog_.clips();
    for (auto const& clip : removed)
    {
        bool const shared = std::any_of(clips.begin(), clips.end(), [&](ClipRef const& other) {
            return other.camera == kLibraryCamera && other.outNs >= clip.inNs;
        });
        std::size_t discarded = 0;
        if (!shared && clip.camera == kLibraryCamera && library_)
        {
            library_->unprotect(clip.inNs, std::numeric_limits<std::uint64_t>::max());
            discarded = library_->discardFrom(clip.inNs);
        }
        logInfo("render_clip_removed", {{"clip", clip.id}, {"name", clip.name}, {"discarded", std::to_string(discarded)}});
    }
}

bool Engine::localRifePossible() const
{
    std::error_code ec;
    // The helper reads the stored pictures itself: with REPLAY_GPU=rife it has the GPU and this process none.
    bool const gpu = gpuPictures(config_) || (config_.gpuUse == "rife" && config_.codec == PictureCodec::Jpeg);
    return gpu && std::filesystem::exists(kRifeHelper, ec) && std::filesystem::exists(rifeModelPath(config_), ec);
}

std::string Engine::workersJson() const
{
    return workers_ ? workers_->json() : std::string("[]");
}

bool Engine::validWhere(std::string const& where) const
{
    return where == "auto" || where == "local" || (workers_ && workers_->has(where));
}

void Engine::pollWorkers()
{
    if (workers_)
    {
        workers_->pollNow();
    }
}

std::vector<StoredFrame> Engine::storedFrames(int camera, std::uint64_t fromNs, std::uint64_t toNs) const
{
    std::vector<StoredFrame> out;
    auto const* ring = ringOf(camera);
    if (ring == nullptr)
    {
        return out;
    }
    auto found = ring->findAtOrBefore(fromNs);
    if (!found || found->taiNs < fromNs)
    {
        found = ring->findAfter(fromNs > 0 ? fromNs - 1 : 0);
    }
    while (found && found->taiNs <= toNs)
    {
        auto const tai = found->taiNs;
        out.push_back(std::move(*found));
        found = ring->findAfter(tai);
    }
    return out;
}

std::vector<std::string> Engine::renderEngines() const
{
    std::vector<std::string> engines;
    // RIFE renders run on a worker too (docs/plans/remote-workers.md): offered when one is configured.
    if (localRifePossible() || (workers_ && !workers_->empty()))
    {
        engines.emplace_back("rife");
    }
    if (!gpuPictures(config_))
    {
        return engines;
    }
    // NVOF and DIS renders are kept for comparison only (REPLAY_RENDER_ENGINES=all): next to RIFE their pictures
    // were not worth the render on the A4000 test (DIS soft and wrong at edges, NVOF no better).
    if (config_.offerNvof)
    {
        if (nvofAvailable())
        {
            engines.emplace_back("nvof");
        }
        engines.emplace_back("dis");
    }
    return engines;
}

void Engine::startRenderWorker()
{
    // With render workers (REPLAY_WORKERS) the renders go there: the helper starts with the first local one (a
    // fallback), so it does not hold GPU memory here for nothing; with REPLAY_LOCAL_JOBS=never it never starts.
    if (!localRifePossible() || (workers_ && !workers_->empty()))
    {
        return;
    }
    if (!rifeWorker_->start())
    {
        logWarn("rife_helper_start_failed", {{"helper", kRifeHelper}});
    }
}

std::string Engine::startRender(RenderRequest const& request, std::string& error)
{
    auto const engines = renderEngines();
    if (std::find(engines.begin(), engines.end(), request.engine) == engines.end())
    {
        error = "engine must be one of the render engines (" + [&] {
            std::string list;
            for (auto const& e : engines)
            {
                list += (list.empty() ? "" : ", ") + e;
            }
            return list.empty() ? std::string("none: no GPU") : list;
        }() + ")";
        return {};
    }
    if (!(request.speed >= 0.05 && request.speed <= 1.0))
    {
        error = "speed must be 0.05 to 1";
        return {};
    }
    auto const where = request.where.empty() ? std::string("auto") : request.where;
    if (!validWhere(where))
    {
        error = "unknown worker " + where + " (where is auto, local or a worker's name)";
        return {};
    }
    if (request.engine != "rife" && where != "auto" && where != "local")
    {
        error = "only rife renders run on a worker";
        return {};
    }
    if (request.engine == "rife" && where == "local" && !localRifePossible())
    {
        error = "this server cannot render rife itself (no RIFE helper, model or GPU)";
        return {};
    }
    auto job = std::make_shared<RenderJob>();
    job->requestedWhere = where;
    {
        std::lock_guard lock{mutex_};
        auto const clip = catalog_.clip(request.clipId);
        if (clip.id.empty())
        {
            error = "not found: clip " + request.clipId;
            return {};
        }
        if (clip.outNs <= clip.inNs)
        {
            error = "the clip has no range";
            return {};
        }
        job->clipName = clip.name;
    }
    job->clipId = request.clipId;
    job->engine = request.engine;
    job->speed = request.speed;
    job->preset = request.preset;
    job->createdNs = taiNowNs();
    {
        std::lock_guard lock{renderMutex_};
        job->id = "render-" + std::to_string(renderSerial_++);
        renderJobs_.insert(renderJobs_.begin(), job);
        if (renderJobs_.size() > 50)
        {
            renderJobs_.resize(50);
        }
        if (!renderThread_.joinable())
        {
            renderStop_ = false;
            renderThread_ = std::thread([this] { renderLoop(); });
        }
    }
    renderCv_.notify_all();
    logInfo("render_queued", {{"id", job->id}, {"clip", job->clipId}, {"engine", job->engine}, {"speed", std::to_string(job->speed)}});
    return job->id;
}

bool Engine::cancelRender(std::string const& id)
{
    std::lock_guard lock{renderMutex_};
    auto const it = std::find_if(renderJobs_.begin(), renderJobs_.end(), [&](auto const& job) { return job->id == id; });
    if (it == renderJobs_.end())
    {
        return false;
    }
    (*it)->cancelled.store(true);
    (*it)->phase = "cancelled";
    if ((*it)->state == "running" && (*it)->engine == "rife")
    {
        // The kept helper stops its render (a held one too) and stays; nothing when the render runs on a worker or
        // has not reached the helper yet (it sees the flag set above).
        rifeWorker_->cancel();
    }
    renderJobs_.erase(it);
    return true;
}

std::string Engine::renderJobJson(RenderJob const& job)
{
    double seconds = 0;
    if (job.state == "running")
    {
        seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - job.started).count();
    }
    else if (job.state == "done" || job.state == "failed")
    {
        seconds = std::chrono::duration<double>(job.finished - job.started).count();
    }
    double const progress = job.framesTotal > 0 ? static_cast<double>(job.framesDone) / job.framesTotal : 0.0;
    std::ostringstream out;
    out << "{\"id\":" << jsonString(job.id) << ",\"clip_id\":" << jsonString(job.clipId) << ",\"clip_name\":" << jsonString(job.clipName)
        << ",\"engine\":" << jsonString(job.engine) << ",\"speed\":" << job.speed << ",\"preset\":" << jsonString(presetName(job.preset))
        << ",\"state\":" << jsonString(job.state) << ",\"progress\":" << progress << ",\"frames_done\":" << job.framesDone
        << ",\"frames_total\":" << job.framesTotal << ",\"result_clip_id\":" << (job.resultClipId.empty() ? "null" : jsonString(job.resultClipId))
        << ",\"error\":" << (job.error.empty() ? "null" : jsonString(job.error)) << ",\"created_ns\":" << job.createdNs << ",\"seconds\":" << seconds
        << ",\"fps\":" << (seconds > 0 ? job.framesDone / seconds : 0.0) << ",\"held\":" << (job.held.empty() ? "null" : jsonString(job.held))
        << ",\"where\":" << (job.where.empty() ? "null" : jsonString(job.where)) << ",\"worker\":" << (job.worker.empty() ? "null" : jsonString(job.worker))
        << ",\"phase\":" << jsonString(job.phase) << '}';
    return out.str();
}

std::string Engine::rendersJson() const
{
    std::lock_guard lock{renderMutex_};
    std::string out = "[";
    for (auto const& job : renderJobs_)
    {
        out += (out.size() > 1 ? "," : "") + renderJobJson(*job);
    }
    return out + "]";
}

std::string Engine::renderJson(std::string const& id) const
{
    std::lock_guard lock{renderMutex_};
    for (auto const& job : renderJobs_)
    {
        if (job->id == id)
        {
            return renderJobJson(*job);
        }
    }
    return "null";
}

void Engine::stopRenders()
{
    {
        std::lock_guard lock{renderMutex_};
        renderStop_ = true;
        for (auto const& job : renderJobs_)
        {
            job->cancelled.store(true);
        }
    }
    renderCv_.notify_all();
    // A render waiting for the helper ends when the helper does.
    rifeWorker_->stop();
    if (renderThread_.joinable())
    {
        renderThread_.join();
    }
}

void Engine::renderLoop()
{
    gpuPrepareThread(GpuPriority::Flow);
    // Below the recorder, the playout and the previews (docs/plans/remote-workers.md §9.2); the RIFE helper too.
    lowerJobPriority("render");
    while (true)
    {
        std::shared_ptr<RenderJob> job;
        {
            std::unique_lock lock{renderMutex_};
            renderCv_.wait(lock, [&] {
                return renderStop_ || std::any_of(renderJobs_.begin(), renderJobs_.end(), [](auto const& j) { return j->state == "queued"; });
            });
            if (renderStop_)
            {
                return;
            }
            // The oldest queued job (the list is newest first).
            for (auto it = renderJobs_.rbegin(); it != renderJobs_.rend(); ++it)
            {
                if ((*it)->state == "queued")
                {
                    job = *it;
                    break;
                }
            }
        }
        // Where it runs (docs/plans/remote-workers.md §3). Without workers: here, as always. A job that must wait for a
        // worker (REPLAY_LOCAL_JOBS=never) stays queued and asks again every second; the jobs behind it wait too,
        // since the library takes one appending render at a time.
        JobRoute route;
        bool waited = false;
        while (true)
        {
            route = routeRender(*job);
            if (route.kind != JobRoute::Kind::Wait)
            {
                break;
            }
            if (!waited)
            {
                waited = true;
                logInfo("render_waits_for_worker", {{"id", job->id}, {"reason", route.reason}});
            }
            std::unique_lock lock{renderMutex_};
            renderCv_.wait_for(lock, std::chrono::seconds(1), [&] { return renderStop_ || job->cancelled.load(); });
            if (renderStop_)
            {
                return;
            }
            if (job->cancelled.load())
            {
                break;
            }
        }
        {
            std::lock_guard lock{renderMutex_};
            job->started = std::chrono::steady_clock::now();
            if (job->cancelled.load())
            {
                job->state = "cancelled";
                job->phase = "cancelled";
                job->finished = job->started;
                continue;
            }
            if (route.kind == JobRoute::Kind::Fail)
            {
                job->state = "failed";
                job->phase = "failed";
                job->error = route.reason;
                job->finished = job->started;
                logWarn("render_failed", {{"id", job->id}, {"error", route.reason}});
                continue;
            }
            job->state = "running";
            job->where = route.kind == JobRoute::Kind::Remote ? route.worker : std::string("local");
            job->worker = route.kind == JobRoute::Kind::Remote ? route.worker : std::string{};
            job->phase = route.kind == JobRoute::Kind::Remote ? "sending" : "rendering";
        }
        if (route.kind == JobRoute::Kind::Local && workers_ && !route.reason.empty())
        {
            // A worker was wanted but none could take it: here instead (REPLAY_LOCAL_JOBS=fallback).
            metrics_.inc("worker_fallbacks_total", {{"kind", "render"}});
            logInfo("render_runs_here", {{"id", job->id}, {"reason", route.reason}});
        }
        std::string error;
        bool const ok = runRender(*job, error);
        {
            std::lock_guard lock{renderMutex_};
            job->finished = std::chrono::steady_clock::now();
            job->state = job->cancelled.load() ? "cancelled" : ok ? "done" : "failed";
            job->phase = job->state;
            job->held.clear();
            job->error = ok ? std::string{} : error;
        }
        auto const seconds = std::chrono::duration<double>(job->finished - job->started).count();
        if (ok)
        {
            logInfo("render_done", {{"id", job->id}, {"clip", job->resultClipId}, {"frames", std::to_string(job->framesTotal)}, {"seconds", std::to_string(seconds)}});
        }
        else
        {
            logWarn("render_failed", {{"id", job->id}, {"error", error}});
        }
    }
}

JobRoute Engine::routeRender(RenderJob const& job, std::vector<std::string> const& exclude) const
{
    if (!workers_ || job.engine != "rife")
    {
        // As without workers: here (DIS and NVOF renders always).
        return JobRoute{};
    }
    return routeJob(job.requestedWhere, workers_->health(), config_.localJobs, localRifePossible(), exclude);
}

bool Engine::runRender(RenderJob& job, std::string& error)
{
    ClipRef clip;
    {
        std::lock_guard lock{mutex_};
        clip = catalog_.clip(job.clipId);
    }
    auto const* ring = clip.id.empty() ? nullptr : ringOf(clip.camera);
    if (ring == nullptr)
    {
        error = "the clip or its camera is gone";
        return false;
    }
    auto const period = static_cast<double>(framePeriodNs(config_.format.rateNum, config_.format.rateDen));
    auto const range = static_cast<double>(clip.outNs - clip.inNs);
    int const total = static_cast<int>(std::floor(range / (job.speed * period) + 1e-6)) + 1;
    {
        std::lock_guard lock{renderMutex_};
        job.framesTotal = total;
    }
    // Each output picture: the stored pair around its moment and the phase between them.
    struct Pick
    {
        std::uint64_t a = 0;
        std::uint64_t b = 0;
        float phase = 0.f;
    };
    std::vector<Pick> picks;
    picks.reserve(static_cast<std::size_t>(total));
    std::map<std::uint64_t, StoredFrame> frames;
    auto frameAtOrBefore = [&](std::uint64_t t) -> StoredFrame const* {
        auto found = ring->findAtOrBefore(t);
        if (!found || found->taiNs < clip.inNs)
        {
            found = ring->findNearest(t);
        }
        if (!found)
        {
            return nullptr;
        }
        auto const tai = found->taiNs;
        return &frames.try_emplace(tai, std::move(*found)).first->second;
    };
    for (int n = 0; n < total; ++n)
    {
        auto const moment = static_cast<std::uint64_t>(static_cast<double>(clip.inNs) + n * job.speed * period);
        auto const* a = frameAtOrBefore(moment);
        if (a == nullptr || a->jpeg.empty())
        {
            error = "a frame of the clip is not in the buffer any more";
            return false;
        }
        Pick pick{a->taiNs, a->taiNs, 0.f};
        auto const offset = moment > a->taiNs ? moment - a->taiNs : 0;
        if (offset > period * 0.02)
        {
            auto next = ring->findAfter(a->taiNs);
            if (next && next->taiNs <= clip.outNs + static_cast<std::uint64_t>(period) && !next->jpeg.empty())
            {
                pick.b = next->taiNs;
                pick.phase = static_cast<float>(std::clamp(static_cast<double>(offset) / static_cast<double>(next->taiNs - a->taiNs), 0.0, 1.0));
                frames.try_emplace(next->taiNs, std::move(*next));
                if (pick.phase > 0.98f)
                {
                    // Practically the next frame: show it as stored.
                    pick.a = pick.b;
                    pick.phase = 0.f;
                }
            }
        }
        picks.push_back(pick);
    }
    // The result clip exists from here on and grows as its pictures are rendered, in order, into the library: it can be
    // played while it renders (beyond the render head playout shows the source, blended, at the same moment). The
    // library only appends, so uploads wait for the render (they take the same lock).
    auto const periodNs = static_cast<std::uint64_t>(period);
    std::unique_lock serial{uploadMutex_};
    // Cleared when the render lets the library go (declared after `serial`: before the unlock).
    struct LibraryHeldReset
    {
        std::atomic<bool>& held;
        ~LibraryHeldReset() { held.store(false); }
    } const libraryHeldReset{libraryHeld_};
    auto const origin = (library_->newestNs() / periodNs + 1) * periodNs;
    constexpr std::uint64_t kOpenEnd = std::numeric_limits<std::uint64_t>::max();
    library_->protect(origin, kOpenEnd);
    ClipRef result;
    result.camera = kLibraryCamera;
    result.inNs = origin;
    result.outNs = origin + static_cast<std::uint64_t>(total - 1) * periodNs;
    // Plays at its render speed by default (real time, so every rendered frame shows once): the smooth slow motion it
    // was made for. 100 % plays the action as it happened.
    result.speed = job.speed;
    result.motion = "repeat";
    result.audio = "mute";
    result.library = true;
    result.tags = tagIdsFor("rendered, " + job.engine);
    result.end = EndAction::Freeze;
    // Stored frames 1 / speed per real frame: plays as it happened at 100 %, every rendered frame at the render speed.
    result.timeScale = job.speed;
    // Until the last picture is stored: a restart in between removes the clip (removeUnfinishedRenders).
    result.renderState = "rendering";
    {
        std::lock_guard lock{mutex_};
        result.id = "render-clip-" + std::to_string(clipSerial_++);
        auto const percent = static_cast<int>(std::lround(job.speed * 100));
        result.name = job.clipName + " · " + std::to_string(percent) + " % " + engineLabel(job.engine);
        catalog_.upsertClip(result);
        ++catalogVersion_;
        renderLinks_[result.id] = RenderLink{clip.camera, clip.inNs, job.speed, origin, 0, false};
    }
    {
        std::lock_guard lock{renderMutex_};
        job.resultClipId = result.id;
    }
    std::size_t pushed = 0;
    auto progress = [&](int done) {
        std::lock_guard lock{renderMutex_};
        job.framesDone = done;
    };
    // The next picture into the library, and the render head forward.
    auto push = [&](std::vector<std::uint8_t> picture) {
        StoredFrame frame;
        frame.taiNs = origin + pushed * periodNs;
        frame.jpeg = std::move(picture);
        if (!library_->push(std::move(frame)))
        {
            return false;
        }
        ++pushed;
        {
            std::lock_guard lock{mutex_};
            auto& link = renderLinks_[result.id];
            link.headNs = origin + (pushed - 1) * periodNs;
            link.any = true;
        }
        progress(static_cast<int>(pushed));
        return true;
    };
    // A failed or cancelled render leaves nothing: the clip and its frames go.
    auto fail = [&](std::string why) {
        error = std::move(why);
        {
            std::lock_guard lock{mutex_};
            renderLinks_.erase(result.id);
            catalog_.deleteClip(result.id);
            ++catalogVersion_;
        }
        {
            std::lock_guard lock{renderMutex_};
            job.resultClipId.clear();
        }
        library_->unprotect(origin, kOpenEnd);
        library_->discardFrom(origin);
        return false;
    };
    auto const quality = config_.jpegQuality;
    // The on-air policy (docs/plans/remote-workers.md §9.4): a channel playing this render's own clip does not count.
    HoldWatch holdWatch([this, id = result.id] { return jobHold(id); }, config_.renderMaxFps);
    JobPacer pacer(config_.renderMaxFps);
    auto setHeld = [&](bool held) {
        libraryHeld_.store(held);
        std::lock_guard lock{renderMutex_};
        job.held = held ? "on_air" : "";
    };
    auto addHeld = [&](double seconds) { metrics_.inc("jobs_held_seconds_total", {{"kind", "render"}}, seconds); };
    if (job.engine == "rife")
    {
        // For each pick: its place among the in-betweens (-1: a stored frame as it is). The in-betweens are made here
        // (the RIFE helper) or on a worker (docs/plans/remote-workers.md §6.2), in this order either way.
        std::vector<int> order(picks.size(), -1);
        int interpolated = 0;
        for (std::size_t i = 0; i < picks.size(); ++i)
        {
            if (picks[i].phase > 0.f)
            {
                order[i] = interpolated++;
            }
        }
        // The next in-between the library needs: the render head.
        auto headIndex = [&] {
            for (auto i = pushed; i < picks.size(); ++i)
            {
                if (order[i] >= 0)
                {
                    return order[i];
                }
            }
            return interpolated;
        };
        // The stored frames up to the next in-between.
        auto pushStored = [&] {
            while (pushed < picks.size() && order[pushed] < 0)
            {
                if (!push(frames[picks[pushed].a].jpeg))
                {
                    return false;
                }
            }
            return true;
        };
        // The in-betweens from `startIndex` on, here: the stored pictures to a scratch directory, a manifest, the
        // helper. False after fail().
        auto runLocalRife = [&](int startIndex) -> bool {
            // The stored pictures to a scratch directory, a manifest of the in-betweens, the helper renders them in order.
            auto const dir = config_.storageDir + "/render-tmp/" + job.id;
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
            std::filesystem::create_directories(dir, ec);
            if (ec)
            {
                return fail("cannot create " + dir);
            }
            struct Cleanup
            {
                std::string dir;
                ~Cleanup()
                {
                    std::error_code ignored;
                    std::filesystem::remove_all(dir, ignored);
                }
            } cleanup{dir};
            auto const sourcePath = [&](std::uint64_t tai) { return dir + "/s" + std::to_string(tai) + ".pic"; };
            for (auto const& [tai, frame] : frames)
            {
                std::ofstream out(sourcePath(tai), std::ios::binary);
                out.write(reinterpret_cast<char const*>(frame.jpeg.data()), static_cast<std::streamsize>(frame.jpeg.size()));
            }
            // The in-betweens from `startIndex` on (all of them, or the rest after a worker gave up).
            int remaining = 0;
            {
                std::ofstream manifest(dir + "/manifest.txt");
                for (std::size_t i = 0; i < picks.size(); ++i)
                {
                    if (order[i] >= startIndex)
                    {
                        manifest << sourcePath(picks[i].a) << ' ' << sourcePath(picks[i].b) << ' ' << picks[i].phase << ' ' << dir << "/o" << i << ".pic\n";
                        ++remaining;
                    }
                }
            }
            // Everything ready (stored frames, and in-betweens the helper finished: `done` of them after `startIndex`) into
            // the library, in order.
            auto pushReady = [&](int doneSince) {
                int const done = startIndex + doneSince;
                while (pushed < picks.size())
                {
                    auto const i = pushed;
                    if (order[i] < 0)
                    {
                        if (!push(frames[picks[i].a].jpeg))
                        {
                            return false;
                        }
                        continue;
                    }
                    if (order[i] >= done)
                    {
                        return true;
                    }
                    std::ifstream in(dir + "/o" + std::to_string(i) + ".pic", std::ios::binary);
                    std::vector<std::uint8_t> picture((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                    if (picture.empty() || !push(std::move(picture)))
                    {
                        return false;
                    }
                }
                return true;
            };
            if (!pushReady(0))
            {
                return fail("the rendered clip could not be stored");
            }
            if (remaining > 0)
            {
                // The kept helper (mxl-replay-rife --serve) renders them: each finished in-between goes into the library
                // at once (with the stored frames up to the next one), so the clip plays up to there. The on-air policy
                // (docs/plans/remote-workers.md §9.4) holds the render between pictures with the helper's "pause" and
                // lets it go on with "resume": held while a channel plays, or as long as the pictures stored run ahead of
                // REPLAY_RENDER_MAX_FPS. Not SIGSTOP: the helper outlives the render (the next one must not find it
                // stopped), a stopped helper takes neither a cancel nor a SIGTERM, and stopping it frees nothing on the
                // GPU. The pictures already on their way when it is held still finish (a few at most).
                bool stored = true;
                JobHold hold = JobHold::None;
                JobClock::time_point resumeAt{};
                auto lastTick = JobClock::now();
                auto applyPolicy = [&] {
                    auto const now = JobClock::now();
                    if (rifeWorker_->paused())
                    {
                        addHeld(std::chrono::duration<double>(now - lastTick).count());
                    }
                    lastTick = now;
                    hold = holdWatch.at(now);
                    if (hold != JobHold::Throttle)
                    {
                        pacer.reset();
                        resumeAt = {};
                    }
                    setHeld(hold != JobHold::None);
                    rifeWorker_->pause(!job.cancelled.load() && (hold == JobHold::Pause || (hold == JobHold::Throttle && now < resumeAt)));
                };
                RifeWorker::Control control;
                control.cancelled = &job.cancelled;
                control.tick = applyPolicy;
                // Fine enough to pace a few pictures a second (the channels are asked at most every 100 ms).
                control.tickMs = 20;
                auto const result = rifeWorker_->render(
                    dir + "/manifest.txt",
                    [&](int done) {
                        if (!stored)
                        {
                            return;
                        }
                        auto const before = pushed;
                        stored = pushReady(done);
                        if (!stored)
                        {
                            rifeWorker_->cancel();
                            return;
                        }
                        if (hold == JobHold::Throttle)
                        {
                            // Each picture stored takes its slot of the pace; the helper is held until the last one's.
                            auto const at = JobClock::now();
                            for (auto k = before; k < pushed; ++k)
                            {
                                resumeAt = at + std::chrono::duration_cast<JobClock::duration>(std::chrono::duration<double>(pacer.next(clockSeconds(at))));
                            }
                        }
                    },
                    control);
                if (job.cancelled.load())
                {
                    return fail("cancelled");
                }
                if (result.outcome == RifeWorker::Outcome::Failed)
                {
                    return fail("RIFE: " + result.error + " (see the replay log)");
                }
                if (!stored || result.outcome != RifeWorker::Outcome::Done || !pushReady(remaining))
                {
                    return fail("the rendered clip could not be stored");
                }
            }
            return true;
        };
        auto setWhere = [&](std::string const& worker, char const* phase) {
            std::lock_guard lock{renderMutex_};
            job.where = worker.empty() ? std::string("local") : worker;
            job.worker = worker;
            job.phase = phase;
        };
        // On a worker while one is there (§6.3): after its retries run out, the next healthy worker, else here from the
        // render head (REPLAY_LOCAL_JOBS=fallback), else the render fails.
        std::string worker;
        {
            std::lock_guard lock{renderMutex_};
            worker = job.worker;
        }
        std::vector<std::string> givenUp;
        while (!worker.empty())
        {
            auto client = workers_ ? workers_->client(worker) : nullptr;
            if (!client)
            {
                return fail("unknown worker " + worker);
            }
            RemoteRenderTask task;
            task.key = remoteJobKey(job.id);
            task.spec.engine = "rife";
            // The helper writes JPEG at REPLAY_JPEG_QUALITY here; the worker's the same.
            task.spec.codec = "jpeg";
            task.spec.quality = quality;
            task.spec.width = config_.format.width;
            task.spec.height = config_.format.height;
            auto const sourceKey = [&](std::uint64_t tai) { return std::to_string(clip.camera) + ":" + std::to_string(tai); };
            for (std::size_t i = 0; i < picks.size(); ++i)
            {
                if (order[i] >= 0)
                {
                    task.spec.items.push_back(worker::RenderItem{order[i], sourceKey(picks[i].a), sourceKey(picks[i].b), static_cast<double>(picks[i].phase)});
                }
            }
            task.spec.startIndex = headIndex();
            task.source = [&](std::string const& key, std::vector<std::uint8_t>& picture) {
                auto const colon = key.find(':');
                if (colon == std::string::npos)
                {
                    return false;
                }
                auto const it = frames.find(std::strtoull(key.c_str() + colon + 1, nullptr, 10));
                if (it == frames.end())
                {
                    return false;
                }
                picture = it->second.jpeg;
                return true;
            };
            task.result = [&](std::int64_t index, std::vector<std::uint8_t>&& picture) {
                if (!pushStored() || pushed >= picks.size() || order[pushed] != index || picture.empty())
                {
                    return false;
                }
                return push(std::move(picture));
            };
            task.phase = [&](char const* phase) {
                std::lock_guard lock{renderMutex_};
                job.phase = phase;
            };
            task.cancel = &job.cancelled;
            task.backoffMs = workerBackoffMs_;
            if (!pushStored())
            {
                return fail("the rendered clip could not be stored");
            }
            logInfo("render_on_worker", {{"id", job.id}, {"worker", worker}, {"job", task.key}, {"start_index", std::to_string(task.spec.startIndex)},
                                            {"items", std::to_string(task.spec.items.size())}});
            auto const outcome = runRemoteRender(*client, task);
            metrics_.inc("worker_jobs_total", {{"worker", worker}, {"kind", "render"}, {"result", remoteOutcomeName(outcome.kind)}});
            if (outcome.kind == RemoteRenderOutcome::Kind::Done)
            {
                break;
            }
            if (outcome.kind == RemoteRenderOutcome::Kind::Cancelled || job.cancelled.load())
            {
                return fail("cancelled");
            }
            if (outcome.kind == RemoteRenderOutcome::Kind::Failed)
            {
                return fail(outcome.error);
            }
            // Unavailable: elsewhere from the render head.
            logWarn("render_worker_lost", {{"id", job.id}, {"worker", worker}, {"error", outcome.error}, {"head", std::to_string(headIndex())}});
            workers_->markUnreachable(worker, outcome.error);
            givenUp.push_back(worker);
            auto route = routeJob("auto", workers_->health(), config_.localJobs, localRifePossible(), givenUp);
            if (route.kind == JobRoute::Kind::Remote || route.kind == JobRoute::Kind::Local)
            {
                metrics_.inc("worker_fallbacks_total", {{"kind", "render"}});
            }
            if (route.kind == JobRoute::Kind::Remote)
            {
                worker = route.worker;
                setWhere(worker, "sending");
                continue;
            }
            if (route.kind == JobRoute::Kind::Local)
            {
                worker.clear();
                setWhere({}, "rendering");
                break;
            }
            return fail(outcome.error + (config_.localJobs == LocalJobs::Never ? "; no other worker, and REPLAY_LOCAL_JOBS=never" : "; no other worker can take it"));
        }
        if (worker.empty())
        {
            // Here: all of it, or the rest from the render head after a worker gave up.
            if (!runLocalRife(headIndex()))
            {
                return false;
            }
        }
        if (!pushStored())
        {
            return fail("the rendered clip could not be stored");
        }
    }
    else
    {
        // DIS or NVOF on this thread's GPU stream, bidirectional, the flow once per pair.
        auto op = flowOperatingPoint(job.engine == "nvof" ? FlowModuleKind::Nvof : FlowModuleKind::DisCuda, job.preset);
        op.bidirectional = true;
        int const width = config_.format.width;
        int const height = config_.format.height;
        auto const rowBytes = static_cast<int>(v210RowBytes(width));
        std::shared_ptr<GpuFlow const> flow;
        std::uint64_t flowA = 0;
        std::uint64_t flowB = 0;
        for (std::size_t i = 0; i < picks.size(); ++i)
        {
            if (!waitOnAir(holdWatch, pacer, job.cancelled, setHeld, addHeld))
            {
                return fail("cancelled");
            }
            auto const& pick = picks[i];
            auto const& a = frames[pick.a];
            std::vector<std::uint8_t> picture;
            if (pick.phase <= 0.f)
            {
                picture = a.jpeg;
            }
            else
            {
                auto const& b = frames[pick.b];
                auto const keyA = "render:" + std::to_string(clip.camera) + ":" + std::to_string(pick.a);
                auto const keyB = "render:" + std::to_string(clip.camera) + ":" + std::to_string(pick.b);
                if (!flow || flowA != pick.a || flowB != pick.b)
                {
                    double gpuSeconds = 0;
                    flow = gpuComputeFlow(a.jpeg.data(), a.jpeg.size(), keyA, b.jpeg.data(), b.jpeg.size(), keyB, op, width, height, gpuSeconds);
                    flowA = pick.a;
                    flowB = pick.b;
                }
                GpuPicture rendered;
                if (!flow || !gpuRenderFromJpeg(a.jpeg.data(), a.jpeg.size(), keyA, b.jpeg.data(), b.jpeg.size(), keyB, pick.phase, flow.get(), width, height, rendered))
                {
                    return fail("the GPU could not interpolate picture " + std::to_string(i));
                }
                picture = gpuEncodeLast(quality);
                if (picture.empty())
                {
                    picture = encodePictureV210(rendered.v210.data(), width, height, rowBytes, picturesOf(config_));
                }
                if (picture.empty())
                {
                    return fail("the GPU could not encode picture " + std::to_string(i));
                }
            }
            if (!push(std::move(picture)))
            {
                return fail("the rendered clip could not be stored (picture " + std::to_string(i) + ")");
            }
        }
    }
    if (pushed != picks.size())
    {
        return fail("the rendered clip is incomplete");
    }
    library_->protect(result.inNs, result.outNs);
    library_->unprotect(origin, kOpenEnd);
    {
        std::lock_guard lock{mutex_};
        renderLinks_.erase(result.id);
        catalog_.setRenderState(result.id, "done");
        ++catalogVersion_;
    }
    progress(total);
    return true;
}
// ---------------------------------------------------------------------------------------------- export archive

struct Engine::ExportJob
{
    std::string id;
    std::string clipId;
    std::string clipName;
    ExportFormat format = ExportFormat::Mp4;
    // 0: the stored frames as they are; else the real-time speed it is played at.
    double speed = 0;
    std::string state = "queued";
    std::string encoder;
    int framesDone = 0;
    int framesTotal = 0;
    double durationSeconds = 0;
    std::uint64_t bytes = 0;
    std::string file;
    std::string error;
    std::uint64_t createdNs = 0;
    std::chrono::steady_clock::time_point started{};
    double seconds = 0;
    std::atomic<bool> cancelled{false};
    // Held back by the on-air policy ("on_air") or not (empty); guarded by exportMutex_.
    std::string held;
    // As a render's (docs/plans/remote-workers.md §5.1, §7): asked for (auto, local or a worker's name); where it
    // runs ("local" or a worker's name; empty while queued) and the worker's name. phase: queued, sending, encoding,
    // fetching (a worker), done, failed, cancelled.
    std::string requestedWhere = "auto";
    std::string where;
    std::string worker;
    std::string phase = "queued";
};

namespace
{
// A file name from a clip name: letters, digits and a few marks kept, the rest as '_'.
std::string downloadBase(std::string const& name)
{
    std::string out;
    for (unsigned char c : name)
    {
        // ASCII only: the name goes into a Content-Disposition header. Runs of other characters become one '_'.
        char const keep = (c < 0x80 && (std::isalnum(c) != 0 || c == '-' || c == '.')) ? static_cast<char>(c) : '_';
        if (keep != '_' || out.empty() || out.back() != '_')
        {
            out += keep;
        }
    }
    while (!out.empty() && (out.back() == '_' || out.back() == '-' || out.back() == '.'))
    {
        out.pop_back();
    }
    return out.empty() ? std::string("clip") : out.substr(0, 120);
}
// The name a file downloads as: the clip's, its speed when played at one, the format's extension.
std::string exportFileName(std::string const& clipName, double speed, ExportFormat format)
{
    auto name = downloadBase(clipName);
    if (speed > 0)
    {
        name += "_" + std::to_string(static_cast<int>(std::lround(speed * 100))) + "pct";
    }
    return name + "." + exportExtension(format);
}
} // namespace

std::string Engine::exportJobJson(ExportJob const& job)
{
    double const progress = job.framesTotal > 0 ? static_cast<double>(job.framesDone) / job.framesTotal : 0.0;
    double const seconds = job.state == "running" ? std::chrono::duration<double>(std::chrono::steady_clock::now() - job.started).count() : job.seconds;
    std::ostringstream out;
    out << "{\"id\":" << jsonString(job.id) << ",\"clip_id\":" << jsonString(job.clipId) << ",\"clip_name\":" << jsonString(job.clipName)
        << ",\"format\":" << jsonString(exportFormatName(job.format)) << ",\"speed\":" << (job.speed > 0 ? std::to_string(job.speed) : std::string("null"))
        << ",\"encoder\":" << jsonString(job.encoder) << ",\"state\":" << jsonString(job.state)
        << ",\"progress\":" << progress << ",\"frames_done\":" << job.framesDone << ",\"frames_total\":" << job.framesTotal
        << ",\"duration_seconds\":" << job.durationSeconds << ",\"bytes\":" << job.bytes << ",\"file_name\":"
        << (job.state == "done" ? jsonString(exportFileName(job.clipName, job.speed, job.format)) : std::string("null"))
        << ",\"download\":" << (job.state == "done" ? jsonString("/api/v2/exports/" + job.id + "/file") : std::string("null"))
        << ",\"error\":" << (job.error.empty() ? "null" : jsonString(job.error)) << ",\"created_ns\":" << job.createdNs << ",\"seconds\":" << seconds
        << ",\"fps\":" << (seconds > 0 ? job.framesDone / seconds : 0.0) << ",\"held\":" << (job.held.empty() ? "null" : jsonString(job.held))
        << ",\"where\":" << (job.where.empty() ? "null" : jsonString(job.where)) << ",\"worker\":" << (job.worker.empty() ? "null" : jsonString(job.worker))
        << ",\"phase\":" << jsonString(job.phase) << '}';
    return out.str();
}

void Engine::loadExportArchive()
{
    // Under exportMutex_. The finished exports of earlier runs, from their sidecars, newest first.
    if (exportArchiveLoaded_)
    {
        return;
    }
    exportArchiveLoaded_ = true;
    std::error_code ec;
    std::vector<std::shared_ptr<ExportJob>> found;
    for (auto const& entry : std::filesystem::directory_iterator(exportDir(), ec))
    {
        if (entry.path().extension() != ".json")
        {
            continue;
        }
        std::ifstream in(entry.path());
        std::string const text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        Json doc;
        if (!parseJson(text, doc) || doc.kind != Json::Kind::Object)
        {
            continue;
        }
        auto job = std::make_shared<ExportJob>();
        auto str = [&](char const* key) {
            auto const* v = doc.get(key);
            return v != nullptr ? v->text : std::string{};
        };
        auto num = [&](char const* key) {
            auto const* v = doc.get(key);
            return v != nullptr ? jsonDouble(*v).value_or(0.0) : 0.0;
        };
        job->id = str("id");
        job->clipId = str("clip_id");
        job->clipName = str("clip_name");
        job->format = parseExportFormat(str("format"));
        job->speed = num("speed");
        job->encoder = str("encoder");
        job->framesTotal = static_cast<int>(num("frames"));
        job->framesDone = job->framesTotal;
        job->durationSeconds = num("duration_seconds");
        job->seconds = num("seconds");
        job->createdNs = static_cast<std::uint64_t>(num("created_ns"));
        job->file = exportDir() + "/" + job->id + "." + exportExtension(job->format);
        job->bytes = std::filesystem::file_size(job->file, ec);
        if (job->id.empty() || ec)
        {
            continue;
        }
        job->state = "done";
        job->phase = "done";
        job->worker = str("worker");
        job->where = job->worker.empty() ? std::string("local") : job->worker;
        exportSerial_ = std::max<std::uint64_t>(exportSerial_, std::strtoull(job->id.c_str() + std::min<std::size_t>(7, job->id.size()), nullptr, 10) + 1);
        found.push_back(job);
    }
    std::sort(found.begin(), found.end(), [](auto const& a, auto const& b) { return a->createdNs > b->createdNs; });
    exportJobs_.insert(exportJobs_.end(), found.begin(), found.end());
}

std::string Engine::startExport(std::string const& clipId, std::string const& format, double speed, std::string& error, std::string const& where)
{
    if (!validWhere(where.empty() ? std::string("auto") : where))
    {
        error = "unknown worker " + where + " (where is auto, local or a worker's name)";
        return {};
    }
    bool ok = false;
    auto const kind = parseExportFormat(format, &ok);
    if (!ok)
    {
        error = "format must be mp4 or prores";
        return {};
    }
    if (speed != 0 && !(speed >= 0.01 && speed <= 2.0))
    {
        error = "speed must be 0.01 to 2";
        return {};
    }
    auto job = std::make_shared<ExportJob>();
    {
        std::lock_guard lock{mutex_};
        auto const clip = catalog_.clip(clipId);
        if (clip.id.empty())
        {
            error = "not found: clip " + clipId;
            return {};
        }
        job->clipName = clip.name;
    }
    job->clipId = clipId;
    job->format = kind;
    job->speed = speed;
    job->requestedWhere = where.empty() ? std::string("auto") : where;
    job->createdNs = taiNowNs();
    {
        std::lock_guard lock{exportMutex_};
        loadExportArchive();
        job->id = "export-" + std::to_string(exportSerial_++);
        exportJobs_.insert(exportJobs_.begin(), job);
        if (!exportThread_.joinable())
        {
            exportStop_ = false;
            exportThread_ = std::thread([this] { exportLoop(); });
        }
    }
    exportCv_.notify_all();
    logInfo("export_queued", {{"id", job->id}, {"clip", clipId}, {"format", format}});
    return job->id;
}

std::string Engine::exportsJson() const
{
    std::lock_guard lock{exportMutex_};
    const_cast<Engine*>(this)->loadExportArchive();
    std::string out = "[";
    for (auto const& job : exportJobs_)
    {
        out += (out.size() > 1 ? "," : "") + exportJobJson(*job);
    }
    return out + "]";
}

std::string Engine::exportJson(std::string const& id) const
{
    std::lock_guard lock{exportMutex_};
    const_cast<Engine*>(this)->loadExportArchive();
    for (auto const& job : exportJobs_)
    {
        if (job->id == id)
        {
            return exportJobJson(*job);
        }
    }
    return "null";
}

bool Engine::exportFile(std::string const& id, std::string& path, std::string& downloadName) const
{
    std::lock_guard lock{exportMutex_};
    const_cast<Engine*>(this)->loadExportArchive();
    for (auto const& job : exportJobs_)
    {
        if (job->id == id && job->state == "done")
        {
            path = job->file;
            downloadName = exportFileName(job->clipName, job->speed, job->format);
            return true;
        }
    }
    return false;
}

bool Engine::deleteExport(std::string const& id)
{
    std::lock_guard lock{exportMutex_};
    loadExportArchive();
    auto const it = std::find_if(exportJobs_.begin(), exportJobs_.end(), [&](auto const& job) { return job->id == id; });
    if (it == exportJobs_.end())
    {
        return false;
    }
    (*it)->cancelled.store(true);
    if ((*it)->state == "queued" || (*it)->state == "running")
    {
        (*it)->phase = "cancelled";
    }
    if ((*it)->state == "done" || (*it)->state == "failed")
    {
        std::error_code ec;
        std::filesystem::remove((*it)->file, ec);
        std::filesystem::remove(exportDir() + "/" + id + ".json", ec);
    }
    exportJobs_.erase(it);
    return true;
}

void Engine::stopExports()
{
    {
        std::lock_guard lock{exportMutex_};
        exportStop_ = true;
        for (auto const& job : exportJobs_)
        {
            job->cancelled.store(true);
        }
    }
    exportCv_.notify_all();
    if (exportThread_.joinable())
    {
        exportThread_.join();
    }
}

void Engine::exportLoop()
{
    gpuPrepareThread(GpuPriority::Flow);
    lowerJobPriority("export");
    while (true)
    {
        std::shared_ptr<ExportJob> job;
        {
            std::unique_lock lock{exportMutex_};
            exportCv_.wait(lock, [&] {
                return exportStop_ || std::any_of(exportJobs_.begin(), exportJobs_.end(), [](auto const& j) { return j->state == "queued"; });
            });
            if (exportStop_)
            {
                return;
            }
            for (auto it = exportJobs_.rbegin(); it != exportJobs_.rend(); ++it)
            {
                if ((*it)->state == "queued")
                {
                    job = *it;
                    break;
                }
            }
        }
        // Where it runs (docs/plans/remote-workers.md §3), as for a render: without workers here, as always. One
        // that must wait for a worker (REPLAY_LOCAL_JOBS=never) stays queued and asks again every second.
        JobRoute route;
        bool waited = false;
        while (true)
        {
            route = routeExport(*job);
            if (route.kind != JobRoute::Kind::Wait)
            {
                break;
            }
            if (!waited)
            {
                waited = true;
                logInfo("export_waits_for_worker", {{"id", job->id}, {"reason", route.reason}});
            }
            std::unique_lock lock{exportMutex_};
            exportCv_.wait_for(lock, std::chrono::seconds(1), [&] { return exportStop_ || job->cancelled.load(); });
            if (exportStop_)
            {
                return;
            }
            if (job->cancelled.load())
            {
                break;
            }
        }
        {
            std::lock_guard lock{exportMutex_};
            job->started = std::chrono::steady_clock::now();
            if (job->cancelled.load())
            {
                job->state = "cancelled";
                job->phase = "cancelled";
                continue;
            }
            if (route.kind == JobRoute::Kind::Fail)
            {
                job->state = "failed";
                job->phase = "failed";
                job->error = route.reason;
                logWarn("export_failed", {{"id", job->id}, {"error", route.reason}});
                continue;
            }
            bool const remote = route.kind == JobRoute::Kind::Remote;
            job->state = "running";
            job->where = remote ? route.worker : std::string("local");
            job->worker = remote ? route.worker : std::string{};
            job->phase = remote ? "sending" : "encoding";
        }
        if (route.kind == JobRoute::Kind::Local && workers_ && !route.reason.empty())
        {
            metrics_.inc("worker_fallbacks_total", {{"kind", "export"}});
            logInfo("export_runs_here", {{"id", job->id}, {"reason", route.reason}});
        }
        std::string error;
        bool const ok = runExport(*job, error);
        std::lock_guard lock{exportMutex_};
        job->seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - job->started).count();
        job->state = job->cancelled.load() ? "cancelled" : ok ? "done" : "failed";
        job->phase = job->state;
        job->held.clear();
        job->error = ok ? std::string{} : error;
        if (ok)
        {
            std::error_code ec;
            job->bytes = std::filesystem::file_size(job->file, ec);
            std::ofstream sidecar(exportDir() + "/" + job->id + ".json");
            sidecar << "{\"id\":" << jsonString(job->id) << ",\"clip_id\":" << jsonString(job->clipId) << ",\"clip_name\":" << jsonString(job->clipName)
                    << ",\"format\":" << jsonString(exportFormatName(job->format)) << ",\"speed\":" << job->speed << ",\"encoder\":" << jsonString(job->encoder)
                    << ",\"frames\":" << job->framesTotal << ",\"duration_seconds\":" << job->durationSeconds << ",\"seconds\":" << job->seconds
                    << ",\"created_ns\":" << job->createdNs;
            if (!job->worker.empty())
            {
                sidecar << ",\"worker\":" << jsonString(job->worker);
            }
            sidecar << "}\n";
            logInfo("export_done", {{"id", job->id}, {"encoder", job->encoder}, {"frames", std::to_string(job->framesTotal)},
                                       {"seconds", std::to_string(job->seconds)}, {"bytes", std::to_string(job->bytes)}});
        }
        else
        {
            logWarn("export_failed", {{"id", job->id}, {"error", error}});
        }
    }
}

int Engine::runRemoteExportOf(ExportJob& job, ClipRef const& clip, std::uint64_t period, FrameRing const* ring, double step, int frames, bool keepAudio,
    ClipExporter::Options const& options, std::string worker, std::string& error)
{
    // The output frames as the local loop below makes them, from the ring's index (no picture is read here): A is
    // the stored frame nearest the moment (the last one found when there is none), B the next stored frame. A
    // frame with B is blended or B at the worker by the same blendPick; A = B is never blended.
    auto const sourceKey = [&](std::uint64_t tai) { return std::to_string(clip.camera) + ":" + std::to_string(tai); };
    worker::ExportSpec spec;
    spec.format = exportFormatName(options.format);
    spec.width = options.width;
    spec.height = options.height;
    spec.fpsNum = options.fpsNum;
    spec.fpsDen = options.fpsDen;
    spec.audioChannels = options.audioChannels;
    spec.allowGpu = options.allowGpu;
    spec.audio = keepAudio;
    spec.quality = config_.jpegQuality;
    spec.codec = pictureCodecName(config_.codec);
    std::vector<std::uint64_t> audioAt;
    std::uint64_t lastTai = 0;
    for (int n = 0; n < frames; ++n)
    {
        double const k = n * step;
        auto const whole = static_cast<std::uint64_t>(std::floor(k + 1e-9));
        double const phase = k - static_cast<double>(whole);
        auto const storedTai = ring->nearestNs(clip.inNs + whole * period);
        auto const aTai = storedTai != 0 ? storedTai : lastTai;
        if (aTai == 0)
        {
            error = "the clip's first frame is not in the buffer any more";
            return -1;
        }
        worker::ExportFrame frame;
        frame.a = sourceKey(aTai);
        auto const pick = blendPick(phase);
        if (pick != BlendPick::A)
        {
            auto const nextTai = ring->nearestNs(clip.inNs + (whole + 1) * period);
            if (nextTai != 0 && pick == BlendPick::B)
            {
                frame.a = sourceKey(nextTai);
            }
            else if (nextTai != 0 && nextTai != storedTai)
            {
                frame.b = sourceKey(nextTai);
                frame.phase = phase;
            }
        }
        spec.frames.push_back(std::move(frame));
        audioAt.push_back(clip.inNs + whole * period);
        if (storedTai != 0)
        {
            lastTai = storedTai;
        }
    }
    RemoteExportTask task;
    task.key = remoteJobKey(job.id);
    task.spec = std::move(spec);
    task.source = [&](std::string const& key, std::vector<std::uint8_t>& picture) {
        auto const colon = key.find(':');
        if (colon == std::string::npos)
        {
            return false;
        }
        auto const tai = std::strtoull(key.c_str() + colon + 1, nullptr, 10);
        auto stored = ring->findNearest(tai);
        if (!stored || stored->taiNs != tai || stored->jpeg.empty())
        {
            return false;
        }
        picture = std::move(stored->jpeg);
        return true;
    };
    task.audio = [&](std::size_t n, std::vector<float>& samples) {
        if (n >= audioAt.size())
        {
            return false;
        }
        // Empty (a rendered clip stores none): the worker writes silence, as the local loop does.
        samples = fitStoredAudio(ring->findNearestAudio(audioAt[n]));
        return true;
    };
    task.admit = [this](std::uint64_t bytes) { return admitExportFile(bytes); };
    task.partPath = job.file + ".part";
    task.finalPath = job.file;
    task.phase = [&](char const* phase) {
        std::lock_guard lock{exportMutex_};
        job.phase = phase;
    };
    task.progress = [&](std::int64_t done, std::int64_t) {
        std::lock_guard lock{exportMutex_};
        job.framesDone = static_cast<int>(std::min<std::int64_t>(done, frames));
    };
    task.encoder = [&](std::string const& encoder) {
        std::lock_guard lock{exportMutex_};
        job.encoder = encoder;
    };
    task.cancel = &job.cancelled;
    task.backoffMs = workerBackoffMs_;
    auto setWhere = [&](std::string const& name, char const* phase) {
        std::lock_guard lock{exportMutex_};
        job.where = name.empty() ? std::string("local") : name;
        job.worker = name;
        job.phase = phase;
        job.framesDone = 0;
        job.encoder.clear();
    };
    std::vector<std::string> givenUp;
    while (true)
    {
        auto client = workers_ ? workers_->client(worker) : nullptr;
        if (!client)
        {
            error = "unknown worker " + worker;
            return -1;
        }
        logInfo("export_on_worker", {{"id", job.id}, {"worker", worker}, {"job", task.key}, {"frames", std::to_string(frames)}});
        auto const outcome = runRemoteExport(*client, task);
        metrics_.inc("worker_jobs_total", {{"worker", worker}, {"kind", "export"}, {"result", remoteOutcomeName(outcome.kind)}});
        if (outcome.kind == RemoteExportOutcome::Kind::Done)
        {
            std::lock_guard lock{exportMutex_};
            job.framesDone = frames;
            if (!outcome.encoder.empty())
            {
                job.encoder = outcome.encoder;
            }
            return 1;
        }
        if (outcome.kind == RemoteExportOutcome::Kind::Cancelled || job.cancelled.load())
        {
            error = "cancelled";
            return -1;
        }
        if (outcome.kind == RemoteExportOutcome::Kind::Failed)
        {
            error = outcome.error;
            return -1;
        }
        // Unavailable: start again elsewhere.
        logWarn("export_worker_lost", {{"id", job.id}, {"worker", worker}, {"error", outcome.error}});
        workers_->markUnreachable(worker, outcome.error);
        givenUp.push_back(worker);
        auto const route = routeJob("auto", workers_->health(), config_.localJobs, true, givenUp, worker::JobKind::Export, exportFormatName(options.format));
        if (route.kind == JobRoute::Kind::Remote || route.kind == JobRoute::Kind::Local)
        {
            metrics_.inc("worker_fallbacks_total", {{"kind", "export"}});
        }
        if (route.kind == JobRoute::Kind::Remote)
        {
            worker = route.worker;
            setWhere(worker, "sending");
            continue;
        }
        if (route.kind == JobRoute::Kind::Local)
        {
            setWhere({}, "encoding");
            return 0;
        }
        error = outcome.error + (config_.localJobs == LocalJobs::Never ? "; no other worker, and REPLAY_LOCAL_JOBS=never" : "; no other worker can take it");
        return -1;
    }
}

JobRoute Engine::routeExport(ExportJob const& job, std::vector<std::string> const& exclude) const
{
    if (!workers_)
    {
        return JobRoute{};
    }
    return routeJob(job.requestedWhere, workers_->health(), config_.localJobs, true, exclude, worker::JobKind::Export, exportFormatName(job.format));
}

bool Engine::runExport(ExportJob& job, std::string& error)
{
    ClipRef clip;
    std::uint64_t period = 0;
    FrameRing const* ring = nullptr;
    {
        std::lock_guard lock{mutex_};
        clip = catalog_.clip(job.clipId);
        if (clip.id.empty())
        {
            error = "the clip is gone";
            return false;
        }
        period = sourcePeriod(clip.camera);
        ring = ringOf(clip.camera);
    }
    if (ring == nullptr || period == 0 || clip.outNs < clip.inNs)
    {
        error = "the clip's camera is not configured";
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(exportDir(), ec);
    // Played at a speed: stored frames stepped speed × rate per output frame (a rendered clip's rate is
    // 1 / time_scale), as playout steps; else every stored frame once.
    double const rate = clip.timeScale > 0 && clip.timeScale < 1 ? 1.0 / clip.timeScale : 1.0;
    double const step = job.speed > 0 ? job.speed * rate : 1.0;
    auto const span = static_cast<double>(clip.outNs - clip.inNs) / static_cast<double>(period);
    auto const frames = static_cast<int>(std::floor(span / step + 1e-9)) + 1;
    // The clip's own audio only where the output is real time (100 % of a normal clip, stored frames as they are).
    bool const keepAudio = std::fabs(step - 1.0) < 1e-6 && (job.speed > 0 || clip.timeScale >= 1);
    {
        std::lock_guard lock{exportMutex_};
        job.framesTotal = frames;
        job.durationSeconds = frames * static_cast<double>(period) / 1e9;
        job.file = exportDir() + "/" + job.id + "." + exportExtension(job.format);
    }
    ClipExporter::Options options;
    options.format = job.format;
    options.width = config_.format.width;
    options.height = config_.format.height;
    // The clip's own frame rate (a camera's grid; HFR cameras export at their native rate).
    options.fpsNum = static_cast<int>(std::lround(1e9 / static_cast<double>(period) * 1000));
    options.fpsDen = 1000;
    if (period * static_cast<std::uint64_t>(config_.format.rateNum) == 1'000'000'000ull * static_cast<std::uint64_t>(config_.format.rateDen))
    {
        options.fpsNum = config_.format.rateNum;
        options.fpsDen = config_.format.rateDen;
    }
    options.audioChannels = config_.audioChannels;
    options.allowGpu = config_.previewEncoder != "x264" && gpuPictures(config_);
    // On a worker while one is there (docs/plans/remote-workers.md §6.3, §7): after its retries run out the export
    // starts again on the next usable worker, else here (REPLAY_LOCAL_JOBS=fallback), else it fails. A partial MP4
    // or MOV cannot be continued, so a new place starts from the first frame.
    std::string worker;
    {
        std::lock_guard lock{exportMutex_};
        worker = job.worker;
    }
    if (!worker.empty())
    {
        auto const done = runRemoteExportOf(job, clip, period, ring, step, frames, keepAudio, options, worker, error);
        if (done != 0)
        {
            return done > 0;
        }
    }
    ClipExporter exporter;
    if (!exporter.open(job.file, options, error))
    {
        return false;
    }
    {
        std::lock_guard lock{exportMutex_};
        job.encoder = exporter.encoder();
    }
    auto const samplesPerFrame = static_cast<std::size_t>(std::llround(48000.0 * static_cast<double>(period) / 1e9));
    std::vector<float> const silence(samplesPerFrame * static_cast<std::size_t>(std::max(1, config_.audioChannels)), 0.f);
    bool const gpu = gpuPictures(config_);
    std::vector<std::uint8_t> last;
    // The on-air policy (docs/plans/remote-workers.md §9.4): throttled to real time, the clip's own frame rate.
    double const realTime = static_cast<double>(options.fpsNum) / static_cast<double>(std::max(1, options.fpsDen));
    HoldWatch holdWatch([this] { return jobHold({}); }, realTime);
    JobPacer pacer(realTime);
    auto setHeld = [&](bool held) {
        std::lock_guard lock{exportMutex_};
        job.held = held ? "on_air" : "";
    };
    auto addHeld = [&](double seconds) { metrics_.inc("jobs_held_seconds_total", {{"kind", "export"}}, seconds); };
    for (int n = 0; n < frames; ++n)
    {
        if (!waitOnAir(holdWatch, pacer, job.cancelled, setHeld, addHeld))
        {
            exporter.abort();
            error = "cancelled";
            return false;
        }
        // The moment in stored frames and the pair around it.
        double const k = n * step;
        auto const whole = static_cast<std::uint64_t>(std::floor(k + 1e-9));
        double const phase = k - static_cast<double>(whole);
        auto stored = ring->findNearest(clip.inNs + whole * period);
        std::vector<std::uint8_t> picture = stored && !stored->jpeg.empty() ? stored->jpeg : last;
        if (picture.empty())
        {
            exporter.abort();
            error = "the clip's first frame is not in the buffer any more";
            return false;
        }
        auto const pick = blendPick(phase);
        if (pick == BlendPick::Blend)
        {
            // Between two stored frames: blended, as playout's blend shows it.
            auto next = ring->findNearest(clip.inNs + (whole + 1) * period);
            if (next && !next->jpeg.empty() && next->taiNs != (stored ? stored->taiNs : 0))
            {
                std::vector<std::uint8_t> mixed;
                GpuPicture rendered;
                auto const keyA = "export:" + std::to_string(clip.camera) + ":" + std::to_string(clip.inNs + whole * period);
                auto const keyB = "export:" + std::to_string(clip.camera) + ":" + std::to_string(clip.inNs + (whole + 1) * period);
                if (gpu && gpuRenderFromJpeg(picture.data(), picture.size(), keyA, next->jpeg.data(), next->jpeg.size(), keyB, static_cast<float>(phase),
                               nullptr, config_.format.width, config_.format.height, rendered))
                {
                    mixed = gpuEncodeLast(config_.jpegQuality);
                }
                if (mixed.empty())
                {
                    // The CPU blend the worker's exports use too (decode both, blendInto, encode); empty: A stays.
                    mixed = blendPictures422(picture.data(), picture.size(), next->jpeg.data(), next->jpeg.size(), phase, picturesOf(config_));
                }
                if (!mixed.empty())
                {
                    picture = std::move(mixed);
                }
            }
        }
        else if (pick == BlendPick::B)
        {
            auto next = ring->findNearest(clip.inNs + (whole + 1) * period);
            if (next && !next->jpeg.empty())
            {
                picture = next->jpeg;
            }
        }
        auto audio = keepAudio ? fitStoredAudio(stored ? stored->audio : std::vector<float>{}) : silence;
        if (audio.empty())
        {
            // A frame without audio (a rendered clip stores none): silence, so the file always has its audio track.
            audio = silence;
        }
        if (!exporter.frame(picture, audio, error))
        {
            exporter.abort();
            return false;
        }
        if (stored && !stored->jpeg.empty())
        {
            last = std::move(stored->jpeg);
        }
        if ((n & 7) == 0)
        {
            std::lock_guard lock{exportMutex_};
            job.framesDone = n;
        }
    }
    if (!exporter.finish(error))
    {
        exporter.abort();
        return false;
    }
    std::lock_guard lock{exportMutex_};
    job.framesDone = frames;
    return true;
}
} // namespace replay
