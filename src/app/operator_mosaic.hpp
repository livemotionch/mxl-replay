#pragma once

#include "app/composer.hpp"
#include "app/engine.hpp"
#include "media/mosaic.hpp"

#include <atomic>
#include <cstdint>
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
// frame each camera shows at the operator's position (Engine::multiviewState), decoded at the tile's width through the
// multiview's tile cache (shared with the composers) and converted to NV12. The encoder's thread copies the shared canvas
// and pastes the synced tiles over it (copyTo); nobody waits for a decode.
class OperatorMosaic final : public PreviewSource
{
public:
    // `workers`: threads beside its own for the decodes (-1: a quarter of the CPUs, at most 3).
    OperatorMosaic(Engine& engine, int op, PreviewMosaic const& shared, MultiviewTileCache& cache, int workers = -1);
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
    // The stored frame camera tile `camera` shows (0: none yet), for tests.
    [[nodiscard]] std::uint64_t shownFrame(int camera) const;

private:
    struct Tile
    {
        MosaicTile rect;
        int camera = 0;
        std::uint64_t frameNs = 0; // 0: nothing drawn (the live tile shows)
        std::vector<std::uint8_t> nv12;
    };
    void run();

    Engine& engine_;
    int op_;
    PreviewMosaic const& shared_;
    MultiviewTileCache& cache_;
    std::uint64_t step_;
    std::vector<Tile> tiles_;
    mutable std::mutex mutex_;
    std::atomic<bool> synced_{false};
    std::unique_ptr<MultiviewWorkers> workers_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};
} // namespace replay
