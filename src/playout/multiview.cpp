#include "playout/multiview.hpp"

namespace replay
{
std::vector<MultiviewTile> multiviewPick(std::vector<MultiviewSource> const& cameras, std::uint64_t positionNs, int sourceCamera)
{
    std::vector<MultiviewTile> tiles;
    tiles.reserve(cameras.size());
    for (auto const& source : cameras)
    {
        MultiviewTile tile;
        tile.camera = source.camera;
        if (sourceCamera != 0 && source.nearestNs)
        {
            auto const frame = source.nearestNs(positionNs);
            auto const distance = frame > positionNs ? frame - positionNs : positionNs - frame;
            if (frame != 0 && distance <= source.periodNs / 2)
            {
                tile.found = true;
                tile.frameNs = frame;
                tile.offsetNs = static_cast<std::int64_t>(frame) - static_cast<std::int64_t>(positionNs);
            }
        }
        tiles.push_back(tile);
    }
    return tiles;
}
} // namespace replay
