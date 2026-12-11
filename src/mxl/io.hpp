#pragma once

#include "app/engine.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

namespace replay
{
// Whether a grain that left an MXL flow's history before the reader got to it was dropped.
// The reader waits when its next grain is not written yet. When that grain is gone a moment
// later, the writer started or resumed after it (it opened the flow before writing, or it
// restarted): the grain was never written and nothing was lost. A reader that fell behind its
// writer lost it, and so did one that slept longer than the history between two looks.
struct ReaderWait
{
    bool waiting = false;
    std::uint64_t sinceNs = 0;

    // The writer had not reached the reader's next grain at `nowNs`.
    void wait(std::uint64_t nowNs)
    {
        waiting = true;
        sinceNs = nowNs;
    }
    // The reader got a grain: it follows the writer again.
    void read() { waiting = false; }
    // `historyNs` is how long the flow keeps a grain (0 when unknown: every late grain counts).
    [[nodiscard]] bool lateIsDrop(std::uint64_t nowNs, std::uint64_t historyNs) const { return !waiting || nowNs - sinceNs >= historyNs; }
};

// Stall detection for one connected camera input (a video phase). A writer that stopped, a flow
// that was removed, and a fabrics mirror whose link is down all look the same to the reader: no
// new grain. When nothing was recorded for `timeoutNs` (REPLAY_INPUT_STALL_S) the input has
// stopped; the next recorded grain resumes it.
struct InputWatch
{
    std::uint64_t timeoutNs = 0;
    std::uint64_t lastNs = 0;  // the last recorded grain, or the connection
    std::uint64_t skipped = 0; // grains read but not recordable (invalid or incomplete) since lastNs
    bool stopped = false;

    explicit InputWatch(std::uint64_t timeout = 0)
        : timeoutNs(timeout)
    {
    }
    // The input is connected at `nowNs`: starts the clock once.
    void connect(std::uint64_t nowNs)
    {
        if (lastNs == 0)
        {
            lastNs = nowNs;
        }
    }
    // A grain was recorded at `nowNs`. Returns the gap when this resumes a stopped input, else 0.
    std::uint64_t recorded(std::uint64_t nowNs)
    {
        auto const gap = stopped && nowNs > lastNs ? nowNs - lastNs : 0;
        stopped = false;
        skipped = 0;
        lastNs = nowNs;
        return gap;
    }
    // Nothing was recorded at `nowNs`. True once, when the input stops.
    bool idle(std::uint64_t nowNs)
    {
        if (stopped || lastNs == 0 || nowNs < lastNs + timeoutNs)
        {
            return false;
        }
        stopped = true;
        return true;
    }
    // Why it stopped: the flow could not be opened, its grains could not be recorded, or none came.
    [[nodiscard]] char const* reason(bool open) const { return !open ? "flow_missing" : skipped != 0 ? "invalid_grains" : "no_grains"; }
};

// Stall detection for a camera's audio while its video records: the audio has stopped when `limit` video
// frames in a row (REPLAY_INPUT_STALL_S worth) were stored without their samples. Counted in video frames,
// so a pause of the video itself (InputWatch) is not taken for an audio stall.
struct AudioWatch
{
    std::uint64_t limit = 0;
    std::uint64_t missed = 0; // frames without audio since the last one with audio
    bool stopped = false;

    enum class Change
    {
        None,
        Stopped,
        Resumed
    };
    // One recorded video frame, with or without its audio. `gap` gets the frames before this one that had none.
    Change frame(bool audio, std::uint64_t* gap = nullptr)
    {
        if (audio)
        {
            bool const resumed = stopped;
            if (gap != nullptr)
            {
                *gap = missed;
            }
            stopped = false;
            missed = 0;
            return resumed ? Change::Resumed : Change::None;
        }
        ++missed;
        if (!stopped && limit > 0 && missed >= limit)
        {
            stopped = true;
            return Change::Stopped;
        }
        return Change::None;
    }
    // Not connected (or not 48 kHz): nothing to watch.
    void reset() { *this = AudioWatch{limit}; }
};

// How a camera's video flow is read, from its flow definition (flow_def.json) and the house format.
// MXL keeps an interlaced flow as fields (half the lines, at twice the declared rate). In an interlaced
// house (1.8.0) an `interlaced_tff` flow at the house frame rate is read as fields and woven: grains 2k
// and 2k+1 make frame k. Otherwise `unsupported` says why the flow is not recorded: `interlaced` (the
// house is progressive, or `interlaced_psf`), `interlaced_bff` (bottom field first is refused),
// `interlaced_rate` (another frame rate than the house's), and in an interlaced house `rate` (a
// progressive flow at another rate) and `raster` (another frame_width or frame_height). A definition
// that is not readable or has no interlace_mode is read as progressive; a missing rate or raster passes.
struct VideoInputMode
{
    bool interlaced = false;
    std::string unsupported;
};
[[nodiscard]] VideoInputMode videoInputMode(std::string const& flowDef, VideoFormat const& house);

class MxlBridge
{
public:
    explicit MxlBridge(Engine& engine);
    ~MxlBridge();
    void start();
    void stop();
    // Writes one channel's grain (video and ANC); channels may call it from their own threads.
    void publish(int channel, RenderedFrame const& frame, std::uint64_t taiNs);
    // Writes one channel's audio of grain `taiNs` (interleaved stereo), before its picture (1.8.7).
    void publishAudio(int channel, std::vector<float> const& audio, std::uint64_t taiNs);
    // Writes operator `op`'s multiview picture (v210, docs/plans/multiview.md §3) for grain `taiNs`, from its
    // composer's thread. Nothing for an operator without OP<n>_MULTIVIEW.
    void publishMultiview(int op, std::vector<std::uint8_t> const& v210, std::uint64_t taiNs);
    // Writes mosaic `op`'s picture (PREVIEW_MOSAIC_OUTPUT=mxl; 0 the shared mosaic, else that operator's; v210 at
    // PreviewPlan::mxlFormat) for the mosaic grain at `taiNs`. Nothing for a mosaic it has no flow for.
    void publishMosaic(int op, std::vector<std::uint8_t> const& v210, std::uint64_t taiNs);
    // The same, drawn straight into the grain (no picture of its own, no copy): `fill(payload, size)`, the payload
    // v210 at PreviewPlan::mxlFormat. False, `fill` not called, when there is no flow for the mosaic.
    bool publishMosaicInPlace(int op, std::uint64_t taiNs, std::function<void(std::uint8_t*, std::size_t)> const& fill);
    // Whether mosaic `op` is written from the GPU (REPLAY_GPU_FLOWS on, deviation 91): publishMosaicFromGpu.
    [[nodiscard]] bool mosaicOnGpu(int op) const;
    struct MosaicGpuWrite
    {
        bool flow = false; // there is such a mosaic
        bool copy = false; // its GPU copy got the grain
        bool host = false; // its host grain got the payload (else it went out marked invalid)
    };
    // Writes mosaic `op`'s grain at `taiNs` from the GPU: `pack(device)` packs the picture as v210 at
    // PreviewPlan::mxlFormat (v210RowBytes a row) at a device address and returns true once that is done. Into the GPU
    // copy's slot while the copy has readers; the host payload, downloaded from there (or packed into `scratch`, device
    // memory of a grain, and downloaded), only while a core reader reads the flow or a GPU reader fell back to it, or
    // when the copy failed. `pack` is called at most twice and never when nobody reads either.
    MosaicGpuWrite publishMosaicFromGpu(int op, std::uint64_t taiNs, std::function<bool(std::uint64_t)> const& pack, std::uint64_t scratch);
    [[nodiscard]] bool active() const { return active_; }

private:
    // One thread per camera phase: each records (encodes) its own grains, so cameras
    // no longer wait for each other.
    void readInput(int camera, int phase);
    Engine& engine_;
    std::atomic<bool> run_{false};
    std::atomic<bool> active_{false};
    // REPLAY_GPU_FLOWS is auto and the process can run GPU flows (set by start).
    bool gpuFlows_ = false;
    std::vector<std::thread> threads_;
    struct Impl;
    Impl* impl_ = nullptr;
};
} // namespace replay
