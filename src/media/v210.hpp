#pragma once

#include "media/frame.hpp"

#include <cstddef>
#include <cstdint>

namespace replay
{
[[nodiscard]] std::size_t v210RowBytes(int width);
[[nodiscard]] std::size_t v210Size(int width, int height);
void unpackV210(std::uint8_t const* src, int srcRowBytes, Frame10& dst);
void packV210(Frame10 const& src, std::uint8_t* dst, int dstRowBytes);
// One v210 line to 8-bit planes (the upper 8 bits of each sample), as unpackV210 then >> 2: `width` luma bytes and
// width / 2 bytes each of Cb and Cr. The CPU JPEG encoder's input (encodeJpegV210). SSSE3 when the CPU has it and
// `simd` (tests compare it with the scalar code).
void v210LineTo8(std::uint8_t const* line, int width, std::uint8_t* y, std::uint8_t* cb, std::uint8_t* cr, bool simd = true);
// out = a·(1024−w) + b·w >> 10 for every 10-bit sample of two v210 pictures of `bytes` each, straight on
// the packed words: the same samples as unpackV210, blendInto and packV210 (padding stays 0), without the
// 16-bit frames. `out` may be `a` or `b`. `weight1024` is 0–1024 (blendWeight1024).
// a = a·(1−phase) + b·phase in place, in 1/1024 steps: the CPU blend of slow motion (and of the worker's fake engine).
void blendInto(Frame10& a, Frame10 const& b, double phase);
void blendV210(std::uint8_t const* a, std::uint8_t const* b, std::uint8_t* out, std::size_t bytes, std::uint32_t weight1024);

// Interlaced video in MXL (the shared MXL interlaced convention): one field per grain, grain 2k the
// first field of frame k. Field line i of grain `index` is frame line 2i + p, p = (index & 1) ^ bff.
[[nodiscard]] inline int fieldParity(std::uint64_t grainIndex, bool bff)
{
    return static_cast<int>((grainIndex & 1u) ^ (bff ? 1u : 0u));
}
// Weave: copies the frameHeight / 2 lines of `field` to frame lines 2i + parity.
void weaveField(std::uint8_t const* field, std::size_t rowBytes, int frameHeight, int parity, std::uint8_t* frame);
// Unweave: copies frame lines 2i + parity to the frameHeight / 2 lines of `field`.
void extractField(std::uint8_t const* frame, std::size_t rowBytes, int frameHeight, int parity, std::uint8_t* field);
} // namespace replay
