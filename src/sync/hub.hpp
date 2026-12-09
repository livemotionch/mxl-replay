#pragma once

#include "sync/store.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// The sync endpoint's connections (SPECIFICATION.md §14.3; the stack's docs/ui-and-widgets.md §4.4): hello, sub and
// its answer (a snapshot or the changes since a rev), a change per batch in rev order, motion ticks at the streams'
// rates and out of turn, one pending tick per connection, pings, and the close codes. One thread owns every
// connection's socket (non-blocking) and its send queue; the HTTP server hands a socket over after the upgrade.
// A connection's queue: pings and pongs first (after a message half written), then hello, answers and changes in
// order, and one tick at most that is not written yet (a tick due replaces it).
namespace replay::sync
{
// A motion stream: its name, rate, columns and how columns advance between ticks (a JSON object, or empty).
struct Stream
{
    std::string name;
    int hz = 25;
    std::vector<std::string> cols;
    std::string advance;
};

// A row of a stream: its id as compared ("1", "channel:1", "1:2") and the row as JSON ("[1,…]").
struct Row
{
    std::string id;
    std::string json;
};

// The values of every stream at one moment.
struct Capture
{
    // The newest rev when the rows were taken (after the source committed its own batch).
    std::uint64_t rev = 0;
    std::uint64_t taiNs = 0;
    // Per stream (in the order of Source::streams()), every row.
    std::vector<std::vector<Row>> rows;
    // The rows that changed course since the last capture (stream index, row id): an out-of-turn tick.
    std::vector<std::pair<int, std::string>> oot;
};

// What the hub needs from the function (the engine).
class Source
{
public:
    virtual ~Source() = default;
    [[nodiscard]] virtual std::string server() const = 0;
    [[nodiscard]] virtual std::vector<Stream> streams() const = 0;
    // Commits what the function changed on its own since the last batch (one batch at most), then takes every row of
    // every stream and the rows that changed course (and forgets those), all at one moment. `slow`: the streams below
    // the tick rate are due (their rows read now; otherwise they may be the ones read when they were last due). Runs
    // on the hub's capture thread, never on the thread that writes to the sockets: it may wait for the function's lock.
    virtual Capture capture(bool slow) = 0;
};

struct HubOptions
{
    std::chrono::milliseconds tick{40};
    std::chrono::milliseconds idle{500};
    std::chrono::milliseconds ping{5000};
    // A socket that took no byte for this long while it had data to write is dead (4003).
    std::chrono::milliseconds stall{5000};
    std::chrono::milliseconds subWait{5000};
    // Out-of-turn ticks at most this often (one asked for sooner goes this long after the last).
    std::chrono::milliseconds ootGap{10};
    std::size_t maxConnections = 32;
    // Unsent batches (their changes) at most this many bytes (4002).
    std::size_t maxQueueBytes = 8u << 20;
    // Messages are queued while a connection has less than this unsent.
    std::size_t highWater = 256u << 10;
    // A TCP socket holds at most about this many bytes not yet sent (TCP_NOTSENT_LOWAT): the rest waits in the
    // connection's queue, where pings go ahead of it and a tick is replaced by the next.
    int notSentLowat = 16 << 10;
};

// The close codes of the stack's §4.4.5.
enum CloseCode : int
{
    kBadMessage = 4000,
    kProto = 4001,
    kTooSlow = 4002,
    kDead = 4003,
    kTooMany = 4005,
    kNewEpoch = 4006,
};

class Hub
{
public:
    Hub(Store& store, Source& source, HubOptions options = {});
    ~Hub();
    Hub(Hub const&) = delete;
    Hub& operator=(Hub const&) = delete;

    void start();
    void stop();
    [[nodiscard]] bool running() const { return run_.load(); }
    // A socket after the WebSocket upgrade (its 101 sent): the hub owns it from here. `leftover`: bytes that came
    // after the request (frames).
    void attach(int fd, std::string leftover = {});
    // Something changed course (the source has out-of-turn rows): the hub captures now (or ootGap after the last).
    void courseChanged();
    // A batch was committed: the hub sends it now.
    void committed();
    // The answer of the write that started the current epoch (an import) is written: the connections of the epoch
    // before are closed (4006) now. Without it they are closed 2 s after the new epoch.
    void epochAnswered();

    [[nodiscard]] std::size_t connections() const { return count_.load(); }
    [[nodiscard]] std::uint64_t ticks() const { return ticks_.load(); }
    // Rounds of the socket thread (each one poll): a test sees it does not spin.
    [[nodiscard]] std::uint64_t rounds() const { return rounds_.load(); }
    [[nodiscard]] std::vector<Stream> const& streams() const { return streams_; }
    [[nodiscard]] std::string helloJson() const;

    // GET /api/v2/state's "motion": {"<stream>":{"cols":[…],"rows":[…]},…} of the streams wanted (by index).
    [[nodiscard]] static std::string motionJson(std::vector<Stream> const& streams, Capture const& capture, std::vector<bool> const& wanted);

private:
    struct Conn;
    // A capture handed from the capture thread to the socket thread.
    struct Event
    {
        Capture capture;
        bool regular = false;
        std::uint64_t index = 0; // the regular tick's number
        std::vector<std::pair<int, std::string>> oot;
    };
    void loop();
    void captureLoop();
    void wakeUp();
    void tickAll(Event const& event);
    void handleMessage(Conn& conn, std::string const& text);
    void answerSub(Conn& conn, std::uint64_t sinceRev, std::string const& sinceEpoch, bool haveSince, Mask mask);
    void pump(Conn& conn);
    void flush(Conn& conn);
    void queue(Conn& conn, std::string frame, bool change = false, std::uint64_t rev = 0);
    void queueTick(Conn& conn, std::string frame, bool oot);
    // A ping or pong: ahead of every queued message (never inside one half written).
    enum class Control
    {
        Ping,
        Pong,
    };
    void queueControl(Conn& conn, std::string frame, Control kind);
    void dropUnsent(Conn& conn);
    void closeWith(Conn& conn, int code, std::string const& message);
    [[nodiscard]] std::string tickJson(Conn const& conn, Capture const& capture, std::vector<std::pair<int, std::string>> const* only) const;

    Store& store_;
    Source& source_;
    HubOptions options_;
    std::vector<Stream> streams_;
    std::atomic<bool> run_{false};
    std::thread thread_;
    std::thread captureThread_;
    int wakeFd_ = -1;
    std::atomic<bool> courseAsked_{false};
    std::mutex captureMu_;
    std::condition_variable captureCv_;
    std::deque<Event> events_;
    std::atomic<std::uint64_t> answeredGeneration_{0};
    // The newest capture's TAI and when it came (socket thread): an empty tick's tai_ns goes on from it.
    std::uint64_t lastTai_ = 0;
    std::chrono::steady_clock::time_point lastTaiAt_ = std::chrono::steady_clock::now();
    std::atomic<std::size_t> count_{0};
    std::atomic<std::uint64_t> ticks_{0};
    std::atomic<std::uint64_t> rounds_{0};
    std::mutex attachMu_;
    std::vector<std::pair<int, std::string>> attaching_;
    std::vector<std::unique_ptr<Conn>> conns_;
};
} // namespace replay::sync
