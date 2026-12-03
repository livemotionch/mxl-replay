// SPDX-License-Identifier: GPL-3.0-or-later
// mxl-replay-rife: renders in-between pictures with RIFE (Practical-RIFE 4.x, ONNX through ONNX Runtime,
// CUDA execution provider) for a clip render (SPECIFICATION.md §7.4, render ahead). The replay runs it as a
// child process: it reads stored pictures (JPEG or VMX, 10-bit 4:2:2) and writes stored pictures, so the
// result plays like any recorded frame.
//
//   mxl-replay-rife --model rife.onnx --manifest jobs.txt [--quality 92] [--device 0] [--cpu] [--raw]
//
// JPEG pictures stay on the GPU when the binary has CUDA and a device is there (docs/plans/remote-workers.md §9.3):
// nvJPEG decodes into device memory, a kernel converts 4:2:2 to the model's RGB input, ONNX Runtime reads and writes
// device memory (IoBinding), a kernel converts back and nvJPEG encodes. VMX pictures, a JPEG nvJPEG rejects, and
// machines without the GPU path convert on the CPU as before (logged once). `--cpu` forces the CPU conversion,
// `--raw` writes the 8-bit 4:2:2 planes (Y, Cb, Cr) instead of a picture: both for comparisons.
//
// The manifest has one picture per line: "<A> <B> <phase> <out>" (paths without spaces; phase in (0, 1)).
// Progress goes to stdout as "progress <done> <total>" lines; errors to stderr; exit status 0 when every
// picture was written.
//
// The model is vs-mlrt's "rife_v2" export: one input [1, 7, H, W] (A as RGB 0..1, B as RGB, the timestep as
// a plane) and one output [1, 3, H, W] (RGB 0..1); it pads to its own multiple internally.
// Copyright (C) 2026 the mxl-replay authors

#include "flow/cuda_flow.hpp"
#include "media/picture.hpp"
#include "media/vmx.hpp"

#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace
{
using replay::Frame10;

struct Job
{
    std::string a;
    std::string b;
    float phase = 0.5f;
    std::string out;
};

std::vector<std::uint8_t> readFile(std::string const& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

bool writeFile(std::string const& path, std::vector<std::uint8_t> const& bytes)
{
    std::string const tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<char const*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!out)
        {
            return false;
        }
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

// BT.709 limited range, 10 bit: Y 64..940, C 64..960 (centre 512).
void toRgb(Frame10 const& f, float* r, float* g, float* b)
{
    int const w = f.width;
    int const h = f.height;
    int const cw = w / 2;
    for (int y = 0; y < h; ++y)
    {
        for (int x = 0; x < w; ++x)
        {
            float const Y = (static_cast<float>(f.y[static_cast<std::size_t>(y * w + x)]) - 64.f) / 876.f;
            // Chroma sits on even luma columns: odd ones take the mean of their neighbours.
            int const c0 = std::min(x / 2, cw - 1);
            int const c1 = (x & 1) != 0 ? std::min(c0 + 1, cw - 1) : c0;
            auto chroma = [&](std::vector<std::uint16_t> const& plane) {
                float const v0 = plane[static_cast<std::size_t>(y * cw + c0)];
                float const v1 = plane[static_cast<std::size_t>(y * cw + c1)];
                return ((v0 + v1) * 0.5f - 512.f) / 896.f;
            };
            float const Cb = chroma(f.cb);
            float const Cr = chroma(f.cr);
            std::size_t const i = static_cast<std::size_t>(y * w + x);
            r[i] = std::clamp(Y + 1.5748f * Cr, 0.f, 1.f);
            g[i] = std::clamp(Y - 0.1873f * Cb - 0.4681f * Cr, 0.f, 1.f);
            b[i] = std::clamp(Y + 1.8556f * Cb, 0.f, 1.f);
        }
    }
}

Frame10 fromRgb(float const* r, float const* g, float const* b, int w, int h)
{
    Frame10 f;
    f.allocate(w, h);
    int const cw = w / 2;
    auto clamp10 = [](float v, float lo, float hi) { return static_cast<std::uint16_t>(std::lround(std::clamp(v, lo, hi))); };
    for (int y = 0; y < h; ++y)
    {
        for (int cx = 0; cx < cw; ++cx)
        {
            float cbSum = 0.f;
            float crSum = 0.f;
            for (int k = 0; k < 2; ++k)
            {
                int const x = cx * 2 + k;
                std::size_t const i = static_cast<std::size_t>(y * w + x);
                float const R = r[i];
                float const G = g[i];
                float const B = b[i];
                float const Y = 0.2126f * R + 0.7152f * G + 0.0722f * B;
                f.y[i] = clamp10(64.f + Y * 876.f, 4.f, 1019.f);
                cbSum += (B - Y) / 1.8556f;
                crSum += (R - Y) / 1.5748f;
            }
            std::size_t const c = static_cast<std::size_t>(y * cw + cx);
            f.cb[c] = clamp10(512.f + cbSum * 0.5f * 896.f, 4.f, 1019.f);
            f.cr[c] = clamp10(512.f + crSum * 0.5f * 896.f, 4.f, 1019.f);
        }
    }
    return f;
}

bool decodeFile(std::string const& path, Frame10& frame)
{
    auto const bytes = readFile(path);
    return !bytes.empty() && replay::decodePicture422(bytes.data(), bytes.size(), frame);
}

// The 8-bit planes the JPEG encoder takes (10-bit >> 2), packed: Y, Cb, Cr.
std::vector<std::uint8_t> rawPlanes(Frame10 const& f)
{
    std::vector<std::uint8_t> out;
    out.reserve(f.y.size() + f.cb.size() + f.cr.size());
    for (auto const* plane : {&f.y, &f.cb, &f.cr})
    {
        for (auto const v : *plane)
        {
            out.push_back(static_cast<std::uint8_t>(v >> 2));
        }
    }
    return out;
}

// Decodes A and B on the GPU into slots 0 and 1. False (the caller converts on the CPU) for VMX, a JPEG nvJPEG
// rejects, or a size mismatch.
bool gpuDecodePair(std::vector<std::uint8_t> const& a, std::vector<std::uint8_t> const& b, int& width, int& height, std::string& why)
{
    if (a.empty() || b.empty())
    {
        why = "unreadable picture";
        return false;
    }
    if (replay::isVmxPicture(a.data(), a.size()) || replay::isVmxPicture(b.data(), b.size()))
    {
        why = "VMX pictures";
        return false;
    }
    int wb = 0;
    int hb = 0;
    if (!replay::gpuDecodeToSlot(a.data(), a.size(), 0, width, height) || !replay::gpuDecodeToSlot(b.data(), b.size(), 1, wb, hb))
    {
        why = "nvJPEG rejected a picture";
        return false;
    }
    if (wb != width || hb != height || (width % 2) != 0)
    {
        why = "picture sizes";
        return false;
    }
    return true;
}
} // namespace

int main(int argc, char** argv)
{
    std::string model;
    std::string manifest;
    int quality = 92;
    int device = 0;
    bool forceCpu = false;
    bool raw = false;
    for (int i = 1; i < argc; ++i)
    {
        std::string const arg = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string{}; };
        if (arg == "--model")
        {
            model = next();
        }
        else if (arg == "--manifest")
        {
            manifest = next();
        }
        else if (arg == "--quality")
        {
            quality = std::clamp(std::atoi(next().c_str()), 1, 100);
        }
        else if (arg == "--device")
        {
            device = std::atoi(next().c_str());
        }
        else if (arg == "--cpu")
        {
            forceCpu = true;
        }
        else if (arg == "--raw")
        {
            raw = true;
        }
        else
        {
            std::cerr << "usage: mxl-replay-rife --model rife.onnx --manifest jobs.txt [--quality 92] [--device 0] [--cpu] [--raw]\n";
            return 2;
        }
    }
    if (model.empty() || manifest.empty())
    {
        std::cerr << "usage: mxl-replay-rife --model rife.onnx --manifest jobs.txt [--quality 92] [--device 0] [--cpu] [--raw]\n";
        return 2;
    }
    std::vector<Job> jobs;
    {
        std::ifstream in(manifest);
        std::string line;
        while (std::getline(in, line))
        {
            std::istringstream fields(line);
            Job job;
            if (fields >> job.a >> job.b >> job.phase >> job.out)
            {
                jobs.push_back(job);
            }
        }
    }
    if (jobs.empty())
    {
        std::cerr << "no pictures in " << manifest << "\n";
        return 1;
    }
    try
    {
        // The GPU path: the thread's stream and nvJPEG first, so the device flags (blocking sync) are set before
        // ONNX Runtime creates the context, and ORT runs on the same stream.
        void* const stream = forceCpu ? nullptr : (replay::gpuPrepareThread(replay::GpuPriority::Flow) ? replay::gpuStream() : nullptr);
        if (!forceCpu && stream == nullptr)
        {
            std::cerr << "no CUDA device or nvJPEG for this helper: colour conversion and JPEG coding on the CPU\n";
        }
        Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "mxl-replay-rife");
        Ort::SessionOptions options;
        options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        OrtCUDAProviderOptions cuda{};
        cuda.device_id = device;
        // The model's shapes change only with the picture size: let cuDNN search its best algorithms once.
        cuda.cudnn_conv_algo_search = OrtCudnnConvAlgoSearchExhaustive;
        if (stream != nullptr)
        {
            cuda.has_user_compute_stream = 1;
            cuda.user_compute_stream = stream;
        }
        options.AppendExecutionProvider_CUDA(cuda);
        Ort::Session session(env, model.c_str(), options);
        Ort::AllocatorWithDefaultOptions allocator;
        auto const inputName = session.GetInputNameAllocated(0, allocator);
        auto const outputName = session.GetOutputNameAllocated(0, allocator);
        char const* inputNames[] = {inputName.get()};
        char const* outputNames[] = {outputName.get()};
        auto const memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::MemoryInfo const deviceMemory("Cuda", OrtDeviceAllocator, device, OrtMemTypeDefault);
        std::optional<Ort::Allocator> deviceAllocator;
        if (stream != nullptr)
        {
            deviceAllocator.emplace(session, deviceMemory);
        }

        replay::PictureSettings settings;
        settings.jpegQuality = quality;
        // Consecutive in-betweens share their pair: A and B are converted once per pair.
        std::string heldA;
        std::string heldB;
        bool heldOnGpu = false;
        std::vector<float> input;
        Ort::Value deviceInput{nullptr};
        int width = 0;
        int height = 0;
        bool cpuLogged = false;
        std::size_t gpuPictures = 0;
        auto const started = std::chrono::steady_clock::now();
        for (std::size_t n = 0; n < jobs.size(); ++n)
        {
            auto const& job = jobs[n];
            if (job.a != heldA || job.b != heldB)
            {
                heldOnGpu = false;
                if (stream != nullptr)
                {
                    auto const bytesA = readFile(job.a);
                    auto const bytesB = readFile(job.b);
                    std::string why;
                    int w = 0;
                    int h = 0;
                    if (gpuDecodePair(bytesA, bytesB, w, h, why))
                    {
                        std::size_t const plane = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
                        if (w != width || h != height || !deviceInput)
                        {
                            std::int64_t const shape[] = {1, 7, h, w};
                            deviceInput = Ort::Value::CreateTensor<float>(*deviceAllocator, shape, 4);
                        }
                        width = w;
                        height = h;
                        float* data = deviceInput.GetTensorMutableData<float>();
                        heldOnGpu = replay::gpuSlotToRgb(0, data, plane) && replay::gpuSlotToRgb(1, data + plane * 3, plane);
                        if (!heldOnGpu)
                        {
                            why = "conversion failed";
                        }
                    }
                    if (!heldOnGpu && !cpuLogged)
                    {
                        std::cerr << "converting on the CPU from " << job.a << " (" << why << ")\n";
                        cpuLogged = true;
                    }
                }
                if (!heldOnGpu)
                {
                    Frame10 a;
                    Frame10 b;
                    if (!decodeFile(job.a, a) || !decodeFile(job.b, b) || a.width != b.width || a.height != b.height)
                    {
                        std::cerr << "cannot read " << job.a << " / " << job.b << "\n";
                        return 1;
                    }
                    width = a.width;
                    height = a.height;
                    std::size_t const plane = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
                    input.assign(plane * 7, 0.f);
                    toRgb(a, &input[0], &input[plane], &input[plane * 2]);
                    toRgb(b, &input[plane * 3], &input[plane * 4], &input[plane * 5]);
                }
                heldA = job.a;
                heldB = job.b;
            }
            std::size_t const plane = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
            float const phase = std::clamp(job.phase, 0.f, 1.f);
            std::vector<std::uint8_t> bytes;
            if (heldOnGpu)
            {
                float* data = deviceInput.GetTensorMutableData<float>();
                if (!replay::gpuFillFloat(data + plane * 6, plane, phase))
                {
                    std::cerr << "cuda: cannot fill the timestep\n";
                    return 1;
                }
                Ort::IoBinding binding(session);
                binding.BindInput(inputNames[0], deviceInput);
                binding.BindOutput(outputNames[0], deviceMemory);
                session.Run(Ort::RunOptions{nullptr}, binding);
                binding.SynchronizeOutputs();
                auto outputs = binding.GetOutputValues();
                auto const dims = outputs[0].GetTensorTypeAndShapeInfo().GetShape();
                if (outputs.size() != 1 || dims.size() != 4 || dims[1] != 3 || dims[2] < height || dims[3] < width)
                {
                    std::cerr << "unexpected model output shape\n";
                    return 1;
                }
                // The output may be padded: the kernel reads the picture's own rows and columns.
                bytes = replay::gpuRgbToJpeg(outputs[0].GetTensorData<float>(), static_cast<int>(dims[3]), static_cast<std::size_t>(dims[2] * dims[3]), width,
                    height, quality, raw);
                if (bytes.empty())
                {
                    std::cerr << "cuda: cannot convert or encode " << job.out << "\n";
                    return 1;
                }
                ++gpuPictures;
            }
            else
            {
                std::fill(input.begin() + static_cast<std::ptrdiff_t>(plane * 6), input.end(), phase);
                std::int64_t const shape[] = {1, 7, height, width};
                auto tensor = Ort::Value::CreateTensor<float>(memory, input.data(), input.size(), shape, 4);
                auto outputs = session.Run(Ort::RunOptions{nullptr}, inputNames, &tensor, 1, outputNames, 1);
                auto const info = outputs[0].GetTensorTypeAndShapeInfo();
                auto const dims = info.GetShape();
                if (dims.size() != 4 || dims[1] != 3 || dims[2] < height || dims[3] < width)
                {
                    std::cerr << "unexpected model output shape\n";
                    return 1;
                }
                // The output may be padded: read the picture's own rows and columns.
                float const* data = outputs[0].GetTensorData<float>();
                std::size_t const ow = static_cast<std::size_t>(dims[3]);
                std::size_t const oplane = ow * static_cast<std::size_t>(dims[2]);
                std::vector<float> rgb(plane * 3);
                for (int y = 0; y < height; ++y)
                {
                    for (int c = 0; c < 3; ++c)
                    {
                        std::memcpy(&rgb[plane * static_cast<std::size_t>(c) + static_cast<std::size_t>(y * width)],
                            data + oplane * static_cast<std::size_t>(c) + static_cast<std::size_t>(y) * ow, static_cast<std::size_t>(width) * sizeof(float));
                    }
                }
                auto const frame = fromRgb(&rgb[0], &rgb[plane], &rgb[plane * 2], width, height);
                bytes = raw ? rawPlanes(frame) : replay::encodePicture422(frame, settings);
            }
            if (!writeFile(job.out, bytes))
            {
                std::cerr << "cannot write " << job.out << "\n";
                return 1;
            }
            std::cout << "progress " << (n + 1) << " " << jobs.size() << std::endl;
        }
        auto const seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        std::cerr << "rendered " << jobs.size() << " pictures in " << seconds << " s (" << gpuPictures << " on the GPU path)\n";
    }
    catch (Ort::Exception const& e)
    {
        std::cerr << "onnxruntime: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
