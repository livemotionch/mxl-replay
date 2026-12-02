// SPDX-License-Identifier: GPL-3.0-or-later
// mxl-replay-rife: renders in-between pictures with RIFE (Practical-RIFE 4.x, ONNX through ONNX Runtime,
// CUDA execution provider) for a clip render (SPECIFICATION.md §7.4, render ahead). The replay runs it as a
// child process: it reads stored pictures (JPEG or VMX, 10-bit 4:2:2) and writes stored pictures, so the
// result plays like any recorded frame.
//
//   mxl-replay-rife --model rife.onnx --manifest jobs.txt [--quality 92] [--device 0]
//
// The manifest has one picture per line: "<A> <B> <phase> <out>" (paths without spaces; phase in (0, 1)).
// Progress goes to stdout as "progress <done> <total>" lines; errors to stderr; exit status 0 when every
// picture was written.
//
// The model is vs-mlrt's "rife_v2" export: one input [1, 7, H, W] (A as RGB 0..1, B as RGB, the timestep as
// a plane) and one output [1, 3, H, W] (RGB 0..1); it pads to its own multiple internally.
// Copyright (C) 2026 the mxl-replay authors

#include "media/picture.hpp"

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
} // namespace

int main(int argc, char** argv)
{
    std::string model;
    std::string manifest;
    int quality = 92;
    int device = 0;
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
        else
        {
            std::cerr << "usage: mxl-replay-rife --model rife.onnx --manifest jobs.txt [--quality 92]\n";
            return 2;
        }
    }
    if (model.empty() || manifest.empty())
    {
        std::cerr << "usage: mxl-replay-rife --model rife.onnx --manifest jobs.txt [--quality 92]\n";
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
        Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "mxl-replay-rife");
        Ort::SessionOptions options;
        options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        OrtCUDAProviderOptions cuda{};
        cuda.device_id = device;
        // The model's shapes change only with the picture size: let cuDNN search its best algorithms once.
        cuda.cudnn_conv_algo_search = OrtCudnnConvAlgoSearchExhaustive;
        options.AppendExecutionProvider_CUDA(cuda);
        Ort::Session session(env, model.c_str(), options);
        Ort::AllocatorWithDefaultOptions allocator;
        auto const inputName = session.GetInputNameAllocated(0, allocator);
        auto const outputName = session.GetOutputNameAllocated(0, allocator);
        char const* inputNames[] = {inputName.get()};
        char const* outputNames[] = {outputName.get()};
        auto const memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);

        replay::PictureSettings settings;
        settings.jpegQuality = quality;
        // Consecutive in-betweens share their pair: A and B are converted once per pair.
        std::string heldA;
        std::string heldB;
        std::vector<float> input;
        int width = 0;
        int height = 0;
        auto const started = std::chrono::steady_clock::now();
        for (std::size_t n = 0; n < jobs.size(); ++n)
        {
            auto const& job = jobs[n];
            if (job.a != heldA || job.b != heldB)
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
                heldA = job.a;
                heldB = job.b;
            }
            std::size_t const plane = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
            std::fill(input.begin() + static_cast<std::ptrdiff_t>(plane * 6), input.end(), std::clamp(job.phase, 0.f, 1.f));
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
            if (!writeFile(job.out, replay::encodePicture422(frame, settings)))
            {
                std::cerr << "cannot write " << job.out << "\n";
                return 1;
            }
            std::cout << "progress " << (n + 1) << " " << jobs.size() << std::endl;
        }
        auto const seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        std::cerr << "rendered " << jobs.size() << " pictures in " << seconds << " s\n";
    }
    catch (Ort::Exception const& e)
    {
        std::cerr << "onnxruntime: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
