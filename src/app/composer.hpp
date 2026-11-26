#pragma once

#include "app/engine.hpp"
#include "media/frame.hpp"
#include "media/overlay.hpp"
#include "playout/multiview.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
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
    std::shared_ptr<Frame10 const> get(Engine const& engine, int camera, std::uint64_t frameNs, int minWidth);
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

// One operator's multiview picture (docs/plans/multiview.md §3): v210 at the house raster, the operator's channels and
// every camera at the synced pick, with their overlays. Called by the operator's own output thread once per house
// grain; it composes again on every mosaicStep-th grain (25/s at 50p) and gives the last picture in between. It takes
// the engine lock only to take what it shows (Engine::multiviewState: the state and references to the channels' last
// pictures, nothing copied): the compares, decodes, the scaling and the overlay run without it, so channel playout
// never waits for it.
class MultiviewComposer
{
public:
    MultiviewComposer(Engine& engine, int op, MultiviewTileCache& cache);

    // The picture for the house grain at `taiNs` (v210Size of the house raster), valid until the next call.
    std::vector<std::uint8_t> const& compose(std::uint64_t taiNs);
    [[nodiscard]] MultiviewLayout const& layout() const { return layout_; }
    [[nodiscard]] int op() const { return op_; }

    // What the composes did (also in the metrics): tiles drawn, repeated (unchanged) and missing, overlays drawn,
    // and pictures composed.
    struct Counts
    {
        std::uint64_t drawn = 0;
        std::uint64_t repeat = 0;
        std::uint64_t missing = 0;
        std::uint64_t overlays = 0;
        std::uint64_t composes = 0;
    };
    [[nodiscard]] Counts const& counts() const { return counts_; }

private:
    void refresh();
    // The overlay of `state`: drawn and prepared again only when its text changed.
    bool updateOverlay(MultiviewState const& state);
    void countTile(char const* result);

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
    std::string overlayKey_;
    // The last composed picture. A new picture is packed into a buffer of its own and handed out (to the output and
    // the preview, Engine::keepMultiviewPicture) only when it is complete; a picture handed out is never written into
    // again, so a reader holding it needs no lock.
    std::shared_ptr<std::vector<std::uint8_t> const> current_;
    bool composed_ = false;
    std::uint64_t lastIndex_ = 0;
    Counts counts_;
};

// The colour of a channel in the multiview's camera strips (channels have no colour of their own yet).
[[nodiscard]] Rgba multiviewChannelColour(int channel);
} // namespace replay
