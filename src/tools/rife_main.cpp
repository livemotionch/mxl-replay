// SPDX-License-Identifier: GPL-3.0-or-later
// mxl-replay-rife: renders in-between pictures with RIFE (Practical-RIFE 4.x, ONNX through ONNX Runtime) for a clip
// render (SPECIFICATION.md §7.4, render ahead). It reads stored pictures (JPEG or VMX, 10-bit 4:2:2) and writes stored
// pictures, so the result plays like any recorded frame.
//
//   mxl-replay-rife --model rife.onnx --manifest jobs.txt [options]      one render, then exit
//   mxl-replay-rife --model rife.onnx --serve [--warm 1920x1080] [options]
//
// Options: --quality 92 (JPEG), --device 0 (GPU), --provider auto|tensorrt|cuda (auto: TensorRT when its libraries
// are there, CUDA otherwise), --cache <dir> (TensorRT engines; building one takes minutes, loading it seconds),
// --encoders 2 (threads that encode the results), --raw (writes the 8-bit 4:2:2 planes Y, Cb, Cr, packed, instead of a
// picture: for comparisons).
//
// A manifest has one picture per line: "<A> <B> <phase> <out>" (paths without spaces; phase in (0, 1)). Progress goes
// to stdout as "progress <done> <total>" lines (the first <done> pictures are written); errors to stderr.
//
// --serve keeps the model loaded for many renders (the replay keeps one helper running). It reads commands on stdin:
//   render <manifest>   renders it: "progress" lines, then "done <pictures> <seconds>", "cancelled" or "failed <why>"
//   quality <1..100>    the JPEG quality of the renders sent after it (default --quality; the render worker serves
//                       replays with their own REPLAY_JPEG_QUALITY)
//   cancel              stops the running render (and one sent before it started)
//   pause / resume      holds the renders between pictures / lets them go on (the replay's on-air policy: the helper
//                       keeps its model and GPU memory and still takes a cancel; pictures already decoded or on the
//                       GPU finish, so a few more progress lines can follow a pause)
//   quit (or EOF)       exits
// It writes "ready <provider>" once the model is loaded (and, with --warm, run once at that size).
//
// The work is a pipeline, so the GPU does not wait for the CPU: a loader thread decodes the next pictures (a pair's B
// is the next pair's A), the GPU converts them to RGB, runs the model and converts back without leaving the GPU, and
// encoder threads write the results.
//
// The model is vs-mlrt's "rife_v2" export: one input [1, 7, H, W] (A as RGB 0..1, B as RGB, the timestep as a plane)
// and one output [1, 3, H', W'] (RGB 0..1; H' and W' may be padded).
// Copyright (C) 2026 the mxl-replay authors

#include "media/picture.hpp"
#include "tools/rife_cuda.hpp"

#include <cuda_runtime.h>
#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace
{
using replay::Frame10;
using Clock = std::chrono::steady_clock;

struct Job
{
    std::string a;
    std::string b;
    float phase = 0.5f;
    std::string out;
};

struct Options
{
    std::string model;
    std::string manifest;
    bool serve = false;
    int warmWidth = 0;
    int warmHeight = 0;
    int quality = 92;
    int device = 0;
    std::string provider = "auto";
    std::string cache = "/tmp/mxl-replay-rife-cache";
    int encoders = 2;
    bool raw = false;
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

bool readManifest(std::string const& path, std::vector<Job>& jobs)
{
    std::ifstream in(path);
    if (!in)
    {
        return false;
    }
    std::string line;
    while (std::getline(in, line))
    {
        std::istringstream fields(line);
        Job job;
        if (fields >> job.a >> job.b >> job.phase >> job.out)
        {
            job.phase = std::clamp(job.phase, 0.f, 1.f);
            jobs.push_back(job);
        }
    }
    return true;
}

// The 8-bit planes the JPEG encoder takes (10-bit >> 2), packed: Y, Cb, Cr (--raw).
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

double msSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void check(cudaError_t status, char const* what)
{
    if (status != cudaSuccess)
    {
        throw std::runtime_error(std::string(what) + ": " + cudaGetErrorString(status));
    }
}

// Lines to stdout, whole, from any thread.
class Output
{
public:
    void line(std::string const& text)
    {
        std::lock_guard lock{mutex_};
        std::cout << text << std::endl;
    }

private:
    std::mutex mutex_;
};

// A queue between two pipeline stages: push blocks while it is full, pop returns nothing once it is closed and empty.
template <typename T>
class Queue
{
public:
    explicit Queue(std::size_t capacity)
        : capacity_(capacity)
    {
    }

    bool push(T item)
    {
        std::unique_lock lock{mutex_};
        notFull_.wait(lock, [&] { return closed_ || items_.size() < capacity_; });
        if (closed_)
        {
            return false;
        }
        items_.push_back(std::move(item));
        notEmpty_.notify_one();
        return true;
    }

    std::optional<T> pop()
    {
        std::unique_lock lock{mutex_};
        notEmpty_.wait(lock, [&] { return closed_ || !items_.empty(); });
        if (items_.empty())
        {
            return std::nullopt;
        }
        T item = std::move(items_.front());
        items_.pop_front();
        notFull_.notify_one();
        return item;
    }

    // No more pushes; pops drain what is there.
    void close()
    {
        std::lock_guard lock{mutex_};
        closed_ = true;
        notEmpty_.notify_all();
        notFull_.notify_all();
    }

private:
    std::size_t capacity_;
    std::mutex mutex_;
    std::condition_variable notEmpty_;
    std::condition_variable notFull_;
    std::deque<T> items_;
    bool closed_ = false;
};

struct Result
{
    bool ok = false;
    bool cancelled = false;
    std::string error;
    std::size_t pictures = 0;
    double seconds = 0;
};

class Rife
{
public:
    explicit Rife(Options const& options)
        : options_(options)
        , env_(ORT_LOGGING_LEVEL_ERROR, "mxl-replay-rife")
    {
        check(cudaSetDevice(options_.device), "cudaSetDevice");
        check(cudaStreamCreateWithFlags(&stream_, cudaStreamNonBlocking), "cudaStreamCreate");
    }

    ~Rife()
    {
        release();
        if (stream_ != nullptr)
        {
            cudaStreamDestroy(stream_);
        }
    }

    Rife(Rife const&) = delete;
    Rife& operator=(Rife const&) = delete;

    [[nodiscard]] std::string const& provider() const { return provider_; }

    // The session and the GPU buffers for pictures of this size, run once (TensorRT builds or loads its engine then).
    void prepare(int width, int height)
    {
        if (session_ && width == width_ && height == height_)
        {
            return;
        }
        release();
        width_ = width;
        height_ = height;
        std::size_t const plane = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
        std::size_t const chroma = plane / 2;
        check(cudaMalloc(&input_, plane * 7 * sizeof(float)), "cudaMalloc input");
        check(cudaMalloc(&yuvIn_, (plane + chroma * 2) * sizeof(std::uint16_t)), "cudaMalloc yuv in");
        check(cudaMalloc(&yuvOut_, (plane + chroma * 2) * sizeof(std::uint16_t)), "cudaMalloc yuv out");
        check(cudaMallocHost(&hostOut_, (plane + chroma * 2) * sizeof(std::uint16_t)), "cudaMallocHost");
        check(cudaMemsetAsync(input_, 0, plane * 7 * sizeof(float), stream_), "cudaMemset");
        heldA_.clear();
        heldB_.clear();
        auto const started = Clock::now();
        bool const tryTensorRt = options_.provider != "cuda";
        if (tryTensorRt)
        {
            try
            {
                session_ = makeSession(true);
                runOnce();
                provider_ = "tensorrt";
            }
            catch (std::exception const& e)
            {
                session_.reset();
                if (options_.provider == "tensorrt")
                {
                    throw;
                }
                std::cerr << "TensorRT not used (" << e.what() << "); CUDA instead\n";
            }
        }
        if (!session_)
        {
            session_ = makeSession(false);
            runOnce();
            provider_ = "cuda";
        }
        std::cerr << "model ready for " << width << "x" << height << " with " << provider_ << " in " << msSince(started) / 1000.0
                  << " s\n";
    }

    // Renders the jobs in order; `cancelled` is asked between pictures, and no picture starts on the GPU while `paused`.
    Result render(std::vector<Job> const& jobs, std::function<bool()> const& cancelled, Output& out, std::function<bool()> const& paused = {},
        int quality = 0)
    {
        Result result;
        auto const started = Clock::now();
        std::atomic<bool> stop{false};
        std::mutex errorMutex;
        std::string error;
        auto fail = [&](std::string why) {
            std::lock_guard lock{errorMutex};
            if (error.empty())
            {
                error = std::move(why);
            }
            stop = true;
        };
        auto stopping = [&] { return stop.load() || cancelled(); };

        // Loader: decoded pictures in job order (a pair's pictures shared with the next pair).
        struct Loaded
        {
            std::size_t index = 0;
            std::shared_ptr<Frame10 const> a;
            std::shared_ptr<Frame10 const> b;
        };
        Queue<Loaded> loaded(4);
        double decodeMs = 0;
        std::size_t decodes = 0;
        std::thread loader([&] {
            std::string pathA;
            std::string pathB;
            std::shared_ptr<Frame10 const> a;
            std::shared_ptr<Frame10 const> b;
            auto decode = [&](std::string const& path) -> std::shared_ptr<Frame10 const> {
                auto const t = Clock::now();
                auto frame = std::make_shared<Frame10>();
                auto const bytes = readFile(path);
                if (bytes.empty() || !replay::decodePicture422(bytes.data(), bytes.size(), *frame))
                {
                    return nullptr;
                }
                decodeMs += msSince(t);
                ++decodes;
                return frame;
            };
            for (std::size_t i = 0; i < jobs.size() && !stopping(); ++i)
            {
                auto const& job = jobs[i];
                if (job.a != pathA || job.b != pathB)
                {
                    std::shared_ptr<Frame10 const> nextA = job.a == pathA ? a : job.a == pathB ? b : decode(job.a);
                    std::shared_ptr<Frame10 const> nextB = job.b == pathB ? b : job.b == pathA ? a : decode(job.b);
                    if (!nextA || !nextB || nextA->width != nextB->width || nextA->height != nextB->height)
                    {
                        fail("cannot read " + job.a + " / " + job.b);
                        break;
                    }
                    a = std::move(nextA);
                    b = std::move(nextB);
                    pathA = job.a;
                    pathB = job.b;
                }
                if (!loaded.push(Loaded{i, a, b}))
                {
                    break;
                }
            }
            loaded.close();
        });

        // Encoders: results to stored pictures, progress for the written prefix.
        struct Rendered
        {
            std::size_t index = 0;
            Frame10 frame;
        };
        int const encoderCount = std::max(1, options_.encoders);
        Queue<Rendered> rendered(static_cast<std::size_t>(encoderCount) * 2);
        std::mutex progressMutex;
        std::vector<char> written(jobs.size(), 0);
        std::size_t prefix = 0;
        double encodeMs = 0;
        std::vector<std::thread> encoders;
        replay::PictureSettings settings;
        settings.jpegQuality = quality > 0 ? quality : options_.quality;
        for (int e = 0; e < encoderCount; ++e)
        {
            encoders.emplace_back([&] {
                while (auto item = rendered.pop())
                {
                    if (stop.load())
                    {
                        continue;
                    }
                    auto const t = Clock::now();
                    bool ok = false;
                    try
                    {
                        ok = writeFile(jobs[item->index].out, options_.raw ? rawPlanes(item->frame) : replay::encodePicture422(item->frame, settings));
                    }
                    catch (std::exception const& e)
                    {
                        fail(std::string("cannot encode: ") + e.what());
                        continue;
                    }
                    if (!ok)
                    {
                        fail("cannot write " + jobs[item->index].out);
                        continue;
                    }
                    std::lock_guard lock{progressMutex};
                    encodeMs += msSince(t);
                    written[item->index] = 1;
                    std::size_t const before = prefix;
                    while (prefix < written.size() && written[prefix] != 0)
                    {
                        ++prefix;
                    }
                    if (prefix != before)
                    {
                        out.line("progress " + std::to_string(prefix) + " " + std::to_string(jobs.size()));
                    }
                }
            });
        }

        // The GPU stage, on this thread.
        double gpuMs = 0;
        std::size_t done = 0;
        try
        {
            while (auto item = loaded.pop())
            {
                while (paused && paused() && !stopping())
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                if (stopping())
                {
                    continue; // drain, so the loader ends
                }
                auto const t = Clock::now();
                Rendered result{item->index, {}};
                interpolate(*item->a, *item->b, jobs[item->index].a, jobs[item->index].b, jobs[item->index].phase, result.frame);
                gpuMs += msSince(t);
                ++done;
                if (!rendered.push(std::move(result)))
                {
                    break;
                }
            }
        }
        catch (std::exception const& e)
        {
            fail(e.what());
            while (loaded.pop())
            {
            }
        }
        loader.join();
        rendered.close();
        for (auto& encoder : encoders)
        {
            encoder.join();
        }
        result.seconds = std::chrono::duration<double>(Clock::now() - started).count();
        result.pictures = prefix;
        if (!error.empty())
        {
            result.error = error;
        }
        else if (cancelled() || prefix < jobs.size())
        {
            result.cancelled = true;
        }
        else
        {
            result.ok = true;
        }
        auto const per = [&](double ms, std::size_t n) { return n > 0 ? ms / static_cast<double>(n) : 0.0; };
        std::cerr << "rendered " << prefix << " of " << jobs.size() << " pictures in " << result.seconds << " s ("
                  << (result.seconds > 0 ? static_cast<double>(prefix) / result.seconds : 0.0) << " per second; " << provider_
                  << "; per picture: decode " << per(decodeMs, decodes) << " ms (" << decodes << "), gpu " << per(gpuMs, done)
                  << " ms, encode " << per(encodeMs, prefix) << " ms on " << encoderCount << " threads)\n";
        return result;
    }

private:
    std::unique_ptr<Ort::Session> makeSession(bool tensorRt)
    {
        Ort::SessionOptions options;
        options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        if (tensorRt)
        {
            std::error_code ec;
            std::filesystem::create_directories(options_.cache, ec);
            auto const& api = Ort::GetApi();
            OrtTensorRTProviderOptionsV2* trt = nullptr;
            Ort::ThrowOnError(api.CreateTensorRTProviderOptions(&trt));
            std::unique_ptr<OrtTensorRTProviderOptionsV2, void (*)(OrtTensorRTProviderOptionsV2*)> owned(
                trt, [](OrtTensorRTProviderOptionsV2* p) { Ort::GetApi().ReleaseTensorRTProviderOptions(p); });
            auto const device = std::to_string(options_.device);
            // FP16 inside the engine (input and output stay float); engines and timings cached, so only the first
            // render of a picture size builds one.
            char const* keys[] = {"device_id", "trt_fp16_enable", "trt_engine_cache_enable", "trt_engine_cache_path",
                "trt_timing_cache_enable", "trt_timing_cache_path"};
            char const* values[] = {device.c_str(), "1", "1", options_.cache.c_str(), "1", options_.cache.c_str()};
            Ort::ThrowOnError(api.UpdateTensorRTProviderOptions(trt, keys, values, std::size(keys)));
            options.AppendExecutionProvider_TensorRT_V2(*trt);
        }
        // CUDA for what TensorRT does not take (or everything without it).
        OrtCUDAProviderOptions cuda{};
        cuda.device_id = options_.device;
        // The model's shapes change only with the picture size: let cuDNN search its best algorithms once.
        cuda.cudnn_conv_algo_search = OrtCudnnConvAlgoSearchExhaustive;
        options.AppendExecutionProvider_CUDA(cuda);
        auto session = std::make_unique<Ort::Session>(env_, options_.model.c_str(), options);
        Ort::AllocatorWithDefaultOptions allocator;
        inputName_ = session->GetInputNameAllocated(0, allocator).get();
        outputName_ = session->GetOutputNameAllocated(0, allocator).get();
        return session;
    }

    // The model on what is in the input buffer; the output stays on the GPU.
    Ort::Value run()
    {
        check(cudaStreamSynchronize(stream_), "cudaStreamSynchronize");
        Ort::MemoryInfo const gpu("Cuda", OrtArenaAllocator, options_.device, OrtMemTypeDefault);
        std::size_t const count = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_) * 7;
        std::int64_t const shape[] = {1, 7, height_, width_};
        auto input = Ort::Value::CreateTensor<float>(gpu, input_, count, shape, 4);
        Ort::IoBinding binding(*session_);
        binding.BindInput(inputName_.c_str(), input);
        binding.BindOutput(outputName_.c_str(), gpu);
        session_->Run(Ort::RunOptions{nullptr}, binding);
        binding.SynchronizeOutputs();
        auto outputs = binding.GetOutputValues();
        auto const dims = outputs.at(0).GetTensorTypeAndShapeInfo().GetShape();
        if (dims.size() != 4 || dims[1] != 3 || dims[2] < height_ || dims[3] < width_)
        {
            throw std::runtime_error("unexpected model output shape");
        }
        return std::move(outputs[0]);
    }

    void runOnce()
    {
        std::size_t const plane = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
        replay::rife::fillPlane(input_ + plane * 6, plane, 0.5f, stream_);
        (void)run();
    }

    void upload(Frame10 const& frame, float* rgb)
    {
        std::size_t const plane = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
        std::size_t const chroma = plane / 2;
        check(cudaMemcpyAsync(yuvIn_, frame.y.data(), plane * 2, cudaMemcpyHostToDevice, stream_), "upload y");
        check(cudaMemcpyAsync(yuvIn_ + plane, frame.cb.data(), chroma * 2, cudaMemcpyHostToDevice, stream_), "upload cb");
        check(cudaMemcpyAsync(yuvIn_ + plane + chroma, frame.cr.data(), chroma * 2, cudaMemcpyHostToDevice, stream_), "upload cr");
        replay::rife::yuv422ToRgb(yuvIn_, yuvIn_ + plane, yuvIn_ + plane + chroma, width_, height_, rgb, stream_);
    }

    void interpolate(Frame10 const& a, Frame10 const& b, std::string const& pathA, std::string const& pathB, float phase, Frame10& out)
    {
        prepare(a.width, a.height);
        std::size_t const plane = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
        std::size_t const chroma = plane / 2;
        if (pathA != heldA_ || pathB != heldB_)
        {
            if (pathA == heldB_)
            {
                // The next pair: its A is already there, as the last B.
                check(cudaMemcpyAsync(input_, input_ + plane * 3, plane * 3 * sizeof(float), cudaMemcpyDeviceToDevice, stream_), "shift");
            }
            else
            {
                upload(a, input_);
            }
            upload(b, input_ + plane * 3);
            heldA_ = pathA;
            heldB_ = pathB;
        }
        replay::rife::fillPlane(input_ + plane * 6, plane, phase, stream_);
        auto output = run();
        auto const dims = output.GetTensorTypeAndShapeInfo().GetShape();
        replay::rife::rgbToYuv422(output.GetTensorData<float>(), static_cast<int>(dims[3]), static_cast<int>(dims[2]), width_, height_,
            yuvOut_, yuvOut_ + plane, yuvOut_ + plane + chroma, stream_);
        check(cudaMemcpyAsync(hostOut_, yuvOut_, (plane + chroma * 2) * sizeof(std::uint16_t), cudaMemcpyDeviceToHost, stream_), "download");
        check(cudaStreamSynchronize(stream_), "cudaStreamSynchronize");
        out.allocate(width_, height_);
        std::memcpy(out.y.data(), hostOut_, plane * 2);
        std::memcpy(out.cb.data(), hostOut_ + plane, chroma * 2);
        std::memcpy(out.cr.data(), hostOut_ + plane + chroma, chroma * 2);
    }

    void release()
    {
        session_.reset();
        if (input_ != nullptr)
        {
            cudaFree(input_);
        }
        if (yuvIn_ != nullptr)
        {
            cudaFree(yuvIn_);
        }
        if (yuvOut_ != nullptr)
        {
            cudaFree(yuvOut_);
        }
        if (hostOut_ != nullptr)
        {
            cudaFreeHost(hostOut_);
        }
        input_ = nullptr;
        yuvIn_ = nullptr;
        yuvOut_ = nullptr;
        hostOut_ = nullptr;
    }

    Options options_;
    Ort::Env env_;
    std::unique_ptr<Ort::Session> session_;
    std::string provider_ = "none";
    std::string inputName_;
    std::string outputName_;
    cudaStream_t stream_ = nullptr;
    int width_ = 0;
    int height_ = 0;
    float* input_ = nullptr;
    std::uint16_t* yuvIn_ = nullptr;
    std::uint16_t* yuvOut_ = nullptr;
    std::uint16_t* hostOut_ = nullptr;
    std::string heldA_;
    std::string heldB_;
};

int usage()
{
    std::cerr << "usage: mxl-replay-rife --model rife.onnx (--manifest jobs.txt | --serve [--warm WxH]) [--quality 92] [--device 0]\n"
                 "                      [--provider auto|tensorrt|cuda] [--cache dir] [--encoders 2] [--raw]\n";
    return 2;
}

// One render, the exit status tells how it went.
int renderOnce(Options const& options)
{
    std::vector<Job> jobs;
    if (!readManifest(options.manifest, jobs) || jobs.empty())
    {
        std::cerr << "no pictures in " << options.manifest << "\n";
        return 1;
    }
    Output out;
    Rife rife(options);
    auto const result = rife.render(jobs, [] { return false; }, out);
    if (!result.ok)
    {
        std::cerr << result.error << "\n";
        return 1;
    }
    return 0;
}

int serve(Options const& options)
{
    Output out;
    Rife rife(options);
    if (options.warmWidth > 0 && options.warmHeight > 0)
    {
        rife.prepare(options.warmWidth, options.warmHeight);
    }
    out.line("ready " + rife.provider());

    // Commands from stdin. A render's number is its place in the stream; "cancel" stops every render up to the last one
    // received, so a cancel that overtakes the start of its render still counts.
    std::mutex mutex;
    std::condition_variable wake;
    struct Command
    {
        std::uint64_t number = 0;
        std::string manifest;
        int quality = 0;
    };
    std::deque<Command> pending;
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> cancelledUpTo{0};
    std::atomic<bool> quit{false};
    std::atomic<bool> paused{false};
    std::thread reader([&] {
        std::string line;
        int quality = options.quality;
        while (std::getline(std::cin, line))
        {
            if (line.rfind("render ", 0) == 0)
            {
                std::lock_guard lock{mutex};
                pending.push_back(Command{++received, line.substr(7), quality});
            }
            else if (line.rfind("quality ", 0) == 0)
            {
                int const value = std::atoi(line.c_str() + 8);
                if (value >= 1 && value <= 100)
                {
                    quality = value;
                }
                else
                {
                    std::cerr << "bad quality: " << line << "\n";
                }
            }
            else if (line == "cancel")
            {
                cancelledUpTo = received.load();
            }
            else if (line == "pause" || line == "resume")
            {
                paused = line == "pause";
            }
            else if (line == "quit")
            {
                break;
            }
            else if (!line.empty())
            {
                std::cerr << "unknown command: " << line << "\n";
            }
            wake.notify_all();
        }
        cancelledUpTo = received.load();
        quit = true;
        wake.notify_all();
    });
    while (true)
    {
        Command command;
        {
            std::unique_lock lock{mutex};
            wake.wait(lock, [&] { return quit.load() || !pending.empty(); });
            if (pending.empty())
            {
                break;
            }
            command = pending.front();
            pending.pop_front();
        }
        auto const number = command.number;
        auto cancelled = [&] { return cancelledUpTo.load() >= number; };
        std::vector<Job> jobs;
        if (!readManifest(command.manifest, jobs) || jobs.empty())
        {
            out.line("failed no pictures in " + command.manifest);
            continue;
        }
        if (cancelled())
        {
            out.line("cancelled");
            continue;
        }
        Result result;
        try
        {
            result = rife.render(jobs, cancelled, out, [&] { return paused.load(); }, command.quality);
        }
        catch (std::exception const& e)
        {
            result.error = e.what();
        }
        if (result.ok)
        {
            std::ostringstream line;
            line << "done " << result.pictures << " " << result.seconds;
            out.line(line.str());
        }
        else if (result.cancelled)
        {
            out.line("cancelled");
        }
        else
        {
            std::string why = result.error;
            std::replace(why.begin(), why.end(), '\n', ' ');
            out.line("failed " + why);
        }
    }
    reader.detach(); // blocked in getline only when stdin stays open after "quit"
    return 0;
}
} // namespace

int main(int argc, char** argv)
{
    Options options;
    for (int i = 1; i < argc; ++i)
    {
        std::string const arg = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string{}; };
        if (arg == "--model")
        {
            options.model = next();
        }
        else if (arg == "--manifest")
        {
            options.manifest = next();
        }
        else if (arg == "--serve")
        {
            options.serve = true;
        }
        else if (arg == "--warm")
        {
            auto const size = next();
            if (std::sscanf(size.c_str(), "%dx%d", &options.warmWidth, &options.warmHeight) != 2)
            {
                return usage();
            }
        }
        else if (arg == "--quality")
        {
            options.quality = std::clamp(std::atoi(next().c_str()), 1, 100);
        }
        else if (arg == "--device")
        {
            options.device = std::atoi(next().c_str());
        }
        else if (arg == "--provider")
        {
            options.provider = next();
            if (options.provider != "auto" && options.provider != "tensorrt" && options.provider != "cuda")
            {
                return usage();
            }
        }
        else if (arg == "--cache")
        {
            options.cache = next();
        }
        else if (arg == "--encoders")
        {
            options.encoders = std::clamp(std::atoi(next().c_str()), 1, 16);
        }
        else if (arg == "--raw")
        {
            options.raw = true;
        }
        else
        {
            return usage();
        }
    }
    if (options.model.empty() || options.serve == !options.manifest.empty())
    {
        return usage();
    }
    try
    {
        return options.serve ? serve(options) : renderOnce(options);
    }
    catch (Ort::Exception const& e)
    {
        std::cerr << "onnxruntime: " << e.what() << "\n";
        if (options.serve)
        {
            std::string why = e.what();
            std::replace(why.begin(), why.end(), '\n', ' ');
            std::cout << "failed onnxruntime: " << why << std::endl;
        }
        return 1;
    }
    catch (std::exception const& e)
    {
        std::cerr << e.what() << "\n";
        if (options.serve)
        {
            std::string why = e.what();
            std::replace(why.begin(), why.end(), '\n', ' ');
            std::cout << "failed " << why << std::endl;
        }
        return 1;
    }
}
