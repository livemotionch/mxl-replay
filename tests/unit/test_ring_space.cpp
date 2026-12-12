// FrameRing on a full volume (1.8.7-lm.33, the floor on its own thread since lm.41, IMPLEMENTATION_PLAN.md deviation 92): the ring frees its oldest
// unprotected segments before a write fails, retries a write that failed for lack of space, never deletes what a
// clip keeps and reports when only that is left. The volume is simulated with the ring's storage hooks: its free
// space is its capacity minus the files in its directories, and a write that does not fit fails with ENOSPC.

#include <doctest/doctest.h>

#include "record/ring.hpp"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

using namespace replay;

namespace
{
constexpr std::uint64_t kSecond = 1000000000ull;
constexpr std::size_t kJpegBytes = 1000;
// A record: 16 bytes of header, the JPEG and two float samples.
constexpr std::uint64_t kRecordBytes = 16 + kJpegBytes + 2 * sizeof(float);

// Without throwing: a ring still alive may delete a file meanwhile (its janitor).
void removeDir(std::filesystem::path const& dir)
{
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

std::filesystem::path freshDir(char const* name)
{
    auto const dir = std::filesystem::temp_directory_path() / name;
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

StoredFrame frameAt(std::uint64_t tai, std::uint8_t value)
{
    StoredFrame frame;
    frame.taiNs = tai;
    frame.jpeg.assign(kJpegBytes, value);
    frame.audio = {static_cast<float>(value), 0.5F};
    return frame;
}

// Frame i at (i + 1) / 4 s: with 1 s segments, five frames a segment.
std::uint64_t taiOf(int i)
{
    return static_cast<std::uint64_t>(i + 1) * kSecond / 4;
}

std::uint64_t filesIn(std::filesystem::path const& dir, char const* extension = nullptr)
{
    std::uint64_t total = 0;
    std::error_code ec;
    for (auto const& item : std::filesystem::directory_iterator(dir, ec))
    {
        if (item.is_regular_file(ec) && (extension == nullptr || item.path().extension() == extension))
        {
            total += extension == nullptr ? item.file_size(ec) : 1;
        }
    }
    return total;
}

// A volume of `capacity` bytes holding `dirs`. `report` is what it tells the ring about its free space
// (the real figure by default); writes fail with ENOSPC once the files would pass the capacity.
struct Volume
{
    std::uint64_t capacity = 0;
    std::vector<std::filesystem::path> dirs;
    std::uint64_t reportFree = 0; // > 0: reported instead of the real free space
    std::uint64_t refused = 0;

    std::uint64_t used() const
    {
        std::uint64_t total = 0;
        for (auto const& dir : dirs)
        {
            total += filesIn(dir);
        }
        return total;
    }
    std::uint64_t free() const
    {
        auto const u = used();
        return u < capacity ? capacity - u : 0;
    }
};

FrameRing::StorageHooks hooksFor(std::shared_ptr<Volume> const& volume)
{
    FrameRing::StorageHooks hooks;
    hooks.volume = [volume](std::string const&) { return std::to_string(reinterpret_cast<std::uintptr_t>(volume.get())); };
    hooks.space = [volume](std::string const&) -> std::optional<FrameRing::VolumeSpace> {
        return FrameRing::VolumeSpace{volume->reportFree > 0 ? volume->reportFree : volume->free(), volume->capacity};
    };
    hooks.beforeWrite = [volume](std::string const&, std::uint64_t bytes) {
        if (volume->used() + bytes > volume->capacity)
        {
            ++volume->refused;
            return ENOSPC;
        }
        return 0;
    };
    return hooks;
}
} // namespace

TEST_CASE("ring on a full volume: frees its oldest unprotected segments at the floor, keeps the clips' segments")
{
    auto const dir = freshDir("mxl-replay-ring-space-floor");
    auto const volume = std::make_shared<Volume>();
    volume->capacity = 40000;
    volume->dirs = {dir};
    {
        // A retention of an hour: without the floor nothing would expire in this test.
        FrameRing ring(dir.string(), 3600 * kSecond, 1);
        ring.setStorageHooks(hooksFor(volume));
        ring.setFreeSpaceFloor(12000);
        ring.protect(taiOf(1), taiOf(1)); // a clip in the first segment
        // 50 s at four frames a second: about 200 KB, five times the volume. The space thread keeps the
        // floor between two frames, as it has 20 ms to a second segment's worth of frames to do it live.
        for (int i = 0; i < 200; ++i)
        {
            CHECK(ring.push(frameAt(taiOf(i), static_cast<std::uint8_t>(i))));
            FrameRing::waitForSpaceThread();
        }
        CHECK(ring.writeFailures() == 0);
        CHECK(volume->refused == 0); // the floor freed space before any write failed
        CHECK(volume->used() <= volume->capacity);
        CHECK(ring.spaceFreedSegments() > 0);
        CHECK(ring.spaceFreedBytes() >= ring.spaceFreedSegments() * kRecordBytes);
        CHECK_FALSE(ring.spaceExhausted());
        // The clip's frame stays, the unprotected frames after it went first.
        auto const kept = ring.findNearest(taiOf(1));
        REQUIRE(kept);
        CHECK(kept->taiNs == taiOf(1));
        CHECK(kept->jpeg[0] == 1);
        CHECK(ring.oldestNs() == taiOf(0));
        CHECK(ring.findAtOrBefore(taiOf(10))->taiNs == taiOf(4)); // the second segment (5–9) and on are gone
        // The buffer reaches back to the first frame after the deleted segments, not to the clip.
        CHECK(ring.bufferStartNs() > taiOf(10));
        CHECK(ring.bufferSeconds() < 30.0);
        CHECK(ring.bufferSeconds() > 2.0);
        auto const start = ring.findNearest(ring.bufferStartNs());
        REQUIRE(start);
        CHECK(start->taiNs == ring.bufferStartNs());
        CHECK(ring.newestNs() == taiOf(199));
        CHECK(ring.findNearest(taiOf(199))->jpeg[0] == 199);
    }
    // What the ring deleted is gone from the disk too: a restart finds the same buffer.
    FrameRing again(dir.string(), 3600 * kSecond, 1);
    CHECK(again.findNearest(taiOf(1))->taiNs == taiOf(1));
    CHECK(again.newestNs() == taiOf(199));
    CHECK(again.size() < 200);
    removeDir(dir);
}

TEST_CASE("ring on a full volume: a write that fails for lack of space frees space and is written once more")
{
    auto const dir = freshDir("mxl-replay-ring-space-retry");
    auto const volume = std::make_shared<Volume>();
    volume->capacity = 30000;
    volume->dirs = {dir};
    // The volume claims plenty of space, so the floor never acts: only a failed write can free space.
    volume->reportFree = 1ull << 40;
    {
        FrameRing ring(dir.string(), 3600 * kSecond, 1);
        ring.setStorageHooks(hooksFor(volume));
        ring.setFreeSpaceFloor(1);
        for (int i = 0; i < 200; ++i)
        {
            CHECK(ring.push(frameAt(taiOf(i), static_cast<std::uint8_t>(i))));
        }
        CHECK(volume->refused > 0);
        CHECK(ring.spaceRetries() > 0);
        CHECK(ring.writeFailures() == 0);
        CHECK(ring.spaceFreedSegments() > 0);
        CHECK(volume->used() <= volume->capacity);
        // Every frame of the buffer reads back whole: a write cut off by the full volume left no partial record.
        for (auto tai = ring.bufferStartNs(); tai <= ring.newestNs(); tai += kSecond / 4)
        {
            auto const frame = ring.findNearest(tai);
            REQUIRE(frame);
            CHECK(frame->taiNs == tai);
            CHECK(frame->jpeg.size() == kJpegBytes);
            CHECK(frame->jpeg.back() == static_cast<std::uint8_t>(tai / (kSecond / 4) - 1));
        }
    }
    removeDir(dir);
}

TEST_CASE("ring on a full volume: with only clips left the recording stops as before, says so, and goes on once a clip goes")
{
    auto const dir = freshDir("mxl-replay-ring-space-protected");
    auto const volume = std::make_shared<Volume>();
    volume->capacity = 30000;
    volume->dirs = {dir};
    FrameRing ring(dir.string(), 3600 * kSecond, 1);
    ring.setStorageHooks(hooksFor(volume));
    ring.setFreeSpaceFloor(5000);
    auto const all = std::numeric_limits<std::uint64_t>::max();
    ring.protect(0, all);
    int stored = 0;
    int refused = 0;
    for (int i = 0; i < 100; ++i)
    {
        if (ring.push(frameAt(taiOf(i), static_cast<std::uint8_t>(i))))
        {
            ++stored;
        }
        else
        {
            ++refused;
        }
    }
    CHECK(stored > 10);
    CHECK(refused > 0);
    CHECK(ring.writeFailures() == static_cast<std::uint64_t>(refused));
    CHECK(ring.spaceFreedSegments() == 0);
    CHECK(ring.spaceExhausted());
    CHECK(ring.size() == static_cast<std::size_t>(stored));
    CHECK(ring.findNearest(taiOf(0))->jpeg[0] == 0);
    // The clip is deleted: the next segment frees space and the recording goes on.
    ring.unprotect(0, all);
    for (int i = 100; i < 140; ++i)
    {
        CHECK(ring.push(frameAt(taiOf(i), static_cast<std::uint8_t>(i))));
    }
    CHECK_FALSE(ring.spaceExhausted());
    CHECK(ring.spaceFreedSegments() > 0);
    CHECK(ring.newestNs() == taiOf(139));
    removeDir(dir);
}

TEST_CASE("ring on a full volume: with stripes only the full volume's segments go")
{
    auto const a = freshDir("mxl-replay-ring-space-stripe-a");
    auto const b = freshDir("mxl-replay-ring-space-stripe-b");
    auto const small = std::make_shared<Volume>();
    small->capacity = 25000;
    small->dirs = {a};
    auto const large = std::make_shared<Volume>();
    large->capacity = 1ull << 30;
    large->dirs = {b};
    {
        FrameRing ring(a.string(), 3600 * kSecond, 1, 0, {b.string()});
        auto const smallHooks = hooksFor(small);
        auto const largeHooks = hooksFor(large);
        auto const in = [&](std::string const& path) { return path.rfind(a.string(), 0) == 0; };
        FrameRing::StorageHooks hooks;
        hooks.space = [=](std::string const& d) { return in(d) ? smallHooks.space(d) : largeHooks.space(d); };
        hooks.volume = [=](std::string const& d) { return in(d) ? smallHooks.volume(d) : largeHooks.volume(d); };
        hooks.beforeWrite = [=](std::string const& p, std::uint64_t bytes) { return in(p) ? smallHooks.beforeWrite(p, bytes) : largeHooks.beforeWrite(p, bytes); };
        ring.setStorageHooks(hooks);
        ring.setFreeSpaceFloor(8000);
        // 40 segments, 20 on each stripe.
        for (int i = 0; i < 200; ++i)
        {
            CHECK(ring.push(frameAt(taiOf(i), static_cast<std::uint8_t>(i))));
        }
        CHECK(ring.writeFailures() == 0);
        CHECK(ring.spaceFreedSegments() > 0);
    }
    CHECK(filesIn(b, ".bin") == 20);
    CHECK(filesIn(a, ".bin") < 20);
    CHECK(small->used() <= small->capacity);
    removeDir(a);
    removeDir(b);
}

TEST_CASE("ring on a full volume: two cameras on one volume both keep recording, the oldest segments go first")
{
    auto const a = freshDir("mxl-replay-ring-space-cam1");
    auto const b = freshDir("mxl-replay-ring-space-cam2");
    auto const volume = std::make_shared<Volume>();
    volume->capacity = 60000;
    volume->dirs = {a, b};
    FrameRing one(a.string(), 3600 * kSecond, 1, 1u << 20);
    FrameRing two(b.string(), 3600 * kSecond, 1, 1u << 20);
    one.setStorageHooks(hooksFor(volume));
    two.setStorageHooks(hooksFor(volume));
    one.setFreeSpaceFloor(15000);
    two.setFreeSpaceFloor(15000);
    for (int i = 0; i < 400; ++i)
    {
        CHECK(one.push(frameAt(taiOf(i), static_cast<std::uint8_t>(i))));
        CHECK(two.push(frameAt(taiOf(i), static_cast<std::uint8_t>(i))));
        // Each writer thread writes its frame before the next (as the recorder's grains pace them).
        CHECK(one.waitFor(taiOf(i), std::chrono::seconds(5)));
        while (one.queuedBytes() > 0 || two.queuedBytes() > 0)
        {
            std::this_thread::yield();
        }
    }
    CHECK(one.writeFailures() == 0);
    CHECK(two.writeFailures() == 0);
    CHECK(one.spaceFreedSegments() > 0);
    CHECK(two.spaceFreedSegments() > 0);
    CHECK(volume->used() <= volume->capacity);
    // The oldest segment on the volume goes, whichever camera's: their buffers stay within about a segment.
    auto const gap = one.bufferSeconds() > two.bufferSeconds() ? one.bufferSeconds() - two.bufferSeconds() : two.bufferSeconds() - one.bufferSeconds();
    CHECK(gap <= 1.5);
    CHECK(one.bufferSeconds() > 3.0);
    CHECK(two.bufferSeconds() > 3.0);
    removeDir(a);
    removeDir(b);
}

TEST_CASE("ring buffer start: after the retention the first kept frame, frames only a clip keeps do not count")
{
    auto const dir = freshDir("mxl-replay-ring-space-start");
    {
    FrameRing ring(dir.string(), 3 * kSecond, 1);
    CHECK(ring.bufferStartNs() == 0);
    CHECK(ring.bufferSeconds() == 0.0);
    ring.protect(taiOf(1), taiOf(1));
    for (int i = 0; i < 40; ++i) // 0.25–10 s
    {
        CHECK(ring.push(frameAt(taiOf(i), static_cast<std::uint8_t>(i))));
    }
    // Segments of five frames (1.25 s). At 10 s (cutoff 7 s) the segments up to frame 24 (6.25 s) expired,
    // except the clip's first one.
    ring.enforceRetention();
    CHECK(ring.oldestNs() == taiOf(0));
    auto const start = ring.bufferStartNs();
    CHECK(start == taiOf(25));
    CHECK(ring.findNearest(start)->taiNs == start);
    CHECK(ring.bufferSeconds() == doctest::Approx(static_cast<double>(10 * kSecond - start) / 1e9));
    CHECK(ring.spaceFreedSegments() == 0); // the retention's deletions are not counted as a lack of space
    }
    removeDir(dir);
}

TEST_CASE("ring on a volume full of clips: the clips stay, what does not fit is lost without a file per frame, and the state does not flap")
{
    auto const dir = freshDir("mxl-replay-ring-space-clips");
    auto const volume = std::make_shared<Volume>();
    volume->capacity = 23000;
    volume->dirs = {dir};
    {
        FrameRing ring(dir.string(), 3600 * kSecond, 1);
        ring.setStorageHooks(hooksFor(volume));
        // A floor above a segment: once the clip fills the volume, a segment's worth no longer gets it back.
        ring.setFreeSpaceFloor(8000);
        ring.protect(taiOf(0), taiOf(19)); // a clip over the first four segments: a fifth does not fit beside it
        bool seen = false;
        bool flapped = false;
        int stored = 0;
        for (int i = 0; i < 200; ++i)
        {
            stored += ring.push(frameAt(taiOf(i), static_cast<std::uint8_t>(i))) ? 1 : 0;
            seen = seen || ring.spaceExhausted();
            flapped = flapped || (seen && !ring.spaceExhausted());
        }
        // Only what was recorded after the clip can go: then the frames that do not fit are lost, for half a second at a
        // time without touching the disk (no file is made and deleted per frame), and nothing empty is counted as freed.
        CHECK(seen);
        CHECK_FALSE(flapped); // set once, cleared only when a check frees what it needs
        CHECK(stored > 15);
        CHECK(stored < 200);
        CHECK(ring.writeFailures() == static_cast<std::uint64_t>(200 - stored));
        CHECK(ring.spaceFreedSegments() * 5 * kRecordBytes <= ring.spaceFreedBytes() + ring.spaceFreedSegments() * 16);
        std::uint64_t headerOnly = 0;
        for (auto const& item : std::filesystem::directory_iterator(dir))
        {
            headerOnly += item.path().extension() == ".bin" && item.file_size() <= 8 ? 1 : 0;
        }
        CHECK(headerOnly == 0);
        for (int i = 0; i < 20; ++i)
        {
            auto const frame = ring.findNearest(taiOf(i));
            REQUIRE(frame);
            CHECK(frame->taiNs == taiOf(i));
        }
        CHECK(volume->used() <= volume->capacity);
        // The clip goes: its segments go at the next check, the floor is back and so is the state.
        ring.unprotect(taiOf(0), taiOf(19));
        for (int i = 200; i < 220; ++i)
        {
            CHECK(ring.push(frameAt(taiOf(i), static_cast<std::uint8_t>(i))));
        }
        CHECK_FALSE(ring.spaceExhausted());
    }
    removeDir(dir);
}

TEST_CASE("ring on a full volume: the floor is kept on the space thread, a slow volume does not hold up the writer")
{
    auto const dir = freshDir("mxl-replay-ring-space-thread");
    auto const volume = std::make_shared<Volume>();
    volume->capacity = 1ull << 30;
    volume->dirs = {dir};
    {
        FrameRing ring(dir.string(), 3600 * kSecond, 1, 0);
        auto hooks = hooksFor(volume);
        // The volume's space takes 200 ms to answer (statvfs on a busy network volume) and is always short.
        hooks.space = [volume](std::string const&) -> std::optional<FrameRing::VolumeSpace> {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            return FrameRing::VolumeSpace{0, volume->capacity};
        };
        ring.setStorageHooks(hooks);
        ring.setFreeSpaceFloor(1);
        auto slowest = std::chrono::steady_clock::duration::zero();
        // 10 segments: each new one asks the space thread to look, none waits for it.
        for (int i = 0; i < 50; ++i)
        {
            auto const before = std::chrono::steady_clock::now();
            CHECK(ring.push(frameAt(taiOf(i), static_cast<std::uint8_t>(i))));
            slowest = std::max(slowest, std::chrono::steady_clock::now() - before);
        }
        CHECK(slowest < std::chrono::milliseconds(100));
        FrameRing::waitForSpaceThread();
        CHECK(ring.spaceFreedSegments() > 0);
        CHECK(ring.writeFailures() == 0);
    }
    removeDir(dir);
}
