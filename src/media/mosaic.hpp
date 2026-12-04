#pragma once

#include "media/frame.hpp"

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

namespace replay
{
// One picture of the preview mosaic (SPECIFICATION.md §8.6): a channel output or a camera input.
struct MosaicTile
{
    std::string id;   // "ch1", "cam2"
    std::string kind; // "channel" or "camera"
    int index = 1;
    std::string label;
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

struct MosaicLayout
{
    int width = 0;
    int height = 0;
    // The channels first, then the cameras: tile `channel - 1`, tile `channels + camera - 1`.
    std::vector<MosaicTile> tiles;
};

// Channels at 640×360 (three a row), then cameras at 480×270 (four a row); the canvas is as wide as
// its widest row. A canvas taller than 1080 lines is scaled down to fit 1920×1080. `scale` (1 or 2,
// PREVIEW_MOSAIC_SCALE) multiplies every tile and that bound: 2 gives channels at 1280×720 and
// cameras at 960×540 within 3840×2160. Every edge is even (NV12 has one chroma sample per 2×2 pixels).
MosaicLayout mosaicLayout(std::vector<std::string> const& channels, std::vector<std::string> const& cameras, int scale = 1);

// Point-samples a picture to a w×h NV12 tile: w×h luma bytes, then h/2 rows of w interleaved CbCr bytes.
void v210ToNv12(std::uint8_t const* v210, int width, int height, int w, int h, std::uint8_t* nv12);
void frameToNv12(Frame10 const& frame, int w, int h, std::uint8_t* nv12);
// An NV12 picture (8 bit, 4:2:0) into v210 (10 bit, 4:2:2; v210RowBytes(width) a row, the padding zero): each chroma row
// serves its two lines, the samples shifted to 10 bits. For the mosaics as MXL senders (PREVIEW_MOSAIC_OUTPUT=mxl).
void nv12ToV210(std::uint8_t const* luma, int lumaPitch, std::uint8_t const* chroma, int chromaPitch, int width, int height, std::uint8_t* v210);
// Rows [rowBegin, rowEnd) of the same: SSSE3 when the CPU has it and `simd` (tests compare it with the scalar code).
void nv12ToV210Rows(std::uint8_t const* luma, int lumaPitch, std::uint8_t const* chroma, int chromaPitch, int width, int rowBegin, int rowEnd,
                    std::uint8_t* v210, bool simd = true);
// A whole 4:2:2 picture into NV12 planes of the same size (even width and height): luma 10 to 8 bits, each chroma
// sample the average of its two lines.
void frameToNv12Planes(Frame10 const& frame, std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma, int chromaPitch);

// A picture the WebRTC preview encodes (PreviewPublisher): the mosaic, or an operator's multiview scaled down.
class PreviewSource
{
public:
    virtual ~PreviewSource() = default;
    // Even edges.
    [[nodiscard]] virtual int width() const = 0;
    [[nodiscard]] virtual int height() const = 0;
    // The picture is in device memory (NVENC can read it there).
    [[nodiscard]] virtual bool onDevice() const = 0;
    // The current picture into NV12 planes: host memory, or device memory when `deviceTarget` (onDevice() only).
    // Called on the encoder's thread only.
    virtual bool copyTo(std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma, int chromaPitch, bool deviceTarget) const = 0;
};

// The mosaic's NV12 canvas: in device memory when a CUDA device is visible, else in host memory.
// Each tile has one writer (its channel's playout thread, its camera's reader thread); the encoder
// copies the whole canvas. Nobody waits for anybody: a tile may show parts of two pictures for one
// encoded frame.
class PreviewMosaic final : public PreviewSource
{
public:
    PreviewMosaic(MosaicLayout layout, bool device);
    ~PreviewMosaic() override;
    PreviewMosaic(PreviewMosaic const&) = delete;
    PreviewMosaic& operator=(PreviewMosaic const&) = delete;

    [[nodiscard]] MosaicLayout const& layout() const { return layout_; }
    [[nodiscard]] int width() const override { return layout_.width; }
    [[nodiscard]] int height() const override { return layout_.height; }
    [[nodiscard]] bool onDevice() const override { return device_ != nullptr; }
    // A picture in host memory into tile `tile`, point-sampled on the CPU.
    void drawV210(int tile, std::uint8_t const* v210, int width, int height);
    // The same, converted on the mosaic's own thread (started with the first call): only the rows the tile samples are
    // copied here. For the channels' playout threads, which must not wait for a conversion (on the CPU about 9 ms
    // for a 1280x720 tile before the column tables, every second grain). A newer picture replaces one not yet drawn.
    void drawV210Later(int tile, std::uint8_t const* v210, int width, int height);
    void drawFrame(int tile, Frame10 const& frame);
    // The picture the calling thread last moved through the GPU (gpuEncodeV210, gpuRenderFromJpeg),
    // scaled on the GPU. False without a device canvas or such a picture.
    bool drawGpuPicture(int tile);
    // The whole canvas into NV12 planes: host memory, or device memory when `deviceTarget` (device canvas only).
    bool copyTo(std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma, int chromaPitch, bool deviceTarget) const override;

private:
    // A tile-sized NV12 picture from the host.
    void put(MosaicTile const& tile, std::uint8_t const* nv12);
    void drawLater();

    // drawV210Later: per tile, its sampled rows (one row of the tile each) waiting for the thread.
    struct LaterTile
    {
        std::vector<std::uint8_t> rows;
        int width = 0;
        bool ready = false;
    };

    MosaicLayout layout_;
    std::uint8_t* device_ = nullptr;
    int pitch_ = 0;
    mutable std::mutex mutex_;
    std::vector<std::uint8_t> host_;
    std::mutex laterMutex_;
    std::condition_variable laterWake_;
    std::vector<LaterTile> later_;
    bool laterStop_ = false;
    std::thread laterThread_;
};
} // namespace replay
