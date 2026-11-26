#include "playout/multiview.hpp"

#include <algorithm>

namespace replay
{
std::vector<MultiviewTile> multiviewPick(std::vector<MultiviewSource> const& cameras, std::uint64_t positionNs, int sourceCamera, std::uint64_t liveSlackNs)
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
            auto shown = frame != 0 && distance <= source.periodNs / 2 ? frame : 0;
            // Live: the recorder may not have stored this camera's frame at the position yet; its newest one, when
            // that is just before.
            if (shown == 0 && liveSlackNs != 0 && source.newestNs)
            {
                auto const newest = source.newestNs();
                if (newest != 0 && newest <= positionNs && positionNs - newest <= liveSlackNs)
                {
                    shown = newest;
                }
            }
            if (shown != 0)
            {
                tile.found = true;
                tile.frameNs = shown;
                tile.offsetNs = static_cast<std::int64_t>(shown) - static_cast<std::int64_t>(positionNs);
            }
        }
        tiles.push_back(tile);
    }
    return tiles;
}

MultiviewLayout multiviewLayout(int width, int height, std::vector<int> const& channels, std::vector<int> const& cameras)
{
    constexpr int kWidth = 1920;
    constexpr int kHeight = 1080;
    constexpr int kHeader = 60;
    MultiviewLayout layout;
    layout.width = width;
    layout.height = height;
    // A 1920×1080 rectangle on the house raster, each edge on an even sample.
    auto const scaled = [&](int x, int y, int w, int h) {
        auto const even = [](long long value, int size, int reference) { return static_cast<int>(value * size / reference) & ~1; };
        int const x0 = even(x, width, kWidth);
        int const y0 = even(y, height, kHeight);
        return MultiviewRect{x0, y0, std::min(even(x + w, width, kWidth), width & ~1) - x0, std::min(even(y + h, height, kHeight), height & ~1) - y0};
    };
    layout.header = scaled(0, 0, kWidth, kHeader);
    // A grid of `count` tiles, `columns` a row, w×h each, from line `top`; centred when one row is not full.
    auto const grid = [&](char const* kind, std::vector<int> const& items, int columns, int w, int h, int top) {
        int const used = std::min(columns, static_cast<int>(items.size()));
        int const left = (kWidth - used * w) / 2;
        for (std::size_t i = 0; i < items.size(); ++i)
        {
            int const column = static_cast<int>(i) % columns;
            int const row = static_cast<int>(i) / columns;
            layout.tiles.push_back({kind, items[i], scaled(left + column * w, top + row * h, w, h)});
        }
        return static_cast<int>((items.size() + static_cast<std::size_t>(columns) - 1) / static_cast<std::size_t>(columns)) * h;
    };
    auto const count = static_cast<int>(channels.size());
    int const channelColumns = count <= 2 ? 2 : count == 3 ? 3 : 4;
    int const channelW = kWidth / channelColumns;
    int const top = kHeader + grid("channel", channels, channelColumns, channelW, channelW * 9 / 16, kHeader);
    // Four cameras a row at 480×270; more a row (smaller) until every row fits.
    int const left = kHeight - top;
    int columns = 4;
    auto const rowsFor = [&](int c) { return static_cast<int>((cameras.size() + static_cast<std::size_t>(c) - 1) / static_cast<std::size_t>(c)); };
    while (columns < 16 && rowsFor(columns) * ((kWidth / columns) * 9 / 16) > left)
    {
        ++columns;
    }
    int const cameraW = kWidth / columns;
    grid("camera", cameras, columns, cameraW, cameraW * 9 / 16, top);
    return layout;
}
} // namespace replay
