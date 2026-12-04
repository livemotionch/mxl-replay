#include <doctest/doctest.h>

// The IS-07 tally receivers on nmos-cpp (src/nmos/tally_receivers): the resources as the stack's contract has
// them (docs/tally-is07.md §4.2.1 in lm-mxl-stack), the activation, and a lost link on a connection failure.

#include "nmos/tally_receivers.hpp"

#include "nmos/connection_resources.h"
#include "nmos/log_gate.h"
#include "nmos/media_type.h"
#include "nmos/model.h"
#include "nmos/node_resources.h"
#include "nmos/transport.h"
#include "nmos/resource.h"
#include "nmos/settings.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace
{
struct Seen
{
    int slot;
    tally_is07::Kind kind;
    bool value;
    tally_is07::Link link;
};

std::string su(utility::string_t const& text)
{
    return utility::conversions::to_utf8string(text);
}
} // namespace

TEST_CASE("is-07 tally: TAI timestamps")
{
    CHECK(tally_is07::parseTaiNs("1700000000:500") == 1700000000000000500LL);
    CHECK(tally_is07::parseTaiNs("0:0") == 0);
    CHECK(tally_is07::parseTaiNs("12:999999999") == 12999999999LL);
    for (auto const* bad : {"", "12", ":5", "12:", "12:1000000000", "a:1", "1:x", "-1:0", "1:2:3"})
    {
        CHECK(tally_is07::parseTaiNs(bad) == 0);
    }
}

TEST_CASE("is-07 tally: receiver resources, activation, a failed connection is lost")
{
    std::ostringstream discard;
    nmos::experimental::log_model logModel;
    nmos::experimental::log_gate gate(discard, discard, logModel);
    nmos::node_model model;
    model.settings = web::json::value::object();
    nmos::insert_node_default_settings(model.settings);

    std::mutex mutex;
    std::condition_variable cv;
    std::vector<Seen> seen;
    std::string const programId = "11111111-0000-0000-0000-000000000001";
    std::string const previewId = "11111111-0000-0000-0000-000000000002";
    tally_is07::Receivers receivers({{1, tally_is07::Kind::program, programId, "LSM A Tally Program", "program"},
                                        {1, tally_is07::Kind::preview, previewId, "LSM A Tally Preview", "preview"}},
        [&](int slot, tally_is07::Kind kind, bool value, tally_is07::Link link, std::int64_t, std::int64_t) {
            std::lock_guard lock{mutex};
            seen.push_back({slot, kind, value, link});
            cv.notify_all();
        },
        gate);
    CHECK(receivers.ids() == std::vector<std::string>{programId, previewId});
    {
        auto lock = model.write_lock();
        receivers.insert(model, "22222222-0000-0000-0000-000000000000");
    }

    auto const receiver = nmos::find_resource(model.node_resources, {utility::conversions::to_string_t(programId), nmos::types::receiver});
    REQUIRE(receiver != model.node_resources.end());
    auto const& data = receiver->data;
    CHECK(su(data.at(U("label")).as_string()) == "LSM A Tally Program");
    CHECK(su(data.at(U("format")).as_string()) == "urn:x-nmos:format:data");
    CHECK(su(data.at(U("transport")).as_string()) == "urn:x-nmos:transport:websocket");
    CHECK(su(data.at(U("caps")).serialize()) == R"({"event_types":["boolean"],"media_types":["application/json"]})");
    CHECK(su(data.at(U("subscription")).serialize()) == R"({"active":false,"sender_id":null})");
    CHECK(data.at(U("interface_bindings")).size() == 0);
    CHECK(su(data.at(U("tags")).serialize()) == "{}");
    CHECK(su(data.at(U("device_id")).as_string()) == "22222222-0000-0000-0000-000000000000");

    auto const connection = nmos::find_resource(model.connection_resources, {utility::conversions::to_string_t(programId), nmos::types::receiver});
    REQUIRE(connection != model.connection_resources.end());
    auto const& constraints = connection->data.at(U("constraints"));
    REQUIRE(constraints.size() == 1);
    CHECK(su(constraints.at(0).serialize()) ==
          R"({"connection_authorization":{},"connection_uri":{},"ext_is_07_rest_api_url":{},"ext_is_07_source_id":{}})");

    // An MXL receiver is not ours.
    auto const other = nmos::make_data_receiver(U("33333333-0000-0000-0000-000000000000"), U("22222222-0000-0000-0000-000000000000"),
        nmos::transports::websocket, {}, nmos::media_types::application_json, model.settings);
    CHECK_FALSE(receivers.activated(other, other));

    // Activated against a port nothing listens on: pending at once, then lost (the connection failed).
    auto active = *connection;
    active.data[U("active")][U("master_enable")] = web::json::value::boolean(true);
    active.data[U("active")][U("sender_id")] = web::json::value::string(U("44444444-0000-0000-0000-000000000000"));
    auto& params = active.data[U("active")][U("transport_params")][0];
    params[U("connection_uri")] = web::json::value::string(U("ws://127.0.0.1:9/x-nmos/events/ws"));
    params[U("ext_is_07_source_id")] = web::json::value::string(U("55555555-0000-0000-0000-000000000000"));
    CHECK(receivers.activated(*receiver, active));
    {
        std::unique_lock lock{mutex};
        REQUIRE(!seen.empty());
        CHECK(seen[0].slot == 1);
        CHECK(seen[0].kind == tally_is07::Kind::program);
        CHECK(seen[0].link == tally_is07::Link::pending);
        CHECK(cv.wait_for(lock, std::chrono::seconds(10), [&] { return seen.size() >= 2; }));
        REQUIRE(seen.size() >= 2);
        CHECK(seen[1].link == tally_is07::Link::lost);
        CHECK_FALSE(seen[1].value);
    }

    // Deactivated: none (not connected is not lost).
    active.data[U("active")][U("master_enable")] = web::json::value::boolean(false);
    CHECK(receivers.activated(*receiver, active));
    {
        std::lock_guard lock{mutex};
        CHECK(seen.back().link == tally_is07::Link::none);
    }
    auto const count = [&] {
        std::lock_guard lock{mutex};
        return seen.size();
    }();
    // Nothing more once it is not activated (no reconnect attempts reported).
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    {
        std::lock_guard lock{mutex};
        CHECK(seen.size() == count);
    }
    receivers.stop();
}
