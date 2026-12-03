#include "app/jobpolicy.hpp"

#include "util/logging.hpp"

#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>

namespace replay
{
namespace
{
// linux/ioprio.h: the class in the top 3 bits of 16, the level below.
constexpr int kIoprioClassShift = 13;
constexpr int kIoprioClassBestEffort = 2;
constexpr int kIoprioWhoProcess = 1;
constexpr int kJobNice = 10;
constexpr int kJobIoLevel = 7;

int jobIoprio()
{
    return (kIoprioClassBestEffort << kIoprioClassShift) | kJobIoLevel;
}
} // namespace

char const* jobsOnAirName(JobsOnAir policy)
{
    switch (policy)
    {
    case JobsOnAir::Run:
        return "run";
    case JobsOnAir::Pause:
        return "pause";
    case JobsOnAir::Throttle:
        break;
    }
    return "throttle";
}

JobsOnAir parseJobsOnAir(std::string const& text, bool* ok)
{
    if (ok != nullptr)
    {
        *ok = true;
    }
    if (text == "run")
    {
        return JobsOnAir::Run;
    }
    if (text == "throttle")
    {
        return JobsOnAir::Throttle;
    }
    if (text == "pause")
    {
        return JobsOnAir::Pause;
    }
    if (ok != nullptr)
    {
        *ok = false;
    }
    return JobsOnAir::Throttle;
}

bool playsClip(ChannelActivity const& channel)
{
    return !channel.live && channel.playing && !channel.black && (!channel.clipId.empty() || !channel.playlistId.empty());
}

JobHold onAirHold(JobsOnAir policy, std::vector<ChannelActivity> const& channels, std::string const& ownClipId)
{
    if (policy == JobsOnAir::Run)
    {
        return JobHold::None;
    }
    bool const onAir = std::any_of(channels.begin(), channels.end(), [&](ChannelActivity const& channel) {
        return playsClip(channel) && (ownClipId.empty() || channel.clipId != ownClipId);
    });
    if (!onAir)
    {
        return JobHold::None;
    }
    return policy == JobsOnAir::Pause ? JobHold::Pause : JobHold::Throttle;
}

JobPacer::JobPacer(double fps, double maxBankSeconds)
    : fps_(fps)
    , maxBank_(std::max(0.0, maxBankSeconds))
{
}

void JobPacer::setFps(double fps)
{
    if (fps != fps_)
    {
        fps_ = fps;
        reset();
    }
}

void JobPacer::reset()
{
    started_ = false;
    due_ = 0;
}

double JobPacer::next(double nowSeconds)
{
    if (!(fps_ > 0))
    {
        return 0;
    }
    double const interval = 1.0 / fps_;
    if (!started_)
    {
        // The first unit after a (re)start goes at once and sets the clock.
        started_ = true;
        due_ = nowSeconds + interval;
        return 0;
    }
    // Banked time (the job was slower than the rate) counts only up to maxBank_.
    due_ = std::max(due_, nowSeconds - maxBank_);
    double const wait = std::max(0.0, due_ - nowSeconds);
    due_ += interval;
    return wait;
}

void lowerJobPriority(char const* what)
{
    static std::atomic<bool> niceLogged{false};
    static std::atomic<bool> ioLogged{false};
    auto const tid = static_cast<id_t>(gettid());
    if (setpriority(PRIO_PROCESS, tid, kJobNice) != 0 && !niceLogged.exchange(true))
    {
        logWarn("job_priority", {{"thread", what}, {"what", "nice"}, {"error", std::strerror(errno)}});
    }
    if (::syscall(SYS_ioprio_set, kIoprioWhoProcess, static_cast<int>(tid), jobIoprio()) != 0 && !ioLogged.exchange(true))
    {
        logWarn("job_priority", {{"thread", what}, {"what", "ioprio"}, {"error", std::strerror(errno)}});
    }
}

void lowerChildPriority() noexcept
{
    (void)setpriority(PRIO_PROCESS, 0, kJobNice);
    (void)::syscall(SYS_ioprio_set, kIoprioWhoProcess, 0, jobIoprio());
}
} // namespace replay
