#pragma once

#include "app/composer.hpp"
#include "app/engine.hpp"
#include "media/mosaic.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace replay
{
// An operator's mosaic (SPECIFICATION.md §8.6, PREVIEW_OPERATOR_MOSAIC): the shared mosaic's layout and picture, its
// camera tiles at the operator's synced pick while the channel it follows is not live, so the operator's browser sees
// every camera in sync with that channel as one WebRTC stream (no JPEG per camera). While the channel is live the
// camera tiles are the shared mosaic's live ones.
//
// A thread of its own (nice +10, below the channels' playout) refreshes the synced tiles on the tile grid: the stored
// frame each camera shows at the operator's position (Engine::multiviewState). With a device (1.8.7-lm.21) the tile is
// composed in the mosaic's own device canvas: copied from the tile ring when the grain is still there (the recorder
// scaled it to the tile when it had it on the GPU: no decode at all), else the stored JPEG decoded with nvJPEG and
// area-scaled (gpuJpegToNv12, the kernel of the exports), at the lowest stream priority (nvJPEG still does much of the
// Huffman decoding on the calling CPU, about 6 ms for a 440 KB 1080 frame); a frame nvJPEG does not take (VMX) is
// decoded on the CPU and uploaded. Without one, each is decoded at the tile's width through the
// multiview's tile cache (shared with the composers) and converted to NV12 in host memory. The encoder's thread (or
// the MXL sender's) copies the shared canvas and pastes the synced tiles over it (copyTo); nobody waits for a decode.
class OperatorMosaic final : public PreviewSource
{
public:
    // `workers`: threads beside its own for the decodes (-1: on the GPU one, on the CPU a quarter of the CPUs, at most
    // 3). `device`: decode and compose the synced tiles on the GPU when a device canvas can be made (else on the CPU).
    // `ring` (with `device`): the recorded grains already scaled to the camera tile (Engine::setTileRing); a synced tile
    // it holds is copied from there instead of decoded.
    OperatorMosaic(Engine& engine, int op, PreviewMosaic const& shared, MultiviewTileCache& cache, int workers = -1, bool device = false,
        std::shared_ptr<GpuTileRing> ring = nullptr);
    ~OperatorMosaic() override;
    OperatorMosaic(OperatorMosaic const&) = delete;
    OperatorMosaic& operator=(OperatorMosaic const&) = delete;

    [[nodiscard]] int op() const { return op_; }
    [[nodiscard]] int width() const override { return shared_.width(); }
    [[nodiscard]] int height() const override { return shared_.height(); }
    [[nodiscard]] bool onDevice() const override { return shared_.onDevice(); }
    bool copyTo(std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma, int chromaPitch, bool deviceTarget) const override;

    // Starts the refresh thread (once).
    void start();
    // One refresh now, on the calling thread (start() calls it on the grid; tests call it directly).
    void refresh();
    // Whether the camera tiles show the synced pick (the followed channel is not live).
    [[nodiscard]] bool synced() const { return synced_.load(); }
    // Whether the synced tiles are decoded and composed on the GPU.
    [[nodiscard]] bool composedOnDevice() const { return device_ != nullptr; }
    // The stored frame camera tile `camera` shows (0: none yet), for tests.
    [[nodiscard]] std::uint64_t shownFrame(int camera) const;

private:
    struct Tile
    {
        MosaicTile rect;
        int camera = 0;
        std::uint64_t frameNs = 0; // 0: nothing drawn (the live tile shows)
        std::vector<std::uint8_t> nv12; // host only (on the GPU the tile is in device_)
    };
    void run();
    // How a synced tile was drawn on the GPU.
    enum class Source
    {
        Ring,   // copied from the tile ring
        Decode, // the stored JPEG decoded with nvJPEG
        Cpu     // decoded on the CPU and uploaded
    };
    // Draws stored frame `frameNs` of `camera` into `rect` of the device canvas: from the tile ring, else decoded on the
    // GPU, else on the CPU and uploaded; `source` tells which. False when there is no such frame or the device failed.
    bool drawOnDevice(MosaicTile const& rect, int camera, std::uint64_t frameNs, Source& source);

    Engine& engine_;
    int op_;
    PreviewMosaic const& shared_;
    MultiviewTileCache& cache_;
    std::uint64_t step_;
    std::vector<Tile> tiles_;
    // The synced tiles in device memory: an NV12 canvas of the layout's size (only the camera rectangles are drawn),
    // `pitch_` bytes a row. Null: on the CPU.
    std::uint8_t* device_ = nullptr;
    int pitch_ = 0;
    std::shared_ptr<GpuTileRing> ring_;
    mutable std::mutex mutex_;
    std::atomic<bool> synced_{false};
    std::unique_ptr<MultiviewWorkers> workers_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};
} // namespace replay
