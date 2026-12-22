#include "record/ring.hpp"

#include "util/logging.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace replay
{
namespace
{
// Segment file: "MXLR", version 1, then records {u64 TAI ns, u32 JPEG bytes,
// u32 audio samples, JPEG, float audio}. The 1.0.x writer used the same layout.
constexpr char kMagic[4] = {'M', 'X', 'L', 'R'};
constexpr std::uint32_t kVersion = 1;
constexpr std::uint64_t kFileHeaderBytes = 8;
constexpr std::uint64_t kRecordHeaderBytes = 16;
constexpr std::uint32_t kMaxJpegBytes = 64u << 20;
constexpr std::uint32_t kMaxAudioSamples = 1u << 22;
constexpr std::size_t kReadDescriptors = 8;
// Index file seg-<TAI>.idx, written once its segment is finished: "MXLI", version 1, the
// segment's size in bytes, the record count, then records {u64 TAI ns, u64 offset, u32 JPEG
// bytes, u32 audio samples}. Startup reads it instead of every record header of the segment
// (one disk read each: about 90 s for 100k frames on a cloud disk).
constexpr char kIndexMagic[4] = {'M', 'X', 'L', 'I'};
constexpr std::uint32_t kIndexVersion = 1;
constexpr std::uint64_t kIndexHeaderBytes = 24;
constexpr std::uint64_t kIndexRecordBytes = 24;

struct Entry
{
    std::uint64_t taiNs = 0;
    std::uint64_t offset = 0;
    std::uint32_t segment = 0;
    std::uint32_t jpegBytes = 0;
    std::uint32_t audioSamples = 0;
    bool protect = false;
};

struct Segment
{
    std::string path;
    std::uint64_t firstNs = 0;
    std::uint64_t lastNs = 0;
    std::uint64_t bytes = 0;
    int writeFd = -1;
    std::size_t dir = 0; // index into the ring's directories
};

std::uint64_t payload(Entry const& entry)
{
    return entry.jpegBytes + static_cast<std::uint64_t>(entry.audioSamples) * sizeof(float);
}

bool covered(std::vector<ProtectRange> const& ranges, std::uint64_t tai)
{
    return std::any_of(ranges.begin(), ranges.end(), [&](ProtectRange const& range) { return tai >= range.beginNs && tai <= range.endNs; });
}

bool overlaps(std::vector<ProtectRange> const& ranges, std::uint64_t first, std::uint64_t last)
{
    return std::any_of(ranges.begin(), ranges.end(), [&](ProtectRange const& range) { return range.beginNs <= last && range.endNs >= first; });
}

// A write that failed because the volume (or the quota) is full.
bool spaceError(int error)
{
    return error == ENOSPC || error == EDQUOT;
}

// A directory as a comparable key: normal form, no trailing separator.
std::string dirKey(std::filesystem::path const& dir)
{
    auto key = dir.lexically_normal().string();
    while (key.size() > 1 && key.back() == '/')
    {
        key.pop_back();
    }
    return key;
}

bool writeAll(int fd, void const* data, std::size_t size)
{
    auto const* p = static_cast<char const*>(data);
    while (size > 0)
    {
        auto const n = ::write(fd, p, size);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        p += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

// Whether the bytes [begin, end) of `fd` can be read now, without waiting for the disk: read with RWF_NOWAIT into a
// scratch buffer of the calling thread, which fails or comes back short while a page is not in the page cache or still
// being read (mincore reported a page being read as present: lm.26 held too rarely). True when the kernel cannot be
// asked that way: a caller that waits for them is no worse off.
bool pagesReadable(int fd, std::uint64_t begin, std::uint64_t end)
{
    if (fd < 0 || end <= begin)
    {
        return true;
    }
    thread_local std::vector<char> scratch;
    auto const length = static_cast<std::size_t>(end - begin);
    if (scratch.size() < length)
    {
        scratch.resize(length);
    }
    std::size_t done = 0;
    while (done < length)
    {
        iovec io{scratch.data() + done, length - done};
        auto const n = ::preadv2(fd, &io, 1, static_cast<off_t>(begin + done), RWF_NOWAIT);
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n < 0)
        {
            return errno != EAGAIN; // EOPNOTSUPP and the like: cannot tell
        }
        if (n == 0)
        {
            return true; // past the end: nothing to wait for
        }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

// With `unread` set, reads only what the page cache has (preadv2 RWF_NOWAIT, 1.8.7-lm.42): a byte that is not there,
// or still being read, makes it stop with `*unread` true instead of waiting for the disk. A kernel or file system that
// cannot read that way (EOPNOTSUPP) is read as usual.
bool readAll(int fd, void* data, std::size_t size, std::uint64_t offset, bool* unread = nullptr)
{
    auto* p = static_cast<char*>(data);
    bool noWait = unread != nullptr;
    while (size > 0)
    {
        ssize_t n = 0;
        if (noWait)
        {
            iovec io{p, size};
            n = ::preadv2(fd, &io, 1, static_cast<off_t>(offset), RWF_NOWAIT);
            if (n < 0 && errno == EAGAIN)
            {
                *unread = true;
                return false;
            }
            if (n < 0 && errno == EOPNOTSUPP)
            {
                noWait = false;
                continue;
            }
        }
        else
        {
            n = ::pread(fd, p, size, static_cast<off_t>(offset));
        }
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n <= 0)
        {
            return false;
        }
        p += n;
        size -= static_cast<std::size_t>(n);
        offset += static_cast<std::uint64_t>(n);
    }
    return true;
}

bool endsWith(std::string const& text, std::string const& suffix)
{
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool isSegmentName(std::string const& name)
{
    return name.rfind("seg-", 0) == 0 && endsWith(name, ".bin");
}

// 1.0.x wrote cam<N>_seg<k>.bin, numbered from 0 on every start, and never read them.
bool isLegacyName(std::string const& name)
{
    return name.rfind("cam", 0) == 0 && name.find("_seg") != std::string::npos && endsWith(name, ".bin");
}

// seg-<TAI>.bin -> seg-<TAI>.idx
std::string indexPathOf(std::string const& segmentPath)
{
    return segmentPath.substr(0, segmentPath.size() - 4) + ".idx";
}

bool isIndexName(std::string const& name)
{
    return name.rfind("seg-", 0) == 0 && endsWith(name, ".idx");
}

// Removes segments and their index files.
void removeFiles(std::vector<std::string> const& paths)
{
    for (auto const& path : paths)
    {
        std::error_code ec;
        std::filesystem::remove(indexPathOf(path), ec);
        std::filesystem::remove(path, ec);
    }
}

// A crash may leave half of it: the reader checks its length against the record count.
void writeIndex(std::string const& segmentPath, std::uint64_t segmentBytes, std::vector<Entry> const& entries)
{
    std::vector<unsigned char> buffer(kIndexHeaderBytes + entries.size() * kIndexRecordBytes);
    std::uint64_t const count = entries.size();
    std::memcpy(buffer.data(), kIndexMagic, 4);
    std::memcpy(buffer.data() + 4, &kIndexVersion, 4);
    std::memcpy(buffer.data() + 8, &segmentBytes, 8);
    std::memcpy(buffer.data() + 16, &count, 8);
    auto* p = buffer.data() + kIndexHeaderBytes;
    for (auto const& entry : entries)
    {
        std::memcpy(p, &entry.taiNs, 8);
        std::memcpy(p + 8, &entry.offset, 8);
        std::memcpy(p + 16, &entry.jpegBytes, 4);
        std::memcpy(p + 20, &entry.audioSamples, 4);
        p += kIndexRecordBytes;
    }
    auto const path = indexPathOf(segmentPath);
    int const fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
    {
        return;
    }
    bool const ok = writeAll(fd, buffer.data(), buffer.size());
    ::close(fd);
    if (!ok)
    {
        ::unlink(path.c_str());
    }
}

// The entries of a segment of `segmentBytes` (open as `segmentFd`) from its index file; nullopt
// when there is none or it does not match the segment (then the caller reads the record headers).
std::optional<std::vector<Entry>> readIndex(std::string const& segmentPath, int segmentFd, std::uint64_t segmentBytes)
{
    int const fd = ::open(indexPathOf(segmentPath).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
    {
        return std::nullopt;
    }
    struct stat st{};
    std::vector<unsigned char> buffer;
    bool ok = ::fstat(fd, &st) == 0 && static_cast<std::uint64_t>(st.st_size) >= kIndexHeaderBytes;
    if (ok)
    {
        buffer.resize(static_cast<std::size_t>(st.st_size));
        ok = readAll(fd, buffer.data(), buffer.size(), 0);
    }
    ::close(fd);
    if (!ok)
    {
        return std::nullopt;
    }
    std::uint32_t version = 0;
    std::uint64_t indexed = 0;
    std::uint64_t count = 0;
    std::memcpy(&version, buffer.data() + 4, 4);
    std::memcpy(&indexed, buffer.data() + 8, 8);
    std::memcpy(&count, buffer.data() + 16, 8);
    if (std::memcmp(buffer.data(), kIndexMagic, 4) != 0 || version != kIndexVersion || indexed != segmentBytes || count == 0 ||
        buffer.size() != kIndexHeaderBytes + count * kIndexRecordBytes)
    {
        return std::nullopt;
    }
    std::vector<Entry> entries(count);
    auto const* p = buffer.data() + kIndexHeaderBytes;
    for (auto& entry : entries)
    {
        std::memcpy(&entry.taiNs, p, 8);
        std::memcpy(&entry.offset, p + 8, 8);
        std::memcpy(&entry.jpegBytes, p + 16, 4);
        std::memcpy(&entry.audioSamples, p + 20, 4);
        p += kIndexRecordBytes;
        if (entry.offset < kFileHeaderBytes || entry.jpegBytes > kMaxJpegBytes || entry.audioSamples > kMaxAudioSamples ||
            entry.offset + kRecordHeaderBytes + payload(entry) > segmentBytes ||
            (&entry != entries.data() && entry.taiNs <= (&entry - 1)->taiNs))
        {
            return std::nullopt;
        }
    }
    // The first and last records must be where the index says (a segment rewritten under the same name).
    for (auto const* entry : {&entries.front(), &entries.back()})
    {
        unsigned char record[kRecordHeaderBytes];
        std::uint64_t tai = 0;
        std::uint32_t jpeg = 0;
        std::uint32_t audio = 0;
        if (!readAll(segmentFd, record, sizeof(record), entry->offset))
        {
            return std::nullopt;
        }
        std::memcpy(&tai, record, 8);
        std::memcpy(&jpeg, record + 8, 4);
        std::memcpy(&audio, record + 12, 4);
        if (tai != entry->taiNs || jpeg != entry->jpegBytes || audio != entry->audioSamples)
        {
            return std::nullopt;
        }
    }
    return entries;
}
} // namespace

struct FrameRing::Impl
{
    std::string directory;
    // `directory` first, then the stripes; segment k is created in dirs[k % size] (or the next that works).
    std::vector<std::string> dirs;
    std::uint64_t retentionNs = 0;
    std::uint64_t segmentNs = 0;
    // Guards the index, segments, ranges, totals and read descriptors. Never held during a read or write.
    mutable std::mutex mutex;
    // Signalled when a frame is stored (live playout waits for the frame it is about to show).
    mutable std::condition_variable stored;
    // One writer at a time; held across the write itself.
    std::mutex writeMutex;
    std::deque<Entry> index;
    std::map<std::uint32_t, Segment> segments;
    std::uint32_t nextSegment = 0;
    std::vector<ProtectRange> ranges;
    std::uint64_t payloadTotal = 0;
    std::size_t protectedFrames = 0;
    mutable std::list<std::pair<std::uint32_t, int>> readFds;
    std::uint64_t writeFailures = 0;
    std::uint64_t failedRun = 0;
    bool runLogged = false;
    bool failedLoggedOnce = false;
    std::chrono::steady_clock::time_point failedLoggedAt{};
    std::uint64_t unloggedDrops = 0;
    double maxWriteSeconds = 0;

    // Free space (1.8.7-lm.33). Settings and hooks are set before the first push. The counters,
    // `trimmedNs` and `exhausted` are guarded by `mutex`; the log state, `hooks` and `dirVolumes` by
    // reclaimMutex (the space thread and a writer whose write failed free space).
    bool spaceManaged = false;
    std::uint64_t floorSetting = 0;
    StorageHooks hooks;
    std::vector<std::string> dirKeys;
    std::vector<std::string> dirVolumes; // the volume of each directory (its st_dev, or the hooks')

    // The rings that free space (1.8.7-lm.33): a ring short of space deletes the oldest unprotected segment
    // on its volume, whichever ring (camera) it belongs to.
    //
    // The space thread (1.8.7-lm.41, `rp-ring-space`, one for the process while a ring manages space) keeps
    // the floors: a ring that starts a segment only asks it to look (`requestFloor`), so the volume's
    // statvfs and the deletions never hold up a camera's writer. Only a write that has already failed for
    // lack of space frees what it needs itself (`makeRoom`), to write the frame again.
    //
    // Lock order: a ring's writeMutex, cleanerLife, reclaimMutex, registryMutex, then one ring's `mutex` at
    // a time; nobody takes registryMutex while holding a ring's `mutex`, and the space thread takes no
    // writeMutex. reclaimMutex runs one reclaim at a time (its log state, `dirVolumes`, the settings);
    // registryMutex guards the registry and the space thread's queue.
    static inline std::mutex registryMutex;
    static inline std::vector<Impl*> registry;
    static inline std::mutex reclaimMutex;
    static inline std::mutex cleanerLife;
    static inline std::thread cleaner;
    static inline std::condition_variable cleanerWake;
    static inline std::condition_variable cleanerIdle;
    static inline std::vector<Impl*> cleanerQueue;
    static inline bool cleanerStop = false;
    static inline bool cleanerBusy = false;
    std::uint64_t trimmedNs = 0; // the newest frame of a segment the retention or a lack of space deleted
    std::uint64_t freedSegments = 0;
    std::uint64_t freedBytes = 0;
    std::uint64_t spaceRetryCount = 0;
    bool exhausted = false;
    std::atomic<std::uint64_t> lastSegmentBytes{0}; // the segment closed last
    // Until then (steady clock, ns) frames are dropped without touching the disk: a write failed for a full volume
    // that could not be freed (1.8.7-lm.37). 0: none. Cleared when the clips change (one may have gone).
    std::atomic<std::int64_t> fullUntil{0};

    static std::int64_t steadyNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    void backOff()
    {
        if (spaceManaged)
        {
            fullUntil = steadyNs() + 500000000;
        }
    }
    std::chrono::steady_clock::time_point spaceLoggedAt{};
    bool spaceLoggedOnce = false;
    std::uint64_t spaceLogSegments = 0;
    std::uint64_t spaceLogBytes = 0;

    // The write queue (writeQueueBytes > 0): frames pushed and not yet written, oldest first, all
    // newer than the index. Guarded by `mutex`; the front one stays queued while the writer writes
    // it and leaves the queue in the same locked step that adds it to the index.
    std::uint64_t queueCapacity = 0;
    std::deque<std::shared_ptr<StoredFrame const>> queue;
    std::uint64_t queueBytes = 0;
    std::uint64_t queuePeak = 0;
    std::uint64_t queueDroppedFrames = 0;
    std::uint64_t queueFullRun = 0;
    bool writing = false; // the writer holds the front frame
    bool writerStopping = false;
    std::condition_variable writerWake;
    std::thread writer;

    // Background I/O: a finished segment's writeback and page-cache drop, and deletions. On a
    // slow disk sync_file_range blocked the recorder for about a second at every rotation.
    std::thread janitor;
    std::mutex janitorMutex;
    std::condition_variable janitorWake;
    std::vector<int> finished;
    std::vector<std::string> doomed;
    bool stopping = false;

    void janitorLoop()
    {
        // The previous finished segment, dropped from the page cache when the next one is
        // handed over (its writeback has finished by then).
        int adviseFd = -1;
        std::unique_lock lock{janitorMutex};
        for (;;)
        {
            janitorWake.wait(lock, [&] { return stopping || !finished.empty() || !doomed.empty(); });
            if (stopping && finished.empty() && doomed.empty())
            {
                break;
            }
            auto fds = std::move(finished);
            auto paths = std::move(doomed);
            finished.clear();
            doomed.clear();
            lock.unlock();
            for (int const fd : fds)
            {
                ::sync_file_range(fd, 0, 0, SYNC_FILE_RANGE_WRITE);
                if (adviseFd >= 0)
                {
                    ::posix_fadvise(adviseFd, 0, 0, POSIX_FADV_DONTNEED);
                    ::close(adviseFd);
                }
                adviseFd = fd;
            }
            removeFiles(paths);
            lock.lock();
        }
        if (adviseFd >= 0)
        {
            ::close(adviseFd);
        }
    }

    void handOver(int fd, std::vector<std::string> paths)
    {
        {
            std::lock_guard lock{janitorMutex};
            if (fd >= 0)
            {
                finished.push_back(fd);
            }
            doomed.insert(doomed.end(), std::make_move_iterator(paths.begin()), std::make_move_iterator(paths.end()));
        }
        janitorWake.notify_one();
    }

    static std::uint64_t bytesOf(StoredFrame const& frame)
    {
        return frame.jpeg.size() + frame.audio.size() * sizeof(float);
    }

    // Removes `frame` from the front of the queue (lock held).
    void dequeue(StoredFrame const* frame)
    {
        if (frame != nullptr && !queue.empty() && queue.front().get() == frame)
        {
            queueBytes -= bytesOf(*queue.front());
            queue.pop_front();
        }
    }

    void writerLoop()
    {
        std::unique_lock lock{mutex};
        for (;;)
        {
            writerWake.wait(lock, [&] { return writerStopping || !queue.empty(); });
            if (queue.empty())
            {
                break; // stopping, and everything is written
            }
            auto const frame = queue.front();
            writing = true;
            lock.unlock();
            write(*frame, frame.get());
            lock.lock();
            dequeue(frame.get()); // when write() returned before adding it
            writing = false;
            stored.notify_all();
        }
    }

    void stopWriter()
    {
        if (!writer.joinable())
        {
            return;
        }
        {
            std::lock_guard lock{mutex};
            writerStopping = true;
        }
        writerWake.notify_one();
        writer.join();
    }

    // The queued frame nearest `tai` (the earlier one on a tie); null when the queue is empty (lock held).
    std::shared_ptr<StoredFrame const> queuedNearest(std::uint64_t tai) const
    {
        if (queue.empty())
        {
            return nullptr;
        }
        auto const it = std::lower_bound(queue.begin(), queue.end(), tai, [](auto const& f, std::uint64_t v) { return f->taiNs < v; });
        if (it == queue.end())
        {
            return queue.back();
        }
        if (it == queue.begin() || (*it)->taiNs == tai)
        {
            return *it;
        }
        auto const prev = std::prev(it);
        return tai - (*prev)->taiNs <= (*it)->taiNs - tai ? *prev : *it;
    }

    // Whether the queued frame `queued` is nearer `tai` than the stored frame at `it` (lock held). On
    // a tie the stored one wins: it is the earlier.
    bool queuedIsNearer(std::shared_ptr<StoredFrame const> const& queued, std::deque<Entry>::const_iterator it, std::uint64_t tai) const
    {
        if (queued == nullptr)
        {
            return false;
        }
        if (it == index.end())
        {
            return true;
        }
        auto const distance = [tai](std::uint64_t v) { return v > tai ? v - tai : tai - v; };
        return distance(queued->taiNs) < distance(it->taiNs);
    }

    static StoredFrame copyOf(StoredFrame const& frame, bool withJpeg)
    {
        StoredFrame copy;
        copy.taiNs = frame.taiNs;
        copy.audio = frame.audio;
        if (withJpeg)
        {
            copy.jpeg = frame.jpeg;
        }
        return copy;
    }

    // Writes `frame` into the open segment (rotating first when it is due) and adds it to the index.
    // `queued`: the queue's front frame being written, which leaves the queue in the same locked step.
    bool write(StoredFrame const& frame, StoredFrame const* queued);

    ~Impl()
    {
        leaveVolumes(); // first: no other ring frees space through this one from now on
        stopWriter();
        if (janitor.joinable())
        {
            // The open segment too: the next start reads only its index.
            if (current() != nullptr)
            {
                indexJob(segments.rbegin()->first).write();
            }
            {
                std::lock_guard lock{janitorMutex};
                stopping = true;
            }
            janitorWake.notify_one();
            janitor.join();
        }
        for (auto& [seq, segment] : segments)
        {
            (void)seq;
            if (segment.writeFd >= 0)
            {
                ::close(segment.writeFd);
            }
        }
        for (auto const& [seq, fd] : readFds)
        {
            (void)seq;
            ::close(fd);
        }
    }

    std::deque<Entry>::iterator lower(std::uint64_t tai)
    {
        return std::lower_bound(index.begin(), index.end(), tai, [](Entry const& e, std::uint64_t v) { return e.taiNs < v; });
    }
    std::deque<Entry>::iterator upper(std::uint64_t tai)
    {
        return std::upper_bound(index.begin(), index.end(), tai, [](std::uint64_t v, Entry const& e) { return v < e.taiNs; });
    }
    std::deque<Entry>::const_iterator lower(std::uint64_t tai) const
    {
        return std::lower_bound(index.begin(), index.end(), tai, [](Entry const& e, std::uint64_t v) { return e.taiNs < v; });
    }
    std::deque<Entry>::const_iterator upper(std::uint64_t tai) const
    {
        return std::upper_bound(index.begin(), index.end(), tai, [](std::uint64_t v, Entry const& e) { return v < e.taiNs; });
    }

    // The entry nearest to `tai` (the earlier one on a tie); end() when the index is empty.
    std::deque<Entry>::const_iterator nearest(std::uint64_t tai) const
    {
        if (index.empty())
        {
            return index.end();
        }
        auto const it = lower(tai);
        if (it == index.end())
        {
            return std::prev(it);
        }
        if (it == index.begin() || it->taiNs == tai)
        {
            return it;
        }
        auto const prev = std::prev(it);
        return tai - prev->taiNs <= it->taiNs - tai ? prev : it;
    }

    struct IndexJob
    {
        std::string path;
        std::uint64_t bytes = 0;
        std::vector<Entry> entries;
        void write() const
        {
            writeIndex(path, bytes, entries);
        }
    };

    // The index file of segment `seq`, to write after releasing the lock (lock held).
    IndexJob indexJob(std::uint32_t seq) const
    {
        auto const& segment = segments.at(seq);
        IndexJob job;
        job.path = segment.path;
        job.bytes = segment.bytes;
        for (auto it = lower(segment.firstNs); it != index.end() && it->taiNs <= segment.lastNs; ++it)
        {
            if (it->segment == seq)
            {
                job.entries.push_back(*it);
            }
        }
        return job;
    }

    Segment* current()
    {
        if (segments.empty() || segments.rbegin()->second.writeFd < 0)
        {
            return nullptr;
        }
        return &segments.rbegin()->second;
    }

    int readFd(std::uint32_t seq) const
    {
        for (auto it = readFds.begin(); it != readFds.end(); ++it)
        {
            if (it->first == seq)
            {
                readFds.splice(readFds.begin(), readFds, it);
                return it->second;
            }
        }
        auto const segment = segments.find(seq);
        if (segment == segments.end())
        {
            return -1;
        }
        int const fd = ::open(segment->second.path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0)
        {
            return -1;
        }
        readFds.emplace_front(seq, fd);
        if (readFds.size() > kReadDescriptors)
        {
            ::close(readFds.back().second);
            readFds.pop_back();
        }
        return fd;
    }

    void dropReadFd(std::uint32_t seq)
    {
        for (auto it = readFds.begin(); it != readFds.end(); ++it)
        {
            if (it->first == seq)
            {
                ::close(it->second);
                readFds.erase(it);
                return;
            }
        }
    }

    // Reads `entry` (held under `lock`) and releases the lock before the reads: they use a
    // duplicate descriptor, which stays valid when the cache closes its own or the segment
    // is deleted.
    // With `unread` set, only from the page cache (readAll): nullopt and `*unread` when a byte is not there.
    std::optional<StoredFrame> load(Entry const& entry, std::unique_lock<std::mutex>& lock, bool withJpeg, bool* unread = nullptr) const
    {
        Entry const copy = entry;
        int const cached = readFd(copy.segment);
        int const fd = cached < 0 ? -1 : ::fcntl(cached, F_DUPFD_CLOEXEC, 0);
        lock.unlock();
        if (fd < 0)
        {
            return std::nullopt;
        }
        StoredFrame frame;
        frame.taiNs = copy.taiNs;
        frame.protect = copy.protect;
        frame.audio.resize(copy.audioSamples);
        auto const data = copy.offset + kRecordHeaderBytes;
        bool ok = readAll(fd, frame.audio.data(), frame.audio.size() * sizeof(float), data + copy.jpegBytes, unread);
        if (ok && withJpeg)
        {
            frame.jpeg.resize(copy.jpegBytes);
            ok = readAll(fd, frame.jpeg.data(), frame.jpeg.size(), data, unread);
        }
        ::close(fd);
        if (!ok)
        {
            return std::nullopt;
        }
        return frame;
    }

    void setProtect(Entry& entry, bool value)
    {
        if (entry.protect == value)
        {
            return;
        }
        entry.protect = value;
        if (value)
        {
            ++protectedFrames;
        }
        else
        {
            --protectedFrames;
        }
    }

    // Counts a frame that could not be written and logs the first one of a run.
    // A run's first failure is logged at most once a minute (1.8.7-lm.37): on a volume full of clips writes fail and
    // recover by turns, and each run logged a pair. The runs not logged meanwhile are summed into the next one logged.
    void failed(char const* event, std::string const& path, int error)
    {
        ++writeFailures;
        if (failedRun++ == 0)
        {
            auto const now = std::chrono::steady_clock::now();
            runLogged = !failedLoggedOnce || now - failedLoggedAt >= std::chrono::minutes(1);
            if (runLogged)
            {
                LogFields fields{{"path", path}, {"error", std::strerror(error)}};
                if (unloggedDrops > 0)
                {
                    fields.emplace_back("dropped_since_last_log", std::to_string(unloggedDrops));
                }
                logError(event, fields);
                failedLoggedAt = now;
                failedLoggedOnce = true;
                unloggedDrops = 0;
            }
        }
    }

    void recovered()
    {
        if (failedRun > 0)
        {
            if (runLogged)
            {
                logInfo("segment_write_recovered", {{"directory", directory}, {"dropped", std::to_string(failedRun)}});
            }
            else
            {
                unloggedDrops += failedRun;
            }
            failedRun = 0;
        }
    }

    // Returns whether the index file was used.
    bool loadSegment(std::filesystem::path const& path)
    {
        int const fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0)
        {
            return false;
        }
        struct stat st{};
        char header[kFileHeaderBytes];
        bool const valid = ::fstat(fd, &st) == 0 && static_cast<std::uint64_t>(st.st_size) >= kFileHeaderBytes &&
                           readAll(fd, header, sizeof(header), 0) && std::memcmp(header, kMagic, sizeof(kMagic)) == 0;
        auto const size = static_cast<std::uint64_t>(st.st_size);
        std::uint32_t const seq = nextSegment++;
        Segment segment;
        segment.path = path.string();
        segment.dir = dirIndexOf(segment.path);
        segment.bytes = kFileHeaderBytes;
        bool any = false;
        auto const add = [&](Entry entry) {
            if (index.empty() || entry.taiNs > index.back().taiNs)
            {
                entry.segment = seq;
                index.push_back(entry);
                payloadTotal += payload(entry);
                if (!any)
                {
                    segment.firstNs = entry.taiNs;
                }
                segment.lastNs = entry.taiNs;
                any = true;
            }
        };
        if (auto const indexed = valid ? readIndex(segment.path, fd, size) : std::nullopt)
        {
            for (auto const& entry : *indexed)
            {
                add(entry);
            }
            segment.bytes = size;
            ::close(fd);
            if (any)
            {
                segments.emplace(seq, std::move(segment));
            }
            else
            {
                removeFiles({path.string()});
            }
            return true;
        }
        std::vector<Entry> scanned;
        std::uint64_t offset = kFileHeaderBytes;
        while (valid && offset + kRecordHeaderBytes <= size)
        {
            unsigned char record[kRecordHeaderBytes];
            if (!readAll(fd, record, sizeof(record), offset))
            {
                break;
            }
            Entry entry;
            std::memcpy(&entry.taiNs, record, 8);
            std::memcpy(&entry.jpegBytes, record + 8, 4);
            std::memcpy(&entry.audioSamples, record + 12, 4);
            auto const end = offset + kRecordHeaderBytes + payload(entry);
            // A record cut off by a crash or a full disk ends the segment.
            if (entry.jpegBytes > kMaxJpegBytes || entry.audioSamples > kMaxAudioSamples || end > size)
            {
                break;
            }
            entry.offset = offset;
            if (scanned.empty() || entry.taiNs > scanned.back().taiNs)
            {
                scanned.push_back(entry);
            }
            add(entry);
            offset = end;
            segment.bytes = end;
        }
        ::close(fd);
        if (!any)
        {
            removeFiles({path.string()});
            return false;
        }
        // Indexed for the next start, unless a cut-off record ends the file (the index must cover it all).
        if (segment.bytes == size)
        {
            writeIndex(segment.path, size, scanned);
        }
        segments.emplace(seq, std::move(segment));
        return false;
    }

    void scan()
    {
        std::vector<std::filesystem::path> files;
        std::vector<std::filesystem::path> indexFiles;
        int legacy = 0;
        for (auto const& dir : dirs)
        {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        for (auto const& item : std::filesystem::directory_iterator(dir, ec))
        {
            auto const name = item.path().filename().string();
            if (isLegacyName(name))
            {
                std::error_code removeError;
                std::filesystem::remove(item.path(), removeError);
                ++legacy;
            }
            else if (isSegmentName(name))
            {
                files.push_back(item.path());
            }
            else if (isIndexName(name))
            {
                indexFiles.push_back(item.path());
            }
        }
        }
        // An index whose segment is gone (deleted by hand, or by an older version).
        for (auto const& path : indexFiles)
        {
            auto segment = path;
            segment.replace_extension(".bin");
            std::error_code existsError;
            if (!std::filesystem::exists(segment, existsError))
            {
                std::error_code removeError;
                std::filesystem::remove(path, removeError);
            }
        }
        if (legacy > 0)
        {
            logInfo("legacy_segments_removed", {{"directory", directory}, {"files", std::to_string(legacy)}});
        }
        // seg-<20-digit TAI>.bin: name order is time order, over all the directories.
        std::sort(files.begin(), files.end(), [](auto const& a, auto const& b) {
            return std::pair{a.filename(), a} < std::pair{b.filename(), b};
        });
        std::size_t indexed = 0;
        for (auto const& path : files)
        {
            indexed += loadSegment(path) ? 1 : 0;
        }
        if (!index.empty())
        {
            logInfo("buffer_reopened", {{"directory", directory}, {"segments", std::to_string(segments.size())},
                {"indexed", std::to_string(indexed)}, {"frames", std::to_string(index.size())}});
        }
    }

    // Drops expired, unprotected segments from the index (lock held) and returns their
    // files, which the caller deletes after releasing the lock.
    std::vector<std::string> retain()
    {
        std::vector<std::string> expired;
        if (index.empty() || retentionNs == 0 || index.back().taiNs <= retentionNs)
        {
            return expired;
        }
        auto const cutoff = index.back().taiNs - retentionNs;
        for (auto it = segments.begin(); it != segments.end();)
        {
            auto& segment = it->second;
            if (segment.writeFd >= 0 || segment.lastNs >= cutoff || overlaps(ranges, segment.firstNs, segment.lastNs))
            {
                ++it;
                continue;
            }
            expired.push_back(dropSegment(it));
        }
        return expired;
    }

    // Takes the segment at `it` out of the index with its frames (lock held), moves `it` on and
    // returns its file, which the caller deletes. The buffer starts after it from now on.
    std::string dropSegment(std::map<std::uint32_t, Segment>::iterator& it)
    {
        auto const seq = it->first;
        auto const& segment = it->second;
        auto const first = lower(segment.firstNs);
        auto const last = upper(segment.lastNs);
        auto const kept = std::remove_if(first, last, [&](Entry const& entry) {
            if (entry.segment != seq)
            {
                return false;
            }
            payloadTotal -= payload(entry);
            return true;
        });
        index.erase(kept, last);
        dropReadFd(seq);
        trimmedNs = std::max(trimmedNs, segment.lastNs);
        auto path = segment.path;
        it = segments.erase(it);
        return path;
    }

    // The first frame after the newest deleted segment (lock held); 0 when there is none.
    std::uint64_t bufferStart() const
    {
        auto const it = trimmedNs == 0 ? index.begin() : upper(trimmedNs);
        if (it != index.end())
        {
            return it->taiNs;
        }
        return queue.empty() ? 0 : queue.front()->taiNs;
    }

    std::optional<VolumeSpace> volumeSpace(std::string const& dir) const
    {
        if (hooks.space)
        {
            return hooks.space(dir);
        }
        struct statvfs st{};
        if (::statvfs(dir.c_str(), &st) != 0)
        {
            return std::nullopt;
        }
        auto const unit = static_cast<std::uint64_t>(st.f_frsize);
        return VolumeSpace{static_cast<std::uint64_t>(st.f_bavail) * unit, static_cast<std::uint64_t>(st.f_blocks) * unit};
    }

    // The free bytes a volume keeps: the setting, or 1 % of it (1–20 GiB, at most a quarter of it).
    std::uint64_t floorOf(VolumeSpace const& space) const
    {
        if (floorSetting > 0)
        {
            return floorSetting;
        }
        constexpr std::uint64_t kGiB = 1ull << 30;
        return std::min(std::clamp(space.totalBytes / 100, kGiB, 20 * kGiB), space.totalBytes / 4);
    }

    // The index of the directory holding `path` (0 when none matches).
    std::size_t dirIndexOf(std::string const& path) const
    {
        auto const key = dirKey(std::filesystem::path(path).parent_path());
        for (std::size_t k = 0; k < dirKeys.size(); ++k)
        {
            if (dirKeys[k] == key)
            {
                return k;
            }
        }
        return 0;
    }

    std::string volumeOf(std::string const& dir) const
    {
        if (hooks.volume)
        {
            return hooks.volume(dir);
        }
        struct stat st{};
        return ::stat(dir.c_str(), &st) == 0 ? std::to_string(static_cast<unsigned long long>(st.st_dev)) : "path:" + dirKey(dir);
    }

    // Joins the registry (again, with the volumes as they are now). writeMutex held.
    // reclaimMutex held.
    void joinVolumes()
    {
        dirVolumes.clear();
        for (auto const& dir : dirs)
        {
            dirVolumes.push_back(volumeOf(dir));
        }
        std::lock_guard reg{registryMutex};
        if (std::find(registry.begin(), registry.end(), this) == registry.end())
        {
            registry.push_back(this);
        }
    }

    // Starts the space thread if it is not running. cleanerLife held.
    static void startCleaner()
    {
        if (!cleaner.joinable())
        {
            cleanerStop = false;
            cleaner = std::thread([] { cleanerLoop(); });
        }
    }

    // The space thread: keeps the floors of the rings that started a segment, one at a time.
    static void cleanerLoop()
    {
        pthread_setname_np(pthread_self(), "rp-ring-space");
        std::unique_lock reg{registryMutex};
        for (;;)
        {
            cleanerWake.wait(reg, [] { return cleanerStop || !cleanerQueue.empty(); });
            if (cleanerStop)
            {
                break;
            }
            auto* const ring = cleanerQueue.front();
            cleanerQueue.erase(cleanerQueue.begin());
            cleanerBusy = true;
            reg.unlock();
            {
                // A ring leaves under reclaimMutex, so one still registered here stays until keepFloor ends.
                std::lock_guard reclaiming{reclaimMutex};
                bool registered = false;
                {
                    std::lock_guard again{registryMutex};
                    registered = std::find(registry.begin(), registry.end(), ring) != registry.end();
                }
                if (registered)
                {
                    ring->keepFloor();
                }
            }
            reg.lock();
            cleanerBusy = false;
            cleanerIdle.notify_all();
        }
    }

    // Asks the space thread to keep this ring's floors (at a new segment). Does not wait.
    void requestFloor()
    {
        if (!spaceManaged)
        {
            return;
        }
        {
            std::lock_guard reg{registryMutex};
            if (std::find(cleanerQueue.begin(), cleanerQueue.end(), this) != cleanerQueue.end())
            {
                return;
            }
            cleanerQueue.push_back(this);
        }
        cleanerWake.notify_one();
    }

    void leaveVolumes()
    {
        std::lock_guard life{cleanerLife};
        bool last = false;
        {
            std::lock_guard reclaiming{reclaimMutex};
            std::lock_guard reg{registryMutex};
            registry.erase(std::remove(registry.begin(), registry.end(), this), registry.end());
            cleanerQueue.erase(std::remove(cleanerQueue.begin(), cleanerQueue.end(), this), cleanerQueue.end());
            last = registry.empty();
            cleanerIdle.notify_all();
            if (last)
            {
                cleanerStop = true;
            }
        }
        if (last && cleaner.joinable())
        {
            cleanerWake.notify_all();
            cleaner.join();
        }
    }

    // This ring's oldest finished segment on `volume` that no clip touches (lock held); end() when none.
    std::map<std::uint32_t, Segment>::iterator oldestFree(std::string const& volume)
    {
        for (auto it = segments.begin(); it != segments.end(); ++it)
        {
            auto const& segment = it->second;
            if (segment.writeFd < 0 && segment.dir < dirVolumes.size() && dirVolumes[segment.dir] == volume &&
                !overlaps(ranges, segment.firstNs, segment.lastNs))
            {
                return it;
            }
        }
        return segments.end();
    }

    // Deletes the oldest finished segments on the volume of dirs[k] that no clip touches, of any ring on
    // it (the oldest material goes first, whichever camera it is), until `need` bytes are freed, at once
    // (the caller needs the space now). Returns the bytes freed. reclaimMutex held.
    std::uint64_t reclaim(std::size_t k, std::uint64_t need, char const* reason, std::optional<VolumeSpace> space)
    {
        std::vector<std::string> paths;
        std::uint64_t bytes = 0;
        std::uint64_t start = 0;
        std::uint64_t newest = 0;
        bool newlyExhausted = false;
        bool recoveredNow = false;
        std::uint64_t kept = 0;
        {
            std::lock_guard reg{registryMutex};
            auto const volume = dirVolumes.at(k);
            while (bytes < need)
            {
                Impl* owner = nullptr;
                std::uint64_t firstNs = 0;
                for (auto* ring : registry)
                {
                    std::lock_guard lock{ring->mutex};
                    auto const it = ring->oldestFree(volume);
                    if (it != ring->segments.end() && (owner == nullptr || it->second.firstNs < firstNs))
                    {
                        owner = ring;
                        firstNs = it->second.firstNs;
                    }
                }
                if (owner == nullptr)
                {
                    break;
                }
                std::lock_guard lock{owner->mutex};
                auto it = owner->oldestFree(volume);
                if (it == owner->segments.end())
                {
                    continue; // gone meanwhile (its retention): look again
                }
                auto const segmentBytes = it->second.bytes;
                bytes += segmentBytes;
                paths.push_back(owner->dropSegment(it));
                owner->freedSegments += 1;
                owner->freedBytes += segmentBytes;
            }
        }
        {
            std::lock_guard lock{mutex};
            // Exhausted: what it needed could not be freed, only clips' segments are left on the volume (or nothing it
            // may delete). Not "nothing freed" (1.8.7-lm.37): with the volume full of clips each new segment frees the
            // one before it, and the state (and its log) flapped at every segment.
            bool const short_ = bytes < need;
            newlyExhausted = short_ && !exhausted;
            recoveredNow = !short_ && exhausted;
            exhausted = short_;
            start = bufferStart();
            newest = index.empty() ? 0 : index.back().taiNs;
            for (auto const& [seq, segment] : segments)
            {
                (void)seq;
                kept += segment.bytes;
            }
        }
        for (auto const& path : paths)
        {
            ::unlink(indexPathOf(path).c_str());
            ::unlink(path.c_str());
        }
        std::vector<std::pair<std::string, std::string>> fields{{"directory", dirs[k]}, {"reason", reason}};
        if (space)
        {
            fields.emplace_back("free_bytes", std::to_string(space->freeBytes));
            fields.emplace_back("floor_bytes", std::to_string(floorOf(*space)));
        }
        if (newlyExhausted)
        {
            fields.emplace_back("kept_bytes", std::to_string(kept));
            logError("storage_space_exhausted", fields); // only segments clips keep are left: the recording stops when the volume is full
        }
        else if (recoveredNow)
        {
            logInfo("storage_space_recovered", {{"directory", dirs[k]}});
        }
        if (!paths.empty())
        {
            spaceLogSegments += paths.size();
            spaceLogBytes += bytes;
            auto const now = std::chrono::steady_clock::now();
            if (!spaceLoggedOnce || now - spaceLoggedAt >= std::chrono::minutes(1))
            {
                fields.emplace_back("segments", std::to_string(spaceLogSegments));
                fields.emplace_back("bytes", std::to_string(spaceLogBytes));
                fields.emplace_back("buffer_s", std::to_string(newest > start && start != 0 ? (newest - start) / 1000000000ull : 0));
                fields.emplace_back("retention_s", std::to_string(retentionNs / 1000000000ull));
                logWarn("storage_space_freed", fields); // the buffer is shorter than set
                spaceLoggedAt = now;
                spaceLoggedOnce = true;
                spaceLogSegments = 0;
                spaceLogBytes = 0;
            }
        }
        return bytes;
    }

    // After each new segment, on the space thread: every volume below its floor gets its shortfall back, and
    // at least what the segment closed last took (the oldest segments on the volume, of any ring).
    // reclaimMutex held.
    void keepFloor()
    {
        if (!spaceManaged)
        {
            return;
        }
        bool low = false;
        for (std::size_t k = 0; k < dirs.size(); ++k)
        {
            auto const space = volumeSpace(dirs[k]);
            if (!space)
            {
                continue;
            }
            auto const floor = floorOf(*space);
            if (space->freeBytes >= floor)
            {
                continue;
            }
            low = true;
            reclaim(k, std::max(floor - space->freeBytes, lastSegmentBytes.load()), "floor", space);
        }
        if (!low)
        {
            bool wasExhausted = false;
            {
                std::lock_guard lock{mutex};
                wasExhausted = exhausted;
                exhausted = false;
            }
            if (wasExhausted)
            {
                logInfo("storage_space_recovered", {{"directory", directory}});
            }
        }
    }

    // A write of `bytes` into `path` failed for a full volume: frees what it needs, the floor and at
    // least a segment's worth, on the writer (it writes the frame again at once). Returns the bytes freed.
    // writeMutex held.
    std::uint64_t makeRoom(std::string const& path, std::uint64_t bytes)
    {
        if (!spaceManaged)
        {
            return 0;
        }
        std::lock_guard reclaiming{reclaimMutex};
        auto const key = dirKey(std::filesystem::path(path).parent_path());
        std::size_t k = 0;
        while (k + 1 < dirs.size() && dirKeys[k] != key)
        {
            ++k;
        }
        auto const space = volumeSpace(dirs[k]);
        auto need = std::max(lastSegmentBytes.load(), bytes);
        if (space)
        {
            auto const want = floorOf(*space) + bytes;
            need = std::max(need, want > space->freeBytes ? want - space->freeBytes : 0);
        }
        return reclaim(k, need, "full", space);
    }

    // Starts a new segment at `tai`. Called with writeMutex held; takes the lock only
    // to swap the segments, and hands the finished one to the janitor.
    bool rotate(std::uint64_t tai)
    {
        int previous = -1;
        std::optional<IndexJob> job;
        {
            std::lock_guard lock{mutex};
            if (auto* open = current())
            {
                previous = open->writeFd;
                open->writeFd = -1;
                lastSegmentBytes = open->bytes;
                job = indexJob(segments.rbegin()->first);
            }
        }
        if (previous >= 0)
        {
            // Here rather than on the janitor: rotate already creates a file, and nothing is
            // written into the directory in the background.
            job->write();
            handOver(previous, {});
        }
        requestFloor();
        char name[48];
        std::snprintf(name, sizeof(name), "seg-%020llu.bin", static_cast<unsigned long long>(tai));
        std::uint32_t seq = 0;
        {
            std::lock_guard lock{mutex};
            seq = nextSegment;
        }
        // The stripe of this segment, or the next one that takes it (a full or failed volume).
        std::string path;
        int fd = -1;
        for (std::size_t k = 0; k < dirs.size() && fd < 0; ++k)
        {
            path = dirs[(seq + k) % dirs.size()] + "/" + name;
            // A full volume gets one more try once space is freed (1.8.7-lm.33).
            for (int attempt = 0; attempt < 2 && fd < 0; ++attempt)
            {
                char const* event = "segment_open_failed";
                int error = 0;
                fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
                if (fd < 0)
                {
                    error = errno;
                }
                else if (int const injected = hooks.beforeWrite ? hooks.beforeWrite(path, kFileHeaderBytes) : 0;
                         injected != 0 || !writeAll(fd, kMagic, sizeof(kMagic)) || !writeAll(fd, &kVersion, sizeof(kVersion)))
                {
                    error = injected != 0 ? injected : errno;
                    event = "segment_write_failed";
                    ::close(fd);
                    fd = -1;
                    // On a full disk every frame would otherwise leave an empty file behind.
                    ::unlink(path.c_str());
                }
                if (fd >= 0)
                {
                    break;
                }
                if (attempt == 0 && spaceError(error) && makeRoom(path, kFileHeaderBytes) > 0)
                {
                    continue;
                }
                std::lock_guard lock{mutex};
                if (k + 1 == dirs.size())
                {
                    failed(event, path, error);
                    if (spaceError(error))
                    {
                        backOff();
                    }
                    return false;
                }
                logWarn("segment_stripe_skipped", {{"path", path}, {"error", std::strerror(error)}});
                break;
            }
        }
        Segment segment;
        segment.path = path;
        segment.firstNs = tai;
        segment.lastNs = tai;
        segment.bytes = kFileHeaderBytes;
        segment.writeFd = fd;
        segment.dir = dirIndexOf(path);
        std::vector<std::string> expired;
        {
            std::lock_guard lock{mutex};
            segments.emplace(nextSegment++, std::move(segment));
            expired = retain();
        }
        handOver(-1, std::move(expired));
        return true;
    }
};

FrameRing::FrameRing(std::string directory, std::uint64_t retentionNs, int segmentSeconds, std::uint64_t writeQueueBytes,
    std::vector<std::string> stripes)
    : impl_(std::make_unique<Impl>())
{
    impl_->directory = std::move(directory);
    impl_->dirs.push_back(impl_->directory);
    for (auto& stripe : stripes)
    {
        if (!stripe.empty() && std::find(impl_->dirs.begin(), impl_->dirs.end(), stripe) == impl_->dirs.end())
        {
            impl_->dirs.push_back(std::move(stripe));
        }
    }
    for (auto const& dir : impl_->dirs)
    {
        impl_->dirKeys.push_back(dirKey(dir));
    }
    impl_->retentionNs = retentionNs;
    impl_->segmentNs = static_cast<std::uint64_t>(std::max(1, segmentSeconds)) * 1000000000ull;
    impl_->queueCapacity = writeQueueBytes;
    impl_->scan();
    impl_->janitor = std::thread([impl = impl_.get()] { impl->janitorLoop(); });
    if (writeQueueBytes > 0)
    {
        impl_->writer = std::thread([impl = impl_.get()] {
            pthread_setname_np(pthread_self(), "rp-ring-write");
            impl->writerLoop();
        });
    }
}

FrameRing::~FrameRing() = default;
FrameRing::FrameRing(FrameRing&&) noexcept = default;
FrameRing& FrameRing::operator=(FrameRing&&) noexcept = default;

bool FrameRing::push(StoredFrame frame)
{
    auto& d = *impl_;
    if (d.queueCapacity == 0)
    {
        return d.write(frame, nullptr);
    }
    auto const bytes = Impl::bytesOf(frame);
    {
        std::lock_guard lock{d.mutex};
        auto const tai = frame.taiNs;
        auto const newest = !d.queue.empty() ? d.queue.back()->taiNs : d.index.empty() ? 0 : d.index.back().taiNs;
        if (tai < newest)
        {
            return false;
        }
        // The same TAI again replaces the newest frame, unless a clip protects it. A queued one not being
        // written is replaced in the queue; otherwise write() replaces it in the index.
        bool const writingLast = d.writing && d.queue.size() == 1;
        if (tai == newest && !d.queue.empty() && !writingLast)
        {
            if (covered(d.ranges, tai))
            {
                return false;
            }
            d.queueBytes -= Impl::bytesOf(*d.queue.back());
            d.queue.pop_back();
        }
        if (d.queueBytes + bytes > d.queueCapacity)
        {
            ++d.queueDroppedFrames;
            if (d.queueFullRun++ == 0)
            {
                logWarn("write_queue_full", {{"directory", d.directory}, {"queued_bytes", std::to_string(d.queueBytes)}});
            }
            return false;
        }
        if (d.queueFullRun > 0)
        {
            logInfo("write_queue_recovered", {{"directory", d.directory}, {"dropped", std::to_string(d.queueFullRun)}});
            d.queueFullRun = 0;
        }
        d.queue.push_back(std::make_shared<StoredFrame const>(std::move(frame)));
        d.queueBytes += bytes;
        d.queuePeak = std::max(d.queuePeak, d.queueBytes);
        d.stored.notify_all();
    }
    d.writerWake.notify_one();
    return true;
}

bool FrameRing::Impl::write(StoredFrame const& frame, StoredFrame const* queued)
{
    auto& d = *this;
    std::lock_guard writer{d.writeMutex};
    // The volume is full and nothing could be freed: the frame is lost without a file made and deleted for it.
    if (auto const until = d.fullUntil.load(); until != 0 && Impl::steadyNs() < until)
    {
        std::lock_guard lock{d.mutex};
        d.failed("segment_write_failed", d.directory, ENOSPC);
        return false;
    }
    auto const tai = frame.taiNs;
    bool replace = false;
    bool open = false;
    {
        std::lock_guard lock{d.mutex};
        if (!d.index.empty() && tai <= d.index.back().taiNs)
        {
            if (tai < d.index.back().taiNs || d.index.back().protect)
            {
                return false;
            }
            replace = true;
        }
        auto const* segment = d.current();
        open = segment != nullptr && tai <= segment->firstNs + d.segmentNs;
    }
    if (!open && !d.rotate(tai))
    {
        return false;
    }
    // Only this writer closes or rotates the open segment, so it stays valid unlocked.
    int fd = -1;
    std::string path;
    Entry entry;
    {
        std::lock_guard lock{d.mutex};
        auto const* segment = d.current();
        fd = segment->writeFd;
        path = segment->path;
        entry.offset = segment->bytes;
        entry.segment = d.segments.rbegin()->first;
    }
    entry.taiNs = tai;
    entry.jpegBytes = static_cast<std::uint32_t>(frame.jpeg.size());
    entry.audioSamples = static_cast<std::uint32_t>(frame.audio.size());
    unsigned char record[kRecordHeaderBytes];
    std::memcpy(record, &entry.taiNs, 8);
    std::memcpy(record + 8, &entry.jpegBytes, 4);
    std::memcpy(record + 12, &entry.audioSamples, 4);
    auto const started = std::chrono::steady_clock::now();
    auto const recordBytes = kRecordHeaderBytes + payload(entry);
    int error = 0;
    auto const writeRecord = [&] {
        if (d.hooks.beforeWrite)
        {
            if (int const injected = d.hooks.beforeWrite(path, recordBytes); injected != 0)
            {
                error = injected;
                return false;
            }
        }
        bool const done = writeAll(fd, record, sizeof(record)) && writeAll(fd, frame.jpeg.data(), frame.jpeg.size()) &&
                          writeAll(fd, frame.audio.data(), frame.audio.size() * sizeof(float));
        error = done ? 0 : errno;
        return done;
    };
    bool ok = writeRecord();
    bool retried = false;
    // A full volume (1.8.7-lm.33): cut the partial record off, free space and write it once more.
    if (!ok && spaceError(error) && d.spaceManaged && ::ftruncate(fd, static_cast<off_t>(entry.offset)) == 0 &&
        ::lseek(fd, static_cast<off_t>(entry.offset), SEEK_SET) >= 0 && d.makeRoom(path, recordBytes) > 0)
    {
        ok = writeRecord();
        retried = ok;
    }
    auto const took = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    std::unique_lock lock{d.mutex};
    d.maxWriteSeconds = std::max(d.maxWriteSeconds, took);
    d.spaceRetryCount += retried ? 1 : 0;
    auto& segment = d.segments.at(entry.segment);
    if (!ok)
    {
        // The segment may now end in a partial record: close it; the next frame opens a new one.
        d.failed("segment_write_failed", path, error);
        ::close(fd);
        segment.writeFd = -1;
        if (spaceError(error))
        {
            d.backOff();
        }
        // Without a frame it is only a header: deleted, not left for the space it holds (1.8.7-lm.37).
        if (segment.bytes == kFileHeaderBytes)
        {
            d.dropReadFd(entry.segment);
            d.segments.erase(entry.segment);
            lock.unlock();
            ::unlink(path.c_str());
        }
        return false;
    }
    d.recovered();
    segment.bytes += kRecordHeaderBytes + payload(entry);
    segment.lastNs = tai;
    if (replace && !d.index.empty() && d.index.back().taiNs == tai)
    {
        d.setProtect(d.index.back(), false);
        d.payloadTotal -= payload(d.index.back());
        d.index.pop_back();
    }
    d.index.push_back(entry);
    d.payloadTotal += payload(entry);
    d.setProtect(d.index.back(), covered(d.ranges, tai));
    d.dequeue(queued);
    d.stored.notify_all();
    return true;
}

void FrameRing::protect(std::uint64_t beginNs, std::uint64_t endNs)
{
    auto& d = *impl_;
    std::lock_guard lock{d.mutex};
    if (endNs < beginNs)
    {
        std::swap(beginNs, endNs);
    }
    d.ranges.push_back(ProtectRange{beginNs, endNs});
    d.fullUntil = 0;
    for (auto it = d.lower(beginNs); it != d.index.end() && it->taiNs <= endNs; ++it)
    {
        d.setProtect(*it, true);
    }
}

void FrameRing::unprotect(std::uint64_t beginNs, std::uint64_t endNs)
{
    auto& d = *impl_;
    std::lock_guard lock{d.mutex};
    if (endNs < beginNs)
    {
        std::swap(beginNs, endNs);
    }
    // One range only: two clips can protect the same range, and deleting one keeps the other.
    auto const match = std::find_if(
        d.ranges.begin(), d.ranges.end(), [&](ProtectRange const& range) { return range.beginNs == beginNs && range.endNs == endNs; });
    if (match != d.ranges.end())
    {
        d.ranges.erase(match);
    }
    d.fullUntil = 0; // a clip gone may free space: try at once
    for (auto it = d.lower(beginNs); it != d.index.end() && it->taiNs <= endNs; ++it)
    {
        d.setProtect(*it, covered(d.ranges, it->taiNs));
    }
}

void FrameRing::enforceRetention()
{
    auto& d = *impl_;
    std::vector<std::string> expired;
    {
        std::lock_guard lock{d.mutex};
        expired = d.retain();
    }
    d.handOver(-1, std::move(expired));
}

std::size_t FrameRing::discardFrom(std::uint64_t beginNs)
{
    auto& d = *impl_;
    std::size_t removed = 0;
    {
        // Queued frames from `beginNs` on go without being written; the one being written is handled below.
        std::lock_guard lock{d.mutex};
        while (!d.queue.empty() && d.queue.back()->taiNs >= beginNs && !(d.writing && d.queue.size() == 1))
        {
            d.queueBytes -= Impl::bytesOf(*d.queue.back());
            d.queue.pop_back();
            ++removed;
        }
    }
    // No push meanwhile: it could write into the open segment being removed.
    std::lock_guard writer{d.writeMutex};
    std::vector<std::string> doomed;
    int openFd = -1;
    {
        std::lock_guard lock{d.mutex};
        for (auto it = d.segments.begin(); it != d.segments.end();)
        {
            auto& segment = it->second;
            if (segment.firstNs < beginNs || overlaps(d.ranges, segment.firstNs, segment.lastNs))
            {
                ++it;
                continue;
            }
            auto const seq = it->first;
            auto const first = d.lower(segment.firstNs);
            auto const last = d.upper(segment.lastNs);
            auto const kept = std::remove_if(first, last, [&](Entry const& entry) {
                if (entry.segment != seq)
                {
                    return false;
                }
                d.payloadTotal -= payload(entry);
                ++removed;
                return true;
            });
            d.index.erase(kept, last);
            d.dropReadFd(seq);
            if (segment.writeFd >= 0)
            {
                openFd = segment.writeFd; // the next push opens a new segment
            }
            doomed.push_back(segment.path);
            it = d.segments.erase(it);
        }
    }
    if (openFd >= 0)
    {
        ::close(openFd);
    }
    // Deleted now, under the write lock: the next segment may get the same name (its first frame's
    // TAI), and the janitor's later delete would remove the new file.
    for (auto const& path : doomed)
    {
        ::unlink(indexPathOf(path).c_str());
        ::unlink(path.c_str());
    }
    return removed;
}

bool FrameRing::isProtected(std::uint64_t taiNs) const
{
    std::lock_guard lock{impl_->mutex};
    return covered(impl_->ranges, taiNs);
}

std::optional<StoredFrame> FrameRing::findNearest(std::uint64_t taiNs) const
{
    auto const& d = *impl_;
    std::unique_lock lock{d.mutex};
    auto const it = d.nearest(taiNs);
    if (auto const queued = d.queuedNearest(taiNs); d.queuedIsNearer(queued, it, taiNs))
    {
        lock.unlock();
        return Impl::copyOf(*queued, true);
    }
    if (it == d.index.end())
    {
        return std::nullopt;
    }
    return d.load(*it, lock, true);
}

std::optional<StoredFrame> FrameRing::findNearestCached(std::uint64_t taiNs, bool& unread) const
{
    auto const& d = *impl_;
    unread = false;
    std::unique_lock lock{d.mutex};
    auto const it = d.nearest(taiNs);
    if (auto const queued = d.queuedNearest(taiNs); d.queuedIsNearer(queued, it, taiNs))
    {
        lock.unlock();
        return Impl::copyOf(*queued, true);
    }
    if (it == d.index.end())
    {
        return std::nullopt;
    }
    return d.load(*it, lock, true, &unread);
}

std::uint64_t FrameRing::prefetch(std::uint64_t fromNs, std::uint64_t toNs) const
{
    auto const& d = *impl_;
    // One byte range per segment: a segment's frames are stored one after the other.
    struct Range
    {
        int fd = -1;
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
    };
    std::vector<Range> ranges;
    {
        std::unique_lock lock{d.mutex};
        std::uint32_t segment = 0;
        for (auto it = d.lower(fromNs); it != d.index.end() && it->taiNs <= toNs; ++it)
        {
            auto const end = it->offset + kRecordHeaderBytes + payload(*it);
            if (!ranges.empty() && it->segment == segment)
            {
                ranges.back().end = std::max(ranges.back().end, end);
                continue;
            }
            int const cached = d.readFd(it->segment);
            segment = it->segment;
            ranges.push_back({cached < 0 ? -1 : ::fcntl(cached, F_DUPFD_CLOEXEC, 0), it->offset, end});
        }
    }
    // All of it to the kernel first: its reads go out together (a network volume's latency is paid about once, not
    // once per MiB), then the reads below wait for what is still in flight.
    for (auto const& range : ranges)
    {
        if (range.fd >= 0)
        {
            ::posix_fadvise(range.fd, static_cast<off_t>(range.begin), static_cast<off_t>(range.end - range.begin), POSIX_FADV_WILLNEED);
        }
    }
    std::uint64_t read = 0;
    std::vector<char> buffer(1u << 20);
    for (auto const& range : ranges)
    {
        if (range.fd < 0)
        {
            continue;
        }
        for (auto offset = range.begin; offset < range.end;)
        {
            auto const size = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), range.end - offset));
            auto const n = ::pread(range.fd, buffer.data(), size, static_cast<off_t>(offset));
            if (n < 0 && errno == EINTR)
            {
                continue;
            }
            if (n <= 0)
            {
                break;
            }
            offset += static_cast<std::uint64_t>(n);
            read += static_cast<std::uint64_t>(n);
        }
        ::close(range.fd);
    }
    return read;
}

std::uint64_t FrameRing::prefetchAudio(std::uint64_t fromNs, std::uint64_t toNs) const
{
    auto const& d = *impl_;
    // Each frame's audio: a few KiB after its JPEG. The descriptors are duplicates, closed at the end.
    struct Range
    {
        int fd = -1;
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
    };
    std::vector<int> fds;
    std::vector<Range> ranges;
    {
        std::unique_lock lock{d.mutex};
        std::uint32_t segment = 0;
        int fd = -1;
        for (auto it = d.lower(fromNs); it != d.index.end() && it->taiNs <= toNs; ++it)
        {
            if (fds.empty() || it->segment != segment)
            {
                int const cached = d.readFd(it->segment);
                segment = it->segment;
                fd = cached < 0 ? -1 : ::fcntl(cached, F_DUPFD_CLOEXEC, 0);
                if (fd >= 0)
                {
                    fds.push_back(fd);
                }
            }
            if (fd >= 0 && it->audioSamples > 0)
            {
                auto const begin = it->offset + kRecordHeaderBytes + it->jpegBytes;
                ranges.push_back({fd, begin, begin + static_cast<std::uint64_t>(it->audioSamples) * sizeof(float)});
            }
        }
    }
    for (auto const& range : ranges)
    {
        ::posix_fadvise(range.fd, static_cast<off_t>(range.begin), static_cast<off_t>(range.end - range.begin), POSIX_FADV_WILLNEED);
    }
    std::uint64_t read = 0;
    std::vector<char> buffer;
    for (auto const& range : ranges)
    {
        buffer.resize(static_cast<std::size_t>(range.end - range.begin));
        if (readAll(range.fd, buffer.data(), buffer.size(), range.begin))
        {
            read += buffer.size();
        }
    }
    for (int const fd : fds)
    {
        ::close(fd);
    }
    return read;
}

bool FrameRing::resident(std::uint64_t taiNs, bool withJpeg) const
{
    auto const& d = *impl_;
    std::unique_lock lock{d.mutex};
    auto const it = d.nearest(taiNs);
    if (auto const queued = d.queuedNearest(taiNs); d.queuedIsNearer(queued, it, taiNs) || it == d.index.end())
    {
        return true;
    }
    auto const begin = it->offset + kRecordHeaderBytes + (withJpeg ? 0 : it->jpegBytes);
    auto const end = it->offset + kRecordHeaderBytes + payload(*it);
    return pagesReadable(d.readFd(it->segment), begin, end);
}

bool FrameRing::waitFor(std::uint64_t taiNs, std::chrono::nanoseconds timeout) const
{
    auto const& d = *impl_;
    std::unique_lock lock{d.mutex};
    return d.stored.wait_for(lock, timeout, [&] {
        return (!d.queue.empty() && d.queue.back()->taiNs >= taiNs) || (!d.index.empty() && d.index.back().taiNs >= taiNs);
    });
}

std::vector<float> FrameRing::findNearestAudio(std::uint64_t taiNs) const
{
    auto const& d = *impl_;
    std::unique_lock lock{d.mutex};
    auto const it = d.nearest(taiNs);
    if (auto const queued = d.queuedNearest(taiNs); d.queuedIsNearer(queued, it, taiNs))
    {
        return queued->audio;
    }
    if (it == d.index.end())
    {
        return {};
    }
    auto frame = d.load(*it, lock, false);
    return frame ? std::move(frame->audio) : std::vector<float>{};
}

std::optional<StoredFrame> FrameRing::findAtOrBefore(std::uint64_t taiNs) const
{
    auto const& d = *impl_;
    std::unique_lock lock{d.mutex};
    // Queued frames are newer than every stored one: the last queued at or before `taiNs` wins.
    auto const q = std::upper_bound(d.queue.begin(), d.queue.end(), taiNs, [](std::uint64_t v, auto const& f) { return v < f->taiNs; });
    if (q != d.queue.begin())
    {
        auto const queued = *std::prev(q);
        lock.unlock();
        return Impl::copyOf(*queued, true);
    }
    auto const it = d.upper(taiNs);
    if (it == d.index.begin())
    {
        return std::nullopt;
    }
    return d.load(*std::prev(it), lock, true);
}

std::optional<StoredFrame> FrameRing::findAfter(std::uint64_t taiNs) const
{
    auto const& d = *impl_;
    std::unique_lock lock{d.mutex};
    auto const it = d.upper(taiNs);
    if (it == d.index.end())
    {
        auto const q = std::upper_bound(d.queue.begin(), d.queue.end(), taiNs, [](std::uint64_t v, auto const& f) { return v < f->taiNs; });
        if (q == d.queue.end())
        {
            return std::nullopt;
        }
        auto const queued = *q;
        lock.unlock();
        return Impl::copyOf(*queued, true);
    }
    return d.load(*it, lock, true);
}

std::size_t FrameRing::size() const
{
    std::lock_guard lock{impl_->mutex};
    return impl_->index.size() + impl_->queue.size();
}

std::uint64_t FrameRing::newestNs() const
{
    std::lock_guard lock{impl_->mutex};
    if (!impl_->queue.empty())
    {
        return impl_->queue.back()->taiNs;
    }
    return impl_->index.empty() ? 0 : impl_->index.back().taiNs;
}

std::uint64_t FrameRing::oldestNs() const
{
    std::lock_guard lock{impl_->mutex};
    if (impl_->index.empty())
    {
        return impl_->queue.empty() ? 0 : impl_->queue.front()->taiNs;
    }
    return impl_->index.front().taiNs;
}

std::uint64_t FrameRing::nearestNs(std::uint64_t taiNs) const
{
    std::lock_guard lock{impl_->mutex};
    auto const it = impl_->nearest(taiNs);
    if (auto const queued = impl_->queuedNearest(taiNs); impl_->queuedIsNearer(queued, it, taiNs))
    {
        return queued->taiNs;
    }
    return it == impl_->index.end() ? 0 : it->taiNs;
}

std::size_t FrameRing::protectedCount() const
{
    std::lock_guard lock{impl_->mutex};
    return impl_->protectedFrames;
}

std::uint64_t FrameRing::payloadBytes() const
{
    std::lock_guard lock{impl_->mutex};
    return impl_->payloadTotal;
}

std::uint64_t FrameRing::protectedBytes() const
{
    std::lock_guard lock{impl_->mutex};
    std::uint64_t total = 0;
    for (auto const& [seq, segment] : impl_->segments)
    {
        (void)seq;
        if (overlaps(impl_->ranges, segment.firstNs, segment.lastNs))
        {
            total += segment.bytes;
        }
    }
    return total;
}

double FrameRing::protectedPercent() const
{
    auto const total = diskBytes();
    if (total == 0)
    {
        return 0;
    }
    return 100.0 * static_cast<double>(protectedBytes()) / static_cast<double>(total);
}

std::uint64_t FrameRing::diskBytes() const
{
    std::lock_guard lock{impl_->mutex};
    std::uint64_t total = 0;
    for (auto const& [seq, segment] : impl_->segments)
    {
        (void)seq;
        total += segment.bytes;
    }
    return total;
}

std::size_t FrameRing::segmentCount() const
{
    std::lock_guard lock{impl_->mutex};
    return impl_->segments.size();
}

std::uint64_t FrameRing::writeFailures() const
{
    std::lock_guard lock{impl_->mutex};
    return impl_->writeFailures;
}

std::uint64_t FrameRing::queuedBytes() const
{
    std::lock_guard lock{impl_->mutex};
    return impl_->queueBytes;
}

std::uint64_t FrameRing::queuePeakBytes() const
{
    std::lock_guard lock{impl_->mutex};
    return impl_->queuePeak;
}

std::uint64_t FrameRing::queueDropped() const
{
    std::lock_guard lock{impl_->mutex};
    return impl_->queueDroppedFrames;
}

double FrameRing::maxWriteSeconds() const
{
    std::lock_guard lock{impl_->mutex};
    return impl_->maxWriteSeconds;
}

void FrameRing::setFreeSpaceFloor(std::uint64_t bytes)
{
    std::lock_guard writer{impl_->writeMutex};
    std::lock_guard life{Impl::cleanerLife};
    {
        std::lock_guard reclaiming{Impl::reclaimMutex};
        impl_->spaceManaged = true;
        impl_->floorSetting = bytes;
        impl_->joinVolumes();
    }
    Impl::startCleaner();
}

void FrameRing::setStorageHooks(StorageHooks hooks)
{
    std::lock_guard writer{impl_->writeMutex};
    std::lock_guard reclaiming{Impl::reclaimMutex};
    impl_->hooks = std::move(hooks);
    if (impl_->spaceManaged)
    {
        impl_->joinVolumes();
    }
}

void FrameRing::waitForSpaceThread()
{
    std::unique_lock reg{Impl::registryMutex};
    Impl::cleanerIdle.wait(reg, [] { return Impl::cleanerQueue.empty() && !Impl::cleanerBusy; });
}

std::uint64_t FrameRing::spaceFreedSegments() const
{
    std::lock_guard lock{impl_->mutex};
    return impl_->freedSegments;
}

std::uint64_t FrameRing::spaceFreedBytes() const
{
    std::lock_guard lock{impl_->mutex};
    return impl_->freedBytes;
}

std::uint64_t FrameRing::spaceRetries() const
{
    std::lock_guard lock{impl_->mutex};
    return impl_->spaceRetryCount;
}

bool FrameRing::spaceExhausted() const
{
    std::lock_guard lock{impl_->mutex};
    return impl_->exhausted;
}

std::uint64_t FrameRing::bufferStartNs() const
{
    std::lock_guard lock{impl_->mutex};
    return impl_->bufferStart();
}

double FrameRing::bufferSeconds() const
{
    auto const& d = *impl_;
    std::lock_guard lock{d.mutex};
    auto const start = d.bufferStart();
    auto const newest = !d.queue.empty() ? d.queue.back()->taiNs : d.index.empty() ? 0 : d.index.back().taiNs;
    return start != 0 && newest > start ? static_cast<double>(newest - start) / 1e9 : 0.0;
}

std::uint64_t segmentBytes(std::string const& directory)
{
    std::uint64_t total = 0;
    std::error_code ec;
    for (auto const& item : std::filesystem::directory_iterator(directory, ec))
    {
        std::error_code sizeError;
        if (isSegmentName(item.path().filename().string()))
        {
            auto const size = item.file_size(sizeError);
            if (!sizeError)
            {
                total += size;
            }
        }
    }
    return total;
}

double measureWriteThroughput(std::string const& directory, std::size_t bytes)
{
    std::filesystem::create_directories(directory);
    auto const path = directory + "/throughput.bin";
    int const fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0)
    {
        return 0;
    }
    std::vector<char> block(std::min<std::size_t>(bytes, 1 << 20), 0);
    auto const t0 = std::chrono::steady_clock::now();
    std::size_t left = bytes;
    while (left > 0)
    {
        std::size_t const n = std::min(left, block.size());
        if (::write(fd, block.data(), n) != static_cast<ssize_t>(n))
        {
            break;
        }
        left -= n;
    }
    ::fsync(fd);
    ::close(fd);
    std::filesystem::remove(path);
    auto const dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return dt > 0 ? static_cast<double>(bytes - left) / dt : 0;
}
} // namespace replay
