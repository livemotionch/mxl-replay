// The multiview's overlay (docs/plans/multiview.md §3): an RGBA layer with rectangles and text, blended onto the
// composed v210 picture. Ported from mxl-multiviewer 1.4.6 src/media/overlay.{hpp,cpp} and the overlay blend of its
// src/media/scale.cpp (Apache License 2.0, Copyright (c) 2026 Adrian Hilber); see NOTICE.
#pragma once

#include "media/frame.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace replay
{
struct Rgba
{
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;
    std::uint8_t a = 255;
};

// "#rrggbb" or "#rrggbbaa"; `fallback` for anything else.
Rgba parseHexColor(std::string const& text, Rgba fallback = {0, 0, 0, 255});

// Straight (not premultiplied) RGBA, row after row, transparent where nothing is drawn.
struct Overlay
{
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> rgba;

    void resize(int w, int h);
    void clear();
    void fillRect(int x, int y, int w, int h, Rgba color);
    // A border `thickness` wide inside the rectangle.
    void strokeRect(int x, int y, int w, int h, int thickness, Rgba color);
    // `y` is the top of the em box; `pixelSize` the em height.
    void text(int x, int y, std::string const& value, int pixelSize, Rgba color);
    // Advance width of `value` as text() draws it at this size.
    [[nodiscard]] int textWidth(std::string const& value, int pixelSize) const;

    // Set by drawOverlay while a Blend2D context owns the layer. Null on the bitmap path.
    void* blContext = nullptr;
    // The Blend2D image the layer is drawn on, kept between drawOverlayRegion calls (premultiplied); null on the
    // bitmap path.
    std::shared_ptr<void> blImage;
    // The bitmap path draws only inside [clipX0, clipX1) × [clipY0, clipY1) (drawOverlayRegion); -1: everywhere.
    int clipX0 = -1, clipY0 = -1, clipX1 = -1, clipY1 = -1;
};

// Clears the overlay and runs `draw` on it: rasterised with Blend2D (DejaVu Sans) when built with it, else with
// the 8×8 bitmap font.
void drawOverlay(Overlay& overlay, std::function<void(Overlay&)> const& draw);
// Clears only the rectangle x, y, w, h of the overlay and runs `draw` clipped to it: what is outside stays as it was
// (the multiview redraws only what changed).
void drawOverlayRegion(Overlay& overlay, int x, int y, int w, int h, std::function<void(Overlay&)> const& draw);

// True when this binary rasterises the overlay with Blend2D (REPLAY_WITH_BLEND2D).
bool overlayUsesBlend2d();

// `text` cut at a code point boundary and marked with an ellipsis so it is at most `maxWidth` wide.
std::string fitText(Overlay const& overlay, std::string text, int size, int maxWidth);

// An overlay converted once (when it changes) into 10-bit limited-range BT.709 Y'CbCr with its alpha, and the runs
// of each row that have something to blend.
struct PreparedOverlay
{
    int width = 0;
    int height = 0;
    std::vector<std::uint16_t> y, cb, cr;
    std::vector<std::uint8_t> a, ca;                     // luma alpha per pixel, chroma alpha per pair
    std::vector<std::vector<std::pair<int, int>>> spans; // per row: [x0, x1) with something to blend
};
PreparedOverlay prepareOverlay(Overlay const& overlay);
// The same into `out`, reusing its buffers.
void prepareOverlay(Overlay const& overlay, PreparedOverlay& out);
// Only the rectangle x, y, w, h converted again into `out` (prepared before from an overlay of this size, else all
// of it is), and the runs of its rows found again.
void prepareOverlayRect(Overlay const& overlay, PreparedOverlay& out, int x, int y, int w, int h);

// Packs `base` into v210 (`rowBytes` per line, 0: v210RowBytes) with `overlay` (may be null, or of another size:
// none) blended on top, one line at a time: `base` itself is not changed.
void packV210WithOverlay(Frame10 const& base, PreparedOverlay const* overlay, std::uint8_t* v210, int rowBytes = 0);
// The same for the rectangle x, y, w, h only, widened to whole v210 groups (6 pixels): the rest of `v210` is not
// written.
void packV210RectWithOverlay(Frame10 const& base, PreparedOverlay const* overlay, std::uint8_t* v210, int x, int y, int w, int h, int rowBytes = 0);
} // namespace replay
