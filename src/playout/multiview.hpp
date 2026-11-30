#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace replay
{
// One camera as the synced pick sees it: its index only, nothing is read.
struct MultiviewSource
{
    int camera = 1;
    // Its source period (HFR: house period / factor): a frame further than half of it from the position is not shown.
    std::uint64_t periodNs = 0;
    // The TAI of its stored frame nearest a time (FrameRing::nearestNs); 0 when it has none.
    std::function<std::uint64_t(std::uint64_t)> nearestNs;
    // The TAI of its newest stored frame (FrameRing::newestNs); 0 when it has none. Only a live pick asks it.
    std::function<std::uint64_t()> newestNs;
};

struct MultiviewTile
{
    int camera = 1;
    bool found = false;
    std::uint64_t frameNs = 0;
    // frameNs minus the position.
    std::int64_t offsetNs = 0;
};

// The synced pick (docs/plans/multiview.md §2): each camera's stored frame nearest `positionNs` within half its
// source period (an HFR camera lands on its nearest phase), else none, never a distant frame. `sourceCamera` is the
// camera the followed channel plays: 0 (uploads) has no TAI relation to the cameras, so every tile is none.
// `liveSlackNs` (non-zero only while the followed channel is live): a camera whose frame at the position is not
// recorded yet shows its newest frame when that is at or before the position and at most `liveSlackNs` before it (a
// camera that stopped recording still shows none).
[[nodiscard]] std::vector<MultiviewTile> multiviewPick(std::vector<MultiviewSource> const& cameras, std::uint64_t positionNs, int sourceCamera,
    std::uint64_t liveSlackNs = 0);

// One rectangle of the composed multiview picture. x and w are even, and so are y and h.
struct MultiviewRect
{
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

struct MultiviewLayoutTile
{
    std::string kind; // "channel" or "camera"
    int index = 1;    // the channel or camera number
    // The picture.
    MultiviewRect rect;
    // The caption band right under the picture (label, state, timecode): outside the picture, it hides nothing.
    MultiviewRect caption;
    // A camera's band right above the picture for the channels showing it ("on" strips); empty for a channel.
    MultiviewRect strip;
};

struct MultiviewLayout
{
    int width = 0;
    int height = 0;
    MultiviewRect header;
    // The channels first, in the operator's order, then the cameras.
    std::vector<MultiviewLayoutTile> tiles;
};

// The multiview's layout (docs/plans/multiview.md §3), laid out on a 1920×1080 raster and scaled to the house's: a
// header strip 60 lines high; the operator's channels on top (two a row at 960×540, three at 640×360, else four a
// row at 480×270), centred, each with a caption band under it (1/12 of its height); the cameras below, four a row at
// 480×270, each with a strip band above (1/12) and a caption band under it (1/8), more a row and smaller when their
// rows would not fit the lines left. The lines left over are shared evenly before each row and after the last (no
// empty band at the bottom). Edges are even. `channels` and `cameras` are the channel and camera numbers.
[[nodiscard]] MultiviewLayout multiviewLayout(int width, int height, std::vector<int> const& channels, std::vector<int> const& cameras);
} // namespace replay
