#include "app/jobpolicy.hpp"

#include "ops/httpclient.hpp"
#include "util/logging.hpp"
#include "worker/protocol.hpp"

#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <sstream>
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
char const* localJobsName(LocalJobs mode)
{
    return mode == LocalJobs::Never ? "never" : "fallback";
}

LocalJobs parseLocalJobs(std::string const& text, bool* ok)
{
    if (ok != nullptr)
    {
        *ok = text == "fallback" || text == "never";
    }
    return text == "never" ? LocalJobs::Never : LocalJobs::Fallback;
}

bool parseWorkerList(std::string const& text, std::vector<WorkerEndpoint>& out, std::string& error)
{
    std::vector<WorkerEndpoint> list;
    std::size_t at = 0;
    auto const trimmed = [](std::string item) {
        auto const first = item.find_first_not_of(" \t");
        auto const last = item.find_last_not_of(" \t");
        return first == std::string::npos ? std::string{} : item.substr(first, last - first + 1);
    };
    if (trimmed(text).empty())
    {
        out.clear();
        return true;
    }
    while (at <= text.size())
    {
        auto const comma = text.find(',', at);
        auto const item = trimmed(text.substr(at, comma == std::string::npos ? std::string::npos : comma - at));
        at = comma == std::string::npos ? text.size() + 1 : comma + 1;
        auto const eq = item.find('=');
        if (eq == std::string::npos)
        {
            error = "REPLAY_WORKERS entries must look like name=http://host:port";
            return false;
        }
        WorkerEndpoint endpoint{trimmed(item.substr(0, eq)), trimmed(item.substr(eq + 1)), {}};
        if (auto const hash = endpoint.url.find('#'); hash != std::string::npos)
        {
            endpoint.token = endpoint.url.substr(hash + 1);
            endpoint.url = trimmed(endpoint.url.substr(0, hash));
            // The token is never part of an error message.
            if (endpoint.token.empty() || endpoint.token.size() > 4096 || endpoint.token.find_first_of(" \t#") != std::string::npos ||
                std::any_of(endpoint.token.begin(), endpoint.token.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; }))
            {
                error = "REPLAY_WORKERS: " + endpoint.name + ": the token after # must be 1-4096 characters without spaces, commas, # or control characters";
                return false;
            }
        }
        if (endpoint.name.empty() || endpoint.name.size() > 64 ||
            endpoint.name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != std::string::npos)
        {
            error = "REPLAY_WORKERS: a worker name is 1-64 of A-Z a-z 0-9 _ - (\"" + endpoint.name + "\")";
            return false;
        }
        if (endpoint.name == "auto" || endpoint.name == "local")
        {
            error = "REPLAY_WORKERS: \"" + endpoint.name + "\" is not a worker name (it is a where choice)";
            return false;
        }
        for (auto const& other : list)
        {
            if (other.name == endpoint.name)
            {
                error = "REPLAY_WORKERS: the name " + endpoint.name + " is used twice";
                return false;
            }
        }
        HttpUrl url;
        std::string problem;
        if (!parseHttpUrl(endpoint.url, url, problem))
        {
            error = "REPLAY_WORKERS: " + endpoint.name + ": " + problem;
            return false;
        }
        list.push_back(std::move(endpoint));
    }
    out = std::move(list);
    return true;
}

namespace
{
std::vector<std::string> splitWorkerItems(std::string const& text)
{
    std::vector<std::string> items;
    std::size_t at = 0;
    while (at <= text.size())
    {
        auto const comma = text.find(',', at);
        auto item = text.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        auto const first = item.find_first_not_of(" \t");
        auto const last = item.find_last_not_of(" \t");
        items.push_back(first == std::string::npos ? std::string{} : item.substr(first, last - first + 1));
        at = comma == std::string::npos ? text.size() + 1 : comma + 1;
    }
    return items;
}

std::string withoutToken(std::string const& item)
{
    auto const hash = item.find('#');
    if (hash == std::string::npos)
    {
        return item;
    }
    auto const last = item.find_last_not_of(" \t", hash == 0 ? 0 : hash - 1);
    return hash == 0 || last == std::string::npos ? std::string{} : item.substr(0, last + 1);
}
} // namespace

bool parseWorkerTokenList(std::string const& text, std::map<std::string, std::string>& out, std::string& error)
{
    std::map<std::string, std::string> list;
    std::string joined;
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line))
    {
        auto const first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line[first] == '#')
        {
            continue;
        }
        joined += (joined.empty() ? "" : ",") + line;
    }
    std::size_t at = 0;
    while (at <= joined.size())
    {
        auto const comma = joined.find(',', at);
        auto item = joined.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        at = comma == std::string::npos ? joined.size() + 1 : comma + 1;
        auto const first = item.find_first_not_of(" \t\r");
        if (first == std::string::npos)
        {
            continue;
        }
        item = item.substr(first, item.find_last_not_of(" \t\r") - first + 1);
        auto const colon = item.find(':');
        auto const name = colon == std::string::npos ? item : item.substr(0, colon);
        if (colon == std::string::npos || name.empty() || name.size() > 64 ||
            name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != std::string::npos)
        {
            error = "REPLAY_WORKER_TOKENS entries are name:token with a worker name";
            return false;
        }
        auto const token = item.substr(colon + 1);
        if (token.empty() || token.size() > 4096 || token.find_first_of(" \t#") != std::string::npos ||
            std::any_of(token.begin(), token.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; }))
        {
            error = "REPLAY_WORKER_TOKENS: " + name + ": the token must be 1-4096 characters without spaces, commas, # or control characters";
            return false;
        }
        if (!list.emplace(name, token).second)
        {
            error = "REPLAY_WORKER_TOKENS: " + name + " is named twice";
            return false;
        }
    }
    out = std::move(list);
    return true;
}

std::vector<WorkerEndpoint> withWorkerTokens(std::vector<WorkerEndpoint> workers, std::map<std::string, std::string> const& byName, std::string const& shared)
{
    for (auto& endpoint : workers)
    {
        if (!endpoint.token.empty())
        {
            continue;
        }
        auto const it = byName.find(endpoint.name);
        endpoint.token = it != byName.end() ? it->second : shared;
    }
    return workers;
}

bool parseWorkerFile(std::string const& text, std::vector<WorkerEndpoint>& out, std::string& error)
{
    std::string joined;
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line))
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        auto const first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == '#')
        {
            continue;
        }
        auto const last = line.find_last_not_of(" \t,");
        auto item = line.substr(first, last == std::string::npos ? std::string::npos : last - first + 1);
        if (!item.empty())
        {
            joined += (joined.empty() ? "" : ",") + item;
        }
    }
    std::string problem;
    if (!parseWorkerList(joined, out, problem))
    {
        error = "REPLAY_WORKERS_FILE: " + (problem.rfind("REPLAY_WORKERS: ", 0) == 0 ? problem.substr(16) : problem);
        return false;
    }
    return true;
}

std::string workerListWithoutTokens(std::string const& text)
{
    if (text.find('#') == std::string::npos)
    {
        return text;
    }
    std::string out;
    bool first = true;
    for (auto const& item : splitWorkerItems(text))
    {
        out += (first ? "" : ",") + withoutToken(item);
        first = false;
    }
    return out;
}

std::string keepWorkerTokens(std::string const& imported, std::string const& current)
{
    if (current.find('#') == std::string::npos)
    {
        return imported;
    }
    auto const known = splitWorkerItems(current);
    std::string out;
    bool first = true;
    for (auto const& item : splitWorkerItems(imported))
    {
        auto kept = item;
        if (item.find('#') == std::string::npos)
        {
            for (auto const& other : known)
            {
                if (other.find('#') != std::string::npos && withoutToken(other) == item)
                {
                    kept = other;
                    break;
                }
            }
        }
        out += (first ? "" : ",") + kept;
        first = false;
    }
    return out;
}

bool WorkerHealth::offers(worker::JobKind kind, std::string const& format) const
{
    if (kind == worker::JobKind::Render)
    {
        return offersRife;
    }
    return exportSlots > 0 && std::find(formats.begin(), formats.end(), format) != formats.end();
}

std::string workerStateAfterPoll(int httpStatus, std::string const& protocol, std::vector<std::string> const& engines, bool accepting, bool slotsFree,
    int failures, std::string const& previous, bool everAnswered, std::vector<std::string> const& formats)
{
    if (httpStatus == 401 || httpStatus == 403)
    {
        return "unauthorized";
    }
    if (httpStatus != 200)
    {
        // Until three polls failed in a row the last state stands; a worker that never answered is unreachable.
        if (failures >= 3 || !everAnswered)
        {
            return "unreachable";
        }
        return previous;
    }
    auto const major = worker::protocolMajor(protocol);
    if (!major || *major != worker::kProtocolMajor || (std::find(engines.begin(), engines.end(), "rife") == engines.end() && formats.empty()))
    {
        return "incompatible";
    }
    return accepting && slotsFree ? "ok" : "busy";
}

JobRoute routeJob(std::string const& where, std::vector<WorkerHealth> const& workers, LocalJobs localJobs, bool localPossible,
    std::vector<std::string> const& exclude, worker::JobKind kind, std::string const& format)
{
    bool const isExport = kind == worker::JobKind::Export;
    auto const what = isExport ? format + " exports" : std::string("rife renders");
    auto const here = [&](std::string why) {
        JobRoute route;
        if (localPossible)
        {
            route.kind = JobRoute::Kind::Local;
            return route;
        }
        route.kind = JobRoute::Kind::Fail;
        route.reason = std::move(why);
        return route;
    };
    if (where == "local" || workers.empty())
    {
        return here("this server cannot run it (no RIFE helper, model or GPU)");
    }
    auto const excluded = [&](std::string const& name) { return std::find(exclude.begin(), exclude.end(), name) != exclude.end(); };
    // No worker can take it: here with fallback, else wait for one.
    auto const noWorker = [&](std::string why) {
        if (localJobs == LocalJobs::Fallback && localPossible)
        {
            JobRoute route;
            route.kind = JobRoute::Kind::Local;
            route.reason = std::move(why);
            return route;
        }
        JobRoute route;
        route.kind = JobRoute::Kind::Wait;
        route.reason = std::move(why);
        return route;
    };
    if (where != "auto" && !where.empty())
    {
        auto const it = std::find_if(workers.begin(), workers.end(), [&](WorkerHealth const& w) { return w.name == where; });
        if (it == workers.end())
        {
            JobRoute route;
            route.kind = JobRoute::Kind::Fail;
            route.reason = "unknown worker " + where;
            return route;
        }
        if (it->state == "unauthorized" || it->state == "incompatible")
        {
            JobRoute route;
            route.kind = JobRoute::Kind::Fail;
            route.reason = "worker " + it->name + " is " + it->state + (it->error.empty() ? std::string{} : " (" + it->error + ")");
            return route;
        }
        if (it->usable() && !it->offers(kind, format))
        {
            JobRoute route;
            route.kind = JobRoute::Kind::Fail;
            route.reason = "worker " + it->name + " does not offer " + what;
            return route;
        }
        if (!excluded(it->name) && it->usable())
        {
            JobRoute route;
            route.kind = JobRoute::Kind::Remote;
            route.worker = it->name;
            return route;
        }
        if (!it->polled && !excluded(it->name))
        {
            JobRoute route;
            route.kind = JobRoute::Kind::Wait;
            route.reason = "worker " + it->name + " not polled yet";
            return route;
        }
        return noWorker("worker " + it->name + " is " + it->state);
    }
    WorkerHealth const* best = nullptr;
    bool unpolled = false;
    for (auto const& w : workers)
    {
        if (excluded(w.name))
        {
            continue;
        }
        unpolled = unpolled || !w.polled;
        if (!w.usable() || !w.offers(kind, format))
        {
            continue;
        }
        auto const rank = [&](WorkerHealth const& h) {
            return isExport ? std::make_pair(h.exportFree ? 0 : 1, h.queueExports) : std::make_pair(h.state == "busy" ? 1 : 0, h.queueRenders);
        };
        if (best == nullptr || rank(w) < rank(*best))
        {
            best = &w;
        }
    }
    if (best != nullptr)
    {
        JobRoute route;
        route.kind = JobRoute::Kind::Remote;
        route.worker = best->name;
        return route;
    }
    if (unpolled)
    {
        JobRoute route;
        route.kind = JobRoute::Kind::Wait;
        route.reason = "workers not polled yet";
        return route;
    }
    return noWorker("no worker can take it");
}
} // namespace replay
