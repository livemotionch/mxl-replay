#pragma once

#include "media/mosaic.hpp"
#include "ops/preview.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace replay
{
// The WebRTC preview's encoder (SPECIFICATION.md §8.6). Its own thread copies a picture source (the mosaic,
// or an operator's multiview, §8.9) at the source's rate, encodes it once as H.264 (NVENC on a device canvas;
// libx264 for a host picture, or when NVENC cannot be opened, which is logged) and publishes it over RTSP/TCP
// to MediaMTX, which serves WHEP and HLS. Drawing threads never wait for it. Adapted from mxl-multiviewer 1.4.0 (src/media/publisher.cpp) and the
// FlowXer engine prototype (engine/src/engine/encoder.cpp), both by the same author.
class PreviewPublisher
{
public:
    struct Options
    {
        // false: a picture every period on this thread's own clock (the mosaic, whose tiles are drawn by their
        // own threads). true: a picture when picture() says a new one is ready (latest wins: one that arrives
        // while the last is still encoded replaces nothing but the notice), and the last one again after 500 ms
        // without one.
        bool driven = false;
        std::string threadName = "rp-preview";
        // The thread's (and its encoder threads') CPU priority: 0 as the process, 10 below the channels' playout.
        int nice = 0;
        // The encoder's threads (0: FFmpeg's choice).
        int threads = 0;
        // CBR target and maximum, bits per second (PREVIEW_BITRATE_KBPS, PREVIEW_MULTIVIEW_BITRATE_KBPS).
        std::int64_t bitrate = 5'000'000;
        // REPLAY_PREVIEW_ENCODER: auto (NVENC when the picture is on the GPU, else x264), nvenc (as auto, but a
        // fallback to x264 is a warning), x264 (never NVENC).
        std::string encoder = "auto";
    };
    // `fpsNum / fpsDen`: pictures per second. `url`: rtsp://host:port/path. The source outlives the publisher.
    PreviewPublisher(PreviewSource const& source, std::string url, int fpsNum, int fpsDen, Options options);
    PreviewPublisher(PreviewSource const& source, std::string url, int fpsNum, int fpsDen)
        : PreviewPublisher(source, std::move(url), fpsNum, fpsDen, Options{})
    {
    }
    ~PreviewPublisher();
    PreviewPublisher(PreviewPublisher const&) = delete;
    PreviewPublisher& operator=(PreviewPublisher const&) = delete;

    // `observe` gets the seconds this thread spent on each published picture (copy, encode, send).
    void start(std::function<void(double)> observe);
    void stop();
    // Driven mode: a new picture of the source is ready, for time `taiNs` (its timestamp). Never waits for the
    // encoder (a short lock).
    void picture(std::uint64_t taiNs);
    [[nodiscard]] PreviewStatus status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace replay
