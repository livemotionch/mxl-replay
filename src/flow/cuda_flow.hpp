#pragma once

#include "flow/dis.hpp"
#include "media/frame.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace replay
{
// True when a CUDA device is visible to this process. A missing driver returns 0
// and the process keeps running (repeat / blend / libjpeg).
[[nodiscard]] int cudaFlowDeviceCount();
[[nodiscard]] bool cudaFlowAvailable();
// REPLAY_GPU=rife: this process uses no GPU (recording, playout, multiviews, previews and exports on the CPU; the
// device count reads 0), only the RIFE helper does. Set at start, before the first CUDA use.
void setReplayGpuOff(bool off);
[[nodiscard]] bool replayGpuOff();
[[nodiscard]] bool ofaProbe();
[[nodiscard]] bool ofaAvailable();
// NVIDIA Optical Flow (libnvidia-opticalflow from the driver, CUDA interface): true when the library
// loads and a session can be created on this device. Checked once.
[[nodiscard]] bool nvofAvailable();
// The NVOF session's output grid (1, 2 or 4; REPLAY_NVOF_GRID, else the finest the GPU offers) and
// perf level ("slow", "medium", "fast"; REPLAY_NVOF_PERF, default slow): for the status.
[[nodiscard]] int nvofGridSize();
[[nodiscard]] char const* activeFlowModuleName();

// "nvjpeg" when this binary was linked with nvJPEG and a device is visible.
// Otherwise "libjpeg-turbo" (clip playback without a GPU).
[[nodiscard]] char const* jpegRuntimeBackend();

struct GpuPicture
{
    std::vector<std::uint8_t> v210;
    // Names the packed picture the rendering thread keeps in device memory until its next GPU picture (0: none):
    // gpuWriteDeviceGrain copies it from there instead of uploading `v210` (REPLAY_GPU_FLOWS).
    std::uint64_t serial = 0;
};

// The priority of a thread's GPU stream: playout above the recording (every other thread) above flows
// computed ahead, which share the lowest with the preview copies.
enum class GpuPriority
{
    Flow,
    Record,
    Playout
};

// Creates the calling thread's GPU state (its stream at `priority`, nvJPEG) unless it has one: playout
// threads and flow workers call it first. Other threads get theirs, at Record, on their first GPU call.
bool gpuPrepareThread(GpuPriority priority);

// The optical flow of a source pair in device memory (opaque).
struct GpuFlow;

// Decodes A and B (unless the thread holds them from its last call) and computes their flow on the calling
// thread's stream; returns when it is done, null when there is no device or nvJPEG rejects a bitstream.
// `gpuSeconds` is the stream's time for the flow. The flow is freed on the stream of the thread that drops
// the last reference, after that thread's work with it is done.
[[nodiscard]] std::shared_ptr<GpuFlow const> gpuComputeFlow(std::uint8_t const* jpegA, std::size_t sizeA, std::string const& keyA, std::uint8_t const* jpegB,
    std::size_t sizeB, std::string const& keyB, OperatingPoint const& op, int width, int height, double& gpuSeconds);

// Device pictures a channel's next grains show, decoded ahead on a worker (DecodeAhead, SPECIFICATION.md §5.1;
// opaque).
struct GpuPictures;
[[nodiscard]] std::shared_ptr<GpuPictures> gpuPicturesCreate(int count);
// Decodes a JPEG into picture `index` on the calling thread's stream and returns when it is done (the worker).
// False when there is no device, nvJPEG rejects the bitstream, or it is not width × height.
bool gpuDecodePicture(GpuPictures& pictures, int index, std::uint8_t const* jpeg, std::size_t size, int width, int height);

// What gpuRenderFromJpeg asks for a frame (0: A, 1: B) it does not hold from its last call: the index of its
// picture decoded ahead, held until give(); -1 decodes it on the calling thread.
class GpuAhead
{
public:
    GpuPictures* pictures = nullptr;
    virtual int take(int frame) = 0;
    virtual void give(int index) = 0;

protected:
    ~GpuAhead() = default;
};

// Decode JPEG bitstreams on the device, blend there (interpolate with `flow` when it is given),
// pack v210 there, and download only the packed grain (UI previews are made from it on request).
// Returns false when there is no device or nvJPEG rejects the bitstream; the
// caller then uses the CPU path.
// keyA and keyB name the source frames (camera and time): a frame still decoded on the
// device from the previous call is not decoded again, and one `ahead` has is copied from there.
bool gpuRenderFromJpeg(std::uint8_t const* jpegA, std::size_t sizeA, std::string const& keyA, std::uint8_t const* jpegB, std::size_t sizeB, std::string const& keyB,
    float phase, GpuFlow const* flow, int width, int height, GpuPicture& out, GpuAhead* ahead = nullptr);

// One upload of a packed v210 grain, nvJPEG 4:2:2 encode, one download of the bitstream.
// Every GPU function here works on the calling thread's own stream and nvJPEG state,
// so recorder inputs and playout channels run in parallel. An MXL grain passed here is
// page-locked on first use (direct DMA); with `lockHost` false it is not (a recorder input's grains are locked when
// its reader opens, gpuPinHost, never on its media thread: cudaHostRegister took 4–12 ms a grain there).
[[nodiscard]] std::vector<std::uint8_t> gpuEncodeV210(std::uint8_t const* packed, int width, int height, int rowBytes, int quality, bool lockHost = true);

// JPEG of the picture the calling thread last rendered or decoded on the device (gpuRenderFromJpeg), without
// a copy to the host and back (clip renders). Empty when there is none or the encode fails.
[[nodiscard]] std::vector<std::uint8_t> gpuEncodeLast(int quality);

// Unlock the MXL grain memory the calling thread passed to gpuEncodeV210. Call it
// before releasing that MXL reader.
void gpuReleaseHostMemory();

// One upload of 10-bit planes that are already on the host (tests, uploads, phased assembly).
[[nodiscard]] std::vector<std::uint8_t> gpuEncodeFrame10(Frame10 const& frame, int quality);

// The preview mosaic's NV12 canvas in device memory (SPECIFICATION.md §8.6): `height` luma rows, then
// height/2 rows of interleaved CbCr, `pitch` bytes apart; black. Null without a device.
[[nodiscard]] std::uint8_t* gpuCanvasCreate(int width, int height, int& pitch);
void gpuCanvasDestroy(std::uint8_t* canvas);
// Scales the picture the calling thread last moved through the GPU (gpuEncodeV210, gpuEncodeFrame10,
// gpuRenderFromJpeg) into the canvas rectangle x, y, w, h (even values), area-averaged, on the
// thread's stream. False when the thread has no such picture.
bool gpuCanvasDrawLast(std::uint8_t* canvas, int pitch, int height, int x, int y, int w, int h);
// A packed v210 picture in host memory, scaled (area-averaged) and converted on the GPU into NV12 planes in device
// memory of dstWidth × dstHeight (even): an operator multiview for NVENC. Returns when done; false without a device.
bool gpuV210ToNv12(std::uint8_t const* v210, int width, int height, std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma, int chromaPitch,
    int dstWidth, int dstHeight);
// A stored JPEG decoded on the GPU and converted into NV12 planes in device memory of width × height (scaled when
// the picture has another size): a clip export's frame for NVENC, an operator mosaic's tile (the planes a rectangle of
// its canvas). Returns when done; false without a device.
bool gpuJpegToNv12(std::uint8_t const* jpeg, std::size_t size, std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma, int chromaPitch, int width,
    int height);
// The operators' mosaics' tile ring (PREVIEW_OPERATOR_MOSAIC_RING_MB, 1.8.7-lm.21; opaque): per camera `slots` NV12
// pictures of width × height (even) in device memory, the newest recorded grains scaled to the mosaic's camera tile.
// Null without a device or when the memory cannot be had.
struct GpuTileRing;
[[nodiscard]] std::shared_ptr<GpuTileRing> gpuTileRingCreate(int cameras, int slots, int width, int height);
// The recorder's thread, after it moved grain `frameNs` of camera `camera` (0-based) through the GPU: the picture it
// holds there (gpuEncodeV210, gpuUnpackV210Device) is area-scaled into the camera's oldest slot, queued on the thread's
// stream (no wait). A slot being read is not overwritten (the grain is then not in the ring). False when not put.
bool gpuTileRingPut(GpuTileRing& ring, int camera, std::uint64_t frameNs);
// The ring's grain of camera `camera` nearest `frameNs`, at most `toleranceNs` away (the ring holds the grains on the
// mosaic grid: one grain at 50p), into NV12 planes in device memory (width × height), on the calling thread's stream
// once the slot is written; returns when copied. False when the ring holds none.
bool gpuTileRingGet(GpuTileRing& ring, int camera, std::uint64_t frameNs, std::uint64_t toleranceNs, std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma,
    int chromaPitch);
[[nodiscard]] int gpuTileRingWidth(GpuTileRing const& ring);
[[nodiscard]] int gpuTileRingHeight(GpuTileRing const& ring);
// `rows` rows of `bytes` from `src` to `dst`, each in host or device memory. Returns when copied.
bool gpuCopyRows(void* dst, std::size_t dstPitch, void const* src, std::size_t srcPitch, std::size_t bytes, std::size_t rows);
// GPU flows (REPLAY_GPU_FLOWS, IMPLEMENTATION_PLAN.md 81): the UUID of the device this process works on (the
// runtime's device 0), with its primary context made current on the calling thread. False without a device.
bool gpuDeviceUuid(std::uint8_t uuid[16]);
// Writes one grain of `bytes` into device memory at `device` (a slot of a GPU copy) on the calling thread's stream
// and returns when it is there: the picture `serial` names when the calling thread still holds it packed on the
// device (a device-to-device copy), else `host` uploaded. 0: failed, 1: copied on the device, 2: uploaded.
int gpuWriteDeviceGrain(std::uint64_t device, std::uint8_t const* host, std::size_t bytes, std::uint64_t serial);
// Unpacks a packed v210 grain that is already in device memory (a slot of an input's GPU copy) into the calling thread's
// picture on its stream and returns when that is done: the slot's only read. The recorder then checks that the slot
// still held the grain, and only then encodes the picture (gpuEncodeLast): an overwritten slot costs no encode.
// False on failure.
bool gpuUnpackV210Device(std::uint64_t device, int width, int height, int rowBytes);
// A recorder thread's GPU state made before it reads its first grain (its stream at Record priority, nvJPEG and its
// buffers at the picture's size, the upload buffer): the first encode otherwise took hundreds of milliseconds, and the
// input started that far behind (grains lost at every start).
void gpuWarmRecorder(int width, int height, int quality);
// The picture the calling thread last unpacked, decoded or rendered, packed and downloaded as v210 (empty without one):
// a preview tile sampled on the CPU for a grain recorded from a GPU copy.
[[nodiscard]] std::vector<std::uint8_t> gpuDownloadLast();

// Page-locks host memory (an MXL reader's grains) on a thread of its own, so the uploads from it are direct DMA and
// no media thread pays for cudaHostRegister. Opaque; gpuUnpinHost stops it (waiting for a registration under way) and
// unlocks what it locked. Call that after the last copy from the memory completed (gpuReleaseHostMemory on the
// thread that copied) and before the memory is unmapped.
struct GpuHostPins;
[[nodiscard]] std::shared_ptr<GpuHostPins> gpuPinHost(std::vector<std::pair<void const*, std::size_t>> ranges);
void gpuUnpinHost(std::shared_ptr<GpuHostPins>& pins);
// Ranges locked so far (for the logs).
[[nodiscard]] std::size_t gpuPinnedCount(GpuHostPins const& pins);

// The recording budget (IMPLEMENTATION_PLAN.md 83): `perThread` grains of a synthetic width × height v210 picture
// (gradients and noise, about as costly as a camera's) unpacked and encoded at `quality`, first on one thread alone
// (msPerGrain), then on `threads` threads at once (grainsPerSecond). Takes about a quarter of a second; zeros without a
// device.
struct EncodeBenchmark
{
    double msPerGrain = 0;
    double grainsPerSecond = 0;
    int threads = 0;
};
[[nodiscard]] EncodeBenchmark gpuEncodeBenchmark(int width, int height, int quality, int threads, int perThread);

// The CUDA context this process works in (the runtime's primary context), made current on the
// calling thread: NVENC encodes the canvas there. Null without a device.
[[nodiscard]] void* gpuContext();
} // namespace replay
