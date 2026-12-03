#pragma once

// Local render and export jobs next to the live work (docs/plans/remote-workers.md §9.2 and §9.4): the on-air
// policy, the pacing of a throttled job and the lower CPU and I/O priority of the job threads. Pure, except
// lowerJobPriority.

#include <cstdint>
#include <string>
#include <vector>

namespace replay
{
// REPLAY_JOBS_ON_AIR: what local renders and exports do while a channel plays a clip or a playlist.
enum class JobsOnAir
{
    Run,      // as fast as they go
    Throttle, // renders paced to REPLAY_RENDER_MAX_FPS, exports to real time (the default)
    Pause     // they wait (the RIFE helper stopped with SIGSTOP)
};

[[nodiscard]] char const* jobsOnAirName(JobsOnAir policy);
[[nodiscard]] JobsOnAir parseJobsOnAir(std::string const& text, bool* ok = nullptr);

// What one channel does, for the decision.
struct ChannelActivity
{
    bool live = true;
    bool playing = false;
    bool black = false;
    std::string clipId;
    std::string playlistId;
};

// True when the channel is on air with recorded material: it plays a clip or a playlist (not live, not stopped,
// paused, cued or ended, not black).
[[nodiscard]] bool playsClip(ChannelActivity const& channel);

// What a job does now: run freely, run paced, or wait.
enum class JobHold
{
    None,
    Throttle,
    Pause
};

// The decision for a job: the policy while any channel plays a clip or a playlist, else None. A channel that plays
// `ownClipId` (a render's result clip, which plays while it renders) does not count, so a render is not slowed by
// its own playout. Empty `ownClipId`: every playing channel counts.
[[nodiscard]] JobHold onAirHold(JobsOnAir policy, std::vector<ChannelActivity> const& channels, std::string const& ownClipId = {});

// Paces a job to `fps` units a second (fps <= 0: no pacing). Before each unit, `next(now)` says how long to wait
// before it starts (the first unit after a start or a reset goes at once). Time not used (a slow unit) is banked up to `maxBankSeconds`, so a job that was slower for a
// moment catches up a little but never bursts. `reset()` starts again (when the hold changes).
class JobPacer
{
public:
    explicit JobPacer(double fps = 0, double maxBankSeconds = 0.5);
    void setFps(double fps);
    [[nodiscard]] double fps() const { return fps_; }
    // A unit wants to start at `nowSeconds` (any monotonic clock): the seconds to wait first (0: go on).
    [[nodiscard]] double next(double nowSeconds);
    void reset();

private:
    double fps_ = 0;
    double maxBank_ = 0.5;
    bool started_ = false;
    double due_ = 0; // when the next unit may start
};

// Lowers the calling thread to nice 10 and I/O priority best-effort 7, so it loses to the recorder, the playout and
// the previews under contention. `what` names the thread in the log. A failure is logged once per process and
// otherwise ignored.
void lowerJobPriority(char const* what);
// The same for the calling process right after fork(), before exec: async-signal-safe, failures ignored.
void lowerChildPriority() noexcept;
} // namespace replay
