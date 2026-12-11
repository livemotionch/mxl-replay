// SPDX-License-Identifier: GPL-3.0-or-later
// A mosaic as an MXL video sender (PREVIEW_MOSAIC_OUTPUT=mxl, SPECIFICATION.md §8.6): instead of encoding it here and
// publishing it through MediaMTX, the replay writes the picture into an MXL flow at the mosaic rate, and a platform's
// preview service encodes it on demand (and the Livemotion preview proxy fans it out to remote viewers). A thread of
// its own on the mosaic grid copies the source's NV12 picture, converts it to v210 and writes the grain; nobody waits
// for it. With GPU flows and the canvas on the GPU (deviation 91) the picture stays there: packed to v210 on the GPU
// straight into the flow's GPU copy (the preview service's GPU path reads it there), the host grain downloaded only
// while a core reader reads the flow.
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
    // For the status (the sync config's preview): "publishing" once a grain went out, encoder "mxl".
    [[nodiscard]] PreviewStatus status() const;
    // The grain to write next, after grain `last` (0: none yet), at TAI `nowNs`: the one after `last`, or the current
    // one when that is later. timestampToIndex rounds to the nearest grain, so taking its index + 1 skipped a grain
    // whenever a write took more than half a grain (the 4K mosaic: ~22 ms of 40, so ~14 of 25 grains a second).
    [[nodiscard]] static std::uint64_t nextGrain(std::uint64_t last, std::uint64_t nowNs, int rateNum, int rateDen);

private:
    void run();
    // The GPU path (deviation 91): the source composed on the device, packed there and published from there. False when
    // it cannot run (then the CPU path, as before).
    bool writeFromGpu(std::uint64_t taiNs);
    void releaseDevice();

    Engine& engine_;
    MxlBridge& bridge_;
    PreviewSource const& source_;
    int op_;
    VideoFormat format_;
    std::vector<std::uint8_t> nv12_;
    // The GPU path: decided at the first grain (0 undecided, 1 on, -1 off); the picture's NV12 planes in device memory
    // (`devicePitch_` a row, luma then chroma rows) and a grain of v210 there for a host grain without a copy slot.
    int gpu_ = 0;
    std::uint8_t* deviceNv12_ = nullptr;
    int devicePitch_ = 0;
    void* deviceV210_ = nullptr;
    std::atomic<std::uint64_t> frames_{0};
    std::atomic<bool> failed_{false};
    std::atomic<bool> stop_{false};
    std::uint64_t last_ = 0;
    std::thread thread_;
};
} // namespace replay
