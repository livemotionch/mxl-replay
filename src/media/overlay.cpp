// Ported from mxl-multiviewer 1.4.6 src/media/overlay.cpp and the overlay blend of src/media/scale.cpp
// (prepareOverlay, blendOverlay), Apache License 2.0, Copyright (c) 2026 Adrian Hilber; see NOTICE. Changed: only the
// primitives the multiview needs, BT.709 instead of BT.601 coefficients (the replay's flows are BT709), and the blend
// runs while the picture is packed to v210; the bitmap path composes alpha "over" (an opaque pixel stays opaque).
#include "media/overlay.hpp"

#include "media/v210.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

#ifdef REPLAY_WITH_BLEND2D
#include <blend2d/blend2d.h>

#include "media/dejavu_sans.hpp"
#endif

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnarrowing"
#include "font8x8_basic.h"
#pragma GCC diagnostic pop

namespace replay
{
namespace
{
int clampByte(int v)
{
    return std::clamp(v, 0, 255);
}

void plot(Overlay& overlay, int x, int y, Rgba color)
{
    if (x < 0 || y < 0 || x >= overlay.width || y >= overlay.height || color.a == 0)
    {
        return;
    }
    if (overlay.clipX0 >= 0 && (x < overlay.clipX0 || x >= overlay.clipX1 || y < overlay.clipY0 || y >= overlay.clipY1))
    {
        return;
    }
    auto* px = overlay.rgba.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(overlay.width) + static_cast<std::size_t>(x)) * 4u;
    int const a = color.a;
    px[0] = static_cast<std::uint8_t>((color.r * a + px[0] * (255 - a) + 127) / 255);
    px[1] = static_cast<std::uint8_t>((color.g * a + px[1] * (255 - a) + 127) / 255);
    px[2] = static_cast<std::uint8_t>((color.b * a + px[2] * (255 - a) + 127) / 255);
    // "Over": an opaque colour leaves an opaque pixel.
    px[3] = static_cast<std::uint8_t>(clampByte(a + (px[3] * (255 - a) + 127) / 255));
}

#ifdef REPLAY_WITH_BLEND2D
BLContext* blendContext(Overlay const& overlay)
{
    return static_cast<BLContext*>(overlay.blContext);
}

BLRgba32 blendColor(Rgba color)
{
    return BLRgba32(color.r, color.g, color.b, color.a);
}

BLFontFace const& dejavuFace()
{
    static BLFontFace face = [] {
        BLFontData data;
        BLFontFace created;
        if (data.create_from_data(replay::font::dejavuSans, replay::font::dejavuSansSize) == BL_SUCCESS)
        {
            created.create_from_data(data, 0);
        }
        return created;
    }();
    return face;
}

// The face at a pixel size, made once per thread and size (a BLFont is not shared between threads).
BLFont const* dejavuFont(int pixelSize)
{
    thread_local std::map<int, BLFont> fonts;
    if (auto const it = fonts.find(pixelSize); it != fonts.end())
    {
        return &it->second;
    }
    auto const& face = dejavuFace();
    BLFont font;
    if (!face.is_valid() || font.create_from_face(face, static_cast<float>(pixelSize)) != BL_SUCCESS)
    {
        return nullptr;
    }
    return &fonts.emplace(pixelSize, std::move(font)).first->second;
}

// The rectangle x, y, w, h (inside the image) of the premultiplied image into the straight layer.
void copyPremultipliedBgra(BLImage const& image, Overlay& overlay, int x0, int y0, int w, int h)
{
    BLImageData data;
    if (image.get_data(&data) != BL_SUCCESS || data.pixel_data == nullptr || data.stride < 0)
    {
        return;
    }
    auto const* base = static_cast<unsigned char const*>(data.pixel_data);
    for (int y = y0; y < y0 + h; ++y)
    {
        auto const* src = base + static_cast<std::ptrdiff_t>(y) * data.stride + static_cast<std::ptrdiff_t>(x0) * 4;
        auto* dst = overlay.rgba.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(overlay.width) + static_cast<std::size_t>(x0)) * 4u;
        for (int x = 0; x < w; ++x)
        {
            unsigned const b = src[0];
            unsigned const g = src[1];
            unsigned const r = src[2];
            unsigned const a = src[3];
            if (a == 0)
            {
                dst[0] = dst[1] = dst[2] = dst[3] = 0;
            }
            else if (a == 255)
            {
                dst[0] = static_cast<std::uint8_t>(r);
                dst[1] = static_cast<std::uint8_t>(g);
                dst[2] = static_cast<std::uint8_t>(b);
                dst[3] = 255;
            }
            else
            {
                dst[0] = static_cast<std::uint8_t>((r * 255u + a / 2u) / a);
                dst[1] = static_cast<std::uint8_t>((g * 255u + a / 2u) / a);
                dst[2] = static_cast<std::uint8_t>((b * 255u + a / 2u) / a);
                dst[3] = static_cast<std::uint8_t>(a);
            }
            src += 4;
            dst += 4;
        }
    }
}
#endif

// BT.709, limited range, 10 bit.
std::uint16_t luma10(int r, int g, int b)
{
    double const y8 = 16.0 + (46.559 * r + 156.629 * g + 15.812 * b) / 255.0;
    return static_cast<std::uint16_t>(std::lround(std::clamp(y8 * 4.0, 0.0, 1023.0)));
}

void chroma10(int r, int g, int b, std::uint16_t& cb, std::uint16_t& cr)
{
    double const cb8 = 128.0 + (-25.664 * r - 86.336 * g + 112.0 * b) / 255.0;
    double const cr8 = 128.0 + (112.0 * r - 101.730 * g - 10.270 * b) / 255.0;
    cb = static_cast<std::uint16_t>(std::lround(std::clamp(cb8 * 4.0, 0.0, 1023.0)));
    cr = static_cast<std::uint16_t>(std::lround(std::clamp(cr8 * 4.0, 0.0, 1023.0)));
}
} // namespace

Rgba parseHexColor(std::string const& text, Rgba fallback)
{
    if (text.size() < 4 || text[0] != '#')
    {
        return fallback;
    }
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9')
        {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f')
        {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F')
        {
            return c - 'A' + 10;
        }
        return -1;
    };
    auto byte = [&](char hi, char lo) -> int {
        int const h = nib(hi);
        int const l = nib(lo);
        if (h < 0 || l < 0)
        {
            return -1;
        }
        return (h << 4) | l;
    };
    if (text.size() == 7 || text.size() == 9)
    {
        int const r = byte(text[1], text[2]);
        int const g = byte(text[3], text[4]);
        int const b = byte(text[5], text[6]);
        int a = 255;
        if (text.size() == 9)
        {
            a = byte(text[7], text[8]);
        }
        if (r < 0 || g < 0 || b < 0 || a < 0)
        {
            return fallback;
        }
        return {static_cast<std::uint8_t>(r), static_cast<std::uint8_t>(g), static_cast<std::uint8_t>(b), static_cast<std::uint8_t>(a)};
    }
    return fallback;
}

void Overlay::resize(int w, int h)
{
    width = w;
    height = h;
    rgba.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u, 0);
}

void Overlay::clear()
{
    std::fill(rgba.begin(), rgba.end(), 0);
}

void Overlay::fillRect(int x, int y, int w, int h, Rgba color)
{
#ifdef REPLAY_WITH_BLEND2D
    if (auto* ctx = blendContext(*this))
    {
        if (w > 0 && h > 0 && color.a != 0)
        {
            ctx->fill_rect(static_cast<double>(x), static_cast<double>(y), static_cast<double>(w), static_cast<double>(h), blendColor(color));
        }
        return;
    }
#endif
    for (int row = std::max(0, y); row < std::min(height, y + h); ++row)
    {
        for (int col = std::max(0, x); col < std::min(width, x + w); ++col)
        {
            plot(*this, col, row, color);
        }
    }
}

void Overlay::strokeRect(int x, int y, int w, int h, int thickness, Rgba color)
{
#ifdef REPLAY_WITH_BLEND2D
    if (auto* ctx = blendContext(*this))
    {
        if (w > 0 && h > 0 && thickness > 0 && color.a != 0)
        {
            double const inset = thickness * 0.5;
            ctx->set_stroke_width(thickness);
            ctx->stroke_rect(static_cast<double>(x) + inset, static_cast<double>(y) + inset, std::max(0.0, static_cast<double>(w - thickness)),
                std::max(0.0, static_cast<double>(h - thickness)), blendColor(color));
        }
        return;
    }
#endif
    fillRect(x, y, w, thickness, color);
    fillRect(x, y + h - thickness, w, thickness, color);
    fillRect(x, y + thickness, thickness, h - 2 * thickness, color);
    fillRect(x + w - thickness, y + thickness, thickness, h - 2 * thickness, color);
}

void Overlay::text(int x, int y, std::string const& value, int pixelSize, Rgba color)
{
#ifdef REPLAY_WITH_BLEND2D
    if (auto* ctx = blendContext(*this))
    {
        if (!value.empty() && pixelSize > 0 && color.a != 0)
        {
            if (auto const* font = dejavuFont(pixelSize))
            {
                ctx->fill_utf8_text(BLPoint(static_cast<double>(x), static_cast<double>(y) + font->metrics().ascent), *font, value.c_str(), value.size(),
                    blendColor(color));
            }
        }
        return;
    }
#endif
    int const scale = std::max(1, pixelSize / 8);
    int pen = x;
    for (unsigned char ch : value)
    {
        if (ch > 127)
        {
            ch = '?';
        }
        for (int row = 0; row < 8; ++row)
        {
            unsigned char const bits = static_cast<unsigned char>(font8x8_basic[ch][row]);
            for (int col = 0; col < 8; ++col)
            {
                if ((bits & (1u << col)) == 0)
                {
                    continue;
                }
                for (int sy = 0; sy < scale; ++sy)
                {
                    for (int sx = 0; sx < scale; ++sx)
                    {
                        plot(*this, pen + col * scale + sx, y + row * scale + sy, color);
                    }
                }
            }
        }
        pen += 8 * scale;
    }
}

int Overlay::textWidth(std::string const& value, int pixelSize) const
{
    if (value.empty() || pixelSize <= 0)
    {
        return 0;
    }
#ifdef REPLAY_WITH_BLEND2D
    // Measured with the font text() draws with, inside drawOverlay or not.
    if (auto const* font = dejavuFont(pixelSize))
    {
        BLGlyphBuffer glyphs;
        glyphs.set_utf8_text(value.c_str(), value.size());
        BLTextMetrics metrics;
        if (font->get_text_metrics(glyphs, metrics) == BL_SUCCESS)
        {
            return static_cast<int>(std::lround(metrics.advance.x));
        }
    }
    return 0;
#else
    return static_cast<int>(value.size()) * 8 * std::max(1, pixelSize / 8);
#endif
}

void drawOverlay(Overlay& overlay, std::function<void(Overlay&)> const& draw)
{
    drawOverlayRegion(overlay, 0, 0, overlay.width, overlay.height, draw);
}

void drawOverlayRegion(Overlay& overlay, int x, int y, int w, int h, std::function<void(Overlay&)> const& draw)
{
    int const x0 = std::clamp(x, 0, overlay.width);
    int const y0 = std::clamp(y, 0, overlay.height);
    int const x1 = std::clamp(x + w, 0, overlay.width);
    int const y1 = std::clamp(y + h, 0, overlay.height);
    if (x1 <= x0 || y1 <= y0)
    {
        return;
    }
#ifdef REPLAY_WITH_BLEND2D
    auto* image = static_cast<BLImage*>(overlay.blImage.get());
    if (image == nullptr || image->width() != overlay.width || image->height() != overlay.height)
    {
        // Made once per size, transparent: a new image is not initialised.
        auto made = std::make_shared<BLImage>();
        BLContext clear;
        if (made->create(overlay.width, overlay.height, BL_FORMAT_PRGB32) != BL_SUCCESS || clear.begin(*made) != BL_SUCCESS)
        {
            overlay.blImage.reset();
            image = nullptr;
        }
        else
        {
            clear.clear_all();
            clear.end();
            overlay.blImage = made;
            image = made.get();
        }
    }
    BLContext ctx;
    if (image != nullptr && ctx.begin(*image) == BL_SUCCESS)
    {
        BLRectI const rect(x0, y0, x1 - x0, y1 - y0);
        ctx.clip_to_rect(rect);
        ctx.clear_rect(rect);
        // ctx outlives every draw in this function and is cleared before return.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdangling-pointer"
        overlay.blContext = &ctx;
#pragma GCC diagnostic pop
        draw(overlay);
        ctx.end();
        overlay.blContext = nullptr;
        // Every pixel of the rectangle is copied: it needs no clearing first.
        copyPremultipliedBgra(*image, overlay, x0, y0, x1 - x0, y1 - y0);
        return;
    }
#endif
    for (int row = y0; row < y1; ++row)
    {
        auto* line = overlay.rgba.data() + (static_cast<std::size_t>(row) * static_cast<std::size_t>(overlay.width) + static_cast<std::size_t>(x0)) * 4u;
        std::memset(line, 0, static_cast<std::size_t>(x1 - x0) * 4u);
    }
    overlay.clipX0 = x0;
    overlay.clipY0 = y0;
    overlay.clipX1 = x1;
    overlay.clipY1 = y1;
    draw(overlay);
    overlay.clipX0 = overlay.clipY0 = overlay.clipX1 = overlay.clipY1 = -1;
}

bool overlayUsesBlend2d()
{
#ifdef REPLAY_WITH_BLEND2D
    return true;
#else
    return false;
#endif
}

std::string fitText(Overlay const& overlay, std::string text, int size, int maxWidth)
{
    if (overlay.textWidth(text, size) <= maxWidth)
    {
        return text;
    }
    std::string const more = overlayUsesBlend2d() ? "\xE2\x80\xA6" : ".."; // U+2026 in UTF-8
    auto const dropLast = [](std::string& value) {
        while (!value.empty() && (static_cast<unsigned char>(value.back()) & 0xC0u) == 0x80u)
        {
            value.pop_back();
        }
        if (!value.empty())
        {
            value.pop_back();
        }
    };
    // Start near the right length, then remove one code point at a time.
    int const width = std::max(1, overlay.textWidth(text, size));
    auto const estimate = static_cast<std::size_t>(static_cast<double>(text.size()) * std::max(0, maxWidth) / width);
    while (text.size() > estimate + 1)
    {
        dropLast(text);
    }
    while (!text.empty() && overlay.textWidth(text + more, size) > maxWidth)
    {
        dropLast(text);
    }
    return text.empty() ? std::string{} : text + more;
}

PreparedOverlay prepareOverlay(Overlay const& overlay)
{
    PreparedOverlay out;
    prepareOverlay(overlay, out);
    return out;
}

namespace
{
// The pairs [x0, x1) of line `y` (x0 even) converted: alpha everywhere, the colour where alpha is not 0.
void prepareRow(Overlay const& overlay, PreparedOverlay& out, int y, int x0, int x1)
{
    int const width = overlay.width;
    int const cw = width / 2;
    auto const* row = overlay.rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4u;
    // An overlay has few colours: the last conversion is kept.
    std::uint32_t lastLuma = 0xffffffffu;
    std::uint16_t lumaValue = 0;
    std::uint32_t lastChroma = 0xffffffffu;
    std::uint16_t cbValue = 0;
    std::uint16_t crValue = 0;
    auto const rgbKey = [](std::uint8_t const* px) { return static_cast<std::uint32_t>(px[0]) | (static_cast<std::uint32_t>(px[1]) << 8) | (static_cast<std::uint32_t>(px[2]) << 16); };
    for (int x = x0 & ~1; x < x1; x += 2)
    {
        auto const* px = row + static_cast<std::size_t>(x) * 4u;
        auto const* nx = x + 1 < width ? px + 4 : px;
        int const a0 = px[3];
        int const a1 = x + 1 < width ? nx[3] : 0;
        auto const i = static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x);
        auto const c = static_cast<std::size_t>(y) * static_cast<std::size_t>(cw) + static_cast<std::size_t>(x / 2);
        out.a[i] = static_cast<std::uint8_t>(a0);
        if (x + 1 < width)
        {
            out.a[i + 1] = static_cast<std::uint8_t>(a1);
        }
        if (a0 == 0 && a1 == 0)
        {
            if (x / 2 < cw)
            {
                out.ca[c] = 0;
            }
            continue;
        }
        for (int k = 0; k < 2 && x + k < width; ++k)
        {
            auto const* p = k == 0 ? px : nx;
            if (p[3] == 0)
            {
                continue;
            }
            if (auto const key = rgbKey(p); key != lastLuma)
            {
                lastLuma = key;
                lumaValue = luma10(p[0], p[1], p[2]);
            }
            out.y[i + static_cast<std::size_t>(k)] = lumaValue;
        }
        if (x / 2 < cw)
        {
            // The pair's chroma: the mean of its two pixels, weighted by alpha (a transparent neighbour's colour does
            // not bleed in).
            int const total = a0 + a1;
            out.ca[c] = static_cast<std::uint8_t>(total / 2);
            std::uint8_t mixed[3];
            for (int ch = 0; ch < 3; ++ch)
            {
                mixed[ch] = static_cast<std::uint8_t>((px[ch] * a0 + nx[ch] * a1) / total);
            }
            if (auto const key = rgbKey(mixed); key != lastChroma)
            {
                lastChroma = key;
                chroma10(mixed[0], mixed[1], mixed[2], cbValue, crValue);
            }
            out.cb[c] = cbValue;
            out.cr[c] = crValue;
        }
    }
}

// The runs of line `y` with something to blend, from the converted alpha. A pair at a time: both share the chroma
// sample, so a run starts and ends on a pair.
void rowSpans(PreparedOverlay& out, int y)
{
    int const width = out.width;
    auto const* alpha = out.a.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
    auto& spans = out.spans[static_cast<std::size_t>(y)];
    spans.clear();
    int spanStart = -1;
    for (int x = 0; x < width; x += 2)
    {
        bool const empty = alpha[x] == 0 && (x + 1 >= width || alpha[x + 1] == 0);
        if (empty)
        {
            if (spanStart >= 0)
            {
                spans.emplace_back(spanStart, x);
                spanStart = -1;
            }
        }
        else if (spanStart < 0)
        {
            spanStart = x;
        }
    }
    if (spanStart >= 0)
    {
        spans.emplace_back(spanStart, width);
    }
}
} // namespace

void prepareOverlay(Overlay const& overlay, PreparedOverlay& out)
{
    int const width = overlay.width;
    int const height = overlay.height;
    if (width <= 0 || height <= 0 || overlay.rgba.size() < static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u)
    {
        out = PreparedOverlay{};
        return;
    }
    out.width = width;
    out.height = height;
    int const cw = width / 2;
    // Only the samples inside the spans are read, and every one of those is written below: the colour buffers are not
    // cleared.
    out.y.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    out.a.resize(out.y.size());
    out.cb.resize(static_cast<std::size_t>(cw) * static_cast<std::size_t>(height));
    out.cr.resize(out.cb.size());
    out.ca.resize(out.cb.size());
    out.spans.resize(static_cast<std::size_t>(height));
    for (int y = 0; y < height; ++y)
    {
        prepareRow(overlay, out, y, 0, width);
        rowSpans(out, y);
    }
}

void prepareOverlayRect(Overlay const& overlay, PreparedOverlay& out, int x, int y, int w, int h)
{
    if (out.width != overlay.width || out.height != overlay.height || out.a.size() != static_cast<std::size_t>(overlay.width) * static_cast<std::size_t>(overlay.height))
    {
        prepareOverlay(overlay, out);
        return;
    }
    int const x0 = std::clamp(x, 0, overlay.width) & ~1;
    int const x1 = std::clamp(x + w, 0, overlay.width);
    int const y0 = std::clamp(y, 0, overlay.height);
    int const y1 = std::clamp(y + h, 0, overlay.height);
    for (int row = y0; row < y1; ++row)
    {
        prepareRow(overlay, out, row, x0, x1);
        rowSpans(out, row);
    }
}

namespace
{
// One line of 10-bit samples into v210, the line's padding zero.
void packLine(std::uint16_t const* y, std::uint16_t const* cb, std::uint16_t const* cr, int width, std::uint8_t* line, int rowBytes)
{
    int const groups = width / 6;
    // The padding after the groups written is zero.
    auto const written = static_cast<std::size_t>(groups + (width % 6 != 0 ? 1 : 0)) * 16u;
    if (static_cast<std::size_t>(rowBytes) > written)
    {
        std::memset(line + written, 0, static_cast<std::size_t>(rowBytes) - written);
    }
    auto* words = line;
    for (int g = 0; g < groups; ++g, y += 6, cb += 3, cr += 3, words += 16)
    {
        std::uint32_t const w[4] = {
            static_cast<std::uint32_t>(cb[0]) | (static_cast<std::uint32_t>(y[0]) << 10) | (static_cast<std::uint32_t>(cr[0]) << 20),
            static_cast<std::uint32_t>(y[1]) | (static_cast<std::uint32_t>(cb[1]) << 10) | (static_cast<std::uint32_t>(y[2]) << 20),
            static_cast<std::uint32_t>(cr[1]) | (static_cast<std::uint32_t>(y[3]) << 10) | (static_cast<std::uint32_t>(cb[2]) << 20),
            static_cast<std::uint32_t>(y[4]) | (static_cast<std::uint32_t>(cr[2]) << 10) | (static_cast<std::uint32_t>(y[5]) << 20)};
        std::memcpy(words, w, sizeof(w));
    }
    int const rest = width - groups * 6;
    if (rest > 0)
    {
        // The last, partial group: missing samples are 0, as packV210.
        std::uint16_t yv[6] = {};
        std::uint16_t cbv[3] = {};
        std::uint16_t crv[3] = {};
        for (int i = 0; i < rest; ++i)
        {
            yv[i] = y[i];
        }
        for (int i = 0; i < rest / 2; ++i)
        {
            cbv[i] = cb[i];
            crv[i] = cr[i];
        }
        std::uint32_t const w[4] = {
            static_cast<std::uint32_t>(cbv[0]) | (static_cast<std::uint32_t>(yv[0]) << 10) | (static_cast<std::uint32_t>(crv[0]) << 20),
            static_cast<std::uint32_t>(yv[1]) | (static_cast<std::uint32_t>(cbv[1]) << 10) | (static_cast<std::uint32_t>(yv[2]) << 20),
            static_cast<std::uint32_t>(crv[1]) | (static_cast<std::uint32_t>(yv[3]) << 10) | (static_cast<std::uint32_t>(cbv[2]) << 20),
            static_cast<std::uint32_t>(yv[4]) | (static_cast<std::uint32_t>(crv[2]) << 10) | (static_cast<std::uint32_t>(yv[5]) << 20)};
        std::memcpy(words, w, sizeof(w));
    }
}
} // namespace

void packV210WithOverlay(Frame10 const& base, PreparedOverlay const* overlay, std::uint8_t* v210, int rowBytes)
{
    packV210RectWithOverlay(base, overlay, v210, 0, 0, base.width, base.height, rowBytes);
}

void packV210RectWithOverlay(Frame10 const& base, PreparedOverlay const* overlay, std::uint8_t* v210, int x, int y, int w, int h, int rowBytes)
{
    if (rowBytes <= 0)
    {
        rowBytes = static_cast<int>(v210RowBytes(base.width));
    }
    if (overlay != nullptr && (overlay->width != base.width || overlay->height != base.height))
    {
        overlay = nullptr;
    }
    // Whole v210 groups: from the group of the first pixel to the end of the group of the last.
    int const gx0 = std::clamp(x, 0, base.width) / 6 * 6;
    int const gx1 = std::min(base.width, (std::clamp(x + w, 0, base.width) + 5) / 6 * 6);
    int const y0 = std::clamp(y, 0, base.height);
    int const y1 = std::clamp(y + h, 0, base.height);
    if (gx1 <= gx0 || y1 <= y0)
    {
        return;
    }
    int const count = gx1 - gx0;
    int const cw = base.width / 2;
    // The bytes of the groups written; to the end of the line (its padding) when they reach the last pixel.
    auto const offset = static_cast<std::size_t>(gx0 / 6) * 16u;
    int const bytes = gx1 == base.width ? rowBytes - static_cast<int>(offset) : count / 6 * 16;
    // One line at a time: the overlay's runs are blended into a copy of the line, then packed.
    thread_local std::vector<std::uint16_t> lineY;
    thread_local std::vector<std::uint16_t> lineCb;
    thread_local std::vector<std::uint16_t> lineCr;
    lineY.resize(static_cast<std::size_t>(count));
    lineCb.resize(static_cast<std::size_t>(count / 2) + 3);
    lineCr.resize(lineCb.size());
    for (int row = y0; row < y1; ++row)
    {
        auto const rowOffset = static_cast<std::size_t>(row) * static_cast<std::size_t>(base.width);
        auto const chromaOffset = static_cast<std::size_t>(row) * static_cast<std::size_t>(cw);
        auto const* srcY = base.y.data() + rowOffset + static_cast<std::size_t>(gx0);
        auto const* srcCb = base.cb.data() + chromaOffset + static_cast<std::size_t>(gx0 / 2);
        auto const* srcCr = base.cr.data() + chromaOffset + static_cast<std::size_t>(gx0 / 2);
        auto* line = v210 + static_cast<std::size_t>(row) * static_cast<std::size_t>(rowBytes) + offset;
        auto const* spans = overlay != nullptr ? &overlay->spans[static_cast<std::size_t>(row)] : nullptr;
        bool blended = false;
        if (spans != nullptr)
        {
            for (auto const& [s0, s1] : *spans)
            {
                int const from = std::max(s0, gx0);
                int const to = std::min(s1, gx1);
                if (from >= to)
                {
                    continue;
                }
                if (!blended)
                {
                    blended = true;
                    std::memcpy(lineY.data(), srcY, static_cast<std::size_t>(count) * 2u);
                    std::memcpy(lineCb.data(), srcCb, static_cast<std::size_t>(count / 2) * 2u);
                    std::memcpy(lineCr.data(), srcCr, static_cast<std::size_t>(count / 2) * 2u);
                }
                for (int px = from; px < to; ++px)
                {
                    auto const i = rowOffset + static_cast<std::size_t>(px);
                    int const a = overlay->a[i];
                    if (a != 0)
                    {
                        auto& dstY = lineY[static_cast<std::size_t>(px - gx0)];
                        dstY = static_cast<std::uint16_t>((overlay->y[i] * a + dstY * (255 - a) + 127) / 255);
                    }
                    if ((px & 1) == 0 && px / 2 < cw)
                    {
                        auto const c = chromaOffset + static_cast<std::size_t>(px / 2);
                        int const a2 = overlay->ca[c];
                        if (a2 != 0)
                        {
                            auto const k = static_cast<std::size_t>((px - gx0) / 2);
                            lineCb[k] = static_cast<std::uint16_t>((overlay->cb[c] * a2 + lineCb[k] * (255 - a2) + 127) / 255);
                            lineCr[k] = static_cast<std::uint16_t>((overlay->cr[c] * a2 + lineCr[k] * (255 - a2) + 127) / 255);
                        }
                    }
                }
            }
        }
        if (blended)
        {
            packLine(lineY.data(), lineCb.data(), lineCr.data(), count, line, bytes);
        }
        else
        {
            packLine(srcY, srcCb, srcCr, count, line, bytes);
        }
    }
}
} // namespace replay
