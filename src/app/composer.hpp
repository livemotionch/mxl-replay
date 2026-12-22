#pragma once

#include "app/engine.hpp"
#include "media/frame.hpp"
#include "media/mosaic.hpp"
#include "media/overlay.hpp"
#include "media/scale.hpp"
#include "playout/multiview.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace replay
{
// The camera tiles' decoded frames, shared by every operator's composer (docs/plans/multiview.md §3): a stored
// frame is decoded once at a size, whoever shows it. Small: the newest `capacity` frames are kept.
class MultiviewTileCache
{
public:
    explicit MultiviewTileCache(std::size_t capacity = 64)
        : capacity_(capacity)
    {
    }
    // The camera's stored frame at `frameNs`, decoded at least `minWidth` wide (Engine::decodeStoredFrame). Null
    // when there is none. Decoded without the cache's lock: two operators asking at once may both decode it.
    // With `unread`, never waits for the disk (Engine::decodeStoredFrame, 1.8.7-lm.42): null and `*unread` when the
    // frame is not in the page cache yet.
    std::shared_ptr<Frame10 const> get(Engine const& engine, int camera, std::uint64_t frameNs, int minWidth, bool* unread = nullptr);
    // The frames decoded so far (tests).
    [[nodiscard]] std::uint64_t decodes() const;

private:
    using Key = std::tuple<int, std::uint64_t, int>;
    struct Entry
    {
        std::shared_ptr<Frame10 const> frame;
        std::uint64_t used = 0;
    };
    std::size_t capacity_;
    mutable std::mutex mutex_;
    std::map<Key, Entry> entries_;
    std::uint64_t clock_ = 0;
    std::uint64_t decodes_ = 0;
};

// A few threads that run a compose's independent parts (tiles, bands of a tile, bands of the packing) beside the
// composer's own thread, at its lower CPU priority (nice +10). With no threads, everything runs on the caller.
class MultiviewWorkers
{
public:
    MultiviewWorkers(int threads, std::string const& name);
    ~MultiviewWorkers();
    MultiviewWorkers(MultiviewWorkers const&) = delete;
    MultiviewWorkers& operator=(MultiviewWorkers const&) = delete;
    // Runs `meanwhile` on the calling thread, then helps with `jobs`; returns when every job is done.
    void run(std::vector<std::function<void()>> const& jobs, std::function<void()> const& meanwhile = {});
    [[nodiscard]] int threads() const { return static_cast<int>(threads_.size()); }

private:
    void loop();
    // Takes and runs jobs until none is left; called with the lock held, returns with it held.
    void work(std::unique_lock<std::mutex>& lock);
    std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable done_;
    std::vector<std::function<void()>> const* jobs_ = nullptr;
    std::size_t next_ = 0;
    std::size_t finished_ = 0;
    bool stop_ = false;
    std::vector<std::thread> threads_;
};

// One operator's multiview picture (docs/plans/multiview.md §3): v210 at the house raster, the operator's channels and
// every camera at the synced pick, with their overlays. compose() runs on the operator's composer thread at the tile
// rate (runMultiviewComposer); the operator's output thread writes latest() on every house grain and never waits for
// a compose. A compose takes the engine lock only to take what it shows (Engine::multiviewState: the state and
// references to the channels' last pictures, nothing copied): the compares, decodes, the scaling and the overlay run
// without it, so channel playout never waits for it. Only what changed is drawn again: a tile whose picture changed,
// an overlay region (header, a tile's frame, strip, caption or timecode) whose text changed; and only those rectangles
// are packed into the new picture.
class MultiviewComposer
{
public:
    // `workers`: threads beside the composer's own (-1: a quarter of the CPUs, at most 3).
    MultiviewComposer(Engine& engine, int op, MultiviewTileCache& cache, int workers = -1);
    ~MultiviewComposer();

    // Composes a picture from the state now and returns the latest picture (v210Size of the house raster), valid until
    // the next call on this thread. `taiNs` is the tile grain it is for (not used for the content: the state is now's).
    std::vector<std::uint8_t> const& compose(std::uint64_t taiNs);
    // The latest finished picture, from any thread: never written into again.
    [[nodiscard]] std::shared_ptr<std::vector<std::uint8_t> const> latest() const;
    [[nodiscard]] MultiviewLayout const& layout() const { return layout_; }
    [[nodiscard]] int op() const { return op_; }
    // House grains per tile refresh (mosaicStep: 2 at 50p).
    [[nodiscard]] std::uint64_t step() const { return step_; }
    // The operator's composer thread: composes on the tile grid (every step()-th house grain) until `stop`, at a lower
    // CPU priority than the channels' playout (nice +10). A tile grain that begins while the last compose still runs
    // is skipped (multiview_compose_skipped_total): the output repeats the last picture one tile period more.
    void run(std::atomic<bool> const& stop);

    // What the composes did (also in the metrics): tiles drawn, repeated (unchanged), missing and unread (the frame
    // not in memory yet: the tile keeps its last picture, 1.8.7-lm.42), overlay regions drawn, pictures composed, and
    // the lines of tiles and regions packed.
    struct Counts
    {
        std::uint64_t drawn = 0;
        std::uint64_t repeat = 0;
        std::uint64_t missing = 0;
        std::uint64_t unread = 0;
        std::uint64_t overlays = 0;
        std::uint64_t composes = 0;
        std::uint64_t packedPixels = 0;
    };
    [[nodiscard]] Counts const& counts() const { return counts_; }
    // Called on the composer thread after each compose in run(), with the tile grain's time (the WebRTC stream's
    // latest-picture handoff, PreviewPublisher::picture): it must not wait. Set before run() starts.
    void onComposed(std::function<void(std::uint64_t)> hook) { onComposed_ = std::move(hook); }

private:
    // One part of the overlay drawn on its own: drawn again (cleared and drawn clipped to `rect`) only when `key`
    // changed, or a region before it that overlaps it was drawn again.
    struct Region
    {
        TileRect rect;
        std::string key;
        std::function<void(Overlay&)> draw;
    };
    void refresh();
    // The overlay's regions for `state`.
    [[nodiscard]] std::vector<Region> regions(MultiviewState const& state) const;
    // Draws the regions that changed; their rectangles are added to `dirty`.
    void updateOverlay(MultiviewState const& state, std::vector<TileRect>& dirty);
    void countTile(char const* result);
    void publish(std::vector<TileRect> const& dirty);

    Engine& engine_;
    int op_;
    MultiviewTileCache& cache_;
    int width_;
    int height_;
    std::uint64_t step_;
    MultiviewLayout layout_;
    // The tiles composed so far, without the overlay.
    Frame10 base_;
    // What each tile shows now: a channel's last picture, or a camera's (camera, frame); `valid` once drawn.
    struct TileShown
    {
        bool valid = false;
        bool missing = false;
        std::uint64_t frameNs = 0;
        std::shared_ptr<std::vector<std::uint8_t> const> picture;
    };
    std::vector<TileShown> shown_;
    // The channels' last pictures (Engine::multiviewState).
    std::vector<std::shared_ptr<std::vector<std::uint8_t> const>> pictures_;
    Overlay overlay_;
    PreparedOverlay prepared_;
    // Text widths that do not change (the widest timecode at a size).
    mutable std::map<std::pair<std::string, int>, int> widths_;
    // The key each region was last drawn with (empty: never).
    std::vector<std::string> regionKeys_;
    // The last composed picture. A new picture is written into a buffer nobody else holds (a copy of the last one with
    // the changed rectangles packed again) and handed out (to the output and the preview,
    // Engine::keepMultiviewPicture) only when it is complete; a picture handed out is never written into again, so a
    // reader holding it needs no lock.
    mutable std::mutex currentMutex_;
    std::shared_ptr<std::vector<std::uint8_t> const> current_;
    // Buffers for the next pictures: one is reused once nobody but this pool holds it.
    std::vector<std::shared_ptr<std::vector<std::uint8_t>>> pool_;
    std::unique_ptr<MultiviewWorkers> workers_;
    Counts counts_;
    std::function<void(std::uint64_t)> onComposed_;
};

// An operator's multiview for its WebRTC stream (SPECIFICATION.md §8.9): the composer's latest picture, scaled
// (bilinear) to `width`×`height` and converted to NV12 on the encoder's thread; the composer never waits for it.
class MultiviewPreviewSource final : public PreviewSource
{
public:
    // `device`: scale and convert on the GPU into the encoder's device frame (NVENC); false: on the CPU (x264).
    MultiviewPreviewSource(std::shared_ptr<MultiviewComposer const> composer, int width, int height, bool device = false);
    [[nodiscard]] int width() const override { return width_; }
    [[nodiscard]] int height() const override { return height_; }
    [[nodiscard]] bool onDevice() const override { return device_; }
    bool copyTo(std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma, int chromaPitch, bool deviceTarget) const override;

private:
    std::shared_ptr<MultiviewComposer const> composer_;
    int width_;
    int height_;
    int sourceWidth_;
    int sourceHeight_;
    bool device_;
    // The scaled picture (the encoder's thread only).
    mutable Frame10 scaled_;
};

// The colour of a channel in the multiview's camera strips (channels have no colour of their own yet).
[[nodiscard]] Rgba multiviewChannelColour(int channel);
} // namespace replay
