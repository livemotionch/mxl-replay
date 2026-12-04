#include "nmos/tally_receivers.hpp"

#include "cpprest/ws_client.h"
#include "nmos/connection_resources.h"
#include "nmos/event_type.h"
#include "nmos/events_ws_client.h"
#include "nmos/format.h"
#include "nmos/media_type.h"
#include "nmos/model.h"
#include "nmos/node_resources.h"
#include "nmos/slog.h"
#include "nmos/transport.h"
#include "pplx/pplxtasks.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

namespace tally_is07
{
namespace
{
using Clock = std::chrono::steady_clock;

utility::string_t us(std::string const& text)
{
    return utility::conversions::to_string_t(text);
}

std::string su(utility::string_t const& text)
{
    return utility::conversions::to_utf8string(text);
}

web::json::value const* member(web::json::value const& object, utility::string_t const& key)
{
    if (!object.is_object() || !object.has_field(key))
    {
        return nullptr;
    }
    return &object.at(key);
}

std::string stringMember(web::json::value const& object, utility::string_t const& key)
{
    auto const* value = member(object, key);
    return value != nullptr && value->is_string() ? su(value->as_string()) : std::string{};
}

constexpr int kHeartbeatS = 5;
constexpr int kMaxBackoffS = 10;
} // namespace

char const* linkName(Link link)
{
    switch (link)
    {
    case Link::pending:
        return "pending";
    case Link::ok:
        return "ok";
    case Link::lost:
        return "lost";
    case Link::none:
        break;
    }
    return "none";
}

std::int64_t parseTaiNs(std::string const& text)
{
    auto const colon = text.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= text.size())
    {
        return 0;
    }
    try
    {
        std::size_t used = 0;
        auto const seconds = std::stoll(text.substr(0, colon), &used);
        if (used != colon || seconds < 0)
        {
            return 0;
        }
        auto const fraction = text.substr(colon + 1);
        auto const nanoseconds = std::stoll(fraction, &used);
        if (used != fraction.size() || nanoseconds < 0 || nanoseconds > 999999999)
        {
            return 0;
        }
        return seconds * 1000000000LL + nanoseconds;
    }
    catch (std::exception const&)
    {
        return 0;
    }
}

struct Receivers::Impl : std::enable_shared_from_this<Receivers::Impl>
{
    struct Event
    {
        int slot;
        Kind kind;
        bool value;
        Link link;
        std::int64_t originNs;
        std::int64_t creationNs;
    };
    struct Sub
    {
        bool active = false;
        std::string uri;
        std::string source;
        Link link = Link::none;
        Clock::time_point since{};
    };
    // The client calls of one connection, one after the other: the client sends a subscription command at once
    // on a connection it is still opening, which fails.
    struct Chain
    {
        std::mutex mutex;
        pplx::task<void> task = pplx::task_from_result();
    };
    struct Conn
    {
        std::shared_ptr<nmos::events_ws_client> client;
        std::shared_ptr<Chain> chain;
        std::uint64_t generation = 0;
        Clock::time_point lastMessage{};
        bool failed = false;
        Clock::time_point retryAt{};
        int backoffS = 1;
    };
    using Actions = std::vector<std::function<void()>>;

    Impl(std::vector<Receiver> r, Callback cb, slog::base_gate& g)
        : receivers(std::move(r))
        , callback(std::move(cb))
        , gate(g)
        , subs(receivers.size())
    {
    }

    std::vector<Receiver> const receivers;
    Callback const callback;
    slog::base_gate& gate;

    // Lock order: mutex, then dispatchMutex. No events_ws_client call is made with either held (the client calls
    // the handlers below with its own lock held).
    std::mutex mutex;
    std::mutex dispatchMutex;
    std::condition_variable cv;
    std::vector<Sub> subs;
    std::map<std::string, Conn> conns;
    std::uint64_t nextGeneration = 1;
    bool stopping = false;
    std::atomic<bool> stopped{false};
    std::thread watchdog;

    int find(std::string const& id) const
    {
        for (std::size_t i = 0; i < receivers.size(); ++i)
        {
            if (receivers[i].id == id)
            {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    bool anyActive(std::string const& uri) const
    {
        return std::any_of(subs.begin(), subs.end(), [&](Sub const& sub) { return sub.active && sub.uri == uri; });
    }

    void push(std::vector<Event>& events, std::size_t i, bool value, Link link, std::int64_t originNs = 0, std::int64_t creationNs = 0) const
    {
        events.push_back({receivers[i].slot, receivers[i].kind, value, link, originNs, creationNs});
    }

    // Hands the events to the callback in order, after `lock` is released; then runs the client calls.
    void finish(std::unique_lock<std::mutex>& lock, std::vector<Event> const& events, Actions& actions)
    {
        if (!events.empty())
        {
            std::unique_lock dispatch{dispatchMutex};
            lock.unlock();
            if (!stopped.load())
            {
                for (auto const& event : events)
                {
                    callback(event.slot, event.kind, event.value, event.link, event.originNs, event.creationNs);
                }
            }
        }
        else if (lock.owns_lock())
        {
            lock.unlock();
        }
        for (auto& action : actions)
        {
            action();
        }
    }

    void markLost(std::string const& uri, std::vector<Event>& events)
    {
        for (std::size_t i = 0; i < subs.size(); ++i)
        {
            auto& sub = subs[i];
            if (sub.active && sub.uri == uri && sub.link != Link::lost)
            {
                sub.link = Link::lost;
                push(events, i, false, Link::lost);
            }
        }
    }

    static void release(std::shared_ptr<nmos::events_ws_client> client, Actions& actions)
    {
        if (!client)
        {
            return;
        }
        // Its destructor closes the connection and waits: not on a thread the client or the node needs.
        actions.push_back([client = std::move(client)]() mutable { std::thread([c = std::move(client)]() mutable { c.reset(); }).detach(); });
    }

    // Appends `call` (a client call returning its task) to the connection's chain; a failure of it is the
    // connection's failure.
    void enqueue(Conn const& conn, std::string const& uri, std::function<pplx::task<void>()> call, Actions& actions)
    {
        std::weak_ptr<Impl> weak = shared_from_this();
        auto const generation = conn.generation;
        actions.push_back([weak, chain = conn.chain, uri, generation, call = std::move(call)] {
            auto fail = [weak, uri, generation](std::string const& why) {
                if (auto self = weak.lock())
                {
                    self->onFailure(uri, generation, why);
                }
            };
            std::lock_guard lock{chain->mutex};
            chain->task = chain->task.then([call, fail](pplx::task<void> previous) {
                try
                {
                    previous.get();
                }
                catch (...)
                {
                }
                try
                {
                    return call().then([fail](pplx::task<void> done) {
                        try
                        {
                            done.get();
                        }
                        catch (std::exception const& e)
                        {
                            fail(e.what());
                        }
                    });
                }
                catch (std::exception const& e)
                {
                    fail(e.what());
                    return pplx::task_from_result();
                }
            });
        });
    }

    void subscribeAction(Conn const& conn, std::string const& uri, std::size_t i, std::string const& source, Actions& actions)
    {
        auto client = conn.client;
        auto const id = receivers[i].id;
        enqueue(conn, uri, [client, uri, id, source] { return client->subscribe(us(id), web::uri(us(uri)), us(source)); }, actions);
    }

    // A new client (and connection) for `uri` with every active subscription on it.
    void open(std::string const& uri, Actions& actions)
    {
        auto& conn = conns[uri];
        release(std::move(conn.client), actions);
        conn.generation = nextGeneration++;
        conn.failed = false;
        conn.lastMessage = Clock::now();
        auto client = std::make_shared<nmos::events_ws_client>(web::websockets::client::websocket_client_config{}, kHeartbeatS, gate);
        std::weak_ptr<Impl> weak = shared_from_this();
        auto const generation = conn.generation;
        client->set_message_handler([weak, uri, generation](web::uri const&, web::json::value const& message) {
            if (auto self = weak.lock())
            {
                self->onMessage(uri, generation, message);
            }
        });
        client->set_close_handler([weak, uri, generation](web::uri const&, web::websockets::client::websocket_close_status, utility::string_t const& reason) {
            if (auto self = weak.lock())
            {
                self->onFailure(uri, generation, "closed " + su(reason));
            }
        });
        conn.client = client;
        conn.chain = std::make_shared<Chain>();
        for (std::size_t i = 0; i < subs.size(); ++i)
        {
            if (subs[i].active && subs[i].uri == uri)
            {
                subscribeAction(conn, uri, i, subs[i].source, actions);
            }
        }
    }

    void onFailure(std::string const& uri, std::uint64_t generation, std::string const& why)
    {
        std::unique_lock lock{mutex};
        auto const it = conns.find(uri);
        if (stopping || it == conns.end() || it->second.generation != generation || it->second.failed)
        {
            return;
        }
        auto& conn = it->second;
        conn.failed = true;
        conn.retryAt = Clock::now() + std::chrono::seconds(conn.backoffS);
        slog::log<slog::severities::error>(gate, SLOG_FLF) << "IS-07 tally connection to " << us(uri) << " failed (" << us(why) << "), again in "
                                                             << conn.backoffS << " s";
        conn.backoffS = std::min(conn.backoffS * 2, kMaxBackoffS);
        std::vector<Event> events;
        markLost(uri, events);
        Actions actions;
        finish(lock, events, actions);
    }

    void onMessage(std::string const& uri, std::uint64_t generation, web::json::value const& message)
    {
        std::unique_lock lock{mutex};
        auto const it = conns.find(uri);
        if (stopping || it == conns.end() || it->second.generation != generation)
        {
            return;
        }
        auto& conn = it->second;
        conn.lastMessage = Clock::now();
        conn.backoffS = 1;
        if (stringMember(message, U("message_type")) != "state")
        {
            return; // health, reboot, shutdown: only the link is kept alive
        }
        auto const* identity = member(message, U("identity"));
        auto const* payload = member(message, U("payload"));
        auto const* timing = member(message, U("timing"));
        auto const* value = payload != nullptr ? member(*payload, U("value")) : nullptr;
        if (identity == nullptr || value == nullptr || !value->is_boolean())
        {
            return;
        }
        auto const source = stringMember(*identity, U("source_id"));
        std::int64_t const originNs = timing != nullptr ? parseTaiNs(stringMember(*timing, U("origin_timestamp"))) : 0;
        std::int64_t const creationNs = timing != nullptr ? parseTaiNs(stringMember(*timing, U("creation_timestamp"))) : 0;
        std::vector<Event> events;
        for (std::size_t i = 0; i < subs.size(); ++i)
        {
            auto& sub = subs[i];
            if (sub.active && sub.uri == uri && sub.source == source)
            {
                sub.link = Link::ok;
                push(events, i, value->as_bool(), Link::ok, originNs, creationNs);
            }
        }
        Actions actions;
        finish(lock, events, actions);
    }

    void tick()
    {
        std::unique_lock lock{mutex};
        if (stopping)
        {
            return;
        }
        auto const now = Clock::now();
        auto const lostAfter = std::chrono::seconds(kLostAfterS);
        std::vector<Event> events;
        Actions actions;
        for (auto& [uri, conn] : conns)
        {
            if (!anyActive(uri))
            {
                continue;
            }
            if (conn.failed)
            {
                if (now >= conn.retryAt)
                {
                    slog::log<slog::severities::info>(gate, SLOG_FLF) << "IS-07 tally connecting again to " << us(uri);
                    auto const backoff = conn.backoffS;
                    open(uri, actions);
                    conns[uri].backoffS = backoff;
                }
            }
            else if (now - conn.lastMessage > lostAfter)
            {
                slog::log<slog::severities::error>(gate, SLOG_FLF) << "IS-07 tally: no message from " << us(uri) << " for " << kLostAfterS << " s";
                conn.failed = true;
                conn.retryAt = now;
                markLost(uri, events);
            }
        }
        // A subscription whose state never came (the source is not on that server).
        for (std::size_t i = 0; i < subs.size(); ++i)
        {
            if (subs[i].active && subs[i].link == Link::pending && now - subs[i].since > lostAfter)
            {
                subs[i].link = Link::lost;
                push(events, i, false, Link::lost);
            }
        }
        finish(lock, events, actions);
    }

    void run()
    {
        std::unique_lock lock{mutex};
        while (!stopping)
        {
            cv.wait_for(lock, std::chrono::milliseconds(250));
            if (stopping)
            {
                break;
            }
            lock.unlock();
            tick();
            lock.lock();
        }
    }
};

Receivers::Receivers(std::vector<Receiver> receivers, Callback callback, slog::base_gate& gate)
    : impl_(std::make_shared<Impl>(std::move(receivers), std::move(callback), gate))
{
}

Receivers::~Receivers()
{
    stop();
}

std::vector<std::string> Receivers::ids() const
{
    std::vector<std::string> out;
    for (auto const& receiver : impl_->receivers)
    {
        out.push_back(receiver.id);
    }
    return out;
}

void Receivers::insert(nmos::node_model& model, std::string const& deviceId)
{
    for (auto const& receiver : impl_->receivers)
    {
        auto resource = nmos::make_data_receiver(us(receiver.id), us(deviceId), nmos::transports::websocket, {}, nmos::media_types::application_json,
            {nmos::event_types::boolean}, model.settings);
        resource.data[U("label")] = web::json::value::string(us(receiver.label));
        resource.data[U("description")] = web::json::value::string(us(receiver.description));
        resource.data[U("tags")] = web::json::value::object();
        resource.data[U("interface_bindings")] = web::json::value::array();
        nmos::insert_resource(model.node_resources, std::move(resource));
        auto connection = nmos::make_connection_events_websocket_receiver(us(receiver.id), model.settings);
        // §4.2.1: the four keys, none constrained (nmos-cpp constrains connection_authorization to false).
        auto& constraints = connection.data[U("constraints")];
        for (auto& leg : constraints.as_array())
        {
            leg[U("connection_authorization")] = web::json::value::object();
        }
        nmos::insert_resource(model.connection_resources, std::move(connection));
    }
    std::lock_guard lock{impl_->mutex};
    if (!impl_->watchdog.joinable() && !impl_->stopping)
    {
        impl_->watchdog = std::thread([impl = impl_.get()] { impl->run(); });
    }
}

bool Receivers::activated(nmos::resource const& resource, nmos::resource const& connection)
{
    if (resource.type != nmos::types::receiver)
    {
        return false;
    }
    int const index = impl_->find(su(resource.id));
    if (index < 0)
    {
        return false;
    }
    auto const i = static_cast<std::size_t>(index);
    bool enable = false;
    std::string uri;
    std::string source;
    if (auto const* active = member(connection.data, U("active")))
    {
        auto const* masterEnable = member(*active, U("master_enable"));
        enable = masterEnable != nullptr && masterEnable->is_boolean() && masterEnable->as_bool();
        auto const* params = member(*active, U("transport_params"));
        if (params != nullptr && params->is_array() && params->size() > 0)
        {
            uri = stringMember(params->at(0), U("connection_uri"));
            source = stringMember(params->at(0), U("ext_is_07_source_id"));
        }
    }
    bool const on = enable && !uri.empty() && !source.empty();
    auto& impl = *impl_;
    std::unique_lock lock{impl.mutex};
    if (impl.stopping)
    {
        return true;
    }
    std::vector<Impl::Event> events;
    Impl::Actions actions;
    auto& sub = impl.subs[i];
    if (sub.active && (!on || sub.uri != uri))
    {
        auto const oldUri = sub.uri;
        sub.active = false;
        auto const it = impl.conns.find(oldUri);
        if (it != impl.conns.end())
        {
            if (!impl.anyActive(oldUri))
            {
                Impl::release(std::move(it->second.client), actions);
                impl.conns.erase(it);
            }
            else if (!it->second.failed)
            {
                auto client = it->second.client;
                auto const id = impl.receivers[i].id;
                impl.enqueue(it->second, oldUri, [client, id] { return client->unsubscribe(us(id)); }, actions);
            }
        }
    }
    if (on)
    {
        // A new activation (also of the same source): off until its state comes, which is a new baseline.
        sub = Impl::Sub{true, uri, source, Link::pending, Clock::now()};
        impl.push(events, i, false, Link::pending);
        auto const it = impl.conns.find(uri);
        if (it == impl.conns.end())
        {
            impl.open(uri, actions);
        }
        else if (!it->second.failed)
        {
            impl.subscribeAction(it->second, uri, i, source, actions);
        }
        // A failed connection is opened again by the watchdog, with this subscription.
    }
    else if (sub.link != Link::none || sub.active)
    {
        sub = Impl::Sub{};
        impl.push(events, i, false, Link::none);
    }
    impl.finish(lock, events, actions);
    return true;
}

void Receivers::stop()
{
    if (!impl_)
    {
        return;
    }
    std::vector<std::shared_ptr<nmos::events_ws_client>> clients;
    {
        std::lock_guard lock{impl_->mutex};
        if (impl_->stopping && !impl_->watchdog.joinable())
        {
            return;
        }
        impl_->stopping = true;
        for (auto& [uri, conn] : impl_->conns)
        {
            clients.push_back(std::move(conn.client));
        }
        impl_->conns.clear();
    }
    impl_->cv.notify_all();
    if (impl_->watchdog.joinable())
    {
        impl_->watchdog.join();
    }
    {
        std::lock_guard dispatch{impl_->dispatchMutex};
        impl_->stopped.store(true);
    }
    clients.clear(); // closes the connections
}
} // namespace tally_is07
