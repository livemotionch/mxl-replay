#include "app/composer.hpp"

#include "flow/cuda_flow.hpp"

#include "media/scale.hpp"
#include "media/timebase.hpp"
#include "media/v210.hpp"
#include "util/logging.hpp"
#include "ops/preview.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>

#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>

namespace replay
{
namespace
{
constexpr std::uint16_t kBlackY = 64;
constexpr std::uint16_t kBlackC = 512;

Rgba tallyColour(int tally)
{
    switch (tally)
    {
    case 1:
        return {220, 32, 32, 255};
    case 2:
        return {32, 180, 64, 255};
    case 3:
        return {220, 160, 32, 255};
    default:
        return {0, 0, 0, 0};
    }
}

Rgba stateColour(std::string const& state)
{
    if (state == "LIVE")
    {
        return {217, 72, 59, 235};
    }
    if (state == "PLAY")
    {
        return {32, 150, 70, 235};
    }
    if (state == "PAUSE" || state == "CUE")
    {
        return {200, 140, 30, 235};
    }
    return {70, 80, 95, 235};
}

std::string percent(double speed)
{
    return std::to_string(static_cast<long long>(std::lround(speed * 100))) + "%";
}

// "PLAY 50%", "LIVE", "PAUSE".
std::string stateText(std::string const& state, double speed)
{
    return state == "PLAY" ? state + " " + percent(speed) : state;
}

int scaled(double value, double s, int least)
{
    return std::max(least, static_cast<int>(std::lround(value * s)));
}

// Text on a bar: vertically centred on [top, top + height).
void barText(Overlay& overlay, int x, int top, int height, std::string const& text, int size, Rgba colour)
{
    overlay.text(x, top + (height - size) / 2, text, size, colour);
}
} // namespace

Rgba multiviewChannelColour(int channel)
{
    // Not red, green or amber (tally) and not the yellow of the controlled outline.
    static constexpr Rgba kColours[] = {{77, 163, 255, 255}, {192, 132, 252, 255}, {34, 211, 238, 255}, {244, 114, 182, 255}, {163, 230, 53, 255},
        {251, 146, 60, 255}, {229, 231, 235, 255}, {129, 140, 248, 255}};
    return kColours[static_cast<std::size_t>(std::max(0, channel - 1)) % std::size(kColours)];
}

std::shared_ptr<Frame10 const> MultiviewTileCache::get(Engine const& engine, int camera, std::uint64_t frameNs, int minWidth, bool* unread)
{
    Key const key{camera, frameNs, minWidth};
    {
        std::lock_guard lock{mutex_};
        if (auto const it = entries_.find(key); it != entries_.end())
        {
            it->second.used = ++clock_;
            return it->second.frame;
        }
    }
    auto frame = std::make_shared<Frame10>();
    if (!engine.decodeStoredFrame(camera, frameNs, minWidth, *frame, unread))
    {
        return nullptr;
    }
    std::lock_guard lock{mutex_};
    ++decodes_;
    if (entries_.size() >= capacity_)
    {
        auto oldest = entries_.begin();
        for (auto it = entries_.begin(); it != entries_.end(); ++it)
        {
            if (it->second.used < oldest->second.used)
            {
                oldest = it;
            }
        }
        entries_.erase(oldest);
    }
    entries_[key] = Entry{frame, ++clock_};
    return frame;
}

std::uint64_t MultiviewTileCache::decodes() const
{
    std::lock_guard lock{mutex_};
    return decodes_;
}

namespace
{
// Below the channels' playout: on a busy host the multiview's tiles refresh later, a channel's grain does not.
// Lowering a thread's own priority needs no privilege.
void lowerPriority(char const* what)
{
    if (setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 10) != 0)
    {
        logWarn("multiview_nice", {{"thread", what}, {"error", std::strerror(errno)}});
    }
}
} // namespace

MultiviewWorkers::MultiviewWorkers(int threads, std::string const& name)
{
    for (int i = 0; i < threads; ++i)
    {
        threads_.emplace_back([this, label = name + "-" + std::to_string(i + 1)] {
            pthread_setname_np(pthread_self(), label.substr(0, 15).c_str());
            lowerPriority(label.c_str());
            loop();
        });
    }
}

MultiviewWorkers::~MultiviewWorkers()
{
    {
        std::lock_guard lock{mutex_};
        stop_ = true;
    }
    wake_.notify_all();
    for (auto& thread : threads_)
    {
        thread.join();
    }
}

void MultiviewWorkers::work(std::unique_lock<std::mutex>& lock)
{
    while (jobs_ != nullptr && next_ < jobs_->size())
    {
        auto const& job = (*jobs_)[next_++];
        lock.unlock();
        job();
        lock.lock();
        if (++finished_ == jobs_->size())
        {
            done_.notify_all();
        }
    }
}

void MultiviewWorkers::loop()
{
    std::unique_lock lock{mutex_};
    while (true)
    {
        wake_.wait(lock, [&] { return stop_ || (jobs_ != nullptr && next_ < jobs_->size()); });
        if (stop_)
        {
            return;
        }
        work(lock);
    }
}

void MultiviewWorkers::run(std::vector<std::function<void()>> const& jobs, std::function<void()> const& meanwhile)
{
    if (jobs.empty())
    {
        if (meanwhile)
        {
            meanwhile();
        }
        return;
    }
    std::unique_lock lock{mutex_};
    jobs_ = &jobs;
    next_ = 0;
    finished_ = 0;
    lock.unlock();
    wake_.notify_all();
    if (meanwhile)
    {
        meanwhile();
    }
    lock.lock();
    work(lock);
    done_.wait(lock, [&] { return finished_ == jobs.size(); });
    jobs_ = nullptr;
}

MultiviewComposer::MultiviewComposer(Engine& engine, int op, MultiviewTileCache& cache, int workers)
    : engine_(engine)
    , op_(op)
    , cache_(cache)
    , width_(engine.config().format.width)
    , height_(engine.config().format.height)
    , step_(static_cast<std::uint64_t>(std::max(1, mosaicStep(engine.config()))))
{
    // The operator's channels need a restart to change (Operators::sameLayout): the layout is made once.
    auto const operators = engine.operators();
    std::vector<int> channels;
    if (auto const* found = operators.find(op))
    {
        channels = found->channels;
    }
    std::vector<int> cameras;
    for (auto const& camera : engine.config().cameras)
    {
        cameras.push_back(camera.index);
    }
    layout_ = multiviewLayout(width_, height_, channels, cameras);
    base_.allocate(width_, height_);
    base_.fill(kBlackY, kBlackC, kBlackC);
    shown_.resize(layout_.tiles.size());
    overlay_.resize(width_, height_);
    prepareOverlay(overlay_, prepared_);
    auto first = std::make_shared<std::vector<std::uint8_t>>(v210Size(width_, height_));
    packV210WithOverlay(base_, nullptr, first->data());
    pool_.push_back(first);
    current_ = std::move(first);
    if (workers < 0)
    {
        workers = std::clamp(static_cast<int>(std::thread::hardware_concurrency()) / 4, 0, 3);
    }
    workers_ = std::make_unique<MultiviewWorkers>(workers, "rp-mvw-" + std::to_string(op));
    for (char const* result : {"drawn", "repeat", "missing"})
    {
        engine_.metrics().inc("multiview_tiles_total", {{"operator", std::to_string(op_)}, {"result", result}}, 0);
    }
    engine_.metrics().inc("multiview_late_total", {{"operator", std::to_string(op_)}}, 0);
    engine_.metrics().inc("multiview_compose_skipped_total", {{"operator", std::to_string(op_)}}, 0);
}

MultiviewComposer::~MultiviewComposer() = default;

std::vector<std::uint8_t> const& MultiviewComposer::compose(std::uint64_t /*taiNs*/)
{
    refresh();
    // Only this thread replaces current_: read without the lock.
    return *current_;
}

std::shared_ptr<std::vector<std::uint8_t> const> MultiviewComposer::latest() const
{
    std::lock_guard lock{currentMutex_};
    return current_;
}

void MultiviewComposer::run(std::atomic<bool> const& stop)
{
    auto const name = "rp-mvc-" + std::to_string(op_);
    pthread_setname_np(pthread_self(), name.c_str());
    // Below the channels' playout and the output thread that writes the picture.
    lowerPriority(name.c_str());
    auto const num = engine_.config().format.rateNum;
    auto const den = engine_.config().format.rateDen;
    Labels const labels{{"operator", std::to_string(op_)}};
    auto const nextTick = [&](std::uint64_t index) { return (index / step_ + 1) * step_; };
    std::uint64_t tick = nextTick(timestampToIndex(num, den, taiNowNs()));
    while (!stop.load())
    {
        auto const wait = static_cast<std::int64_t>(indexToTimestamp(num, den, tick)) - static_cast<std::int64_t>(taiNowNs());
        if (wait > 1000000000LL)
        {
            // The clock went back: start again from now.
            tick = nextTick(timestampToIndex(num, den, taiNowNs()));
            continue;
        }
        if (wait > 0)
        {
            std::this_thread::sleep_for(std::chrono::nanoseconds(wait));
        }
        (void)compose(indexToTimestamp(num, den, tick));
        if (onComposed_)
        {
            onComposed_(indexToTimestamp(num, den, tick));
        }
        // The tile grains that began while this compose ran are skipped: the output repeats the last picture.
        auto const now = timestampToIndex(num, den, taiNowNs());
        auto next = tick + step_;
        if (now >= next)
        {
            auto const skipped = (now - next) / step_ + 1;
            engine_.metrics().inc("multiview_compose_skipped_total", labels, static_cast<double>(skipped));
            next += skipped * step_;
        }
        tick = next;
    }
}

MultiviewPreviewSource::MultiviewPreviewSource(std::shared_ptr<MultiviewComposer const> composer, int width, int height, bool device)
    : composer_(std::move(composer))
    , width_(width)
    , height_(height)
    , sourceWidth_(composer_->layout().width)
    , sourceHeight_(composer_->layout().height)
    , device_(device)
{
    if (!device_)
    {
        scaled_.allocate(width_, height_);
    }
}

bool MultiviewPreviewSource::copyTo(std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma, int chromaPitch, bool deviceTarget) const
{
    auto const picture = composer_->latest();
    if (!picture || picture->size() < v210Size(sourceWidth_, sourceHeight_))
    {
        return false;
    }
    if (deviceTarget)
    {
        // Upload, unpack, scale and convert on the GPU straight into the encoder's frame (NVENC).
        return device_ && gpuV210ToNv12(picture->data(), sourceWidth_, sourceHeight_, luma, lumaPitch, chroma, chromaPitch, width_, height_);
    }
    if (scaled_.empty())
    {
        scaled_.allocate(width_, height_);
    }
    // The picture handed out is never written into again: read without a lock.
    scaleV210Into(scaled_, TileRect{0, 0, width_, height_}, picture->data(), sourceWidth_, sourceHeight_);
    frameToNv12Planes(scaled_, luma, lumaPitch, chroma, chromaPitch);
    return true;
}

void MultiviewComposer::countTile(char const* result)
{
    engine_.metrics().inc("multiview_tiles_total", {{"operator", std::to_string(op_)}, {"result", result}});
    auto& count = std::strcmp(result, "drawn") == 0    ? counts_.drawn
                  : std::strcmp(result, "repeat") == 0 ? counts_.repeat
                  : std::strcmp(result, "unread") == 0 ? counts_.unread
                                                       : counts_.missing;
    ++count;
}

void MultiviewComposer::refresh()
{
    auto const began = std::chrono::steady_clock::now();
    MultiviewState state;
    // The only part under the engine lock: the state and a reference to each channel's last picture.
    if (!engine_.multiviewState(op_, state, &pictures_))
    {
        return;
    }
    // What each tile does is decided here; the drawing (decodes and scaling) runs on the workers, in bands for the
    // large tiles, while this thread draws the overlay. Tiles and bands write disjoint parts of base_.
    int const bands = workers_->threads() + 1;
    std::vector<std::function<void()>> jobs;
    std::vector<TileRect> dirty;
    // A camera whose frame could not be decoded, or is not read yet (set by its job).
    std::vector<char> failed(layout_.tiles.size(), 0);
    std::vector<char> unread(layout_.tiles.size(), 0);
    // What a decoding tile showed before: it shows it on when its frame is not read yet.
    std::vector<TileShown> before(layout_.tiles.size());
    std::vector<std::size_t> decoding;
    std::size_t channel = 0;
    std::size_t camera = 0;
    for (std::size_t i = 0; i < layout_.tiles.size(); ++i)
    {
        auto const& tile = layout_.tiles[i];
        auto& shown = shown_[i];
        TileRect const rect{tile.rect.x, tile.rect.y, tile.rect.w, tile.rect.h};
        auto const missing = [&] {
            if (!shown.valid || !shown.missing)
            {
                fillRect10(base_, rect, kBlackY, kBlackC, kBlackC);
                dirty.push_back(rect);
            }
            shown.valid = true;
            shown.missing = true;
            shown.picture.reset();
            countTile("missing");
        };
        if (tile.kind == "channel")
        {
            auto const picture = channel < pictures_.size() ? std::move(pictures_[channel]) : nullptr;
            ++channel;
            if (!picture || picture->empty())
            {
                missing();
                continue;
            }
            // A paused channel repeats its picture (the same one, or an equal one rendered again): compared, not
            // scaled again. Without the engine lock: a channel's picture is never written into.
            if (shown.valid && !shown.missing && shown.picture &&
                (shown.picture == picture ||
                    (shown.picture->size() == picture->size() && std::memcmp(shown.picture->data(), picture->data(), picture->size()) == 0)))
            {
                shown.picture = picture;
                countTile("repeat");
                continue;
            }
            // shown_ keeps the picture alive while the jobs read it.
            shown.picture = picture;
            shown.valid = true;
            shown.missing = false;
            for (int band = 0; band < bands; ++band)
            {
                int const from = rect.h * band / bands;
                int const to = rect.h * (band + 1) / bands;
                jobs.emplace_back([this, rect, data = picture->data(), from, to] { scaleV210Into(base_, rect, data, width_, height_, from, to); });
            }
            dirty.push_back(rect);
            countTile("drawn");
            continue;
        }
        auto const* cam = camera < state.cameras.size() ? &state.cameras[camera] : nullptr;
        ++camera;
        if (cam == nullptr || !cam->found)
        {
            missing();
            continue;
        }
        // The same stored frame: nothing is decoded or scaled again (a paused channel costs nothing here).
        if (shown.valid && !shown.missing && shown.frameNs == cam->frameNs)
        {
            countTile("repeat");
            continue;
        }
        jobs.emplace_back([this, rect, i, index = cam->index, frameNs = cam->frameNs, &failed, &unread] {
            // Never waits for the disk (1.8.7-lm.42): a frame not in memory yet leaves the tile as it was (its last
            // picture), and the frames around it are read ahead; a later compose draws it.
            bool notRead = false;
            auto const frame = cache_.get(engine_, index, frameNs, rect.w, &notRead);
            if (!frame && notRead)
            {
                unread[i] = 1;
                return;
            }
            if (!frame)
            {
                failed[i] = 1;
                fillRect10(base_, rect, kBlackY, kBlackC, kBlackC);
                return;
            }
            scaleFrameInto(base_, rect, *frame);
        });
        decoding.push_back(i);
        before[i] = shown;
        shown.valid = true;
        shown.missing = false;
        shown.frameNs = cam->frameNs;
        dirty.push_back(rect);
    }
    workers_->run(jobs, [&] { updateOverlay(state, dirty); });
    for (auto const i : decoding)
    {
        if (unread[i] != 0)
        {
            shown_[i] = std::move(before[i]);
            countTile("unread");
        }
        else if (failed[i] != 0)
        {
            shown_[i].missing = true;
            countTile("missing");
        }
        else
        {
            countTile("drawn");
        }
    }
    if (!dirty.empty())
    {
        publish(dirty);
    }
    engine_.metrics().observe("multiview_compose_seconds", {{"operator", std::to_string(op_)}},
        std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
}

void MultiviewComposer::publish(std::vector<TileRect> const& dirty)
{
    // A buffer nobody else holds: the output, the preview or a request may still read the last pictures, which are
    // never written into again.
    std::shared_ptr<std::vector<std::uint8_t>> next;
    for (auto const& buffer : pool_)
    {
        if (buffer.use_count() == 1)
        {
            // Every other holder let go: what it read happened before (the release in its shared_ptr's destructor).
            std::atomic_thread_fence(std::memory_order_acquire);
            next = buffer;
            break;
        }
    }
    if (!next)
    {
        next = std::make_shared<std::vector<std::uint8_t>>(v210Size(width_, height_));
        if (pool_.size() < 4)
        {
            pool_.push_back(next);
        }
    }
    long long area = 0;
    for (auto const& rect : dirty)
    {
        area += static_cast<long long>(rect.w) * rect.h;
    }
    // Most of it changed: packed whole (every byte written). Else the last picture with only the rectangles that
    // changed packed again. In bands of lines, one job each: no two jobs write the same line.
    bool const whole = area * 2 >= static_cast<long long>(width_) * height_;
    auto const rowBytes = v210RowBytes(width_);
    int const bands = workers_->threads() + 1;
    std::vector<std::function<void()>> jobs;
    for (int band = 0; band < bands; ++band)
    {
        int const from = height_ * band / bands;
        int const to = height_ * (band + 1) / bands;
        jobs.emplace_back([&, from, to] {
            if (whole)
            {
                packV210RectWithOverlay(base_, &prepared_, next->data(), 0, from, width_, to - from);
                return;
            }
            std::memcpy(next->data() + static_cast<std::size_t>(from) * rowBytes, current_->data() + static_cast<std::size_t>(from) * rowBytes,
                static_cast<std::size_t>(to - from) * rowBytes);
            for (auto const& rect : dirty)
            {
                int const top = std::max(rect.y, from);
                int const bottom = std::min(rect.y + rect.h, to);
                if (top < bottom)
                {
                    packV210RectWithOverlay(base_, &prepared_, next->data(), rect.x, top, rect.w, bottom - top);
                }
            }
        });
    }
    workers_->run(jobs);
    counts_.packedPixels += whole ? static_cast<std::uint64_t>(width_) * static_cast<std::uint64_t>(height_) : static_cast<std::uint64_t>(area);
    std::shared_ptr<std::vector<std::uint8_t> const> picture = std::move(next);
    {
        std::lock_guard lock{currentMutex_};
        current_ = picture;
    }
    engine_.keepMultiviewPicture(op_, std::move(picture));
    ++counts_.composes;
}

std::vector<MultiviewComposer::Region> MultiviewComposer::regions(MultiviewState const& state) const
{
    std::vector<Region> out;
    bool const blend2d = overlayUsesBlend2d();
    std::string const dot = blend2d ? " \xC2\xB7 " : " - "; // U+00B7; the 8×8 font is ASCII
    auto const& cfg = engine_.config();
    double const s = height_ / 1080.0;
    int const pad = scaled(16, s, 2);
    auto const rectOf = [](MultiviewRect const& r) { return TileRect{r.x, r.y, r.w, r.h}; };
    // The widest timecode: its region does not change size with the digits.
    std::string const widestTc = "88:88:88:88";
    // The fixed widths of the regions, measured once.
    auto const measure = [this](std::string const& text, int size) {
        auto const key = std::make_pair(text, size);
        auto it = widths_.find(key);
        if (it == widths_.end())
        {
            it = widths_.emplace(key, overlay_.textWidth(text, size)).first;
        }
        return it->second;
    };
    Rgba const white{255, 255, 255, 255};
    Rgba const band{24, 30, 38, 255};

    // Header: the operator and the channel it follows (left), its state, speed and the position (right).
    {
        auto const& header = layout_.header;
        int const size = scaled(30, s, 8);
        std::string const left = state.label + dot + "FOLLOWING " + state.followLabel;
        std::string const right = stateText(state.state, state.speed) + "  " + formatTimecode(state.positionNs, cfg.format.rateNum, cfg.format.rateDen);
        int const rightW = std::min(header.w / 2, measure("PLAY -200%  " + widestTc, size) + 2 * pad) & ~1;
        TileRect const leftRect{header.x, header.y, header.w - rightW, header.h};
        TileRect const rightRect{header.x + header.w - rightW, header.y, rightW, header.h};
        out.push_back({leftRect, "hl" + left, [=](Overlay& o) {
                           o.fillRect(leftRect.x, leftRect.y, leftRect.w, leftRect.h, {14, 18, 24, 255});
                           barText(o, leftRect.x + pad, leftRect.y, leftRect.h, fitText(o, left, size, leftRect.w - 2 * pad), size, white);
                       }});
        out.push_back({rightRect, "hr" + right, [=](Overlay& o) {
                           o.fillRect(rightRect.x, rightRect.y, rightRect.w, rightRect.h, {14, 18, 24, 255});
                           int const w = o.textWidth(right, size);
                           barText(o, rightRect.x + rightRect.w - pad - w, rightRect.y, rightRect.h, right, size, white);
                       }});
    }

    std::size_t channel = 0;
    std::size_t camera = 0;
    for (auto const& tile : layout_.tiles)
    {
        auto const r = rectOf(tile.rect);
        auto const c = rectOf(tile.caption);
        if (tile.kind == "channel")
        {
            if (channel >= state.channels.size())
            {
                continue;
            }
            auto const ch = state.channels[channel++];
            // The frame: a thin border between tiles, the tally replaces it; controlled, an outline inside it (thicker
            // on the primary).
            int const border = scaled(6, s, 2);
            out.push_back({r, "f" + std::to_string(ch.tally) + (ch.controlled ? "c" : "") + (ch.primary ? "p" : ""), [=](Overlay& o) {
                               o.strokeRect(r.x, r.y, r.w, r.h, border, ch.tally != 0 ? tallyColour(ch.tally) : Rgba{40, 48, 60, 255});
                               if (ch.controlled)
                               {
                                   int const thickness = ch.primary ? scaled(10, s, 4) : scaled(4, s, 2);
                                   o.strokeRect(r.x + border, r.y + border, r.w - 2 * border, r.h - 2 * border, thickness, {250, 204, 21, 255});
                               }
                           }});
            if (c.h <= 0)
            {
                continue;
            }
            // The caption under the picture: state and speed, the label; the timecode of its last grain on the right.
            int const size = std::max(8, std::min(scaled(28, s, 8), c.h * 2 / 3));
            int const tcW = std::min(c.w / 2, measure(widestTc, size) + 2 * pad) & ~1;
            TileRect const tcRect{c.x + c.w - tcW, c.y, tcW, c.h};
            auto const text = stateText(ch.state, ch.speed);
            out.push_back({c, "c" + ch.label + '|' + ch.state + '|' + text, [=](Overlay& o) {
                               o.fillRect(c.x, c.y, c.w, c.h, band);
                               int const badgeH = std::min(c.h - 4, size * 4 / 3);
                               int const badgeW = o.textWidth(text, size) + 2 * pad;
                               int const badgeY = c.y + (c.h - badgeH) / 2;
                               o.fillRect(c.x + pad / 2, badgeY, badgeW, badgeH, stateColour(ch.state));
                               barText(o, c.x + pad / 2 + pad, badgeY, badgeH, text, size, white);
                               int const labelX = c.x + pad / 2 + badgeW + pad;
                               barText(o, labelX, c.y, c.h, fitText(o, ch.label, size, tcRect.x - labelX - pad), size, white);
                           }});
            out.push_back({tcRect, "t" + ch.timecode, [=](Overlay& o) {
                               o.fillRect(tcRect.x, tcRect.y, tcRect.w, tcRect.h, band);
                               int const w = o.textWidth(ch.timecode, size);
                               barText(o, tcRect.x + tcRect.w - pad - w, tcRect.y, tcRect.h, ch.timecode, size, white);
                           }});
            continue;
        }
        if (camera >= state.cameras.size())
        {
            continue;
        }
        auto const cam = state.cameras[camera++];
        int const thin = scaled(2, s, 2);
        int const size = std::max(8, std::min(scaled(22, s, 8), (c.h > 0 ? c.h : r.h / 7) * 2 / 3));
        // The frame: a thin border, NO FRAME across the middle when the camera has none at the position.
        out.push_back({r, std::string("f") + (cam.found ? "1" : "0"), [=](Overlay& o) {
                           o.strokeRect(r.x, r.y, r.w, r.h, thin, {40, 48, 60, 255});
                           if (!cam.found)
                           {
                               int const big = std::max(8, size * 3 / 2);
                               std::string const none = "NO FRAME";
                               o.text(r.x + (r.w - o.textWidth(none, big)) / 2, r.y + (r.h - big) / 2, none, big, {200, 200, 200, 255});
                           }
                       }});
        // The strip band above the picture: a segment for every channel showing this camera, in the channel's colour
        // (red while its tally is red), with the channel's label (taken with the state, under the engine lock).
        if (tile.strip.h > 0)
        {
            auto const t = rectOf(tile.strip);
            std::string key = "s";
            for (auto const& on : cam.on)
            {
                key += std::to_string(on.channel) + ':' + on.label + ':' + (on.red ? "r" : "") + ',';
            }
            out.push_back({t, key, [=](Overlay& o) {
                               int const count = static_cast<int>(cam.on.size());
                               if (count == 0)
                               {
                                   return;
                               }
                               int const gap = thin;
                               int const segment = t.w / count;
                               int const textSize = std::max(8, t.h * 3 / 4);
                               for (int i = 0; i < count; ++i)
                               {
                                   auto const& on = cam.on[static_cast<std::size_t>(i)];
                                   int const x = t.x + i * segment;
                                   int const w = segment - (i + 1 < count ? gap : 0);
                                   o.fillRect(x, t.y, w, t.h - gap, on.red ? tallyColour(1) : multiviewChannelColour(on.channel));
                                   barText(o, x + pad / 2, t.y, t.h - gap, fitText(o, on.label, textSize, w - pad), textSize, {0, 0, 0, 255});
                               }
                           }});
        }
        if (c.h <= 0)
        {
            continue;
        }
        // The caption under the picture: the camera's colour swatch and label; the timecode of the frame shown.
        int const tcW = std::min(c.w / 2, measure(widestTc, size) + pad) & ~1;
        TileRect const tcRect{c.x + c.w - tcW, c.y, tcW, c.h};
        out.push_back({c, "c" + cam.label + '|' + cam.colour, [=](Overlay& o) {
                           o.fillRect(c.x, c.y, c.w, c.h, band);
                           int const small = std::max(2, pad / 2);
                           int const swatch = size * 2 / 3;
                           o.fillRect(c.x + small, c.y + (c.h - swatch) / 2, swatch, swatch, parseHexColor(cam.colour, {59, 130, 246, 255}));
                           int const labelX = c.x + 2 * small + swatch;
                           barText(o, labelX, c.y, c.h, fitText(o, cam.label, size, tcRect.x - labelX - small), size, white);
                       }});
        out.push_back({tcRect, "t" + (cam.found ? cam.timecode : std::string{}), [=](Overlay& o) {
                           o.fillRect(tcRect.x, tcRect.y, tcRect.w, tcRect.h, band);
                           if (cam.found)
                           {
                               int const small = std::max(2, pad / 2);
                               barText(o, tcRect.x + tcRect.w - small - o.textWidth(cam.timecode, size), tcRect.y, tcRect.h, cam.timecode, size, white);
                           }
                       }});
    }
    return out;
}

void MultiviewComposer::updateOverlay(MultiviewState const& state, std::vector<TileRect>& dirty)
{
    auto const list = regions(state);
    if (regionKeys_.size() != list.size())
    {
        // Another set of regions (a channel or camera came or went from the state): everything is drawn again.
        regionKeys_.assign(list.size(), std::string{});
        drawOverlay(overlay_, [](Overlay&) {});
    }
    auto const overlaps = [](TileRect const& a, TileRect const& b) {
        return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
    };
    std::vector<TileRect> drawn;
    for (std::size_t i = 0; i < list.size(); ++i)
    {
        auto const& region = list[i];
        // Drawn again when its text changed, or when a region drawn before it cleared part of it.
        bool redraw = region.key != regionKeys_[i] || regionKeys_[i].empty();
        for (std::size_t k = 0; !redraw && k < drawn.size(); ++k)
        {
            redraw = overlaps(drawn[k], region.rect);
        }
        if (!redraw)
        {
            continue;
        }
        regionKeys_[i] = region.key;
        auto const& r = region.rect;
        drawOverlayRegion(overlay_, r.x, r.y, r.w, r.h, region.draw);
        prepareOverlayRect(overlay_, prepared_, r.x, r.y, r.w, r.h);
        drawn.push_back(r);
        dirty.push_back(r);
        ++counts_.overlays;
    }
}
} // namespace replay
