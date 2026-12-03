// SPDX-License-Identifier: GPL-3.0-or-later
// The RIFE helper (mxl-replay-rife --serve) kept running between clip renders, so a render does not wait for the model
// to load (and for TensorRT to load its engine). It is started once (start(), at replay start, so it warms up before
// the first render) and again after it stops; renders go to it one at a time as "render <manifest>" commands.
// Copyright (C) 2026 the mxl-replay authors
#pragma once

#include <sys/types.h>

#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace replay
{
class RifeWorker
{
public:
    enum class Outcome
    {
        Done,
        Cancelled,
        Failed
    };

    struct Result
    {
        Outcome outcome = Outcome::Failed;
        std::string error;
    };

    // argv: the helper and its arguments (with --serve).
    explicit RifeWorker(std::vector<std::string> argv);
    ~RifeWorker();

    RifeWorker(RifeWorker const&) = delete;
    RifeWorker& operator=(RifeWorker const&) = delete;

    // Starts the helper unless it runs; false when it cannot be started.
    bool start();
    // Renders a manifest; `progress` gets the number of pictures written so far, in order. One at a time (the render
    // thread); cancel() from any thread.
    Result render(std::string const& manifest, std::function<void(int done)> const& progress);
    // Stops the running render (the helper stays).
    void cancel();
    // Stops the helper (SIGTERM, SIGKILL after the grace time).
    void stop(int graceMs = 3000);
    [[nodiscard]] bool running() const;
    // "tensorrt" or "cuda" once the helper said it is ready; empty before.
    [[nodiscard]] std::string provider() const;

private:
    bool spawnLocked();
    void reapLocked(char const* why);
    void closeLocked();
    Result renderStarted(std::string const& manifest, std::function<void(int done)> const& progress);
    bool send(std::string const& line);
    // The next line from the helper; false at its end.
    bool readLine(std::string& line);

    std::vector<std::string> argv_;
    mutable std::mutex mutex_;
    pid_t pid_ = 0;
    int commandFd_ = -1; // the helper's stdin (a socket: writing to a helper that is gone is an error, not SIGPIPE)
    int replyFd_ = -1;   // its stdout
    std::string buffer_;
    std::string provider_;
    bool rendering_ = false;
};
} // namespace replay
