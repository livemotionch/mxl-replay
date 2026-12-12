// The replay buffer's storage under load, without MXL, a GPU or a JPEG encoder: every camera thread
// pushes a frame of the stored size (random bytes, so nothing compresses) and a grain of audio into
// its own FrameRing on the frame grid, and a live reader per camera looks up the frame two grains
// behind, as a live channel does. Reports how long push() held the recorder up, how many grains the
// reader found late or missing, and the write queue (docs/benchmarks, IMPLEMENTATION_PLAN.md).
//
//   ring-bench --dir /data/replay --cameras 16 --seconds 600 [--fps 50] [--frame-kb 389]
//              [--queue-mb 128] [--buffer-s 300] [--segment-s 10] [--report-s 10] [--stripes /b,/c]
//
// --queue-mb 0 writes on the camera thread (the behaviour before the write queue). --stripes spreads
// every camera's segments over --dir and those directories, the list rotated per camera (as the engine).
#include "record/ring.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono;

namespace
{
std::uint64_t nowNs()
{
    return static_cast<std::uint64_t>(duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count());
}

// Durations in microseconds, kept per report interval and for the whole run.
struct Stats
{
    std::vector<std::uint32_t> us;
    void add(double seconds)
    {
        us.push_back(static_cast<std::uint32_t>(std::min(seconds * 1e6, 4.0e9)));
    }
    void merge(Stats const& other)
    {
        us.insert(us.end(), other.us.begin(), other.us.end());
    }
    double pct(double p)
    {
        if (us.empty())
        {
            return 0;
        }
        auto const k = static_cast<std::size_t>(std::min<double>(us.size() - 1, std::floor(p / 100.0 * static_cast<double>(us.size()))));
        std::nth_element(us.begin(), us.begin() + static_cast<long>(k), us.end());
        return us[k] / 1000.0;
    }
    double max() const
    {
        return us.empty() ? 0 : *std::max_element(us.begin(), us.end()) / 1000.0;
    }
    std::size_t over(double ms) const
    {
        return static_cast<std::size_t>(std::count_if(us.begin(), us.end(), [ms](std::uint32_t v) { return v > ms * 1000.0; }));
    }
};

struct Camera
{
    std::unique_ptr<replay::FrameRing> ring;
    std::mutex mutex;
    Stats push;
    Stats read;
    std::uint64_t pushed = 0;
    std::uint64_t dropped = 0;
    std::uint64_t lateGrains = 0;  // the recorder thread started a grain after its time + half a period
    std::uint64_t liveMissing = 0; // the reader did not find the frame two grains back
    std::uint64_t liveReads = 0;
};

std::string arg(int argc, char** argv, std::string const& name, std::string const& fallback)
{
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (name == argv[i])
        {
            return argv[i + 1];
        }
    }
    return fallback;
}
} // namespace

int main(int argc, char** argv)
{
    std::string const dir = arg(argc, argv, "--dir", "");
    if (dir.empty())
    {
        std::fprintf(stderr, "usage: ring-bench --dir DIR [--cameras N] [--seconds S] [--fps F] [--frame-kb KB] [--queue-mb MB] [--buffer-s S]\n");
        return 2;
    }
    int const cameras = std::stoi(arg(argc, argv, "--cameras", "16"));
    double const seconds = std::stod(arg(argc, argv, "--seconds", "600"));
    double const fps = std::stod(arg(argc, argv, "--fps", "50"));
    // 70 GB per camera-hour at 50p (1080p50 JPEG q92, the replay's sizing figure before lm.36; now 101 GB for
    // detailed pictures) is about 389 kB a frame.
    std::size_t const frameBytes = static_cast<std::size_t>(std::stod(arg(argc, argv, "--frame-kb", "389")) * 1000.0);
    std::uint64_t const queueBytes = static_cast<std::uint64_t>(std::stoll(arg(argc, argv, "--queue-mb", "128"))) << 20;
    double const bufferSeconds = std::stod(arg(argc, argv, "--buffer-s", "300"));
    int const segmentSeconds = std::stoi(arg(argc, argv, "--segment-s", "10"));
    double const reportSeconds = std::stod(arg(argc, argv, "--report-s", "10"));
    std::vector<std::string> roots{dir};
    {
        std::string const list = arg(argc, argv, "--stripes", "");
        std::size_t start = 0;
        while (start < list.size())
        {
            auto const end = std::min(list.find(',', start), list.size());
            if (end > start)
            {
                roots.push_back(list.substr(start, end - start));
            }
            start = end + 1;
        }
    }
    auto const period = static_cast<std::uint64_t>(1e9 / fps);
    auto const audioSamples = static_cast<std::size_t>(48000.0 / fps) * 2;

    // A few different frames per camera, so the page cache cannot share pages between them.
    std::mt19937_64 rng{42};
    std::vector<std::vector<std::uint8_t>> pictures(8, std::vector<std::uint8_t>(frameBytes));
    for (auto& p : pictures)
    {
        for (std::size_t i = 0; i + 8 <= p.size(); i += 8)
        {
            auto const v = rng();
            std::memcpy(p.data() + i, &v, 8);
        }
    }

    std::vector<std::unique_ptr<Camera>> cams;
    for (int c = 0; c < cameras; ++c)
    {
        auto cam = std::make_unique<Camera>();
        std::vector<std::string> dirs;
        for (std::size_t k = 0; k < roots.size(); ++k)
        {
            dirs.push_back(roots[(static_cast<std::size_t>(c) + k) % roots.size()] + "/cam" + std::to_string(c + 1));
            std::error_code ec;
            std::filesystem::remove_all(dirs.back(), ec);
        }
        cam->ring = std::make_unique<replay::FrameRing>(dirs.front(), static_cast<std::uint64_t>(bufferSeconds * 1e9), segmentSeconds, queueBytes,
            std::vector<std::string>(dirs.begin() + 1, dirs.end()));
        cams.push_back(std::move(cam));
    }
    std::printf("{\"event\":\"start\",\"dir\":\"%s\",\"stripes\":%zu,\"cameras\":%d,\"fps\":%.3f,\"frame_bytes\":%zu,\"mb_per_s\":%.1f,\"queue_mb\":%llu,\"buffer_s\":%.0f}\n",
        dir.c_str(), roots.size() - 1, cameras, fps, frameBytes, static_cast<double>(frameBytes + audioSamples * 4) * fps * cameras / 1e6,
        static_cast<unsigned long long>(queueBytes >> 20), bufferSeconds);
    std::fflush(stdout);

    std::atomic<bool> stop{false};
    auto const first = (nowNs() / period + 10) * period;
    auto const lastGrain = first + static_cast<std::uint64_t>(seconds * 1e9);
    std::vector<std::thread> threads;
    for (int c = 0; c < cameras; ++c)
    {
        auto* cam = cams[static_cast<std::size_t>(c)].get();
        // The recorder: one frame per grain, on the grid; a late grain is still pushed (as a reader catching up).
        threads.emplace_back([&, cam, c] {
            std::vector<float> audio(audioSamples, 0.0f);
            for (auto grain = first; grain < lastGrain && !stop.load(); grain += period)
            {
                auto const now = nowNs();
                if (now < grain)
                {
                    std::this_thread::sleep_for(nanoseconds(grain - now));
                }
                else if (now > grain + period / 2)
                {
                    std::lock_guard lock{cam->mutex};
                    ++cam->lateGrains;
                }
                replay::StoredFrame frame;
                frame.taiNs = grain;
                auto const& picture = pictures[static_cast<std::size_t>((grain / period + static_cast<std::uint64_t>(c)) % pictures.size())];
                frame.jpeg = picture;
                frame.audio = audio;
                auto const t0 = steady_clock::now();
                bool const ok = cam->ring->push(std::move(frame));
                auto const took = duration<double>(steady_clock::now() - t0).count();
                std::lock_guard lock{cam->mutex};
                cam->push.add(took);
                ++(ok ? cam->pushed : cam->dropped);
            }
        });
        // The live reader: at each grain M (plus a quarter period), the frame of grain M-2.
        threads.emplace_back([&, cam] {
            for (auto grain = first + 3 * period; grain < lastGrain && !stop.load(); grain += period)
            {
                auto const at = grain + period / 4;
                auto const now = nowNs();
                if (now < at)
                {
                    std::this_thread::sleep_for(nanoseconds(at - now));
                }
                auto const want = grain - 2 * period;
                auto const t0 = steady_clock::now();
                auto const frame = cam->ring->findNearest(want);
                auto const took = duration<double>(steady_clock::now() - t0).count();
                std::lock_guard lock{cam->mutex};
                cam->read.add(took);
                ++cam->liveReads;
                if (!frame || frame->taiNs != want || frame->jpeg.size() != frameBytes)
                {
                    ++cam->liveMissing;
                }
            }
        });
    }

    Stats totalPush;
    Stats totalRead;
    std::uint64_t totals[5] = {0, 0, 0, 0, 0};
    auto report = [&](bool final) {
        Stats push;
        Stats read;
        std::uint64_t pushed = 0, dropped = 0, late = 0, missing = 0, reads = 0, queued = 0, peak = 0, full = 0, failed = 0;
        double maxWrite = 0;
        for (auto& cam : cams)
        {
            std::lock_guard lock{cam->mutex};
            push.merge(cam->push);
            read.merge(cam->read);
            cam->push.us.clear();
            cam->read.us.clear();
            pushed += cam->pushed;
            dropped += cam->dropped;
            late += cam->lateGrains;
            missing += cam->liveMissing;
            reads += cam->liveReads;
            cam->pushed = cam->dropped = cam->lateGrains = cam->liveMissing = cam->liveReads = 0;
            queued += cam->ring->queuedBytes();
            peak = std::max(peak, cam->ring->queuePeakBytes());
            full += cam->ring->queueDropped();
            failed += cam->ring->writeFailures();
            maxWrite = std::max(maxWrite, cam->ring->maxWriteSeconds());
        }
        totalPush.merge(push);
        totalRead.merge(read);
        totals[0] += pushed;
        totals[1] += dropped;
        totals[2] += late;
        totals[3] += missing;
        totals[4] += reads;
        auto& p = final ? totalPush : push;
        auto& r = final ? totalRead : read;
        std::printf("{\"event\":\"%s\",\"pushed\":%llu,\"dropped\":%llu,\"late_grains\":%llu,\"live_missing\":%llu,\"live_reads\":%llu,"
                    "\"push_ms\":{\"p50\":%.3f,\"p99\":%.3f,\"p999\":%.3f,\"max\":%.1f,\"over_10ms\":%zu,\"over_20ms\":%zu},"
                    "\"read_ms\":{\"p50\":%.3f,\"p99\":%.3f,\"max\":%.1f,\"over_10ms\":%zu},"
                    "\"queue_mb\":%.1f,\"queue_peak_mb\":%.1f,\"queue_full\":%llu,\"write_failed\":%llu,\"max_write_ms\":%.1f}\n",
            final ? "total" : "interval", static_cast<unsigned long long>(final ? totals[0] : pushed),
            static_cast<unsigned long long>(final ? totals[1] : dropped), static_cast<unsigned long long>(final ? totals[2] : late),
            static_cast<unsigned long long>(final ? totals[3] : missing), static_cast<unsigned long long>(final ? totals[4] : reads), p.pct(50), p.pct(99),
            p.pct(99.9), p.max(), p.over(10), p.over(20), r.pct(50), r.pct(99), r.max(), r.over(10), queued / 1048576.0, peak / 1048576.0,
            static_cast<unsigned long long>(full), static_cast<unsigned long long>(failed), maxWrite * 1000);
        std::fflush(stdout);
    };
    auto next = steady_clock::now() + duration_cast<steady_clock::duration>(duration<double>(reportSeconds));
    while (nowNs() < lastGrain + 4 * period)
    {
        std::this_thread::sleep_until(std::min(next, steady_clock::now() + milliseconds(200)));
        if (steady_clock::now() >= next)
        {
            report(false);
            next += duration_cast<steady_clock::duration>(duration<double>(reportSeconds));
        }
    }
    stop = true;
    for (auto& t : threads)
    {
        t.join();
    }
    report(false);
    report(true);
    auto const t0 = steady_clock::now();
    cams.clear(); // drains the write queues
    std::printf("{\"event\":\"drained\",\"seconds\":%.2f}\n", duration<double>(steady_clock::now() - t0).count());
    return 0;
}
