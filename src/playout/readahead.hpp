#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace replay
{
// Stored frames a channel needs soon, read on a loader thread before the playout does (SPECIFICATION.md §5.3):
// the frames ahead of the position and the first frames of the item after the current one, so the output
// thread does not wait for the disk at a playlist transition or a cued clip's start. kThreads loaders, so a slow
// read (a network volume's) for one channel does not hold up another's (1.8.7-lm.26).
class ReadAhead
{
public:
    struct Request
    {
        int channel = 0;
        int camera = 0;
        std::uint64_t fromNs = 0;
        std::uint64_t toNs = 0;
        // Only the frames' audio (the pick meters' cameras, 1.8.7-lm.29), not their pictures.
        bool audioOnly = false;
        // A file instead of a camera's frames (an audio item played as a playlist's aux track, 1.8.7-lm.30):
        // fromNs and toNs are then byte offsets in it.
        std::string file;
    };
    // Reads one request's frames on the loader thread.
    using Read = std::function<void(Request const&)>;

    explicit ReadAhead(Read read);
    ~ReadAhead();
    ReadAhead(ReadAhead const&) = delete;
    ReadAhead& operator=(ReadAhead const&) = delete;

    // Queues the request and returns at once. The oldest requests are dropped when kMaxQueued wait. An urgent
    // request (a frame the output is waiting for) goes before every queued one.
    void request(Request request, bool urgent = false);
    // 64 since 1.8.7-lm.29 (16 before): the pick meters' audio requests must not push out a channel's own.
    static constexpr std::size_t kMaxQueued = 64;
    static constexpr int kThreads = 2;

private:
    void run();

    Read read_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Request> queue_;
    bool stop_ = false;
    std::vector<std::thread> threads_;
};
} // namespace replay
