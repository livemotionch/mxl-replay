// SPDX-License-Identifier: GPL-3.0-or-later
// Port of the Futatabi optical-flow pipeline (part of Nageru).
// Copyright (C) 2018 Steinar H. Gunderson
// Copyright (C) 2026 the mxl-replay authors
//
// The flow and interpolation run only on the GPU (dis_cuda.cu; the CPU port was removed in 1.8.7-lm.40,
// IMPLEMENTATION_PLAN.md deviation 96). The algorithm and operating points follow Futatabi's GPU port of
// Till Kroeger, Radu Timofte, Dengxin Dai and Luc Van Gool,
// "Fast Optical Flow using Dense Inverse Search", ECCV 2016,
// and the occlusion-aware temporal interpolation Futatabi applies on top.

#pragma once

#include <string>
#include <vector>

namespace replay
{
enum class InterpPreset
{
    Fast,
    Balanced,
    Quality
};

// Futatabi operating points. fast = point 1, balanced = point 3 (the one Futatabi
// documents as thoroughly tested; finest level 1 is half resolution), quality = point 4.
struct OperatingPoint
{
    int coarsestLevel = 5;
    int finestLevel = 1;
    int searchIterations = 8;
    int patchSize = 12;
    float overlap = 0.75f;
    bool variational = true;
    float splatSize = 4.f;
    // Where the flow comes from on the GPU: DIS (these operating points) or NVIDIA's optical flow
    // engine (NVOF, Turing and newer; the operating point is then unused).
    enum class Source
    {
        Dis,
        Nvof
    };
    Source source = Source::Dis;
    // Forward and backward flow, splatted to the output's moment with occlusion handling
    // (REPLAY_INTERP_METHOD=bidir, the default). false: one forward flow sampled at the output
    // position (`legacy`, what 1.8.7 did).
    bool bidirectional = true;
};

[[nodiscard]] OperatingPoint operatingPoint(InterpPreset preset);
[[nodiscard]] char const* presetName(InterpPreset preset);
[[nodiscard]] InterpPreset parsePreset(std::string const& text, bool* ok = nullptr);

} // namespace replay
