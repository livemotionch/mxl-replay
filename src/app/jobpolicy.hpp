#pragma once

// Local render and export jobs next to the live work (docs/plans/remote-workers.md §9.2 and §9.4): the on-air
// policy, the pacing of a throttled job and the lower CPU and I/O priority of the job threads. Pure, except
// lowerJobPriority.

#include "worker/protocol.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace replay
{
// REPLAY_JOBS_ON_AIR: what local renders and exports do while a channel plays a clip or a playlist.
enum class JobsOnAir
{
    Run,      // as fast as they go
    Throttle, // renders paced to REPLAY_RENDER_MAX_FPS, exports to real time (the default)
    Pause     // they wait (the RIFE helper held between pictures with its "pause" command)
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

// ------------------------------------------------------------------------------- render and export workers
// docs/plans/remote-workers.md §3 and §6.3, docs/worker-protocol.md.

// REPLAY_LOCAL_JOBS: whether a job runs here when no worker can take it.
enum class LocalJobs
{
    Fallback, // run it here (the default)
    Never     // keep it queued; a render cut off on its worker fails
};
[[nodiscard]] char const* localJobsName(LocalJobs mode);
[[nodiscard]] LocalJobs parseLocalJobs(std::string const& text, bool* ok = nullptr);

// One entry of REPLAY_WORKERS (`name=url` or `name=url#token`).
struct WorkerEndpoint
{
    std::string name;
    std::string url;
    // This worker's bearer token (a secret); empty: REPLAY_WORKER_TOKEN.
    std::string token;
    bool operator==(WorkerEndpoint const&) const = default;
};
// "name=url,name=url#token" (empty: none). A name is 1–64 of A–Z a–z 0–9 _ -, unique, not "auto" or "local"; a URL is
// http://host[:port][/path]; a token (after `#`, optional) is 1–4096 printable characters without spaces, commas or
// `#`. False and `error` otherwise; no error names a token.
[[nodiscard]] bool parseWorkerList(std::string const& text, std::vector<WorkerEndpoint>& out, std::string& error);
// REPLAY_WORKER_TOKENS: "name:token,name:token" (commas or lines; # starts a comment line) → name → token. A name is
// a worker name, a token 1–4096 printable characters without spaces, commas or #. Empty: none. No error names a token.
[[nodiscard]] bool parseWorkerTokenList(std::string const& text, std::map<std::string, std::string>& out, std::string& error);
// The workers with their tokens: an entry's own #token, else its name's in `byName`, else `shared` (may be empty).
[[nodiscard]] std::vector<WorkerEndpoint> withWorkerTokens(std::vector<WorkerEndpoint> workers, std::map<std::string, std::string> const& byName,
    std::string const& shared);
// REPLAY_WORKERS_FILE's text: entries as REPLAY_WORKERS, separated by commas or lines; empty lines and lines that
// start with # are left out. Empty: none.
[[nodiscard]] bool parseWorkerFile(std::string const& text, std::vector<WorkerEndpoint>& out, std::string& error);
// A REPLAY_WORKERS value without its tokens (each entry's `#…` cut), for exports and logs. Also for a value that
// does not parse.
[[nodiscard]] std::string workerListWithoutTokens(std::string const& text);
// An imported REPLAY_WORKERS value (an export has no tokens): an entry without a token takes the token of the
// entry in `current` with the same name and URL, so importing a replay's own export keeps its workers paired.
[[nodiscard]] std::string keepWorkerTokens(std::string const& imported, std::string const& current);

// What the replay knows of one worker from its health poll.
struct WorkerHealth
{
    std::string name;
    std::string url;
    // ok, busy (no free render slot), unreachable (3 failed polls, or never answered), unauthorized (401),
    // incompatible (protocol major mismatch, or no rife).
    std::string state = "unreachable";
    bool polled = false;     // at least one poll finished
    std::string protocol;    // empty: unknown
    std::string version;
    std::string gpu;         // empty: none or unknown
    int queueRenders = 0;
    int queueExports = 0;
    std::uint64_t lastSeenNs = 0; // TAI of the last answer; 0: never
    std::string error;
    int failures = 0;        // polls without an answer in a row
    // What it offers, from its last answer: rife renders (assumed until a poll says otherwise), the export formats,
    // and whether an export slot is free (phase 2).
    bool offersRife = true;
    std::vector<std::string> formats;
    int exportSlots = 0;
    bool exportFree = false;
    [[nodiscard]] bool usable() const { return state == "ok" || state == "busy"; }
    // It can take a job of this kind (an export in `format`).
    [[nodiscard]] bool offers(worker::JobKind kind, std::string const& format) const;
};

// The state after one poll. `httpStatus` 0: no answer. `protocol`, `engines`, `formats` and `slotsFree` (a free
// render slot) from the answer's status (when it is 200). `failures` counts this poll; `previous` is the state
// before it. Incompatible: another protocol major, or neither rife nor an export format.
[[nodiscard]] std::string workerStateAfterPoll(int httpStatus, std::string const& protocol, std::vector<std::string> const& engines, bool accepting,
    bool slotsFree, int failures, std::string const& previous, bool everAnswered, std::vector<std::string> const& formats = {});

// Where a job runs, decided when it leaves the queue.
struct JobRoute
{
    enum class Kind
    {
        Local,
        Remote, // on `worker`
        Wait,   // stay queued and ask again
        Fail    // `reason`
    };
    Kind kind = Kind::Local;
    std::string worker;
    std::string reason;
};

// `where`: "auto", "local" or a worker's name (checked by the API). `workers`: the configured ones and their health;
// none configured routes everything here, as without workers. `exclude`: workers this job already gave up on.
// `localPossible`: the job can run here (a RIFE render needs the helper, the model and a GPU). `kind` and `format`:
// a render needs a worker offering rife; an export one listing `format` with export slots (ranked by a free export
// slot, then `queue.exports`).
//  - local: here, even with REPLAY_LOCAL_JOBS=never (the operator asked for it).
//  - a worker's name: that worker while it is usable; unauthorized or incompatible fails; otherwise as auto finds
//    no worker.
//  - auto: the usable worker with a free slot first, then the shortest queue, then the order of REPLAY_WORKERS.
//    None: here with fallback, else wait. A worker not polled yet makes the job wait for its first poll.
//  A named worker that answered but does not offer the kind (or format) fails the job.
[[nodiscard]] JobRoute routeJob(std::string const& where, std::vector<WorkerHealth> const& workers, LocalJobs localJobs, bool localPossible,
    std::vector<std::string> const& exclude = {}, worker::JobKind kind = worker::JobKind::Render, std::string const& format = {});
} // namespace replay
