#include "playout/readahead.hpp"

#include <utility>

namespace replay
{
ReadAhead::ReadAhead(Read read) : read_(std::move(read))
{
    for (int i = 0; i < kThreads; ++i)
    {
        threads_.emplace_back([this] { run(); });
    }
}

ReadAhead::~ReadAhead()
{
    {
        std::lock_guard lock{mutex_};
        stop_ = true;
    }
    wake_.notify_all();
    for (auto& thread : threads_)
    {
        thread.join();
    }
}

void ReadAhead::request(Request request, bool urgent)
{
    if (urgent)
    {
        request.priority = Priority::Urgent;
    }
    {
        std::lock_guard lock{mutex_};
        auto& queue = queues_[static_cast<std::size_t>(request.priority)];
        if (request.priority == Priority::Urgent)
        {
            queue.push_front(std::move(request));
            while (queue.size() > kMaxQueued)
            {
                queue.pop_back();
            }
        }
        else
        {
            queue.push_back(std::move(request));
            while (queue.size() > kMaxQueued)
            {
                queue.pop_front();
            }
        }
    }
    // Every loader looks: one that may not take a low request leaves it to the other.
    wake_.notify_all();
}

void ReadAhead::run()
{
    std::unique_lock lock{mutex_};
    // The highest priority queued that this loader may take: a low one only while another loader is free for the rest.
    auto const next = [&]() -> int {
        for (int p = 0; p < kPriorities; ++p)
        {
            if (!queues_[static_cast<std::size_t>(p)].empty() && (!low(p) || lowRunning_ < kThreads - 1))
            {
                return p;
            }
        }
        return -1;
    };
    for (;;)
    {
        int priority = -1;
        wake_.wait(lock, [&] { return stop_ || (priority = next()) >= 0; });
        if (stop_)
        {
            return;
        }
        auto& queue = queues_[static_cast<std::size_t>(priority)];
        auto const request = std::move(queue.front());
        queue.pop_front();
        bool const isLow = low(priority);
        lowRunning_ += isLow ? 1 : 0;
        lock.unlock();
        read_(request);
        lock.lock();
        if (isLow)
        {
            --lowRunning_;
            // A low request another loader left waiting can be taken now.
            wake_.notify_all();
        }
    }
}
} // namespace replay
