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
    // One kind of tile: `columns` a row, w×h each (16:9), with a strip band above and a caption band under each.
    struct Grid
    {
        char const* kind;
        std::vector<int> const* items;
        int columns;
        int w;
        int h;
        int strip;
        int caption;
        [[nodiscard]] int rows() const { return static_cast<int>((items->size() + static_cast<std::size_t>(columns) - 1) / static_cast<std::size_t>(columns)); }
        [[nodiscard]] int rowHeight() const { return strip + h + caption; }
    };
    auto const evenDown = [](int value) { return value & ~1; };
    auto const make = [&](char const* kind, std::vector<int> const& items, int columns, bool withStrip) {
        int const w = evenDown(kWidth / columns);
        int const h = evenDown(w * 9 / 16);
        return Grid{kind, &items, columns, w, h, withStrip ? evenDown(h / 12) : 0, withStrip ? evenDown(h / 8) : evenDown(h / 12)};
    };
    auto const count = static_cast<int>(channels.size());
    auto const channelGrid = make("channel", channels, count <= 2 ? 2 : count == 3 ? 3 : 4, false);
    int const channelLines = channelGrid.rows() * channelGrid.rowHeight();
    // Four cameras a row at 480×270; more a row (smaller) until every row fits.
    int const left = kHeight - kHeader - channelLines;
    auto cameraGrid = make("camera", cameras, 4, true);
    while (cameraGrid.columns < 16 && cameraGrid.rows() * cameraGrid.rowHeight() > left)
    {
        cameraGrid = make("camera", cameras, cameraGrid.columns + 1, true);
    }
    // The lines left over, shared evenly before each row and after the last.
    int const rows = channelGrid.rows() + cameraGrid.rows();
    int const spare = std::max(0, left - cameraGrid.rows() * cameraGrid.rowHeight());
    int const gap = rows > 0 ? evenDown(spare / (rows + 1)) : 0;
    int top = kHeader;
    for (Grid const* grid : {&channelGrid, static_cast<Grid const*>(&cameraGrid)})
    {
        auto const& items = *grid->items;
        int const used = std::min(grid->columns, static_cast<int>(items.size()));
        int const x0 = evenDown((kWidth - used * grid->w) / 2);
        for (int row = 0; row < grid->rows(); ++row)
        {
            top += gap;
            for (int column = 0; column < grid->columns; ++column)
            {
                auto const i = static_cast<std::size_t>(row * grid->columns + column);
                if (i >= items.size())
                {
                    break;
                }
                int const x = x0 + column * grid->w;
                MultiviewLayoutTile tile{grid->kind, items[i], scaled(x, top + grid->strip, grid->w, grid->h), {}, {}};
                tile.caption = scaled(x, top + grid->strip + grid->h, grid->w, grid->caption);
                if (grid->strip > 0)
                {
                    tile.strip = scaled(x, top, grid->w, grid->strip);
                }
                layout.tiles.push_back(tile);
            }
            top += grid->rowHeight();
        }
    }
    return layout;
}
} // namespace replay
