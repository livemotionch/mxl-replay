#include "media/scale.hpp"

#include "media/v210.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>

namespace replay
{
namespace
{
float cubic(float x)
{
    x = std::fabs(x);
    if (x <= 1.f)
    {
        return 1.5f * x * x * x - 2.5f * x * x + 1.f;
    }
    if (x < 2.f)
    {
        return -0.5f * x * x * x + 2.5f * x * x - 4.f * x + 2.f;
    }
    return 0.f;
}

std::uint16_t samplePlane(std::vector<std::uint16_t> const& plane, int width, int height, float x, float y, ScaleFilter filter)
{
    if (width <= 0 || height <= 0)
    {
        return 0;
    }
    x = std::clamp(x, 0.f, static_cast<float>(width - 1));
    y = std::clamp(y, 0.f, static_cast<float>(height - 1));
    auto at = [&](int px, int py) {
        px = std::clamp(px, 0, width - 1);
        py = std::clamp(py, 0, height - 1);
        return static_cast<float>(plane[static_cast<std::size_t>(py * width + px)]);
    };
    if (filter == ScaleFilter::Bilinear)
    {
        int const x0 = static_cast<int>(std::floor(x));
        int const y0 = static_cast<int>(std::floor(y));
        int const x1 = std::min(x0 + 1, width - 1);
        int const y1 = std::min(y0 + 1, height - 1);
        float const fx = x - static_cast<float>(x0);
        float const fy = y - static_cast<float>(y0);
        float const v = (at(x0, y0) * (1.f - fx) + at(x1, y0) * fx) * (1.f - fy) + (at(x0, y1) * (1.f - fx) + at(x1, y1) * fx) * fy;
        return static_cast<std::uint16_t>(std::clamp(v, 0.f, 1023.f));
    }
    int const x0 = static_cast<int>(std::floor(x));
    int const y0 = static_cast<int>(std::floor(y));
    float const fx = x - static_cast<float>(x0);
    float const fy = y - static_cast<float>(y0);
    float sum = 0.f;
    float wsum = 0.f;
    for (int ky = -1; ky <= 2; ++ky)
    {
        for (int kx = -1; kx <= 2; ++kx)
        {
            float const w = cubic(static_cast<float>(kx) - fx) * cubic(static_cast<float>(ky) - fy);
            sum += at(x0 + kx, y0 + ky) * w;
            wsum += w;
        }
    }
    float const v = wsum == 0.f ? 0.f : sum / wsum;
    return static_cast<std::uint16_t>(std::clamp(v, 0.f, 1023.f));
}
} // namespace

void scaleFrame(Frame10 const& src, Frame10& dst, ScaleFilter filter)
{
    if (dst.width <= 0 || dst.height <= 0)
    {
        return;
    }
    if (dst.y.size() != static_cast<std::size_t>(dst.width * dst.height))
    {
        dst.allocate(dst.width, dst.height);
    }
    if (src.width == dst.width && src.height == dst.height)
    {
        dst = src;
        return;
    }
    int const scw = std::max(1, src.width / 2);
    int const dcw = std::max(1, dst.width / 2);
    for (int y = 0; y < dst.height; ++y)
    {
        float const sy = (static_cast<float>(y) + 0.5f) * static_cast<float>(src.height) / static_cast<float>(dst.height) - 0.5f;
        for (int x = 0; x < dst.width; ++x)
        {
            float const sx = (static_cast<float>(x) + 0.5f) * static_cast<float>(src.width) / static_cast<float>(dst.width) - 0.5f;
            dst.y[static_cast<std::size_t>(y * dst.width + x)] = samplePlane(src.y, src.width, src.height, sx, sy, filter);
        }
        for (int x = 0; x < dcw; ++x)
        {
            float const sx = (static_cast<float>(x) + 0.5f) * static_cast<float>(scw) / static_cast<float>(dcw) - 0.5f;
            dst.cb[static_cast<std::size_t>(y * dcw + x)] = samplePlane(src.cb, scw, src.height, sx, sy, filter);
            dst.cr[static_cast<std::size_t>(y * dcw + x)] = samplePlane(src.cr, scw, src.height, sx, sy, filter);
        }
    }
}

namespace
{
// One source line: `width` luma and width / 2 chroma samples.
struct LineRef
{
    std::uint16_t const* y = nullptr;
    std::uint16_t const* cb = nullptr;
    std::uint16_t const* cr = nullptr;
};

// Source sample positions of one destination axis in 1/256 steps: index of the left (top) sample and the weight of
// the right (bottom) one.
struct Taps
{
    std::vector<int> index;
    std::vector<int> weight;
};

Taps taps(int dst, int src)
{
    Taps out;
    out.index.resize(static_cast<std::size_t>(std::max(0, dst)));
    out.weight.resize(out.index.size());
    for (int i = 0; i < dst; ++i)
    {
        // Pixel centres: (i + 0.5) · src / dst − 0.5, in 1/256.
        long long const pos = ((2LL * i + 1) * src * 256) / (2LL * dst) - 128;
        long long const clamped = std::clamp<long long>(pos, 0, static_cast<long long>(src - 1) * 256);
        out.index[static_cast<std::size_t>(i)] = static_cast<int>(clamped >> 8);
        out.weight[static_cast<std::size_t>(i)] = out.index[static_cast<std::size_t>(i)] + 1 < src ? static_cast<int>(clamped & 255) : 0;
    }
    return out;
}

// The scale itself; `line(row)` gives source line `row` (valid until the next call with another row).
void scaleLines(Frame10& dst, TileRect const& rect, int width, int height, int rowBegin, int rowEnd, std::function<LineRef(int, int)> const& line)
{
    // x and w are even (TileRect): an odd x would read a luma tap before the rectangle's first (out of bounds) and
    // split a chroma pair. Such a rectangle is not drawn.
    if ((rect.x & 1) != 0 || (rect.w & 1) != 0)
    {
        return;
    }
    int const x0 = std::clamp(rect.x & ~1, 0, dst.width);
    int const y0 = std::clamp(rect.y, 0, dst.height);
    int const w = (std::min(rect.x + rect.w, dst.width) - x0) & ~1;
    int const h = std::min(rect.y + rect.h, dst.height) - y0;
    if (w <= 0 || h <= 0 || width < 2 || height < 1)
    {
        return;
    }
    // Offsets into the rectangle when it starts outside the picture.
    int const skipX = x0 - rect.x;
    int const skipY = y0 - rect.y;
    auto const lumaX = taps(rect.w, width);
    auto const chromaX = taps(rect.w / 2, width / 2);
    auto const rows = taps(rect.h, height);
    int const dcw = dst.width / 2;
    std::vector<std::uint16_t> upper(static_cast<std::size_t>(width) * 2u);
    // Only the rectangle's rows [rowBegin, rowEnd) (a band of it, drawn beside the others).
    for (int dy = std::max(0, rowBegin - skipY); dy < std::min(h, rowEnd - skipY); ++dy)
    {
        auto const r = static_cast<std::size_t>(dy + skipY);
        int const sy = rows.index[r];
        int const fy = rows.weight[r];
        // The top line is kept while the bottom one is read (a v210 source has one line buffer).
        auto const top = line(sy, 0);
        auto const bottom = fy != 0 ? line(sy + 1, 1) : top;
        auto* outY = dst.y.data() + static_cast<std::size_t>(y0 + dy) * static_cast<std::size_t>(dst.width) + static_cast<std::size_t>(x0);
        for (int dx = 0; dx < w; ++dx)
        {
            auto const c = static_cast<std::size_t>(dx + skipX);
            int const sx = lumaX.index[c];
            int const fx = lumaX.weight[c];
            int const sx1 = fx != 0 ? sx + 1 : sx;
            int const a = top.y[sx] * (256 - fx) + top.y[sx1] * fx;
            int const b = bottom.y[sx] * (256 - fx) + bottom.y[sx1] * fx;
            outY[dx] = static_cast<std::uint16_t>((a * (256 - fy) + b * fy + 32768) >> 16);
        }
        auto* outCb = dst.cb.data() + static_cast<std::size_t>(y0 + dy) * static_cast<std::size_t>(dcw) + static_cast<std::size_t>(x0 / 2);
        auto* outCr = dst.cr.data() + static_cast<std::size_t>(y0 + dy) * static_cast<std::size_t>(dcw) + static_cast<std::size_t>(x0 / 2);
        for (int dx = 0; dx < w / 2; ++dx)
        {
            auto const c = static_cast<std::size_t>(dx + skipX / 2);
            int const sx = chromaX.index[c];
            int const fx = chromaX.weight[c];
            int const sx1 = fx != 0 ? sx + 1 : sx;
            auto const mix = [&](std::uint16_t const* t, std::uint16_t const* u) {
                int const a = t[sx] * (256 - fx) + t[sx1] * fx;
                int const b = u[sx] * (256 - fx) + u[sx1] * fx;
                return static_cast<std::uint16_t>((a * (256 - fy) + b * fy + 32768) >> 16);
            };
            outCb[dx] = mix(top.cb, bottom.cb);
            outCr[dx] = mix(top.cr, bottom.cr);
        }
    }
}
} // namespace

namespace
{
// True when `rect` lies inside `dst` with an even x and w (the fast paths below need no clipping).
bool inside(Frame10 const& dst, TileRect const& rect)
{
    return (rect.x & 1) == 0 && (rect.w & 1) == 0 && rect.x >= 0 && rect.y >= 0 && rect.w > 0 && rect.h > 0 && rect.x + rect.w <= dst.width &&
           rect.y + rect.h <= dst.height;
}

// A source exactly the rectangle's size (a 1/4 JPEG decode of a 1080 camera on a 480×270 tile): copied.
void copyInto(Frame10& dst, TileRect const& rect, Frame10 const& src, int rowBegin, int rowEnd)
{
    int const dcw = dst.width / 2;
    int const scw = src.width / 2;
    for (int row = std::max(0, rowBegin); row < std::min(rect.h, rowEnd); ++row)
    {
        auto const d = static_cast<std::size_t>(rect.y + row);
        auto const r = static_cast<std::size_t>(row);
        std::memcpy(dst.y.data() + d * static_cast<std::size_t>(dst.width) + static_cast<std::size_t>(rect.x), src.y.data() + r * static_cast<std::size_t>(src.width),
            static_cast<std::size_t>(rect.w) * 2u);
        std::memcpy(dst.cb.data() + d * static_cast<std::size_t>(dcw) + static_cast<std::size_t>(rect.x / 2), src.cb.data() + r * static_cast<std::size_t>(scw),
            static_cast<std::size_t>(rect.w / 2) * 2u);
        std::memcpy(dst.cr.data() + d * static_cast<std::size_t>(dcw) + static_cast<std::size_t>(rect.x / 2), src.cr.data() + r * static_cast<std::size_t>(scw),
            static_cast<std::size_t>(rect.w / 2) * 2u);
    }
}

// A source exactly twice the rectangle's size: the 2×2 box the bilinear scale gives there.
void halveInto(Frame10& dst, TileRect const& rect, Frame10 const& src, int rowBegin, int rowEnd)
{
    int const dcw = dst.width / 2;
    int const scw = src.width / 2;
    auto const box = [](std::uint16_t const* t, std::uint16_t const* b, std::uint16_t* out, int n) {
        for (int i = 0; i < n; ++i)
        {
            out[i] = static_cast<std::uint16_t>((t[2 * i] + t[2 * i + 1] + b[2 * i] + b[2 * i + 1] + 2) >> 2);
        }
    };
    for (int row = std::max(0, rowBegin); row < std::min(rect.h, rowEnd); ++row)
    {
        auto const d = static_cast<std::size_t>(rect.y + row);
        auto const t = static_cast<std::size_t>(2 * row);
        box(src.y.data() + t * static_cast<std::size_t>(src.width), src.y.data() + (t + 1) * static_cast<std::size_t>(src.width),
            dst.y.data() + d * static_cast<std::size_t>(dst.width) + static_cast<std::size_t>(rect.x), rect.w);
        box(src.cb.data() + t * static_cast<std::size_t>(scw), src.cb.data() + (t + 1) * static_cast<std::size_t>(scw),
            dst.cb.data() + d * static_cast<std::size_t>(dcw) + static_cast<std::size_t>(rect.x / 2), rect.w / 2);
        box(src.cr.data() + t * static_cast<std::size_t>(scw), src.cr.data() + (t + 1) * static_cast<std::size_t>(scw),
            dst.cr.data() + d * static_cast<std::size_t>(dcw) + static_cast<std::size_t>(rect.x / 2), rect.w / 2);
    }
}
} // namespace

void scaleFrameInto(Frame10& dst, TileRect const& rect, Frame10 const& src, int rowBegin, int rowEnd)
{
    if (rowEnd < 0)
    {
        rowEnd = rect.h;
    }
    if (src.empty())
    {
        return;
    }
    if (inside(dst, rect) && src.width == rect.w && src.height == rect.h)
    {
        copyInto(dst, rect, src, rowBegin, rowEnd);
        return;
    }
    if (inside(dst, rect) && src.width == 2 * rect.w && src.height == 2 * rect.h)
    {
        halveInto(dst, rect, src, rowBegin, rowEnd);
        return;
    }
    int const scw = src.width / 2;
    scaleLines(dst, rect, src.width, src.height, rowBegin, rowEnd, [&src, scw](int row, int) {
        auto const r = static_cast<std::size_t>(row);
        return LineRef{src.y.data() + r * static_cast<std::size_t>(src.width), src.cb.data() + r * static_cast<std::size_t>(scw),
            src.cr.data() + r * static_cast<std::size_t>(scw)};
    });
}

namespace
{
// scaleV210Into at exactly half the size (two channels in the multiview): the 2×2 box the bilinear scale gives there,
// straight from the packed words, two groups (12 pixels, 6 out) at a time. The top and bottom words are summed
// before the samples are taken apart: fields 0 and 2 of a word are 10 bits apart, so their 11-bit sums do not meet.
void halveV210Into(Frame10& dst, TileRect const& rect, std::uint8_t const* v210, int width, int rowBegin, int rowEnd)
{
    auto const rowBytes = v210RowBytes(width);
    int const dcw = dst.width / 2;
    constexpr std::uint32_t kOuter = 0x3ff003ffu;
    for (int dy = std::max(0, rowBegin); dy < std::min(rect.h, rowEnd); ++dy)
    {
        auto const* top = v210 + static_cast<std::size_t>(2 * dy) * rowBytes;
        auto const* bottom = top + rowBytes;
        auto* outY = dst.y.data() + static_cast<std::size_t>(rect.y + dy) * static_cast<std::size_t>(dst.width) + static_cast<std::size_t>(rect.x);
        auto* outCb = dst.cb.data() + static_cast<std::size_t>(rect.y + dy) * static_cast<std::size_t>(dcw) + static_cast<std::size_t>(rect.x / 2);
        auto* outCr = dst.cr.data() + static_cast<std::size_t>(rect.y + dy) * static_cast<std::size_t>(dcw) + static_cast<std::size_t>(rect.x / 2);
        for (int g = 0; g < width / 12; ++g)
        {
            std::uint32_t t[8];
            std::uint32_t b[8];
            std::memcpy(t, top + static_cast<std::size_t>(g) * 32u, sizeof(t));
            std::memcpy(b, bottom + static_cast<std::size_t>(g) * 32u, sizeof(b));
            // Per word: the vertical sums of its fields 0 and 2 (bits 0–10 and 20–30) and of field 1.
            std::uint32_t outer[8];
            std::uint32_t middle[8];
            for (int k = 0; k < 8; ++k)
            {
                outer[k] = (t[k] & kOuter) + (b[k] & kOuter);
                middle[k] = ((t[k] >> 10) & 0x3ffu) + ((b[k] >> 10) & 0x3ffu);
            }
            auto const lo = [&](int k) { return outer[k] & 0x7ffu; };
            auto const hi = [&](int k) { return outer[k] >> 20; };
            auto const mid = [&](int k) { return middle[k]; };
            // Group 0 words 0–3, group 1 words 4–7: Y0 = w0.1, Y1 = w1.0, Y2 = w1.2, Y3 = w2.1, Y4 = w3.0, Y5 = w3.2;
            // Cb0 = w0.0, Cb1 = w1.1, Cb2 = w2.2; Cr0 = w0.2, Cr1 = w2.0, Cr2 = w3.1.
            auto* y = outY + 6 * g;
            y[0] = static_cast<std::uint16_t>((mid(0) + lo(1) + 2) >> 2);
            y[1] = static_cast<std::uint16_t>((hi(1) + mid(2) + 2) >> 2);
            y[2] = static_cast<std::uint16_t>((lo(3) + hi(3) + 2) >> 2);
            y[3] = static_cast<std::uint16_t>((mid(4) + lo(5) + 2) >> 2);
            y[4] = static_cast<std::uint16_t>((hi(5) + mid(6) + 2) >> 2);
            y[5] = static_cast<std::uint16_t>((lo(7) + hi(7) + 2) >> 2);
            auto* cb = outCb + 3 * g;
            auto* cr = outCr + 3 * g;
            cb[0] = static_cast<std::uint16_t>((lo(0) + mid(1) + 2) >> 2);
            cb[1] = static_cast<std::uint16_t>((hi(2) + lo(4) + 2) >> 2);
            cb[2] = static_cast<std::uint16_t>((mid(5) + hi(6) + 2) >> 2);
            cr[0] = static_cast<std::uint16_t>((hi(0) + lo(2) + 2) >> 2);
            cr[1] = static_cast<std::uint16_t>((mid(3) + hi(4) + 2) >> 2);
            cr[2] = static_cast<std::uint16_t>((lo(6) + mid(7) + 2) >> 2);
        }
    }
}
} // namespace

void scaleV210Into(Frame10& dst, TileRect const& rect, std::uint8_t const* v210, int width, int height, int rowBegin, int rowEnd)
{
    if (rowEnd < 0)
    {
        rowEnd = rect.h;
    }
    if (v210 == nullptr || width < 2 || height < 1)
    {
        return;
    }
    if (rect.w * 2 == width && rect.h * 2 == height && width % 12 == 0 && rect.x % 2 == 0 && rect.x >= 0 && rect.y >= 0 && rect.x + rect.w <= dst.width &&
        rect.y + rect.h <= dst.height)
    {
        halveV210Into(dst, rect, v210, width, rowBegin, rowEnd);
        return;
    }
    auto const rowBytes = v210RowBytes(width);
    // Two unpacked lines (top and bottom of a destination line), each read again only when another row is wanted.
    Frame10 lines[2];
    int unpacked[2] = {-1, -1};
    for (auto& buffer : lines)
    {
        buffer.allocate(width, 1);
    }
    int pinned = 0; // the slot of the top line while the bottom one is wanted
    scaleLines(dst, rect, width, height, rowBegin, rowEnd, [&](int row, int which) {
        int slot = unpacked[0] == row ? 0 : unpacked[1] == row ? 1 : -1;
        if (slot < 0)
        {
            // The top line goes where the next bottom line is not; the bottom line never replaces the top one.
            slot = which == 0 ? (unpacked[0] == row + 1 ? 1 : 0) : 1 - pinned;
            unpackV210(v210 + static_cast<std::size_t>(row) * rowBytes, static_cast<int>(rowBytes), lines[slot]);
            unpacked[slot] = row;
        }
        if (which == 0)
        {
            pinned = slot;
        }
        return LineRef{lines[slot].y.data(), lines[slot].cb.data(), lines[slot].cr.data()};
    });
}

void fillRect10(Frame10& dst, TileRect const& rect, std::uint16_t y, std::uint16_t cb, std::uint16_t cr)
{
    int const x0 = std::clamp(rect.x & ~1, 0, dst.width);
    int const y0 = std::clamp(rect.y, 0, dst.height);
    int const x1 = std::clamp((rect.x + rect.w) & ~1, 0, dst.width);
    int const y1 = std::clamp(rect.y + rect.h, 0, dst.height);
    int const dcw = dst.width / 2;
    for (int row = y0; row < y1; ++row)
    {
        auto const luma = static_cast<std::size_t>(row) * static_cast<std::size_t>(dst.width);
        auto const chroma = static_cast<std::size_t>(row) * static_cast<std::size_t>(dcw);
        std::fill(dst.y.begin() + static_cast<std::ptrdiff_t>(luma + static_cast<std::size_t>(x0)), dst.y.begin() + static_cast<std::ptrdiff_t>(luma + static_cast<std::size_t>(x1)), y);
        std::fill(dst.cb.begin() + static_cast<std::ptrdiff_t>(chroma + static_cast<std::size_t>(x0 / 2)),
            dst.cb.begin() + static_cast<std::ptrdiff_t>(chroma + static_cast<std::size_t>(x1 / 2)), cb);
        std::fill(dst.cr.begin() + static_cast<std::ptrdiff_t>(chroma + static_cast<std::size_t>(x0 / 2)),
            dst.cr.begin() + static_cast<std::ptrdiff_t>(chroma + static_cast<std::size_t>(x1 / 2)), cr);
    }
}
} // namespace replay
