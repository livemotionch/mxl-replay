// Do CUDA stream priorities apply to nvJPEG's encode work? (mxl-replay gpu-flows-2, IMPLEMENTATION_PLAN.md 83)
//   prio <encoder threads> <encoder priority: rec|play|none> <probe priority: rec|play> <seconds>
// Encoder threads encode a noisy 1080p 4:2:2 picture with nvJPEG on their own stream (as the replay's recorders, at
// "rec" = greatest + 1); the probe launches every 10 ms a kernel of about 1 ms spread over every SM (as a playout
// render) on its stream and measures launch-to-completion. Prints one JSON line.
#include <cuda_runtime.h>
#include <nvjpeg.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

__global__ void work(float* p, int iters)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    float v = p[i];
    for (int k = 0; k < iters; ++k)
    {
        v = v * 1.0000001f + 0.5f;
    }
    p[i] = v;
}

int prio(std::string const& w)
{
    int least = 0, greatest = 0;
    cudaDeviceGetStreamPriorityRange(&least, &greatest);
    return w == "play" ? greatest : std::min(least, greatest + 1);
}

int main(int argc, char** argv)
{
    int nEnc = std::atoi(argv[1]);
    std::string encP = argv[2], probeP = argv[3];
    double secs = std::atof(argv[4]);
    cudaSetDeviceFlags(cudaDeviceScheduleBlockingSync);
    cudaFree(nullptr);
    std::atomic<bool> stop{false};
    std::atomic<long> encodes{0};
    int const W = 1920, H = 1080;
    std::vector<std::thread> enc;
    for (int t = 0; t < (encP == "none" ? 0 : nEnc); ++t)
    {
        enc.emplace_back([&, t] {
            cudaStream_t s;
            cudaStreamCreateWithPriority(&s, cudaStreamNonBlocking, prio(encP));
            nvjpegHandle_t h;
            nvjpegCreateSimple(&h);
            nvjpegEncoderState_t st;
            nvjpegEncoderStateCreate(h, &st, s);
            nvjpegEncoderParams_t pr;
            nvjpegEncoderParamsCreate(h, &pr, s);
            nvjpegEncoderParamsSetQuality(pr, 92, s);
            nvjpegEncoderParamsSetSamplingFactors(pr, NVJPEG_CSS_422, s);
            std::vector<unsigned char> host(W * H);
            unsigned seed = 1234 + t;
            for (auto& b : host)
            {
                seed = seed * 1664525u + 1013904223u;
                b = static_cast<unsigned char>(64 + ((seed >> 24) & 63));
            }
            unsigned char *y, *cb, *cr;
            cudaMalloc(&y, W * H);
            cudaMalloc(&cb, W / 2 * H);
            cudaMalloc(&cr, W / 2 * H);
            cudaMemcpy(y, host.data(), W * H, cudaMemcpyHostToDevice);
            cudaMemcpy(cb, host.data(), W / 2 * H, cudaMemcpyHostToDevice);
            cudaMemcpy(cr, host.data(), W / 2 * H, cudaMemcpyHostToDevice);
            nvjpegImage_t img{};
            img.channel[0] = y;
            img.channel[1] = cb;
            img.channel[2] = cr;
            img.pitch[0] = W;
            img.pitch[1] = W / 2;
            img.pitch[2] = W / 2;
            std::vector<unsigned char> out(8 << 20);
            while (!stop.load())
            {
                nvjpegEncodeYUV(h, st, pr, &img, NVJPEG_CSS_422, W, H, s);
                size_t len = 0;
                nvjpegEncodeRetrieveBitstream(h, st, nullptr, &len, s);
                cudaStreamSynchronize(s);
                len = std::min(len, out.size());
                nvjpegEncodeRetrieveBitstream(h, st, out.data(), &len, s);
                cudaStreamSynchronize(s);
                encodes.fetch_add(1);
            }
        });
    }
    cudaDeviceProp p{};
    cudaGetDeviceProperties(&p, 0);
    cudaStream_t ps;
    cudaStreamCreateWithPriority(&ps, cudaStreamNonBlocking, prio(probeP));
    int const blocks = p.multiProcessorCount * 4, threads = 256;
    float* buf;
    cudaMalloc(&buf, sizeof(float) * blocks * threads);
    cudaMemset(buf, 0, sizeof(float) * blocks * threads);
    // Calibrate alone: iterations for about 1 ms (before the encoders matter little: they start meanwhile).
    int iters = 100000;
    cudaEvent_t a, b;
    cudaEventCreate(&a);
    cudaEventCreate(&b);
    std::vector<double> lat;
    auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(secs);
    // Start measuring once every encoder runs (their set-up synchronises the device).
    while (encodes.load() < 3L * static_cast<long>(enc.size()))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    end = std::chrono::steady_clock::now() + std::chrono::duration<double>(secs);
    long e0 = encodes.load();
    auto t0 = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() < end)
    {
        auto s = std::chrono::steady_clock::now();
        work<<<blocks, threads, 0, ps>>>(buf, iters);
        cudaStreamSynchronize(ps);
        lat.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s).count());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    long e1 = encodes.load();
    stop.store(true);
    for (auto& t : enc)
    {
        t.join();
    }
    std::sort(lat.begin(), lat.end());
    std::printf("{\"encoders\":%d,\"enc_prio\":\"%s\",\"probe_prio\":\"%s\",\"probes\":%zu,\"p50_ms\":%.3f,\"p90_ms\":%.3f,\"p99_ms\":%.3f,\"max_ms\":%.3f,\"encodes_per_s\":%.0f}\n",
        (int)enc.size(), encP.c_str(), probeP.c_str(), lat.size(), lat[lat.size() / 2], lat[lat.size() * 9 / 10], lat[lat.size() * 99 / 100], lat.back(),
        (e1 - e0) / el);
    return 0;
}
