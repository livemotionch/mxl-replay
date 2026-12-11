// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the mxl-replay authors
#include "app/mosaic_output.hpp"

#include "app/engine.hpp"
#include "flow/cuda_flow.hpp"
#include "media/timebase.hpp"
#include "media/v210.hpp"
#include "mxl/io.hpp"
#include "util/logging.hpp"

#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <vector>

namespace replay
{
MosaicMxlOutput::MosaicMxlOutput(Engine& engine, MxlBridge& bridge, PreviewSource const& source, int op, VideoFormat format)
    : engine_(engine)
    , bridge_(bridge)
    , source_(source)
    , op_(op)
    , format_(format)
{
}

MosaicMxlOutput::~MosaicMxlOutput()
{
    stop();
    releaseDevice();
}

namespace
{
// The GPU's v210 packing against the CPU's (nv12ToV210Rows) on a test picture of the mosaic's width: 4 rows of
// varied samples, packed on both and compared byte for byte (once, at the first grain).
bool packMatchesCpu(int width)
{
    int const rows = 4;
    auto const w = static_cast<std::size_t>(width);
    std::vector<std::uint8_t> nv12(w * rows + w * rows / 2);
    for (std::size_t i = 0; i < nv12.size(); ++i)
    {
        nv12[i] = static_cast<std::uint8_t>((i * 37u + (i >> 7) * 11u) & 0xffu);
    }
    auto const rowBytes = v210RowBytes(width);
    std::vector<std::uint8_t> cpu(rowBytes * rows);
    nv12ToV210(nv12.data(), width, nv12.data() + w * rows, width, width, rows, cpu.data());
    int pitch = 0;
    std::uint8_t* planes = gpuCanvasCreate(width, rows, pitch);
    void* packed = gpuDeviceAlloc(cpu.size());
    std::vector<std::uint8_t> gpu(cpu.size(), 0xff);
    bool ok = planes != nullptr && packed != nullptr &&
              gpuCopyRows(planes, static_cast<std::size_t>(pitch), nv12.data(), w, w, rows + rows / 2) &&
              gpuNv12ToV210Device(planes, pitch, planes + static_cast<std::size_t>(pitch) * rows, pitch, width, rows,
                  reinterpret_cast<std::uintptr_t>(packed), static_cast<int>(rowBytes)) &&
              gpuCopyRows(gpu.data(), rowBytes, packed, rowBytes, rowBytes, rows) && gpu == cpu;
    gpuCanvasDestroy(planes);
    gpuDeviceFree(packed);
    return ok;
}
} // namespace

void MosaicMxlOutput::releaseDevice()
{
    gpuCanvasDestroy(deviceNv12_);
    deviceNv12_ = nullptr;
    gpuDeviceFree(deviceV210_);
    deviceV210_ = nullptr;
}

bool MosaicMxlOutput::writeFromGpu(std::uint64_t taiNs)
{
    int const w = format_.width;
    int const h = format_.height;
    if (gpu_ == 0)
    {
        std::string reason;
        if (!source_.onDevice())
        {
            reason = "canvas_on_host";
        }
        else if (!bridge_.mosaicOnGpu(op_))
        {
            reason = "no_gpu_flows";
        }
        else if ((deviceNv12_ = gpuCanvasCreate(w, h, devicePitch_)) == nullptr ||
                 (deviceV210_ = gpuDeviceAlloc(v210RowBytes(w) * static_cast<std::size_t>(h))) == nullptr)
        {
            reason = "no_device_memory";
            releaseDevice();
        }
        else if (!packMatchesCpu(w))
        {
            reason = "parity";
            releaseDevice();
        }
        gpu_ = reason.empty() ? 1 : -1;
        LogFields fields{{"mosaic", std::to_string(op_)}, {"path", gpu_ > 0 ? "gpu" : "cpu"}};
        if (!reason.empty())
        {
            fields.emplace_back("reason", reason);
        }
        logInfo("mosaic_mxl_path", fields);
    }
    if (gpu_ < 0)
    {
        return false;
    }
    auto const began = std::chrono::steady_clock::now();
    auto copied = began;
    auto const pitch = static_cast<std::size_t>(devicePitch_);
    auto* chroma = deviceNv12_ + pitch * static_cast<std::size_t>(h);
    int const rowBytes = static_cast<int>(v210RowBytes(w));
    // The picture is copied out of the canvas (on the device) once, when the copy or the host grain needs it.
    int composed = 0;
    auto const pack = [&](std::uint64_t device) {
        if (composed == 0)
        {
            composed = source_.copyTo(deviceNv12_, devicePitch_, chroma, devicePitch_, true) ? 1 : -1;
            copied = std::chrono::steady_clock::now();
            if (composed < 0 && !failed_.exchange(true))
            {
                logWarn("mosaic_mxl_copy_failed", {{"mosaic", std::to_string(op_)}, {"path", "gpu"}});
            }
        }
        return composed > 0 && gpuNv12ToV210Device(deviceNv12_, devicePitch_, chroma, devicePitch_, w, h, device, rowBytes);
    };
    auto const wrote = bridge_.publishMosaicFromGpu(op_, taiNs, pack, reinterpret_cast<std::uintptr_t>(deviceV210_));
    if (!wrote.flow)
    {
        return true;
    }
    if (composed > 0)
    {
        failed_ = false;
    }
    if (composed >= 0)
    {
        // Nobody reads the mosaic (composed 0) or it went out: a grain either way.
        ++frames_;
    }
    Labels const labels{{"mosaic", std::to_string(op_)}};
    auto const done = std::chrono::steady_clock::now();
    engine_.metrics().observe("mosaic_mxl_seconds", labels, std::chrono::duration<double>(done - began).count());
    engine_.metrics().observe("mosaic_mxl_copy_seconds", labels, std::chrono::duration<double>(copied - began).count());
    engine_.metrics().inc("mosaic_mxl_frames_total", labels);
    return true;
}

void MosaicMxlOutput::start()
{
    if (!thread_.joinable())
    {
        stop_ = false;
        thread_ = std::thread([this] { run(); });
    }
}

void MosaicMxlOutput::stop()
{
    stop_ = true;
    if (thread_.joinable())
    {
        thread_.join();
    }
}

void MosaicMxlOutput::writeOne(std::uint64_t taiNs)
{
    if (writeFromGpu(taiNs))
    {
        return;
    }
    auto const began = std::chrono::steady_clock::now();
    int const w = format_.width;
    int const h = format_.height;
    auto const luma = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    nv12_.resize(luma + luma / 2);
    if (!source_.copyTo(nv12_.data(), w, nv12_.data() + luma, w, false))
    {
        if (!failed_.exchange(true))
        {
            logWarn("mosaic_mxl_copy_failed", {{"mosaic", std::to_string(op_)}});
        }
        return;
    }
    failed_ = false;
    auto const copied = std::chrono::steady_clock::now();
    // Packed straight into the grain (SSSE3): ~3 ms for 3840x1800, where a picture of its own, packed per pixel with
    // clamps and then copied into the grain, took ~20 ms.
    auto const rowBytes = v210RowBytes(w);
    bool const written = bridge_.publishMosaicInPlace(op_, taiNs, [&](std::uint8_t* payload, std::size_t size) {
        int const rows = static_cast<int>(std::min<std::size_t>(static_cast<std::size_t>(h), size / rowBytes));
        nv12ToV210Rows(nv12_.data(), w, nv12_.data() + luma, w, w, 0, rows, payload);
    });
    if (written)
    {
        ++frames_;
    }
    Labels const labels{{"mosaic", std::to_string(op_)}};
    auto const done = std::chrono::steady_clock::now();
    engine_.metrics().observe("mosaic_mxl_seconds", labels, std::chrono::duration<double>(done - began).count());
    engine_.metrics().observe("mosaic_mxl_copy_seconds", labels, std::chrono::duration<double>(copied - began).count());
    engine_.metrics().inc("mosaic_mxl_frames_total", labels);
}

void MosaicMxlOutput::run()
{
    pthread_setname_np(pthread_self(), op_ == 0 ? "rp-mosaic-mxl" : ("rp-mxl-op" + std::to_string(op_)).c_str());
    // Below the playout and the recording, like the encoders it replaces.
    (void)setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 10);
    while (!stop_.load())
    {
        // Each mosaic grain once, at its time: the tiles drawn on the grains before are in the canvas.
        auto const now = taiNowNs();
        auto const next = nextGrain(last_, now, format_.rateNum, format_.rateDen);
        auto const at = indexToTimestamp(format_.rateNum, format_.rateDen, next);
        auto const wait = std::chrono::nanoseconds(at > now ? at - now : 0);
        // In short steps, so stop() does not wait a whole grain.
        auto const until = std::chrono::steady_clock::now() + wait;
        while (!stop_.load() && std::chrono::steady_clock::now() < until)
        {
            std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(until - std::chrono::steady_clock::now(), std::chrono::milliseconds(10)));
        }
        if (stop_.load())
        {
            break;
        }
        writeOne(at);
        last_ = next;
    }
}

std::uint64_t MosaicMxlOutput::nextGrain(std::uint64_t last, std::uint64_t nowNs, int rateNum, int rateDen)
{
    // The grain `nowNs` falls in, rounded down (timestampToIndex rounds to the nearest one).
    auto const current = static_cast<std::uint64_t>(static_cast<unsigned __int128>(nowNs) * static_cast<unsigned __int128>(rateNum) /
                                                    (static_cast<unsigned __int128>(1000000000) * static_cast<unsigned __int128>(rateDen)));
    // A fresh start, or more than a grain behind: the next grain boundary. Else the one after the last written, even
    // when its time has just passed (written at once, a little late, instead of skipped).
    if (last == 0 || current > last + 1)
    {
        return current + 1;
    }
    return last + 1;
}

PreviewStatus MosaicMxlOutput::status() const
{
    PreviewStatus status;
    status.state = failed_.load() ? "error" : frames_.load() > 0 ? "publishing" : "connecting";
    status.error = failed_.load() ? "the mosaic picture could not be copied" : "";
    status.encoder = "mxl";
    status.frames = frames_.load();
    return status;
}
} // namespace replay
