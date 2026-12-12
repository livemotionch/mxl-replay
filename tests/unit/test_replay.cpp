#include <doctest/doctest.h>

#include "app/engine.hpp"
#include "config/config.hpp"
#include "domain/scan.hpp"
#include "flow/cuda_flow.hpp"
#include "flow/dis.hpp"
#include "library/catalog.hpp"
#include "media/anc.hpp"
#include "media/audio.hpp"
#include "media/jpeg.hpp"
#include "media/timebase.hpp"
#include "media/v210.hpp"
#include "mxl/io.hpp"
#include "nmos/ids.hpp"
#include "ops/httpserver.hpp"
#include "ops/api.hpp"
#include "ops/metrics.hpp"
#include "playout/scheduler.hpp"
#include "playout/shotbox.hpp"
#include "record/hfr.hpp"
#include "record/ring.hpp"
#include "util/logging.hpp"
#include "util/uuid.hpp"
#include "v2_test.hpp"

#include <arpa/inet.h>
#include <sqlite3.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <thread>

using namespace replay;

TEST_CASE("tai index matches the MXL rounding vectors")
{
    CHECK(timestampToIndex(50, 1, 0) == 0);
    CHECK(timestampToIndex(30000, 1001, 0) == 0);
    auto const period = indexToTimestamp(30000, 1001, 1);
    CHECK(timestampToIndex(30000, 1001, period) == 1);
    CHECK(framePeriodNs(50, 1) == 20000000);
}

TEST_CASE("audio cadence is 960 at 50 and around 1601.6 at 29.97")
{
    CHECK(audioSamplesForFrame(0, 50, 1) == 960);
    CHECK(audioSamplesForFrame(10, 50, 1) == 960);
    int total = 0;
    for (std::uint64_t i = 0; i < 5; ++i)
    {
        int const n = audioSamplesForFrame(i, 30000, 1001);
        CHECK(n >= 1601);
        CHECK(n <= 1602);
        total += n;
    }
    CHECK(total == 8008);
    int total60 = 0;
    for (std::uint64_t i = 0; i < 5; ++i)
    {
        int const n = audioSamplesForFrame(i, 60000, 1001);
        CHECK(n >= 800);
        CHECK(n <= 801);
        total60 += n;
    }
    CHECK(total60 == 4004);
}

TEST_CASE("scheduler ramps speed and keeps the angle position")
{
    Scheduler scheduler;
    scheduler.framePeriodNs = 1000;
    scheduler.positionNs = 0;
    scheduler.playing = true;
    scheduler.speed = 1;
    scheduler.setTargetSpeed(0.5, 3);
    CHECK(scheduler.step() == doctest::Approx(1.0 + (0.5 - 1.0) * 1.0 / 3.0));
    CHECK(scheduler.step() == doctest::Approx(1.0 + (0.5 - 1.0) * 2.0 / 3.0));
    CHECK(scheduler.step() == doctest::Approx(0.5));
    auto const position = scheduler.positionNs;
    scheduler.camera = 2;
    CHECK(scheduler.positionNs == position);
    scheduler.playing = false;
    scheduler.scrubFrames(-2);
    CHECK(scheduler.positionNs == position - 2000);
}

TEST_CASE("source picker snaps HFR frames and interpolates the rest")
{
    auto const exact = pickSource(0, 0, 20000000, 1, 0.1, MotionMode::Interpolate);
    CHECK(exact.kind == SourcePick::Kind::Exact);
    auto const snapped = pickSource(400000, 0, 20000000, 3, 0.1, MotionMode::Interpolate);
    CHECK(snapped.snapped);
    auto const between = pickSource(5000000, 0, 20000000, 3, 0.1, MotionMode::Interpolate);
    CHECK(between.kind == SourcePick::Kind::Interpolate);
    CHECK(between.phase == doctest::Approx(0.75).epsilon(0.02));
    auto const repeated = pickSource(5000000, 0, 20000000, 3, 0.1, MotionMode::Repeat);
    CHECK(repeated.kind == SourcePick::Kind::Repeat);
}

TEST_CASE("phased HFR repeats a missing phase")
{
    std::vector<PhaseGrain> grains(3);
    grains[0] = PhaseGrain{0, 1000, true, 10};
    grains[1] = PhaseGrain{1, 1000, false, 0};
    grains[2] = PhaseGrain{2, 1000, true, 30};
    auto const result = interleavePhases(grains, 3, 30000);
    CHECK(result.missing == 1);
    CHECK(result.frames.size() == 3);
    bool sawRepeat = false;
    for (auto const& frame : result.frames)
    {
        if (frame.repeated)
        {
            sawRepeat = true;
            CHECK((frame.payload == 10 || frame.payload == 30));
        }
    }
    CHECK(sawRepeat);
    CHECK(result.frames[0].timeNs <= result.frames[1].timeNs);
    CHECK(result.frames[1].timeNs <= result.frames[2].timeNs);
}

TEST_CASE("an interlaced video flow is unsupported in a progressive house, a progressive one is recorded")
{
    auto const house = parseVideoFormat("1080p50");
    CHECK(videoInputMode(R"({"format":"urn:x-nmos:format:video","interlace_mode":"interlaced_tff"})", house).unsupported == "interlaced");
    CHECK(videoInputMode(R"({"format":"urn:x-nmos:format:video","interlace_mode":"interlaced_bff"})", house).unsupported == "interlaced");
    CHECK(videoInputMode(R"({"format":"urn:x-nmos:format:video","interlace_mode":"interlaced_psf"})", house).unsupported == "interlaced");
    CHECK(videoInputMode(R"({"format":"urn:x-nmos:format:video","interlace_mode":"progressive"})", house).unsupported.empty());
    // Nothing to go by: read as before.
    CHECK(videoInputMode(R"({"format":"urn:x-nmos:format:video"})", house).unsupported.empty());
    CHECK(videoInputMode("", house).unsupported.empty());
}

TEST_CASE("a grain the writer never wrote is not a drop, a grain the reader missed is")
{
    std::uint64_t const start = 1000000000000ull;
    std::uint64_t const history = 49 * 20000000ull; // 50 grains at 50p
    ReaderWait wait;
    // Following the writer: a grain that left the history was missed (the encode stalled).
    CHECK(wait.lateIsDrop(start, history));
    // The writer had not written the reader's grain; 5 ms later it is gone: the writer
    // started after it (a player that opens its flows before it writes).
    wait.wait(start);
    CHECK_FALSE(wait.lateIsDrop(start + 5000000, history));
    // Longer than the history between two looks: the writer may have written it meanwhile.
    CHECK(wait.lateIsDrop(start + history, history));
    // Unknown history: every late grain counts, as before.
    CHECK(wait.lateIsDrop(start + 5000000, 0));
    // A grain read ends the wait.
    wait.read();
    CHECK(wait.lateIsDrop(start + 5000000, history));
}

TEST_CASE("an input without new grains stops once and resumes with its gap")
{
    std::uint64_t const start = 1000000000000ull;
    std::uint64_t const second = 1000000000ull;
    InputWatch watch{2 * second};
    // Not connected yet: nothing to watch.
    CHECK_FALSE(watch.idle(start + 10 * second));
    watch.connect(start);
    watch.recorded(start + second);
    // Grains every 20 ms, then the writer goes away: nothing until the timeout after the last one.
    CHECK_FALSE(watch.idle(start + 2 * second));
    CHECK_FALSE(watch.idle(start + 3 * second - 1));
    CHECK(watch.idle(start + 3 * second));
    CHECK(watch.reason(true) == std::string("no_grains"));
    CHECK(watch.reason(false) == std::string("flow_missing"));
    // Logged once, not on every step while it stays stopped.
    CHECK_FALSE(watch.idle(start + 4 * second));
    CHECK_FALSE(watch.idle(start + 60 * second));
    // The flow is back: the gap is the time since the last recorded grain.
    CHECK(watch.recorded(start + 8 * second) == 7 * second);
    CHECK_FALSE(watch.stopped);
    // A grain while running reports no gap; grains that arrive but cannot be recorded do not count.
    CHECK(watch.recorded(start + 8 * second + 20000000) == 0);
    watch.skipped = 3;
    CHECK(watch.idle(start + 11 * second));
    CHECK(watch.reason(true) == std::string("invalid_grains"));
    // A camera connected while its flow is missing stops after the timeout as well.
    InputWatch missing{2 * second};
    missing.connect(start);
    CHECK_FALSE(missing.idle(start + second));
    CHECK(missing.idle(start + 2 * second));
    // A clock that steps back does not stop an input.
    InputWatch back{2 * second};
    back.connect(start);
    CHECK_FALSE(back.idle(start - 10 * second));
}

namespace
{
constexpr std::uint64_t kSecond = 1000000000ull;

std::filesystem::path freshDir(char const* name)
{
    auto const dir = std::filesystem::temp_directory_path() / name;
    std::filesystem::remove_all(dir);
    return dir;
}

StoredFrame frameAt(std::uint64_t tai, std::uint8_t value)
{
    StoredFrame frame;
    frame.taiNs = tai;
    frame.jpeg = {value, static_cast<std::uint8_t>(value + 1)};
    frame.audio = {static_cast<float>(value), 0.5F};
    return frame;
}

// What the shotbox click of /api/v1 did, with the v2 engine commands (SPECIFICATION.md §14.8: cue and play replace a
// click): a clip or playlist the channel does not have (or ended) is cued; a cued or paused one plays where it stands; a
// playing one pauses. The shot after it.
ShotState click(Engine& engine, int channel, std::string const& id)
{
    engine.commitSync();
    auto const state = replay::test::channel(engine, channel);
    auto const shot = replay::test::text(state, "shot");
    bool const same = replay::test::text(state, "shot_id") == id;
    if (!same || shot == "idle" || shot == "ended")
    {
        bool const isClip = !engine.clip(id).id.empty();
        (void)engine.cueShot(channel, isClip ? id : std::string{}, isClip ? std::string{} : id, {}, false);
    }
    else if (shot == "cued" || shot == "paused")
    {
        engine.play(channel);
    }
    else
    {
        engine.pause(channel);
    }
    auto const after = replay::test::text(replay::test::channel(engine, channel), "shot");
    return after == "cued" ? ShotState::Cued : after == "playing" ? ShotState::Playing : after == "paused" ? ShotState::Paused : after == "ended" ? ShotState::Ended : ShotState::Idle;
}

void playClip(Engine& engine, int channel, std::string const& id)
{
    (void)engine.cueShot(channel, id, {}, {}, true);
}
} // namespace

TEST_CASE("disk ring reads frames back and survives a restart")
{
    auto const dir = freshDir("mxl-replay-ring-reopen");
    {
        FrameRing ring(dir.string(), 3600 * kSecond, 1);
        for (int i = 0; i < 10; ++i)
        {
            CHECK(ring.push(frameAt(static_cast<std::uint64_t>(i + 1) * kSecond / 2, static_cast<std::uint8_t>(i))));
        }
        CHECK(ring.size() == 10);
        auto const frame = ring.findNearest(3 * kSecond / 2 + 1);
        REQUIRE(frame);
        CHECK(frame->jpeg == std::vector<std::uint8_t>{2, 3});
        CHECK(frame->audio == std::vector<float>{2.0F, 0.5F});
        CHECK_FALSE(ring.push(frameAt(kSecond, 99)));
        CHECK(ring.segmentCount() == 4);
    }
    // 1.0.x files are removed; a record cut off at the end of a segment is ignored.
    std::ofstream(dir / "cam1_seg0.bin") << "old";
    std::vector<std::filesystem::path> segments;
    for (auto const& item : std::filesystem::directory_iterator(dir))
    {
        if (item.path().filename().string().rfind("seg-", 0) == 0)
        {
            segments.push_back(item.path());
        }
    }
    std::sort(segments.begin(), segments.end());
    REQUIRE(!segments.empty());
    {
        std::ofstream tail(segments.back(), std::ios::binary | std::ios::app);
        std::string const garbage(20, '\xff');
        tail << garbage;
    }
    FrameRing again(dir.string(), 3600 * kSecond, 1);
    CHECK(again.size() == 10);
    CHECK(again.findAtOrBefore(5 * kSecond)->jpeg[0] == 9);
    CHECK_FALSE(std::filesystem::exists(dir / "cam1_seg0.bin"));
    CHECK(again.push(frameAt(6 * kSecond, 20)));
    CHECK(again.findAfter(5 * kSecond)->jpeg[0] == 20);
    std::filesystem::remove_all(dir);
}

TEST_CASE("disk ring with a write queue finds every frame at once, keeps it on disk and drops what does not fit")
{
    auto const dir = freshDir("mxl-replay-ring-queue");
    {
        FrameRing ring(dir.string(), 3600 * kSecond, 1, 1u << 20);
        for (int i = 0; i < 200; ++i)
        {
            auto const tai = static_cast<std::uint64_t>(i + 1) * kSecond / 20;
            CHECK(ring.push(frameAt(tai, static_cast<std::uint8_t>(i))));
            // Found straight after the push, written or still queued.
            CHECK(ring.newestNs() == tai);
            auto const nearest = ring.findNearest(tai);
            REQUIRE(nearest);
            CHECK(nearest->taiNs == tai);
            CHECK(nearest->jpeg[0] == static_cast<std::uint8_t>(i));
            CHECK(ring.findNearestAudio(tai) == std::vector<float>{static_cast<float>(static_cast<std::uint8_t>(i)), 0.5F});
            CHECK(ring.waitFor(tai, std::chrono::milliseconds(0)));
            CHECK(ring.size() == static_cast<std::size_t>(i + 1));
        }
        CHECK(ring.findAtOrBefore(kSecond / 20 * 3 + 1)->jpeg[0] == 2);
        CHECK(ring.findAfter(kSecond / 20 * 3)->jpeg[0] == 3);
        CHECK_FALSE(ring.findAfter(10 * kSecond));
        CHECK(ring.oldestNs() == kSecond / 20);
        CHECK_FALSE(ring.push(frameAt(kSecond, 99))); // older than the newest
        CHECK(ring.queueDropped() == 0);
        CHECK(ring.writeFailures() == 0);
    }
    // The destructor writes what is still queued.
    {
        FrameRing again(dir.string(), 3600 * kSecond, 1, 1u << 20);
        CHECK(again.size() == 200);
        CHECK(again.findNearest(10 * kSecond)->jpeg[0] == static_cast<std::uint8_t>(199));
        CHECK(again.queuedBytes() == 0);
    }
    // A frame larger than the whole queue is dropped and counted; the ring stays usable.
    {
        FrameRing tiny(dir.string(), 3600 * kSecond, 1, 4);
        CHECK_FALSE(tiny.push(frameAt(20 * kSecond, 1)));
        CHECK(tiny.queueDropped() == 1);
        CHECK(tiny.size() == 200);
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("disk ring with stripes rotates its segments over the directories, reopens them all and skips a stripe it cannot write")
{
    auto const a = freshDir("mxl-replay-ring-stripe-a");
    auto const b = freshDir("mxl-replay-ring-stripe-b");
    auto const c = freshDir("mxl-replay-ring-stripe-c");
    auto const segmentsIn = [](std::filesystem::path const& dir) {
        int count = 0;
        std::error_code ec;
        for (auto const& item : std::filesystem::directory_iterator(dir, ec))
        {
            auto const name = item.path().filename().string();
            count += name.rfind("seg-", 0) == 0 && name.size() > 4 && name.substr(name.size() - 4) == ".bin" ? 1 : 0;
        }
        return count;
    };
    {
        FrameRing ring(a.string(), 3600 * kSecond, 1, 1u << 20, {b.string(), c.string(), b.string()});
        // 0.5 s steps, one segment per 1.5 s: 20 frames in 7 segments.
        for (int i = 0; i < 20; ++i)
        {
            CHECK(ring.push(frameAt(static_cast<std::uint64_t>(i + 1) * kSecond / 2, static_cast<std::uint8_t>(i))));
        }
    }
    // a, b, c, a, b, c, a (the repeated b counts once).
    CHECK(segmentsIn(a) == 3);
    CHECK(segmentsIn(b) == 2);
    CHECK(segmentsIn(c) == 2);
    {
        FrameRing again(a.string(), 3600 * kSecond, 1, 0, {b.string(), c.string()});
        CHECK(again.size() == 20);
        CHECK(again.segmentCount() == 7);
        for (int i = 0; i < 20; ++i)
        {
            auto const frame = again.findNearest(static_cast<std::uint64_t>(i + 1) * kSecond / 2);
            REQUIRE(frame);
            CHECK(frame->jpeg[0] == static_cast<std::uint8_t>(i));
        }
    }
    // A stripe that cannot take a segment (here a file where its directory should be) hands it to the next.
    std::filesystem::remove_all(c);
    std::ofstream(c.string()) << "not a directory";
    {
        FrameRing ring(a.string(), 3600 * kSecond, 1, 0, {b.string(), c.string()});
        CHECK(ring.size() == 20 - 6); // c's two segments (3.5-4.5 s, 8-9 s) are gone
        for (int i = 20; i < 40; ++i)
        {
            CHECK(ring.push(frameAt(static_cast<std::uint64_t>(i + 1) * kSecond / 2, static_cast<std::uint8_t>(i))));
        }
        CHECK(ring.writeFailures() == 0);
        CHECK(ring.size() == 14 + 20);
    }
    CHECK(segmentsIn(a) + segmentsIn(b) == 5 + 7);
    std::filesystem::remove(c);
    std::filesystem::remove_all(a);
    std::filesystem::remove_all(b);
}

TEST_CASE("disk ring deletes expired segments unless a clip protects them")
{
    auto const dir = freshDir("mxl-replay-ring-retention");
    {
        FrameRing ring(dir.string(), 3 * kSecond, 1);
        ring.protect(kSecond, kSecond);
        // 0.5 s steps, one segment per 1.5 s: [0.5-1.5] [2-3] [3.5-4.5] [5-6] [6.5-7.5] [8-9] [9.5-10]
        for (int i = 0; i < 20; ++i)
        {
            CHECK(ring.push(frameAt(static_cast<std::uint64_t>(i + 1) * kSecond / 2, static_cast<std::uint8_t>(i))));
        }
        ring.enforceRetention();
        // Newest 10 s, retention 3 s: segments ending before 7 s go, except the protected first one.
        CHECK(ring.segmentCount() == 4);
        CHECK(ring.size() == 11);
        CHECK(ring.protectedCount() == 1);
        CHECK(ring.findNearest(kSecond)->jpeg[0] == 1);
        CHECK(ring.findAtOrBefore(6 * kSecond)->taiNs == 3 * kSecond / 2);
        ring.unprotect(kSecond, kSecond);
        ring.enforceRetention();
        CHECK(ring.segmentCount() == 3);
        CHECK_FALSE(ring.findAtOrBefore(6 * kSecond));
        CHECK(ring.protectedCount() == 0);
    }
    // The files are deleted in the background; the ring's destructor waits for that. Each kept
    // segment has its index file (the open one written by the destructor); the expired ones' are gone.
    std::map<std::string, int> files;
    for (auto const& item : std::filesystem::directory_iterator(dir))
    {
        ++files[item.path().extension().string()];
    }
    CHECK(files == std::map<std::string, int>{{".bin", 3}, {".idx", 3}});
    std::filesystem::remove_all(dir);
}

TEST_CASE("disk ring reopens from its index files and indexes segments without one")
{
    auto const dir = freshDir("mxl-replay-ring-index");
    {
        FrameRing ring(dir.string(), 3600 * kSecond, 1);
        // 0.5 s steps, one segment per 1.5 s: [0.5-1.5] [2-3] [3.5-4.5]
        for (int i = 0; i < 9; ++i)
        {
            CHECK(ring.push(frameAt(static_cast<std::uint64_t>(i + 1) * kSecond / 2, static_cast<std::uint8_t>(i))));
        }
    }
    std::vector<std::filesystem::path> segments;
    for (auto const& item : std::filesystem::directory_iterator(dir))
    {
        if (item.path().extension() == ".bin")
        {
            segments.push_back(item.path());
            auto index = item.path();
            CHECK(std::filesystem::exists(index.replace_extension(".idx")));
        }
    }
    std::sort(segments.begin(), segments.end());
    REQUIRE(segments.size() == 3);
    // Spoil the middle record's header of the first segment (8-byte file header, then records of
    // 16 + 2 + 8 bytes): a header scan would end the segment there, the index does not read it.
    {
        std::fstream file(segments.front(), std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(8 + 26);
        file.write("\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff", 16);
    }
    {
        FrameRing again(dir.string(), 3600 * kSecond, 1);
        CHECK(again.size() == 9);
        CHECK(again.findNearest(kSecond)->jpeg[0] == 1);
        CHECK(again.findNearest(kSecond)->audio == std::vector<float>{1.0F, 0.5F});
    }
    // Without its index file the segment is read record by record (up to the spoilt header) and indexed again.
    std::filesystem::remove(std::filesystem::path(segments.front()).replace_extension(".idx"));
    {
        FrameRing again(dir.string(), 3600 * kSecond, 1);
        CHECK(again.size() == 7);
        CHECK(again.findNearest(kSecond / 2)->jpeg[0] == 0);
    }
    CHECK(std::filesystem::exists(std::filesystem::path(segments.front()).replace_extension(".idx")) == false);
    // An index that no longer matches its segment (a record appended) is ignored.
    {
        std::ofstream tail(segments.back(), std::ios::binary | std::ios::app);
        tail << std::string(26, '\0');
    }
    {
        FrameRing again(dir.string(), 3600 * kSecond, 1);
        CHECK(again.size() == 7);
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("disk ring counts the segments a clip keeps and reads audio alone")
{
    auto const dir = freshDir("mxl-replay-ring-protected");
    FrameRing ring(dir.string(), 3600 * kSecond, 1);
    // 0.5 s steps, one segment per 1.5 s: [0.5-1.5] [2-3] [3.5-4.5]
    for (int i = 0; i < 9; ++i)
    {
        CHECK(ring.push(frameAt(static_cast<std::uint64_t>(i + 1) * kSecond / 2, static_cast<std::uint8_t>(i))));
    }
    CHECK(ring.protectedBytes() == 0);
    ring.protect(2 * kSecond, 2 * kSecond);
    // One protected frame keeps its whole segment: the file header and three records of
    // 16 + 2 (JPEG) + 8 (audio) bytes.
    CHECK(ring.protectedBytes() == 8 + 3 * (16 + 2 + 8));
    CHECK(ring.findNearestAudio(2 * kSecond) == std::vector<float>{3.0F, 0.5F});
    CHECK(ring.newestNs() == 9 * kSecond / 2);
    CHECK(ring.writeFailures() == 0);
    CHECK(ring.waitFor(4 * kSecond, std::chrono::milliseconds(0)));
    std::thread later([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        ring.push(frameAt(5 * kSecond, 9));
    });
    CHECK(ring.waitFor(5 * kSecond, std::chrono::seconds(5)));
    later.join();
    CHECK_FALSE(ring.waitFor(6 * kSecond, std::chrono::milliseconds(10)));
    std::filesystem::remove_all(dir);
}

TEST_CASE("disk ring counts the frames it cannot write")
{
    auto const dir = freshDir("mxl-replay-ring-failures");
    FrameRing ring(dir.string(), 3600 * kSecond, 1);
    std::filesystem::remove_all(dir);
    CHECK_FALSE(ring.push(frameAt(kSecond, 1)));
    CHECK_FALSE(ring.push(frameAt(2 * kSecond, 2)));
    CHECK(ring.writeFailures() == 2);
    std::filesystem::create_directories(dir);
    CHECK(ring.push(frameAt(3 * kSecond, 3)));
    CHECK(ring.writeFailures() == 2);
    CHECK(ring.size() == 1);
    std::filesystem::remove_all(dir);
}

TEST_CASE("disk ring reads while it writes and deletes segments")
{
    auto const dir = freshDir("mxl-replay-ring-threads");
    {
        FrameRing ring(dir.string(), 2 * kSecond, 1);
        std::atomic<bool> done{false};
        std::atomic<int> reads{0};
        std::thread reader([&] {
            while (!done)
            {
                auto const newest = ring.newestNs();
                if (auto const frame = ring.findNearest(newest > kSecond ? newest - kSecond : newest); frame && frame->jpeg.size() == 2)
                {
                    ++reads;
                }
                (void)ring.findNearestAudio(newest);
                (void)ring.protectedBytes();
            }
        });
        bool pushed = true;
        // At least 400 frames, and on until the reader has read one (a fast disk can finish the
        // 400 before the reader thread runs at all); at most 5 s.
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (int i = 0; i < 400 || (reads.load() == 0 && std::chrono::steady_clock::now() < deadline); ++i)
        {
            pushed = ring.push(frameAt(static_cast<std::uint64_t>(i + 1) * kSecond / 20, static_cast<std::uint8_t>(i))) && pushed;
        }
        done = true;
        reader.join();
        CHECK(pushed);
        CHECK(reads.load() > 0);
        // 20 s recorded, 2 s kept: the old segments are gone.
        CHECK(ring.segmentCount() <= 4);
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("shotbox ends on its end action and a playlist advances")
{
    Shotbox box;
    box.end = EndAction::Loop;
    CHECK(box.finished() == ShotState::Playing);
    box.end = EndAction::Freeze;
    CHECK(box.finished() == ShotState::Ended);
    std::vector<PlaylistEntry> entries(2);
    CHECK(playlistNext(entries, 0) == 1);
    CHECK(playlistNext(entries, 1) == -1);
}

TEST_CASE("shotbox countdowns run to OUT and to the playlist's end; an idle playlist wraps")
{
    CHECK(remainingNs(0, 2000, 1.0) == 2000);
    CHECK(remainingNs(1000, 2000, 0.5) == 2000);
    CHECK(remainingNs(2000, 2000, 1.0) == 0);
    CHECK(remainingNs(2500, 2000, 1.0) == 0);
    CHECK(remainingNs(0, 2000, 0.0) == -1);
    CHECK(remainingNs(0, 2000, -0.5) == -1);
    std::vector<PlaylistEntry> entries{{"a", 1, EndAction::Next, true}, {"b", 1, EndAction::Next, false}, {"gone", 1, EndAction::Next, true},
        {"c", 1, EndAction::Freeze, true}, {"d", 1, EndAction::Next, true}};
    std::vector<std::int64_t> const lengths{100, 200, -1, 400, 800};
    // From entry 0 with 50 left: b and c (the deleted entry is skipped), and c's freeze ends the playlist.
    CHECK(playlistRemainingNs(entries, lengths, 0, 50) == 650);
    CHECK(playlistRemainingNs(entries, lengths, 3, 10) == 10);
    CHECK(playlistRemainingNs(entries, lengths, 4, 10) == 10);
    CHECK(playlistRemainingNs(entries, lengths, 0, -1) == -1);
    entries[1].end = EndAction::Loop;
    CHECK(playlistRemainingNs(entries, lengths, 0, 50) == -1);
    CHECK(idleNext({true, false, true}, 0) == 2);
    CHECK(idleNext({true, false, true}, 2) == 0);
    CHECK(idleNext({false, true}, -1) == 1);
    CHECK(idleNext({false, false}, 0) == -1);
    CHECK(idleNext({}, -1) == -1);
}

TEST_CASE("time stretch length and mute fade")
{
    std::vector<float> input(2000, 0.25f);
    auto const stretched = timeStretch(input, 1, 0.5);
    CHECK(stretched.samples.size() == 4000);
    auto const followed = resampleLinear(input, 1, 2.0);
    CHECK(followed.size() == 1000);
    std::vector<float> fade(4, 1.f);
    applyMuteFade(fade, 0, 2);
    CHECK(fade.front() == doctest::Approx(1.0));
    CHECK(fade.back() == doctest::Approx(0.5));
    applyMuteFade(fade, 1, 2);
    CHECK(fade.back() < 0.01f);
}

TEST_CASE("v210 line to 8-bit planes: SSSE3 gives the scalar bytes at every width")
{
    for (int width : {2, 6, 8, 12, 14, 48, 50, 1280, 1918, 1920, 3840})
    {
        auto const rowBytes = v210RowBytes(width);
        std::vector<std::uint8_t> line(rowBytes);
        for (std::size_t i = 0; i < line.size(); ++i)
        {
            line[i] = static_cast<std::uint8_t>((i * 131u + (i >> 5) * 7u + static_cast<unsigned>(width)) & 0xffu);
        }
        auto const cw = static_cast<std::size_t>(width / 2);
        std::vector<std::uint8_t> y1(static_cast<std::size_t>(width)), cb1(cw), cr1(cw);
        std::vector<std::uint8_t> y2(static_cast<std::size_t>(width), 0xaa), cb2(cw, 0xaa), cr2(cw, 0xaa);
        v210LineTo8(line.data(), width, y1.data(), cb1.data(), cr1.data(), false);
        v210LineTo8(line.data(), width, y2.data(), cb2.data(), cr2.data(), true);
        CAPTURE(width);
        CHECK(y1 == y2);
        CHECK(cb1 == cb2);
        CHECK(cr1 == cr2);
    }
}

TEST_CASE("jpeg straight from and to v210 gives the bytes of the 16-bit path")
{
    for (int const width : {64, 1920})
    {
        CAPTURE(width);
        int const height = width == 64 ? 20 : 1080;
        Frame10 frame;
        frame.allocate(width, height);
        std::uint32_t seed = 12345;
        auto next = [&] { return seed = seed * 1103515245u + 12345u; };
        for (auto& v : frame.y)
        {
            v = static_cast<std::uint16_t>(64 + (next() >> 8) % 877);
        }
        for (std::size_t i = 0; i < frame.cb.size(); ++i)
        {
            frame.cb[i] = static_cast<std::uint16_t>(64 + (next() >> 8) % 897);
            frame.cr[i] = static_cast<std::uint16_t>(64 + (next() >> 8) % 897);
        }
        std::vector<std::uint8_t> packed(v210Size(width, height));
        packV210(frame, packed.data(), 0);
        Frame10 unpacked;
        unpacked.allocate(width, height);
        unpackV210(packed.data(), 0, unpacked);
        auto const reference = encodeJpeg422(unpacked, 92);
        auto const direct = encodeJpegV210(packed.data(), width, height, 0, 92);
        CHECK(direct == reference);
        // Twice on the same thread: the kept codec gives the same bytes again.
        CHECK(encodeJpegV210(packed.data(), width, height, 0, 92) == reference);

        Frame10 decoded;
        REQUIRE(decodeJpeg422(reference.data(), reference.size(), decoded));
        std::vector<std::uint8_t> viaFrame(v210Size(width, height));
        packV210(decoded, viaFrame.data(), 0);
        std::vector<std::uint8_t> straight(v210Size(width, height), 0xAA);
        CHECK(decodeJpegToV210(reference.data(), reference.size(), width, height, 0, straight.data()));
        CHECK(straight == viaFrame);
        CHECK_FALSE(decodeJpegToV210(reference.data(), reference.size(), width + 6, height, 0, straight.data()));
    }
}

TEST_CASE("jpeg 4:2:2 round trip and v210 pack")
{
    CHECK(jpegStorageBitDepth() == 8);
    CHECK_FALSE(jpegSupports10Bit());
    CHECK_FALSE(jpegSupports12Bit());
    if (!cudaFlowAvailable())
    {
        CHECK(std::string(jpegRuntimeBackend()) == "libjpeg-turbo");
    }
    Frame10 frame;
    frame.allocate(32, 16);
    for (int y = 0; y < 16; ++y)
    {
        for (int x = 0; x < 32; ++x)
        {
            frame.y[static_cast<std::size_t>(y * 32 + x)] = static_cast<std::uint16_t>((x * 20) & 1023);
        }
    }
    auto const encoded = encodeJpeg422(frame, 95);
    Frame10 decoded;
    CHECK(decodeJpeg422(encoded.data(), encoded.size(), decoded));
    CHECK(decoded.width == 32);
    CHECK(decoded.y[0] / 4 == frame.y[0] / 4);
    std::vector<std::uint8_t> packed(v210Size(32, 16));
    packV210(frame, packed.data(), 0);
    Frame10 unpacked;
    unpacked.allocate(32, 16);
    unpackV210(packed.data(), 0, unpacked);
    CHECK(unpacked.y[5] == frame.y[5]);
    CHECK(unpacked.cb[3] == frame.cb[3]);
}

TEST_CASE("anc timecode round trip matches the source time")
{
    auto const tc = timecodeFromTai(3'661'000'000'000ull, 50, 1, false);
    AncPacket packet;
    packet.tc = tc;
    packet.kind = AtcKind::Vitc1;
    auto const grain = encodeAncGrain(packet);
    Timecode decoded;
    AtcKind kind = AtcKind::Ltc;
    CHECK(decodeAncTimecode(grain.data(), grain.size(), decoded, kind));
    CHECK(decoded == tc);
    CHECK(kind == AtcKind::Vitc1);
    CHECK(decoded.format() == formatTimecode(3'661'000'000'000ull, 50, 1, false));
}

TEST_CASE("anc grain bytes are the RFC 8331 payload from the Length field on, as MXL stores it")
{
    // Reference vectors: mxl-st2110-gateway codec::serialiseGrain (the gateway's ANC ingest and
    // egress codec, which follows MXL docs/Architecture.md and mxl-data-probe) for the same packet.
    // Length(16) ANC_Count(8) F(2) reserved(22), then the packet at byte 6.
    std::vector<std::uint8_t> const progressive = {0x00, 0x20, 0x01, 0x00, 0x00, 0x00, 0x00, 0xAF, 0xFE, 0x00, 0x98, 0x26, 0x04,
        0x41, 0x20, 0x80, 0x11, 0x08, 0x02, 0x00, 0x80, 0x23, 0x08, 0x02, 0x00, 0x80, 0x12, 0x08, 0x02, 0x00, 0x80, 0x11, 0x08, 0x02,
        0x60, 0x00, 0x00, 0x00};
    std::vector<std::uint8_t> const field2 = {0x00, 0x20, 0x01, 0xC0, 0x00, 0x00, 0x23, 0xCF, 0xFE, 0x00, 0x98, 0x26, 0x04, 0x42,
        0x28, 0x80, 0x11, 0x08, 0x02, 0x00, 0x80, 0x23, 0x08, 0x02, 0x00, 0x80, 0x12, 0x08, 0x02, 0x00, 0x80, 0x29, 0x08, 0x02, 0xE8,
        0x00, 0x00, 0x00};
    auto matches = [](std::vector<std::uint8_t> const& grain, std::vector<std::uint8_t> const& ref) {
        REQUIRE(grain.size() == kAncGrainSize);
        CHECK(std::vector<std::uint8_t>(grain.begin(), grain.begin() + static_cast<std::ptrdiff_t>(ref.size())) == ref);
        CHECK(std::all_of(grain.begin() + static_cast<std::ptrdiff_t>(ref.size()), grain.end(), [](std::uint8_t b) { return b == 0; }));
    };

    AncPacket a;
    a.tc.hh = 10;
    a.tc.mm = 20;
    a.tc.ss = 30;
    a.tc.ff = 12;
    a.line = 10;
    matches(encodeAncGrain(a), progressive); // LTC, F = 0b00

    AncPacket b = a;
    b.interlaced = true;
    b.tc.field = 1;
    b.line = 572;
    b.kind = AtcKind::Vitc1;
    matches(encodeAncGrain(b), field2); // VITC1, F = 0b11, line 572

    Timecode tc;
    AtcKind kind = AtcKind::Ltc;
    REQUIRE(decodeAncTimecode(field2.data(), field2.size(), tc, kind));
    CHECK(tc.format() == "10:20:30:12");
    CHECK(tc.field == 1);
    CHECK(kind == AtcKind::Vitc1);
}

TEST_CASE("config env overrides the file and unknown env keys are ignored")
{
    std::map<std::string, std::string> file{{"REPLAY_INPUTS", "2"}, {"WEB_PORT", "9000"}};
    std::map<std::string, std::string> env{{"REPLAY_INPUTS", "3"}, {"NMOS_CPP_REF", "abc"}, {"REPLAY_FORMAT", "720p25"}};
    auto const loaded = loadConfig(env, file);
    CHECK(loaded.config.inputs == 3);
    CHECK(loaded.config.webPort == 9000);
    CHECK(loaded.config.format.height == 720);
    CHECK(loaded.config.format.rateNum == 25);
    CHECK(loaded.config.nmosSeed.find("-replay") != std::string::npos);
    file["NOT_A_KEY"] = "1";
    CHECK_THROWS_AS(loadConfig({}, file), ConfigError);
}

TEST_CASE("default channel labels are LSM A, LSM B, LSM C …")
{
    auto const config = loadConfig({{"REPLAY_CHANNELS", "8"}, {"CH4_LABEL", "EVS"}, {"NMOS_HOST_ADDRESS", "10.1.2.3"}}, {}).config;
    std::vector<std::string> labels;
    for (auto const& channel : config.channelList)
    {
        labels.push_back(channel.label);
    }
    CHECK(labels == std::vector<std::string>{"LSM A", "LSM B", "LSM C", "EVS", "LSM E", "LSM F", "LSM G", "LSM H"});
}

TEST_CASE("nmos ids are deterministic uuid v5 and flows follow the format")
{
    auto const a = makeNmosIds("host-replay");
    auto const b = makeNmosIds("host-replay");
    CHECK(a.node == b.node);
    CHECK(isUuid(a.node));
    CHECK(a.videoFlow(1, "1080p50") != a.videoFlow(1, "1080p25"));
    CHECK(a.videoReceiver(1, 1) != a.videoReceiver(1, 2));
    CHECK(a.device != a.node);
}

TEST_CASE("catalog stores a clip and a playlist")
{
    auto const path = std::filesystem::temp_directory_path() / "mxl-replay-catalog.sqlite";
    std::filesystem::remove(path);
    Catalog catalog;
    catalog.open(path.string());
    ClipRef clip;
    clip.id = "c1";
    clip.name = "goal";
    clip.camera = 2;
    clip.inNs = 10;
    clip.outNs = 20;
    clip.speed = 0.5;
    clip.motion = "blend";
    clip.audio = "mute";
    clip.end = EndAction::Loop;
    catalog.upsertClip(clip);
    auto const stored = catalog.clip("c1");
    CHECK(stored.name == "goal");
    CHECK(stored.end == EndAction::Loop);
    Catalog::Playlist playlist;
    playlist.id = "p1";
    playlist.name = "highlights";
    playlist.entries.push_back(PlaylistEntry{"c1", 0.5, EndAction::Next, true});
    catalog.upsertPlaylist(playlist);
    CHECK(catalog.playlists().size() == 1);
    CHECK(catalog.playlists()[0].entries[0].autoAdvance);
    CHECK_FALSE(catalog.playlists()[0].loop);
    playlist.loop = true;
    catalog.upsertPlaylist(playlist);
    CHECK(catalog.playlists()[0].loop);
    std::filesystem::remove(path);
}

TEST_CASE("a catalog from before playlist loops gets the column")
{
    auto const path = std::filesystem::temp_directory_path() / "mxl-replay-catalog-old.sqlite";
    std::filesystem::remove(path);
    {
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open(path.string().c_str(), &db) == SQLITE_OK);
        CHECK(sqlite3_exec(db, "CREATE TABLE playlists (id TEXT PRIMARY KEY, name TEXT); INSERT INTO playlists VALUES ('p1','old');", nullptr, nullptr,
                  nullptr) == SQLITE_OK);
        sqlite3_close(db);
    }
    Catalog catalog;
    catalog.open(path.string());
    REQUIRE(catalog.playlists().size() == 1);
    CHECK(catalog.playlists()[0].name == "old");
    CHECK_FALSE(catalog.playlists()[0].loop);
    catalog.close();
    catalog.open(path.string());
    CHECK(catalog.playlists().size() == 1);
    std::filesystem::remove(path);
}

TEST_CASE("storage estimate covers detailed pictures: about 101 GB per hour at 1080p50 q92")
{
    // The busiest excerpt of a real 1080p50 programme took 544 KB a frame at q92 with the replay's
    // encoder; Infomaniak's Xiph clips over H.264 wrote 514 KB (docs/benchmarks, 2026-12-12).
    CHECK(bytesPerFrameEstimate(1920, 1080, 92) == doctest::Approx(1920.0 * 1080.0 * 0.27));
    CHECK(bytesPerFrameEstimate(1920, 1080, 92) > 544e3);
    CHECK(bytesPerHourEstimate(1920, 1080, 50, 1, 92) == doctest::Approx(100.8e9).epsilon(0.01));
    CHECK(bytesPerFrameEstimate(1920, 1080, 0) == bytesPerFrameEstimate(1920, 1080, 92));
    CHECK(bytesPerHourEstimate(3840, 2160, 50, 1, 92) == doctest::Approx(4 * bytesPerHourEstimate(1920, 1080, 50, 1, 92)));
    // The floor is the estimate before lm.36: 70 GB/h, linear in the quality.
    CHECK(bytesPerFrameFloor(1920, 1080, 92) * 50 * 3600 == doctest::Approx(70e9).epsilon(0.01));
    CHECK(bytesPerFrameFloor(1920, 1080, 46) == doctest::Approx(bytesPerFrameFloor(1920, 1080, 92) / 2));
    for (int q = 1; q <= 100; ++q)
    {
        CHECK(bytesPerFrameFloor(1920, 1080, q) < bytesPerFrameEstimate(1920, 1080, q) * 1.6);
    }
}

TEST_CASE("JPEG size against quality is the measured curve, not linear")
{
    CHECK(jpegQualityFactor(92) == 1.0);
    CHECK(jpegQualityFactor(0) == 1.0);
    CHECK(jpegQualityFactor(95) == doctest::Approx(1.34));
    CHECK(jpegQualityFactor(98) == doctest::Approx(1.92));
    CHECK(jpegQualityFactor(100) == doctest::Approx(2.84));
    CHECK(jpegQualityFactor(150) == doctest::Approx(2.84));
    CHECK(jpegQualityFactor(1) == doctest::Approx(0.16));
    CHECK(jpegQualityFactor(91) == doctest::Approx(0.96));
    for (int q = 2; q <= 100; ++q)
    {
        CHECK(jpegQualityFactor(q) > jpegQualityFactor(q - 1));
    }
}

TEST_CASE("the start's floor is the old JPEG estimate, VMX's estimate for VMX")
{
    PictureSettings jpeg;
    jpeg.codec = PictureCodec::Jpeg;
    jpeg.jpegQuality = 92;
    CHECK(pictureBytesPerHourFloor(1920, 1080, 50, 1, jpeg) == doctest::Approx(bytesPerFrameFloor(1920, 1080, 92) * 50 * 3600));
    CHECK(pictureBytesPerHourEstimate(1920, 1080, 50, 1, jpeg) == doctest::Approx(bytesPerHourEstimate(1920, 1080, 50, 1, 92)));
    CHECK(pictureBytesPerHourFloor(1920, 1080, 50, 0, jpeg) == 0);
    PictureSettings vmx;
    vmx.codec = PictureCodec::Vmx;
    CHECK(pictureBytesPerHourFloor(1920, 1080, 50, 1, vmx) == doctest::Approx(pictureBytesPerHourEstimate(1920, 1080, 50, 1, vmx)));
}

TEST_CASE("optical flow recovers a translation and the midpoint matches")
{
    constexpr int W = 64;
    constexpr int H = 32;
    auto make = [](float cx) {
        Yuv422 frame;
        frame.width = W;
        frame.height = H;
        frame.y.assign(W * H, 0.1f);
        frame.cb.assign((W / 2) * H, 0.5f);
        frame.cr.assign((W / 2) * H, 0.5f);
        for (int y = 0; y < H; ++y)
        {
            for (int x = 0; x < W; ++x)
            {
                float const dx = static_cast<float>(x) - cx;
                float const dy = static_cast<float>(y) - 16.f;
                frame.y[static_cast<std::size_t>(y * W + x)] = 0.1f + 0.8f * std::exp(-(dx * dx + dy * dy) / (2.f * 6.f * 6.f));
            }
        }
        return frame;
    };
    auto const a = make(20.f);
    auto const mid = make(24.f);
    auto const b = make(28.f);
    OperatingPoint op = operatingPoint(InterpPreset::Fast);
    op.finestLevel = 0;
    op.coarsestLevel = 3;
    op.searchIterations = 12;
    auto const pair = computeFlowPair(grayFromLuma(a), grayFromLuma(b), op);
    double su = 0;
    int n = 0;
    for (int y = 10; y < 22; ++y)
    {
        for (int x = 16; x < 32; ++x)
        {
            su += pair.forward.u[static_cast<std::size_t>(y * W + x)];
            ++n;
        }
    }
    CHECK(su / n == doctest::Approx(8.0).epsilon(0.25));
    auto const got = interpolateFrames(a, b, pair.forward, pair.backward, 0.5f, op);
    CHECK(psnrLuma(got, mid) > 40.0);
    CHECK(ssimLuma(got, mid) > 0.95);
    CHECK(psnrLuma(interpolateFrames(a, b, pair.forward, pair.backward, 0.f, op), a) > 40.0);
}

TEST_CASE("engine: a scrub, a seek or a fast play stops at live, never ahead of it")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-live-edge";
    std::filesystem::remove_all(dir);
    std::map<std::string, std::string> env{
        {"REPLAY_FORMAT", "64x32p50"},
        {"REPLAY_INPUTS", "1"},
        {"REPLAY_CHANNELS", "1"},
        {"REPLAY_BUFFER_HOURS", "0.01"},
        {"REPLAY_STORAGE_DIR", dir.string()},
        {"REPLAY_STATE_DIR", (dir / "state").string()},
        {"NMOS_HOST_ADDRESS", "10.1.2.3"},
        {"REPLAY_STORAGE_MIN_MBPS", "0"},
        {"HOST_ID", "test-host"},
    };
    Engine engine(loadConfig(env, {}).config);
    engine.openBuffer();
    constexpr std::uint64_t kPeriod = 20000000ull;
    // Recorded up to frame 100; the output's grain is frame 102 (live shows 100 with REPLAY_LIVE_DELAY_FRAMES 2).
    for (std::uint64_t i = 90; i <= 100; ++i)
    {
        Frame10 frame;
        frame.allocate(64, 32);
        frame.fill(static_cast<std::uint16_t>(100 + i), 400, 600);
        engine.ingestVideo(1, 1, i * kPeriod, std::move(frame));
    }
    std::uint64_t grain = 101 * kPeriod;
    CHECK(engine.render(1, grain).positionNs == 99 * kPeriod);
    grain += kPeriod;
    engine.scrubFrames(1, 50);
    CHECK(engine.render(1, grain).positionNs == 100 * kPeriod);
    engine.scrubFrames(1, -5);
    CHECK(engine.render(1, grain).positionNs == 95 * kPeriod);
    engine.scrubSeconds(1, 10);
    CHECK(engine.render(1, grain).positionNs == 100 * kPeriod);
    engine.setPosition(1, 500 * kPeriod);
    CHECK(engine.render(1, grain).positionNs == 100 * kPeriod);
    // At 200 % from 4 frames behind: catches up, then follows live at 100 %.
    engine.setPosition(1, 98 * kPeriod);
    engine.setSpeed(1, 2.0);
    engine.play(1);
    for (int i = 0; i < 6; ++i)
    {
        grain += kPeriod;
        auto const rendered = engine.render(1, grain);
        CHECK(rendered.positionNs <= grain - 2 * kPeriod);
    }
    grain += kPeriod;
    auto const following = engine.render(1, grain);
    CHECK(following.positionNs == grain - 2 * kPeriod);
    CHECK(following.speed == doctest::Approx(1.0));
}

TEST_CASE("engine records two angles, plays at half speed and creates a clip")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-engine";
    std::filesystem::remove_all(dir);
    std::map<std::string, std::string> env{
        {"REPLAY_FORMAT", "64x32p50"},
        {"REPLAY_INPUTS", "2"},
        {"REPLAY_CHANNELS", "2"},
        {"REPLAY_BUFFER_HOURS", "0.01"},
        {"REPLAY_STORAGE_DIR", dir.string()},
        {"REPLAY_STATE_DIR", (dir / "state").string()},
        {"NMOS_HOST_ADDRESS", "10.1.2.3"},
        {"REPLAY_ALLOW_CPU_INTERP", "true"},
        {"REPLAY_STORAGE_MIN_MBPS", "0"},
        {"REPLAY_PROTECT_MAX_PCT", "90"},
        {"HOST_ID", "test-host"},
    };
    Engine engine(loadConfig(env, {}).config);
    engine.openBuffer();
    for (int i = 0; i < 8; ++i)
    {
        for (int camera = 1; camera <= 2; ++camera)
        {
            Frame10 frame;
            frame.allocate(64, 32);
            frame.fill(static_cast<std::uint16_t>(100 + i * 40 + camera), 400, 600);
            engine.ingestVideo(camera, 1, static_cast<std::uint64_t>(i) * 20000000ull, std::move(frame));
        }
    }
    engine.pause(1);
    engine.setPosition(1, 0);
    engine.setAngle(1, 1);
    auto const before = engine.render(1, 0).positionNs;
    engine.setAngle(1, 2);
    CHECK(engine.render(1, 20000000).positionNs == before);
    engine.setSpeed(1, 0.5);
    engine.setMotion(1, MotionMode::Repeat);
    engine.play(1);
    auto const first = engine.render(1, 0);
    auto const second = engine.render(1, 20000000);
    CHECK(first.v210.size() == v210Size(64, 32));
    CHECK(second.speed < 1.0);
    CHECK(second.speed > 0.5);
    CHECK(second.positionNs > first.positionNs);
    CHECK(first.anc.size() == kAncGrainSize);
    Timecode tc;
    AtcKind kind = AtcKind::Ltc;
    CHECK(decodeAncTimecode(first.anc.data(), first.anc.size(), tc, kind));
    engine.setPosition(1, 0);
    engine.markIn(1);
    engine.setPosition(1, 4 * 20000000ull);
    engine.markOut(1);
    std::string error;
    auto const id = engine.createClip(1, "goal", true, false, error);
    CHECK(error.empty());
    CHECK_FALSE(id.empty());
    CHECK(engine.clips().size() == 2);
    click(engine, 1, id);
    CHECK(click(engine, 1, id) == ShotState::Playing);
    auto const played = engine.render(1, 0);
    CHECK(played.camera == 1);
    Frame10 still;
    still.allocate(64, 32);
    still.fill(700, 512, 512);
    auto const jpeg = encodeJpeg422(still, 90);
    auto const upload = engine.upload(jpeg.data(), jpeg.size(), "still", error);
    CHECK(error.empty());
    CHECK_FALSE(upload.empty());
    auto const exported = engine.exportClip(id, error);
    CHECK(std::filesystem::exists(exported + "/audio.wav"));
    HttpServer server;
    server.start(0, [&](HttpRequest const& request) { return handleApi(engine, request); });
    CHECK(server.port() > 0);
    server.stop();
    std::filesystem::remove_all(dir);
}

TEST_CASE("engine answers livez while the buffer is indexed and removes unused camera buffers")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-ready";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir / "media" / "cam7");
    std::ofstream(dir / "media" / "cam7" / "seg-00000000000000000001.bin") << "MXLR";
    auto const loaded = loadConfig(
        {{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
            {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"},
            {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}},
        {});
    Engine engine(loaded.config, loaded.flat);
    // Camera 7 is not configured and no clip uses it.
    CHECK_FALSE(std::filesystem::exists(dir / "media" / "cam7"));
    HttpRequest request;
    request.method = "GET";
    request.path = "/livez";
    CHECK(handleApi(engine, request).status == 200);
    request.path = "/readyz";
    CHECK(handleApi(engine, request).status == 503);
    request.path = "/api/v2/state";
    CHECK(handleApi(engine, request).status == 503);
    engine.openBuffer();
    CHECK(engine.bufferReady());
    request.path = "/readyz";
    CHECK(handleApi(engine, request).status == 200);
    request.path = "/metrics";
    CHECK(handleApi(engine, request).body.find("mxl_replay_storage_write_failed_total{camera=\"1\"} 0") != std::string::npos);
    std::filesystem::remove_all(dir);
}

TEST_CASE("engine plays camera audio and an upload made after recording")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-audio";
    std::filesystem::remove_all(dir);
    auto const loaded = loadConfig(
        {{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
            {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"},
            {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}},
        {});
    Engine engine(loaded.config, loaded.flat);
    engine.openBuffer();
    std::uint64_t const period = 20000000ull;
    std::uint64_t const base = 1000 * period;
    for (int i = 0; i < 6; ++i)
    {
        auto const tai = base + static_cast<std::uint64_t>(i) * period;
        engine.ingestAudio(1, tai, std::vector<float>(960 * 2, 0.25F + 0.01F * static_cast<float>(i)), 2);
        Frame10 frame;
        frame.allocate(64, 32);
        frame.fill(300, 512, 512);
        engine.ingestVideo(1, 1, tai, std::move(frame));
    }
    // Live, two frames behind: the output carries frame 2's audio.
    auto const live = engine.render(1, base + 4 * period);
    REQUIRE(live.audio.size() == 960 * 2);
    CHECK(live.audio.front() == doctest::Approx(0.27F));
    CHECK(live.audio.back() == doctest::Approx(0.27F));
    // The audio also goes to the callback, once per grain, before render returns the picture (1.8.7).
    std::vector<std::vector<float>> early;
    auto const next = engine.render(1, base + 5 * period, [&early](std::vector<float> const& audio) { early.push_back(audio); });
    REQUIRE(early.size() == 1);
    CHECK(early.front() == next.audio);
    CHECK(early.front().front() == doctest::Approx(0.28F));
    CHECK(next.v210.size() == v210Size(64, 32));

    // Camera 1 has recorded, so its ring only takes newer frames: the upload must go elsewhere.
    Frame10 still;
    still.allocate(64, 32);
    still.fill(700, 512, 512);
    auto const jpeg = encodeJpeg422(still, 90);
    std::string error;
    auto const id = engine.upload(jpeg.data(), jpeg.size(), "still", error);
    REQUIRE(error.empty());
    ClipRef clip;
    for (auto const& item : engine.clips())
    {
        if (item.id == id)
        {
            clip = item;
        }
    }
    CHECK(clip.camera == kLibraryCamera);
    playClip(engine, 1, id);
    engine.pause(1);
    engine.setPosition(1, clip.inNs);
    auto const played = engine.render(1, base + 10 * period);
    CHECK(played.camera == kLibraryCamera);
    REQUIRE(played.v210.size() == v210Size(64, 32));
    Frame10 picture;
    picture.allocate(64, 32);
    unpackV210(played.v210.data(), static_cast<int>(v210RowBytes(64)), picture);
    CHECK(std::abs(static_cast<int>(picture.y[0]) - 700) < 16);
    std::filesystem::remove_all(dir);
}

TEST_CASE("pause, a clip's end and black fade the audio out to silence, play and live fade it in")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-silence";
    std::filesystem::remove_all(dir);
    auto const loaded = loadConfig(
        {{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
            {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"},
            {"REPLAY_PROTECT_MAX_PCT", "90"}, {"CH1_MOTION", "repeat"}, {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}},
        {});
    Engine engine(loaded.config, loaded.flat);
    engine.openBuffer();
    std::uint64_t const period = 20000000ull;
    std::uint64_t const base = 1000 * period;
    for (int i = 0; i < 60; ++i)
    {
        auto const tai = base + static_cast<std::uint64_t>(i) * period;
        engine.ingestAudio(1, tai, std::vector<float>(960 * 2, 0.5F), 2);
        Frame10 frame;
        frame.allocate(64, 32);
        frame.fill(300, 512, 512);
        engine.ingestVideo(1, 1, tai, std::move(frame));
    }
    // A clip of frames 20–30 (Freeze at its end, the default).
    engine.setPosition(1, base + 20 * period);
    engine.markIn(1);
    engine.setPosition(1, base + 30 * period);
    engine.markOut(1);
    std::string error;
    // Without post-roll: the clip freezes at OUT.
    auto const id = engine.createClip(1, "goal", false, false, error, {}, {}, {}, false);
    REQUIRE(error.empty());
    engine.live(1);

    std::uint64_t at = base + 10 * period;
    auto next = [&] {
        auto const out = engine.render(1, at);
        at += period;
        REQUIRE(out.audio.size() == 960 * 2);
        return out.audio;
    };
    auto const steady = [](std::vector<float> const& pcm, float level) {
        return std::all_of(pcm.begin(), pcm.end(), [level](float s) { return s == doctest::Approx(level); });
    };
    // The first grain of a fade out runs 1 → 0.5, the next 0.5 → 0, then silence.
    auto fadesOut = [&](std::vector<float> const& first) {
        CHECK(first.front() == doctest::Approx(0.5F));
        CHECK(first.back() == doctest::Approx(0.25F));
        auto const second = next();
        CHECK(second.front() == doctest::Approx(0.25F));
        CHECK(second.back() == doctest::Approx(0.F));
        CHECK(steady(next(), 0.F));
        CHECK(steady(next(), 0.F));
    };
    auto fadesIn = [&] {
        auto const first = next();
        CHECK(first.front() == doctest::Approx(0.F));
        CHECK(first.back() == doctest::Approx(0.25F));
        auto const second = next();
        CHECK(second.front() == doctest::Approx(0.25F));
        CHECK(second.back() == doctest::Approx(0.5F));
    };
    // Renders until a fade out starts (the clip reached OUT).
    auto untilFadeOut = [&] {
        for (int i = 0; i < 20; ++i)
        {
            auto pcm = next();
            if (pcm.back() < 0.4F)
            {
                return pcm;
            }
            CHECK(steady(pcm, 0.5F));
        }
        FAIL("the clip did not end");
        return std::vector<float>{};
    };

    // Live is unchanged.
    CHECK(steady(next(), 0.5F));
    CHECK(steady(next(), 0.5F));
    // Pause: the frozen frame's samples would repeat; silence after the fade, play fades in.
    engine.pause(1);
    fadesOut(next());
    engine.play(1);
    fadesIn();
    CHECK(steady(next(), 0.5F));
    // A clip that ends on Freeze.
    playClip(engine, 1, id);
    fadesOut(untilFadeOut());
    // A clip that ends on Black.
    auto clip = engine.clip(id);
    clip.end = EndAction::Black;
    REQUIRE(engine.updateClip(clip) == ClipEdit::Ok);
    playClip(engine, 1, id);
    fadesIn();
    fadesOut(untilFadeOut());
    // Back to live fades in, then live is the source again.
    engine.live(1);
    fadesIn();
    CHECK(steady(next(), 0.5F));
    std::filesystem::remove_all(dir);
}

TEST_CASE("a pause fades out over the audio that follows the last grain, not over the paused frame again")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-silence-splice";
    std::filesystem::remove_all(dir);
    auto const loaded = loadConfig(
        {{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
            {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"},
            {"CH1_MOTION", "repeat"}, {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}},
        {});
    Engine engine(loaded.config, loaded.flat);
    engine.openBuffer();
    std::uint64_t const period = 20000000ull;
    std::uint64_t const base = 1000 * period;
    for (int i = 0; i < 20; ++i)
    {
        auto const tai = base + static_cast<std::uint64_t>(i) * period;
        engine.ingestAudio(1, tai, std::vector<float>(960 * 2, 0.1F + 0.01F * static_cast<float>(i)), 2);
        Frame10 frame;
        frame.allocate(64, 32);
        frame.fill(300, 512, 512);
        engine.ingestVideo(1, 1, tai, std::move(frame));
    }
    // Live, two frames behind: frame 8. Paused there, the fade reads frames 9 and 10.
    CHECK(engine.render(1, base + 10 * period).audio.front() == doctest::Approx(0.18F));
    engine.pause(1);
    auto const first = engine.render(1, base + 11 * period).audio;
    CHECK(first.front() == doctest::Approx(0.19F));
    CHECK(first.back() == doctest::Approx(0.095F));
    auto const second = engine.render(1, base + 12 * period).audio;
    CHECK(second.front() == doctest::Approx(0.10F));
    CHECK(second.back() == doctest::Approx(0.F));
    CHECK(engine.render(1, base + 13 * period).audio.front() == doctest::Approx(0.F));
    std::filesystem::remove_all(dir);
}

TEST_CASE("clip ids continue after a restart")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-serial";
    std::filesystem::remove_all(dir);
    auto const loaded = loadConfig(
        {{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
            {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"},
            {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}},
        {});
    Frame10 still;
    still.allocate(64, 32);
    still.fill(500, 512, 512);
    auto const jpeg = encodeJpeg422(still, 90);
    std::string first;
    {
        Engine engine(loaded.config, loaded.flat);
        engine.openBuffer();
        std::string error;
        first = engine.upload(jpeg.data(), jpeg.size(), "first", error);
        REQUIRE(error.empty());
    }
    Engine engine(loaded.config, loaded.flat);
    engine.openBuffer();
    std::string error;
    auto const second = engine.upload(jpeg.data(), jpeg.size(), "second", error);
    REQUIRE(error.empty());
    CHECK(second != first);
    CHECK(engine.clips().size() == 2);
    std::filesystem::remove_all(dir);
}

TEST_CASE("metrics render the replay prefix")
{
    Metrics metrics;
    metrics.inc("record_dropped_total", {{"camera", "1"}});
    metrics.observe("frame_gpu_seconds", {{"stage", "decode"}}, 0.004);
    auto const text = metrics.render();
    CHECK(text.find("mxl_replay_record_dropped_total") != std::string::npos);
    CHECK(text.find("mxl_replay_frame_gpu_seconds_bucket") != std::string::npos);
    metrics.observe("frame_gpu_seconds", {{"stage", "decode"}}, 0.5);
    CHECK(metrics.render().find("mxl_replay_frame_gpu_seconds_bucket{le=\"+Inf\",stage=\"decode\"} 2\n") != std::string::npos);
}

TEST_CASE("last-frame age and write rate follow the recorder, and the rate drops to 0 when idle")
{
    auto const dir = freshDir("mxl-replay-stall");
    std::map<std::string, std::string> env{{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "2"}, {"REPLAY_CHANNELS", "1"},
        {"REPLAY_BUFFER_HOURS", "0.01"}, {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()},
        {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"NMOS_HOST_ADDRESS", "10.1.2.3"}, {"HOST_ID", "test-host"}};
    Engine engine(loadConfig(env, {}).config);
    engine.openBuffer();
    auto const value = [&](std::string const& series) {
        auto const text = engine.metrics().render();
        auto const at = text.find("mxl_replay_" + series + " ");
        REQUIRE(at != std::string::npos);
        return std::stod(text.substr(at + series.size() + 12));
    };
    auto const start = std::chrono::steady_clock::now();
    auto const now = taiNowNs();
    for (std::uint64_t i = 0; i < 5; ++i)
    {
        Frame10 frame;
        frame.allocate(64, 32);
        frame.fill(300, 512, 512);
        engine.ingestVideo(1, 1, now - (4 - i) * 20000000ull, std::move(frame));
    }
    engine.updateMetrics(start + std::chrono::seconds(1));
    CHECK(value("write_bytes_per_second") > 0);
    CHECK(value("record_last_frame_age_seconds{camera=\"1\"}") < 1);
    // Camera 2 has recorded nothing: its age counts from the start.
    CHECK(value("record_last_frame_age_seconds{camera=\"2\"}") >= 0);
    CHECK(engine.statusJson().find("\"last_frame_age_s\":") != std::string::npos);
    // Nothing written for another second: the rate is 0, not the last value.
    engine.updateMetrics(start + std::chrono::milliseconds(2001));
    CHECK(value("write_bytes_per_second") == 0);
    std::filesystem::remove_all(dir);
}

TEST_CASE("platform settings keep aliases and reject bad values")
{
    std::map<std::string, std::string> env{{"NMOS_HOST_ADDRESS", "10.8.0.4"}, {"NMOS_REGISTRY_PORT", "4000"}, {"HOST_ID", "pod"}};
    auto const loaded = loadConfig(env, {});
    CHECK(loaded.config.nmosQueryAddress == "");
    CHECK(loaded.config.nmosQueryPort == 4001);
    CHECK(loaded.config.nmosHostAddress == "10.8.0.4");
    CHECK(loaded.config.nmosDnsSd == false);
    CHECK(loaded.config.stateDir == "/config");
    CHECK(loaded.config.cleanupOnExit == false);
    CHECK(loaded.config.shutdownTimeoutS == 10);
    CHECK(loaded.config.historyDurationNs == 2000000000ull);
    CHECK(loaded.config.inputStallS == 2);
    CHECK(nodeLabel(loaded.config) == "pod");
    CHECK(deviceLabel(loaded.config) == "MXL Replay");
    CHECK(loaded.config.outputDomainId == makeNmosIds(loaded.config.nmosSeed).domain);

    env["NMOS_LABEL"] = "Sport Replay";
    env["NMOS_QUERY_ADDRESS"] = "10.0.0.5";
    env["NMOS_QUERY_PORT"] = "4008";
    env["NMOS_TAGS"] = "{\"urn:x-srf:production\":[\"sport-sa\"],\"urn:x-srf:function\":[\"replay\"]}";
    auto const tagged = loadConfig(env, {});
    CHECK(nodeLabel(tagged.config) == "Sport Replay");
    CHECK(deviceLabel(tagged.config) == "Sport Replay");
    CHECK(tagged.config.nmosQueryAddress == "10.0.0.5");
    CHECK(tagged.config.nmosQueryPort == 4008);
    CHECK(tagged.config.nmosTags.at("urn:x-srf:production").at(0) == "sport-sa");

    std::map<std::string, std::string> alias{{"HOST_ID", "10.9.9.9"}};
    CHECK(loadConfig(alias, {}).config.nmosHostAddress == "10.9.9.9");
    alias["NMOS_HOST_ADDRESS"] = "10.9.9.8";
    CHECK(loadConfig(alias, {}).config.nmosHostAddress == "10.9.9.8");

    std::map<std::string, std::string> state{{"REPLAY_INPUTS", "2"}, {"NMOS_HOST_ADDRESS", "10.1.1.1"}};
    std::map<std::string, std::string> file{{"REPLAY_INPUTS", "3"}};
    std::map<std::string, std::string> over{{"REPLAY_INPUTS", "4"}, {"NMOS_HOST_ADDRESS", "10.1.1.1"}};
    CHECK(loadConfig(over, file, state).config.inputs == 4);
    CHECK(loadConfig({}, file, state).config.inputs == 3);

    CHECK_THROWS_AS(loadConfig({{"NMOS_HOST_ADDRESS", "replay.local"}}, {}), ConfigError);
    CHECK_THROWS_AS(loadConfig({{"NMOS_HOST_ADDRESS", "127.0.0.1"}}, {}), ConfigError);
    CHECK_THROWS_AS(loadConfig({{"NMOS_TAGS", "[]"}, {"NMOS_HOST_ADDRESS", "10.0.0.1"}}, {}), ConfigError);
    CHECK_THROWS_AS(loadConfig({{"WEB_PORT", "nope"}, {"NMOS_HOST_ADDRESS", "10.0.0.1"}}, {}), ConfigError);
    CHECK(loadConfig({{"REPLAY_INPUT_STALL_S", "0.5"}, {"NMOS_HOST_ADDRESS", "10.0.0.1"}}, {}).config.inputStallS == 0.5);
    CHECK_THROWS_AS(loadConfig({{"REPLAY_INPUT_STALL_S", "0"}, {"NMOS_HOST_ADDRESS", "10.0.0.1"}}, {}), ConfigError);

    auto const stripes = [](std::string value) {
        return loadConfig({{"REPLAY_STORAGE_STRIPES", std::move(value)}, {"NMOS_HOST_ADDRESS", "10.0.0.1"}}, {}).config.storageStripes;
    };
    CHECK(stripes("").empty());
    CHECK(stripes(" /data/stripe1/ , /data/stripe2,") == std::vector<std::string>{"/data/stripe1", "/data/stripe2"});
    CHECK(loadConfig({{"REPLAY_INPUTS", "16"}, {"NMOS_HOST_ADDRESS", "10.0.0.1"}}, {}).config.inputs == 16);
    CHECK_THROWS_AS(stripes("data/stripe1"), ConfigError);
    CHECK_THROWS_AS(stripes("/data/replay"), ConfigError);       // REPLAY_STORAGE_DIR itself
    CHECK_THROWS_AS(stripes("/data/replay/more"), ConfigError);  // inside it
    CHECK_THROWS_AS(stripes("/data"), ConfigError);              // around it
    CHECK_THROWS_AS(stripes("/data/s1,/data/s1/"), ConfigError); // twice
}

TEST_CASE("output domain is created once and only removed when the id matches")
{
    auto const root = std::filesystem::temp_directory_path() / "mxl-replay-domain";
    std::filesystem::remove_all(root);
    auto const dir = root / "replay-a";
    auto const created = ensureOutputDomain(dir.string(), "11111111-1111-1111-1111-111111111111", 42);
    CHECK(created.status == DomainStatus::Ready);
    auto const def = std::filesystem::path(dir) / "domain_def.json";
    auto const options = std::filesystem::path(dir) / "options.json";
    auto const beforeDef = std::filesystem::last_write_time(def);
    auto const beforeOptions = std::filesystem::file_size(options);
    auto const again = ensureOutputDomain(dir.string(), "11111111-1111-1111-1111-111111111111", 99);
    CHECK(again.status == DomainStatus::Ready);
    CHECK(std::filesystem::file_size(options) == beforeOptions);
    CHECK(std::filesystem::last_write_time(def) == beforeDef);
    auto const mismatch = ensureOutputDomain(dir.string(), "22222222-2222-2222-2222-222222222222", 42);
    CHECK(mismatch.status == DomainStatus::Mismatch);
    std::ifstream in(def);
    std::string body;
    std::getline(in, body);
    CHECK(body.find("11111111-1111-1111-1111-111111111111") != std::string::npos);
    // BCP-007-03 schema: id, label, description and tags are required.
    CHECK(body.find("\"label\":\"") != std::string::npos);
    CHECK(body.find("\"description\":\"") != std::string::npos);
    CHECK(body.find("\"tags\":{}") != std::string::npos);
    auto const other = root / "other";
    ensureOutputDomain(other.string(), "33333333-3333-3333-3333-333333333333", 1);
    std::string error;
    CHECK_FALSE(removeOwnDomain(other.string(), "11111111-1111-1111-1111-111111111111", error));
    CHECK(std::filesystem::exists(other));
    CHECK(removeOwnDomain(dir.string(), "11111111-1111-1111-1111-111111111111", error));
    CHECK_FALSE(std::filesystem::exists(dir));
    std::filesystem::remove_all(root);
}

TEST_CASE("config export is json and import restores a clip")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-import";
    std::filesystem::remove_all(dir);
    auto const loaded = loadConfig(
        {{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
            {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"},
            {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}},
        {});
    Engine engine(loaded.config, loaded.flat);
    engine.openBuffer();
    auto const exported = engine.exportConfigJson();
    CHECK(exported.find("\"secrets\":false") != std::string::npos);
    CHECK(exported.find("10.4.4.4") != std::string::npos);
    CHECK(exported.find("password") == std::string::npos);
    auto const imported = engine.importConfigJson(
        "{\"settings\":{\"CH1_LABEL\":\"PVW\",\"CH1_MOTION\":\"repeat\"},\"clips\":[{\"id\":\"c9\",\"name\":\"goal\",\"camera\":1,\"in_ns\":1,\"out_ns\":2,"
        "\"speed\":0.5,\"motion\":\"blend\",\"audio\":\"mute\",\"colour\":\"#fff\",\"tags\":\"\",\"end\":\"freeze\",\"library\":true,\"group\":\"\"}]}");
    CHECK(imported.ok);
    CHECK(engine.config().channelList[0].label == "PVW");
    CHECK(engine.config().channelList[0].motion == MotionMode::Repeat);
    CHECK(engine.clips().size() == 1);
    CHECK(engine.clips()[0].name == "goal");
    CHECK(std::filesystem::exists(dir / "state" / "config.json"));
    std::filesystem::remove_all(dir);
}

TEST_CASE("a busy web port exits as a bind failure")
{
    HttpServer first;
    first.start(0, [](HttpRequest const&) { return HttpResponse{}; });
    HttpServer second;
    CHECK_THROWS_AS(second.start(first.port(), [](HttpRequest const&) { return HttpResponse{}; }), StartupError);
    first.stop();
}

TEST_CASE("query api readiness uses the node id")
{
    HttpServer query;
    std::string nodeId;
    query.start(0, [&](HttpRequest const& request) {
        HttpResponse response;
        response.status = request.path.find(nodeId) != std::string::npos ? 200 : 404;
        response.body = response.status == 200 ? "{\"id\":\"node\"}" : "{}";
        response.contentType = "application/json";
        return response;
    });
    nodeId = makeNmosIds("ready-replay").node;
    CHECK(httpGetStatus("127.0.0.1", query.port(), "/x-nmos/query/v1.3/nodes/" + nodeId, 500) == 200);
    CHECK(httpGetStatus("127.0.0.1", query.port(), "/x-nmos/query/v1.3/nodes/missing", 500) == 404);
    query.stop();
}

TEST_CASE("disk ring keeps a range that a second clip still protects")
{
    auto const dir = freshDir("mxl-replay-ring-twice");
    FrameRing ring(dir.string(), 3600 * kSecond, 1);
    CHECK(ring.push(frameAt(kSecond, 1)));
    CHECK(ring.push(frameAt(2 * kSecond, 2)));
    ring.protect(kSecond, 2 * kSecond);
    ring.protect(kSecond, 2 * kSecond);
    ring.unprotect(kSecond, 2 * kSecond);
    CHECK(ring.isProtected(kSecond));
    ring.unprotect(2 * kSecond, kSecond);
    CHECK_FALSE(ring.isProtected(kSecond));
    CHECK(ring.oldestNs() == kSecond);
    CHECK(ring.nearestNs(kSecond + kSecond / 3) == kSecond);
    CHECK(ring.nearestNs(2 * kSecond - kSecond / 3) == 2 * kSecond);
    std::filesystem::remove_all(dir);
}

TEST_CASE("json strings escape control characters")
{
    CHECK(jsonEscape("a\tb\"c") == "a\\u0009b\\\"c");
}

namespace
{
HttpResponse call(Engine& engine, std::string method, std::string path, std::string body = {}, std::string query = {})
{
    HttpRequest request;
    request.method = std::move(method);
    request.path = std::move(path);
    request.body = std::move(body);
    request.query = std::move(query);
    return handleApi(engine, request);
}

std::string idOf(std::string const& body)
{
    auto const start = body.find("\"id\":\"") + 6;
    return body.substr(start, body.find('"', start) - start);
}

// One camera with frames 0 … count-1 on the 50p grid (TAI 1000 s onward), one channel.
// `cap`: REPLAY_PROTECT_MAX_PCT.
std::unique_ptr<Engine> recordedEngine(std::filesystem::path const& dir, int count, std::string const& cap = "100")
{
    auto const loaded = loadConfig(
        {{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
            {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"},
            {"REPLAY_PROTECT_MAX_PCT", cap}, {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}},
        {});
    auto engine = std::make_unique<Engine>(loaded.config, loaded.flat);
    engine->openBuffer();
    for (int i = 0; i < count; ++i)
    {
        Frame10 frame;
        frame.allocate(64, 32);
        frame.fill(static_cast<std::uint16_t>(100 + i * 20), 512, 512);
        engine->ingestVideo(1, 1, 1000 * kSecond + static_cast<std::uint64_t>(i) * 20000000ull, std::move(frame));
    }
    return engine;
}

std::uint64_t frameTime(int i)
{
    return 1000 * kSecond + static_cast<std::uint64_t>(i) * 20000000ull;
}
} // namespace

TEST_CASE("api checks request bodies instead of failing on them")
{
    auto const dir = freshDir("mxl-replay-api-checks");
    auto engine = recordedEngine(dir, 4);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/speed", "{}").status == 400);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/speed", "{\"speed\":\"fast\"}").status == 400);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/speed", "{\"speed\":3}").status == 400);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/speed", "{\"speed\":\"0.5\"}").status == 400); // strict types (v2)
    CHECK(call(*engine, "POST", "/api/v2/channels/1/speed", "{\"speed\":0.5}").status == 200);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/speed", "{\"speed\":0.5").status == 400);
    CHECK(call(*engine, "POST", "/api/v2/channels/2/transport", "{\"command\":\"play\"}").status == 404);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/transport", "{\"command\":\"rewind\"}").status == 400);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/marks", "{\"which\":\"middle\"}").status == 400);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/position", "{\"frames\":\"x\"}").status == 400);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/position", "{}").status == 400);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/angle", "{\"camera\":2}").status == 400);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/mode", "{\"motion\":\"warp\",\"audio\":\"stretch\"}").status == 400);
    CHECK(engine->config().channelList[0].audio == AudioMode::Mute);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/mode", "{\"audio\":\"stretch\",\"timecode\":\"output\"}").status == 200);
    CHECK(engine->config().channelList[0].audio == AudioMode::Stretch);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/lock", "{}").status == 400);
    CHECK(call(*engine, "POST", "/api/v2/clips", "{\"channel\":1}").status == 409); // no marks yet
    CHECK(call(*engine, "POST", "/api/v2/channels/1/cue", "{\"clip_id\":\"nothing\"}").status == 404);
    CHECK(call(*engine, "POST", "/api/v2/uploads", "").status == 400);
    CHECK(call(*engine, "GET", "/api/v2/cameras/2/preview.jpg").status == 404);
    // /api/v1 is gone (SPECIFICATION.md §14.11).
    CHECK(call(*engine, "POST", "/api/v1/control", "{\"channel\":1,\"action\":\"play\"}").status == 404);

    // A handler that throws answers 500 and the server keeps running.
    HttpServer server;
    server.start(0, [](HttpRequest const& request) -> HttpResponse {
        if (request.path == "/boom")
        {
            throw std::runtime_error("boom");
        }
        return HttpResponse{};
    });
    CHECK(httpGetStatus("127.0.0.1", server.port(), "/boom", 1000) == 500);
    CHECK(httpGetStatus("127.0.0.1", server.port(), "/", 1000) == 200);
    server.stop();
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("api edits clips and playlists and serves previews")
{
    using namespace replay::test;
    auto const dir = freshDir("mxl-replay-api-edit");
    auto engine = recordedEngine(dir, 12);
    engine->setPosition(1, frameTime(2));
    engine->markIn(1);
    engine->setPosition(1, frameTime(6));
    engine->markOut(1);
    // Set while paused: the clip keeps the speed that was set, not the one the ramp reached.
    engine->setSpeed(1, 0.5);
    auto const goal = engine->tags().front();
    REQUIRE(goal.name == "Goal");
    auto const created = call(*engine, "POST", "/api/v2/clips",
        "{\"channel\":1,\"name\":\"say \\\"hi\\\"\\tnow\",\"colour\":\"#123456\",\"tag_ids\":[\"" + goal.id + "\"],\"keep_marks\":true}");
    REQUIRE(created.status == 201);
    auto const id = member(created);
    auto clip = engine->clip(id);
    CHECK(clip.name == "say \"hi\"\tnow");
    CHECK(clip.colour == "#123456");
    CHECK(tagNames(*engine, clip.tags) == "Goal");
    CHECK(clip.speed == doctest::Approx(0.5));
    CHECK(engine->statusJson().find("\"target_speed\":0.5") != std::string::npos);
    auto const list = call(*engine, "GET", "/api/v2/state", {}, "c=clips").body;
    CHECK(list.find(R"(say \"hi\"\u0009now)") != std::string::npos);
    CHECK(list.find("\"in_tc\":\"") != std::string::npos);

    // IN lands on the nearest recorded frame; the other fields change as given.
    auto const patched = call(*engine, "PATCH", "/api/v2/clips/" + id,
        "{\"name\":\"goal\",\"in_ns\":" + std::to_string(frameTime(3) + 4000000) + ",\"speed\":0.5,\"end\":\"loop\",\"motion\":\"blend\"}");
    CHECK(patched.status == 200);
    clip = engine->clip(id);
    CHECK(clip.name == "goal");
    CHECK(clip.inNs == frameTime(3));
    CHECK(clip.outNs == frameTime(6));
    CHECK(clip.speed == doctest::Approx(0.5));
    CHECK(clip.end == EndAction::Loop);
    CHECK(clip.motion == "blend");
    CHECK(call(*engine, "PATCH", "/api/v2/clips/" + id, "{\"end\":\"sideways\"}").status == 400);
    // The camera: one of the inputs (this engine has one).
    CHECK(call(*engine, "PATCH", "/api/v2/clips/" + id, "{\"camera\":1}").status == 200);
    CHECK(call(*engine, "PATCH", "/api/v2/clips/" + id, "{\"camera\":2}").status == 400);
    CHECK(call(*engine, "PATCH", "/api/v2/clips/" + id, "{\"camera\":0}").status == 400);
    CHECK(engine->clip(id).camera == 1);
    CHECK(call(*engine, "PATCH", "/api/v2/clips/" + id, "{\"out_ns\":" + std::to_string(frameTime(1)) + "}").status == 400);
    CHECK(call(*engine, "PATCH", "/api/v2/clips/clip-999", "{\"name\":\"x\"}").status == 404);

    // Previews: the channel output, the camera's newest frame, the clip's IN frame.
    (void)engine->render(1, frameTime(12));
    auto const preview = call(*engine, "GET", "/api/v2/channels/1/preview.jpg");
    CHECK(preview.status == 200);
    CHECK(preview.contentType == "image/jpeg");
    CHECK(preview.body.rfind("\xff\xd8", 0) == 0);
    CHECK(call(*engine, "GET", "/api/v2/cameras/1/preview.jpg").body.rfind("\xff\xd8", 0) == 0);
    auto const thumbnail = call(*engine, "GET", "/api/v2/clips/" + id + "/thumbnail.jpg");
    CHECK(thumbnail.status == 200);
    CHECK(thumbnail.cacheControl == "max-age=3600");

    // Playlists: entries, a rename and an entry edit, delete.
    auto const playlist = call(*engine, "POST", "/api/v2/playlists", "{\"name\":\"best\",\"entries\":[{\"clip_id\":\"" + id + "\"}]}");
    REQUIRE(playlist.status == 201);
    auto const pid = member(playlist);
    CHECK(call(*engine, "GET", "/api/v2/state/playlists/" + pid).body.find("\"clip_id\":\"" + id + "\"") != std::string::npos);
    CHECK(call(*engine, "POST", "/api/v2/playlists", "{\"entries\":[{\"clip_id\":\"clip-999\"}]}").status == 404);
    auto const first = engine->playlist(pid).entries.at(0).id;
    REQUIRE(call(*engine, "PATCH", "/api/v2/playlists/" + pid, "{\"name\":\"better\"}").status == 200);
    REQUIRE(call(*engine, "PATCH", "/api/v2/playlists/" + pid + "/entries/" + first, "{\"speed\":0.25,\"end\":\"freeze\",\"auto_advance\":false}").status == 200);
    auto const stored = engine->playlist(pid);
    CHECK(stored.name == "better");
    REQUIRE(stored.entries.size() == 1);
    CHECK(stored.entries[0].speed == doctest::Approx(0.25));
    CHECK(stored.entries[0].end == EndAction::Freeze);
    CHECK_FALSE(stored.entries[0].autoAdvance);
    // Cue puts the channel on the playlist's first clip, paused; play plays it.
    auto const cued = call(*engine, "POST", "/api/v2/channels/1/cue", "{\"playlist_id\":\"" + pid + "\"}");
    CHECK(cued.status == 200);
    CHECK(member(cued, "shot") == "cued");
    CHECK(text(channel(*engine, 1), "playlist") == pid);
    CHECK(text(channel(*engine, 1), "playing") == "false");
    CHECK(call(*engine, "POST", "/api/v2/channels/9/cue", "{\"playlist_id\":\"" + pid + "\"}").status == 404);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/cue", "{\"playlist_id\":\"playlist-999\"}").status == 404);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/play", "{\"playlist_id\":\"" + pid + "\"}").status == 200);
    CHECK(text(channel(*engine, 1), "shot") == "playing");
    // An entry: cues (or plays) from that entry; one not in the playlist is 404.
    auto const second = member(call(*engine, "POST", "/api/v2/playlists/" + pid + "/entries", "{\"clip_id\":\"" + id + "\"}"));
    auto const atSecond = call(*engine, "POST", "/api/v2/channels/1/cue", "{\"playlist_id\":\"" + pid + "\",\"entry_id\":\"" + second + "\"}");
    CHECK(atSecond.status == 200);
    CHECK(text(channel(*engine, 1), "entry") == second);
    CHECK(member(atSecond, "shot") == "cued");
    CHECK(call(*engine, "POST", "/api/v2/channels/1/cue", "{\"playlist_id\":\"" + pid + "\",\"entry_id\":\"e-999\"}").status == 404);
    // Uncue: the channel lets go of the playlist and its clip and stays where it is, paused; its IN and OUT go too.
    auto const before = motionRow(*engine, 1);
    REQUIRE(before.items.size() == 15); // the channel's row: its id and 14 columns
    auto const position = before.items[1].text;
    auto const uncued = call(*engine, "POST", "/api/v2/channels/1/transport", "{\"command\":\"uncue\"}");
    CHECK(uncued.status == 200);
    auto state = channel(*engine, 1);
    CHECK(text(state, "playlist").empty());
    CHECK(text(state, "shot") == "paused");
    auto const after = motionRow(*engine, 1);
    REQUIRE(after.items.size() == 15);
    CHECK(after.items[1].text == position);
    CHECK(text(state, "has_in") == "false");
    CHECK(text(state, "has_out") == "false");
    CHECK(text(state, "clip").empty());
    // Live uncues a cued clip too, IN and OUT included; IN marked in the buffer without a clip stays on live.
    REQUIRE(call(*engine, "POST", "/api/v2/channels/1/cue", "{\"playlist_id\":\"" + pid + "\"}").status == 200);
    CHECK(text(channel(*engine, 1), "has_in") == "true");
    REQUIRE(call(*engine, "POST", "/api/v2/channels/1/transport", "{\"command\":\"live\"}").status == 200);
    CHECK(text(channel(*engine, 1), "has_in") == "false");
    CHECK(text(channel(*engine, 1), "has_out") == "false");
    REQUIRE(call(*engine, "POST", "/api/v2/channels/1/transport", "{\"command\":\"pause\"}").status == 200);
    REQUIRE(call(*engine, "POST", "/api/v2/channels/1/marks", "{\"which\":\"in\"}").status == 200);
    REQUIRE(call(*engine, "POST", "/api/v2/channels/1/transport", "{\"command\":\"live\"}").status == 200);
    CHECK(text(channel(*engine, 1), "has_in") == "true");
    // A copy: the same fields under a new id, "(copy)" or the given name; it outlives the original.
    auto const copy = call(*engine, "POST", "/api/v2/clips/" + id + "/copy", "{}");
    REQUIRE(copy.status == 201);
    auto const copyId = member(copy);
    CHECK(copyId != id);
    CHECK(engine->clip(copyId).name == engine->clip(id).name + " (copy)");
    CHECK(engine->clip(copyId).inNs == engine->clip(id).inNs);
    CHECK(engine->clip(copyId).speed == doctest::Approx(engine->clip(id).speed));
    auto const named = call(*engine, "POST", "/api/v2/clips/" + id + "/copy", "{\"name\":\"second\"}");
    CHECK(engine->clip(member(named)).name == "second");
    CHECK(call(*engine, "POST", "/api/v2/clips/clip-999/copy", "{}").status == 404);
    CHECK(call(*engine, "DELETE", "/api/v2/clips/" + member(named)).status == 200);
    // The tag list: the default list; a new tag at its end (any case of a name that is there: 409, a blank one 400);
    // a clip's tags by name (found, or made); the order; colours (#rrggbb, lower-case); a rename reaches every clip; the
    // config export carries the list with ids.
    CHECK(call(*engine, "GET", "/api/v2/state", {}, "c=tags").body.find("\"name\":\"Goal\"") != std::string::npos);
    auto const penalty = member(call(*engine, "POST", "/api/v2/tags", "{\"name\":\"Penalty\"}"));
    CHECK(!penalty.empty());
    CHECK(call(*engine, "POST", "/api/v2/tags", "{\"name\":\"penalty\"}").status == 409);
    CHECK(call(*engine, "POST", "/api/v2/tags", "{\"name\":\" \"}").status == 400);
    CHECK(engine->tags().back().name == "Penalty");
    REQUIRE(call(*engine, "POST", "/api/v2/clips/" + id + "/tags", "{\"name\":\"goal\"}").status == 200);
    auto const home = member(call(*engine, "POST", "/api/v2/clips/" + id + "/tags", "{\"name\":\"Home\"}"));
    CHECK(tagNames(*engine, engine->clip(id).tags) == "Goal, Home");
    CHECK(call(*engine, "PATCH", "/api/v2/tags/" + goal.id, "{\"colour\":\"#E5484D\"}").status == 200);
    CHECK(call(*engine, "PATCH", "/api/v2/tags/" + penalty, "{\"colour\":\"red\"}").status == 400);
    auto const card = member(call(*engine, "POST", "/api/v2/tags", "{\"name\":\"Booking\",\"colour\":\"#ffb020\"}"));
    auto const tagState = call(*engine, "GET", "/api/v2/state", {}, "c=tags").body;
    CHECK(tagState.find("\"name\":\"Goal\",\"colour\":\"#e5484d\"") != std::string::npos);
    CHECK(tagState.find("\"name\":\"Booking\",\"colour\":\"#ffb020\"") != std::string::npos);
    CHECK(call(*engine, "PATCH", "/api/v2/tags/" + card, "{\"colour\":\"\"}").status == 200);
    CHECK(call(*engine, "GET", "/api/v2/state", {}, "c=tags").body.find("\"name\":\"Booking\",\"colour\":\"\"") != std::string::npos);
    auto const renamed = call(*engine, "PATCH", "/api/v2/tags/" + goal.id, "{\"name\":\"Tor\"}");
    CHECK(renamed.status == 200);
    CHECK(member(renamed) == goal.id);
    CHECK(tagNames(*engine, engine->clip(id).tags) == "Tor, Home");
    // Every clip tagged Goal shows the new name: this one and its copy (made while it had the tag).
    auto const clips = engine->clips();
    CHECK(std::count_if(clips.begin(), clips.end(), [&](ClipRef const& c) { return c.tags.find(goal.id) != std::string::npos; }) == 2);
    CHECK(tagNames(*engine, engine->clip(copyId).tags) == "Tor");
    // The whole list, in order: the default list with Goal renamed in its place, the new tags at the end.
    std::vector<std::string> names;
    for (auto const& tag : engine->tags())
    {
        names.push_back(tag.name);
    }
    CHECK(names == std::vector<std::string>{"Tor", "Chance", "Save", "Foul", "Card", "Offside", "Corner", "Free kick", "Home", "Away", "Crowd", "Coach", "Penalty", "Booking"});
    // The colour went with the name.
    CHECK(call(*engine, "GET", "/api/v2/state", {}, "c=tags").body.find("\"name\":\"Tor\",\"colour\":\"#e5484d\"") != std::string::npos);
    CHECK(call(*engine, "PATCH", "/api/v2/tags/tag-999", "{\"name\":\"X\"}").status == 404);
    CHECK(engine->exportConfigJson().find("{\"id\":\"" + goal.id + "\",\"name\":\"Tor\",\"colour\":\"#e5484d\"}") != std::string::npos);
    (void)home;
    CHECK(call(*engine, "DELETE", "/api/v2/playlists/" + pid).status == 200);
    CHECK(call(*engine, "DELETE", "/api/v2/playlists/" + pid).status == 404);

    // An upload takes its name from the query.
    Frame10 still;
    still.allocate(64, 32);
    still.fill(700, 512, 512);
    auto const jpeg = encodeJpeg422(still, 90);
    auto const uploaded = call(*engine, "POST", "/api/v2/uploads", std::string(jpeg.begin(), jpeg.end()), "name=My%20still");
    REQUIRE(uploaded.status == 201);
    CHECK(engine->clip(member(uploaded)).name == "My still");
    // Live after an upload follows a camera again.
    playClip(*engine, 1, member(uploaded));
    CHECK(engine->render(1, frameTime(13)).camera == kLibraryCamera);
    engine->live(1);
    CHECK(engine->render(1, frameTime(14)).camera == 1);
    CHECK(call(*engine, "DELETE", "/api/v2/clips/" + id).status == 200);
    CHECK(call(*engine, "DELETE", "/api/v2/clips/" + id).status == 404);

    auto const status = engine->statusJson();
    CHECK(status.find("\"newest_ns\":" + std::to_string(frameTime(11))) != std::string::npos);
    CHECK(status.find("\"in_tc\":\"") != std::string::npos);
    CHECK(status.find("\"tc_mode\":\"source\"") != std::string::npos);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("playlist entries bring their speed, end action and auto-advance; a paused shot resumes")
{
    auto const dir = freshDir("mxl-replay-playlist-play");
    auto engine = recordedEngine(dir, 20);
    auto const clipFrom = [&](int in, int out) {
        engine->setPosition(1, frameTime(in));
        engine->markIn(1);
        engine->setPosition(1, frameTime(out));
        engine->markOut(1);
        std::string error;
        return engine->createClip(1, "", false, false, error);
    };
    auto const first = clipFrom(0, 4);
    auto const second = clipFrom(10, 14);
    // The last entry freezes at its end, without post-roll.
    REQUIRE(call(*engine, "PATCH", "/api/v2/clips/" + second, "{\"post_roll\":false}").status == 200);
    auto const id = engine->createPlaylist("two", {PlaylistEntry{first, 0.5, EndAction::Next, false}, PlaylistEntry{second, 1.0, EndAction::Freeze, true}});
    engine->playPlaylist(1, id);
    CHECK(engine->render(1, 0).speed == doctest::Approx(0.5));
    // Four frames at half speed are eight output frames; then the second entry is cued, not played.
    for (int i = 0; i < 10; ++i)
    {
        (void)engine->render(1, 0);
    }
    auto status = engine->statusJson();
    CHECK(status.find("\"shot\":\"cued\"") != std::string::npos);
    CHECK(status.find("\"clip\":\"" + second + "\"") != std::string::npos);
    CHECK(status.find("\"playing\":false") != std::string::npos);
    CHECK(engine->render(1, 0).positionNs == frameTime(10));
    engine->play(1);
    for (int i = 0; i < 8; ++i)
    {
        (void)engine->render(1, 0);
    }
    status = engine->statusJson();
    CHECK(status.find("\"shot\":\"ended\"") != std::string::npos);
    CHECK(status.find("\"playing\":false") != std::string::npos);

    // Shotbox: cue, play, pause, and the next click resumes where it paused.
    CHECK(click(*engine, 1, first) == ShotState::Cued);
    CHECK(engine->render(1, 0).positionNs == frameTime(0));
    CHECK(click(*engine, 1, first) == ShotState::Playing);
    (void)engine->render(1, 0);
    (void)engine->render(1, 0);
    CHECK(click(*engine, 1, first) == ShotState::Paused);
    auto const paused = engine->render(1, 0).positionNs;
    CHECK(paused > frameTime(0));
    CHECK(click(*engine, 1, first) == ShotState::Playing);
    CHECK(engine->render(1, 0).positionNs > paused);
    // A playlist is a shotbox button too.
    CHECK(click(*engine, 1, id) == ShotState::Cued);
    CHECK(engine->statusJson().find("\"playlist\":\"" + id + "\"") != std::string::npos);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("clip edits stay on recorded frames, under the protection cap and forward")
{
    auto const dir = freshDir("mxl-replay-edit-checks");
    auto engine = recordedEngine(dir, 40, "1");
    engine->setPosition(1, frameTime(2));
    engine->markIn(1);
    // An OUT between frames, as a mark in slow motion gives.
    engine->setPosition(1, frameTime(6) + 12000000);
    engine->markOut(1);
    std::string error;
    auto const id = engine->createClip(1, "edit", false, false, error);
    REQUIRE(error.empty());
    auto const path = "/api/v2/clips/" + id;
    // IN lands on frame 7, after the unchanged OUT.
    CHECK(call(*engine, "PATCH", path, "{\"in_ns\":" + std::to_string(frameTime(6) + 11000000) + "}").status == 400);
    CHECK(call(*engine, "PATCH", path, "{\"in_ns\":0}").status == 400);
    CHECK(call(*engine, "PATCH", path, "{\"out_ns\":" + std::to_string(frameTime(60)) + "}").status == 400);
    CHECK(call(*engine, "PATCH", path, "{\"speed\":0}").status == 400);
    CHECK(call(*engine, "PATCH", path, "{\"speed\":-0.5}").status == 400);
    CHECK(call(*engine, "PATCH", path, "{\"speed\":\"\"}").status == 400);
    CHECK(engine->clip(id).inNs == frameTime(2));
    // The clip keeps 1 % or more of this small budget: a longer range needs force, a shorter one not.
    CHECK(call(*engine, "PATCH", path, "{\"out_ns\":" + std::to_string(frameTime(9)) + "}").status == 409);
    CHECK(call(*engine, "PATCH", path, "{\"out_ns\":" + std::to_string(frameTime(9)) + ",\"force\":true}").status == 200);
    CHECK(engine->clip(id).outNs == frameTime(9));
    CHECK(call(*engine, "PATCH", path, "{\"in_ns\":" + std::to_string(frameTime(4)) + "}").status == 200);
    CHECK(call(*engine, "POST", "/api/v2/playlists", "{\"entries\":[{\"clip_id\":\"" + id + "\",\"speed\":0}]}").status == 400);
    // A thumbnail needs the IN frame: an imported clip far outside the buffer has none.
    REQUIRE(engine->importConfigJson("{\"clips\":[{\"id\":\"far\",\"name\":\"far\",\"camera\":1,\"in_ns\":5,\"out_ns\":9}]}").ok);
    CHECK(call(*engine, "GET", "/api/v2/clips/far/thumbnail.jpg").status == 404);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("ranges: a consolidated clip releases once, an import protects at once, a name round-trips")
{
    auto const dir = freshDir("mxl-replay-ranges");
    auto engine = recordedEngine(dir, 20);
    engine->setPosition(1, frameTime(2));
    engine->markIn(1);
    engine->setPosition(1, frameTime(6));
    engine->markOut(1);
    std::string error;
    auto const first = engine->createClip(1, "a \"b\"\tc", false, false, error);
    auto const second = engine->createClip(1, "same range", false, false, error);
    auto const keeps = [&] { return engine->statusJson().find("\"protected_bytes\":0,") == std::string::npos; };
    REQUIRE(engine->consolidate(first, error));
    REQUIRE(engine->consolidate(first, error));
    CHECK(engine->deleteClip(first));
    CHECK(keeps()); // the second clip's range is still protected
    auto const exported = engine->exportConfigJson();
    CHECK(engine->deleteClip(second));
    CHECK_FALSE(keeps());
    // Import brings the clip back with its name and protects its range without a restart.
    REQUIRE(engine->importConfigJson(exported).ok);
    CHECK(engine->clip(second).name == "same range");
    CHECK(keeps());
    REQUIRE(engine->importConfigJson(R"({"clips":[{"id":"q","name":"a \"b\"\tc","camera":1,"in_ns":1,"out_ns":2}]})").ok);
    CHECK(engine->clip("q").name == "a \"b\"\tc");
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("a playlist keeps deleted clips as skipped entries and a playing channel on its entry")
{
    auto const dir = freshDir("mxl-replay-playlist-edit");
    auto engine = recordedEngine(dir, 20);
    auto const clipFrom = [&](int in, int out) {
        engine->setPosition(1, frameTime(in));
        engine->markIn(1);
        engine->setPosition(1, frameTime(out));
        engine->markOut(1);
        std::string error;
        return engine->createClip(1, "", false, false, error);
    };
    auto const first = clipFrom(0, 4);
    auto const second = clipFrom(10, 14);
    auto const gone = clipFrom(15, 16);
    auto const id = engine->createPlaylist("p", {PlaylistEntry{first, 1, EndAction::Next, true}, PlaylistEntry{second, 1, EndAction::Next, true},
                                                    PlaylistEntry{gone, 1, EndAction::Next, true}});
    CHECK(engine->deleteClip(gone));
    // The entry of the deleted clip stays (skipped when it comes); the playlist can still be renamed and edited; an
    // entry of a clip that does not exist is refused.
    auto const list = engine->playlist(id);
    REQUIRE(list.entries.size() == 3);
    CHECK(call(*engine, "PATCH", "/api/v2/playlists/" + id, "{\"name\":\"renamed\"}").status == 200);
    CHECK(engine->playlist(id).entries.size() == 3);
    CHECK(call(*engine, "POST", "/api/v2/playlists/" + id + "/entries", "{\"clip_id\":\"clip-999\"}").status == 404);
    // Play into the second entry (before its OUT: it is the last and post-rolls there), then move it to the front: the
    // channel stays on it.
    engine->playPlaylist(1, id);
    for (int i = 0; i < 5; ++i)
    {
        (void)engine->render(1, 0);
    }
    REQUIRE(engine->statusJson().find("\"playlist_index\":1") != std::string::npos);
    CHECK(call(*engine, "POST", "/api/v2/playlists/" + id + "/entries/" + list.entries[1].id + "/move", "{\"after\":null}").status == 200);
    CHECK(engine->statusJson().find("\"playlist_index\":0") != std::string::npos);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("playlist entries can be skipped, Next cuts to the next entry, edits apply while playing; marks")
{
    auto const dir = freshDir("mxl-replay-playlist-next");
    auto engine = recordedEngine(dir, 20);
    auto const clipFrom = [&](int in, int out) {
        engine->setPosition(1, frameTime(in));
        engine->markIn(1);
        engine->setPosition(1, frameTime(out));
        engine->markOut(1);
        std::string error;
        return engine->createClip(1, "", false, false, error);
    };
    auto const a = clipFrom(0, 4);
    auto const b = clipFrom(5, 7);
    auto const c = clipFrom(8, 10);
    auto const d = clipFrom(11, 13);
    auto const field = [](std::string const& body, std::string const& key) {
        auto const at = body.find("\"" + key + "\":") + key.size() + 3;
        return body.substr(at, body.find_first_of(",}", at) - at);
    };

    // Plays until the channel is on another clip (at most 30 grains).
    auto const playToNext = [&] {
        auto const before = field(engine->statusJson(), "clip");
        for (int i = 0; i < 30 && field(engine->statusJson(), "clip") == before; ++i)
        {
            (void)engine->render(1, 0);
        }
        return field(engine->statusJson(), "clip");
    };
    auto const id = engine->createPlaylist("p", {PlaylistEntry{a}, PlaylistEntry{b}, PlaylistEntry{c}, PlaylistEntry{d}});
    auto const path = "/api/v2/playlists/" + id;
    auto const ids = engine->playlist(id).entries;
    auto const entry = [&](int i) { return path + "/entries/" + ids[static_cast<std::size_t>(i)].id; };
    auto const state = [&] { return call(*engine, "GET", "/api/v2/state/playlists/" + id).body; };

    // A skipped entry is kept, answered and stored, left out of the duration and passed over in playback.
    auto const full = field(state(), "duration_ns");
    REQUIRE(call(*engine, "PATCH", entry(1), "{\"skip\":true}").status == 200);
    CHECK(state().find("\"skip\":true") != std::string::npos);
    CHECK(engine->playlist(id).entries[1].skip);
    CHECK(std::stoll(field(state(), "duration_ns")) < std::stoll(full));
    engine->playPlaylist(1, id);
    CHECK(field(engine->statusJson(), "playlist_next") == "2");
    CHECK(playToNext() == "\"" + c + "\"");
    // A skipped entry cued on purpose plays.
    CHECK(call(*engine, "POST", "/api/v2/channels/1/cue", "{\"playlist_id\":\"" + id + "\",\"entry_id\":\"" + ids[1].id + "\"}").status == 200);
    CHECK(field(engine->statusJson(), "clip") == "\"" + b + "\"");

    // Next: from c (playing) to d at once, still playing; after the last entry there is none.
    engine->playPlaylist(1, id, true, 2);
    auto next = call(*engine, "POST", "/api/v2/channels/1/transport", "{\"command\":\"next\"}");
    CHECK(next.status == 200);
    auto status = engine->statusJson();
    CHECK(field(status, "clip") == "\"" + d + "\"");
    CHECK(field(status, "playlist_index") == "3");
    CHECK(field(status, "playing") == "true");
    CHECK(field(status, "playlist_next") == "-1");
    CHECK(call(*engine, "POST", "/api/v2/channels/1/transport", "{\"command\":\"next\"}").status == 409);
    // Cued (paused), Next cues the next entry; a looped playlist wraps past its skipped entries.
    REQUIRE(call(*engine, "PATCH", path, "{\"loop\":true}").status == 200);
    engine->playPlaylist(1, id, false, 3);
    REQUIRE(call(*engine, "POST", "/api/v2/channels/1/transport", "{\"command\":\"next\"}").status == 200);
    status = engine->statusJson();
    CHECK(field(status, "clip") == "\"" + a + "\"");
    CHECK(field(status, "shot") == "\"cued\"");
    REQUIRE(call(*engine, "PATCH", path, "{\"loop\":false}").status == 200);
    engine->live(1);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/transport", "{\"command\":\"next\"}").status == 409);

    // Edits while playing: the playing entry removed, it plays to its OUT and the entry that followed it plays next.
    REQUIRE(call(*engine, "PATCH", entry(1), "{\"skip\":false}").status == 200);
    engine->playPlaylist(1, id);
    (void)engine->render(1, 0);
    REQUIRE(call(*engine, "DELETE", entry(0)).status == 200);
    status = engine->statusJson();
    CHECK(field(status, "clip") == "\"" + a + "\"");
    CHECK(field(status, "playlist_index") == "-1");
    CHECK(field(status, "playlist_next") == "0");
    CHECK(playToNext() == "\"" + b + "\"");
    CHECK(field(engine->statusJson(), "playlist_index") == "0");
    // An entry moved in after the playing one plays next.
    REQUIRE(call(*engine, "POST", entry(3) + "/move", "{\"after\":\"" + ids[1].id + "\"}").status == 200);
    CHECK(field(engine->statusJson(), "playlist_next") == "1");
    CHECK(playToNext() == "\"" + d + "\"");

    // Marks: a channel's position on its camera, or a given point; renamed, deleted, cleared.
    engine->setPosition(1, frameTime(6));
    auto const created = call(*engine, "POST", "/api/v2/marks", "{\"channel\":1}");
    REQUIRE(created.status == 201);
    auto const markId = replay::test::member(created);
    auto const mark = call(*engine, "GET", "/api/v2/state/marks/" + markId);
    CHECK(field(mark.body, "tai_ns") == std::to_string(frameTime(6)));
    CHECK(field(mark.body, "camera") == "1");
    CHECK(field(mark.body, "channel") == "1");
    CHECK(field(mark.body, "name") == "\"M1\"");
    auto const at = call(*engine, "POST", "/api/v2/marks", "{\"tai_ns\":" + std::to_string(frameTime(3)) + ",\"camera\":1,\"name\":\"Goal\"}");
    CHECK(at.status == 201);
    CHECK(replay::test::member(at) == "mark-2");
    CHECK(call(*engine, "POST", "/api/v2/marks", "{\"tai_ns\":1,\"camera\":9}").status == 400);
    CHECK(call(*engine, "POST", "/api/v2/marks", "{\"channel\":9}").status == 404);
    CHECK(call(*engine, "POST", "/api/v2/marks", "{}").status == 400);
    CHECK(call(*engine, "PATCH", "/api/v2/marks/" + markId, "{\"name\":\"Save\"}").status == 200);
    CHECK(call(*engine, "GET", "/api/v2/state", {}, "c=marks").body.find("\"name\":\"Save\"") != std::string::npos);
    CHECK(call(*engine, "DELETE", "/api/v2/marks/" + markId).status == 200);
    CHECK(call(*engine, "DELETE", "/api/v2/marks/" + markId).status == 404);
    CHECK(engine->marks().size() == 1);
    CHECK(call(*engine, "DELETE", "/api/v2/marks").status == 200);
    CHECK(call(*engine, "GET", "/api/v2/state", {}, "c=marks").body.find("\"marks\":[]") != std::string::npos);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("an idle playlist plays when set on an idle channel, at a clip's end and on stop, and loops; a looped playlist starts again")
{
    auto const dir = freshDir("mxl-replay-idle");
    auto engine = recordedEngine(dir, 20);
    auto const clipFrom = [&](int in, int out) {
        engine->setPosition(1, frameTime(in));
        engine->markIn(1);
        engine->setPosition(1, frameTime(out));
        engine->markOut(1);
        std::string error;
        return engine->createClip(1, "", false, false, error);
    };
    auto const shot = clipFrom(0, 4);
    auto const idleA = clipFrom(10, 12);
    auto const idleB = clipFrom(15, 17);
    // Hard cuts (audio_frames 0): the 2-frame clips would vanish in the default 2-frame audio overlap.
    auto const idle = engine->createPlaylist("idle", {PlaylistEntry{idleA, 1, EndAction::Freeze, false, Transition::Cut, 0, 0}, PlaylistEntry{idleB, 1, EndAction::Black, true, Transition::Cut, 0, 0}});
    auto const has = [&](std::string const& text) { return engine->statusJson().find(text) != std::string::npos; };

    // The countdowns of a clip: 4 frames to OUT at 100 %, 8 at 50 %; no playlist.
    playClip(*engine, 1, shot);
    CHECK(has("\"clip_remaining_ns\":80000000"));
    CHECK(has("\"playlist_remaining_ns\":null"));
    engine->setSpeed(1, 0.5);
    CHECK(has("\"clip_remaining_ns\":160000000"));
    engine->live(1);
    CHECK(has("\"clip_remaining_ns\":null"));

    // Without an idle playlist, stop ends the shot where it stands.
    playClip(*engine, 1, shot);
    engine->setSpeed(1, 1);
    (void)engine->render(1, 0);
    engine->stop(1);
    CHECK(has("\"shot\":\"ended\""));
    CHECK(has("\"playing\":false"));

    // Set: it plays at once.
    CHECK(call(*engine, "POST", "/api/v2/channels/1/idle-playlist", "{\"playlist_id\":\"playlist-404\"}").status == 404);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/idle-playlist", "{}").status == 400);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/idle-playlist", "{\"playlist_id\":\"" + idle + "\"}").status == 200);
    CHECK(has("\"idle_playlist\":\"" + idle + "\""));
    CHECK(has("\"idle\":true"));
    CHECK(has("\"playlist\":\"" + idle + "\""));
    CHECK(has("\"clip\":\"" + idleA + "\""));
    // The idle playlist plays every entry on (the end actions and auto-advance do not stop it) and loops.
    CHECK(has("\"playlist_remaining_ns\":80000000"));
    std::vector<std::string> seen;
    for (int i = 0; i < 12; ++i)
    {
        (void)engine->render(1, 0);
        auto const status = engine->statusJson();
        CHECK(status.find("\"playing\":true") != std::string::npos);
        CHECK(status.find("\"black\":false") != std::string::npos);
        auto const clip = status.find("\"clip\":\"" + idleA + "\"") != std::string::npos ? idleA : idleB;
        if (seen.empty() || seen.back() != clip)
        {
            seen.push_back(clip);
        }
    }
    CHECK(seen.size() >= 4);
    CHECK(seen[0] == idleA);
    CHECK(seen[1] == idleB);
    CHECK(seen[2] == idleA);

    // A clip played on the channel: the idle playlist plays again at its end.
    playClip(*engine, 1, shot);
    CHECK(has("\"idle\":false"));
    for (int i = 0; i < 6; ++i)
    {
        (void)engine->render(1, 0);
    }
    CHECK(has("\"idle\":true"));
    CHECK(has("\"shot_id\":\"" + idle + "\""));
    // Stopped: the idle playlist plays.
    CHECK(click(*engine, 1, shot) == ShotState::Cued);
    CHECK(has("\"idle\":false"));
    CHECK(call(*engine, "POST", "/api/v2/channels/1/transport", "{\"command\":\"stop\"}").status == 200);
    CHECK(has("\"idle\":true"));
    CHECK(has("\"playing\":true"));
    // Live leaves it, a transport stop starts it again.
    CHECK(call(*engine, "POST", "/api/v2/channels/1/transport", "{\"command\":\"live\"}").status == 200);
    CHECK(has("\"idle\":false"));
    CHECK(call(*engine, "POST", "/api/v2/channels/1/transport", "{\"command\":\"stop\"}").status == 200);
    CHECK(has("\"idle\":true"));
    // Kept in the state directory and the export.
    CHECK(engine->exportConfigJson().find("\"CH1_IDLE_PLAYLIST\":\"" + idle + "\"") != std::string::npos);

    // Set on a scrubbed channel (marking a clip) it is armed too.
    CHECK(call(*engine, "POST", "/api/v2/channels/1/idle-playlist", "{\"playlist_id\":\"\"}").status == 200);
    engine->live(1);
    engine->setPosition(1, frameTime(5));
    CHECK(call(*engine, "POST", "/api/v2/channels/1/idle-playlist", "{\"playlist_id\":\"" + idle + "\"}").status == 200);
    CHECK(has("\"idle\":false"));
    // Set on a live channel it is armed: live stays, the end of the next clip starts it.
    engine->live(1);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/idle-playlist", "{\"playlist_id\":\"" + idle + "\"}").status == 200);
    CHECK(has("\"idle\":false"));
    CHECK(has("\"live\":true"));
    playClip(*engine, 1, shot);
    for (int i = 0; i < 6; ++i)
    {
        (void)engine->render(1, 0);
    }
    CHECK(has("\"idle\":true"));

    // A looped playlist starts again at its first entry; its playlist countdown is the end of the pass.
    auto const looped = engine->createPlaylist("looped", {PlaylistEntry{idleA, 1, EndAction::Next, true, Transition::Cut, 0, 0}, PlaylistEntry{idleB, 1, EndAction::Next, true, Transition::Cut, 0, 0}});
    auto const body = call(*engine, "PATCH", "/api/v2/playlists/" + looped, "{\"loop\":true}");
    CHECK(body.status == 200);
    CHECK(call(*engine, "GET", "/api/v2/state/playlists/" + looped).body.find("\"loop\":true") != std::string::npos);
    CHECK(call(*engine, "PATCH", "/api/v2/playlists/" + looped, "{\"loop\":\"yes\"}").status == 400);
    // Its entries' clips, exactly and in order.
    std::vector<std::string> clipIds;
    for (auto const& entry : replay::test::parsedJson(call(*engine, "GET", "/api/v2/state/playlists/" + looped).body).get("entity")->get("entries")->items)
    {
        clipIds.push_back(entry.get("clip_id")->text);
    }
    CHECK(clipIds == std::vector<std::string>{idleA, idleB});
    engine->playPlaylist(1, looped);
    CHECK(has("\"playlist_loop\":true"));
    CHECK(has("\"playlist_remaining_ns\":80000000"));
    for (int i = 0; i < 5; ++i)
    {
        (void)engine->render(1, 0);
    }
    CHECK(has("\"playlist\":\"" + looped + "\""));
    CHECK(has("\"playlist_index\":0"));
    CHECK(has("\"idle\":false"));
    CHECK(engine->exportConfigJson().find("\"loop\":true") != std::string::npos);

    // Deleting the idle playlist clears it; a stop then ends the shot.
    CHECK(engine->deletePlaylist(idle));
    CHECK(has("\"idle_playlist\":\"\""));
    CHECK(engine->exportConfigJson().find("CH1_IDLE_PLAYLIST") == std::string::npos);
    // Cleared with "": the channel keeps playing what it plays.
    // Set on a playing channel it is armed: the channel plays on, a stop starts it.
    CHECK(call(*engine, "POST", "/api/v2/channels/1/idle-playlist", "{\"playlist_id\":\"" + looped + "\"}").status == 200);
    CHECK(has("\"idle_playlist\":\"" + looped + "\""));
    CHECK(has("\"idle\":false"));
    CHECK(has("\"playing\":true"));
    engine->stop(1);
    CHECK(has("\"idle\":true"));
    CHECK(call(*engine, "POST", "/api/v2/channels/1/idle-playlist", "{\"playlist_id\":\"\"}").status == 200);
    CHECK(has("\"idle\":false"));
    CHECK(has("\"playing\":true"));
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("a looped playlist wraps at its last entry's freeze or black; return-to-live still wins")
{
    auto const dir = freshDir("mxl-replay-loopwrap");
    auto engine = recordedEngine(dir, 20);
    auto const clipFrom = [&](int in, int out) {
        engine->setPosition(1, frameTime(in));
        engine->markIn(1);
        engine->setPosition(1, frameTime(out));
        engine->markOut(1);
        std::string error;
        return engine->createClip(1, "", false, false, error);
    };
    auto const a = clipFrom(10, 12);
    auto const b = clipFrom(15, 17);
    auto const has = [&](std::string const& text) { return engine->statusJson().find(text) != std::string::npos; };

    // Last entry ends on freeze, without auto-advance: with loop on, the list wraps and plays on.
    auto const wrapped = engine->createPlaylist("wrapped", {PlaylistEntry{a, 1, EndAction::Next, true, Transition::Cut, 0, 0}, PlaylistEntry{b, 1, EndAction::Freeze, false, Transition::Cut, 0, 0}});
    CHECK(call(*engine, "PATCH", "/api/v2/playlists/" + wrapped, "{\"loop\":true}").status == 200);
    engine->playPlaylist(1, wrapped);
    for (int i = 0; i < 5; ++i)
    {
        (void)engine->render(1, 0);
    }
    CHECK(has("\"playlist_index\":0"));
    CHECK(has("\"playing\":true"));

    // Without loop the same list stops on the freeze (post-roll off; with it on it plays on, the playlist let go).
    CHECK(call(*engine, "PATCH", "/api/v2/playlists/" + wrapped, "{\"loop\":false}").status == 200);
    REQUIRE(call(*engine, "PATCH", "/api/v2/clips/" + b, "{\"post_roll\":false}").status == 200);
    engine->playPlaylist(1, wrapped);
    for (int i = 0; i < 5; ++i)
    {
        (void)engine->render(1, 0);
    }
    CHECK(has("\"playlist_index\":1"));
    CHECK(has("\"playing\":false"));

    // An explicit return-to-live on the last entry still goes live with loop on.
    auto const toLive = engine->createPlaylist("to-live", {PlaylistEntry{a, 1, EndAction::Next, true, Transition::Cut, 0, 0}, PlaylistEntry{b, 1, EndAction::ReturnToLive, false, Transition::Cut, 0, 0}});
    CHECK(call(*engine, "PATCH", "/api/v2/playlists/" + toLive, "{\"loop\":true}").status == 200);
    engine->playPlaylist(1, toLive);
    for (int i = 0; i < 5; ++i)
    {
        (void)engine->render(1, 0);
    }
    CHECK(has("\"live\":true"));
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("a channel with an idle playlist starts with it")
{
    auto const dir = freshDir("mxl-replay-idle-start");
    std::string idle;
    {
        auto engine = recordedEngine(dir, 12);
        engine->setPosition(1, frameTime(2));
        engine->markIn(1);
        engine->setPosition(1, frameTime(6));
        engine->markOut(1);
        std::string error;
        auto const clip = engine->createClip(1, "", false, false, error);
        idle = engine->createPlaylist("idle", {PlaylistEntry{clip, 1, EndAction::Next, true}});
        REQUIRE(engine->setIdlePlaylist(1, idle, error));
    }
    auto const loaded = loadConfig({{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
                                       {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()},
                                       {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}},
        {}, readConfigFile((dir / "state" / "config.json").string()));
    CHECK(loaded.config.channelList[0].idlePlaylist == idle);
    {
        Engine engine(loaded.config, loaded.flat);
        engine.openBuffer();
        auto const status = engine.statusJson();
        CHECK(status.find("\"idle\":true") != std::string::npos);
        CHECK(status.find("\"live\":false") != std::string::npos);
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("return to live at the end of an upload follows a camera")
{
    auto const dir = freshDir("mxl-replay-upload-live");
    auto engine = recordedEngine(dir, 6);
    Frame10 still;
    still.allocate(64, 32);
    still.fill(700, 512, 512);
    auto const jpeg = encodeJpeg422(still, 90);
    std::string error;
    auto const id = engine->upload(jpeg.data(), jpeg.size(), "still", error);
    REQUIRE_FALSE(id.empty());
    REQUIRE(call(*engine, "PATCH", "/api/v2/clips/" + id, "{\"end\":\"return-to-live\"}").status == 200);
    playClip(*engine, 1, id);
    (void)engine->render(1, frameTime(8));
    CHECK(engine->render(1, frameTime(9)).camera == 1);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("preview decode is scaled down by libjpeg")
{
    Frame10 frame;
    frame.allocate(64, 32);
    frame.fill(500, 512, 512);
    auto const jpeg = encodeJpeg422(frame, 90);
    Frame10 small;
    REQUIRE(decodeJpegPreview(jpeg.data(), jpeg.size(), 16, small));
    CHECK(small.width == 16);
    CHECK(small.height == 8);
    CHECK(std::abs(static_cast<int>(small.y[0]) - 500) < 16);
    REQUIRE(decodeJpegPreview(jpeg.data(), jpeg.size(), 64, small));
    CHECK(small.width == 64);
}

TEST_CASE("an upgrade no one takes is refused with 500, no 101 (the server keeps no WebSocket of its own); the server goes on")
{
    HttpServer server;
    server.start(0, [](HttpRequest const& request) {
        HttpResponse response;
        response.websocket = request.path == "/ws";
        return response;
    });
    int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);
    int const small = 4096;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(server.port()));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    std::string const upgrade = "GET /ws HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    REQUIRE(::send(fd, upgrade.data(), upgrade.size(), 0) == static_cast<ssize_t>(upgrade.size()));
    char answer[256];
    auto const n = ::recv(fd, answer, sizeof(answer), 0);
    REQUIRE(n > 0);
    CHECK(std::string(answer, static_cast<std::size_t>(n)).rfind("HTTP/1.1 500", 0) == 0);
    CHECK(httpGetStatus("127.0.0.1", server.port(), "/", 1000) == 200);
    ::close(fd);
    server.stop();
}

TEST_CASE("the recorder's route state never overwrites an IS-05 activation that came in between")
{
    auto const dir = freshDir("mxl-replay-route-cas");
    auto engine = recordedEngine(dir, 2);
    Route const first{true, "domain-a", "flow-a", "sender-a", "waiting"};
    engine->setRoute(1, 1, true, first);
    // The recorder read `first` and reports it running.
    CHECK(engine->setRouteState(1, 1, true, first, "running"));
    CHECK(engine->route(1, 1, true).state == "running");
    // An activation to another sender lands; the recorder's late report for the old route is refused.
    engine->setRoute(1, 1, true, Route{true, "domain-a", "flow-b", "sender-b", "waiting"});
    CHECK_FALSE(engine->setRouteState(1, 1, true, first, "running"));
    auto const now = engine->route(1, 1, true);
    CHECK(now.flowId == "flow-b");
    CHECK(now.senderId == "sender-b");
    CHECK(now.state == "waiting");
    // A disable is not undone either.
    engine->setRoute(1, 1, true, Route{false, "domain-a", "flow-b", "sender-b", "waiting"});
    CHECK_FALSE(engine->setRouteState(1, 1, true, Route{true, "domain-a", "flow-b", "sender-b", ""}, "running"));
    CHECK_FALSE(engine->route(1, 1, true).active);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("a clip rendered ahead steps through its frames at real-time speeds")
{
    // Rendered at 25 %: 4 stored frames per real frame. 100 % plays it as it happened, 25 % every rendered frame.
    replay::Scheduler s;
    s.framePeriodNs = 20'000'000;
    s.rate = 4.0;
    s.playing = true;
    s.setTargetSpeed(1.0, 0);
    s.step();
    CHECK(s.positionNs == 80'000'000);
    s.setTargetSpeed(0.25, 0);
    s.step();
    CHECK(s.positionNs == 100'000'000);
    s.scrubFrames(1);
    CHECK(s.positionNs == 180'000'000);
    s.rate = 1.0;
    s.scrubFrames(-1);
    CHECK(s.positionNs == 160'000'000);
}

TEST_CASE("a clip's motion and audio apply while it is on the channel, the channel keeps its own")
{
    auto const dir = freshDir("mxl-replay-clip-modes");
    auto engine = recordedEngine(dir, 12);
    REQUIRE(call(*engine, "POST", "/api/v2/channels/1/mode", R"({"motion":"blend","audio":"stretch"})").status == 200);
    engine->setPosition(1, frameTime(2));
    engine->markIn(1);
    engine->setPosition(1, frameTime(6));
    engine->markOut(1);
    auto const created = call(*engine, "POST", "/api/v2/clips", R"({"channel":1,"name":"goal"})");
    REQUIRE(created.status == 201);
    auto const id = idOf(created.body);
    // A new clip has no modes of its own: it plays with its channel's.
    CHECK(engine->clip(id).motion.empty());
    CHECK(engine->clip(id).audio.empty());
    playClip(*engine, 1, id);
    auto status = engine->statusJson();
    CHECK(status.find(R"("motion":"blend")") != std::string::npos);
    CHECK(status.find(R"("audio":"stretch")") != std::string::npos);
    engine->live(1);

    // Its own modes apply while it is on the channel; the channel's stay, and come back when it leaves the clip.
    REQUIRE(call(*engine, "PATCH", "/api/v2/clips/" + id, R"({"motion":"interpolate","audio":"mute"})").status == 200);
    playClip(*engine, 1, id);
    status = engine->statusJson();
    CHECK(status.find(R"("motion":"interpolate")") != std::string::npos);
    CHECK(status.find(R"("audio":"mute")") != std::string::npos);
    CHECK(status.find(R"("channel_motion":"blend")") != std::string::npos);
    CHECK(status.find(R"("channel_audio":"stretch")") != std::string::npos);
    CHECK(engine->config().channelList[0].motion == MotionMode::Blend);
    CHECK(engine->config().channelList[0].audio == AudioMode::Stretch);
    engine->live(1);
    status = engine->statusJson();
    CHECK(status.find(R"("motion":"blend")") != std::string::npos);
    CHECK(status.find(R"("audio":"stretch")") != std::string::npos);

    // A mode set on the channel while the clip is on it applies at once.
    playClip(*engine, 1, id);
    REQUIRE(call(*engine, "POST", "/api/v2/channels/1/mode", R"({"motion":"repeat"})").status == 200);
    status = engine->statusJson();
    CHECK(status.find(R"("motion":"repeat")") != std::string::npos);
    CHECK(status.find(R"("audio":"mute")") != std::string::npos);
    engine->live(1);

    // Empty: back to the channel's.
    CHECK(call(*engine, "PATCH", "/api/v2/clips/" + id, R"({"motion":"","audio":""})").status == 200);
    CHECK(engine->clip(id).motion.empty());
    CHECK(engine->clip(id).audio.empty());
    CHECK(call(*engine, "PATCH", "/api/v2/clips/" + id, R"({"motion":"warp"})").status == 400);
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("post-roll: at a freeze a clip plays on through the recording, let go; off, black, loop, next, live, a wrap and the idle playlist keep their end")
{
    auto const dir = freshDir("mxl-replay-post-roll");
    auto engine = recordedEngine(dir, 60);
    auto const clipFrom = [&](int in, int out) {
        engine->setPosition(1, frameTime(in));
        engine->markIn(1);
        engine->setPosition(1, frameTime(out));
        engine->markOut(1);
        std::string error;
        auto id = engine->createClip(1, "", false, false, error);
        REQUIRE(error.empty());
        return id;
    };
    auto const field = [](std::string const& body, std::string const& key) {
        auto const at = body.find("\"" + key + "\":") + key.size() + 3;
        return body.substr(at, body.find_first_of(",}", at) - at);
    };
    auto const status = [&](std::string const& key) { return field(engine->statusJson(), key); };
    // The positions of `grains` rendered grains.
    auto const render = [&](int grains) {
        std::vector<std::uint64_t> positions;
        for (int i = 0; i < grains; ++i)
        {
            positions.push_back(engine->render(1, 0).positionNs);
        }
        return positions;
    };
    auto const a = clipFrom(5, 10);
    auto const b = clipFrom(20, 24);
    CHECK(engine->clip(a).postRoll);

    SUBCASE("on: past OUT at the same speed, the clip, IN and OUT let go, still playing")
    {
        playClip(*engine, 1, a);
        auto const positions = render(12);
        // One frame a grain, straight through OUT: no stall.
        for (std::size_t i = 1; i < positions.size(); ++i)
        {
            CHECK(positions[i] - positions[i - 1] == 20000000ull);
        }
        CHECK(positions.back() > frameTime(12));
        CHECK(status("clip") == "\"\"");
        CHECK(status("has_in") == "false");
        CHECK(status("has_out") == "false");
        CHECK(status("shot") == "\"playing\"");
        CHECK(status("playing") == "true");
        CHECK(status("clip_remaining_ns") == "null");
        // At half speed too: it keeps the speed.
        playClip(*engine, 1, a);
        engine->setSpeed(1, 0.5);
        render(30);
        CHECK(status("clip") == "\"\"");
        CHECK(status("target_speed") == "0.5");
        CHECK(status("playing") == "true");
        // A pause holds where it is, as on any other position.
        engine->pause(1);
        auto const held = render(1).back();
        CHECK(render(3).back() == held);
    }
    SUBCASE("off: the clip freezes at OUT as before")
    {
        REQUIRE(call(*engine, "PATCH", "/api/v2/clips/" + a, "{\"post_roll\":false}").status == 200);
        CHECK_FALSE(engine->clip(a).postRoll);
        playClip(*engine, 1, a);
        CHECK(render(12).back() == frameTime(10));
        CHECK(status("clip") == "\"" + a + "\"");
        CHECK(status("shot") == "\"ended\"");
        CHECK(status("playing") == "false");
        CHECK(status("has_out") == "true");
    }
    SUBCASE("black, loop and return-to-live keep their end")
    {
        for (auto const end : {"black", "loop", "return-to-live"})
        {
            REQUIRE(call(*engine, "PATCH", "/api/v2/clips/" + a, std::string("{\"end\":\"") + end + "\"}").status == 200);
            playClip(*engine, 1, a);
            auto const last = render(9).back();
            if (std::string(end) == "return-to-live")
            {
                CHECK(status("live") == "true");
            }
            else
            {
                CHECK(status("clip") == "\"" + a + "\"");
                CHECK(last <= frameTime(10));
                CHECK(status("black") == (std::string(end) == "black" ? "true" : "false"));
            }
            engine->live(1);
        }
    }
    SUBCASE("a playlist: a next entry played or cued, a looped playlist's wrap; its last entry's freeze post-rolls")
    {
        auto const played = engine->createPlaylist("played", {PlaylistEntry{a, 1, EndAction::Next, true}, PlaylistEntry{b, 1, EndAction::Freeze, true}});
        engine->playPlaylist(1, played);
        render(5);
        CHECK(status("clip") == "\"" + b + "\"");
        CHECK(status("playing") == "true");
        // b is the last entry and ends on freeze: it plays on, the playlist let go.
        render(8);
        CHECK(status("playlist") == "\"\"");
        CHECK(status("clip") == "\"" + std::string{} + "\"");
        CHECK(status("playing") == "true");
        CHECK(status("playlist_remaining_ns") == "null");

        auto const cued = engine->createPlaylist("cued", {PlaylistEntry{a, 1, EndAction::Next, false}, PlaylistEntry{b, 1, EndAction::Freeze, true}});
        engine->playPlaylist(1, cued);
        render(10);
        CHECK(status("clip") == "\"" + b + "\"");
        CHECK(status("shot") == "\"cued\"");

        auto const looped = engine->createPlaylist("looped", {PlaylistEntry{a, 1, EndAction::Next, true}, PlaylistEntry{b, 1, EndAction::Freeze, false}});
        REQUIRE(call(*engine, "PATCH", "/api/v2/playlists/" + looped, "{\"loop\":true}").status == 200);
        engine->playPlaylist(1, looped);
        // Several passes: it never lets go.
        for (int i = 0; i < 30; ++i)
        {
            render(1);
            CHECK(status("playlist") == "\"" + looped + "\"");
            CHECK(status("playing") == "true");
        }
    }
    SUBCASE("the idle playlist plays at a freeze, and its entries play on")
    {
        auto const idle = engine->createPlaylist("idle", {PlaylistEntry{b}});
        playClip(*engine, 1, a);
        std::string error;
        REQUIRE(engine->setIdlePlaylist(1, idle, error));
        render(10);
        CHECK(status("idle") == "true");
        CHECK(status("clip") == "\"" + b + "\"");
        render(30);
        CHECK(status("idle") == "true");
        CHECK(status("playlist") == "\"" + idle + "\"");
    }
    SUBCASE("no recording after OUT: an upload, and an OUT on the newest frame, freeze")
    {
        auto const newest = clipFrom(55, 59);
        CHECK(engine->clip(newest).postRoll);
        playClip(*engine, 1, newest);
        CHECK(render(10).back() == frameTime(59));
        CHECK(status("clip") == "\"" + newest + "\"");
        CHECK(status("shot") == "\"ended\"");

        Frame10 still;
        still.allocate(64, 32);
        still.fill(700, 512, 512);
        auto const jpeg = encodeJpeg422(still, 90);
        std::string error;
        auto const upload = engine->upload(jpeg.data(), jpeg.size(), "still", error);
        REQUIRE_FALSE(upload.empty());
        CHECK(engine->clip(upload).postRoll);
        playClip(*engine, 1, upload);
        render(5);
        CHECK(status("clip") == "\"" + upload + "\"");
        CHECK(status("shot") == "\"ended\"");
        CHECK(status("playing") == "false");
    }
    engine.reset();
    std::filesystem::remove_all(dir);
}

TEST_CASE("post_roll in the clip API, the config export and an old catalog; clear-in and clear-out clear one mark")
{
    using namespace replay::test;
    auto const dir = freshDir("mxl-replay-post-roll-api");
    auto engine = recordedEngine(dir, 20);
    engine->setPosition(1, frameTime(2));
    engine->markIn(1);
    engine->setPosition(1, frameTime(6));
    engine->markOut(1);
    auto const on = call(*engine, "POST", "/api/v2/clips", R"({"channel":1,"keep_marks":true})");
    REQUIRE(on.status == 201);
    auto const onId = member(on);
    CHECK(text(entity(*engine, Engine::kSyncClips, onId), "post_roll") == "true");
    auto const off = call(*engine, "POST", "/api/v2/clips", R"({"channel":1,"post_roll":false,"keep_marks":true})");
    REQUIRE(off.status == 201);
    auto const offId = member(off);
    CHECK_FALSE(engine->clip(offId).postRoll);
    CHECK(call(*engine, "POST", "/api/v2/clips", R"({"channel":1,"post_roll":"yes"})").status == 400);
    // A change is a batch; a refused one makes none.
    auto const before = engine->syncStore().rev();
    REQUIRE(call(*engine, "PATCH", "/api/v2/clips/" + onId, "{\"post_roll\":false}").status == 200);
    CHECK(engine->syncStore().rev() > before);
    auto const after = engine->syncStore().rev();
    CHECK(call(*engine, "PATCH", "/api/v2/clips/" + onId, "{\"post_roll\":3}").status == 400);
    CHECK(engine->syncStore().rev() == after);
    CHECK(call(*engine, "PATCH", "/api/v2/clips/" + offId, R"({"post_roll":"no"})").status == 400);
    CHECK(call(*engine, "GET", "/api/v2/state/clips/clip-999").status == 404);
    CHECK(call(*engine, "PATCH", "/api/v2/clips/" + onId, R"({"post_roll":false})").status == 200);
    CHECK(text(entity(*engine, Engine::kSyncClips, onId), "post_roll") == "false");
    // A copy keeps the flag.
    auto const copy = call(*engine, "POST", "/api/v2/clips/" + offId + "/copy", "{}");
    REQUIRE(copy.status == 201);
    CHECK_FALSE(engine->clip(member(copy)).postRoll);

    // The config export keeps it; an import without the field turns it on.
    auto const exported = engine->exportConfigJson();
    CHECK(exported.find("\"post_roll\":false") != std::string::npos);
    CHECK(engine->importConfigJson("{\"clips\":[{\"id\":\"c8\",\"camera\":1,\"in_ns\":" + std::to_string(frameTime(1)) + ",\"out_ns\":" + std::to_string(frameTime(3)) +
                                   ",\"post_roll\":false},{\"id\":\"c9\",\"camera\":1,\"in_ns\":" + std::to_string(frameTime(1)) + ",\"out_ns\":" +
                                   std::to_string(frameTime(3)) + "}]}")
              .ok);
    CHECK_FALSE(engine->clip("c8").postRoll);
    CHECK(engine->clip("c9").postRoll);

    // clear-in and clear-out clear only their mark; the clip on the channel stays.
    REQUIRE(click(*engine, 1, onId) == ShotState::Cued);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/marks", R"({"which":"clear-in"})").status == 200);
    auto state = channel(*engine, 1);
    CHECK(text(state, "has_in") == "false");
    CHECK(text(state, "has_out") == "true");
    CHECK(text(state, "clip") == onId);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/marks", R"({"which":"clear-out"})").status == 200);
    state = channel(*engine, 1);
    CHECK(text(state, "has_out") == "false");
    CHECK(text(state, "clip") == onId);
    CHECK(text(state, "shot") == "cued");
    auto const bad = call(*engine, "POST", "/api/v2/channels/1/marks", R"({"which":"clear"})");
    CHECK(bad.status == 400);
    CHECK(bad.body.find("clear-in, clear-out") != std::string::npos);
    // On a live channel they clear the mark and nothing else.
    engine->live(1);
    engine->markIn(1);
    CHECK(call(*engine, "POST", "/api/v2/channels/1/marks", R"({"which":"clear-in"})").status == 200);
    state = channel(*engine, 1);
    CHECK(text(state, "has_in") == "false");
    CHECK(text(state, "live") == "true");
    engine.reset();

    // A catalog from before post-roll: its clips get it on.
    auto const path = dir / "old.sqlite";
    {
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open(path.string().c_str(), &db) == SQLITE_OK);
        CHECK(sqlite3_exec(db,
                  "CREATE TABLE clips (id TEXT PRIMARY KEY, name TEXT, camera INTEGER, in_ns INTEGER, out_ns INTEGER, speed REAL, motion TEXT, audio TEXT,"
                  " colour TEXT, tags TEXT, end_action TEXT, group_id TEXT, library INTEGER);"
                  "INSERT INTO clips VALUES ('c1','old',1,10,20,1,'','','#fff','','freeze','',0);",
                  nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(db);
    }
    Catalog catalog;
    catalog.open(path.string());
    CHECK(catalog.clip("c1").postRoll);
    auto clip = catalog.clip("c1");
    clip.postRoll = false;
    catalog.upsertClip(clip);
    CHECK_FALSE(catalog.clip("c1").postRoll);
    catalog.close();
    std::filesystem::remove_all(dir);
}
