// SPDX-License-Identifier: GPL-3.0-or-later
// CUDA / nvJPEG path for mxl-replay.
// Copyright (C) 2018 Steinar H. Gunderson (Futatabi / Nageru algorithm)
// Copyright (C) 2026 the mxl-replay authors
//
// Host traffic is the compressed JPEG (nvJPEG copies the bitstream) and the
// finished v210 grain. Search, densify, variational refinement, blend and
// v210 pack stay in device memory. Flow pairs are cached on the device.

#include "flow/cuda_flow.hpp"

#include "media/v210.hpp"

#include <nvjpeg.h>

#include "nvOpticalFlowCuda.h"

#include <dlfcn.h>

#include <cuda.h>
#include <cuda_runtime.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace replay
{
namespace
{
constexpr int kMaxPatch = 16;

struct DevPlanes
{
    std::uint8_t* y = nullptr;
    std::uint8_t* cb = nullptr;
    std::uint8_t* cr = nullptr;
    int width = 0;
    int height = 0;
    int pitchY = 0;
    int pitchC = 0;
};

struct DevFlow
{
    float* u = nullptr;
    float* v = nullptr;
    int width = 0;
    int height = 0;
};

// Device or page-locked host memory that is kept and only grows.
struct Buffer
{
    void* ptr = nullptr;
    std::size_t cap = 0;
    bool host = false;

    Buffer() = default;
    Buffer(Buffer const&) = delete;
    Buffer& operator=(Buffer const&) = delete;

    ~Buffer()
    {
        release();
    }

    void* ensure(std::size_t bytes, bool pinnedHost)
    {
        if (ptr != nullptr && bytes <= cap && host == pinnedHost)
        {
            return ptr;
        }
        release();
        if ((pinnedHost ? cudaMallocHost(&ptr, bytes) : cudaMalloc(&ptr, bytes)) != cudaSuccess)
        {
            ptr = nullptr;
            return nullptr;
        }
        cap = bytes;
        host = pinnedHost;
        return ptr;
    }

    void release()
    {
        if (ptr != nullptr)
        {
            host ? cudaFreeHost(ptr) : cudaFree(ptr);
        }
        ptr = nullptr;
        cap = 0;
    }
};

void releasePlanes(DevPlanes& planes)
{
    cudaFree(planes.y);
    cudaFree(planes.cb);
    cudaFree(planes.cr);
    planes = {};
}

// One per thread (recorder input, playout channel, flow worker): its own nvJPEG states, stream and
// buffers, so cameras and channels run in parallel instead of behind one mutex.
struct Nv
{
    nvjpegHandle_t handle{};
    nvjpegJpegState_t decoder{};
    nvjpegEncoderState_t encoder{};
    nvjpegEncoderParams_t params{};
    // The decoder with Huffman decoding on the GPU (1.8.3): nvjpegDecode does the Huffman decoding on the
    // calling thread's CPU, about 20 ms for a detailed 1.7 MB 1080 frame, 9 ms here. Bit-identical output.
    // `gpuHuffman` false: not available, nvjpegDecode is used.
    struct
    {
        nvjpegHandle_t handle{};
        nvjpegJpegDecoder_t decoder{};
        nvjpegJpegState_t state{};
        nvjpegBufferPinned_t pinned{};
        nvjpegBufferDevice_t device{};
        nvjpegJpegStream_t stream{};
        nvjpegDecodeParams_t params{};
    } gpuDecode;
    bool gpuHuffman = false;
    cudaStream_t stream{};
    bool ready = false;
    DevPlanes slots[3];
    // Which source frame slots[0] and slots[1] hold: consecutive output frames reuse
    // the same pair (slow motion) or one of it, so it is not decoded again.
    std::string slotKey[2];
    // The picture this thread last unpacked, decoded or rendered (one of slots): the preview mosaic
    // draws its tile from it.
    DevPlanes const* last = nullptr;
    Buffer packed;
    Buffer pinned;
    // The picture downloadV210 left in `packed` (its bytes), named by a number unique in the process; 0 once
    // `packed` holds something else. A GPU flow's slot is copied from there (gpuWriteDeviceGrain).
    std::uint64_t packedSerial = 0;
    std::size_t packedBytes = 0;
    // Page-locked staging of a grain uploaded into a GPU flow's slot.
    Buffer upload;

    Nv() = default;
    Nv(Nv const&) = delete;
    Nv& operator=(Nv const&) = delete;

    ~Nv()
    {
        if (!ready)
        {
            return;
        }
        cudaStreamSynchronize(stream);
        for (auto& slot : slots)
        {
            releasePlanes(slot);
        }
        nvjpegEncoderParamsDestroy(params);
        nvjpegEncoderStateDestroy(encoder);
        nvjpegJpegStateDestroy(decoder);
        nvjpegDestroy(handle);
        destroyGpuDecode();
        cudaStreamDestroy(stream);
    }

    // Each part only if it was created (a failed setup leaves the rest null).
    void destroyGpuDecode()
    {
        auto& d = gpuDecode;
        if (d.params != nullptr)
        {
            nvjpegDecodeParamsDestroy(d.params);
        }
        if (d.stream != nullptr)
        {
            nvjpegJpegStreamDestroy(d.stream);
        }
        if (d.state != nullptr)
        {
            nvjpegJpegStateDestroy(d.state);
        }
        if (d.device != nullptr)
        {
            nvjpegBufferDeviceDestroy(d.device);
        }
        if (d.pinned != nullptr)
        {
            nvjpegBufferPinnedDestroy(d.pinned);
        }
        if (d.decoder != nullptr)
        {
            nvjpegDecoderDestroy(d.decoder);
        }
        if (d.handle != nullptr)
        {
            nvjpegDestroy(d.handle);
        }
        d = {};
    }
};

Nv& nv()
{
    thread_local Nv state;
    return state;
}

std::atomic<std::uint64_t> packedSerials{0};

// Stream-ordered allocations from the device's caching pool. cudaFree waits for the
// whole device, so per-frame cudaMalloc/cudaFree serialised every channel and camera.
template <typename T>
bool devAlloc(T*& ptr, std::size_t bytes)
{
    void* raw = nullptr;
    if (cudaMallocAsync(&raw, bytes, nv().stream) != cudaSuccess)
    {
        ptr = nullptr;
        return false;
    }
    ptr = static_cast<T*>(raw);
    return true;
}

void devFree(void* ptr)
{
    if (ptr != nullptr)
    {
        cudaFreeAsync(ptr, nv().stream);
    }
}

// MXL grain memory this thread page-locked: the upload is then a direct DMA. Each
// grain is its own mapping that lives as long as the reader, so it is locked once.
struct HostMemory
{
    std::map<void const*, std::size_t> locked;
    std::map<void const*, bool> other;

    HostMemory() = default;
    HostMemory(HostMemory const&) = delete;
    HostMemory& operator=(HostMemory const&) = delete;

    ~HostMemory()
    {
        release();
    }

    // True when `ptr` is locked (by this thread or another); false when it cannot be.
    bool ensure(void const* ptr, std::size_t bytes)
    {
        auto const it = locked.find(ptr);
        if (it != locked.end() && it->second >= bytes)
        {
            return true;
        }
        auto const seen = other.find(ptr);
        if (seen != other.end())
        {
            return seen->second;
        }
        if (it != locked.end())
        {
            cudaHostUnregister(const_cast<void*>(ptr));
            locked.erase(it);
        }
        static int const readOnly = [] {
            int value = 0;
            if (cudaDeviceGetAttribute(&value, cudaDevAttrHostRegisterReadOnlySupported, 0) != cudaSuccess)
            {
                cudaGetLastError();
                return 0;
            }
            return value;
        }();
        unsigned const flags = cudaHostRegisterPortable | (readOnly != 0 ? cudaHostRegisterReadOnly : 0u);
        cudaError_t const err = cudaHostRegister(const_cast<void*>(ptr), bytes, flags);
        if (err == cudaSuccess)
        {
            locked.emplace(ptr, bytes);
            return true;
        }
        cudaGetLastError();
        other.emplace(ptr, err == cudaErrorHostMemoryAlreadyRegistered);
        return err == cudaErrorHostMemoryAlreadyRegistered;
    }

    void release()
    {
        for (auto const& entry : locked)
        {
            cudaHostUnregister(const_cast<void*>(entry.first));
        }
        locked.clear();
        other.clear();
    }
};

HostMemory& hostMemory()
{
    thread_local HostMemory value;
    return value;
}

bool ensureSlot(DevPlanes& planes, int width, int height)
{
    int const pitchY = (width + 31) & ~31;
    int const pitchC = ((width / 2) + 31) & ~31;
    if (planes.y != nullptr && planes.width == width && planes.height == height && planes.pitchY == pitchY)
    {
        return true;
    }
    releasePlanes(planes);
    planes.width = width;
    planes.height = height;
    planes.pitchY = pitchY;
    planes.pitchC = pitchC;
    if (cudaMalloc(&planes.y, static_cast<std::size_t>(pitchY) * static_cast<std::size_t>(height)) != cudaSuccess)
    {
        return false;
    }
    if (cudaMalloc(&planes.cb, static_cast<std::size_t>(pitchC) * static_cast<std::size_t>(height)) != cudaSuccess)
    {
        return false;
    }
    if (cudaMalloc(&planes.cr, static_cast<std::size_t>(pitchC) * static_cast<std::size_t>(height)) != cudaSuccess)
    {
        return false;
    }
    return true;
}

// The device flags apply only when set before the primary context exists: every first CUDA use of a
// thread goes through here.
bool primeDevice()
{
    if (cudaFlowDeviceCount() <= 0)
    {
        return false;
    }
    static bool const poolKept = [] {
        // Sleep in a blocking sync while the GPU works. CUDA's default spins while there are
        // spare cores: every channel thread's cudaStreamSynchronize held a core (4 channels
        // took 6.5 of 7.4 cores inside libcuda). Set before the context exists.
        cudaSetDeviceFlags(cudaDeviceScheduleBlockingSync);
        // Keep freed stream-ordered memory in the pool instead of returning it each sync.
        cudaMemPool_t pool{};
        std::uint64_t keep = UINT64_MAX;
        return cudaDeviceGetDefaultMemPool(&pool, 0) == cudaSuccess && cudaMemPoolSetAttribute(pool, cudaMemPoolAttrReleaseThreshold, &keep) == cudaSuccess;
    }();
    (void)poolKept;
    return true;
}

bool prepareNv(GpuPriority priority = GpuPriority::Record)
{
    auto& state = nv();
    if (state.ready)
    {
        return true;
    }
    if (!primeDevice())
    {
        return false;
    }
    if (nvjpegCreateSimple(&state.handle) != NVJPEG_STATUS_SUCCESS)
    {
        return false;
    }
    if (nvjpegJpegStateCreate(state.handle, &state.decoder) != NVJPEG_STATUS_SUCCESS)
    {
        return false;
    }
    // Lower numbers are higher priorities; 0, the default, is the lowest.
    int least = 0;
    int greatest = 0;
    cudaDeviceGetStreamPriorityRange(&least, &greatest);
    int const value = priority == GpuPriority::Playout ? greatest : priority == GpuPriority::Record ? std::min(least, greatest + 1) : least;
    if (cudaStreamCreateWithPriority(&state.stream, cudaStreamNonBlocking, value) != cudaSuccess)
    {
        return false;
    }
    if (nvjpegEncoderStateCreate(state.handle, &state.encoder, state.stream) != NVJPEG_STATUS_SUCCESS)
    {
        return false;
    }
    if (nvjpegEncoderParamsCreate(state.handle, &state.params, state.stream) != NVJPEG_STATUS_SUCCESS)
    {
        return false;
    }
    auto& d = state.gpuDecode;
    state.gpuHuffman = nvjpegCreateEx(NVJPEG_BACKEND_GPU_HYBRID, nullptr, nullptr, 0, &d.handle) == NVJPEG_STATUS_SUCCESS &&
                       nvjpegDecoderCreate(d.handle, NVJPEG_BACKEND_GPU_HYBRID, &d.decoder) == NVJPEG_STATUS_SUCCESS &&
                       nvjpegDecoderStateCreate(d.handle, d.decoder, &d.state) == NVJPEG_STATUS_SUCCESS &&
                       nvjpegBufferPinnedCreate(d.handle, nullptr, &d.pinned) == NVJPEG_STATUS_SUCCESS &&
                       nvjpegBufferDeviceCreate(d.handle, nullptr, &d.device) == NVJPEG_STATUS_SUCCESS &&
                       nvjpegStateAttachPinnedBuffer(d.state, d.pinned) == NVJPEG_STATUS_SUCCESS &&
                       nvjpegStateAttachDeviceBuffer(d.state, d.device) == NVJPEG_STATUS_SUCCESS &&
                       nvjpegJpegStreamCreate(d.handle, &d.stream) == NVJPEG_STATUS_SUCCESS &&
                       nvjpegDecodeParamsCreate(d.handle, &d.params) == NVJPEG_STATUS_SUCCESS &&
                       nvjpegDecodeParamsSetOutputFormat(d.params, NVJPEG_OUTPUT_YUV) == NVJPEG_STATUS_SUCCESS;
    if (!state.gpuHuffman)
    {
        state.destroyGpuDecode();
    }
    state.ready = true;
    return true;
}

__device__ float sampleU8(std::uint8_t const* image, int pitch, int width, int height, float x, float y)
{
    x = fminf(fmaxf(x, 0.f), static_cast<float>(width - 1));
    y = fminf(fmaxf(y, 0.f), static_cast<float>(height - 1));
    int const x0 = static_cast<int>(floorf(x));
    int const y0 = static_cast<int>(floorf(y));
    int const x1 = min(x0 + 1, width - 1);
    int const y1 = min(y0 + 1, height - 1);
    float const fx = x - static_cast<float>(x0);
    float const fy = y - static_cast<float>(y0);
    float const a = image[y0 * pitch + x0];
    float const b = image[y0 * pitch + x1];
    float const c = image[y1 * pitch + x0];
    float const d = image[y1 * pitch + x1];
    return (a * (1.f - fx) + b * fx) * (1.f - fy) + (c * (1.f - fx) + d * fx) * fy;
}

__device__ float sampleF(float const* image, int width, int height, float x, float y)
{
    x = fminf(fmaxf(x, 0.f), static_cast<float>(width - 1));
    y = fminf(fmaxf(y, 0.f), static_cast<float>(height - 1));
    int const x0 = static_cast<int>(floorf(x));
    int const y0 = static_cast<int>(floorf(y));
    int const x1 = min(x0 + 1, width - 1);
    int const y1 = min(y0 + 1, height - 1);
    float const fx = x - static_cast<float>(x0);
    float const fy = y - static_cast<float>(y0);
    auto at = [&](int px, int py) { return image[py * width + px]; };
    return (at(x0, y0) * (1.f - fx) + at(x1, y0) * fx) * (1.f - fy) + (at(x0, y1) * (1.f - fx) + at(x1, y1) * fx) * fy;
}

__device__ void sobelAt(float const* image, int width, int height, int x, int y, float& gx, float& gy, float& value)
{
    auto at = [&](int px, int py) {
        px = max(0, min(width - 1, px));
        py = max(0, min(height - 1, py));
        return image[py * width + px];
    };
    if (x < 0 || y < 0 || x >= width || y >= height)
    {
        gx = 0.f;
        gy = 0.f;
        value = at(x, y);
        return;
    }
    float const tl = at(x - 1, y - 1);
    float const left = at(x - 1, y);
    float const bl = at(x - 1, y + 1);
    float const top = at(x, y - 1);
    float const bottom = at(x, y + 1);
    float const tr = at(x + 1, y - 1);
    float const right = at(x + 1, y);
    float const br = at(x + 1, y + 1);
    gx = fminf(0.5f, fmaxf(-0.5f, ((tr + 2.f * right + br) - (tl + 2.f * left + bl)) * 0.125f));
    gy = fminf(0.5f, fmaxf(-0.5f, ((bl + 2.f * bottom + br) - (tl + 2.f * top + tr)) * 0.125f));
    value = image[y * width + x];
}

__global__ void yToGrayKernel(std::uint8_t const* y, int pitch, int width, int height, float* gray)
{
    int const x = blockIdx.x * blockDim.x + threadIdx.x;
    int const row = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || row >= height)
    {
        return;
    }
    gray[row * width + x] = static_cast<float>(y[row * pitch + x]) / 255.f;
}

__global__ void downsampleKernel(float const* src, int sw, int sh, float* dst, int dw, int dh)
{
    int const x = blockIdx.x * blockDim.x + threadIdx.x;
    int const y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= dw || y >= dh)
    {
        return;
    }
    float sum = 0.f;
    int n = 0;
    for (int dy = 0; dy < 2; ++dy)
    {
        for (int dx = 0; dx < 2; ++dx)
        {
            int const xx = x * 2 + dx;
            int const yy = y * 2 + dy;
            if (xx < sw && yy < sh)
            {
                sum += src[yy * sw + xx];
                ++n;
            }
        }
    }
    dst[y * dw + x] = n > 0 ? sum / static_cast<float>(n) : 0.f;
}

__global__ void motionDensifyKernel(float const* reference, float const* search, int width, int height, float const* prevU, float const* prevV, int prevW,
    int prevH, int patch, int iterations, int patchesX, int patchesY, float* denseU, float* denseV, float* weight)
{
    int const px = blockIdx.x * blockDim.x + threadIdx.x;
    int const py = blockIdx.y * blockDim.y + threadIdx.y;
    if (px >= patchesX || py >= patchesY || patch > kMaxPatch)
    {
        return;
    }
    float const nx = patchesX == 1 ? 0.f : static_cast<float>(px) / static_cast<float>(patchesX - 1);
    float const ny = patchesY == 1 ? 0.f : static_cast<float>(py) / static_cast<float>(patchesY - 1);
    float initialU = 0.f;
    float initialV = 0.f;
    if (prevU != nullptr && prevW > 0)
    {
        initialU = sampleF(prevU, prevW, prevH, nx * static_cast<float>(prevW - 1), ny * static_cast<float>(prevH - 1)) * static_cast<float>(width) /
                   static_cast<float>(prevW);
        initialV = sampleF(prevV, prevW, prevH, nx * static_cast<float>(prevW - 1), ny * static_cast<float>(prevH - 1)) * static_cast<float>(height) /
                   static_cast<float>(prevH);
    }
    int const lockedX = static_cast<int>(rintf(nx * static_cast<float>(width)));
    int const lockedY = static_cast<int>(rintf(ny * static_cast<float>(height)));
    int const firstX = lockedX - patch / 2;
    int const firstY = lockedY - patch / 2;
    float h00 = 0.f;
    float h11 = 0.f;
    float h01 = 0.f;
    float gradSumX = 0.f;
    float gradSumY = 0.f;
    float templateSum = 0.f;
    for (int y = 0; y < patch; ++y)
    {
        for (int x = 0; x < patch; ++x)
        {
            float gx = 0.f;
            float gy = 0.f;
            float value = 0.f;
            sobelAt(reference, width, height, firstX + x, firstY + y, gx, gy, value);
            h00 += gx * gx;
            h11 += gy * gy;
            h01 += gx * gy;
            templateSum += value;
            gradSumX += gx;
            gradSumY += gy;
        }
    }
    float det = h00 * h11 - h01 * h01;
    if (det < 1e-6f)
    {
        h00 += 1e-6f;
        h11 += 1e-6f;
        det = h00 * h11 - h01 * h01;
    }
    float const inv00 = h11 / det;
    float const inv11 = h00 / det;
    float const inv01 = -h01 / det;
    float u = initialU;
    float v = initialV;
    float meanDiff = 0.f;
    float firstMean = 0.f;
    float const area = static_cast<float>(patch * patch);
    for (int iter = 0; iter < iterations; ++iter)
    {
        float du = 0.f;
        float dv = 0.f;
        float warpedSum = 0.f;
        for (int y = 0; y < patch; ++y)
        {
            for (int x = 0; x < patch; ++x)
            {
                float gx = 0.f;
                float gy = 0.f;
                float value = 0.f;
                sobelAt(reference, width, height, firstX + x, firstY + y, gx, gy, value);
                float const warped = sampleF(search, width, height, static_cast<float>(firstX + x) + u, static_cast<float>(firstY + y) + v);
                float const residual = warped - value;
                du += gx * residual;
                dv += gy * residual;
                warpedSum += warped;
            }
        }
        meanDiff = (warpedSum - templateSum) / area;
        du -= gradSumX * meanDiff;
        dv -= gradSumY * meanDiff;
        if (iter == 0)
        {
            firstMean = meanDiff;
        }
        float const stepU = inv00 * du + inv01 * dv;
        float const stepV = inv01 * du + inv11 * dv;
        u -= stepU;
        v -= stepV;
    }
    float const moved = hypotf(u - initialU, v - initialV);
    float const margin = static_cast<float>(patch) * 0.5f;
    float const cx = static_cast<float>(lockedX) + u;
    float const cy = static_cast<float>(lockedY) + v;
    bool const outside = cx < -margin || static_cast<float>(width) - cx < -margin || cy < -margin || static_cast<float>(height) - cy < -margin;
    if (moved > margin || outside)
    {
        u = initialU;
        v = initialV;
        meanDiff = firstMean;
    }
    float const half = 0.75f * static_cast<float>(patch);
    float const centerX = nx * static_cast<float>(width);
    float const centerY = ny * static_cast<float>(height);
    int const x0 = max(0, static_cast<int>(floorf(centerX - half)));
    int const x1 = min(width - 1, static_cast<int>(ceilf(centerX + half)));
    int const y0 = max(0, static_cast<int>(floorf(centerY - half)));
    int const y1 = min(height - 1, static_cast<int>(ceilf(centerY + half)));
    for (int y = y0; y <= y1; ++y)
    {
        for (int x = x0; x <= x1; ++x)
        {
            float const i0 = reference[y * width + x];
            float const i1 = sampleF(search, width, height, static_cast<float>(x) + u, static_cast<float>(y) + v);
            float const diff = fabsf(i0 - i1 - meanDiff);
            float const w = 1.f / fmaxf(diff, 2.f / 255.f);
            int const index = y * width + x;
            atomicAdd(denseU + index, u * w);
            atomicAdd(denseV + index, v * w);
            atomicAdd(weight + index, w);
        }
    }
}

__global__ void normalizeFlowKernel(float* u, float* v, float const* weight, int n)
{
    int const index = blockIdx.x * blockDim.x + threadIdx.x;
    if (index >= n || weight[index] <= 0.f)
    {
        return;
    }
    u[index] /= weight[index];
    v[index] /= weight[index];
}

__device__ float deriv5(float m2, float m1, float p1, float p2)
{
    return (p1 - m1) * (2.f / 3.f) + (m2 - p2) * (1.f / 12.f);
}

__global__ void refineKernel(float const* reference, float const* search, float* u, float* v, int width, int height, int level)
{
    int const x = blockIdx.x * blockDim.x + threadIdx.x;
    int const y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height || ((x + y) & 1) != (level & 1))
    {
        return;
    }
    int const index = y * width + x;
    auto at = [&](float const* image, int px, int py) {
        px = max(0, min(width - 1, px));
        py = max(0, min(height - 1, py));
        return image[py * width + px];
    };
    float const i0 = reference[index];
    float const iw = sampleF(search, width, height, static_cast<float>(x) + u[index], static_cast<float>(y) + v[index]);
    float const ix = deriv5(at(reference, x - 2, y), at(reference, x - 1, y), at(reference, x + 1, y), at(reference, x + 2, y));
    float const iy = deriv5(at(reference, x, y - 2), at(reference, x, y - 1), at(reference, x, y + 1), at(reference, x, y + 2));
    float const it = iw - i0;
    float const beta = 1.f / (ix * ix + iy * iy + 1e-7f);
    float const data = ix * 0.f + iy * 0.f + it;
    constexpr float delta = 0.25f;
    constexpr float alpha = 1.f;
    float const k1 = delta * beta / sqrtf(beta * data * data + 1e-6f);
    float a11 = k1 * ix * ix;
    float a22 = k1 * iy * iy;
    float const a12 = k1 * ix * iy;
    float b1 = -k1 * it * ix;
    float b2 = -k1 * it * iy;
    auto smooth = [&](int px, int py) {
        if (px < 0 || py < 0 || px >= width || py >= height)
        {
            return 0.f;
        }
        float const ux = at(u, px + 1, py) - at(u, px - 1, py);
        float const uy = at(u, px, py + 1) - at(u, px, py - 1);
        float const vx = at(v, px + 1, py) - at(v, px - 1, py);
        float const vy = at(v, px, py + 1) - at(v, px, py - 1);
        return alpha / sqrtf(ux * ux + uy * uy + vx * vx + vy * vy + 1e-6f);
    };
    float const sL = x > 0 ? 0.5f * (smooth(x - 1, y) + smooth(x, y)) : 0.f;
    float const sR = x + 1 < width ? 0.5f * (smooth(x, y) + smooth(x + 1, y)) : 0.f;
    float const sD = y > 0 ? 0.5f * (smooth(x, y - 1) + smooth(x, y)) : 0.f;
    float const sU = y + 1 < height ? 0.5f * (smooth(x, y) + smooth(x, y + 1)) : 0.f;
    a11 += sL + sR + sD + sU;
    a22 += sL + sR + sD + sU;
    b1 += sL * at(u, x - 1, y) + sR * at(u, x + 1, y) + sD * at(u, x, y - 1) + sU * at(u, x, y + 1) - (sL + sR + sD + sU) * u[index];
    b2 += sL * at(v, x - 1, y) + sR * at(v, x + 1, y) + sD * at(v, x, y - 1) + sU * at(v, x, y + 1) - (sL + sR + sD + sU) * v[index];
    constexpr float omega = 1.8f;
    float const invA11 = 1.f / fmaxf(a11, 1e-8f);
    float const invA22 = 1.f / fmaxf(a22, 1e-8f);
    float du = 0.f;
    float dv = 0.f;
    du += omega * ((b1 - a12 * dv) * invA11 - du);
    dv += omega * ((b2 - a12 * du) * invA22 - dv);
    u[index] += du;
    v[index] += dv;
}

dim3 block2()
{
    return dim3(16, 16);
}

dim3 grid2(int width, int height)
{
    return dim3((width + 15) / 16, (height + 15) / 16);
}

bool launchGray(DevPlanes const& planes, float*& gray)
{
    if (!devAlloc(gray, static_cast<std::size_t>(planes.width) * static_cast<std::size_t>(planes.height) * sizeof(float)))
    {
        return false;
    }
    yToGrayKernel<<<grid2(planes.width, planes.height), block2(), 0, nv().stream>>>(planes.y, planes.pitchY, planes.width, planes.height, gray);
    return cudaGetLastError() == cudaSuccess;
}

DevFlow computeFlowDevice(float* reference, float* search, int width, int height, OperatingPoint const& op)
{
    DevFlow flow;
    int const levels = std::max(op.coarsestLevel, op.finestLevel);
    std::vector<float*> pyrA(static_cast<std::size_t>(levels + 1), nullptr);
    std::vector<float*> pyrB(static_cast<std::size_t>(levels + 1), nullptr);
    std::vector<int> ws(static_cast<std::size_t>(levels + 1));
    std::vector<int> hs(static_cast<std::size_t>(levels + 1));
    pyrA[0] = reference;
    pyrB[0] = search;
    ws[0] = width;
    hs[0] = height;
    for (int level = 1; level <= levels; ++level)
    {
        ws[static_cast<std::size_t>(level)] = std::max(1, ws[static_cast<std::size_t>(level - 1)] >> 1);
        hs[static_cast<std::size_t>(level)] = std::max(1, hs[static_cast<std::size_t>(level - 1)] >> 1);
        int const dw = ws[static_cast<std::size_t>(level)];
        int const dh = hs[static_cast<std::size_t>(level)];
        devAlloc(pyrA[static_cast<std::size_t>(level)], static_cast<std::size_t>(dw * dh) * sizeof(float));
        devAlloc(pyrB[static_cast<std::size_t>(level)], static_cast<std::size_t>(dw * dh) * sizeof(float));
        downsampleKernel<<<grid2(dw, dh), block2(), 0, nv().stream>>>(pyrA[static_cast<std::size_t>(level - 1)], ws[static_cast<std::size_t>(level - 1)],
            hs[static_cast<std::size_t>(level - 1)], pyrA[static_cast<std::size_t>(level)], dw, dh);
        downsampleKernel<<<grid2(dw, dh), block2(), 0, nv().stream>>>(pyrB[static_cast<std::size_t>(level - 1)], ws[static_cast<std::size_t>(level - 1)],
            hs[static_cast<std::size_t>(level - 1)], pyrB[static_cast<std::size_t>(level)], dw, dh);
    }
    float* prevU = nullptr;
    float* prevV = nullptr;
    int prevW = 0;
    int prevH = 0;
    float const spacing = static_cast<float>(op.patchSize) * (1.f - op.overlap);
    for (int level = op.coarsestLevel; level >= op.finestLevel; --level)
    {
        int const index = std::min(level, levels);
        int const lw = ws[static_cast<std::size_t>(index)];
        int const lh = hs[static_cast<std::size_t>(index)];
        float* denseU = nullptr;
        float* denseV = nullptr;
        float* weight = nullptr;
        devAlloc(denseU, static_cast<std::size_t>(lw * lh) * sizeof(float));
        devAlloc(denseV, static_cast<std::size_t>(lw * lh) * sizeof(float));
        devAlloc(weight, static_cast<std::size_t>(lw * lh) * sizeof(float));
        cudaMemsetAsync(denseU, 0, static_cast<std::size_t>(lw * lh) * sizeof(float), nv().stream);
        cudaMemsetAsync(denseV, 0, static_cast<std::size_t>(lw * lh) * sizeof(float), nv().stream);
        cudaMemsetAsync(weight, 0, static_cast<std::size_t>(lw * lh) * sizeof(float), nv().stream);
        int const patchesX = 1 + static_cast<int>(std::ceil(static_cast<float>(lw) / std::max(spacing, 1.f)));
        int const patchesY = 1 + static_cast<int>(std::ceil(static_cast<float>(lh) / std::max(spacing, 1.f)));
        motionDensifyKernel<<<grid2(patchesX, patchesY), block2(), 0, nv().stream>>>(pyrA[static_cast<std::size_t>(index)], pyrB[static_cast<std::size_t>(index)], lw, lh, prevU,
            prevV, prevW, prevH, op.patchSize, op.searchIterations, patchesX, patchesY, denseU, denseV, weight);
        normalizeFlowKernel<<<(lw * lh + 255) / 256, 256, 0, nv().stream>>>(denseU, denseV, weight, lw * lh);
        devFree(weight);
        if (op.variational)
        {
            int const sweeps = std::max(1, (level + 1) * 5);
            for (int sweep = 0; sweep < sweeps; ++sweep)
            {
                refineKernel<<<grid2(lw, lh), block2(), 0, nv().stream>>>(pyrA[static_cast<std::size_t>(index)], pyrB[static_cast<std::size_t>(index)], denseU, denseV, lw, lh, sweep);
            }
        }
        devFree(prevU);
        devFree(prevV);
        prevU = denseU;
        prevV = denseV;
        prevW = lw;
        prevH = lh;
    }
    for (int level = 1; level <= levels; ++level)
    {
        devFree(pyrA[static_cast<std::size_t>(level)]);
        devFree(pyrB[static_cast<std::size_t>(level)]);
    }
    flow.u = prevU;
    flow.v = prevV;
    flow.width = prevW;
    flow.height = prevH;
    return flow;
}

__global__ void blendKernel(std::uint8_t const* ay, std::uint8_t const* acb, std::uint8_t const* acr, std::uint8_t const* by, std::uint8_t const* bcb,
    std::uint8_t const* bcr, int aPitchY, int aPitchC, int bPitchY, int bPitchC, int width, int height, float const* flowU, float const* flowV, int flowW,
    int flowH, float phase, std::uint8_t* oy, std::uint8_t* ocb, std::uint8_t* ocr, int oPitchY, int oPitchC)
{
    int const x = blockIdx.x * blockDim.x + threadIdx.x;
    int const y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height)
    {
        return;
    }
    float fu = 0.f;
    float fv = 0.f;
    if (flowU != nullptr && flowW > 0)
    {
        float const sx = (static_cast<float>(x) + 0.5f) * static_cast<float>(flowW) / static_cast<float>(width) - 0.5f;
        float const sy = (static_cast<float>(y) + 0.5f) * static_cast<float>(flowH) / static_cast<float>(height) - 0.5f;
        fu = sampleF(flowU, flowW, flowH, sx, sy) / static_cast<float>(flowW);
        fv = sampleF(flowV, flowW, flowH, sx, sy) / static_cast<float>(flowH);
    }
    float const nx = (static_cast<float>(x) + 0.5f) / static_cast<float>(width);
    float const ny = (static_cast<float>(y) + 0.5f) / static_cast<float>(height);
    auto sampleY = [&](std::uint8_t const* image, int pitch, float ox, float oy) {
        return sampleU8(image, pitch, width, height, ox * static_cast<float>(width) - 0.5f, oy * static_cast<float>(height) - 0.5f);
    };
    float const y0 = sampleY(ay, aPitchY, nx - phase * fu, ny - phase * fv);
    float const y1 = sampleY(by, bPitchY, nx + (1.f - phase) * fu, ny + (1.f - phase) * fv);
    float d0 = 0.f;
    float d1 = 0.f;
    if (flowU != nullptr && flowW > 1)
    {
        auto consistency = [&](float ox, float oy, float scale) {
            float const sx = ox * static_cast<float>(flowW) - 0.5f;
            float const sy = oy * static_cast<float>(flowH) - 0.5f;
            float const f0u = sampleF(flowU, flowW, flowH, sx, sy) / static_cast<float>(flowW);
            float const f0v = sampleF(flowV, flowW, flowH, sx, sy) / static_cast<float>(flowH);
            return scale * hypotf((f0u - fu) * static_cast<float>(width), (f0v - fv) * static_cast<float>(height));
        };
        d0 = consistency(nx - phase * fu, ny - phase * fv, phase);
        d1 = consistency(nx + (1.f - phase) * fu, ny + (1.f - phase) * fv, 1.f - phase);
    }
    bool const both = fmaxf(d0, d1) < 3.f;
    float const mixed = both ? y0 + phase * (y1 - y0) : (d0 < d1 ? y0 : y1);
    oy[y * oPitchY + x] = static_cast<std::uint8_t>(fminf(255.f, fmaxf(0.f, mixed)));
    if ((x & 1) == 0)
    {
        int const cw = width / 2;
        int const cx = x / 2;
        auto sampleC = [&](std::uint8_t const* image, int pitch, float ox, float oy) {
            return sampleU8(image, pitch, cw, height, ox * static_cast<float>(cw) - 0.5f, oy * static_cast<float>(height) - 0.5f);
        };
        float const cb0 = sampleC(acb, aPitchC, nx - phase * fu, ny - phase * fv);
        float const cb1 = sampleC(bcb, bPitchC, nx + (1.f - phase) * fu, ny + (1.f - phase) * fv);
        float const cr0 = sampleC(acr, aPitchC, nx - phase * fu, ny - phase * fv);
        float const cr1 = sampleC(bcr, bPitchC, nx + (1.f - phase) * fu, ny + (1.f - phase) * fv);
        float const cb = both ? cb0 + phase * (cb1 - cb0) : (d0 < d1 ? cb0 : cb1);
        float const cr = both ? cr0 + phase * (cr1 - cr0) : (d0 < d1 ? cr0 : cr1);
        ocb[y * oPitchC + cx] = static_cast<std::uint8_t>(fminf(255.f, fmaxf(0.f, cb)));
        ocr[y * oPitchC + cx] = static_cast<std::uint8_t>(fminf(255.f, fmaxf(0.f, cr)));
    }
}

// ---------------------------------------------------------------------------------------------------------
// Bidirectional interpolation (REPLAY_INTERP_METHOD=bidir). The flow raster is fw × fh; flows are in raster
// pixels. F: A → B, G: B → A. For an output at phase t:
//  1. every raster pixel of A moves to p + t·F(p) and every pixel of B to p + (1 − t)·G(p); each lands, with
//     the A → B motion it carries (F(p), or −G(p)), on the 2 × 2 raster cells around it. Where several land,
//     the one whose forward and backward flow agree best wins (atomicMin on the error, then a second pass
//     writes the winner's motion);
//  2. cells nothing landed on (disocclusions) take the mean of their filled neighbours, a few sweeps;
//  3. each output pixel x with motion m reads A at x − t·m and B at x + (1 − t)·m. A side is used where its
//     own flow agrees with m (visible there); where both are, they are mixed by t, where neither, by t too.
// The legacy kernel (blendKernel) read the flow at x itself, which belongs to whatever A shows at x, not to
// what moves there by t: moving edges smeared and doubled.

__device__ inline float consistencyError(float const* fu, float const* fv, float const* gu, float const* gv, int fw, int fh, float px, float py)
{
    // |F(p) + G(p + F(p))|: small where p is visible in both frames and the flows agree.
    float const u = sampleF(fu, fw, fh, px, py);
    float const v = sampleF(fv, fw, fh, px, py);
    float const bu = sampleF(gu, fw, fh, px + u, py + v);
    float const bv = sampleF(gv, fw, fh, px + u, py + v);
    return hypotf(u + bu, v + bv);
}

__global__ void splatKernel(float const* fu, float const* fv, float const* gu, float const* gv, int fw, int fh, float t, int pass, unsigned* best,
    float* mu, float* mv)
{
    int const x = blockIdx.x * blockDim.x + threadIdx.x;
    int const y = blockIdx.y * blockDim.y + threadIdx.y;
    int const side = blockIdx.z; // 0: from A along F, 1: from B along G
    if (x >= fw || y >= fh)
    {
        return;
    }
    int const i = y * fw + x;
    float const* su = side == 0 ? fu : gu;
    float const* sv = side == 0 ? fv : gv;
    float const* ou = side == 0 ? gu : fu;
    float const* ov = side == 0 ? gv : fv;
    float const u = su[i];
    float const v = sv[i];
    float const travel = side == 0 ? t : 1.f - t;
    float const qx = static_cast<float>(x) + travel * u;
    float const qy = static_cast<float>(y) + travel * v;
    // Prefer the side the output is closer to on ties (its picture is sharper there), and consistent motion.
    float const err = consistencyError(su, sv, ou, ov, fw, fh, static_cast<float>(x), static_cast<float>(y)) + 0.01f * travel;
    unsigned const key = __float_as_uint(fmaxf(err, 0.f));
    // The motion A → B this sample carries.
    float const mx = side == 0 ? u : -u;
    float const my = side == 0 ? v : -v;
    int const x0 = static_cast<int>(floorf(qx));
    int const y0 = static_cast<int>(floorf(qy));
    for (int dy = 0; dy <= 1; ++dy)
    {
        for (int dx = 0; dx <= 1; ++dx)
        {
            int const cx = x0 + dx;
            int const cy = y0 + dy;
            if (cx < 0 || cy < 0 || cx >= fw || cy >= fh)
            {
                continue;
            }
            int const c = cy * fw + cx;
            if (pass == 0)
            {
                atomicMin(&best[c], key);
            }
            else if (best[c] == key)
            {
                mu[c] = mx;
                mv[c] = my;
            }
        }
    }
}

__global__ void fillKernel(unsigned const* best, float const* mu, float const* mv, unsigned* bestOut, float* muOut, float* mvOut, int fw, int fh)
{
    int const x = blockIdx.x * blockDim.x + threadIdx.x;
    int const y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= fw || y >= fh)
    {
        return;
    }
    int const i = y * fw + x;
    // Cells start at 0x7f7f7f7f (a memset; a huge finite float as bits, above every error and the fill mark).
    constexpr unsigned kEmpty = 0x7f7f7f7fu;
    if (best[i] != kEmpty)
    {
        bestOut[i] = best[i];
        muOut[i] = mu[i];
        mvOut[i] = mv[i];
        return;
    }
    // A disocclusion opens behind a moving object and shows background, which mostly moves less: take the
    // mean of the filled neighbours whose motion is within a pixel of the slowest of them.
    float su = 0.f;
    float sv = 0.f;
    float n = 0.f;
    float minMag = 1e30f;
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            int const nx = x + dx;
            int const ny = y + dy;
            if ((dx == 0 && dy == 0) || nx < 0 || ny < 0 || nx >= fw || ny >= fh)
            {
                continue;
            }
            int const j = ny * fw + nx;
            if (best[j] != kEmpty)
            {
                minMag = fminf(minMag, hypotf(mu[j], mv[j]));
            }
        }
    }
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            int const nx = x + dx;
            int const ny = y + dy;
            if ((dx == 0 && dy == 0) || nx < 0 || ny < 0 || nx >= fw || ny >= fh)
            {
                continue;
            }
            int const j = ny * fw + nx;
            if (best[j] != kEmpty && hypotf(mu[j], mv[j]) <= minMag + 1.f)
            {
                su += mu[j];
                sv += mv[j];
                n += 1.f;
            }
        }
    }
    if (n > 0.f)
    {
        bestOut[i] = 0x7f000000u; // filled (large but finite)
        muOut[i] = su / n;
        mvOut[i] = sv / n;
    }
    else
    {
        bestOut[i] = kEmpty;
        muOut[i] = 0.f;
        mvOut[i] = 0.f;
    }
}

__global__ void bidirKernel(std::uint8_t const* ay, std::uint8_t const* acb, std::uint8_t const* acr, std::uint8_t const* by, std::uint8_t const* bcb,
    std::uint8_t const* bcr, int aPitchY, int aPitchC, int bPitchY, int bPitchC, int width, int height, float const* fu, float const* fv, float const* gu,
    float const* gv, float const* mu, float const* mv, int fw, int fh, float t, std::uint8_t* oy, std::uint8_t* ocb, std::uint8_t* ocr, int oPitchY,
    int oPitchC)
{
    int const x = blockIdx.x * blockDim.x + threadIdx.x;
    int const y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height)
    {
        return;
    }
    float const sx = static_cast<float>(fw) / static_cast<float>(width);
    float const sy = static_cast<float>(fh) / static_cast<float>(height);
    // The output pixel on the flow raster, and its motion there (raster pixels).
    float const rx = (static_cast<float>(x) + 0.5f) * sx - 0.5f;
    float const ry = (static_cast<float>(y) + 0.5f) * sy - 0.5f;
    float const m0 = sampleF(mu, fw, fh, rx, ry);
    float const m1 = sampleF(mv, fw, fh, rx, ry);
    // Where it comes from in A and B (raster), and whether each frame's own flow there agrees.
    float const ax = rx - t * m0;
    float const ayr = ry - t * m1;
    float const bx = rx + (1.f - t) * m0;
    float const byr = ry + (1.f - t) * m1;
    float const eA = hypotf(sampleF(fu, fw, fh, ax, ayr) - m0, sampleF(fv, fw, fh, ax, ayr) - m1);
    float const eB = hypotf(sampleF(gu, fw, fh, bx, byr) + m0, sampleF(gv, fw, fh, bx, byr) + m1);
    // Disagreement in raster pixels; soft visibility (1 px on a full-resolution raster = 1).
    float const scale = 1.f / fmaxf(sx, 1e-3f);
    float const visA = __expf(-(eA * scale) * (eA * scale) / 8.f);
    float const visB = __expf(-(eB * scale) * (eB * scale) / 8.f);
    float wA = (1.f - t) * visA;
    float wB = t * visB;
    if (wA + wB < 1e-3f)
    {
        wA = 1.f - t;
        wB = t;
    }
    float const norm = 1.f / (wA + wB);
    wA *= norm;
    wB *= norm;
    // Full-resolution positions.
    float const pax = (ax + 0.5f) / sx - 0.5f;
    float const pay = (ayr + 0.5f) / sy - 0.5f;
    float const pbx = (bx + 0.5f) / sx - 0.5f;
    float const pby = (byr + 0.5f) / sy - 0.5f;
    float const y0 = sampleU8(ay, aPitchY, width, height, pax, pay);
    float const y1 = sampleU8(by, bPitchY, width, height, pbx, pby);
    oy[y * oPitchY + x] = static_cast<std::uint8_t>(fminf(255.f, fmaxf(0.f, wA * y0 + wB * y1 + 0.5f)));
    if ((x & 1) == 0)
    {
        int const cw = width / 2;
        int const cx = x / 2;
        // Chroma is half width: its sample positions are the luma ones halved in x.
        float const cb0 = sampleU8(acb, aPitchC, cw, height, (pax + 0.5f) * 0.5f - 0.5f, pay);
        float const cb1 = sampleU8(bcb, bPitchC, cw, height, (pbx + 0.5f) * 0.5f - 0.5f, pby);
        float const cr0 = sampleU8(acr, aPitchC, cw, height, (pax + 0.5f) * 0.5f - 0.5f, pay);
        float const cr1 = sampleU8(bcr, bPitchC, cw, height, (pbx + 0.5f) * 0.5f - 0.5f, pby);
        ocb[y * oPitchC + cx] = static_cast<std::uint8_t>(fminf(255.f, fmaxf(0.f, wA * cb0 + wB * cb1 + 0.5f)));
        ocr[y * oPitchC + cx] = static_cast<std::uint8_t>(fminf(255.f, fmaxf(0.f, wA * cr0 + wB * cr1 + 0.5f)));
    }
}

// NVOF S10.5 vectors on a grid of `grid` pixels → float flow in raster pixels (one raster cell per grid cell).
__global__ void nvofToFloatKernel(short2 const* src, int stridePixels, int fw, int fh, float invScale, float* u, float* v)
{
    int const x = blockIdx.x * blockDim.x + threadIdx.x;
    int const y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= fw || y >= fh)
    {
        return;
    }
    short2 const s = src[y * stridePixels + x];
    u[y * fw + x] = static_cast<float>(s.x) * (1.f / 32.f) * invScale;
    v[y * fw + x] = static_cast<float>(s.y) * (1.f / 32.f) * invScale;
}

// 3 × 3 median of a flow component: NVOF's block vectors have outliers at edges.
__global__ void median3Kernel(float const* src, float* dst, int fw, int fh)
{
    int const x = blockIdx.x * blockDim.x + threadIdx.x;
    int const y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= fw || y >= fh)
    {
        return;
    }
    float w[9];
    int n = 0;
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            int const nx = max(0, min(fw - 1, x + dx));
            int const ny = max(0, min(fh - 1, y + dy));
            w[n++] = src[ny * fw + nx];
        }
    }
    for (int i = 1; i < 9; ++i)
    {
        float const k = w[i];
        int j = i - 1;
        while (j >= 0 && w[j] > k)
        {
            w[j + 1] = w[j];
            --j;
        }
        w[j + 1] = k;
    }
    dst[y * fw + x] = w[4];
}

// v210 kernels: one thread per 6-pixel group (launch with v210Grid). One thread per
// row, as before, kept the GPU nearly idle and took milliseconds per frame.
dim3 v210Grid(int width, int height)
{
    int const groups = (width + 5) / 6;
    return dim3((groups + 127) / 128, height);
}

__global__ void packV210Kernel(std::uint8_t const* y, std::uint8_t const* cb, std::uint8_t const* cr, int pitchY, int pitchC, int width, int height,
    std::uint8_t* dst, int rowBytes)
{
    int const group = blockIdx.x * blockDim.x + threadIdx.x;
    int const row = blockIdx.y;
    int const cw = width / 2;
    int const groups = (width + 5) / 6;
    if (row >= height || group >= groups)
    {
        return;
    }
    std::uint8_t* line = dst + static_cast<std::size_t>(row) * static_cast<std::size_t>(rowBytes);
    {
        std::uint16_t yv[6] = {};
        std::uint16_t cbv[3] = {};
        std::uint16_t crv[3] = {};
        for (int i = 0; i < 6; ++i)
        {
            int const x = group * 6 + i;
            if (x < width)
            {
                yv[i] = static_cast<std::uint16_t>(y[row * pitchY + x]) << 2;
                if ((i % 2) == 0 && x / 2 < cw)
                {
                    cbv[i / 2] = static_cast<std::uint16_t>(cb[row * pitchC + x / 2]) << 2;
                    crv[i / 2] = static_cast<std::uint16_t>(cr[row * pitchC + x / 2]) << 2;
                }
            }
        }
        std::uint32_t words[4];
        words[0] = (cbv[0] & 0x3ffu) | (static_cast<std::uint32_t>(yv[0] & 0x3ffu) << 10) | (static_cast<std::uint32_t>(crv[0] & 0x3ffu) << 20);
        words[1] = (yv[1] & 0x3ffu) | (static_cast<std::uint32_t>(cbv[1] & 0x3ffu) << 10) | (static_cast<std::uint32_t>(yv[2] & 0x3ffu) << 20);
        words[2] = (crv[1] & 0x3ffu) | (static_cast<std::uint32_t>(yv[3] & 0x3ffu) << 10) | (static_cast<std::uint32_t>(cbv[2] & 0x3ffu) << 20);
        words[3] = (yv[4] & 0x3ffu) | (static_cast<std::uint32_t>(crv[2] & 0x3ffu) << 10) | (static_cast<std::uint32_t>(yv[5] & 0x3ffu) << 20);
        for (int byte = 0; byte < 16; ++byte)
        {
            line[group * 16 + byte] = reinterpret_cast<std::uint8_t const*>(words)[byte];
        }
    }
}

__global__ void unpackV210Kernel(std::uint8_t const* src, int rowBytes, int width, int height, std::uint8_t* y, std::uint8_t* cb, std::uint8_t* cr, int pitchY,
    int pitchC)
{
    int const group = blockIdx.x * blockDim.x + threadIdx.x;
    int const row = blockIdx.y;
    int const cw = width / 2;
    int const groups = (width + 5) / 6;
    if (row >= height || group >= groups)
    {
        return;
    }
    std::uint8_t const* line = src + static_cast<std::size_t>(row) * static_cast<std::size_t>(rowBytes);
    int x = group * 6;
    {
        std::uint32_t words[4];
        for (int byte = 0; byte < 16; ++byte)
        {
            reinterpret_cast<std::uint8_t*>(words)[byte] = line[group * 16 + byte];
        }
        std::uint16_t yv[6] = {static_cast<std::uint16_t>((words[0] >> 10) & 0x3ffu), static_cast<std::uint16_t>(words[1] & 0x3ffu),
            static_cast<std::uint16_t>((words[1] >> 20) & 0x3ffu), static_cast<std::uint16_t>((words[2] >> 10) & 0x3ffu), static_cast<std::uint16_t>(words[3] & 0x3ffu),
            static_cast<std::uint16_t>((words[3] >> 20) & 0x3ffu)};
        std::uint16_t cbv[3] = {static_cast<std::uint16_t>(words[0] & 0x3ffu), static_cast<std::uint16_t>((words[1] >> 10) & 0x3ffu),
            static_cast<std::uint16_t>((words[2] >> 20) & 0x3ffu)};
        std::uint16_t crv[3] = {static_cast<std::uint16_t>((words[0] >> 20) & 0x3ffu), static_cast<std::uint16_t>(words[2] & 0x3ffu),
            static_cast<std::uint16_t>((words[3] >> 10) & 0x3ffu)};
        for (int i = 0; i < 6 && x < width; ++i, ++x)
        {
            y[row * pitchY + x] = static_cast<std::uint8_t>(yv[i] >> 2);
            if ((x & 1) == 0 && x / 2 < cw)
            {
                cb[row * pitchC + x / 2] = static_cast<std::uint8_t>(cbv[i / 2] >> 2);
                cr[row * pitchC + x / 2] = static_cast<std::uint8_t>(crv[i / 2] >> 2);
            }
        }
    }
}

__global__ void planes10Kernel(std::uint16_t const* y, std::uint16_t const* cb, std::uint16_t const* cr, int width, int height, std::uint8_t* oy, std::uint8_t* ocb,
    std::uint8_t* ocr, int pitchY, int pitchC)
{
    int const x = blockIdx.x * blockDim.x + threadIdx.x;
    int const row = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || row >= height)
    {
        return;
    }
    oy[row * pitchY + x] = static_cast<std::uint8_t>(y[row * width + x] >> 2);
    if ((x & 1) == 0)
    {
        int const cx = x / 2;
        ocb[row * pitchC + cx] = static_cast<std::uint8_t>(cb[row * (width / 2) + cx] >> 2);
        ocr[row * pitchC + cx] = static_cast<std::uint8_t>(cr[row * (width / 2) + cx] >> 2);
    }
}

// Mean of up to 8×8 samples spread over the source rectangle [x0, x1) × [y0, y1).
__device__ float boxMean(std::uint8_t const* plane, int pitch, int x0, int x1, int y0, int y1)
{
    int const stepX = max(1, (x1 - x0 + 7) / 8);
    int const stepY = max(1, (y1 - y0 + 7) / 8);
    float sum = 0.f;
    int count = 0;
    for (int y = y0; y < y1; y += stepY)
    {
        for (int x = x0; x < x1; x += stepX)
        {
            sum += plane[y * pitch + x];
            ++count;
        }
    }
    return count > 0 ? sum / static_cast<float>(count) : 0.f;
}

// One preview mosaic tile from 8-bit 4:2:2 planes: one thread per 2×2 output pixels (one NV12 CbCr pair).
__global__ void mosaicTileKernel(std::uint8_t const* y, std::uint8_t const* cb, std::uint8_t const* cr, int pitchY, int pitchC, int srcW, int srcH,
    std::uint8_t* canvas, int pitch, int canvasH, int tx, int ty, int tw, int th)
{
    int const bx = blockIdx.x * blockDim.x + threadIdx.x;
    int const by = blockIdx.y * blockDim.y + threadIdx.y;
    if (2 * bx >= tw || 2 * by >= th)
    {
        return;
    }
    for (int dy = 0; dy < 2; ++dy)
    {
        int const py = 2 * by + dy;
        int const y0 = py * srcH / th;
        int const y1 = max(y0 + 1, (py + 1) * srcH / th);
        for (int dx = 0; dx < 2; ++dx)
        {
            int const px = 2 * bx + dx;
            int const x0 = px * srcW / tw;
            int const x1 = max(x0 + 1, (px + 1) * srcW / tw);
            canvas[(ty + py) * pitch + tx + px] = static_cast<std::uint8_t>(boxMean(y, pitchY, x0, x1, y0, y1) + 0.5f);
        }
    }
    int const cx0 = 2 * bx * srcW / tw / 2;
    int const cx1 = max(cx0 + 1, (2 * bx + 2) * srcW / tw / 2);
    int const cy0 = 2 * by * srcH / th;
    int const cy1 = max(cy0 + 1, (2 * by + 2) * srcH / th);
    std::uint8_t* pair = canvas + (canvasH + ty / 2 + by) * pitch + tx + 2 * bx;
    pair[0] = static_cast<std::uint8_t>(boxMean(cb, pitchC, cx0, cx1, cy0, cy1) + 0.5f);
    pair[1] = static_cast<std::uint8_t>(boxMean(cr, pitchC, cx0, cx1, cy0, cy1) + 0.5f);
}

// Area-averaged scale of 4:2:2 planes into NV12 with separate luma and chroma planes (an NVENC frame's planes need
// not be contiguous, unlike the mosaic canvas).
__global__ void nv12ScaleKernel(std::uint8_t const* y, std::uint8_t const* cb, std::uint8_t const* cr, int pitchY, int pitchC, int srcW, int srcH,
    std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma, int chromaPitch, int tw, int th)
{
    int const bx = blockIdx.x * blockDim.x + threadIdx.x;
    int const by = blockIdx.y * blockDim.y + threadIdx.y;
    if (2 * bx >= tw || 2 * by >= th)
    {
        return;
    }
    for (int dy = 0; dy < 2; ++dy)
    {
        int const py = 2 * by + dy;
        int const y0 = py * srcH / th;
        int const y1 = max(y0 + 1, (py + 1) * srcH / th);
        for (int dx = 0; dx < 2; ++dx)
        {
            int const px = 2 * bx + dx;
            int const x0 = px * srcW / tw;
            int const x1 = max(x0 + 1, (px + 1) * srcW / tw);
            luma[py * lumaPitch + px] = static_cast<std::uint8_t>(boxMean(y, pitchY, x0, x1, y0, y1) + 0.5f);
        }
    }
    int const cx0 = 2 * bx * srcW / tw / 2;
    int const cx1 = max(cx0 + 1, (2 * bx + 2) * srcW / tw / 2);
    int const cy0 = 2 * by * srcH / th;
    int const cy1 = max(cy0 + 1, (2 * by + 2) * srcH / th);
    std::uint8_t* pair = chroma + by * chromaPitch + 2 * bx;
    pair[0] = static_cast<std::uint8_t>(boxMean(cb, pitchC, cx0, cx1, cy0, cy1) + 0.5f);
    pair[1] = static_cast<std::uint8_t>(boxMean(cr, pitchC, cx0, cx1, cy0, cy1) + 0.5f);
}

// The stream of this thread's canvas copies (the encoder thread has no nvJPEG state); the default
// priority, the lowest (as flows).
cudaStream_t copyStream()
{
    struct Holder
    {
        cudaStream_t stream{};
        ~Holder()
        {
            if (stream != nullptr)
            {
                cudaStreamDestroy(stream);
            }
        }
    };
    thread_local Holder holder;
    if (holder.stream == nullptr && cudaStreamCreateWithFlags(&holder.stream, cudaStreamNonBlocking) != cudaSuccess)
    {
        holder.stream = nullptr;
    }
    return holder.stream;
}

nvjpegImage_t imageOf(DevPlanes const& planes)
{
    nvjpegImage_t image{};
    image.channel[0] = planes.y;
    image.channel[1] = planes.cb;
    image.channel[2] = planes.cr;
    image.pitch[0] = static_cast<unsigned>(planes.pitchY);
    image.pitch[1] = static_cast<unsigned>(planes.pitchC);
    image.pitch[2] = static_cast<unsigned>(planes.pitchC);
    return image;
}

std::vector<std::uint8_t> retrieveBitstream(Nv& state)
{
    std::size_t length = 0;
    if (nvjpegEncodeRetrieveBitstream(state.handle, state.encoder, nullptr, &length, state.stream) != NVJPEG_STATUS_SUCCESS)
    {
        return {};
    }
    cudaStreamSynchronize(state.stream);
    std::vector<std::uint8_t> bytes(length);
    if (nvjpegEncodeRetrieveBitstream(state.handle, state.encoder, bytes.data(), &length, state.stream) != NVJPEG_STATUS_SUCCESS)
    {
        return {};
    }
    cudaStreamSynchronize(state.stream);
    bytes.resize(length);
    return bytes;
}

bool encodePlanes(DevPlanes const& planes, int quality, std::vector<std::uint8_t>& bytes)
{
    auto& state = nv();
    if (nvjpegEncoderParamsSetQuality(state.params, quality, state.stream) != NVJPEG_STATUS_SUCCESS)
    {
        return false;
    }
    if (nvjpegEncoderParamsSetSamplingFactors(state.params, NVJPEG_CSS_422, state.stream) != NVJPEG_STATUS_SUCCESS)
    {
        return false;
    }
    auto image = imageOf(planes);
    if (nvjpegEncodeYUV(state.handle, state.encoder, state.params, &image, NVJPEG_CSS_422, planes.width, planes.height, state.stream) != NVJPEG_STATUS_SUCCESS)
    {
        return false;
    }
    bytes = retrieveBitstream(state);
    return !bytes.empty();
}

bool decodeToSlot(std::uint8_t const* jpeg, std::size_t size, DevPlanes& slot)
{
    auto& state = nv();
    int widths[NVJPEG_MAX_COMPONENT] = {};
    int heights[NVJPEG_MAX_COMPONENT] = {};
    nvjpegChromaSubsampling_t subsampling = NVJPEG_CSS_UNKNOWN;
    int components = 0;
    if (nvjpegGetImageInfo(state.handle, jpeg, size, &components, &subsampling, widths, heights) != NVJPEG_STATUS_SUCCESS)
    {
        return false;
    }
    if (widths[0] < 2 || heights[0] < 1 || subsampling != NVJPEG_CSS_422)
    {
        return false;
    }
    if (!ensureSlot(slot, widths[0], heights[0]))
    {
        return false;
    }
    auto image = imageOf(slot);
    if (state.gpuHuffman)
    {
        auto& d = state.gpuDecode;
        if (nvjpegJpegStreamParse(d.handle, jpeg, size, 0, 0, d.stream) == NVJPEG_STATUS_SUCCESS &&
            nvjpegDecodeJpegHost(d.handle, d.decoder, d.state, d.params, d.stream) == NVJPEG_STATUS_SUCCESS &&
            nvjpegDecodeJpegTransferToDevice(d.handle, d.decoder, d.state, d.stream, state.stream) == NVJPEG_STATUS_SUCCESS &&
            nvjpegDecodeJpegDevice(d.handle, d.decoder, d.state, &image, state.stream) == NVJPEG_STATUS_SUCCESS)
        {
            return true;
        }
    }
    // Without the GPU decoder, or a JPEG it does not take.
    return nvjpegDecode(state.handle, state.decoder, jpeg, size, NVJPEG_OUTPUT_YUV, &image, state.stream) == NVJPEG_STATUS_SUCCESS;
}

std::vector<std::uint8_t> downloadV210(DevPlanes const& planes)
{
    int const rowBytes = static_cast<int>(v210RowBytes(planes.width));
    std::size_t const bytes = static_cast<std::size_t>(rowBytes) * static_cast<std::size_t>(planes.height);
    auto& state = nv();
    state.packedSerial = 0;
    auto* device = static_cast<std::uint8_t*>(state.packed.ensure(bytes, false));
    auto* pinned = static_cast<std::uint8_t*>(state.pinned.ensure(bytes, true));
    if (device == nullptr || pinned == nullptr)
    {
        return {};
    }
    packV210Kernel<<<v210Grid(planes.width, planes.height), 128, 0, state.stream>>>(planes.y, planes.cb, planes.cr, planes.pitchY, planes.pitchC, planes.width,
        planes.height, device, rowBytes);
    // Page-locked target: a full-speed DMA instead of the driver's pageable staging.
    cudaMemcpyAsync(pinned, device, bytes, cudaMemcpyDeviceToHost, state.stream);
    if (cudaStreamSynchronize(state.stream) != cudaSuccess || cudaGetLastError() != cudaSuccess)
    {
        return {};
    }
    state.packedSerial = ++packedSerials;
    state.packedBytes = bytes;
    return std::vector<std::uint8_t>(pinned, pinned + bytes);
}

} // namespace

struct GpuPictures
{
    std::vector<DevPlanes> planes;

    GpuPictures() = default;
    GpuPictures(GpuPictures const&) = delete;
    GpuPictures& operator=(GpuPictures const&) = delete;

    ~GpuPictures()
    {
        for (auto& picture : planes)
        {
            releasePlanes(picture);
        }
    }
};

namespace
{
// A copy of `from` (another thread's picture, done) into `to` on this thread's stream; returns when it is done.
bool copyPlanes(DevPlanes const& from, DevPlanes& to)
{
    auto& state = nv();
    if (!ensureSlot(to, from.width, from.height))
    {
        return false;
    }
    auto const copy = [&](std::uint8_t* dst, int dstPitch, std::uint8_t const* src, int srcPitch, int bytes) {
        return cudaMemcpy2DAsync(dst, static_cast<std::size_t>(dstPitch), src, static_cast<std::size_t>(srcPitch), static_cast<std::size_t>(bytes),
                   static_cast<std::size_t>(from.height), cudaMemcpyDeviceToDevice, state.stream) == cudaSuccess;
    };
    bool const queued = copy(to.y, to.pitchY, from.y, from.pitchY, from.width) && copy(to.cb, to.pitchC, from.cb, from.pitchC, from.width / 2) &&
                        copy(to.cr, to.pitchC, from.cr, from.pitchC, from.width / 2);
    if (!queued || cudaStreamSynchronize(state.stream) != cudaSuccess)
    {
        cudaGetLastError();
        return false;
    }
    return true;
}

// Puts frame A, and B when `needB`, into slots 0 and 1, decoding only a frame the thread does not hold from
// its last call and `ahead` does not have. Returns A's slot (B is in the other); -1 when a bitstream is
// rejected or not width × height.
int loadPair(std::uint8_t const* jpegA, std::size_t sizeA, std::string const& keyA, std::uint8_t const* jpegB, std::size_t sizeB, std::string const& keyB,
    bool needB, int width, int height, GpuAhead* ahead = nullptr)
{
    auto& state = nv();
    auto holding = [&](std::string const& key) {
        for (int i = 0; i < 2; ++i)
        {
            if (!key.empty() && state.slotKey[i] == key)
            {
                return i;
            }
        }
        return -1;
    };
    // Decode into slot `index` unless it already holds `key` or `ahead` has it (frame 0: A, 1: B).
    auto load = [&](int index, std::uint8_t const* jpeg, std::size_t size, std::string const& key, int frame) {
        if (!key.empty() && state.slotKey[index] == key)
        {
            return true;
        }
        state.slotKey[index].clear();
        if (int const picture = ahead != nullptr ? ahead->take(frame) : -1; picture >= 0)
        {
            auto const& from = ahead->pictures->planes[static_cast<std::size_t>(picture)];
            bool const copied = from.width == width && from.height == height && copyPlanes(from, state.slots[index]);
            ahead->give(picture);
            if (copied)
            {
                state.slotKey[index] = key;
                return true;
            }
        }
        if (!decodeToSlot(jpeg, size, state.slots[index]) || state.slots[index].width != width || state.slots[index].height != height)
        {
            return false;
        }
        state.slotKey[index] = key;
        return true;
    };
    int a = holding(keyA);
    if (a < 0)
    {
        a = needB && holding(keyB) == 0 ? 1 : 0;
    }
    bool const decodeA = keyA.empty() || state.slotKey[a] != keyA;
    if (!load(a, jpegA, sizeA, keyA, 0))
    {
        return -1;
    }
    // One nvJPEG state decodes both frames: its staging buffers are refilled by the next decode's host phase while
    // the previous decode's copies may still be queued on the stream. Two different pictures (two cameras, or
    // a fast cut between them) can show parts of B in A; wait for A before decoding B.
    if (needB && decodeA && state.slotKey[1 - a] != keyB && cudaStreamSynchronize(state.stream) != cudaSuccess)
    {
        return -1;
    }
    if (needB && !load(1 - a, jpegB, sizeB, keyB, 1))
    {
        return -1;
    }
    return a;
}
} // namespace

// Device memory from the computing thread's stream-ordered pool, freed on the stream of the thread that
// drops the last reference: every holder has synchronised its own work with it by then.
struct GpuFlow
{
    // A → B, and B → A when the flow is bidirectional (bu null: legacy interpolation).
    float* u = nullptr;
    float* v = nullptr;
    float* bu = nullptr;
    float* bv = nullptr;
    int width = 0;
    int height = 0;

    GpuFlow() = default;
    GpuFlow(GpuFlow const&) = delete;
    GpuFlow& operator=(GpuFlow const&) = delete;

    ~GpuFlow()
    {
        devFree(u);
        devFree(v);
        devFree(bu);
        devFree(bv);
    }
};

namespace
{
// ------------------------------------------------------------------------------------------------- NVOF
// NVIDIA Optical Flow through its CUDA interface: libnvidia-opticalflow.so.1 comes with the driver (the
// container toolkit mounts it with the `video` or `compute` capability), loaded at run time so the binary
// runs without it. One session per thread (flow workers, the render worker), on that thread's stream.
struct NvofLibrary
{
    NV_OF_CUDA_API_FUNCTION_LIST api{};
    bool loaded = false;
    std::string error;
};

NvofLibrary const& nvofLibrary()
{
    static NvofLibrary const library = [] {
        NvofLibrary lib;
        void* handle = dlopen("libnvidia-opticalflow.so.1", RTLD_NOW | RTLD_LOCAL);
        if (handle == nullptr)
        {
            lib.error = "libnvidia-opticalflow.so.1 not found";
            return lib;
        }
        using Create = NV_OF_STATUS(NVOFAPI*)(uint32_t, NV_OF_CUDA_API_FUNCTION_LIST*);
        auto create = reinterpret_cast<Create>(dlsym(handle, "NvOFAPICreateInstanceCuda"));
        if (create == nullptr || create(NV_OF_API_VERSION, &lib.api) != NV_OF_SUCCESS)
        {
            lib.error = "NvOFAPICreateInstanceCuda failed";
            return lib;
        }
        lib.loaded = true;
        return lib;
    }();
    return library;
}

int envGrid()
{
    char const* text = std::getenv("REPLAY_NVOF_GRID");
    int const grid = text != nullptr ? std::atoi(text) : 0;
    return grid == 1 || grid == 2 || grid == 4 ? grid : 0;
}

NV_OF_PERF_LEVEL envPerf()
{
    char const* text = std::getenv("REPLAY_NVOF_PERF");
    std::string const level = text != nullptr ? text : "slow";
    return level == "fast" ? NV_OF_PERF_LEVEL_FAST : level == "medium" ? NV_OF_PERF_LEVEL_MEDIUM : NV_OF_PERF_LEVEL_SLOW;
}

struct Nvof
{
    NvOFHandle handle = nullptr;
    NvOFGPUBufferHandle input[2]{};
    NvOFGPUBufferHandle output[2]{};
    CUdeviceptr inputPtr[2]{};
    std::uint32_t inputPitch[2]{};
    CUdeviceptr outputPtr[2]{};
    std::uint32_t outputPitch[2]{};
    int width = 0;
    int height = 0;
    int grid = 0;
    bool failed = false;

    Nvof() = default;
    Nvof(Nvof const&) = delete;
    Nvof& operator=(Nvof const&) = delete;

    ~Nvof()
    {
        release();
    }

    void release()
    {
        auto const& api = nvofLibrary().api;
        if (handle == nullptr)
        {
            return;
        }
        for (int i = 0; i < 2; ++i)
        {
            if (input[i] != nullptr)
            {
                api.nvOFDestroyGPUBufferCuda(input[i]);
            }
            if (output[i] != nullptr)
            {
                api.nvOFDestroyGPUBufferCuda(output[i]);
            }
            input[i] = nullptr;
            output[i] = nullptr;
        }
        api.nvOFDestroy(handle);
        handle = nullptr;
        width = 0;
        height = 0;
    }

    // A session for width × height on the calling thread's stream (made once per size).
    bool ensure(int w, int h)
    {
        if (handle != nullptr && w == width && h == height)
        {
            return true;
        }
        if (failed || !nvofLibrary().loaded || !prepareNv())
        {
            return false;
        }
        release();
        auto const& api = nvofLibrary().api;
        CUcontext context = nullptr;
        cudaFree(nullptr); // the runtime's primary context is current from here on
        // cuCtxGetCurrent through the runtime: the binary does not link libcuda (it must start without a driver).
        using GetCurrent = CUresult (*)(CUcontext*);
        void* entry = nullptr;
        cudaDriverEntryPointQueryResult found{};
        if (cudaGetDriverEntryPoint("cuCtxGetCurrent", &entry, cudaEnableDefault, &found) != cudaSuccess || entry == nullptr ||
            reinterpret_cast<GetCurrent>(entry)(&context) != CUDA_SUCCESS || context == nullptr ||
            api.nvCreateOpticalFlowCuda(context, &handle) != NV_OF_SUCCESS)
        {
            handle = nullptr;
            failed = true;
            return false;
        }
        // The finest grid the hardware offers unless REPLAY_NVOF_GRID says otherwise.
        int chosen = envGrid();
        if (chosen == 0)
        {
            std::uint32_t size = 0;
            chosen = 4;
            if (api.nvOFGetCaps(handle, NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES, nullptr, &size) == NV_OF_SUCCESS && size > 0)
            {
                std::vector<std::uint32_t> grids(size);
                if (api.nvOFGetCaps(handle, NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES, grids.data(), &size) == NV_OF_SUCCESS)
                {
                    for (auto const g : grids)
                    {
                        chosen = std::min(chosen, static_cast<int>(g));
                    }
                }
            }
        }
        NV_OF_INIT_PARAMS init{};
        init.width = static_cast<std::uint32_t>(w);
        init.height = static_cast<std::uint32_t>(h);
        init.outGridSize = static_cast<NV_OF_OUTPUT_VECTOR_GRID_SIZE>(chosen);
        init.hintGridSize = NV_OF_HINT_VECTOR_GRID_SIZE_UNDEFINED;
        init.mode = NV_OF_MODE_OPTICALFLOW;
        init.perfLevel = envPerf();
        if (api.nvOFInit(handle, &init) != NV_OF_SUCCESS)
        {
            api.nvOFDestroy(handle);
            handle = nullptr;
            failed = true;
            return false;
        }
        auto const stream = reinterpret_cast<CUstream>(nv().stream);
        api.nvOFSetIOCudaStreams(handle, stream, stream);
        int const ow = (w + chosen - 1) / chosen;
        int const oh = (h + chosen - 1) / chosen;
        for (int i = 0; i < 2; ++i)
        {
            NV_OF_BUFFER_DESCRIPTOR in{static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), NV_OF_BUFFER_USAGE_INPUT, NV_OF_BUFFER_FORMAT_GRAYSCALE8};
            NV_OF_BUFFER_DESCRIPTOR out{static_cast<std::uint32_t>(ow), static_cast<std::uint32_t>(oh), NV_OF_BUFFER_USAGE_OUTPUT, NV_OF_BUFFER_FORMAT_SHORT2};
            NV_OF_CUDA_BUFFER_STRIDE_INFO stride{};
            if (api.nvOFCreateGPUBufferCuda(handle, &in, NV_OF_CUDA_BUFFER_TYPE_CUDEVICEPTR, &input[i]) != NV_OF_SUCCESS ||
                api.nvOFCreateGPUBufferCuda(handle, &out, NV_OF_CUDA_BUFFER_TYPE_CUDEVICEPTR, &output[i]) != NV_OF_SUCCESS)
            {
                release();
                failed = true;
                return false;
            }
            inputPtr[i] = api.nvOFGPUBufferGetCUdeviceptr(input[i]);
            api.nvOFGPUBufferGetStrideInfo(input[i], &stride);
            inputPitch[i] = stride.strideInfo[0].strideXInBytes;
            outputPtr[i] = api.nvOFGPUBufferGetCUdeviceptr(output[i]);
            api.nvOFGPUBufferGetStrideInfo(output[i], &stride);
            outputPitch[i] = stride.strideInfo[0].strideXInBytes;
        }
        width = w;
        height = h;
        grid = chosen;
        return true;
    }
};

Nvof& nvofState()
{
    thread_local Nvof state;
    return state;
}

std::atomic<int> nvofGridSeen{0};

// Forward and backward NVOF flow of the pair in slots a and 1 − a into `flow` (raster: the output grid).
bool nvofFlowPair(DevPlanes const& planesA, DevPlanes const& planesB, GpuFlow& flow)
{
    auto& of = nvofState();
    if (!of.ensure(planesA.width, planesA.height))
    {
        return false;
    }
    auto const& api = nvofLibrary().api;
    auto& state = nv();
    auto const copyLuma = [&](DevPlanes const& from, int i) {
        return cudaMemcpy2DAsync(reinterpret_cast<void*>(of.inputPtr[i]), of.inputPitch[i], from.y, static_cast<std::size_t>(from.pitchY),
                   static_cast<std::size_t>(from.width), static_cast<std::size_t>(from.height), cudaMemcpyDeviceToDevice, state.stream) == cudaSuccess;
    };
    if (!copyLuma(planesA, 0) || !copyLuma(planesB, 1))
    {
        return false;
    }
    for (int direction = 0; direction < 2; ++direction)
    {
        NV_OF_EXECUTE_INPUT_PARAMS in{};
        in.inputFrame = of.input[direction];
        in.referenceFrame = of.input[1 - direction];
        in.disableTemporalHints = NV_OF_TRUE;
        NV_OF_EXECUTE_OUTPUT_PARAMS out{};
        out.outputBuffer = of.output[direction];
        if (api.nvOFExecute(of.handle, &in, &out) != NV_OF_SUCCESS)
        {
            return false;
        }
    }
    int const fw = (of.width + of.grid - 1) / of.grid;
    int const fh = (of.height + of.grid - 1) / of.grid;
    std::size_t const bytes = static_cast<std::size_t>(fw) * static_cast<std::size_t>(fh) * sizeof(float);
    float* tmp = nullptr;
    if (!devAlloc(flow.u, bytes) || !devAlloc(flow.v, bytes) || !devAlloc(flow.bu, bytes) || !devAlloc(flow.bv, bytes) || !devAlloc(tmp, bytes))
    {
        devFree(tmp);
        return false;
    }
    float const invScale = 1.f / static_cast<float>(of.grid);
    float* us[2] = {flow.u, flow.bu};
    float* vs[2] = {flow.v, flow.bv};
    for (int direction = 0; direction < 2; ++direction)
    {
        nvofToFloatKernel<<<grid2(fw, fh), block2(), 0, state.stream>>>(reinterpret_cast<short2 const*>(of.outputPtr[direction]),
            static_cast<int>(of.outputPitch[direction] / sizeof(short2)), fw, fh, invScale, us[direction], vs[direction]);
        // Median-filter both components (in place through tmp).
        median3Kernel<<<grid2(fw, fh), block2(), 0, state.stream>>>(us[direction], tmp, fw, fh);
        cudaMemcpyAsync(us[direction], tmp, bytes, cudaMemcpyDeviceToDevice, state.stream);
        median3Kernel<<<grid2(fw, fh), block2(), 0, state.stream>>>(vs[direction], tmp, fw, fh);
        cudaMemcpyAsync(vs[direction], tmp, bytes, cudaMemcpyDeviceToDevice, state.stream);
    }
    devFree(tmp);
    flow.width = fw;
    flow.height = fh;
    nvofGridSeen.store(of.grid);
    return cudaGetLastError() == cudaSuccess;
}

// The motion field at phase t (bidirectional flow) on the flow raster: mu, mv (caller frees).
bool splatMotion(GpuFlow const& flow, float t, float*& mu, float*& mv)
{
    int const fw = flow.width;
    int const fh = flow.height;
    std::size_t const cells = static_cast<std::size_t>(fw) * static_cast<std::size_t>(fh);
    unsigned* best[2] = {nullptr, nullptr};
    float* u2 = nullptr;
    float* v2 = nullptr;
    mu = nullptr;
    mv = nullptr;
    auto& state = nv();
    bool ok = devAlloc(best[0], cells * sizeof(unsigned)) && devAlloc(best[1], cells * sizeof(unsigned)) && devAlloc(mu, cells * sizeof(float)) &&
              devAlloc(mv, cells * sizeof(float)) && devAlloc(u2, cells * sizeof(float)) && devAlloc(v2, cells * sizeof(float));
    if (ok)
    {
        // Empty: 0x7f7f7f7f in every cell (fillKernel's kEmpty).
        cudaMemsetAsync(best[0], 0x7f, cells * sizeof(unsigned), state.stream);
        cudaMemsetAsync(mu, 0, cells * sizeof(float), state.stream);
        cudaMemsetAsync(mv, 0, cells * sizeof(float), state.stream);
        dim3 const grid(grid2(fw, fh).x, grid2(fw, fh).y, 2);
        splatKernel<<<grid, block2(), 0, state.stream>>>(flow.u, flow.v, flow.bu, flow.bv, fw, fh, t, 0, best[0], mu, mv);
        splatKernel<<<grid, block2(), 0, state.stream>>>(flow.u, flow.v, flow.bu, flow.bv, fw, fh, t, 1, best[0], mu, mv);
        // Holes: sweeps of neighbour means (each closes a 1-cell ring); enough for disocclusions of the size
        // the motion opens at this raster, capped.
        int const sweeps = std::min(64, std::max(8, (fw + 63) / 64));
        int from = 0;
        float* fromU = mu;
        float* fromV = mv;
        float* toU = u2;
        float* toV = v2;
        for (int sweep = 0; sweep < sweeps; ++sweep)
        {
            fillKernel<<<grid2(fw, fh), block2(), 0, state.stream>>>(best[from], fromU, fromV, best[1 - from], toU, toV, fw, fh);
            from = 1 - from;
            std::swap(fromU, toU);
            std::swap(fromV, toV);
        }
        if (fromU != mu)
        {
            cudaMemcpyAsync(mu, fromU, cells * sizeof(float), cudaMemcpyDeviceToDevice, state.stream);
            cudaMemcpyAsync(mv, fromV, cells * sizeof(float), cudaMemcpyDeviceToDevice, state.stream);
        }
    }
    devFree(best[0]);
    devFree(best[1]);
    devFree(u2);
    devFree(v2);
    if (!ok)
    {
        devFree(mu);
        devFree(mv);
        mu = nullptr;
        mv = nullptr;
    }
    return ok && cudaGetLastError() == cudaSuccess;
}
} // namespace

bool nvofAvailable()
{
    // A session on a probe thread: the library, the device and its caps.
    static bool const available = [] {
        if (!nvofLibrary().loaded || cudaFlowDeviceCount() <= 0)
        {
            return false;
        }
        bool ok = false;
        std::thread probe([&] { ok = nvofState().ensure(64, 64); });
        probe.join();
        return ok;
    }();
    return available;
}

int nvofGridSize()
{
    int const seen = nvofGridSeen.load();
    return seen != 0 ? seen : envGrid();
}

int cudaFlowDeviceCount()
{
    if (replayGpuOff())
    {
        return 0;
    }
    int count = 0;
    if (cudaGetDeviceCount(&count) != cudaSuccess || count < 0)
    {
        return 0;
    }
    return count;
}

bool gpuPrepareThread(GpuPriority priority)
{
    return prepareNv(priority);
}

std::shared_ptr<GpuFlow const> gpuComputeFlow(std::uint8_t const* jpegA, std::size_t sizeA, std::string const& keyA, std::uint8_t const* jpegB,
    std::size_t sizeB, std::string const& keyB, OperatingPoint const& op, int width, int height, double& gpuSeconds)
{
    if (jpegA == nullptr || sizeA == 0 || jpegB == nullptr || sizeB == 0 || width < 2 || height < 1 || !prepareNv())
    {
        return nullptr;
    }
    int const a = loadPair(jpegA, sizeA, keyA, jpegB, sizeB, keyB, true, width, height);
    if (a < 0)
    {
        return nullptr;
    }
    auto& state = nv();
    cudaEvent_t began{};
    cudaEvent_t ended{};
    cudaEventCreate(&began);
    cudaEventCreate(&ended);
    cudaEventRecord(began, state.stream);
    float* grayA = nullptr;
    float* grayB = nullptr;
    auto flow = std::make_shared<GpuFlow>();
    if (op.source == OperatingPoint::Source::Nvof)
    {
        // Both directions always: NVOF's block vectors need the occlusion handling of the bidirectional path.
        if (!nvofFlowPair(state.slots[a], state.slots[1 - a], *flow))
        {
            flow->u = nullptr;
        }
    }
    else if (launchGray(state.slots[a], grayA) && launchGray(state.slots[1 - a], grayB))
    {
        auto const dev = computeFlowDevice(grayA, grayB, width, height, op);
        flow->u = dev.u;
        flow->v = dev.v;
        flow->width = dev.width;
        flow->height = dev.height;
        if (op.bidirectional && dev.u != nullptr)
        {
            auto const back = computeFlowDevice(grayB, grayA, width, height, op);
            flow->bu = back.u;
            flow->bv = back.v;
        }
    }
    devFree(grayA);
    devFree(grayB);
    cudaEventRecord(ended, state.stream);
    // Done before anyone else can see it: the playout never waits for a flow.
    bool const done = cudaStreamSynchronize(state.stream) == cudaSuccess && cudaGetLastError() == cudaSuccess && flow->u != nullptr;
    float ms = 0;
    cudaEventElapsedTime(&ms, began, ended);
    gpuSeconds = ms / 1000.0;
    cudaEventDestroy(began);
    cudaEventDestroy(ended);
    return done ? flow : nullptr;
}

std::shared_ptr<GpuPictures> gpuPicturesCreate(int count)
{
    auto pictures = std::make_shared<GpuPictures>();
    pictures->planes.resize(static_cast<std::size_t>(std::max(0, count)));
    return pictures;
}

bool gpuDecodePicture(GpuPictures& pictures, int index, std::uint8_t const* jpeg, std::size_t size, int width, int height)
{
    if (index < 0 || index >= static_cast<int>(pictures.planes.size()) || jpeg == nullptr || size == 0 || !prepareNv())
    {
        return false;
    }
    auto& picture = pictures.planes[static_cast<std::size_t>(index)];
    auto& state = nv();
    if (!decodeToSlot(jpeg, size, picture) || cudaStreamSynchronize(state.stream) != cudaSuccess || cudaGetLastError() != cudaSuccess)
    {
        return false;
    }
    return picture.width == width && picture.height == height;
}

bool gpuRenderFromJpeg(std::uint8_t const* jpegA, std::size_t sizeA, std::string const& keyA, std::uint8_t const* jpegB, std::size_t sizeB, std::string const& keyB,
    float phase, GpuFlow const* flow, int width, int height, GpuPicture& out, GpuAhead* ahead)
{
    if (jpegA == nullptr || sizeA == 0 || width < 2 || height < 1)
    {
        return false;
    }
    auto& state = nv();
    if (!prepareNv())
    {
        return false;
    }
    bool const needB = jpegB != nullptr && sizeB > 0 && phase > 0.001f && phase < 0.999f;
    int const a = loadPair(jpegA, sizeA, keyA, jpegB, sizeB, keyB, needB, width, height, ahead);
    if (a < 0)
    {
        return false;
    }
    auto const& planesA = state.slots[a];
    auto const& planesB = state.slots[1 - a];
    DevPlanes* source = &state.slots[a];
    if (needB)
    {
        if (!ensureSlot(state.slots[2], planesA.width, planesA.height))
        {
            return false;
        }
        float* mu = nullptr;
        float* mv = nullptr;
        if (flow != nullptr && flow->bu != nullptr && splatMotion(*flow, phase, mu, mv))
        {
            bidirKernel<<<grid2(planesA.width, planesA.height), block2(), 0, nv().stream>>>(planesA.y, planesA.cb, planesA.cr, planesB.y, planesB.cb,
                planesB.cr, planesA.pitchY, planesA.pitchC, planesB.pitchY, planesB.pitchC, planesA.width, planesA.height, flow->u, flow->v, flow->bu,
                flow->bv, mu, mv, flow->width, flow->height, phase, state.slots[2].y, state.slots[2].cb, state.slots[2].cr, state.slots[2].pitchY,
                state.slots[2].pitchC);
            devFree(mu);
            devFree(mv);
        }
        else
        {
            // Without a flow the kernel blends.
            DevFlow const f = flow != nullptr ? DevFlow{flow->u, flow->v, flow->width, flow->height} : DevFlow{};
            blendKernel<<<grid2(planesA.width, planesA.height), block2(), 0, nv().stream>>>(planesA.y, planesA.cb, planesA.cr, planesB.y, planesB.cb,
                planesB.cr, planesA.pitchY, planesA.pitchC, planesB.pitchY, planesB.pitchC, planesA.width, planesA.height, f.u, f.v, f.width, f.height,
                phase, state.slots[2].y, state.slots[2].cb, state.slots[2].cr, state.slots[2].pitchY, state.slots[2].pitchC);
        }
        source = &state.slots[2];
    }
    if (cudaStreamSynchronize(state.stream) != cudaSuccess || cudaGetLastError() != cudaSuccess)
    {
        return false;
    }
    out.v210 = downloadV210(*source);
    if (out.v210.empty())
    {
        return false;
    }
    out.serial = state.packedSerial;
    state.last = source;
    return true;
}

std::vector<std::uint8_t> gpuEncodeLast(int quality)
{
    auto& state = nv();
    if (!state.ready || state.last == nullptr)
    {
        return {};
    }
    std::vector<std::uint8_t> jpeg;
    if (!encodePlanes(*state.last, quality, jpeg))
    {
        cudaGetLastError();
        return {};
    }
    return jpeg;
}

std::vector<std::uint8_t> gpuEncodeV210(std::uint8_t const* packed, int width, int height, int rowBytes, int quality, bool lockHost)
{
    if (packed == nullptr || width < 2 || height < 1)
    {
        return {};
    }
    auto& state = nv();
    state.slotKey[0].clear();
    if (!prepareNv() || !ensureSlot(state.slots[0], width, height))
    {
        return {};
    }
    if (rowBytes <= 0)
    {
        rowBytes = static_cast<int>(v210RowBytes(width));
    }
    std::size_t const bytes = static_cast<std::size_t>(rowBytes) * static_cast<std::size_t>(height);
    state.packedSerial = 0;
    auto* device = static_cast<std::uint8_t*>(state.packed.ensure(bytes, false));
    if (device == nullptr)
    {
        return {};
    }
    // The MXL grain is page-locked on first use, so the copy is a direct DMA; when it
    // cannot be locked the driver stages the pageable copy as before. A recorder input's grains were locked when its
    // reader opened (gpuPinHost): the driver finds them locked without a call here.
    if (lockHost)
    {
        hostMemory().ensure(packed, bytes);
    }
    cudaMemcpyAsync(device, packed, bytes, cudaMemcpyHostToDevice, state.stream);
    unpackV210Kernel<<<v210Grid(width, height), 128, 0, state.stream>>>(device, rowBytes, width, height, state.slots[0].y, state.slots[0].cb, state.slots[0].cr,
        state.slots[0].pitchY, state.slots[0].pitchC);
    state.last = &state.slots[0];
    std::vector<std::uint8_t> jpeg;
    if (!encodePlanes(state.slots[0], quality, jpeg))
    {
        return {};
    }
    return jpeg;
}

std::vector<std::uint8_t> gpuEncodeFrame10(Frame10 const& frame, int quality)
{
    if (frame.width < 2 || frame.y.empty())
    {
        return {};
    }
    auto& state = nv();
    state.slotKey[0].clear();
    if (!prepareNv() || !ensureSlot(state.slots[0], frame.width, frame.height))
    {
        return {};
    }
    std::uint16_t* y = nullptr;
    std::uint16_t* cb = nullptr;
    std::uint16_t* cr = nullptr;
    std::size_t const yBytes = frame.y.size() * sizeof(std::uint16_t);
    std::size_t const cBytes = frame.cb.size() * sizeof(std::uint16_t);
    if (!devAlloc(y, yBytes) || !devAlloc(cb, cBytes) || !devAlloc(cr, cBytes))
    {
        devFree(y);
        devFree(cb);
        devFree(cr);
        return {};
    }
    cudaMemcpyAsync(y, frame.y.data(), yBytes, cudaMemcpyHostToDevice, state.stream);
    cudaMemcpyAsync(cb, frame.cb.data(), cBytes, cudaMemcpyHostToDevice, state.stream);
    cudaMemcpyAsync(cr, frame.cr.data(), cBytes, cudaMemcpyHostToDevice, state.stream);
    planes10Kernel<<<grid2(frame.width, frame.height), block2(), 0, nv().stream>>>(y, cb, cr, frame.width, frame.height, state.slots[0].y, state.slots[0].cb, state.slots[0].cr,
        state.slots[0].pitchY, state.slots[0].pitchC);
    devFree(y);
    devFree(cb);
    devFree(cr);
    state.last = &state.slots[0];
    std::vector<std::uint8_t> jpeg;
    if (!encodePlanes(state.slots[0], quality, jpeg))
    {
        return {};
    }
    return jpeg;
}

void gpuReleaseHostMemory()
{
    // No queued copy may still read the memory when it is unlocked.
    auto& state = nv();
    if (state.ready)
    {
        cudaStreamSynchronize(state.stream);
    }
    hostMemory().release();
}

std::uint8_t* gpuCanvasCreate(int width, int height, int& pitch)
{
    if (width < 2 || height < 2 || !primeDevice())
    {
        return nullptr;
    }
    void* canvas = nullptr;
    std::size_t bytes = 0;
    if (cudaMallocPitch(&canvas, &bytes, static_cast<std::size_t>(width), static_cast<std::size_t>(height + height / 2)) != cudaSuccess)
    {
        cudaGetLastError();
        return nullptr;
    }
    auto* rows = static_cast<std::uint8_t*>(canvas);
    auto const stream = copyStream();
    bool const black = stream != nullptr &&
                       cudaMemset2DAsync(rows, bytes, 16, static_cast<std::size_t>(width), static_cast<std::size_t>(height), stream) == cudaSuccess &&
                       cudaMemset2DAsync(rows + bytes * static_cast<std::size_t>(height), bytes, 128, static_cast<std::size_t>(width),
                           static_cast<std::size_t>(height / 2), stream) == cudaSuccess &&
                       cudaStreamSynchronize(stream) == cudaSuccess;
    if (!black)
    {
        cudaFree(canvas);
        return nullptr;
    }
    pitch = static_cast<int>(bytes);
    return rows;
}

void gpuCanvasDestroy(std::uint8_t* canvas)
{
    if (canvas != nullptr)
    {
        cudaFree(canvas);
    }
}

bool gpuCanvasDrawLast(std::uint8_t* canvas, int pitch, int height, int x, int y, int w, int h)
{
    auto& state = nv();
    if (canvas == nullptr || !state.ready || state.last == nullptr || w < 2 || h < 2)
    {
        return false;
    }
    auto const& planes = *state.last;
    dim3 const block(16, 8);
    dim3 const grid((static_cast<unsigned>(w / 2) + 15) / 16, (static_cast<unsigned>(h / 2) + 7) / 8);
    // Queued behind the thread's own work on its stream, which also orders the next use of the planes after it.
    mosaicTileKernel<<<grid, block, 0, state.stream>>>(planes.y, planes.cb, planes.cr, planes.pitchY, planes.pitchC, planes.width, planes.height, canvas,
        pitch, height, x, y, w, h);
    return cudaGetLastError() == cudaSuccess;
}

struct GpuTileRing
{
    // One slot: an NV12 picture of width × height (pitch width), luma then interleaved CbCr. `frameNs` 0: empty or
    // being written; `done` is recorded on the writer's stream after the scale, and a reader's stream waits for it.
    // A slot with readers is not written.
    struct Slot
    {
        std::uint64_t frameNs = 0;
        int readers = 0;
        cudaEvent_t done{};
    };
    struct Camera
    {
        std::vector<Slot> slots;
        std::size_t next = 0;
    };
    int width = 0;
    int height = 0;
    std::size_t slotBytes = 0;
    std::uint8_t* memory = nullptr;
    std::vector<Camera> cameras;
    std::mutex mutex;

    GpuTileRing() = default;
    GpuTileRing(GpuTileRing const&) = delete;
    GpuTileRing& operator=(GpuTileRing const&) = delete;
    ~GpuTileRing()
    {
        // Nobody writes or reads any more: the engine and the mosaics that hold it are gone. A kernel still queued on a
        // recorder's stream finishes before the memory goes (cudaFree synchronises the device).
        for (auto& camera : cameras)
        {
            for (auto& slot : camera.slots)
            {
                if (slot.done != nullptr)
                {
                    cudaEventDestroy(slot.done);
                }
            }
        }
        if (memory != nullptr)
        {
            cudaFree(memory);
        }
    }

    [[nodiscard]] std::uint8_t* at(std::size_t camera, std::size_t slot) const
    {
        return memory + (camera * cameras[camera].slots.size() + slot) * slotBytes;
    }
};

std::shared_ptr<GpuTileRing> gpuTileRingCreate(int cameras, int slots, int width, int height)
{
    if (cameras < 1 || slots < 1 || width < 2 || height < 2 || (width & 1) != 0 || (height & 1) != 0 || !primeDevice())
    {
        return nullptr;
    }
    auto ring = std::make_shared<GpuTileRing>();
    ring->width = width;
    ring->height = height;
    ring->slotBytes = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 3 / 2;
    void* memory = nullptr;
    if (cudaMalloc(&memory, ring->slotBytes * static_cast<std::size_t>(cameras) * static_cast<std::size_t>(slots)) != cudaSuccess)
    {
        cudaGetLastError();
        return nullptr;
    }
    ring->memory = static_cast<std::uint8_t*>(memory);
    ring->cameras.resize(static_cast<std::size_t>(cameras));
    for (auto& camera : ring->cameras)
    {
        camera.slots.resize(static_cast<std::size_t>(slots));
        for (auto& slot : camera.slots)
        {
            if (cudaEventCreateWithFlags(&slot.done, cudaEventDisableTiming) != cudaSuccess)
            {
                cudaGetLastError();
                return nullptr;
            }
        }
    }
    return ring;
}

int gpuTileRingWidth(GpuTileRing const& ring)
{
    return ring.width;
}

int gpuTileRingHeight(GpuTileRing const& ring)
{
    return ring.height;
}

bool gpuTileRingPut(GpuTileRing& ring, int camera, std::uint64_t frameNs)
{
    auto& state = nv();
    if (!state.ready || state.last == nullptr || camera < 0 || camera >= static_cast<int>(ring.cameras.size()) || frameNs == 0)
    {
        return false;
    }
    auto& cam = ring.cameras[static_cast<std::size_t>(camera)];
    GpuTileRing::Slot* slot = nullptr;
    std::uint8_t* target = nullptr;
    {
        std::lock_guard lock{ring.mutex};
        auto& oldest = cam.slots[cam.next];
        if (oldest.readers > 0)
        {
            // Being copied out: this grain stays out of the ring (a synced tile then decodes it).
            return false;
        }
        oldest.frameNs = 0;
        slot = &oldest;
        target = ring.at(static_cast<std::size_t>(camera), cam.next);
        cam.next = (cam.next + 1) % cam.slots.size();
    }
    auto const& planes = *state.last;
    dim3 const block(16, 8);
    dim3 const grid((static_cast<unsigned>(ring.width / 2) + 15) / 16, (static_cast<unsigned>(ring.height / 2) + 7) / 8);
    // Queued behind the encode on the recorder's stream, which also orders the next grain's use of the planes after it.
    mosaicTileKernel<<<grid, block, 0, state.stream>>>(planes.y, planes.cb, planes.cr, planes.pitchY, planes.pitchC, planes.width, planes.height, target,
        ring.width, ring.height, 0, 0, ring.width, ring.height);
    bool const queued = cudaGetLastError() == cudaSuccess && cudaEventRecord(slot->done, state.stream) == cudaSuccess;
    if (!queued)
    {
        cudaGetLastError();
        return false;
    }
    std::lock_guard lock{ring.mutex};
    slot->frameNs = frameNs;
    return true;
}

bool gpuTileRingGet(GpuTileRing& ring, int camera, std::uint64_t frameNs, std::uint64_t toleranceNs, std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma,
    int chromaPitch)
{
    if (camera < 0 || camera >= static_cast<int>(ring.cameras.size()) || frameNs == 0 || luma == nullptr || chroma == nullptr || !prepareNv(GpuPriority::Flow))
    {
        return false;
    }
    auto& state = nv();
    auto& cam = ring.cameras[static_cast<std::size_t>(camera)];
    GpuTileRing::Slot* slot = nullptr;
    std::uint8_t const* source = nullptr;
    {
        std::lock_guard lock{ring.mutex};
        // The nearest grain within the tolerance (the exact one first), newest first: a synced pick is most often a
        // few seconds back.
        auto const n = cam.slots.size();
        std::uint64_t best = toleranceNs + 1;
        std::size_t found = n;
        for (std::size_t k = 1; k <= n && best != 0; ++k)
        {
            auto const i = (cam.next + n - k) % n;
            auto const at = cam.slots[i].frameNs;
            if (at == 0)
            {
                continue;
            }
            auto const distance = at > frameNs ? at - frameNs : frameNs - at;
            if (distance < best)
            {
                best = distance;
                found = i;
            }
        }
        if (found < n)
        {
            slot = &cam.slots[found];
            source = ring.at(static_cast<std::size_t>(camera), found);
            ++slot->readers;
        }
    }
    if (slot == nullptr)
    {
        return false;
    }
    auto const w = static_cast<std::size_t>(ring.width);
    auto const h = static_cast<std::size_t>(ring.height);
    bool const copied = cudaStreamWaitEvent(state.stream, slot->done, 0) == cudaSuccess &&
                        cudaMemcpy2DAsync(luma, static_cast<std::size_t>(lumaPitch), source, w, w, h, cudaMemcpyDeviceToDevice, state.stream) == cudaSuccess &&
                        cudaMemcpy2DAsync(chroma, static_cast<std::size_t>(chromaPitch), source + w * h, w, w, h / 2, cudaMemcpyDeviceToDevice, state.stream) ==
                            cudaSuccess &&
                        cudaStreamSynchronize(state.stream) == cudaSuccess;
    if (!copied)
    {
        cudaGetLastError();
    }
    std::lock_guard lock{ring.mutex};
    --slot->readers;
    return copied;
}

bool gpuV210ToNv12(std::uint8_t const* v210, int width, int height, std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma, int chromaPitch,
    int dstWidth, int dstHeight)
{
    if (v210 == nullptr || width < 2 || height < 2 || dstWidth < 2 || dstHeight < 2 || !prepareNv())
    {
        return false;
    }
    auto& state = nv();
    // slots[2] is free on this thread (the encoder's: it renders nothing).
    if (!ensureSlot(state.slots[2], width, height))
    {
        return false;
    }
    auto const rowBytes = static_cast<int>(v210RowBytes(width));
    std::size_t const bytes = static_cast<std::size_t>(rowBytes) * static_cast<std::size_t>(height);
    state.packedSerial = 0;
    auto* device = static_cast<std::uint8_t*>(state.packed.ensure(bytes, false));
    auto* staging = static_cast<std::uint8_t*>(state.pinned.ensure(bytes, true));
    if (device == nullptr || staging == nullptr)
    {
        return false;
    }
    // Through page-locked staging: the picture is a shared buffer that is not locked itself.
    std::memcpy(staging, v210, bytes);
    cudaMemcpyAsync(device, staging, bytes, cudaMemcpyHostToDevice, state.stream);
    unpackV210Kernel<<<v210Grid(width, height), 128, 0, state.stream>>>(device, rowBytes, width, height, state.slots[2].y, state.slots[2].cb,
        state.slots[2].cr, state.slots[2].pitchY, state.slots[2].pitchC);
    dim3 const block(16, 8);
    dim3 const grid((static_cast<unsigned>(dstWidth / 2) + 15) / 16, (static_cast<unsigned>(dstHeight / 2) + 7) / 8);
    nv12ScaleKernel<<<grid, block, 0, state.stream>>>(state.slots[2].y, state.slots[2].cb, state.slots[2].cr, state.slots[2].pitchY,
        state.slots[2].pitchC, width, height, luma, lumaPitch, chroma, chromaPitch, dstWidth, dstHeight);
    // NVENC reads the frame on its own stream: done here.
    return cudaStreamSynchronize(state.stream) == cudaSuccess && cudaGetLastError() == cudaSuccess;
}

bool gpuJpegToNv12(std::uint8_t const* jpeg, std::size_t size, std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma, int chromaPitch, int width,
    int height)
{
    if (jpeg == nullptr || size == 0 || width < 2 || height < 2 || !prepareNv())
    {
        return false;
    }
    auto& state = nv();
    state.slotKey[0].clear();
    if (!decodeToSlot(jpeg, size, state.slots[0]))
    {
        return false;
    }
    auto const& planes = state.slots[0];
    dim3 const block(16, 8);
    dim3 const grid((static_cast<unsigned>(width / 2) + 15) / 16, (static_cast<unsigned>(height / 2) + 7) / 8);
    nv12ScaleKernel<<<grid, block, 0, state.stream>>>(planes.y, planes.cb, planes.cr, planes.pitchY, planes.pitchC, planes.width, planes.height, luma,
        lumaPitch, chroma, chromaPitch, width, height);
    return cudaStreamSynchronize(state.stream) == cudaSuccess && cudaGetLastError() == cudaSuccess;
}

bool gpuCopyRows(void* dst, std::size_t dstPitch, void const* src, std::size_t srcPitch, std::size_t bytes, std::size_t rows)
{
    auto const stream = copyStream();
    if (stream == nullptr || dst == nullptr || src == nullptr)
    {
        return false;
    }
    if (cudaMemcpy2DAsync(dst, dstPitch, src, srcPitch, bytes, rows, cudaMemcpyDefault, stream) != cudaSuccess || cudaStreamSynchronize(stream) != cudaSuccess)
    {
        cudaGetLastError();
        return false;
    }
    return true;
}

bool gpuDeviceUuid(std::uint8_t uuid[16])
{
    if (!primeDevice() || cudaFree(nullptr) != cudaSuccess)
    {
        cudaGetLastError();
        return false;
    }
    cudaDeviceProp props{};
    if (cudaGetDeviceProperties(&props, 0) != cudaSuccess)
    {
        cudaGetLastError();
        return false;
    }
    std::memcpy(uuid, props.uuid.bytes, 16);
    return true;
}

int gpuWriteDeviceGrain(std::uint64_t device, std::uint8_t const* host, std::size_t bytes, std::uint64_t serial)
{
    if (device == 0 || bytes == 0 || !prepareNv())
    {
        return 0;
    }
    auto& state = nv();
    auto* out = reinterpret_cast<void*>(static_cast<std::uintptr_t>(device));
    int how = 0;
    if (serial != 0 && serial == state.packedSerial && state.packed.ptr != nullptr && bytes <= state.packedBytes)
    {
        how = cudaMemcpyAsync(out, state.packed.ptr, bytes, cudaMemcpyDeviceToDevice, state.stream) == cudaSuccess ? 1 : 0;
    }
    else if (host != nullptr)
    {
        // Through page-locked staging (a full-speed DMA): the source is a picture or a grain that is not locked.
        auto* staging = static_cast<std::uint8_t*>(state.upload.ensure(bytes, true));
        if (staging == nullptr)
        {
            return 0;
        }
        std::memcpy(staging, host, bytes);
        how = cudaMemcpyAsync(out, staging, bytes, cudaMemcpyHostToDevice, state.stream) == cudaSuccess ? 2 : 0;
    }
    // The slot is published only after the copy is done.
    if (how == 0 || cudaStreamSynchronize(state.stream) != cudaSuccess || cudaGetLastError() != cudaSuccess)
    {
        cudaGetLastError();
        return 0;
    }
    return how;
}

bool gpuUnpackV210Device(std::uint64_t device, int width, int height, int rowBytes)
{
    if (device == 0 || width < 2 || height < 1)
    {
        return false;
    }
    auto& state = nv();
    state.slotKey[0].clear();
    state.last = nullptr;
    if (!prepareNv() || !ensureSlot(state.slots[0], width, height))
    {
        return false;
    }
    if (rowBytes <= 0)
    {
        rowBytes = static_cast<int>(v210RowBytes(width));
    }
    // The unpack is the copy out of the slot (about 0.05 ms for 1080p): the picture is the thread's own after it.
    unpackV210Kernel<<<v210Grid(width, height), 128, 0, state.stream>>>(reinterpret_cast<std::uint8_t const*>(static_cast<std::uintptr_t>(device)), rowBytes,
        width, height, state.slots[0].y, state.slots[0].cb, state.slots[0].cr, state.slots[0].pitchY, state.slots[0].pitchC);
    if (cudaGetLastError() != cudaSuccess || cudaStreamSynchronize(state.stream) != cudaSuccess)
    {
        cudaGetLastError();
        return false;
    }
    state.last = &state.slots[0];
    return true;
}

void gpuWarmRecorder(int width, int height, int quality)
{
    if (width < 2 || height < 2 || !prepareNv(GpuPriority::Record))
    {
        return;
    }
    auto& state = nv();
    if (!ensureSlot(state.slots[0], width, height))
    {
        return;
    }
    // The host path's upload buffer, and nvJPEG's buffers at the picture's size (allocated by its first encode).
    state.packed.ensure(static_cast<std::size_t>(v210RowBytes(width)) * static_cast<std::size_t>(height), false);
    auto const& p = state.slots[0];
    cudaMemsetAsync(p.y, 64, static_cast<std::size_t>(p.pitchY) * static_cast<std::size_t>(height), state.stream);
    cudaMemsetAsync(p.cb, 128, static_cast<std::size_t>(p.pitchC) * static_cast<std::size_t>(height), state.stream);
    cudaMemsetAsync(p.cr, 128, static_cast<std::size_t>(p.pitchC) * static_cast<std::size_t>(height), state.stream);
    std::vector<std::uint8_t> jpeg;
    encodePlanes(state.slots[0], quality, jpeg);
    cudaStreamSynchronize(state.stream);
    cudaGetLastError();
    state.last = nullptr;
}

std::vector<std::uint8_t> gpuDownloadLast()
{
    auto& state = nv();
    if (!state.ready || state.last == nullptr)
    {
        return {};
    }
    auto v210 = downloadV210(*state.last);
    cudaGetLastError();
    return v210;
}

struct GpuHostPins
{
    std::vector<std::pair<void const*, std::size_t>> ranges;
    // Locked by this set (not by someone else before).
    std::vector<void const*> owned;
    std::atomic<std::size_t> done{0};
    std::atomic<bool> stop{false};
    std::mutex mutex;
    std::thread thread;
};

std::shared_ptr<GpuHostPins> gpuPinHost(std::vector<std::pair<void const*, std::size_t>> ranges)
{
    if (ranges.empty() || !primeDevice())
    {
        return nullptr;
    }
    auto pins = std::make_shared<GpuHostPins>();
    pins->ranges = std::move(ranges);
    pins->thread = std::thread([raw = pins.get()] {
        static int const readOnly = [] {
            int value = 0;
            if (cudaDeviceGetAttribute(&value, cudaDevAttrHostRegisterReadOnlySupported, 0) != cudaSuccess)
            {
                cudaGetLastError();
                return 0;
            }
            return value;
        }();
        unsigned const flags = cudaHostRegisterPortable | (readOnly != 0 ? cudaHostRegisterReadOnly : 0u);
        for (auto const& [ptr, bytes] : raw->ranges)
        {
            if (raw->stop.load())
            {
                break;
            }
            cudaError_t const err = cudaHostRegister(const_cast<void*>(ptr), bytes, flags);
            if (err == cudaSuccess)
            {
                std::lock_guard lock{raw->mutex};
                raw->owned.push_back(ptr);
            }
            else
            {
                cudaGetLastError();
            }
            raw->done.fetch_add(1);
        }
    });
    return pins;
}

void gpuUnpinHost(std::shared_ptr<GpuHostPins>& pins)
{
    if (!pins)
    {
        return;
    }
    pins->stop.store(true);
    if (pins->thread.joinable())
    {
        pins->thread.join();
    }
    for (auto const* ptr : pins->owned)
    {
        cudaHostUnregister(const_cast<void*>(ptr));
    }
    cudaGetLastError();
    pins.reset();
}

std::size_t gpuPinnedCount(GpuHostPins const& pins)
{
    return pins.done.load();
}

namespace
{
// A v210 picture about as costly to code as a camera's: gradients with a little noise in the low bits.
std::vector<std::uint8_t> benchmarkPicture(int width, int height, int rowBytes)
{
    std::vector<std::uint8_t> out(static_cast<std::size_t>(rowBytes) * static_cast<std::size_t>(height), 0);
    std::uint32_t seed = 0x12345678u;
    auto noise = [&seed] {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 24) & 0x1fu;
    };
    for (int y = 0; y < height; ++y)
    {
        auto* row = reinterpret_cast<std::uint32_t*>(out.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(rowBytes));
        int const words = (width + 5) / 6 * 4;
        for (int w = 0; w < words; ++w)
        {
            std::uint32_t const base = static_cast<std::uint32_t>(64 + (w * 3 + y) % 800);
            std::uint32_t const a = std::min<std::uint32_t>(1019, base + noise());
            std::uint32_t const b = std::min<std::uint32_t>(1019, 512 + ((y / 8) % 64) + noise());
            std::uint32_t const c = std::min<std::uint32_t>(1019, base / 2 + 200 + noise());
            row[w] = a | (b << 10) | (c << 20);
        }
    }
    return out;
}
} // namespace

EncodeBenchmark gpuEncodeBenchmark(int width, int height, int quality, int threads, int perThread)
{
    EncodeBenchmark out;
    if (width < 2 || height < 2 || threads < 1 || perThread < 1 || !primeDevice())
    {
        return out;
    }
    int const rowBytes = static_cast<int>(v210RowBytes(width));
    auto const picture = benchmarkPicture(width, height, rowBytes);
    // Each run's threads: own GPU state (as a recorder input's), the picture uploaded once, then unpacked from device
    // memory and encoded as from a GPU copy's slot.
    auto run = [&](int count, int grains) -> double {
        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        std::atomic<int> failed{0};
        std::vector<std::thread> pool;
        std::vector<double> took(static_cast<std::size_t>(count), 0.0);
        for (int t = 0; t < count; ++t)
        {
            pool.emplace_back([&, t] {
                void* device = nullptr;
                bool ok = gpuPrepareThread(GpuPriority::Record) && cudaMalloc(&device, picture.size()) == cudaSuccess &&
                          cudaMemcpy(device, picture.data(), picture.size(), cudaMemcpyHostToDevice) == cudaSuccess;
                auto const address = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(device));
                // Two to warm up (nvJPEG's buffers).
                for (int i = 0; ok && i < 2; ++i)
                {
                    ok = gpuUnpackV210Device(address, width, height, rowBytes) && !gpuEncodeLast(quality).empty();
                }
                ready.fetch_add(1);
                while (!go.load())
                {
                    std::this_thread::yield();
                }
                auto const start = std::chrono::steady_clock::now();
                for (int i = 0; ok && i < grains; ++i)
                {
                    ok = gpuUnpackV210Device(address, width, height, rowBytes) && !gpuEncodeLast(quality).empty();
                }
                took[static_cast<std::size_t>(t)] = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                if (!ok)
                {
                    failed.fetch_add(1);
                }
                if (device != nullptr)
                {
                    cudaFree(device);
                }
                cudaGetLastError();
            });
        }
        while (ready.load() < count)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        go.store(true);
        for (auto& thread : pool)
        {
            thread.join();
        }
        return failed.load() == 0 ? *std::max_element(took.begin(), took.end()) : 0.0;
    };
    double const alone = run(1, perThread);
    if (alone <= 0)
    {
        return out;
    }
    out.msPerGrain = 1000.0 * alone / perThread;
    double const together = run(threads, perThread);
    if (together <= 0)
    {
        return out;
    }
    out.threads = threads;
    out.grainsPerSecond = static_cast<double>(threads) * perThread / together;
    return out;
}

void* gpuContext()
{
    if (!primeDevice())
    {
        return nullptr;
    }
    // Any runtime call makes the primary context current on this thread.
    cudaFree(nullptr);
    void* entry = nullptr;
    cudaDriverEntryPointQueryResult found{};
    if (cudaGetDriverEntryPointByVersion("cuCtxGetCurrent", &entry, 12000, cudaEnableDefault, &found) != cudaSuccess || entry == nullptr)
    {
        cudaGetLastError();
        return nullptr;
    }
    CUcontext context = nullptr;
    return reinterpret_cast<CUresult (*)(CUcontext*)>(entry)(&context) == CUDA_SUCCESS ? context : nullptr;
}
} // namespace replay
