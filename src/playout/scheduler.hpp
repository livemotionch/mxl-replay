#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace replay
{
enum class MotionMode
{
    Repeat,
    Blend,
    Interpolate
};

struct SourcePick
{
    // Exact means the wanted time lands on a real source frame (100% on a house-rate camera).
    enum class Kind
    {
        Exact,
        Repeat,
        Blend,
        Interpolate
    };
    Kind kind = Kind::Exact;
    std::int64_t frameA = 0;
    std::int64_t frameB = 0;
    double phase = 0;
    bool snapped = false;
};

struct Scheduler
{
    double speed = 1.0;
    double targetSpeed = 1.0;
    double speedFrom = 1.0;
    int rampFrames = 3;
    int rampLeft = 0;
    std::int64_t positionNs = 0;
    std::int64_t framePeriodNs = 20000000;
    bool playing = false;
    int camera = 1;
    // Stored frames per frame of real time: 1, or more for a clip rendered ahead in slow motion (a clip rendered at
    // 25 % holds 4 stored frames per real frame; `speed` stays the real-time speed the operator sets: 100 % plays it
    // as it happened, 25 % shows every rendered frame).
    double rate = 1.0;

    void setTargetSpeed(double speed, int ramp);
    // One output grain. Returns the instantaneous speed applied to this grain.
    double step();
    void scrubFrames(int frames);
    void scrubSeconds(double seconds);
};

// Events logged at most once per 10 s (resyncs, interpolation fallbacks).
struct LogLimit
{
    // Events not logged yet, and when the last line was logged (TAI ns).
    std::uint64_t unlogged = 0;
    std::uint64_t loggedNs = 0;

    // The events to log at `nowNs`: the first at once, then at most one line per 10 s with the count
    // since the last line. 0 when no line is due.
    std::uint64_t toLog(std::uint64_t nowNs);
};

// The output grid of a channel: one grain per house period, each rendered for its own time. It starts at
// the current grain; a channel more than two grains late (or ahead of the clock) continues at the current
// grain, a resync.
struct PlayoutGrid : LogLimit
{
    // Grains the output may run late and still catch up (each grain written, back to back) instead of jumping to
    // the current grain (REPLAY_OUTPUT_SLACK_GRAINS, default 2).
    std::uint64_t slack = 2;
    std::uint64_t next = 0;
    std::uint64_t resyncs = 0;
    // The grains the last resync jumped (negative: back).
    std::int64_t lastJump = 0;

    // The grain to render while the clock is in grain `current`; true in `resynced` when the grid jumped.
    std::uint64_t take(std::uint64_t current, bool& resynced);
};

// A source pair the next output grains interpolate: source frames A and B (as SourcePick) and the last of
// those grains that uses it (1 is the next grain).
struct PairAhead
{
    std::int64_t frameA = 0;
    std::int64_t frameB = 0;
    int last = 0;
};

// The pairs the next `grains` output grains interpolate, in the order they are first needed (SPECIFICATION.md
// §5.3). A copy of the scheduler steps as render steps it. A paused one shows its position until it plays, so
// that pair is needed by all of them; after the next grain it steps as if it played, so a play finds its
// first flows ready.
[[nodiscard]] std::vector<PairAhead> pairsAhead(Scheduler scheduler, double hfrFactor, double hfrSnap, int grains);

// The source frames the next `grains` output grains show that the current grain (`current`) does not, in the
// order they are needed: frame A, and frame B of a grain between two frames when `withB` (blend, interpolate).
// `scheduler` is the channel's after the current grain's step. A paused one shows the current frames on the
// next grain, then steps as if it played (as pairsAhead), so a play finds its first picture decoded. At most 8
// (SPECIFICATION.md §5.1, decoded ahead).
struct FramesAhead
{
    std::array<std::int64_t, 8> frames{};
    int count = 0;
};
[[nodiscard]] FramesAhead framesAhead(Scheduler scheduler, SourcePick const& current, double hfrFactor, double hfrSnap, MotionMode motion, bool withB,
    int grains);

// The flow cache key of a source pair: camera and the times of frames A and B.
[[nodiscard]] std::string flowKey(int camera, std::uint64_t taiA, std::uint64_t taiB);

// hfrFactor is flow_rate / house_rate (1 for a house-rate camera).
// hfrSnap is in source frames (default 0.1).
[[nodiscard]] SourcePick pickSource(std::int64_t positionNs, std::int64_t originNs, std::int64_t housePeriodNs, double hfrFactor, double hfrSnap,
    MotionMode requested);

[[nodiscard]] char const* motionName(MotionMode mode);
[[nodiscard]] MotionMode parseMotion(std::string const& text, bool* ok = nullptr);
} // namespace replay
