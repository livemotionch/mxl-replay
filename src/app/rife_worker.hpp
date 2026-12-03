// SPDX-License-Identifier: GPL-3.0-or-later
// The RIFE helper (mxl-replay-rife --serve) kept running between clip renders, so a render does not wait for the model
// to load (and for TensorRT to load its engine). It is started once (start(), at replay start, so it warms up before
// the first render) and again after it stops; renders go to it one at a time as "render <manifest>" commands.
// The replay keeps one (its render thread); the render worker (mxl-replay-worker) one per render slot. It needs only
// the logging, so it is in replay-media.
// Copyright (C) 2026 the mxl-replay authors
#pragma once

#include <sys/types.h>

#include <atomic>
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

    // What a caller adds to a render (all optional).
    struct Control
    {
        // The caller's cancel flag: set before cancel(). A render whose flag is set before its command went to the
        // helper does not start (a cancel() in that moment would otherwise reach the helper before the render).
        std::atomic<bool> const* cancelled = nullptr;
        // Called on the rendering thread at least every tickMs while the render runs, and after each progress line:
        // where the on-air policy calls pause().
        std::function<void()> tick;
        int tickMs = 100;
        // The JPEG quality of this render (1..100; 0: the helper's --quality).
        int quality = 0;
    };

    // argv: the helper and its arguments (with --serve). childSetup runs in the forked child before exec (it must be
    // async-signal-safe; the replay lowers the CPU and I/O priority there); without one the child gets nice 10.
    explicit RifeWorker(std::vector<std::string> argv, void (*childSetup)() noexcept = nullptr);
    ~RifeWorker();

    RifeWorker(RifeWorker const&) = delete;
    RifeWorker& operator=(RifeWorker const&) = delete;

    // Starts the helper unless it runs; false when it cannot be started.
    bool start();
    // Renders a manifest; `progress` gets the number of pictures written so far, in order. One at a time (the render
    // thread); cancel() and pause() from any thread.
    Result render(std::string const& manifest, std::function<void(int done)> const& progress, Control const& control);
    Result render(std::string const& manifest, std::function<void(int done)> const& progress);
    // Stops the running render (the helper stays). Nothing when no render runs.
    void cancel();
    // Holds the running render between pictures ("pause"), or lets it go on ("resume"). The helper keeps its model and
    // answers commands meanwhile (a cancel ends a held render). A render that ends releases its hold. Nothing when no
    // render runs or the state is already that.
    void pause(bool paused);
    [[nodiscard]] bool paused() const;
    // Stops the helper (SIGTERM, SIGKILL after the grace time).
    void stop(int graceMs = 3000);
    [[nodiscard]] bool running() const;
    // "tensorrt" or "cuda" once the helper said it is ready; empty before.
    [[nodiscard]] std::string provider() const;

private:
    bool spawnLocked();
    void reapLocked(char const* why);
    void closeLocked();
    Result renderStarted(std::function<void(int done)> const& progress, Control const& control);
    bool sendLocked(std::string const& line);
    // The next line from the helper; false at its end. `tick` runs every tickMs while there is none.
    bool readLine(std::string& line, Control const& control);

    std::vector<std::string> argv_;
    void (*childSetup_)() noexcept = nullptr;
    mutable std::mutex mutex_;
    pid_t pid_ = 0;
    int commandFd_ = -1; // the helper's stdin (a socket: writing to a helper that is gone is an error, not SIGPIPE)
    int replyFd_ = -1;   // its stdout
    std::string buffer_;
    std::string provider_;
    bool rendering_ = false;
    // The render's command went to the helper (cancel and pause go after it).
    bool sent_ = false;
    bool paused_ = false;
};
} // namespace replay
