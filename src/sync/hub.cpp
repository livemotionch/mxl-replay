#include "sync/hub.hpp"

#include "sync/websocket.hpp"
#include "util/json.hpp"
#include "util/logging.hpp"

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <linux/sockios.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <deque>
#include <optional>
#include <set>

namespace replay::sync
{
namespace
{
using Clock = std::chrono::steady_clock;

char const* closeName(int code)
{
    switch (code)
    {
    case kBadMessage:
        return "bad_message";
    case kProto:
        return "proto";
    case kTooSlow:
        return "too_slow";
    case kDead:
        return "dead";
    case kTooMany:
        return "too_many";
    case kNewEpoch:
        return "new_epoch";
    default:
        return "closed";
    }
}

std::string quote(std::string const& text)
{
    return "\"" + jsonEscape(text) + "\"";
}

// The bytes a socket holds that it has not sent: TCP's not yet sent (SIOCOUTQNSD; those in flight are the peer's
// window), else what the peer has not read (a socket pair). `request`: the ioctl that worked (0: none does).
std::size_t unsentBytes(int fd, unsigned long& request)
{
    while (request != 0)
    {
        int n = 0;
        if (::ioctl(fd, request, &n) == 0)
        {
            return n > 0 ? static_cast<std::size_t>(n) : 0;
        }
        request = request == SIOCOUTQNSD ? SIOCOUTQ : 0;
    }
    return 0;
}

// A row id as compared: a JSON number's literal, or a string's text.
std::optional<std::string> idText(Json const& value)
{
    if (value.kind == Json::Kind::Number || value.kind == Json::Kind::String)
    {
        return value.text;
    }
    return std::nullopt;
}
} // namespace

struct Hub::Conn
{
    int fd = -1;
    ws::Decoder decoder{true, 1u << 20};
    struct Frame
    {
        std::string data;
        bool change = false;
        std::uint64_t rev = 0; // a change's
        bool pong = false;
        bool ping = false;
        bool tick = false;
        bool oot = false; // a tick's
    };
    std::deque<Frame> out;
    std::size_t offset = 0;      // bytes of out.front() written
    std::size_t outBytes = 0;    // unsent bytes in `out`
    std::size_t changeBytes = 0; // unsent bytes of change messages in `out`
    bool answered = false;
    bool hadSub = false;
    Mask collections = kAll;
    std::uint64_t cursor = 0;
    std::uint64_t generation = 0;
    struct Sub
    {
        bool on = false;
        std::vector<std::string> ids; // sorted; empty: every row
        int every = 1;                // every k-th tick of the stream
    };
    std::vector<Sub> motion;
    struct Pending
    {
        std::string s;
        bool oot = false;
        std::uint64_t rev = 0;
        std::uint64_t taiNs = 0;
    };
    std::optional<Pending> pending;
    Clock::time_point created = Clock::now();
    Clock::time_point lastQueued = Clock::now();
    Clock::time_point lastProgress = Clock::now();
    // When the next ping is due; while one is out (written, no pong yet), when its pong is due (one ping interval
    // after it went to the socket, not after it was queued).
    Clock::time_point nextPing = Clock::now();
    bool pingQueued = false; // queued, not yet written
    bool pingOut = false;    // written, no pong yet
    // The payload of the last ping ("<n>"): only a pong that echoes it answers it (RFC 6455 §5.5.3), not one a client
    // sends of its own (a client that reads nothing cannot keep its place with those).
    std::uint64_t pings = 0;
    std::string pingPayload;
    // A tick at the head of the queue waits while the socket holds bytes it has not sent (and is replaced by the
    // next one meanwhile).
    bool tickHeld = false;
    unsigned long unsentRequest = SIOCOUTQNSD;
    bool closing = false;
    bool gone = false;
    Clock::time_point closeAt{};
    // The store's generation (epoch) it follows; another: frozen until it is closed with 4006.
    std::uint64_t epochSeen = 0;
    std::string agent;

    // The tick queued and not begun (one at most), or out.size().
    [[nodiscard]] std::size_t unwrittenTick() const
    {
        for (std::size_t i = offset > 0 ? 1 : 0; i < out.size(); ++i)
        {
            if (out[i].tick)
            {
                return i;
            }
        }
        return out.size();
    }

    [[nodiscard]] bool wants(std::size_t stream, std::string const& id) const
    {
        if (stream >= motion.size() || !motion[stream].on)
        {
            return false;
        }
        auto const& ids = motion[stream].ids;
        return ids.empty() || std::binary_search(ids.begin(), ids.end(), id);
    }
};

Hub::Hub(Store& store, Source& source, HubOptions options)
    : store_(store)
    , source_(source)
    , options_(options)
    , streams_(source.streams())
{
}

Hub::~Hub()
{
    stop();
}

void Hub::start()
{
    if (run_.load())
    {
        return;
    }
    wakeFd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    run_.store(true);
    thread_ = std::thread([this] { loop(); });
    captureThread_ = std::thread([this] { captureLoop(); });
}

void Hub::stop()
{
    if (!run_.exchange(false))
    {
        return;
    }
    wakeUp();
    {
        std::lock_guard lock{captureMu_};
        captureCv_.notify_all();
    }
    if (captureThread_.joinable())
    {
        captureThread_.join();
    }
    if (thread_.joinable())
    {
        thread_.join();
    }
    events_.clear();
    for (auto& conn : conns_)
    {
        auto const frame = ws::closeFrame(1001, "stopping");
        (void)::send(conn->fd, frame.data(), frame.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
        ::close(conn->fd);
    }
    conns_.clear();
    count_.store(0);
    {
        std::lock_guard lock{attachMu_};
        for (auto const& [fd, leftover] : attaching_)
        {
            ::close(fd);
        }
        attaching_.clear();
    }
    if (wakeFd_ >= 0)
    {
        ::close(wakeFd_);
        wakeFd_ = -1;
    }
}

void Hub::wakeUp()
{
    if (wakeFd_ >= 0)
    {
        std::uint64_t one = 1;
        (void)!::write(wakeFd_, &one, sizeof(one));
    }
}

void Hub::attach(int fd, std::string leftover)
{
    {
        std::lock_guard lock{attachMu_};
        attaching_.emplace_back(fd, std::move(leftover));
    }
    wakeUp();
}

void Hub::courseChanged()
{
    std::lock_guard lock{captureMu_};
    courseAsked_.store(true);
    captureCv_.notify_all();
}

void Hub::epochAnswered()
{
    answeredGeneration_.store(store_.generation());
    wakeUp();
}

void Hub::committed()
{
    wakeUp();
}

std::string Hub::helloJson() const
{
    std::string out = "{\"t\":\"hello\",\"proto\":1,\"server\":" + quote(source_.server());
    {
        std::lock_guard lock{store_.mutex()};
        out += ",\"epoch\":" + quote(store_.epochLocked()) + ",\"rev\":" + std::to_string(store_.revLocked());
    }
    out += ",\"ring_ms\":" + std::to_string(store_.limits().ringAge.count()) + ",\"idle_ms\":" + std::to_string(options_.idle.count()) + ",\"collections\":[";
    auto const& names = store_.collections();
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        out += (i > 0 ? "," : "") + quote(names[i]);
    }
    out += "],\"motion\":{";
    for (std::size_t i = 0; i < streams_.size(); ++i)
    {
        auto const& stream = streams_[i];
        out += (i > 0 ? "," : "") + quote(stream.name) + ":{\"hz\":" + std::to_string(stream.hz) + ",\"cols\":[";
        for (std::size_t c = 0; c < stream.cols.size(); ++c)
        {
            out += (c > 0 ? "," : "") + quote(stream.cols[c]);
        }
        out += "]";
        if (!stream.advance.empty())
        {
            out += ",\"advance\":" + stream.advance;
        }
        out += "}";
    }
    return out + "}}";
}

std::string Hub::motionJson(std::vector<Stream> const& streams, Capture const& capture, std::vector<bool> const& wanted)
{
    std::string out = "{";
    bool first = true;
    for (std::size_t s = 0; s < streams.size(); ++s)
    {
        if (s >= wanted.size() || !wanted[s])
        {
            continue;
        }
        out += (first ? "" : ",") + quote(streams[s].name) + ":{\"cols\":[";
        first = false;
        for (std::size_t c = 0; c < streams[s].cols.size(); ++c)
        {
            out += (c > 0 ? "," : "") + quote(streams[s].cols[c]);
        }
        out += "],\"rows\":[";
        if (s < capture.rows.size())
        {
            for (std::size_t r = 0; r < capture.rows[s].size(); ++r)
            {
                out += (r > 0 ? "," : "") + capture.rows[s][r].json;
            }
        }
        out += "]}";
    }
    return out + "}";
}

void Hub::queue(Conn& conn, std::string frame, bool change, std::uint64_t rev)
{
    if (conn.out.empty())
    {
        conn.lastProgress = Clock::now();
    }
    conn.outBytes += frame.size();
    if (change)
    {
        conn.changeBytes += frame.size();
    }
    conn.out.push_back({std::move(frame), change, rev});
    conn.lastQueued = Clock::now();
}

void Hub::queueTick(Conn& conn, std::string frame, bool oot)
{
    queue(conn, std::move(frame));
    conn.out.back().tick = true;
    conn.out.back().oot = oot;
}

void Hub::queueControl(Conn& conn, std::string frame, Control kind)
{
    bool const pong = kind == Control::Pong;
    if (pong)
    {
        // One pong waiting at most: a newer replaces it (RFC 6455 §5.5.3 allows answering only the last ping).
        for (std::size_t i = conn.offset > 0 ? 1 : 0; i < conn.out.size(); ++i)
        {
            if (conn.out[i].pong)
            {
                conn.outBytes -= conn.out[i].data.size();
                conn.out.erase(conn.out.begin() + static_cast<long>(i));
                break;
            }
        }
    }
    if (conn.out.empty())
    {
        conn.lastProgress = Clock::now();
    }
    conn.outBytes += frame.size();
    // Ahead of every queued message, but never inside a frame that is half written; behind the control frames
    // queued before it.
    auto at = conn.out.begin() + (conn.offset > 0 ? 1 : 0);
    while (at != conn.out.end() && (at->ping || at->pong))
    {
        ++at;
    }
    Conn::Frame control;
    control.data = std::move(frame);
    control.pong = pong;
    control.ping = !pong;
    conn.out.insert(at, std::move(control));
}

void Hub::dropUnsent(Conn& conn)
{
    std::size_t keep = conn.offset > 0 ? 1 : 0;
    while (conn.out.size() > keep)
    {
        auto& frame = conn.out.back();
        conn.outBytes -= frame.data.size();
        if (frame.change)
        {
            conn.changeBytes -= frame.data.size();
        }
        if (frame.ping)
        {
            conn.pingQueued = false; // queued again when it is due
        }
        conn.out.pop_back();
    }
    conn.pending.reset();
}

void Hub::closeWith(Conn& conn, int code, std::string const& message)
{
    if (conn.closing)
    {
        return;
    }
    logInfo("sync_close", {{"code", std::to_string(code)}, {"reason", message}, {"agent", conn.agent}});
    dropUnsent(conn);
    if (code >= 4000)
    {
        queue(conn, ws::frame(ws::Text, "{\"t\":\"error\",\"code\":" + quote(closeName(code)) + ",\"message\":" + quote(message) + "}"));
    }
    queue(conn, ws::closeFrame(code, closeName(code)));
    conn.closing = true;
    // A dead socket takes nothing: closed at once.
    conn.closeAt = Clock::now() + (code == kDead ? std::chrono::milliseconds(0) : std::chrono::milliseconds(1000));
}

void Hub::flush(Conn& conn)
{
    conn.tickHeld = false;
    while (!conn.out.empty())
    {
        auto& frame = conn.out.front();
        if (frame.tick && conn.offset == 0)
        {
            // A tick goes once the socket has sent everything before it: until then it stays pending (the next one
            // replaces it), so a socket that does not keep up holds no backlog of ticks. Pings and pongs go ahead
            // of it; the changes queued behind it wait (they follow it in order). The socket refuses nothing
            // meanwhile, so the stall time does not run (a client that reads nothing is closed by the ping rule, or
            // by the stall rule once its socket refuses the ping).
            if (unsentBytes(conn.fd, conn.unsentRequest) > 0)
            {
                conn.tickHeld = true;
                conn.lastProgress = Clock::now();
                return;
            }
        }
        auto const n = ::send(conn.fd, frame.data.data() + conn.offset, frame.data.size() - conn.offset, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        {
            return;
        }
        if (n <= 0)
        {
            conn.gone = true;
            return;
        }
        conn.lastProgress = Clock::now();
        conn.offset += static_cast<std::size_t>(n);
        conn.outBytes -= static_cast<std::size_t>(n);
        if (frame.change)
        {
            conn.changeBytes -= static_cast<std::size_t>(n);
        }
        if (conn.offset == frame.data.size())
        {
            if (frame.ping)
            {
                // Its pong is due a ping interval from now, when the next ping would be.
                conn.pingQueued = false;
                conn.pingOut = true;
                conn.nextPing = conn.lastProgress + options_.ping;
            }
            conn.out.pop_front();
            conn.offset = 0;
        }
    }
}

void Hub::pump(Conn& conn)
{
    if (conn.closing || !conn.answered)
    {
        return;
    }
    // A connection of the epoch before gets nothing of the new one (it is closed with 4006 soon).
    if (conn.epochSeen != store_.generation())
    {
        return;
    }
    auto const newest = store_.rev();
    // The oldest batch not sent yet: queued here (not begun), else the next one in the ring.
    std::uint64_t unsent = conn.cursor < newest ? conn.cursor + 1 : 0;
    for (std::size_t i = conn.offset > 0 ? 1 : 0; i < conn.out.size(); ++i)
    {
        if (conn.out[i].change)
        {
            unsent = conn.out[i].rev;
            break;
        }
    }
    if (unsent != 0)
    {
        auto const oldest = store_.ringOldest();
        if (oldest == 0 || oldest > unsent)
        {
            closeWith(conn, kTooSlow, "changes left the ring before they were sent");
            return;
        }
    }
    if (conn.cursor < newest)
    {
        if (store_.bytesAfter(conn.cursor) + conn.changeBytes > options_.maxQueueBytes)
        {
            closeWith(conn, kTooSlow, "more than " + std::to_string(options_.maxQueueBytes) + " bytes of changes unsent");
            return;
        }
    }
    while (conn.outBytes < options_.highWater)
    {
        if (conn.pending && conn.cursor >= conn.pending->rev)
        {
            auto const& p = *conn.pending;
            queueTick(conn,
                ws::frame(ws::Text, "{\"t\":\"tick\",\"rev\":" + std::to_string(conn.cursor) + ",\"tai_ns\":" + std::to_string(p.taiNs) +
                                        (p.oot ? ",\"oot\":true" : "") + ",\"s\":{" + p.s + "}}"),
                p.oot);
            conn.pending.reset();
            continue;
        }
        if (conn.cursor < newest)
        {
            auto const batch = store_.batch(conn.cursor + 1);
            if (!batch)
            {
                closeWith(conn, kTooSlow, "changes left the ring before they were sent");
                return;
            }
            if (conn.collections == kAll)
            {
                queue(conn, ws::frame(ws::Text, batch->change), true, batch->rev);
            }
            else
            {
                queue(conn, ws::frame(ws::Text, "{\"t\":\"change\",\"rev\":" + std::to_string(batch->rev) + ",\"ops\":[" + Store::opsJson({batch}, conn.collections) + "]}"),
                    true, batch->rev);
            }
            conn.cursor = batch->rev;
            continue;
        }
        break;
    }
}

std::string Hub::tickJson(Conn const& conn, Capture const& capture, std::vector<std::pair<int, std::string>> const* only) const
{
    // Used for full ticks (`only` null: every subscribed row) and out-of-turn ones (only those rows).
    std::string s;
    for (std::size_t i = 0; i < streams_.size() && i < capture.rows.size(); ++i)
    {
        std::string rows;
        for (auto const& row : capture.rows[i])
        {
            if (!conn.wants(i, row.id))
            {
                continue;
            }
            if (only != nullptr && std::none_of(only->begin(), only->end(), [&](auto const& o) { return o.first == static_cast<int>(i) && o.second == row.id; }))
            {
                continue;
            }
            rows += (rows.empty() ? "" : ",") + row.json;
        }
        if (!rows.empty())
        {
            s += (s.empty() ? "" : ",") + quote(streams_[i].name) + ":[" + rows + "]";
        }
    }
    return s;
}

void Hub::tickAll(Event const& event)
{
    auto const& capture = event.capture;
    auto const& oot = event.oot;
    auto const baseHz = std::max<long>(1, 1000 / std::max<long>(1, static_cast<long>(options_.tick.count())));
    for (auto& holder : conns_)
    {
        auto& conn = *holder;
        if (!conn.answered || conn.closing)
        {
            continue;
        }
        // The rows due now: the streams whose turn it is (regular) and the rows out of turn, in one tick.
        std::vector<bool> due(streams_.size(), false);
        if (event.regular)
        {
            for (std::size_t i = 0; i < streams_.size(); ++i)
            {
                if (i >= conn.motion.size() || !conn.motion[i].on)
                {
                    continue;
                }
                auto const period = std::max<long>(1, std::lround(static_cast<double>(baseHz) / std::max(1, streams_[i].hz)));
                auto const n = static_cast<long>(event.index);
                due[i] = n % period == 0 && (n / period) % conn.motion[i].every == 0;
            }
        }
        bool isOot = false;
        std::string s;
        for (std::size_t i = 0; i < streams_.size() && i < capture.rows.size(); ++i)
        {
            std::string rows;
            for (auto const& row : capture.rows[i])
            {
                if (!conn.wants(i, row.id))
                {
                    continue;
                }
                bool const out = std::any_of(oot.begin(), oot.end(), [&](auto const& o) { return o.first == static_cast<int>(i) && o.second == row.id; });
                isOot = isOot || out;
                if (due[i] || out)
                {
                    rows += (rows.empty() ? "" : ",") + row.json;
                }
            }
            if (!rows.empty())
            {
                s += (s.empty() ? "" : ",") + quote(streams_[i].name) + ":[" + rows + "]";
            }
        }
        if (s.empty())
        {
            continue; // nothing of it now (an empty tick for liveness comes from the socket thread's own timer)
        }
        // A tick queued but not begun is still pending (the socket has not taken it): taken back, so a connection
        // whose socket does not keep up has one tick waiting, the newest, never a backlog of them.
        if (auto const i = conn.unwrittenTick(); i < conn.out.size())
        {
            bool const queuedOot = conn.out[i].oot;
            conn.outBytes -= conn.out[i].data.size();
            conn.out.erase(conn.out.begin() + static_cast<long>(i));
            conn.pending = Conn::Pending{{}, queuedOot || (conn.pending && conn.pending->oot), 0, 0};
        }
        if (conn.pending)
        {
            // One pending tick: replaced by one of every subscribed row, taken now.
            conn.pending = Conn::Pending{tickJson(conn, capture, nullptr), conn.pending->oot || isOot, capture.rev, capture.taiNs};
        }
        else
        {
            conn.pending = Conn::Pending{std::move(s), isOot, capture.rev, capture.taiNs};
        }
    }
}

void Hub::answerSub(Conn& conn, std::uint64_t sinceRev, std::string const& sinceEpoch, bool haveSince, Mask mask)
{
    // A second sub: everything not yet written goes (never the hello of a first). The answer is taken at R and the
    // connection follows the batches after R, in one step under the store's lock.
    if (conn.hadSub)
    {
        dropUnsent(conn);
    }
    std::optional<std::vector<std::shared_ptr<Batch const>>> batches;
    Snapshot snapshot;
    std::uint64_t rev = 0;
    std::string epoch;
    bool const sameCollections = !conn.hadSub || conn.collections == mask;
    {
        std::lock_guard lock{store_.mutex()};
        rev = store_.revLocked();
        epoch = store_.epochLocked();
        if (haveSince && sinceEpoch == epoch && sameCollections)
        {
            batches = store_.batchesAfterLocked(sinceRev);
        }
        if (!batches)
        {
            snapshot = store_.snapshotLocked(mask);
        }
        conn.cursor = rev;
        conn.epochSeen = store_.generationLocked();
    }
    if (batches)
    {
        queue(conn, ws::frame(ws::Text, "{\"t\":\"changes\",\"epoch\":" + quote(epoch) + ",\"from\":" + std::to_string(sinceRev) +
                                            ",\"to\":" + std::to_string(rev) + ",\"ops\":[" + Store::opsJson(*batches, mask) + "]}"));
    }
    else
    {
        queue(conn, ws::frame(ws::Text, "{\"t\":\"snapshot\",\"epoch\":" + quote(epoch) + ",\"rev\":" + std::to_string(rev) +
                                            ",\"state\":" + store_.stateJson(snapshot, mask) + "}"));
    }
    conn.answered = true;
    conn.hadSub = true;
    conn.collections = mask;
}

void Hub::handleMessage(Conn& conn, std::string const& text)
{
    Json message;
    if (!parseJson(text, message) || message.kind != Json::Kind::Object)
    {
        closeWith(conn, kBadMessage, "not a JSON object");
        return;
    }
    auto const* t = message.get("t");
    auto const type = t != nullptr && t->kind == Json::Kind::String ? t->text : std::string{};
    // The motion part of a sub or a motion message; false (and closed) when it names an unknown stream.
    auto const readMotion = [&](Json const* motion, std::vector<Conn::Sub>& subs) {
        subs.assign(streams_.size(), Conn::Sub{});
        if (motion == nullptr || motion->kind == Json::Kind::Null)
        {
            return true;
        }
        if (motion->kind != Json::Kind::Object)
        {
            closeWith(conn, kBadMessage, "motion must be an object");
            return false;
        }
        for (auto const& [name, value] : motion->members)
        {
            auto const it = std::find_if(streams_.begin(), streams_.end(), [&](Stream const& s) { return s.name == name; });
            if (it == streams_.end())
            {
                closeWith(conn, kBadMessage, "unknown stream " + name);
                return false;
            }
            auto& sub = subs[static_cast<std::size_t>(it - streams_.begin())];
            sub.on = true;
            if (value.kind != Json::Kind::Object && value.kind != Json::Kind::Null)
            {
                closeWith(conn, kBadMessage, "motion." + name + " must be an object");
                return false;
            }
            if (auto const* ids = value.get("ids"); ids != nullptr && ids->kind != Json::Kind::Null)
            {
                if (ids->kind != Json::Kind::Array)
                {
                    closeWith(conn, kBadMessage, "motion." + name + ".ids must be an array");
                    return false;
                }
                for (auto const& id : ids->items)
                {
                    auto const text = idText(id);
                    if (!text)
                    {
                        closeWith(conn, kBadMessage, "motion." + name + ".ids: an id is a string or a number");
                        return false;
                    }
                    sub.ids.push_back(*text);
                }
                std::sort(sub.ids.begin(), sub.ids.end());
                // An empty list subscribes no row (not every row).
                if (sub.ids.empty())
                {
                    sub.on = false;
                }
            }
            if (auto const* hz = value.get("hz"); hz != nullptr && hz->kind != Json::Kind::Null)
            {
                auto const rate = jsonDouble(*hz);
                if (hz->kind != Json::Kind::Number || !rate || !(*rate > 0))
                {
                    closeWith(conn, kBadMessage, "motion." + name + ".hz must be a number above 0");
                    return false;
                }
                sub.every = std::max(1, static_cast<int>(std::ceil(static_cast<double>(it->hz) / *rate - 1e-9)));
            }
        }
        return true;
    };
    if (type == "sub")
    {
        auto const* proto = message.get("proto");
        if (proto == nullptr || proto->kind != Json::Kind::Number || proto->text != "1")
        {
            closeWith(conn, kProto, "this server speaks proto 1");
            return;
        }
        Mask mask = kAll;
        if (auto const* collections = message.get("collections"); collections != nullptr && collections->kind != Json::Kind::Null)
        {
            if (collections->kind != Json::Kind::Array)
            {
                closeWith(conn, kBadMessage, "collections must be an array");
                return;
            }
            mask = 0;
            for (auto const& item : collections->items)
            {
                auto const index = item.kind == Json::Kind::String ? store_.collectionIndex(item.text) : -1;
                if (index < 0)
                {
                    closeWith(conn, kBadMessage, "unknown collection " + (item.kind == Json::Kind::String ? item.text : std::string("?")));
                    return;
                }
                mask |= Mask{1} << index;
            }
        }
        std::vector<Conn::Sub> subs;
        if (!readMotion(message.get("motion"), subs))
        {
            return;
        }
        bool haveSince = false;
        std::string sinceEpoch;
        std::uint64_t sinceRev = 0;
        if (auto const* since = message.get("since"); since != nullptr && since->kind != Json::Kind::Null)
        {
            auto const* epoch = since->kind == Json::Kind::Object ? since->get("epoch") : nullptr;
            auto const* rev = since->kind == Json::Kind::Object ? since->get("rev") : nullptr;
            auto const revValue = rev != nullptr && rev->kind == Json::Kind::Number ? jsonUnsigned(*rev) : std::nullopt;
            if (epoch == nullptr || epoch->kind != Json::Kind::String || !revValue)
            {
                closeWith(conn, kBadMessage, "since must be {epoch, rev}");
                return;
            }
            haveSince = true;
            sinceEpoch = epoch->text;
            sinceRev = *revValue;
        }
        if (auto const* agent = message.get("agent"); agent != nullptr && agent->kind == Json::Kind::String)
        {
            conn.agent = agent->text.substr(0, 200);
        }
        conn.motion = std::move(subs);
        answerSub(conn, sinceRev, sinceEpoch, haveSince, mask);
        return;
    }
    if (type == "motion")
    {
        std::vector<Conn::Sub> subs;
        if (readMotion(message.get("motion"), subs))
        {
            conn.motion = std::move(subs);
        }
        return;
    }
    closeWith(conn, kBadMessage, type.empty() ? "a message needs t" : "unknown message " + type);
}

void Hub::captureLoop()
{
    // The function's state is taken here, never on the socket thread: a capture may wait for the function's lock
    // (a long write) while the sockets go on (pings, empty ticks, changes already committed).
    auto nextTick = Clock::now() + options_.tick;
    auto lastOot = Clock::now() - options_.ootGap;
    std::uint64_t index = 0;
    auto const baseHz = std::max<long>(1, 1000 / std::max<long>(1, static_cast<long>(options_.tick.count())));
    int slowest = 1;
    for (auto const& stream : streams_)
    {
        slowest = std::max(slowest, static_cast<int>(std::lround(static_cast<double>(baseHz) / std::max(1, stream.hz))));
    }
    std::vector<std::pair<int, std::string>> deferred;
    while (run_.load())
    {
        bool regular = false;
        bool ootDue = false;
        {
            std::unique_lock lock{captureMu_};
            while (run_.load())
            {
                auto const now = Clock::now();
                regular = now >= nextTick;
                ootDue = (courseAsked_.load() || !deferred.empty()) && now >= lastOot + options_.ootGap;
                if (regular || ootDue)
                {
                    break;
                }
                auto wakeAt = nextTick;
                if (courseAsked_.load() || !deferred.empty())
                {
                    wakeAt = std::min(wakeAt, lastOot + options_.ootGap);
                }
                captureCv_.wait_until(lock, wakeAt);
            }
            courseAsked_.store(false);
        }
        if (!run_.load())
        {
            break;
        }
        // The slow streams on the tick they go with (every `slowest`-th regular tick).
        bool const slow = regular && index % static_cast<std::uint64_t>(slowest) == 0;
        auto capture = source_.capture(slow);
        auto const now = Clock::now();
        for (auto const& key : capture.oot)
        {
            if (std::find(deferred.begin(), deferred.end(), key) == deferred.end())
            {
                deferred.push_back(key);
            }
        }
        capture.oot.clear();
        Event event;
        event.regular = regular;
        event.index = index;
        if (!deferred.empty() && now >= lastOot + options_.ootGap)
        {
            event.oot = std::move(deferred);
            deferred.clear();
            lastOot = now;
        }
        event.capture = std::move(capture);
        if (regular || !event.oot.empty())
        {
            std::lock_guard lock{captureMu_};
            events_.push_back(std::move(event));
            // A socket thread that cannot keep up keeps the newest few (ticks are replaced anyway).
            while (events_.size() > 8)
            {
                events_.pop_front();
            }
        }
        wakeUp();
        if (regular)
        {
            ++index;
            ticks_.fetch_add(1);
            nextTick += options_.tick;
            if (nextTick < now)
            {
                nextTick = now + options_.tick;
            }
        }
    }
}

void Hub::loop()
{
    char buf[65536];
    Clock::time_point epochChanged{};
    std::uint64_t generation = store_.generation();
    while (run_.load())
    {
        {
            std::lock_guard lock{attachMu_};
            for (auto& [fd, leftover] : attaching_)
            {
                int const flags = ::fcntl(fd, F_GETFL, 0);
                ::fcntl(fd, F_SETFL, (flags < 0 ? 0 : flags) | O_NONBLOCK);
                // The kernel keeps little unsent (TCP; not a socket pair): what waits stays in the connection's queue,
                // where a ping goes first and a tick is replaced, not behind what the socket buffered.
                if (options_.notSentLowat > 0)
                {
                    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &options_.notSentLowat, sizeof(options_.notSentLowat));
                }
                // Every message goes at once: Nagle would keep a tick's tail until the client's delayed ACK (up to
                // 200 ms), so the next tick would wait for the socket and be replaced.
                int const one = 1;
                (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                auto conn = std::make_unique<Conn>();
                conn->fd = fd;
                conn->epochSeen = store_.generation();
                conn->nextPing = Clock::now() + options_.ping;
                if (conns_.size() >= options_.maxConnections)
                {
                    logWarn("sync_refused", {{"connections", std::to_string(conns_.size())}});
                    closeWith(*conn, kTooMany, "at most " + std::to_string(options_.maxConnections) + " sync connections");
                }
                else
                {
                    queue(*conn, ws::frame(ws::Text, helloJson()));
                    if (!leftover.empty())
                    {
                        std::vector<ws::Message> messages;
                        conn->decoder.feed(leftover.data(), leftover.size(), messages);
                        for (auto const& m : messages)
                        {
                            if (m.opcode == ws::Text && !conn->closing)
                            {
                                handleMessage(*conn, m.payload);
                            }
                        }
                    }
                }
                conns_.push_back(std::move(conn));
            }
            attaching_.clear();
        }
        // Wake for the next ping, empty tick, sub deadline or stall: at most 100 ms later.
        auto now = Clock::now();
        auto wakeAt = now + std::chrono::milliseconds(100);
        for (auto const& conn : conns_)
        {
            if (!conn->pingQueued)
            {
                wakeAt = std::min(wakeAt, conn->nextPing);
            }
            // The idle tick's moment, only when that rule can add one (not while a tick waits to be written, or one
            // is pending: lastQueued does not move then, and a moment in the past would make poll spin).
            if (conn->answered && !conn->closing && !conn->pending && conn->epochSeen == store_.generation() && conn->unwrittenTick() == conn->out.size())
            {
                wakeAt = std::min(wakeAt, conn->lastQueued + options_.idle - options_.tick);
            }
            if (conn->closing)
            {
                wakeAt = std::min(wakeAt, conn->closeAt);
            }
            if (conn->tickHeld)
            {
                wakeAt = std::min(wakeAt, now + std::chrono::milliseconds(10));
            }
        }
        auto const wait = std::chrono::duration_cast<std::chrono::milliseconds>(wakeAt - now).count();
        std::vector<pollfd> fds;
        fds.push_back(pollfd{wakeFd_, POLLIN, 0});
        for (auto const& conn : conns_)
        {
            // A tick held for the socket to send what it holds: looked at again on the next wake, not on POLLOUT.
            bool const held = conn->tickHeld && conn->offset == 0 && !conn->out.empty() && conn->out.front().tick;
            fds.push_back(pollfd{conn->fd, static_cast<short>(POLLIN | (conn->out.empty() || held ? 0 : POLLOUT)), 0});
        }
        ::poll(fds.data(), static_cast<nfds_t>(fds.size()), static_cast<int>(std::clamp<long long>(wait + 1, 0, 100)));
        rounds_.fetch_add(1);
        if ((fds[0].revents & POLLIN) != 0)
        {
            std::uint64_t value = 0;
            (void)!::read(wakeFd_, &value, sizeof(value));
        }
        for (std::size_t i = 1; i < fds.size() && i - 1 < conns_.size(); ++i)
        {
            auto& conn = *conns_[i - 1];
            if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0 || conn.gone)
            {
                continue;
            }
            auto const n = ::recv(conn.fd, buf, sizeof(buf), MSG_DONTWAIT);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            {
                continue;
            }
            if (n <= 0)
            {
                conn.gone = true;
                continue;
            }
            if (conn.closing)
            {
                continue;
            }
            std::vector<ws::Message> messages;
            if (!conn.decoder.feed(buf, static_cast<std::size_t>(n), messages))
            {
                closeWith(conn, kBadMessage, conn.decoder.error());
            }
            for (auto const& m : messages)
            {
                if (conn.closing)
                {
                    break;
                }
                switch (m.opcode)
                {
                case ws::Text:
                    handleMessage(conn, m.payload);
                    break;
                case ws::Ping:
                    queueControl(conn, ws::frame(ws::Pong, m.payload), Control::Pong);
                    break;
                case ws::Pong:
                    if (conn.pingOut && m.payload == conn.pingPayload)
                    {
                        conn.pingOut = false; // the next ping a ping interval after this one went out
                    }
                    break;
                case ws::Close:
                    dropUnsent(conn);
                    queue(conn, ws::closeFrame(ws::closeCode(m.payload) == 1005 ? 1000 : ws::closeCode(m.payload)));
                    conn.closing = true;
                    conn.closeAt = Clock::now() + std::chrono::milliseconds(200);
                    break;
                default:
                    closeWith(conn, kBadMessage, "binary messages are not used");
                    break;
                }
            }
        }
        now = Clock::now();
        // A new epoch (an import): the connections of the one before get nothing more and go with 4006 once the
        // import's answer is written (epochAnswered), at the latest 2 s later. Their clients come back for a snapshot.
        auto const g = store_.generation();
        if (g != generation)
        {
            generation = g;
            epochChanged = now;
        }
        bool const answered = answeredGeneration_.load() == g || now - epochChanged >= std::chrono::seconds(2);
        for (auto& conn : conns_)
        {
            if (!conn->closing && conn->epochSeen != g && (answered || !conn->answered))
            {
                if (conn->answered)
                {
                    closeWith(*conn, kNewEpoch, "the state was replaced");
                }
                else
                {
                    conn->epochSeen = g; // no sub yet: its hello's epoch is only for logs
                }
            }
        }
        // The captures the capture thread made (ticks regular or out of turn).
        std::deque<Event> events;
        {
            std::lock_guard lock{captureMu_};
            events.swap(events_);
        }
        for (auto const& event : events)
        {
            lastTai_ = event.capture.taiNs;
            lastTaiAt_ = Clock::now();
            tickAll(event);
        }
        for (auto& holder : conns_)
        {
            auto& conn = *holder;
            if (conn.gone)
            {
                continue;
            }
            if (!conn.closing)
            {
                if (!conn.hadSub && now - conn.created > options_.subWait)
                {
                    closeWith(conn, kBadMessage, "no sub within " + std::to_string(options_.subWait.count()) + " ms");
                }
                else if (!conn.out.empty() && now - conn.lastProgress > options_.stall)
                {
                    closeWith(conn, kDead, "the socket took nothing for " + std::to_string(options_.stall.count()) + " ms");
                }
                else if (!conn.pingQueued && now >= conn.nextPing)
                {
                    // The ping before is unanswered when the next is due (a ping interval after it went to the
                    // socket): dead, so a vanished client goes within two ping intervals (10 s). A ping waits in the
                    // queue only behind a message half written; while it waits none is due (the stall rule covers a
                    // socket that takes nothing).
                    if (conn.pingOut)
                    {
                        closeWith(conn, kDead, "no pong to the ping sent " + std::to_string(options_.ping.count()) + " ms ago");
                    }
                    else
                    {
                        conn.pingPayload = std::to_string(++conn.pings);
                        queueControl(conn, ws::frame(ws::Ping, conn.pingPayload), Control::Ping);
                        conn.pingQueued = true;
                    }
                }
                // Liveness: a message at least every idle_ms; an empty tick when nothing else went. It needs nothing of
                // the function, so it goes also while a capture waits for the function's lock.
                // A tick queued and not yet written is that message (it goes when the socket has sent what it holds).
                if (!conn.closing && conn.answered && !conn.pending && conn.epochSeen == g && now - conn.lastQueued >= options_.idle - options_.tick &&
                    conn.unwrittenTick() == conn.out.size())
                {
                    conn.pending = Conn::Pending{{}, false, store_.rev(),
                        lastTai_ + static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - lastTaiAt_).count())};
                }
            }
            pump(conn);
            flush(conn);
        }
        now = Clock::now();
        auto const before = conns_.size();
        conns_.erase(std::remove_if(conns_.begin(), conns_.end(),
                         [&](std::unique_ptr<Conn> const& conn) {
                             bool const done = conn->gone || (conn->closing && (conn->out.empty() || now >= conn->closeAt));
                             if (done)
                             {
                                 ::shutdown(conn->fd, SHUT_RDWR);
                                 ::close(conn->fd);
                             }
                             return done;
                         }),
            conns_.end());
        if (conns_.size() != before || count_.load() != conns_.size())
        {
            count_.store(conns_.size());
        }
    }
}
} // namespace replay::sync
