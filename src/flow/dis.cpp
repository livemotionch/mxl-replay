// SPDX-License-Identifier: GPL-3.0-or-later
// The Futatabi operating points (part of Nageru).
// Copyright (C) 2018 Steinar H. Gunderson
// Copyright (C) 2026 the mxl-replay authors
//
// The flow and the interpolation run on the GPU only (dis_cuda.cu). The CPU port of the pipeline that was here
// was removed in 1.8.7-lm.40 (IMPLEMENTATION_PLAN.md deviation 96): without a GPU, `interpolate` blends.

#include "flow/dis.hpp"

namespace replay
{
OperatingPoint operatingPoint(InterpPreset preset)
{
    OperatingPoint op;
    if (preset == InterpPreset::Fast)
    {
        op = OperatingPoint{5, 3, 8, 8, 0.30f, false, 1.f};
    }
    else if (preset == InterpPreset::Quality)
    {
        op = OperatingPoint{5, 0, 128, 12, 0.75f, true, 8.f};
    }
    else
    {
        op = OperatingPoint{5, 1, 8, 12, 0.75f, true, 4.f};
    }
    return op;
}

char const* presetName(InterpPreset preset)
{
    switch (preset)
    {
    case InterpPreset::Fast:
        return "fast";
    case InterpPreset::Quality:
        return "quality";
    case InterpPreset::Balanced:
        return "balanced";
    }
    return "balanced";
}

InterpPreset parsePreset(std::string const& text, bool* ok)
{
    if (ok != nullptr)
    {
        *ok = true;
    }
    if (text == "fast")
    {
        return InterpPreset::Fast;
    }
    if (text == "quality")
    {
        return InterpPreset::Quality;
    }
    if (text == "balanced")
    {
        return InterpPreset::Balanced;
    }
    if (ok != nullptr)
    {
        *ok = false;
    }
    return InterpPreset::Balanced;
}
} // namespace replay
