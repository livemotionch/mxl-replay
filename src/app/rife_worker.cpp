// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the mxl-replay authors
#include "app/rife_worker.hpp"

#include "util/logging.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <sstream>
#include <thread>

namespace replay
{
RifeWorker::RifeWorker(std::vector<std::string> argv)
    : argv_(std::move(argv))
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
    pid_t const pid = ::fork();
    if (pid == 0)
    {
        ::dup2(commands[1], STDIN_FILENO);
        ::dup2(replies[1], STDOUT_FILENO);
        // Nothing else of the replay's (its listening sockets, recordings, pipes): a helper that held the web port
        // would keep it after the replay ends.
        ::close_range(3, ~0U, 0);
        // Goes when the replay goes; its CPU work (decoding, encoding) yields to playout.
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        ::setpriority(PRIO_PROCESS, 0, 10);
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

bool RifeWorker::send(std::string const& line)
{
    std::lock_guard lock{mutex_};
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

bool RifeWorker::readLine(std::string& line)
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
    if (!start())
    {
        return {Outcome::Failed, "the RIFE helper cannot be started"};
    }
    {
        std::lock_guard lock{mutex_};
        rendering_ = true;
    }
    auto const result = renderStarted(manifest, progress);
    std::lock_guard lock{mutex_};
    rendering_ = false;
    if (pid_ <= 0)
    {
        closeLocked();
    }
    return result;
}

RifeWorker::Result RifeWorker::renderStarted(std::string const& manifest, std::function<void(int done)> const& progress)
{
    if (!send("render " + manifest))
    {
        std::lock_guard lock{mutex_};
        reapLocked("command not sent");
        return {Outcome::Failed, "the RIFE helper stopped"};
    }
    std::string line;
    while (readLine(line))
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
    return {Outcome::Failed, "the RIFE helper stopped (see the replay log)"};
}

void RifeWorker::cancel()
{
    send("cancel");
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
