// SPDX-License-Identifier: GPL-3.0-or-later
// The RIFE helper's colour conversions on the GPU (see rife_cuda.hpp). The same arithmetic as the CPU versions it
// replaces: BT.709 limited range, 10 bit: Y 64..940, C 64..960 (centre 512); chroma sits on even luma columns.
// Copyright (C) 2026 the mxl-replay authors

#include "tools/rife_cuda.hpp"

namespace replay::rife
{
namespace
{
__device__ float clamp01(float v)
{
    return fminf(fmaxf(v, 0.f), 1.f);
}

__device__ std::uint16_t to10(float v)
{
    return static_cast<std::uint16_t>(lrintf(fminf(fmaxf(v, 4.f), 1019.f)));
}

__global__ void yuvToRgbKernel(std::uint16_t const* y, std::uint16_t const* cb, std::uint16_t const* cr, int w, int h, float* rgb)
{
    int const x = blockIdx.x * blockDim.x + threadIdx.x;
    int const row = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || row >= h)
    {
        return;
    }
    int const cw = w / 2;
    std::size_t const i = static_cast<std::size_t>(row) * w + x;
    float const Y = (static_cast<float>(y[i]) - 64.f) / 876.f;
    // Odd columns take the mean of their neighbours.
    int const c0 = min(x / 2, cw - 1);
    int const c1 = (x & 1) != 0 ? min(c0 + 1, cw - 1) : c0;
    std::size_t const r0 = static_cast<std::size_t>(row) * cw;
    float const Cb = ((static_cast<float>(cb[r0 + c0]) + static_cast<float>(cb[r0 + c1])) * 0.5f - 512.f) / 896.f;
    float const Cr = ((static_cast<float>(cr[r0 + c0]) + static_cast<float>(cr[r0 + c1])) * 0.5f - 512.f) / 896.f;
    std::size_t const plane = static_cast<std::size_t>(w) * h;
    rgb[i] = clamp01(Y + 1.5748f * Cr);
    rgb[plane + i] = clamp01(Y - 0.1873f * Cb - 0.4681f * Cr);
    rgb[plane * 2 + i] = clamp01(Y + 1.8556f * Cb);
}

__global__ void fillKernel(float* p, std::size_t n, float v)
{
    std::size_t const i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i < n)
    {
        p[i] = v;
    }
}

__global__ void rgbToYuvKernel(float const* rgb, int pw, int ph, int w, int h, std::uint16_t* y, std::uint16_t* cb, std::uint16_t* cr)
{
    int const cx = blockIdx.x * blockDim.x + threadIdx.x;
    int const row = blockIdx.y * blockDim.y + threadIdx.y;
    int const cw = w / 2;
    if (cx >= cw || row >= h)
    {
        return;
    }
    std::size_t const oplane = static_cast<std::size_t>(pw) * ph;
    float cbSum = 0.f;
    float crSum = 0.f;
    for (int k = 0; k < 2; ++k)
    {
        int const x = cx * 2 + k;
        std::size_t const o = static_cast<std::size_t>(row) * pw + x;
        float const R = rgb[o];
        float const G = rgb[oplane + o];
        float const B = rgb[oplane * 2 + o];
        float const Y = 0.2126f * R + 0.7152f * G + 0.0722f * B;
        y[static_cast<std::size_t>(row) * w + x] = to10(64.f + Y * 876.f);
        cbSum += (B - Y) / 1.8556f;
        crSum += (R - Y) / 1.5748f;
    }
    std::size_t const c = static_cast<std::size_t>(row) * cw + cx;
    cb[c] = to10(512.f + cbSum * 0.5f * 896.f);
    cr[c] = to10(512.f + crSum * 0.5f * 896.f);
}
} // namespace

void yuv422ToRgb(std::uint16_t const* y, std::uint16_t const* cb, std::uint16_t const* cr, int width, int height, float* rgb,
    cudaStream_t stream)
{
    dim3 const block(32, 8);
    dim3 const grid((width + block.x - 1) / block.x, (height + block.y - 1) / block.y);
    yuvToRgbKernel<<<grid, block, 0, stream>>>(y, cb, cr, width, height, rgb);
}

void fillPlane(float* plane, std::size_t count, float value, cudaStream_t stream)
{
    unsigned const block = 256;
    auto const grid = static_cast<unsigned>((count + block - 1) / block);
    fillKernel<<<grid, block, 0, stream>>>(plane, count, value);
}

void rgbToYuv422(float const* rgb, int planeWidth, int planeHeight, int width, int height, std::uint16_t* y, std::uint16_t* cb,
    std::uint16_t* cr, cudaStream_t stream)
{
    dim3 const block(32, 8);
    dim3 const grid((width / 2 + block.x - 1) / block.x, (height + block.y - 1) / block.y);
    rgbToYuvKernel<<<grid, block, 0, stream>>>(rgb, planeWidth, planeHeight, width, height, y, cb, cr);
}
} // namespace replay::rife
