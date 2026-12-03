// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the mxl-replay authors
#include "app/rife_worker.hpp"

#include "util/logging.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <sstream>
#include <thread>

namespace replay
{
RifeWorker::RifeWorker(std::vector<std::string> argv, void (*childSetup)() noexcept)
    : argv_(std::move(argv))
    , childSetup_(childSetup)
{
}

RifeWorker::~RifeWorker()
{
    stop();
}

bool RifeWorker::start()
{
    std::lock_guard lock{mutex_};
    return pid_ > 0 || spawnLocked();
}

bool RifeWorker::running() const
{
    std::lock_guard lock{mutex_};
    return pid_ > 0;
}

std::string RifeWorker::provider() const
{
    std::lock_guard lock{mutex_};
    return provider_;
}

bool RifeWorker::spawnLocked()
{
    if (argv_.empty())
    {
        return false;
    }
    int commands[2];
    int replies[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, commands) != 0)
    {
        return false;
    }
    if (::pipe2(replies, O_CLOEXEC) != 0)
    {
        ::close(commands[0]);
        ::close(commands[1]);
        return false;
    }
    std::vector<char*> args;
    for (auto& arg : argv_)
    {
        args.push_back(arg.data());
    }
    args.push_back(nullptr);
    auto const setup = childSetup_;
    pid_t const parent = ::getpid();
    pid_t const pid = ::fork();
    if (pid == 0)
    {
        // Only async-signal-safe calls until exec. The helper gets its stdin and stdout and nothing else of the
        // replay's: the replay's own descriptors (sockets, pipes, other helpers' ends) are close-on-exec, and every
        // descriptor above 2 is closed here too, for those a library opened without it (a helper that held the web
        // port would keep it after the replay ends). The same as the MediaMTX child (ops/child.cpp).
        ::dup2(commands[1], STDIN_FILENO);
        ::dup2(replies[1], STDOUT_FILENO);
#ifdef SYS_close_range
        if (::syscall(SYS_close_range, 3U, ~0U, 0U) != 0)
#endif
        {
            for (int fd = 3; fd < 1024; ++fd)
            {
                ::close(fd);
            }
        }
        // Goes when its parent goes (SIGTERM works: the on-air policy holds the helper with "pause", never with
        // SIGSTOP); a parent that died before the prctl is caught by the check after it.
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (::getppid() != parent)
        {
            ::_exit(127);
        }
        // Its CPU work (decoding, encoding) yields to playout.
        if (setup != nullptr)
        {
            setup();
        }
        else
        {
            ::setpriority(PRIO_PROCESS, 0, 10);
        }
        ::execv(args[0], args.data());
        ::_exit(127);
    }
    ::close(commands[1]);
    ::close(replies[1]);
    if (pid < 0)
    {
        ::close(commands[0]);
        ::close(replies[0]);
        return false;
    }
    pid_ = pid;
    commandFd_ = commands[0];
    replyFd_ = replies[0];
    buffer_.clear();
    provider_.clear();
    logInfo("rife_helper_started", {{"pid", std::to_string(pid)}});
    return true;
}

void RifeWorker::reapLocked(char const* why)
{
    if (pid_ > 0)
    {
        ::kill(pid_, SIGKILL); // usually gone already
        int status = 0;
        ::waitpid(pid_, &status, 0);
        logInfo("rife_helper_stopped", {{"pid", std::to_string(pid_)}, {"why", why},
            {"status", WIFEXITED(status) ? "exit " + std::to_string(WEXITSTATUS(status)) : "signal " + std::to_string(WTERMSIG(status))}});
    }
    pid_ = 0;
    provider_.clear();
    if (!rendering_)
    {
        closeLocked();
    }
}

void RifeWorker::closeLocked()
{
    // While a render reads, the render closes them (it sees the end of the helper's output first).
    if (commandFd_ >= 0)
    {
        ::close(commandFd_);
    }
    if (replyFd_ >= 0)
    {
        ::close(replyFd_);
    }
    commandFd_ = -1;
    replyFd_ = -1;
    buffer_.clear();
}

bool RifeWorker::sendLocked(std::string const& line)
{
    if (commandFd_ < 0)
    {
        return false;
    }
    std::string const text = line + "\n";
    std::size_t sent = 0;
    while (sent < text.size())
    {
        auto const n = ::send(commandFd_, text.data() + sent, text.size() - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n <= 0)
        {
            return false;
        }
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

bool RifeWorker::readLine(std::string& line, Control const& control)
{
    while (true)
    {
        auto const nl = buffer_.find('\n');
        if (nl != std::string::npos)
        {
            line = buffer_.substr(0, nl);
            buffer_.erase(0, nl + 1);
            return true;
        }
        int fd = -1;
        {
            std::lock_guard lock{mutex_};
            fd = replyFd_;
        }
        if (fd < 0)
        {
            return false;
        }
        if (control.tick)
        {
            pollfd watched{fd, POLLIN, 0};
            int const ready = ::poll(&watched, 1, std::max(1, control.tickMs));
            if (ready < 0 && errno == EINTR)
            {
                continue;
            }
            if (ready < 0)
            {
                return false;
            }
            if (ready == 0)
            {
                control.tick();
                continue;
            }
        }
        char chunk[512];
        auto const got = ::read(fd, chunk, sizeof(chunk));
        if (got < 0 && errno == EINTR)
        {
            continue;
        }
        if (got <= 0)
        {
            return false;
        }
        buffer_.append(chunk, static_cast<std::size_t>(got));
    }
}

RifeWorker::Result RifeWorker::render(std::string const& manifest, std::function<void(int done)> const& progress)
{
    return render(manifest, progress, Control{});
}

RifeWorker::Result RifeWorker::render(std::string const& manifest, std::function<void(int done)> const& progress, Control const& control)
{
    if (!start())
    {
        return {Outcome::Failed, "the RIFE helper cannot be started"};
    }
    {
        std::lock_guard lock{mutex_};
        // The caller's flag is read under the lock cancel() takes: a cancel either comes before (and nothing starts)
        // or finds the command sent (and goes after it).
        if (control.cancelled != nullptr && control.cancelled->load())
        {
            return {Outcome::Cancelled, {}};
        }
        if (pid_ <= 0)
        {
            return {Outcome::Failed, "the RIFE helper stopped"};
        }
        if ((control.quality > 0 && !sendLocked("quality " + std::to_string(std::clamp(control.quality, 1, 100)))) || !sendLocked("render " + manifest))
        {
            reapLocked("command not sent");
            return {Outcome::Failed, "the RIFE helper stopped"};
        }
        rendering_ = true;
        sent_ = true;
        paused_ = false;
    }
    auto const result = renderStarted(progress, control);
    std::lock_guard lock{mutex_};
    // A hold does not outlive its render (the next one starts unheld).
    if (paused_ && pid_ > 0)
    {
        sendLocked("resume");
    }
    paused_ = false;
    rendering_ = false;
    sent_ = false;
    if (pid_ <= 0)
    {
        closeLocked();
    }
    return result;
}

RifeWorker::Result RifeWorker::renderStarted(std::function<void(int done)> const& progress, Control const& control)
{
    std::string line;
    while (readLine(line, control))
    {
        std::istringstream fields(line);
        std::string word;
        fields >> word;
        if (word == "progress")
        {
            int done = 0;
            if (fields >> done && progress)
            {
                progress(done);
            }
            if (control.tick)
            {
                control.tick();
            }
        }
        else if (word == "ready")
        {
            std::string provider;
            fields >> provider;
            {
                std::lock_guard lock{mutex_};
                provider_ = provider;
            }
            logInfo("rife_helper_ready", {{"provider", provider}});
        }
        else if (word == "done")
        {
            return {Outcome::Done, {}};
        }
        else if (word == "cancelled")
        {
            return {Outcome::Cancelled, {}};
        }
        else if (word == "failed")
        {
            std::string why;
            std::getline(fields >> std::ws, why);
            return {Outcome::Failed, why.empty() ? std::string("the RIFE helper failed") : why};
        }
    }
    // The helper ended in the middle: it is started again for the next render.
    std::lock_guard lock{mutex_};
    reapLocked("ended during a render");
    return {Outcome::Failed, "the RIFE helper stopped"};
}

void RifeWorker::cancel()
{
    std::lock_guard lock{mutex_};
    if (rendering_ && sent_)
    {
        sendLocked("cancel");
    }
}

void RifeWorker::pause(bool paused)
{
    std::lock_guard lock{mutex_};
    if (!rendering_ || !sent_ || paused_ == paused)
    {
        return;
    }
    if (sendLocked(paused ? "pause" : "resume"))
    {
        paused_ = paused;
    }
}

bool RifeWorker::paused() const
{
    std::lock_guard lock{mutex_};
    return paused_;
}

void RifeWorker::stop(int graceMs)
{
    pid_t pid = 0;
    {
        std::lock_guard lock{mutex_};
        pid = pid_;
        if (pid <= 0)
        {
            if (!rendering_)
            {
                closeLocked();
            }
            return;
        }
        ::kill(pid, SIGTERM);
    }
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(graceMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        {
            // A render that saw the helper end has reaped it already.
            std::lock_guard lock{mutex_};
            if (pid_ != pid)
            {
                return;
            }
        }
        int status = 0;
        if (::waitpid(pid, &status, WNOHANG) == pid)
        {
            std::lock_guard lock{mutex_};
            logInfo("rife_helper_stopped", {{"pid", std::to_string(pid)}, {"why", "stopped"}});
            pid_ = 0;
            provider_.clear();
            if (!rendering_)
            {
                closeLocked();
            }
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::lock_guard lock{mutex_};
    reapLocked("stopped (killed)");
}
} // namespace replay
