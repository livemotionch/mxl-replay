#pragma once

#include "media/frame.hpp"

#include <cstdint>

namespace replay
{
enum class ScaleFilter
{
    Bilinear,
    Bicubic
};

// Scale a 10-bit 4:2:2 frame onto another raster. Used when an input is not the house format.
void scaleFrame(Frame10 const& src, Frame10& dst, ScaleFilter filter);

// A rectangle of a picture: x and w even (a chroma pair is never split).
struct TileRect
{
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

// Bilinear scale (fixed point, pixel centres; 2:1 is a 2×2 box) of a whole picture into `rect` of `dst`. Only the
// source lines the rectangle needs are read; a packed v210 source is unpacked a line at a time. A rectangle with an
// odd x or w is not drawn.
void scaleFrameInto(Frame10& dst, TileRect const& rect, Frame10 const& src);
void scaleV210Into(Frame10& dst, TileRect const& rect, std::uint8_t const* v210, int width, int height);
// `rect` of `dst` in one colour.
void fillRect10(Frame10& dst, TileRect const& rect, std::uint16_t y, std::uint16_t cb, std::uint16_t cr);
} // namespace replay
