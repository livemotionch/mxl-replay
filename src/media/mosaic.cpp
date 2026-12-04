#include "media/mosaic.hpp"

#include "flow/cuda_flow.hpp"
#include "media/v210.hpp"

#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <immintrin.h>
#include <cstring>

namespace replay
{
MosaicLayout mosaicLayout(std::vector<std::string> const& channels, std::vector<std::string> const& cameras, int tileScale)
{
    int const channelRows = static_cast<int>((channels.size() + 2) / 3);
    int const cameraRows = static_cast<int>((cameras.size() + 3) / 4);
    int const nominal = channelRows * 360 + cameraRows * 270;
    double const fit = nominal > 1080 ? 1080.0 / nominal : 1.0;
    double const scale = fit * std::clamp(tileScale, 1, 2);
    auto const even = [scale](int size) { return std::max(2, static_cast<int>(size * scale) & ~1); };
    int const channelW = even(640);
    int const channelH = even(360);
    int const cameraW = even(480);
    int const cameraH = even(270);
    MosaicLayout layout;
    auto const add = [&](char const* kind, char const* prefix, std::size_t i, std::string const& label, int x, int y, int w, int h) {
        MosaicTile tile;
        tile.kind = kind;
        tile.index = static_cast<int>(i) + 1;
        tile.id = prefix + std::to_string(tile.index);
        tile.label = label;
        tile.x = x;
        tile.y = y;
        tile.w = w;
        tile.h = h;
        layout.width = std::max(layout.width, x + w);
        layout.tiles.push_back(std::move(tile));
    };
    for (std::size_t i = 0; i < channels.size(); ++i)
    {
        add("channel", "ch", i, channels[i], static_cast<int>(i % 3) * channelW, static_cast<int>(i / 3) * channelH, channelW, channelH);
    }
    int const top = channelRows * channelH;
    for (std::size_t i = 0; i < cameras.size(); ++i)
    {
        add("camera", "cam", i, cameras[i], static_cast<int>(i % 4) * cameraW, top + static_cast<int>(i / 4) * cameraH, cameraW, cameraH);
    }
    layout.height = top + cameraRows * cameraH;
    return layout;
}

namespace
{
// Where output column ox reads its samples (point-sampled, as before): a byte offset into the source row and a shift,
// worked out once per (source width, tile width) instead of a 64-bit division and a modulo per pixel.
struct V210Columns
{
    int width = 0;
    int w = 0;
    std::vector<std::uint32_t> yAt;
    std::vector<std::uint8_t> yShift;
    std::vector<std::uint32_t> cbAt;
    std::vector<std::uint8_t> cbShift;
    std::vector<std::uint32_t> crAt;
    std::vector<std::uint8_t> crShift;
};

V210Columns const& v210Columns(int width, int w)
{
    // Where pixel 0..5 of a v210 group keeps its Y, and pair 0..2 its Cb and Cr: {word, shift}.
    static constexpr int kY[6][2] = {{0, 10}, {1, 0}, {1, 20}, {2, 10}, {3, 0}, {3, 20}};
    static constexpr int kCb[3][2] = {{0, 0}, {1, 10}, {2, 20}};
    static constexpr int kCr[3][2] = {{0, 20}, {2, 0}, {3, 10}};
    thread_local V210Columns columns;
    if (columns.width == width && columns.w == w)
    {
        return columns;
    }
    columns.width = width;
    columns.w = w;
    auto const n = static_cast<std::size_t>(w);
    columns.yAt.resize(n);
    columns.yShift.resize(n);
    columns.cbAt.resize((n + 1) / 2);
    columns.cbShift.resize((n + 1) / 2);
    columns.crAt.resize((n + 1) / 2);
    columns.crShift.resize((n + 1) / 2);
    for (int ox = 0; ox < w; ++ox)
    {
        int const x = static_cast<int>(static_cast<long long>(ox) * width / w);
        auto const group = static_cast<std::uint32_t>(x / 6) * 16u;
        auto const i = static_cast<std::size_t>(ox);
        columns.yAt[i] = group + static_cast<std::uint32_t>(kY[x % 6][0]) * 4u;
        columns.yShift[i] = static_cast<std::uint8_t>(kY[x % 6][1]);
        if ((ox & 1) == 0)
        {
            auto const pair = (x % 6) / 2;
            columns.cbAt[i / 2] = group + static_cast<std::uint32_t>(kCb[pair][0]) * 4u;
            columns.cbShift[i / 2] = static_cast<std::uint8_t>(kCb[pair][1]);
            columns.crAt[i / 2] = group + static_cast<std::uint32_t>(kCr[pair][0]) * 4u;
            columns.crShift[i / 2] = static_cast<std::uint8_t>(kCr[pair][1]);
        }
    }
    return columns;
}

inline std::uint8_t v210Sample(std::uint8_t const* line, std::uint32_t at, std::uint8_t shift)
{
    std::uint32_t word = 0;
    std::memcpy(&word, line + at, sizeof(word));
    return static_cast<std::uint8_t>(((word >> shift) & 0x3ffu) >> 2);
}
} // namespace

void v210ToNv12(std::uint8_t const* v210, int width, int height, int w, int h, std::uint8_t* nv12)
{
    auto const& columns = v210Columns(width, w);
    auto const rowBytes = v210RowBytes(width);
    auto const tileW = static_cast<std::size_t>(w);
    std::uint8_t* chroma = nv12 + tileW * static_cast<std::size_t>(h);
    for (int oy = 0; oy < h; ++oy)
    {
        auto const* line = v210 + static_cast<std::size_t>(oy) * static_cast<std::size_t>(height) / static_cast<std::size_t>(h) * rowBytes;
        auto* luma = nv12 + static_cast<std::size_t>(oy) * tileW;
        for (std::size_t ox = 0; ox < tileW; ++ox)
        {
            luma[ox] = v210Sample(line, columns.yAt[ox], columns.yShift[ox]);
        }
        if ((oy & 1) == 0)
        {
            auto* pairs = chroma + static_cast<std::size_t>(oy / 2) * tileW;
            for (std::size_t c = 0; c < (tileW + 1) / 2; ++c)
            {
                pairs[2 * c] = v210Sample(line, columns.cbAt[c], columns.cbShift[c]);
                pairs[2 * c + 1] = v210Sample(line, columns.crAt[c], columns.crShift[c]);
            }
        }
    }
}

namespace
{
// One v210 group (6 pixels, 4 words) from 6 luma bytes and the 6 interleaved CbCr bytes of the same pixels.
inline void packGroup(std::uint8_t const* Y, std::uint8_t const* C, std::uint32_t* words)
{
    auto const s = [](std::uint8_t v) { return static_cast<std::uint32_t>(v) << 2; };
    words[0] = s(C[0]) | (s(Y[0]) << 10) | (s(C[1]) << 20);
    words[1] = s(Y[1]) | (s(C[2]) << 10) | (s(Y[2]) << 20);
    words[2] = s(C[3]) | (s(Y[3]) << 10) | (s(C[4]) << 20);
    words[3] = s(Y[4]) | (s(C[5]) << 10) | (s(Y[5]) << 20);
}

// The groups [0, groups) of a row whose 8-byte reads at 6g stay inside the row (6g + 8 <= width), with SSSE3: one
// pshufb each for the three fields of the four words, from the group's luma (bytes 0-7) and chroma (bytes 8-15).
__attribute__((target("ssse3"))) void packRowSsse3(std::uint8_t const* Y, std::uint8_t const* C, int groups, std::uint32_t* words)
{
    // Field 0 (bits 0-9): C0 Y1 C3 Y4; field 1 (bits 10-19): Y0 C2 Y3 C5; field 2 (bits 20-29): C1 Y2 C4 Y5.
    // Each byte lands at byte 0, 1 or 2 of its word, then a shift of 2, 4 or 6 bits makes it a 10-bit field.
    auto const z = static_cast<char>(0x80);
    __m128i const f0 = _mm_setr_epi8(8, z, z, z, 1, z, z, z, 11, z, z, z, 4, z, z, z);
    __m128i const f1 = _mm_setr_epi8(z, 0, z, z, z, 10, z, z, z, 3, z, z, z, 13, z, z);
    __m128i const f2 = _mm_setr_epi8(z, z, 9, z, z, z, 2, z, z, z, 12, z, z, z, 5, z);
    for (int g = 0; g < groups; ++g)
    {
        auto const x = static_cast<std::size_t>(g) * 6;
        __m128i const src = _mm_unpacklo_epi64(_mm_loadl_epi64(reinterpret_cast<__m128i const*>(Y + x)),
                                               _mm_loadl_epi64(reinterpret_cast<__m128i const*>(C + x)));
        __m128i const w = _mm_or_si128(_mm_or_si128(_mm_slli_epi32(_mm_shuffle_epi8(src, f0), 2), _mm_slli_epi32(_mm_shuffle_epi8(src, f1), 4)),
                                       _mm_slli_epi32(_mm_shuffle_epi8(src, f2), 6));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(words + 4 * static_cast<std::size_t>(g)), w);
    }
}

bool haveSsse3()
{
    static bool const have = __builtin_cpu_supports("ssse3");
    return have;
}
} // namespace

void nv12ToV210(std::uint8_t const* luma, int lumaPitch, std::uint8_t const* chroma, int chromaPitch, int width, int height, std::uint8_t* v210)
{
    nv12ToV210Rows(luma, lumaPitch, chroma, chromaPitch, width, 0, height, v210);
}

void nv12ToV210Rows(std::uint8_t const* luma, int lumaPitch, std::uint8_t const* chroma, int chromaPitch, int width, int rowBegin, int rowEnd,
                    std::uint8_t* v210, bool simd)
{
    auto const rowBytes = v210RowBytes(width);
    int const groups = (width + 5) / 6;
    // Groups whose 8-byte reads stay inside the row; the rest (and a width that is not a multiple of 6) element by
    // element, the last group repeating its last pixel.
    int const fast = width >= 8 ? (width - 8) / 6 + 1 : 0;
    bool const vector = simd && haveSsse3();
    for (int y = rowBegin; y < rowEnd; ++y)
    {
        auto const* Y = luma + static_cast<std::size_t>(y) * static_cast<std::size_t>(lumaPitch);
        auto const* C = chroma + static_cast<std::size_t>(y / 2) * static_cast<std::size_t>(chromaPitch);
        auto* out = v210 + static_cast<std::size_t>(y) * rowBytes;
        auto* words = reinterpret_cast<std::uint32_t*>(out);
        int g = 0;
        if (vector)
        {
            packRowSsse3(Y, C, fast, words);
            g = fast;
        }
        for (; g < groups; ++g)
        {
            int const x = g * 6;
            if (x + 6 <= width)
            {
                packGroup(Y + x, C + x, words + 4 * g);
                continue;
            }
            std::uint8_t y6[6];
            std::uint8_t c6[6];
            for (int i = 0; i < 6; ++i)
            {
                y6[i] = Y[std::min(x + i, width - 1)];
                int const p = std::min(x / 2 + i / 2, (width - 1) / 2);
                c6[i] = C[2 * p + (i & 1)];
            }
            packGroup(y6, c6, words + 4 * g);
        }
        // Any padding after the last group zero (v210RowBytes has none today).
        auto const used = static_cast<std::size_t>(groups) * 16;
        if (rowBytes > used)
        {
            std::memset(out + used, 0, rowBytes - used);
        }
    }
}

void frameToNv12(Frame10 const& frame, int w, int h, std::uint8_t* nv12)
{
    std::uint8_t* chroma = nv12 + static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    int const chromaWidth = frame.width / 2;
    // The source column of each output column, once (no division per pixel).
    thread_local std::vector<std::size_t> xs;
    xs.resize(static_cast<std::size_t>(w));
    for (int ox = 0; ox < w; ++ox)
    {
        xs[static_cast<std::size_t>(ox)] = static_cast<std::size_t>(static_cast<long long>(ox) * frame.width / w);
    }
    for (int oy = 0; oy < h; ++oy)
    {
        auto const y = static_cast<std::size_t>(static_cast<long long>(oy) * frame.height / h);
        auto const* in = frame.y.data() + y * static_cast<std::size_t>(frame.width);
        auto* out = nv12 + static_cast<std::size_t>(oy) * static_cast<std::size_t>(w);
        for (int ox = 0; ox < w; ++ox)
        {
            out[ox] = static_cast<std::uint8_t>(in[xs[static_cast<std::size_t>(ox)]] >> 2);
        }
        if ((oy & 1) == 0)
        {
            auto const* cb = frame.cb.data() + y * static_cast<std::size_t>(chromaWidth);
            auto const* cr = frame.cr.data() + y * static_cast<std::size_t>(chromaWidth);
            auto* pair = chroma + static_cast<std::size_t>(oy / 2) * static_cast<std::size_t>(w);
            for (int ox = 0; ox < w; ox += 2)
            {
                auto const c = xs[static_cast<std::size_t>(ox)] / 2;
                pair[ox] = static_cast<std::uint8_t>(cb[c] >> 2);
                pair[ox + 1] = static_cast<std::uint8_t>(cr[c] >> 2);
            }
        }
    }
}

void frameToNv12Planes(Frame10 const& frame, std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma, int chromaPitch)
{
    auto const w = static_cast<std::size_t>(frame.width);
    auto const cw = w / 2;
    for (int y = 0; y < frame.height; ++y)
    {
        auto const* in = frame.y.data() + static_cast<std::size_t>(y) * w;
        auto* out = luma + static_cast<std::size_t>(y) * static_cast<std::size_t>(lumaPitch);
        for (std::size_t x = 0; x < w; ++x)
        {
            out[x] = static_cast<std::uint8_t>(in[x] >> 2);
        }
    }
    for (int y = 0; y + 1 < frame.height; y += 2)
    {
        auto const row = static_cast<std::size_t>(y) * cw;
        auto const* cb0 = frame.cb.data() + row;
        auto const* cb1 = cb0 + cw;
        auto const* cr0 = frame.cr.data() + row;
        auto const* cr1 = cr0 + cw;
        auto* out = chroma + static_cast<std::size_t>(y / 2) * static_cast<std::size_t>(chromaPitch);
        for (std::size_t x = 0; x < cw; ++x)
        {
            // 10 bits, two lines: (a + b) / 2 / 4 rounded.
            out[2 * x] = static_cast<std::uint8_t>(std::min(255u, (cb0[x] + cb1[x] + 4u) >> 3));
            out[2 * x + 1] = static_cast<std::uint8_t>(std::min(255u, (cr0[x] + cr1[x] + 4u) >> 3));
        }
    }
}

PreviewMosaic::PreviewMosaic(MosaicLayout layout, bool device)
    : layout_(std::move(layout))
{
    if (device)
    {
        device_ = gpuCanvasCreate(layout_.width, layout_.height, pitch_);
    }
    if (device_ == nullptr)
    {
        // Black: Y 16, Cb and Cr 128.
        pitch_ = layout_.width;
        auto const luma = static_cast<std::size_t>(layout_.width) * static_cast<std::size_t>(layout_.height);
        host_.assign(luma + luma / 2, 128);
        std::fill(host_.begin(), host_.begin() + static_cast<std::ptrdiff_t>(luma), 16);
    }
}

PreviewMosaic::~PreviewMosaic()
{
    {
        std::lock_guard lock{laterMutex_};
        laterStop_ = true;
    }
    laterWake_.notify_all();
    if (laterThread_.joinable())
    {
        laterThread_.join();
    }
    gpuCanvasDestroy(device_);
}

void PreviewMosaic::drawV210Later(int tile, std::uint8_t const* v210, int width, int height)
{
    if (tile < 0 || tile >= static_cast<int>(layout_.tiles.size()) || v210 == nullptr || width < 2 || height < 1)
    {
        return;
    }
    auto const& t = layout_.tiles[static_cast<std::size_t>(tile)];
    // The rows the tile samples (as v210ToNv12 picks them), into this thread's buffer, then swapped in: the copy is not
    // under the lock, and the buffer swapped out (an older picture's) keeps its memory for the next one.
    auto const rowBytes = v210RowBytes(width);
    thread_local std::vector<std::uint8_t> rows;
    rows.resize(static_cast<std::size_t>(t.h) * rowBytes);
    for (int oy = 0; oy < t.h; ++oy)
    {
        auto const source = static_cast<std::size_t>(oy) * static_cast<std::size_t>(height) / static_cast<std::size_t>(t.h);
        std::memcpy(rows.data() + static_cast<std::size_t>(oy) * rowBytes, v210 + source * rowBytes, rowBytes);
    }
    {
        std::lock_guard lock{laterMutex_};
        if (laterStop_)
        {
            return;
        }
        if (later_.empty())
        {
            later_.resize(layout_.tiles.size());
            laterThread_ = std::thread([this] { drawLater(); });
        }
        auto& pending = later_[static_cast<std::size_t>(tile)];
        std::swap(pending.rows, rows);
        pending.width = width;
        pending.ready = true;
    }
    laterWake_.notify_one();
}

void PreviewMosaic::drawLater()
{
    pthread_setname_np(pthread_self(), "rp-mosaic-tile");
    // Below the playout and the recording, like the operator multiviews' composers.
    (void)setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 10);
    std::vector<std::uint8_t> rows;
    std::vector<std::uint8_t> nv12;
    std::unique_lock lock{laterMutex_};
    while (true)
    {
        laterWake_.wait(lock, [&] { return laterStop_ || std::any_of(later_.begin(), later_.end(), [](LaterTile const& t) { return t.ready; }); });
        if (laterStop_)
        {
            return;
        }
        for (std::size_t i = 0; i < later_.size(); ++i)
        {
            if (!later_[i].ready)
            {
                continue;
            }
            std::swap(rows, later_[i].rows);
            int const width = later_[i].width;
            later_[i].ready = false;
            lock.unlock();
            auto const& t = layout_.tiles[i];
            nv12.resize(static_cast<std::size_t>(t.w) * static_cast<std::size_t>(t.h) * 3 / 2);
            // One sampled row per tile row: the rows map one to one.
            v210ToNv12(rows.data(), width, t.h, t.w, t.h, nv12.data());
            put(t, nv12.data());
            lock.lock();
        }
    }
}

void PreviewMosaic::put(MosaicTile const& tile, std::uint8_t const* nv12)
{
    auto const* chroma = nv12 + static_cast<std::size_t>(tile.w) * static_cast<std::size_t>(tile.h);
    auto const lumaAt = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(pitch_) + static_cast<std::size_t>(tile.x);
    auto const chromaAt = static_cast<std::size_t>(layout_.height + tile.y / 2) * static_cast<std::size_t>(pitch_) + static_cast<std::size_t>(tile.x);
    auto const w = static_cast<std::size_t>(tile.w);
    if (device_ != nullptr)
    {
        gpuCopyRows(device_ + lumaAt, static_cast<std::size_t>(pitch_), nv12, w, w, static_cast<std::size_t>(tile.h));
        gpuCopyRows(device_ + chromaAt, static_cast<std::size_t>(pitch_), chroma, w, w, static_cast<std::size_t>(tile.h / 2));
        return;
    }
    std::lock_guard lock{mutex_};
    for (int row = 0; row < tile.h; ++row)
    {
        std::memcpy(host_.data() + lumaAt + static_cast<std::size_t>(row) * static_cast<std::size_t>(pitch_), nv12 + static_cast<std::size_t>(row) * w, w);
    }
    for (int row = 0; row < tile.h / 2; ++row)
    {
        std::memcpy(host_.data() + chromaAt + static_cast<std::size_t>(row) * static_cast<std::size_t>(pitch_), chroma + static_cast<std::size_t>(row) * w, w);
    }
}

void PreviewMosaic::drawV210(int tile, std::uint8_t const* v210, int width, int height)
{
    if (tile < 0 || tile >= static_cast<int>(layout_.tiles.size()) || v210 == nullptr || width < 2 || height < 1)
    {
        return;
    }
    auto const& t = layout_.tiles[static_cast<std::size_t>(tile)];
    thread_local std::vector<std::uint8_t> nv12;
    nv12.resize(static_cast<std::size_t>(t.w) * static_cast<std::size_t>(t.h) * 3 / 2);
    v210ToNv12(v210, width, height, t.w, t.h, nv12.data());
    put(t, nv12.data());
}

void PreviewMosaic::drawFrame(int tile, Frame10 const& frame)
{
    if (tile < 0 || tile >= static_cast<int>(layout_.tiles.size()) || frame.empty())
    {
        return;
    }
    auto const& t = layout_.tiles[static_cast<std::size_t>(tile)];
    thread_local std::vector<std::uint8_t> nv12;
    nv12.resize(static_cast<std::size_t>(t.w) * static_cast<std::size_t>(t.h) * 3 / 2);
    frameToNv12(frame, t.w, t.h, nv12.data());
    put(t, nv12.data());
}

bool PreviewMosaic::drawGpuPicture(int tile)
{
    if (device_ == nullptr || tile < 0 || tile >= static_cast<int>(layout_.tiles.size()))
    {
        return false;
    }
    auto const& t = layout_.tiles[static_cast<std::size_t>(tile)];
    return gpuCanvasDrawLast(device_, pitch_, layout_.height, t.x, t.y, t.w, t.h);
}

bool PreviewMosaic::copyTo(std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma, int chromaPitch, bool deviceTarget) const
{
    auto const w = static_cast<std::size_t>(layout_.width);
    auto const h = static_cast<std::size_t>(layout_.height);
    if (device_ != nullptr)
    {
        return gpuCopyRows(luma, static_cast<std::size_t>(lumaPitch), device_, static_cast<std::size_t>(pitch_), w, h) &&
               gpuCopyRows(chroma, static_cast<std::size_t>(chromaPitch), device_ + h * static_cast<std::size_t>(pitch_), static_cast<std::size_t>(pitch_), w, h / 2);
    }
    if (deviceTarget)
    {
        return false;
    }
    std::lock_guard lock{mutex_};
    for (std::size_t row = 0; row < h; ++row)
    {
        std::memcpy(luma + row * static_cast<std::size_t>(lumaPitch), host_.data() + row * w, w);
    }
    for (std::size_t row = 0; row < h / 2; ++row)
    {
        std::memcpy(chroma + row * static_cast<std::size_t>(chromaPitch), host_.data() + (h + row) * w, w);
    }
    return true;
}
} // namespace replay
