// The read-ahead of stored frames (SPECIFICATION.md §5.3, 1.8.3): the frames ahead of a channel's position and the
// first frames of the clip it plays after OUT are read on a loader thread before the output needs them; the aux
// track's samples too (1.8.7-lm.30).
#include <doctest/doctest.h>

#include "app/engine.hpp"
#include "config/config.hpp"
#include "media/audio.hpp"
#include "ops/api.hpp"
#include "ops/httpserver.hpp"
#include "record/ring.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <condition_variable>
#include <fcntl.h>
#include <filesystem>
#include <sys/mman.h>
#include <unistd.h>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace replay;

namespace
{
constexpr std::uint64_t kPeriod = 20000000ull;
constexpr std::uint64_t kBase = 1000 * kPeriod;

std::uint64_t at(int frame)
{
    return kBase + static_cast<std::uint64_t>(frame) * kPeriod;
}

// One camera, 64×32p50, frames 0–59 recorded. Without the write queue each frame is on disk when ingestVideo returns.
std::unique_ptr<Engine> recordedEngine(std::filesystem::path const& dir, bool writeQueue = true)
{
    std::filesystem::remove_all(dir);
    std::map<std::string, std::string> settings{{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"},
        {"REPLAY_BUFFER_HOURS", "0.01"}, {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()},
        {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"REPLAY_PROTECT_MAX_PCT", "90"}, {"CH1_MOTION", "repeat"}, {"NMOS_HOST_ADDRESS", "10.4.4.4"},
        {"HOST_ID", "ci"}};
    if (!writeQueue)
    {
        settings["REPLAY_WRITE_QUEUE_MB"] = "0";
    }
    auto const loaded = loadConfig(settings, {});
    auto engine = std::make_unique<Engine>(loaded.config, loaded.flat);
    engine->openBuffer();
    for (int i = 0; i < 60; ++i)
    {
        engine->ingestAudio(1, at(i), std::vector<float>(960 * 2, 0.5F), 2);
        Frame10 frame;
        frame.allocate(64, 32);
        frame.fill(static_cast<std::uint16_t>(100 + 10 * i), 512, 512);
        engine->ingestVideo(1, 1, at(i), std::move(frame));
    }
    return engine;
}

std::string clipOf(Engine& engine, int in, int out)
{
    engine.setPosition(1, at(in));
    engine.markIn(1);
    engine.setPosition(1, at(out));
    engine.markOut(1);
    std::string error;
    auto id = engine.createClip(1, "", false, false, error);
    REQUIRE(error.empty());
    return id;
}

// Drops the files under `dir` from the page cache (written to disk first). False when the file system keeps them
// (tmpfs): the tests that need a frame off the cache then skip.
bool evict(std::filesystem::path const& dir)
{
    bool evicted = true;
    for (auto const& entry : std::filesystem::recursive_directory_iterator(dir))
    {
        if (!entry.is_regular_file() || entry.file_size() == 0)
        {
            continue;
        }
        int const fd = ::open(entry.path().c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0)
        {
            continue;
        }
        ::fdatasync(fd);
        ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        auto const size = static_cast<std::size_t>(entry.file_size());
        if (void* map = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0); map != MAP_FAILED)
        {
            auto const page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
            std::vector<unsigned char> pages((size + page - 1) / page);
            if (::mincore(map, size, pages.data()) == 0 && std::any_of(pages.begin(), pages.end(), [](unsigned char p) { return (p & 1u) != 0; }))
            {
                evicted = false;
            }
            ::munmap(map, size);
        }
        ::close(fd);
    }
    return evicted;
}

// The read-aheads the loader did, as the observer saw them.
struct Seen
{
    std::mutex mutex;
    std::vector<ReadAhead::Request> requests;

    void watch(Engine& engine)
    {
        engine.setReadAheadObserver([this](ReadAhead::Request const& request, std::uint64_t bytes) {
            std::lock_guard lock{mutex};
            if (bytes > 0)
            {
                requests.push_back(request);
            }
        });
    }
    void clear()
    {
        std::lock_guard lock{mutex};
        requests.clear();
    }
    // Waits up to a second for a read that starts at `fromNs` (exact), or one that covers `fromNs`.
    bool startsAt(std::uint64_t fromNs, bool exact = true)
    {
        for (int i = 0; i < 100; ++i)
        {
            {
                std::lock_guard lock{mutex};
                for (auto const& request : requests)
                {
                    if (request.channel == 1 && request.camera == 1 && (exact ? request.fromNs == fromNs : request.fromNs <= fromNs && fromNs <= request.toNs))
                    {
                        return true;
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }
};
} // namespace

TEST_CASE("a ring prefetch reads the records of the frames in the range, across segments")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-prefetch";
    std::filesystem::remove_all(dir);
    constexpr std::uint64_t kSecond = 1000000000ull;
    FrameRing ring(dir.string(), 3600 * kSecond, 1);
    for (int i = 0; i < 10; ++i)
    {
        StoredFrame frame;
        frame.taiNs = static_cast<std::uint64_t>(i + 1) * kSecond / 2;
        frame.jpeg.assign(static_cast<std::size_t>(100 + i), static_cast<std::uint8_t>(i));
        frame.audio.assign(10, 0.25F);
        REQUIRE(ring.push(std::move(frame)));
    }
    REQUIRE(ring.segmentCount() > 1);
    // Frames 2–5 (1.5 s to 3 s): a 16-byte header, the JPEG and 10 floats each.
    std::uint64_t expected = 0;
    for (int i = 2; i <= 5; ++i)
    {
        expected += 16 + static_cast<std::uint64_t>(100 + i) + 10 * sizeof(float);
    }
    CHECK(ring.prefetch(3 * kSecond / 2, 3 * kSecond) == expected);
    CHECK(ring.prefetch(20 * kSecond, 30 * kSecond) == 0);
    CHECK(ring.prefetch(3 * kSecond / 2 + 1, 3 * kSecond / 2 + 2) == 0);
    std::filesystem::remove_all(dir);
}

TEST_CASE("a frame is resident while queued or cached, not after it left the page cache, and again after a prefetch")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-resident";
    std::filesystem::remove_all(dir);
    constexpr std::uint64_t kSecond = 1000000000ull;
    {
        FrameRing ring(dir.string(), 3600 * kSecond, 1);
        CHECK(ring.resident(kSecond)); // no frame: nothing to wait for
        for (int i = 0; i < 10; ++i)
        {
            StoredFrame frame;
            frame.taiNs = static_cast<std::uint64_t>(i + 1) * kSecond / 2;
            frame.jpeg.assign(64 * 1024, static_cast<std::uint8_t>(i));
            frame.audio.assign(1920, 0.25F);
            REQUIRE(ring.push(std::move(frame)));
        }
        CHECK(ring.resident(2 * kSecond));
        if (!evict(dir))
        {
            MESSAGE("the file system keeps the pages: skipped");
            return;
        }
        CHECK_FALSE(ring.resident(2 * kSecond));
        CHECK_FALSE(ring.resident(2 * kSecond, false));
        CHECK(ring.prefetch(2 * kSecond, 3 * kSecond) > 0);
        CHECK(ring.resident(2 * kSecond));
        CHECK(ring.resident(3 * kSecond, false));
        CHECK_FALSE(ring.resident(4 * kSecond));
        // Audio only (the pick meters): the frames' audio is read, their JPEGs are not.
        CHECK(ring.prefetchAudio(4 * kSecond, 5 * kSecond) == 3 * 1920 * sizeof(float));
        CHECK(ring.resident(4 * kSecond, false));
        CHECK(ring.resident(9 * kSecond / 2, false));
        CHECK(ring.resident(5 * kSecond, false));
    }
    {
        // Frames still in the write queue are in memory.
        FrameRing queued((dir / "q").string(), 3600 * kSecond, 1, 64ull << 20);
        StoredFrame frame;
        frame.taiNs = kSecond;
        frame.jpeg.assign(1000, 1);
        REQUIRE(queued.push(std::move(frame)));
        CHECK(queued.resident(kSecond));
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("the loaders read an urgent request before the queued ones")
{
    std::mutex mutex;
    std::condition_variable changed;
    bool release = false;
    int started = 0;
    std::vector<std::uint64_t> order;
    ReadAhead loader([&](ReadAhead::Request const& request) {
        std::unique_lock lock{mutex};
        order.push_back(request.fromNs);
        ++started;
        changed.notify_all();
        changed.wait(lock, [&] { return release; });
    });
    // Both loaders busy, then two queued requests and an urgent one.
    loader.request({1, 1, 1, 1});
    loader.request({1, 1, 2, 2});
    {
        std::unique_lock lock{mutex};
        REQUIRE(changed.wait_for(lock, std::chrono::seconds(2), [&] { return started == ReadAhead::kThreads; }));
    }
    loader.request({1, 1, 3, 3});
    loader.request({1, 1, 4, 4});
    loader.request({1, 1, 9, 9}, true);
    {
        std::unique_lock lock{mutex};
        release = true;
        changed.notify_all();
        REQUIRE(changed.wait_for(lock, std::chrono::seconds(2), [&] { return started == 5; }));
        REQUIRE(order.size() == 5);
        CHECK(order[2] == 9);
    }
}

TEST_CASE("the loaders read by priority, and the meters' and previews' reads never take the last free loader")
{
    using P = ReadAhead::Priority;
    auto const req = [](std::uint64_t id, P priority) {
        ReadAhead::Request r;
        r.channel = 1;
        r.camera = 1;
        r.fromNs = id;
        r.toNs = id;
        r.priority = priority;
        return r;
    };
    // Each read waits until its gate (by its id) is open.
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::uint64_t> order;
    std::vector<std::uint64_t> open;
    auto const read = [&](ReadAhead::Request const& request) {
        std::unique_lock lock{mutex};
        order.push_back(request.fromNs);
        changed.notify_all();
        changed.wait(lock, [&] { return std::find(open.begin(), open.end(), request.fromNs) != open.end() || std::find(open.begin(), open.end(), 0) != open.end(); });
    };
    auto const started = [&](std::size_t n) {
        std::unique_lock lock{mutex};
        return changed.wait_for(lock, std::chrono::seconds(2), [&] { return order.size() >= n; });
    };
    auto const openGate = [&](std::uint64_t id) {
        std::lock_guard lock{mutex};
        open.push_back(id);
        changed.notify_all();
    };
    SUBCASE("one loader reading a preview: the other takes no meter or preview, a channel's request at once")
    {
        ReadAhead loader(read);
        loader.request(req(1, P::Preview));
        REQUIRE(started(1));
        loader.request(req(2, P::Preview));
        loader.request(req(3, P::Meter));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        {
            std::lock_guard lock{mutex};
            CHECK(order.size() == 1);
        }
        loader.request(req(4, P::Channel));
        REQUIRE(started(2));
        {
            std::lock_guard lock{mutex};
            CHECK(order[1] == 4);
        }
        openGate(0);
    }
    SUBCASE("queued requests go by priority, the urgent one first")
    {
        ReadAhead loader(read);
        // One loader kept busy to the end (not a low request: the other may then take low ones), one until the
        // queue is full; the queue is then read one by one, in order.
        loader.request(req(100, P::Channel));
        loader.request(req(101, P::Channel));
        REQUIRE(started(2));
        loader.request(req(2, P::Preview));
        loader.request(req(3, P::Meter));
        loader.request(req(4, P::Aux));
        loader.request(req(5, P::Channel));
        loader.request(req(6, P::Urgent));
        for (std::uint64_t id : {101, 6, 5, 4, 3, 2})
        {
            openGate(id);
        }
        REQUIRE(started(7));
        {
            std::lock_guard lock{mutex};
            CHECK(std::vector<std::uint64_t>(order.begin() + 2, order.end()) == std::vector<std::uint64_t>{6, 5, 4, 3, 2});
        }
        openGate(0);
    }
}

TEST_CASE("a cached read of a ring never waits for the disk: a frame off the page cache is unread until it is read")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-cached-read";
    std::filesystem::remove_all(dir);
    constexpr std::uint64_t kSecond = 1000000000ull;
    {
        FrameRing ring(dir.string(), 3600 * kSecond, 1);
        for (int i = 0; i < 10; ++i)
        {
            StoredFrame frame;
            frame.taiNs = static_cast<std::uint64_t>(i + 1) * kSecond / 2;
            frame.jpeg.assign(64 * 1024, static_cast<std::uint8_t>(i));
            frame.audio.assign(1920, 0.25F);
            REQUIRE(ring.push(std::move(frame)));
        }
        // (Not checked right after the push: the ring drops a finished segment from the page cache on its own.)
        if (!evict(dir))
        {
            MESSAGE("the file system keeps the pages: skipped");
            return;
        }
        bool unread = false;
        auto cached = ring.findNearestCached(2 * kSecond, unread);
        CHECK(unread);
        CHECK_FALSE(cached);
        CHECK(ring.prefetch(2 * kSecond, 2 * kSecond) > 0);
        cached = ring.findNearestCached(2 * kSecond, unread);
        CHECK_FALSE(unread);
        REQUIRE(cached);
        CHECK(cached->jpeg.size() == 64 * 1024);
        CHECK(cached->jpeg[0] == 3);
        CHECK(cached->audio.size() == 1920);
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("a preview's stored picture never waits for the disk: unread, read ahead at the previews' priority, then there")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-preview-nowait";
    auto engine = recordedEngine(dir, false);
    std::mutex mutex;
    std::vector<ReadAhead::Request> previews;
    engine->setReadAheadObserver([&](ReadAhead::Request const& request, std::uint64_t) {
        std::lock_guard lock{mutex};
        if (request.priority == ReadAhead::Priority::Preview)
        {
            previews.push_back(request);
        }
    });
    std::vector<std::uint8_t> bytes;
    bool unread = true;
    CHECK(engine->storedPicture(1, at(20), bytes, &unread));
    CHECK_FALSE(unread);
    CHECK_FALSE(bytes.empty());
    // It read the second from there ahead (frames 20-70), at the previews' priority.
    auto const reads = [&] {
        std::lock_guard lock{mutex};
        return std::count_if(previews.begin(), previews.end(), [](auto const& r) { return r.camera == 1 && r.fromNs <= at(50) && at(50) <= r.toNs; });
    };
    for (int i = 0; i < 100 && reads() == 0; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(reads() == 1);
    if (!evict(dir / "media"))
    {
        MESSAGE("the file system keeps the pages: skipped");
        return;
    }
    // Off the page cache now: not read here. A preview asks again each grain; the loader reads it once more at most
    // every 500 ms, and then it is there.
    bytes.clear();
    CHECK_FALSE(engine->storedPicture(1, at(50), bytes, &unread));
    CHECK(unread);
    CHECK(bytes.empty());
    bool there = false;
    for (int i = 0; i < 100 && !there; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        there = engine->storedPicture(1, at(50), bytes, &unread);
        CHECK(there != unread);
    }
    CHECK(there);
    CHECK(reads() == 2);
    // Without `unread` (an export, a render) it reads as before.
    CHECK(engine->storedPicture(1, at(5), bytes));
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("channel 1 holds for the frames of a channel locked to it, and the locked channel holds with it")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-hold-locked";
    std::filesystem::remove_all(dir);
    auto const loaded = loadConfig({{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "2"}, {"REPLAY_CHANNELS", "2"}, {"REPLAY_BUFFER_HOURS", "0.01"},
                                       {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()},
                                       {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"REPLAY_WRITE_QUEUE_MB", "0"}, {"CH1_MOTION", "repeat"},
                                       {"CH2_MOTION", "repeat"}, {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}},
        {});
    auto engine = std::make_unique<Engine>(loaded.config, loaded.flat);
    engine->openBuffer();
    for (int i = 0; i < 300; ++i)
    {
        for (int camera = 1; camera <= 2; ++camera)
        {
            engine->ingestAudio(camera, at(i), std::vector<float>(960 * 2, 0.5F), 2);
            Frame10 frame;
            frame.allocate(64, 32);
            frame.fill(static_cast<std::uint16_t>(100 + 2 * i), 512, 512);
            engine->ingestVideo(camera, camera, at(i), std::move(frame));
        }
    }
    engine->setLock(2, true);
    engine->setAngle(2, 2);
    engine->setPosition(2, at(10));
    engine->setPosition(1, at(10));
    engine->play(1);
    std::uint64_t out = at(5000);
    auto const grain = [&] {
        auto first = engine->render(1, out);
        auto second = engine->render(2, out);
        out += kPeriod;
        return std::make_pair(std::move(first), std::move(second));
    };
    auto const before = grain();
    REQUIRE(before.second.positionNs >= at(10));
    REQUIRE(before.second.camera == 2);
    engine->setPosition(1, at(200));
    (void)grain();
    engine->pause(1);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    // Only camera 2's frames leave the page cache: channel 1's own (camera 1) are all in memory.
    REQUIRE(std::filesystem::exists(dir / "media" / "cam2"));
    if (!evict(dir / "media" / "cam2"))
    {
        MESSAGE("the file system keeps the pages: skipped");
        return;
    }
    engine->setPosition(1, at(250));
    engine->play(1);
    auto const held = grain();
    // Both held: the position before the step, silent.
    CHECK(held.first.positionNs == at(250));
    CHECK(held.second.positionNs == at(250));
    CHECK(std::all_of(held.first.audio.begin(), held.first.audio.end(), [](float v) { return v == 0.F; }));
    CHECK(std::all_of(held.second.audio.begin(), held.second.audio.end(), [](float v) { return v == 0.F; }));
    // Once the loader read camera 2's frames both play on, together, from where they held.
    bool moved = false;
    for (int i = 0; i < 100 && !moved; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        auto const next = grain();
        moved = next.first.positionNs > at(250);
        if (moved)
        {
            CHECK(next.first.positionNs == at(251));
            CHECK(next.second.positionNs == at(251));
        }
    }
    CHECK(moved);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("a channel whose next frame is not in memory holds on its last picture, silent, and plays on from there")
{
    for (int const holdMs : {2000, 0})
    {
        CAPTURE(holdMs);
        auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-hold";
        std::filesystem::remove_all(dir);
        auto const loaded = loadConfig({{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
                                           {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()},
                                           {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"REPLAY_WRITE_QUEUE_MB", "0"}, {"CH1_MOTION", "repeat"},
                                           {"REPLAY_PLAYOUT_DISK_HOLD_MS", std::to_string(holdMs)}, {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}},
            {});
        auto engine = std::make_unique<Engine>(loaded.config, loaded.flat);
        engine->openBuffer();
        for (int i = 0; i < 300; ++i)
        {
            engine->ingestAudio(1, at(i), std::vector<float>(960 * 2, 0.5F), 2);
            Frame10 frame;
            frame.allocate(64, 32);
            frame.fill(static_cast<std::uint16_t>(100 + 2 * i), 512, 512);
            engine->ingestVideo(1, 1, at(i), std::move(frame));
        }
        engine->setPosition(1, at(10));
        engine->play(1);
        std::uint64_t out = at(5000);
        auto const grain = [&] {
            auto frame = engine->render(1, out);
            out += kPeriod;
            return frame;
        };
        auto const before = grain();
        REQUIRE(before.positionNs >= at(10));
        // Far from the read-ahead: the frames from 200 on, off the page cache.
        engine->setPosition(1, at(200));
        (void)grain();
        engine->pause(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        if (!evict(dir / "media"))
        {
            MESSAGE("the file system keeps the pages: skipped");
            return;
        }
        engine->setPosition(1, at(250));
        engine->play(1);
        auto const first = grain();
        if (holdMs == 0)
        {
            CHECK(first.positionNs > at(250));
            CHECK(std::any_of(first.audio.begin(), first.audio.end(), [](float v) { return v != 0.F; }));
        }
        else
        {
            // Held: the position before the cue's step, the last picture again, silence.
            CHECK(first.positionNs == at(250));
            CHECK(std::all_of(first.audio.begin(), first.audio.end(), [](float v) { return v == 0.F; }));
            // The urgent read brings the frames in; the channel then plays on from where it held, one frame a grain.
            bool moved = false;
            for (int i = 0; i < 100 && !moved; ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                auto const next = grain();
                moved = next.positionNs > at(250);
                if (moved)
                {
                    CHECK(next.positionNs == at(251));
                }
            }
            CHECK(moved);
        }
        engine.reset();
        std::filesystem::remove_all(dir);
    }
}

TEST_CASE("the next playlist entry's first frames are read before OUT; the frames ahead of a cued clip at the cue")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-readahead";
    auto engine = recordedEngine(dir);
    auto const a = clipOf(*engine, 5, 14);
    auto const b = clipOf(*engine, 40, 49);
    Seen seen;
    seen.watch(*engine);
    std::uint64_t out = at(500);
    auto const render = [&](int grains) {
        for (int i = 0; i < grains; ++i)
        {
            (void)engine->render(1, out);
            out += kPeriod;
        }
    };

    SUBCASE("auto-advance and a cued next entry")
    {
        for (bool const advance : {true, false})
        {
            seen.clear();
            auto const list = engine->createPlaylist("x", {PlaylistEntry{a, 1, EndAction::Next, advance}, PlaylistEntry{b, 1, EndAction::Freeze, true}});
            engine->playPlaylist(1, list);
            // Entry a plays from frame 5: the frames ahead of it (read once: the second pass has them), and b's IN
            // (OUT is less than 2 s away), before b plays.
            render(1);
            CHECK(seen.startsAt(at(9), false) == advance);
            CHECK(seen.startsAt(at(40)));
        }
    }
    SUBCASE("the idle playlist: its next entry, and its first after a clip that ends")
    {
        auto const idle = engine->createPlaylist("idle", {PlaylistEntry{b}, PlaylistEntry{a}});
        std::string error;
        REQUIRE(engine->setIdlePlaylist(1, idle, error));
        engine->stop(1);
        render(1);
        CHECK(seen.startsAt(at(45), false));
        CHECK(seen.startsAt(at(5)));
        // A clip ending with freeze plays the idle playlist from b: b's IN is read before the clip's OUT.
        auto const c = clipOf(*engine, 20, 29);
        seen.clear();
        (void)engine->cueShot(1, c, {}, {}, true);
        render(1);
        CHECK(seen.startsAt(at(25), false));
        CHECK(seen.startsAt(at(40)));
    }
    SUBCASE("post-roll: the frames after OUT are read before OUT; off, they are not read at OUT")
    {
        auto const c = clipOf(*engine, 20, 29);
        (void)engine->cueShot(1, c, {}, {}, true);
        render(1);
        CHECK(seen.startsAt(at(29)));
        engine->live(1);
        auto clip = engine->clip(c);
        clip.postRoll = false;
        REQUIRE(engine->updateClip(clip) == ClipEdit::Ok);
        seen.clear();
        (void)engine->cueShot(1, c, {}, {}, true);
        render(1);
        CHECK_FALSE(seen.startsAt(at(29)));
    }
    SUBCASE("a cued clip (play on a red light) has its first frames read at the cue")
    {
        CHECK(engine->cueShot(1, b, {}, {}, false).ok());
        render(1);
        CHECK(seen.startsAt(at(40)));
        CHECK(seen.startsAt(at(49), false));
    }
    SUBCASE("live reads nothing ahead")
    {
        engine->live(1);
        render(5);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::lock_guard lock{seen.mutex};
        CHECK(seen.requests.empty());
    }
    engine->setReadAheadObserver({});
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("the aux track never waits for the disk: an audio item not in memory holds the aux, silent, until the loader read it")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-aux-nowait";
    std::filesystem::remove_all(dir);
    auto const loaded = loadConfig({{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
                                       {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()},
                                       {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"REPLAY_PROTECT_MAX_PCT", "90"}, {"CH1_MOTION", "repeat"},
                                       {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}},
        {});
    auto engine = std::make_unique<Engine>(loaded.config, loaded.flat);
    engine->openBuffer();
    for (int i = 0; i < 300; ++i)
    {
        engine->ingestAudio(1, at(i), std::vector<float>(960 * 2, 0.F), 2);
        Frame10 frame;
        frame.allocate(64, 32);
        frame.fill(static_cast<std::uint16_t>(100 + 2 * i), 512, 512);
        engine->ingestVideo(1, 1, at(i), std::move(frame));
    }
    // A 4 s audio item at 0.4.
    std::vector<float> tone(48000 * 4 * 2, 0.4F);
    auto const wav = writeWav(tone, 2, 48000);
    HttpRequest upload;
    upload.method = "POST";
    upload.path = "/api/v2/uploads";
    upload.body.assign(wav.begin(), wav.end());
    upload.query = "name=bed";
    REQUIRE(handleApi(*engine, upload).status == 201);
    auto const item = engine->audioItems().at(0);

    // The loaders are held busy, so nothing reads the aux for the output: the first camera read waits in the
    // observer, which runs under the engine's observer lock, so the loader that finishes the next read waits for
    // that lock (seen in read_ahead_bytes_total, counted before it).
    std::mutex mutex;
    std::condition_variable changed;
    bool release = false;
    int blocked = 0;
    std::uint64_t blockedBytes = 0;
    engine->setReadAheadObserver([&](ReadAhead::Request const& request, std::uint64_t bytes) {
        if (!request.file.empty())
        {
            return;
        }
        std::unique_lock lock{mutex};
        ++blocked;
        blockedBytes += bytes;
        changed.notify_all();
        changed.wait(lock, [&] { return release; });
    });
    auto const freeLoaders = [&] {
        {
            std::lock_guard lock{mutex};
            release = true;
        }
        changed.notify_all();
    };
    // Whatever happens below, the loaders are let go and the engine ends before the observer's state does.
    struct Guard
    {
        std::function<void()> done;
        ~Guard() { done(); }
    } const guard{[&] {
        freeLoaders();
        engine->setReadAheadObserver({});
        engine.reset();
        std::filesystem::remove_all(dir);
    }};
    std::uint64_t out = at(5000);
    auto const grain = [&] {
        auto frame = engine->render(1, out);
        out += kPeriod;
        return frame;
    };
    auto const readBytes = [&] {
        auto const text = engine->metrics().render();
        auto const key = std::string("mxl_replay_read_ahead_bytes_total{channel=\"1\"} ");
        auto const at = text.find(key);
        return at == std::string::npos ? 0.0 : std::stod(text.substr(at + key.size()));
    };
    engine->setPosition(1, at(0));
    engine->play(1);
    (void)grain();
    {
        std::unique_lock lock{mutex};
        REQUIRE(changed.wait_for(lock, std::chrono::seconds(2), [&] { return blocked >= 1; }));
    }
    engine->setPosition(1, at(200));
    (void)grain();
    engine->pause(1);
    bool bothBusy = false;
    for (int i = 0; i < 200 && !bothBusy; ++i)
    {
        std::uint64_t first = 0;
        {
            std::lock_guard lock{mutex};
            first = blockedBytes;
        }
        bothBusy = readBytes() > static_cast<double>(first);
        if (!bothBusy)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    REQUIRE(bothBusy);
    if (!evict(dir / "media" / "library" / "audio"))
    {
        MESSAGE("the file system keeps the pages: skipped");
        return;
    }
    auto const a = clipOf(*engine, 10, 290);
    PlaylistEntry entry{a, 1, EndAction::Freeze, true};
    entry.ownAudio = false;
    AuxTrack aux;
    aux.source = item.id;
    aux.fadeOutFrames = 0;
    engine->playPlaylist(1, engine->createPlaylist("bed", {entry}, false, aux));
    // Rendered at once, silent: the aux holds at its start for the samples the loader has not read.
    std::vector<float> left;
    auto const keep = [&](RenderedFrame const& frame) {
        for (std::size_t s = 0; s < frame.audio.size(); s += 2)
        {
            left.push_back(frame.audio[s]);
        }
    };
    for (int i = 0; i < 5; ++i)
    {
        auto const started = std::chrono::steady_clock::now();
        auto const frame = grain();
        CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(200));
        CHECK(std::all_of(frame.audio.begin(), frame.audio.end(), [](float v) { return v == 0.F; }));
        keep(frame);
    }
    auto const metrics = engine->metrics().render();
    CHECK(metrics.find("mxl_replay_playout_aux_holds_total{channel=\"1\"} 1") != std::string::npos);
    CHECK(metrics.find("mxl_replay_playout_aux_hold_grains_total{channel=\"1\"} 5") != std::string::npos);
    // The loaders free: the aux is read and plays from its start (where it held), faded in, without a click.
    freeLoaders();
    bool playing = false;
    for (int i = 0; i < 100 && !playing; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        auto const frame = grain();
        keep(frame);
        playing = frame.audio.back() > 0.39F;
    }
    CHECK(playing);
    float maxStep = 0;
    for (std::size_t i = 1; i < left.size(); ++i)
    {
        maxStep = std::max(maxStep, std::fabs(left[i] - left[i - 1]));
    }
    CHECK(maxStep < 0.01F);
}
