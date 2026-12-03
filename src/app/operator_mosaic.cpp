#include "app/operator_mosaic.hpp"

#include "flow/cuda_flow.hpp"
#include "media/timebase.hpp"
#include "ops/preview.hpp"
#include "util/logging.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <functional>
#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>

namespace replay
{
OperatorMosaic::OperatorMosaic(Engine& engine, int op, PreviewMosaic const& shared, MultiviewTileCache& cache, int workers)
    : engine_(engine)
    , op_(op)
    , shared_(shared)
    , cache_(cache)
    , step_(static_cast<std::uint64_t>(std::max(1, mosaicStep(engine.config()))))
{
    for (auto const& rect : shared_.layout().tiles)
    {
        if (rect.kind != "camera")
        {
            continue;
        }
        Tile tile;
        tile.rect = rect;
        tile.camera = rect.index;
        tiles_.push_back(std::move(tile));
    }
    if (workers < 0)
    {
        workers = std::clamp(static_cast<int>(std::thread::hardware_concurrency()) / 4, 0, 3);
    }
    workers_ = std::make_unique<MultiviewWorkers>(workers, "rp-omw-" + std::to_string(op));
    Labels const labels{{"operator", std::to_string(op_)}};
    engine_.metrics().inc("preview_operator_mosaic_tiles_total", labels, 0);
    engine_.metrics().inc("preview_operator_mosaic_skipped_total", labels, 0);
}

OperatorMosaic::~OperatorMosaic()
{
    stop_.store(true);
    if (thread_.joinable())
    {
        thread_.join();
    }
}

void OperatorMosaic::start()
{
    if (!thread_.joinable())
    {
        thread_ = std::thread([this] { run(); });
    }
}

std::uint64_t OperatorMosaic::shownFrame(int camera) const
{
    std::lock_guard lock{mutex_};
    for (auto const& tile : tiles_)
    {
        if (tile.camera == camera)
        {
            return tile.frameNs;
        }
    }
    return 0;
}

void OperatorMosaic::refresh()
{
    MultiviewState state;
    if (!engine_.multiviewState(op_, state) || state.live)
    {
        // Live (or no operator): the shared mosaic's camera tiles. What was drawn is dropped, so the next replay
        // starts from its own frames, never an old one.
        if (synced_.exchange(false))
        {
            std::lock_guard lock{mutex_};
            for (auto& tile : tiles_)
            {
                tile.frameNs = 0;
            }
        }
        return;
    }
    // The tiles whose frame changed: decoded (through the shared cache) and converted beside each other, outside the
    // lock; the encoder pastes whatever is ready.
    struct Job
    {
        std::size_t tile = 0;
        std::uint64_t frameNs = 0;
        std::vector<std::uint8_t> nv12;
        bool ok = false;
    };
    std::vector<Job> jobs;
    {
        std::lock_guard lock{mutex_};
        for (std::size_t i = 0; i < tiles_.size(); ++i)
        {
            auto const found = std::find_if(state.cameras.begin(), state.cameras.end(), [&](auto const& c) { return c.index == tiles_[i].camera; });
            if (found == state.cameras.end() || !found->found || found->frameNs == 0 || found->frameNs == tiles_[i].frameNs)
            {
                continue;
            }
            jobs.push_back({i, found->frameNs, {}, false});
        }
    }
    std::vector<std::function<void()>> work;
    work.reserve(jobs.size());
    for (auto& job : jobs)
    {
        auto const rect = tiles_[job.tile].rect;
        int const camera = tiles_[job.tile].camera;
        work.emplace_back([this, &job, rect, camera] {
            auto const frame = cache_.get(engine_, camera, job.frameNs, rect.w);
            if (!frame)
            {
                return;
            }
            job.nv12.resize(static_cast<std::size_t>(rect.w) * static_cast<std::size_t>(rect.h) * 3 / 2);
            frameToNv12(*frame, rect.w, rect.h, job.nv12.data());
            job.ok = true;
        });
    }
    workers_->run(work);
    std::size_t drawn = 0;
    {
        std::lock_guard lock{mutex_};
        for (auto& job : jobs)
        {
            if (job.ok)
            {
                tiles_[job.tile].frameNs = job.frameNs;
                tiles_[job.tile].nv12 = std::move(job.nv12);
                ++drawn;
            }
        }
    }
    synced_.store(true);
    if (drawn > 0)
    {
        engine_.metrics().inc("preview_operator_mosaic_tiles_total", {{"operator", std::to_string(op_)}}, static_cast<double>(drawn));
    }
}

bool OperatorMosaic::copyTo(std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma, int chromaPitch, bool deviceTarget) const
{
    if (!shared_.copyTo(luma, lumaPitch, chroma, chromaPitch, deviceTarget))
    {
        return false;
    }
    if (!synced_.load())
    {
        return true;
    }
    std::lock_guard lock{mutex_};
    for (auto const& tile : tiles_)
    {
        if (tile.frameNs == 0 || tile.nv12.empty())
        {
            continue;
        }
        auto const w = static_cast<std::size_t>(tile.rect.w);
        auto const h = static_cast<std::size_t>(tile.rect.h);
        auto const x = static_cast<std::size_t>(tile.rect.x);
        auto const y = static_cast<std::size_t>(tile.rect.y);
        auto* lumaAt = luma + y * static_cast<std::size_t>(lumaPitch) + x;
        auto* chromaAt = chroma + (y / 2) * static_cast<std::size_t>(chromaPitch) + x;
        auto const* tileChroma = tile.nv12.data() + w * h;
        if (deviceTarget)
        {
            // Host to the encoder's device frame.
            if (!gpuCopyRows(lumaAt, static_cast<std::size_t>(lumaPitch), tile.nv12.data(), w, w, h) ||
                !gpuCopyRows(chromaAt, static_cast<std::size_t>(chromaPitch), tileChroma, w, w, h / 2))
            {
                return false;
            }
            continue;
        }
        for (std::size_t row = 0; row < h; ++row)
        {
            std::memcpy(lumaAt + row * static_cast<std::size_t>(lumaPitch), tile.nv12.data() + row * w, w);
        }
        for (std::size_t row = 0; row < h / 2; ++row)
        {
            std::memcpy(chromaAt + row * static_cast<std::size_t>(chromaPitch), tileChroma + row * w, w);
        }
    }
    return true;
}

void OperatorMosaic::run()
{
    auto const name = "rp-omos-" + std::to_string(op_);
    pthread_setname_np(pthread_self(), name.c_str());
    // Below the channels' playout: on a busy host the synced tiles refresh later, a channel's grain does not.
    if (setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 10) != 0)
    {
        logWarn("operator_mosaic_nice", {{"thread", name}, {"error", std::strerror(errno)}});
    }
    auto const num = engine_.config().format.rateNum;
    auto const den = engine_.config().format.rateDen;
    Labels const labels{{"operator", std::to_string(op_)}};
    auto const nextTick = [&](std::uint64_t index) { return (index / step_ + 1) * step_; };
    std::uint64_t tick = nextTick(timestampToIndex(num, den, taiNowNs()));
    while (!stop_.load())
    {
        auto const wait = static_cast<std::int64_t>(indexToTimestamp(num, den, tick)) - static_cast<std::int64_t>(taiNowNs());
        if (wait > 1000000000LL)
        {
            tick = nextTick(timestampToIndex(num, den, taiNowNs()));
            continue;
        }
        if (wait > 0)
        {
            std::this_thread::sleep_for(std::chrono::nanoseconds(std::min<std::int64_t>(wait, 100000000LL)));
            if (static_cast<std::int64_t>(indexToTimestamp(num, den, tick)) > static_cast<std::int64_t>(taiNowNs()))
            {
                continue;
            }
        }
        refresh();
        auto const now = timestampToIndex(num, den, taiNowNs());
        auto next = tick + step_;
        if (now >= next)
        {
            auto const skipped = (now - next) / step_ + 1;
            engine_.metrics().inc("preview_operator_mosaic_skipped_total", labels, static_cast<double>(skipped));
            next += skipped * step_;
        }
        tick = next;
    }
}
} // namespace replay
