#pragma once

#include "util/json.hpp"

#include <string>
#include <vector>

// The shared tag list (docs/concepts/clip-tags.md): tags prepared before a show and tags made while tagging, the
// same on every screen. A clip keeps its tags as the comma list it always had (`ClipRef::tags`).
namespace replay
{
// The list a replay starts with until someone stores one.
[[nodiscard]] std::vector<std::string> defaultTagList();
// A tag is 1–40 characters (code points) without commas, trimmed of spaces, tabs and line ends. Empty when it is not one.
// Tags are the same "without case" in ASCII only (A–Z = a–z; no Unicode case folding: É and é are two tags).
[[nodiscard]] std::string cleanTag(std::string const& text);
// `text` trimmed as cleanTag trims it (a lookup of a tag that is there, whatever its length).
[[nodiscard]] std::string trimTag(std::string const& text);
// From a JSON array of strings: trimmed, each a tag, none twice (case-insensitive). False with `problem` otherwise.
bool readTagList(Json const& tags, std::vector<std::string>& out, std::string& problem);
// A clip's comma list as tags (trimmed, empty ones left out), and back.
[[nodiscard]] std::vector<std::string> splitTags(std::string const& tags);
[[nodiscard]] std::string joinTags(std::vector<std::string> const& tags);
// `tags` with every `from` (case-insensitive) as `to`, once; unchanged when it has no `from`.
[[nodiscard]] std::string renameTag(std::string const& tags, std::string const& from, std::string const& to);
[[nodiscard]] bool sameTag(std::string const& a, std::string const& b);

// Tag colours (1.8.7-lm.14): a tag's colour as "#rrggbb", kept by the tag's lower-case name. Stored apart from the
// list, so the list stays an array of names.
using TagColours = std::vector<std::pair<std::string, std::string>>;
// "#rrggbb" (any case, given back lower-case), or empty when `text` is not one.
[[nodiscard]] std::string cleanColour(std::string const& text);
// The key a tag's colour is kept by.
[[nodiscard]] std::string tagKey(std::string const& tag);
// From a JSON object {"<tag>": "#rrggbb"}: the colours that read (others left out).
[[nodiscard]] TagColours readTagColours(Json const& doc);
[[nodiscard]] std::string tagColoursJson(TagColours const& colours);
// The colour of `tag`, empty without one.
[[nodiscard]] std::string colourOf(TagColours const& colours, std::string const& tag);
// `colours` with `tag`'s colour set (an empty colour removes it).
[[nodiscard]] TagColours withColour(TagColours colours, std::string const& tag, std::string const& colour);
} // namespace replay
