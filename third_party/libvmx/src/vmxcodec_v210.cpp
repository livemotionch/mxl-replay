// mxl-replay: v210 straight to and from the codec's 16-bit planes, one slice at a time.
//
// VMX_EncodeV210 and VMX_DecodeV210 (vmxcodec.cpp) call these per slice instead of going through a
// whole P216 picture: the slice's rows are unpacked into the planes the DCT reads next, while they
// are still in the cache. The 16-bit sample is the 10-bit one shifted left by 6, as P216 holds it,
// so the coded bytes are the same as VMX_EncodeP216 of the same picture.
//
// v210: 16 bytes hold 6 pixels in four little-endian words of three 10-bit samples (bits 0, 10, 20):
//   w0 = Cb0 Y0 Cr0, w1 = Y1 Cb1 Y2, w2 = Cr1 Y3 Cb2, w3 = Y4 Cr2 Y5.

#include "vmxcodec_v210.h"

#include <cstring>
#include <immintrin.h>
#include <mm_malloc.h>

namespace
{
constexpr std::uint16_t kShift = 6;

inline std::uint32_t loadWord(BYTE const* p)
{
    std::uint32_t w;
    std::memcpy(&w, p, sizeof(w));
    return w;
}

inline void storeWord(BYTE* p, std::uint32_t w)
{
    std::memcpy(p, &w, sizeof(w));
}

inline std::uint16_t s16(std::uint32_t w, int bit)
{
    return static_cast<std::uint16_t>(((w >> bit) & 0x3ffu) << kShift);
}

inline std::uint32_t s10(std::uint16_t v)
{
    return static_cast<std::uint32_t>(v >> kShift);
}

// Groups [from, groups) of one row, sample by sample: the row's end, where a 16-byte store would run
// past the samples of this row (into the next row, which another thread may own).
void v210RowToPlanarScalar(BYTE const* src, int width, int from, std::uint16_t* y, std::uint16_t* u, std::uint16_t* v)
{
    int const groups = (width + 5) / 6;
    int const cw = width / 2;
    for (int g = from; g < groups; ++g)
    {
        auto const* p = src + static_cast<std::size_t>(g) * 16u;
        std::uint32_t const w0 = loadWord(p);
        std::uint32_t const w1 = loadWord(p + 4);
        std::uint32_t const w2 = loadWord(p + 8);
        std::uint32_t const w3 = loadWord(p + 12);
        std::uint16_t const ys[6] = {s16(w0, 10), s16(w1, 0), s16(w1, 20), s16(w2, 10), s16(w3, 0), s16(w3, 20)};
        std::uint16_t const cbs[3] = {s16(w0, 0), s16(w1, 10), s16(w2, 20)};
        std::uint16_t const crs[3] = {s16(w0, 20), s16(w2, 0), s16(w3, 10)};
        for (int i = 0; i < 6 && g * 6 + i < width; ++i)
        {
            y[g * 6 + i] = ys[i];
        }
        for (int i = 0; i < 3 && g * 3 + i < cw; ++i)
        {
            u[g * 3 + i] = cbs[i];
            v[g * 3 + i] = crs[i];
        }
    }
}

void planarRowToV210Scalar(std::uint16_t const* y, std::uint16_t const* u, std::uint16_t const* v, int width, int from, BYTE* dst)
{
    int const groups = (width + 5) / 6;
    int const cw = width / 2;
    for (int g = from; g < groups; ++g)
    {
        std::uint16_t ys[6] = {};
        std::uint16_t cbs[3] = {};
        std::uint16_t crs[3] = {};
        for (int i = 0; i < 6 && g * 6 + i < width; ++i)
        {
            ys[i] = y[g * 6 + i];
        }
        for (int i = 0; i < 3 && g * 3 + i < cw; ++i)
        {
            cbs[i] = u[g * 3 + i];
            crs[i] = v[g * 3 + i];
        }
        auto* p = dst + static_cast<std::size_t>(g) * 16u;
        storeWord(p, s10(cbs[0]) | (s10(ys[0]) << 10) | (s10(crs[0]) << 20));
        storeWord(p + 4, s10(ys[1]) | (s10(cbs[1]) << 10) | (s10(ys[2]) << 20));
        storeWord(p + 8, s10(crs[1]) | (s10(ys[3]) << 10) | (s10(cbs[2]) << 20));
        storeWord(p + 12, s10(ys[4]) | (s10(crs[2]) << 10) | (s10(ys[5]) << 20));
    }
}

// The groups whose 16-byte loads and stores stay inside the row's samples: 6 Y (12 bytes, stored as
// 16) and 3 Cb, 3 Cr (6 bytes each, stored as 16).
int simdGroups(int width)
{
    int const byY = (2 * width - 16) / 12 + 1;
    int const byC = (width - 16) / 6 + 1;
    int const groups = width / 6;
    if (width < 16)
    {
        return 0;
    }
    int n = byY < byC ? byY : byC;
    return n < groups ? n : groups;
}

void v210RowToPlanar(BYTE const* src, int width, std::uint16_t* y, std::uint16_t* u, std::uint16_t* v)
{
    int const n = simdGroups(width);
    __m128i const mask = _mm_set1_epi32(0x3ff);
    // 16-bit lanes of AB = packus(A, B): A0..A3 (0-3), B0..B3 (4-7); of CC = packus(C, C): C0..C3.
    // A, B, C: the samples at bits 0, 10, 20 of the four words.
    // Y = B0 A1 C1 B2 A3 C3, Cb = A0 B1 C2, Cr = C0 A2 B3.
    __m128i const yFromAB = _mm_setr_epi8(8, 9, 2, 3, -1, -1, 12, 13, 6, 7, -1, -1, -1, -1, -1, -1);
    __m128i const yFromC = _mm_setr_epi8(-1, -1, -1, -1, 2, 3, -1, -1, -1, -1, 6, 7, -1, -1, -1, -1);
    __m128i const cbFromAB = _mm_setr_epi8(0, 1, 10, 11, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
    __m128i const cbFromC = _mm_setr_epi8(-1, -1, -1, -1, 4, 5, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
    __m128i const crFromAB = _mm_setr_epi8(-1, -1, 4, 5, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
    __m128i const crFromC = _mm_setr_epi8(0, 1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
    for (int g = 0; g < n; ++g)
    {
        __m128i const w = _mm_loadu_si128(reinterpret_cast<__m128i const*>(src + static_cast<std::size_t>(g) * 16u));
        __m128i const a = _mm_slli_epi32(_mm_and_si128(w, mask), kShift);
        __m128i const b = _mm_slli_epi32(_mm_and_si128(_mm_srli_epi32(w, 10), mask), kShift);
        __m128i const c = _mm_slli_epi32(_mm_and_si128(_mm_srli_epi32(w, 20), mask), kShift);
        __m128i const ab = _mm_packus_epi32(a, b);
        __m128i const cc = _mm_packus_epi32(c, c);
        __m128i const ys = _mm_or_si128(_mm_shuffle_epi8(ab, yFromAB), _mm_shuffle_epi8(cc, yFromC));
        __m128i const cbs = _mm_or_si128(_mm_shuffle_epi8(ab, cbFromAB), _mm_shuffle_epi8(cc, cbFromC));
        __m128i const crs = _mm_or_si128(_mm_shuffle_epi8(ab, crFromAB), _mm_shuffle_epi8(cc, crFromC));
        // In order: each store's tail (past this group's samples) is overwritten by the next group.
        _mm_storeu_si128(reinterpret_cast<__m128i*>(y + g * 6), ys);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(u + g * 3), cbs);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(v + g * 3), crs);
    }
    v210RowToPlanarScalar(src, width, n, y, u, v);
}

void planarRowToV210(std::uint16_t const* y, std::uint16_t const* u, std::uint16_t const* v, int width, BYTE* dst)
{
    int const n = simdGroups(width);
    // 16-bit lanes of Y: Y0..Y7; of CbCr = Cb0..Cb3 (0-3), Cr0..Cr3 (4-7). Each 32-bit lane of the
    // words takes one sample, zero-extended.
    //   bits 0:  Cb0 Y1 Cr1 Y4,  bits 10: Y0 Cb1 Y3 Cr2,  bits 20: Cr0 Y2 Cb2 Y5
    __m128i const loFromY = _mm_setr_epi8(-1, -1, -1, -1, 2, 3, -1, -1, -1, -1, -1, -1, 8, 9, -1, -1);
    __m128i const loFromC = _mm_setr_epi8(0, 1, -1, -1, -1, -1, -1, -1, 10, 11, -1, -1, -1, -1, -1, -1);
    __m128i const midFromY = _mm_setr_epi8(0, 1, -1, -1, -1, -1, -1, -1, 6, 7, -1, -1, -1, -1, -1, -1);
    __m128i const midFromC = _mm_setr_epi8(-1, -1, -1, -1, 2, 3, -1, -1, -1, -1, -1, -1, 12, 13, -1, -1);
    __m128i const hiFromY = _mm_setr_epi8(-1, -1, -1, -1, 4, 5, -1, -1, -1, -1, -1, -1, 10, 11, -1, -1);
    __m128i const hiFromC = _mm_setr_epi8(8, 9, -1, -1, -1, -1, -1, -1, 4, 5, -1, -1, -1, -1, -1, -1);
    for (int g = 0; g < n; ++g)
    {
        __m128i const ys = _mm_srli_epi16(_mm_loadu_si128(reinterpret_cast<__m128i const*>(y + g * 6)), kShift);
        __m128i const cbs = _mm_loadl_epi64(reinterpret_cast<__m128i const*>(u + g * 3));
        __m128i const crs = _mm_loadl_epi64(reinterpret_cast<__m128i const*>(v + g * 3));
        __m128i const cbcr = _mm_srli_epi16(_mm_unpacklo_epi64(cbs, crs), kShift);
        __m128i const lo = _mm_or_si128(_mm_shuffle_epi8(ys, loFromY), _mm_shuffle_epi8(cbcr, loFromC));
        __m128i const mid = _mm_or_si128(_mm_shuffle_epi8(ys, midFromY), _mm_shuffle_epi8(cbcr, midFromC));
        __m128i const hi = _mm_or_si128(_mm_shuffle_epi8(ys, hiFromY), _mm_shuffle_epi8(cbcr, hiFromC));
        __m128i const words = _mm_or_si128(lo, _mm_or_si128(_mm_slli_epi32(mid, 10), _mm_slli_epi32(hi, 20)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + static_cast<std::size_t>(g) * 16u), words);
    }
    planarRowToV210Scalar(y, u, v, width, n, dst);
}
} // namespace

void VMX_V210ToPlanar(BYTE* src, int srcStride, BYTE* ydst, int ystride, BYTE* udst, int ustride, BYTE* vdst, int vstride, VMX_SIZE size)
{
    for (int row = 0; row < size.height; ++row)
    {
        v210RowToPlanar(src, size.width, reinterpret_cast<std::uint16_t*>(ydst), reinterpret_cast<std::uint16_t*>(udst),
            reinterpret_cast<std::uint16_t*>(vdst));
        src += srcStride;
        ydst += ystride;
        udst += ustride;
        vdst += vstride;
    }
}

void VMX_PlanarToV210(BYTE* ysrc, int ystride, BYTE* usrc, int ustride, BYTE* vsrc, int vstride, BYTE* dst, int dstStride, VMX_SIZE size)
{
    for (int row = 0; row < size.height; ++row)
    {
        planarRowToV210(reinterpret_cast<std::uint16_t const*>(ysrc), reinterpret_cast<std::uint16_t const*>(usrc),
            reinterpret_cast<std::uint16_t const*>(vsrc), size.width, dst);
        ysrc += ystride;
        usrc += ustride;
        vsrc += vstride;
        dst += dstStride;
    }
}

int VMX_V210RowBytes(int width)
{
    return ((width + 5) / 6) * 16;
}

namespace
{
struct SliceBuffers
{
    VMX_V210Slice slice{};
    BYTE* memory = nullptr;

    SliceBuffers() = default;
    SliceBuffers(SliceBuffers const&) = delete;
    SliceBuffers& operator=(SliceBuffers const&) = delete;
    ~SliceBuffers()
    {
        if (memory != nullptr)
        {
            _mm_free(memory);
        }
    }
};

std::size_t planeBytes(int strideBytes)
{
    // Whole cache lines, so each plane starts aligned (VMX_ALIGNMENT is 64).
    return (static_cast<std::size_t>(strideBytes) * VMX_SLICE_HEIGHT + 63u) & ~std::size_t{63};
}
} // namespace

VMX_V210Slice* VMX_V210SliceBuffers(int encode, int yStrideBytes, int cStrideBytes)
{
    thread_local SliceBuffers encoder;
    thread_local SliceBuffers decoder;
    auto& buffers = encode ? encoder : decoder;
    if (buffers.memory == nullptr || buffers.slice.yStrideBytes != yStrideBytes || buffers.slice.cStrideBytes != cStrideBytes)
    {
        if (buffers.memory != nullptr)
        {
            _mm_free(buffers.memory);
        }
        std::size_t const yBytes = planeBytes(yStrideBytes);
        std::size_t const cBytes = planeBytes(cStrideBytes);
        buffers.memory = static_cast<BYTE*>(_mm_malloc(yBytes + 2 * cBytes, 64));
        if (buffers.memory == nullptr)
        {
            buffers.slice = {};
            return nullptr;
        }
        buffers.slice = {buffers.memory, buffers.memory + yBytes, buffers.memory + yBytes + cBytes, yStrideBytes, cStrideBytes};
        if (encode)
        {
            VMX_V210ResetRows(&buffers.slice, 0);
        }
    }
    return &buffers.slice;
}

void VMX_V210ResetRows(VMX_V210Slice* slice, int fromRow)
{
    if (fromRow >= VMX_SLICE_HEIGHT)
    {
        return;
    }
    int const rows = VMX_SLICE_HEIGHT - fromRow;
    std::memset(slice->y + static_cast<std::size_t>(fromRow) * slice->yStrideBytes, 0, static_cast<std::size_t>(rows) * slice->yStrideBytes);
    std::memset(slice->u + static_cast<std::size_t>(fromRow) * slice->cStrideBytes, 128, static_cast<std::size_t>(rows) * slice->cStrideBytes);
    std::memset(slice->v + static_cast<std::size_t>(fromRow) * slice->cStrideBytes, 128, static_cast<std::size_t>(rows) * slice->cStrideBytes);
}
