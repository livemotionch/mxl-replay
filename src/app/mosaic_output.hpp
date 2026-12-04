// SPDX-License-Identifier: GPL-3.0-or-later
// A mosaic as an MXL video sender (PREVIEW_MOSAIC_OUTPUT=mxl, SPECIFICATION.md §8.6): instead of encoding it here and
// publishing it through MediaMTX, the replay writes the picture into an MXL flow at the mosaic rate, and a platform's
// preview service encodes it on demand (and the Livemotion preview proxy fans it out to remote viewers). A thread of
// its own on the mosaic grid copies the source's NV12 picture, converts it to v210 and writes the grain; nobody waits
// for it.
// Copyright (C) 2026 the mxl-replay authors
#pragma once

#include "media/format.hpp"
#include "media/mosaic.hpp"
#include "ops/preview.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

namespace replay
{
class Engine;
class MxlBridge;

class MosaicMxlOutput
{
public:
    // `op`: 0 the shared mosaic, else that operator's. `format`: PreviewPlan::mxlFormat.
    MosaicMxlOutput(Engine& engine, MxlBridge& bridge, PreviewSource const& source, int op, VideoFormat format);
    ~MosaicMxlOutput();
    MosaicMxlOutput(MosaicMxlOutput const&) = delete;
    MosaicMxlOutput& operator=(MosaicMxlOutput const&) = delete;

    void start();
    void stop();
    // One picture now, for the mosaic grain at `taiNs` (the thread calls it on the grid; tests call it directly).
    void writeOne(std::uint64_t taiNs);
    [[nodiscard]] int op() const { return op_; }
    // For /statusz: "publishing" once a grain went out, encoder "mxl".
    [[nodiscard]] PreviewStatus status() const;
    // The grain to write next, after grain `last` (0: none yet), at TAI `nowNs`: the one after `last`, or the current
    // one when that is later. timestampToIndex rounds to the nearest grain, so taking its index + 1 skipped a grain
    // whenever a write took more than half a grain (the 4K mosaic: ~22 ms of 40, so ~14 of 25 grains a second).
    [[nodiscard]] static std::uint64_t nextGrain(std::uint64_t last, std::uint64_t nowNs, int rateNum, int rateDen);

private:
    void run();

    Engine& engine_;
    MxlBridge& bridge_;
    PreviewSource const& source_;
    int op_;
    VideoFormat format_;
    std::vector<std::uint8_t> nv12_;
    std::vector<std::uint8_t> v210_;
    std::atomic<std::uint64_t> frames_{0};
    std::atomic<bool> failed_{false};
    std::atomic<bool> stop_{false};
    std::uint64_t last_ = 0;
    std::thread thread_;
};
} // namespace replay
