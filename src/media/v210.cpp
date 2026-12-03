#include "media/v210.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace replay
{
void Frame10::allocate(int w, int h)
{
    width = w;
    height = h;
    y.assign(static_cast<std::size_t>(w * h), 0);
    cb.assign(static_cast<std::size_t>((w / 2) * h), 512);
    cr.assign(static_cast<std::size_t>((w / 2) * h), 512);
}

void Frame10::fill(std::uint16_t yValue, std::uint16_t cbValue, std::uint16_t crValue)
{
    std::fill(y.begin(), y.end(), yValue);
    std::fill(cb.begin(), cb.end(), cbValue);
    std::fill(cr.begin(), cr.end(), crValue);
}

std::size_t v210RowBytes(int width)
{
    int const groups = (width + 5) / 6;
    return static_cast<std::size_t>(groups) * 16u;
}

std::size_t v210Size(int width, int height)
{
    return v210RowBytes(width) * static_cast<std::size_t>(height);
}

void weaveField(std::uint8_t const* field, std::size_t rowBytes, int frameHeight, int parity, std::uint8_t* frame)
{
    for (int i = 0; i < frameHeight / 2; ++i)
    {
        std::memcpy(frame + static_cast<std::size_t>(2 * i + parity) * rowBytes, field + static_cast<std::size_t>(i) * rowBytes, rowBytes);
    }
}

void extractField(std::uint8_t const* frame, std::size_t rowBytes, int frameHeight, int parity, std::uint8_t* field)
{
    for (int i = 0; i < frameHeight / 2; ++i)
    {
        std::memcpy(field + static_cast<std::size_t>(i) * rowBytes, frame + static_cast<std::size_t>(2 * i + parity) * rowBytes, rowBytes);
    }
}

namespace
{
std::uint16_t sample10(std::uint32_t word, int shift)
{
    return static_cast<std::uint16_t>((word >> shift) & 0x3ffu);
}
} // namespace

void unpackV210(std::uint8_t const* src, int srcRowBytes, Frame10& dst)
{
    if (srcRowBytes <= 0)
    {
        srcRowBytes = static_cast<int>(v210RowBytes(dst.width));
    }
    int const cw = dst.width / 2;
    for (int row = 0; row < dst.height; ++row)
    {
        auto const* line = src + static_cast<std::size_t>(row) * static_cast<std::size_t>(srcRowBytes);
        int x = 0;
        int const groups = (dst.width + 5) / 6;
        for (int group = 0; group < groups; ++group)
        {
            std::uint32_t words[4] = {};
            std::memcpy(words, line + static_cast<std::size_t>(group) * 16u, sizeof(words));
            std::uint16_t yv[6] = {sample10(words[0], 10), sample10(words[1], 0), sample10(words[1], 20), sample10(words[2], 10), sample10(words[3], 0),
                sample10(words[3], 20)};
            std::uint16_t cbv[3] = {sample10(words[0], 0), sample10(words[1], 10), sample10(words[2], 20)};
            std::uint16_t crv[3] = {sample10(words[0], 20), sample10(words[2], 0), sample10(words[3], 10)};
            for (int i = 0; i < 6 && x < dst.width; ++i, ++x)
            {
                dst.y[static_cast<std::size_t>(row * dst.width + x)] = yv[i];
                if ((x & 1) == 0 && (x / 2) < cw)
                {
                    dst.cb[static_cast<std::size_t>(row * cw + x / 2)] = cbv[i / 2];
                    dst.cr[static_cast<std::size_t>(row * cw + x / 2)] = crv[i / 2];
                }
            }
        }
    }
}

void packV210(Frame10 const& src, std::uint8_t* dst, int dstRowBytes)
{
    if (dstRowBytes <= 0)
    {
        dstRowBytes = static_cast<int>(v210RowBytes(src.width));
    }
    int const cw = src.width / 2;
    for (int row = 0; row < src.height; ++row)
    {
        auto* line = dst + static_cast<std::size_t>(row) * static_cast<std::size_t>(dstRowBytes);
        std::memset(line, 0, static_cast<std::size_t>(dstRowBytes));
        int const groups = (src.width + 5) / 6;
        for (int group = 0; group < groups; ++group)
        {
            std::uint16_t yv[6] = {};
            std::uint16_t cbv[3] = {};
            std::uint16_t crv[3] = {};
            for (int i = 0; i < 6; ++i)
            {
                int const x = group * 6 + i;
                if (x < src.width)
                {
                    yv[i] = src.y[static_cast<std::size_t>(row * src.width + x)];
                    if ((i % 2) == 0)
                    {
                        int const cx = x / 2;
                        if (cx < cw)
                        {
                            cbv[i / 2] = src.cb[static_cast<std::size_t>(row * cw + cx)];
                            crv[i / 2] = src.cr[static_cast<std::size_t>(row * cw + cx)];
                        }
                    }
                }
            }
            std::uint32_t words[4];
            words[0] = (cbv[0] & 0x3ffu) | (static_cast<std::uint32_t>(yv[0] & 0x3ffu) << 10) | (static_cast<std::uint32_t>(crv[0] & 0x3ffu) << 20);
            words[1] = (yv[1] & 0x3ffu) | (static_cast<std::uint32_t>(cbv[1] & 0x3ffu) << 10) | (static_cast<std::uint32_t>(yv[2] & 0x3ffu) << 20);
            words[2] = (crv[1] & 0x3ffu) | (static_cast<std::uint32_t>(yv[3] & 0x3ffu) << 10) | (static_cast<std::uint32_t>(cbv[2] & 0x3ffu) << 20);
            words[3] = (yv[4] & 0x3ffu) | (static_cast<std::uint32_t>(crv[2] & 0x3ffu) << 10) | (static_cast<std::uint32_t>(yv[5] & 0x3ffu) << 20);
            std::memcpy(line + static_cast<std::size_t>(group) * 16u, words, sizeof(words));
        }
    }
}

// Compiled for AVX2 and SSE4.1 too, picked at run time: the baseline x86-64 build has no 32-bit
// multiply in vector registers (pmulld is SSE4.1), so it ran one word at a time.
#if defined(__x86_64__) && defined(__GNUC__)
__attribute__((target_clones("avx2", "sse4.1", "default")))
#endif
void blendV210(std::uint8_t const* a, std::uint8_t const* b, std::uint8_t* out, std::size_t bytes, std::uint32_t weight1024)
{
    std::uint32_t const wb = std::min<std::uint32_t>(weight1024, 1024u);
    std::uint32_t const wa = 1024u - wb;
    std::size_t const words = bytes / 4u;
    // Word by word through memcpy (no alignment assumed); the loop has no branch, so the compiler keeps it
    // in vector registers (8 words, 24 samples, per AVX2 step).
    for (std::size_t i = 0; i < words; ++i)
    {
        std::uint32_t x;
        std::uint32_t y;
        std::memcpy(&x, a + i * 4u, 4);
        std::memcpy(&y, b + i * 4u, 4);
        std::uint32_t const s0 = ((x & 0x3ffu) * wa + (y & 0x3ffu) * wb) >> 10;
        std::uint32_t const s1 = (((x >> 10) & 0x3ffu) * wa + ((y >> 10) & 0x3ffu) * wb) >> 10;
        std::uint32_t const s2 = (((x >> 20) & 0x3ffu) * wa + ((y >> 20) & 0x3ffu) * wb) >> 10;
        std::uint32_t const r = s0 | (s1 << 10) | (s2 << 20);
        std::memcpy(out + i * 4u, &r, 4);
    }
}

// a = a·(1−phase) + b·phase in place, in 1/1024 steps (the compiler vectorises the integer loop;
// the double version allocated a frame and ran one pixel at a time).
void blendInto(Frame10& a, Frame10 const& b, double phase)
{
    auto const w = static_cast<std::uint32_t>(std::clamp(std::lround(phase * 1024.0), 0L, 1024L));
    auto const blend = [w](std::vector<std::uint16_t>& left, std::vector<std::uint16_t> const& right) {
        std::size_t const n = std::min(left.size(), right.size());
        std::uint16_t* l = left.data();
        std::uint16_t const* r = right.data();
        for (std::size_t i = 0; i < n; ++i)
        {
            l[i] = static_cast<std::uint16_t>((l[i] * (1024u - w) + r[i] * w) >> 10);
        }
    };
    blend(a.y, b.y);
    blend(a.cb, b.cb);
    blend(a.cr, b.cr);
}
} // namespace replay
