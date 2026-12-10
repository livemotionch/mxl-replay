#include "flow/cuda_flow.hpp"

#include <atomic>

namespace replay
{
namespace
{
std::atomic<bool> gpuOff{false};
} // namespace

void setReplayGpuOff(bool off)
{
    gpuOff.store(off);
}

bool replayGpuOff()
{
    return gpuOff.load();
}

bool cudaFlowAvailable()
{
#if defined(REPLAY_WITH_CUDA)
    return cudaFlowDeviceCount() > 0;
#else
    return false;
#endif
}

char const* jpegRuntimeBackend()
{
#if defined(REPLAY_WITH_NVJPEG)
    if (cudaFlowAvailable())
    {
        return "nvjpeg";
    }
#endif
    return "libjpeg-turbo";
}

#if !defined(REPLAY_WITH_CUDA)
int cudaFlowDeviceCount()
{
    return 0;
}

bool gpuPrepareThread(GpuPriority)
{
    return false;
}

std::shared_ptr<GpuFlow const> gpuComputeFlow(std::uint8_t const*, std::size_t, std::string const&, std::uint8_t const*, std::size_t, std::string const&,
    OperatingPoint const&, int, int, double&)
{
    return nullptr;
}

struct GpuPictures
{
};

std::shared_ptr<GpuPictures> gpuPicturesCreate(int)
{
    return nullptr;
}

bool gpuDecodePicture(GpuPictures&, int, std::uint8_t const*, std::size_t, int, int)
{
    return false;
}

bool gpuRenderFromJpeg(std::uint8_t const*, std::size_t, std::string const&, std::uint8_t const*, std::size_t, std::string const&, float, GpuFlow const*, int, int,
    GpuPicture&, GpuAhead*)
{
    return false;
}

std::vector<std::uint8_t> gpuEncodeV210(std::uint8_t const*, int, int, int, int, bool)
{
    return {};
}

std::vector<std::uint8_t> gpuEncodeFrame10(Frame10 const&, int)
{
    return {};
}

std::vector<std::uint8_t> gpuEncodeLast(int)
{
    return {};
}

void gpuReleaseHostMemory()
{
}

std::uint8_t* gpuCanvasCreate(int, int, int&)
{
    return nullptr;
}

void gpuCanvasDestroy(std::uint8_t*)
{
}

bool gpuCanvasDrawLast(std::uint8_t*, int, int, int, int, int, int)
{
    return false;
}

bool gpuCopyRows(void*, std::size_t, void const*, std::size_t, std::size_t, std::size_t)
{
    return false;
}

bool gpuV210ToNv12(std::uint8_t const*, int, int, std::uint8_t*, int, std::uint8_t*, int, int, int)
{
    return false;
}

bool gpuJpegToNv12(std::uint8_t const*, std::size_t, std::uint8_t*, int, std::uint8_t*, int, int, int)
{
    return false;
}

struct GpuTileRing
{
};

std::shared_ptr<GpuTileRing> gpuTileRingCreate(int, int, int, int)
{
    return nullptr;
}

bool gpuTileRingPut(GpuTileRing&, int, std::uint64_t)
{
    return false;
}

bool gpuTileRingGet(GpuTileRing&, int, std::uint64_t, std::uint64_t, std::uint8_t*, int, std::uint8_t*, int)
{
    return false;
}

int gpuTileRingWidth(GpuTileRing const&)
{
    return 0;
}

int gpuTileRingHeight(GpuTileRing const&)
{
    return 0;
}

void* gpuContext()
{
    return nullptr;
}

bool gpuDeviceUuid(std::uint8_t*)
{
    return false;
}

int gpuWriteDeviceGrain(std::uint64_t, std::uint8_t const*, std::size_t, std::uint64_t)
{
    return 0;
}

bool gpuUnpackV210Device(std::uint64_t, int, int, int)
{
    return false;
}

void gpuWarmRecorder(int, int, int)
{
}

std::vector<std::uint8_t> gpuDownloadLast()
{
    return {};
}

struct GpuHostPins
{
};

std::shared_ptr<GpuHostPins> gpuPinHost(std::vector<std::pair<void const*, std::size_t>>)
{
    return nullptr;
}

void gpuUnpinHost(std::shared_ptr<GpuHostPins>& pins)
{
    pins.reset();
}

std::size_t gpuPinnedCount(GpuHostPins const&)
{
    return 0;
}

EncodeBenchmark gpuEncodeBenchmark(int, int, int, int, int)
{
    return {};
}

bool nvofAvailable()
{
    return false;
}

int nvofGridSize()
{
    return 0;
}
#endif

bool ofaAvailable()
{
#if defined(REPLAY_WITH_VULKAN)
    return ofaProbe();
#else
    return false;
#endif
}

char const* activeFlowModuleName()
{
    if (ofaAvailable())
    {
        return "ofa";
    }
    if (cudaFlowAvailable())
    {
        return "dis-cuda";
    }
    return "dis-cpu";
}
} // namespace replay
