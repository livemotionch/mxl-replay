#pragma once

#include <array>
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
//
// Requests go by priority (1.8.7-lm.42): a frame an output holds for, then a channel's own frames, then the aux
// track, then the pick meters' audio, then the previews' pictures. A request runs after every queued one of a higher
// priority; one already being read is not interrupted, so the low ones (meters, previews) run on at most
// kThreads - 1 loaders at a time: one loader is always free for a channel's frames.
class ReadAhead
{
public:
    enum class Priority : int
    {
        Urgent = 0,  // a frame an output holds for (holdForDisk), the aux it holds for
        Channel = 1, // the frames ahead of a channel's position, the next item's first frames
        Aux = 2,     // a playlist's aux track
        Meter = 3,   // the pick meters' audio (every camera's)
        Preview = 4, // the operator mosaic's and the multiview's camera pictures
    };
    static constexpr int kPriorities = 5;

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
        Priority priority = Priority::Channel;
    };
    // Reads one request's frames on the loader thread.
    using Read = std::function<void(Request const&)>;

    explicit ReadAhead(Read read);
    ~ReadAhead();
    ReadAhead(ReadAhead const&) = delete;
    ReadAhead& operator=(ReadAhead const&) = delete;

    // Queues the request and returns at once. The oldest requests of its priority are dropped when kMaxQueued of
    // them wait. `urgent` makes it Priority::Urgent; the newest urgent request goes first.
    void request(Request request, bool urgent = false);
    // Per priority. 64 since 1.8.7-lm.29 (16 before, one queue for all).
    static constexpr std::size_t kMaxQueued = 64;
    static constexpr int kThreads = 2;

private:
    void run();
    static bool low(int priority)
    {
        return priority >= static_cast<int>(Priority::Meter);
    }

    Read read_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::array<std::deque<Request>, kPriorities> queues_;
    // Low requests (meters, previews) being read now.
    int lowRunning_ = 0;
    bool stop_ = false;
    std::vector<std::thread> threads_;
};
} // namespace replay
