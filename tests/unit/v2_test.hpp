#pragma once
// Helpers for tests that drive the replay through /api/v2 (SPECIFICATION.md §14.8) and read its state (§14.7).
#include <doctest/doctest.h>

#include "app/engine.hpp"
#include "ops/api.hpp"
#include "util/json.hpp"

#include <string>

namespace replay::test
{
// One request to /api/v2<path>.
inline HttpResponse v2(Engine& engine, std::string method, std::string const& path, std::string body = {}, std::string query = {})
{
    HttpRequest request;
    request.method = std::move(method);
    request.path = "/api/v2" + path;
    request.body = std::move(body);
    request.query = std::move(query);
    return handleApi(engine, request);
}

// JSON that must parse; an empty text (no entity) is the empty value.
inline Json parsedJson(std::string const& text)
{
    Json json;
    if (!text.empty())
    {
        REQUIRE_MESSAGE(parseJson(text, json), text);
    }
    return json;
}

// The "id" (or another string member) of an answer; empty without one.
inline std::string member(HttpResponse const& response, char const* key = "id")
{
    auto const json = parsedJson(response.body);
    auto const* field = json.get(key);
    return field != nullptr && field->kind == Json::Kind::String ? field->text : std::string{};
}

// The error code of an answer; empty for a success.
inline std::string errorCode(HttpResponse const& response)
{
    auto const json = parsedJson(response.body);
    auto const* error = json.get("error");
    return error != nullptr && error->get("code") != nullptr ? error->get("code")->text : std::string{};
}

// An entity of the committed state now (the engine's own changes committed first): {} when there is none.
inline Json entity(Engine& engine, int collection, std::string const& id)
{
    engine.commitSync();
    return parsedJson(engine.syncStore().entity(collection, id));
}

inline Json channel(Engine& engine, int index)
{
    return entity(engine, Engine::kSyncChannels, std::to_string(index));
}

// A field as text: a string's text, a number's digits, true/false/null; "<none>" when absent.
inline std::string text(Json const& json, char const* key)
{
    auto const* field = json.get(key);
    if (field == nullptr)
    {
        return "<none>";
    }
    switch (field->kind)
    {
    case Json::Kind::Bool:
        return field->boolean ? "true" : "false";
    case Json::Kind::Null:
        return "null";
    default:
        return field->text;
    }
}

// The newest `channels` stream row of a channel (columns: pos_ns at 1, pos_rate 2, speed 5, target_speed 6, tc 7,
// clip_left_ns 8, list_left_ns 9).
inline Json motionRow(Engine& engine, int index)
{
    auto const capture = engine.syncCapture();
    for (auto const& row : capture.rows[0])
    {
        if (row.id == std::to_string(index))
        {
            return parsedJson(row.json);
        }
    }
    return {};
}

// A clip's tag ids ("tag-2,tag-1") as their names ("Save, Goal").
inline std::string tagNames(Engine& engine, std::string const& ids)
{
    std::string out;
    std::size_t start = 0;
    auto const tags = engine.tags();
    while (start < ids.size())
    {
        auto const end = std::min(ids.find(',', start), ids.size());
        auto const id = ids.substr(start, end - start);
        for (auto const& tag : tags)
        {
            if (tag.id == id)
            {
                out += (out.empty() ? "" : ", ") + tag.name;
            }
        }
        start = end + 1;
    }
    return out;
}
} // namespace replay::test
