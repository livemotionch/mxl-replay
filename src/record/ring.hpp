#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace replay
{
struct StoredFrame
{
    std::uint64_t taiNs = 0;
    std::vector<std::uint8_t> jpeg;
    std::vector<float> audio;
    bool protect = false;
};

struct ProtectRange
{
    std::uint64_t beginNs = 0;
    std::uint64_t endNs = 0;
};

// One camera's replay buffer on disk. Frames are appended to segment files
// (`seg-<first TAI>.bin`, `segmentSeconds` each) in `directory`; RAM holds only
// an index entry per frame and a few read descriptors. Segments whose newest
// frame is older than the newest recorded frame minus `retentionNs` are deleted,
// unless a protected range (a clip) touches them. Existing segments are indexed
// again on construction, so the buffer and the clips survive a restart.
// Thread-safe: an internal lock guards the index, and no file is read or written
// while it is held, so a slow disk does not stall readers of other frames.
//
// With `stripes` (more directories, each on its own volume), the segments rotate over `directory`
// and the stripes: segment k goes to the (k mod n)-th, so n volumes share the camera's writes and
// space. A segment that cannot be created in its directory (a full or failed volume) goes to the
// next one. All directories are indexed on construction; the order of the list is kept, so a caller
// rotates the list per camera to spread the cameras' simultaneous rotations over the volumes.
//
// With `writeQueueBytes` > 0, push() does not write: it queues the frame in memory and a writer
// thread of the ring writes it. A queued frame is found like a stored one (from memory), so a disk
// that holds a write up (dirty-page throttling, a network volume) delays only the writer, not the
// recorder or live playout. A frame that does not fit in the queue is dropped (push() returns false)
// and counted. 0 writes in push(), on the caller's thread.
class FrameRing
{
public:
    FrameRing(std::string directory, std::uint64_t retentionNs, int segmentSeconds, std::uint64_t writeQueueBytes = 0,
        std::vector<std::string> stripes = {});
    ~FrameRing();
    FrameRing(FrameRing&&) noexcept;
    FrameRing& operator=(FrameRing&&) noexcept;
    FrameRing(FrameRing const&) = delete;
    FrameRing& operator=(FrameRing const&) = delete;

    // Appends the frame. False when it is older than the newest frame, replaces a
    // protected frame, or cannot be written.
    bool push(StoredFrame frame);
    void protect(std::uint64_t beginNs, std::uint64_t endNs);
    void unprotect(std::uint64_t beginNs, std::uint64_t endNs);
    // Deletes expired, unprotected segments. push() calls it on every new segment;
    // call it once after the clips of a restart are protected again.
    void enforceRetention();
    // Deletes the segments that start at or after `beginNs` and that no protected range touches, the
    // open one too, with their frames (a failed upload). Returns the frames removed.
    std::size_t discardFrom(std::uint64_t beginNs);
    [[nodiscard]] bool isProtected(std::uint64_t taiNs) const;
    [[nodiscard]] std::optional<StoredFrame> findNearest(std::uint64_t taiNs) const;
    [[nodiscard]] std::optional<StoredFrame> findAtOrBefore(std::uint64_t taiNs) const;
    [[nodiscard]] std::optional<StoredFrame> findAfter(std::uint64_t taiNs) const;
    // The audio of the nearest frame, without reading its JPEG.
    [[nodiscard]] std::vector<float> findNearestAudio(std::uint64_t taiNs) const;
    // Reads the frames from `fromNs` to `toNs` (both included) from their segments and drops the bytes: the
    // page cache then has them, and their segments are open, so a reader of those frames later does not
    // wait for the disk. Blocks for the reads (a loader thread calls it). Returns the bytes read.
    // The whole range is first handed to the kernel to read (POSIX_FADV_WILLNEED), so its reads are in flight
    // together and one slow read of a network volume does not hold up the others (1.8.7-lm.26).
    std::uint64_t prefetch(std::uint64_t fromNs, std::uint64_t toNs) const;
    // The same for the frames' audio only (a few KiB a frame, the pick meters' cameras; 1.8.7-lm.29).
    std::uint64_t prefetchAudio(std::uint64_t fromNs, std::uint64_t toNs) const;
    // Whether the frame nearest `taiNs` can be read without waiting for the disk: queued for writing, or its
    // record (with its JPEG, or only its audio) read into the page cache, not still being read. Never waits: it
    // reads with RWF_NOWAIT (a copy from the cache); true when no frame is near, or when the kernel cannot be asked
    // (1.8.7-lm.26: the playout does not wait for a frame that is not, §5.1; lm.28: a page being read is not).
    [[nodiscard]] bool resident(std::uint64_t taiNs, bool withJpeg = true) const;
    // Waits up to `timeout` until a frame at or after `taiNs` is stored; true when one is.
    bool waitFor(std::uint64_t taiNs, std::chrono::nanoseconds timeout) const;
    [[nodiscard]] std::size_t size() const;
    // TAI of the newest frame; 0 when the ring is empty.
    [[nodiscard]] std::uint64_t newestNs() const;
    // TAI of the oldest frame (a clip can keep it far behind the rest); 0 when the ring is empty.
    [[nodiscard]] std::uint64_t oldestNs() const;
    // TAI of the frame nearest `taiNs` from the index alone (no read); 0 when the ring is empty.
    [[nodiscard]] std::uint64_t nearestNs(std::uint64_t taiNs) const;
    [[nodiscard]] std::size_t protectedCount() const;
    [[nodiscard]] std::uint64_t payloadBytes() const;
    // Bytes of the segments that protected ranges keep: a clip keeps whole segments.
    [[nodiscard]] std::uint64_t protectedBytes() const;
    [[nodiscard]] double protectedPercent() const;
    [[nodiscard]] std::uint64_t diskBytes() const;
    [[nodiscard]] std::size_t segmentCount() const;
    // Frames that could not be written (full disk or I/O error) since construction.
    [[nodiscard]] std::uint64_t writeFailures() const;
    // The write queue: bytes queued now, the most queued since construction, and the frames
    // dropped because the queue was full. All 0 without a queue.
    [[nodiscard]] std::uint64_t queuedBytes() const;
    [[nodiscard]] std::uint64_t queuePeakBytes() const;
    [[nodiscard]] std::uint64_t queueDropped() const;
    // The longest single frame write (record header, JPEG and audio) since construction, in seconds.
    [[nodiscard]] double maxWriteSeconds() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Bytes of the segment files a FrameRing would reopen in `directory`.
[[nodiscard]] std::uint64_t segmentBytes(std::string const& directory);
[[nodiscard]] double measureWriteThroughput(std::string const& directory, std::size_t bytes);
} // namespace replay
