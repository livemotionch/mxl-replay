// SPDX-License-Identifier: GPL-3.0-or-later
// The RIFE helper's colour conversions on the GPU: stored pictures (10-bit 4:2:2, BT.709 limited range) to the
// model's planar RGB 0..1 and back, so the pictures stay on the GPU between the conversions and the model.
// Copyright (C) 2026 the mxl-replay authors
#pragma once

#include <cuda_runtime.h>

#include <cstddef>
#include <cstdint>

namespace replay::rife
{
// Y (w x h), Cb and Cr (w/2 x h) to three float planes of w x h (R, G, B 0..1) at `rgb`.
void yuv422ToRgb(std::uint16_t const* y, std::uint16_t const* cb, std::uint16_t const* cr, int width, int height, float* rgb,
    cudaStream_t stream);

// `count` floats at `plane` set to `value`.
void fillPlane(float* plane, std::size_t count, float value, cudaStream_t stream);

// Three float planes of planeWidth x planeHeight (the model's output, maybe padded) to Y, Cb and Cr of width x height.
void rgbToYuv422(float const* rgb, int planeWidth, int planeHeight, int width, int height, std::uint16_t* y, std::uint16_t* cb,
    std::uint16_t* cr, cudaStream_t stream);
} // namespace replay::rife
