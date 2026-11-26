#pragma once

#include <cstdint>
#include <functional>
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
[[nodiscard]] std::vector<MultiviewTile> multiviewPick(std::vector<MultiviewSource> const& cameras, std::uint64_t positionNs, int sourceCamera);
} // namespace replay
