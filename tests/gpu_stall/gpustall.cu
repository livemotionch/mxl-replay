// GPU stall tool for the replay's stall test (mxl-replay gpu-flows-2, IMPLEMENTATION_PLAN.md 83).
//   gpustall spin <ms> [repeat] [gap_ms]   occupy every SM of GPU 0 for <ms> from this process
//   gpustall probe <seconds>               launch a tiny kernel every 5 ms, print latency p50/p99/max per second
// libgpustall.so (LD_PRELOAD into a CUDA process): a thread that waits for a file $GPUSTALL_TRIGGER (default
// /stall/trigger) holding "<ms>", then occupies every SM in the process's own (primary) context for <ms>, removes the
// file and prints one JSON line to stderr. It makes no CUDA call before the first trigger.
#include <cuda_runtime.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

__global__ void spinKernel(unsigned long long ns)
{
    unsigned long long t0, t;
    asm volatile("mov.u64 %0, %%globaltimer;" : "=l"(t0));
    do
    {
        asm volatile("mov.u64 %0, %%globaltimer;" : "=l"(t));
    } while (t - t0 < ns);
}

__global__ void tinyKernel(int* p)
{
    if (threadIdx.x == 0)
    {
        *p += 1;
    }
}

static double taiS()
{
    timespec ts{};
    clock_gettime(CLOCK_TAI, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

// Occupies every SM (all thread slots) for `ms`; returns the wall time it took, ms.
static double spinAll(double ms, int priority)
{
    int dev = 0;
    cudaDeviceProp p{};
    cudaGetDeviceProperties(&p, dev);
    int least = 0, greatest = 0;
    cudaDeviceGetStreamPriorityRange(&least, &greatest);
    cudaStream_t s{};
    cudaStreamCreateWithPriority(&s, cudaStreamNonBlocking, priority > 0 ? greatest : least);
    int const threads = 256;
    int const blocks = p.multiProcessorCount * std::max(1, p.maxThreadsPerMultiProcessor / threads);
    auto const start = std::chrono::steady_clock::now();
    spinKernel<<<blocks, threads, 0, s>>>(static_cast<unsigned long long>(ms * 1e6));
    cudaError_t e = cudaStreamSynchronize(s);
    double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (e != cudaSuccess)
    {
        std::fprintf(stderr, "{\"ev\":\"gpustall-error\",\"error\":\"%s\"}\n", cudaGetErrorString(e));
    }
    cudaStreamDestroy(s);
    return took;
}

#ifdef GPUSTALL_PRELOAD
namespace
{
struct Watcher
{
    std::thread t;
    std::atomic<bool> stop{false};
    Watcher()
    {
        char const* env = std::getenv("GPUSTALL_TRIGGER");
        std::string path = env ? env : "/stall/trigger";
        t = std::thread([this, path] {
            while (!stop.load())
            {
                FILE* f = std::fopen(path.c_str(), "r");
                if (f)
                {
                    double ms = 0;
                    int n = std::fscanf(f, "%lf", &ms);
                    std::fclose(f);
                    ::unlink(path.c_str());
                    if (n == 1 && ms > 0)
                    {
                        double t0 = taiS();
                        double took = spinAll(ms, 1);
                        std::fprintf(stderr, "{\"ev\":\"gpustall\",\"ms\":%.1f,\"took_ms\":%.1f,\"tai_s\":%.6f}\n", ms, took, t0);
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        });
        t.detach();
    }
} watcher;
} // namespace
#else
int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "usage: gpustall spin <ms> [repeat] [gap_ms] | probe <seconds>\n");
        return 64;
    }
    std::string cmd = argv[1];
    if (cmd == "spin")
    {
        double ms = std::atof(argv[2]);
        int repeat = argc > 3 ? std::atoi(argv[3]) : 1;
        double gap = argc > 4 ? std::atof(argv[4]) : 1000;
        cudaFree(nullptr);
        for (int i = 0; i < repeat; ++i)
        {
            double t0 = taiS();
            double took = spinAll(ms, 1);
            std::printf("{\"ev\":\"spin\",\"ms\":%.1f,\"took_ms\":%.1f,\"tai_s\":%.6f}\n", ms, took, t0);
            std::fflush(stdout);
            if (i + 1 < repeat)
            {
                std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(gap));
            }
        }
        return 0;
    }
    if (cmd == "probe")
    {
        double secs = std::atof(argv[2]);
        int* d = nullptr;
        cudaMalloc(&d, sizeof(int));
        cudaStream_t s{};
        cudaStreamCreateWithFlags(&s, cudaStreamNonBlocking);
        auto const end = std::chrono::steady_clock::now() + std::chrono::duration<double>(secs);
        std::vector<double> lat;
        auto next = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (std::chrono::steady_clock::now() < end)
        {
            auto const t = std::chrono::steady_clock::now();
            tinyKernel<<<1, 32, 0, s>>>(d);
            cudaStreamSynchronize(s);
            lat.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            if (std::chrono::steady_clock::now() >= next)
            {
                next += std::chrono::seconds(1);
                std::sort(lat.begin(), lat.end());
                std::printf("{\"ev\":\"probe\",\"n\":%zu,\"p50_ms\":%.3f,\"p99_ms\":%.3f,\"max_ms\":%.3f,\"tai_s\":%.3f}\n", lat.size(), lat[lat.size() / 2],
                    lat[lat.size() * 99 / 100], lat.back(), taiS());
                std::fflush(stdout);
                lat.clear();
            }
        }
        return 0;
    }
    return 64;
}
#endif
