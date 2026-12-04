#pragma once

// IS-07 tally receivers on nmos-cpp (the Livemotion stack's docs/tally-is07.md §4.2.1): two boolean WebSocket
// receivers per slot (Program, Preview), IS-05 activation, one nmos::events_ws_client per connection URI.
// Self-contained (nmos-cpp and the standard library only), so mxl-multiviewer takes the same file.
//
// What nmos-cpp's events_ws_client does not do and this adds: a lost link (no message for kLostAfterS, or the
// connection failed or closed) is reported as lost, and the connection is opened again with a backoff
// (1 s doubling to 10 s) with the same subscriptions. The receivers stay activated meanwhile (IS-05 /active
// unchanged), so the controller does not have to connect them again.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace nmos
{
struct node_model;
struct resource;
} // namespace nmos

namespace slog
{
class base_gate;
}

namespace tally_is07
{
enum class Kind
{
    program,
    preview,
};

// none: not activated (no Source); pending: activated, no state yet (off); ok: a state on a live link;
// lost: the connection failed or no message for kLostAfterS (off, unknown).
enum class Link
{
    none,
    pending,
    ok,
    lost,
};

[[nodiscard]] char const* linkName(Link link);

// TAI "<seconds>:<nanoseconds>" in ns; 0 when it does not parse.
[[nodiscard]] std::int64_t parseTaiNs(std::string const& text);

struct Receiver
{
    int slot = 0;            // the caller's slot number
    Kind kind = Kind::program;
    std::string id;          // IS-04/IS-05 receiver id
    std::string label;       // e.g. "LSM A Tally Program"
    std::string description;
};

// The receiver's value and link changed. `value` is false unless `link` is ok. `originNs`/`creationNs` are the
// state's timing (TAI ns), 0 when not from a state message. Called in order, never with an internal lock held.
using Callback = std::function<void(int slot, Kind kind, bool value, Link link, std::int64_t originNs, std::int64_t creationNs)>;

class Receivers
{
public:
    static constexpr int kLostAfterS = 12;

    Receivers(std::vector<Receiver> receivers, Callback callback, slog::base_gate& gate);
    ~Receivers();
    Receivers(Receivers const&) = delete;
    Receivers& operator=(Receivers const&) = delete;

    [[nodiscard]] std::vector<std::string> ids() const;
    // Inserts the IS-04 receivers and their IS-05 resources (with the model's write lock held) and starts the
    // watchdog. Format data, transport websocket, caps application/json + boolean, no interface bindings, no tags,
    // IS-05 constraints connection_uri, connection_authorization, ext_is_07_source_id, ext_is_07_rest_api_url.
    void insert(nmos::node_model& model, std::string const& deviceId);
    // From the node's connection_activated handler (model write lock held). False when `resource` is not one of
    // these receivers. Subscribes (master_enable with connection_uri and ext_is_07_source_id) or unsubscribes.
    bool activated(nmos::resource const& resource, nmos::resource const& connection);
    // Closes every connection; no callback after it returns.
    void stop();

    struct Impl;

private:
    std::shared_ptr<Impl> impl_;
};
} // namespace tally_is07
