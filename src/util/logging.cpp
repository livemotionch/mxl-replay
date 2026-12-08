#include "util/logging.hpp"

#include <iostream>
#include <mutex>

namespace replay
{
namespace
{
LogLevel gLevel = LogLevel::Info;
bool gJson = true;
std::mutex gMu;

char const* levelName(LogLevel level)
{
    switch (level)
    {
    case LogLevel::Error:
        return "error";
    case LogLevel::Warn:
        return "warn";
    case LogLevel::Info:
        return "info";
    case LogLevel::Debug:
        return "debug";
    }
    return "info";
}
} // namespace

void setLogLevel(LogLevel level)
{
    gLevel = level;
}

void setLogFormatJson(bool json)
{
    gJson = json;
}

LogLevel parseLogLevel(std::string const& text)
{
    if (text == "error")
    {
        return LogLevel::Error;
    }
    if (text == "warn" || text == "warning")
    {
        return LogLevel::Warn;
    }
    if (text == "debug")
    {
        return LogLevel::Debug;
    }
    return LogLevel::Info;
}

std::size_t utf8Sequence(std::string const& text, std::size_t i)
{
    auto const at = [&](std::size_t k) { return i + k < text.size() ? static_cast<unsigned char>(text[i + k]) : 0u; };
    auto const cont = [&](std::size_t k) { return (at(k) & 0xC0u) == 0x80u; };
    unsigned const c = at(0);
    if (c < 0x80)
    {
        return 1;
    }
    if (c >= 0xC2 && c <= 0xDF)
    {
        return cont(1) ? 2 : 0;
    }
    if (c >= 0xE0 && c <= 0xEF)
    {
        unsigned const c1 = at(1);
        bool const ok = cont(1) && cont(2) && !(c == 0xE0 && c1 < 0xA0) && !(c == 0xED && c1 >= 0xA0); // overlong, surrogate
        return ok ? 3 : 0;
    }
    if (c >= 0xF0 && c <= 0xF4)
    {
        unsigned const c1 = at(1);
        bool const ok = cont(1) && cont(2) && cont(3) && !(c == 0xF0 && c1 < 0x90) && !(c == 0xF4 && c1 >= 0x90);
        return ok ? 4 : 0;
    }
    return 0;
}

bool validUtf8(std::string const& text)
{
    for (std::size_t i = 0; i < text.size();)
    {
        auto const n = utf8Sequence(text, i);
        if (n == 0)
        {
            return false;
        }
        i += n;
    }
    return true;
}

std::size_t codePoints(std::string const& text)
{
    std::size_t count = 0;
    for (std::size_t i = 0; i < text.size(); ++count)
    {
        auto const n = utf8Sequence(text, i);
        i += n == 0 ? 1 : n;
    }
    return count;
}

std::string jsonEscape(std::string const& text)
{
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();)
    {
        char const c = text[i];
        if (static_cast<unsigned char>(c) >= 0x80)
        {
            auto const n = utf8Sequence(text, i);
            if (n == 0)
            {
                out += "\xEF\xBF\xBD"; // U+FFFD
                ++i;
            }
            else
            {
                out.append(text, i, n);
                i += n;
            }
            continue;
        }
        ++i;
        switch (c)
        {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
            break;
        case '\n':
            out += "\\n";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20)
            {
                // Other control characters (tab, CR …) are not allowed raw in a JSON string.
                static char const hex[] = "0123456789abcdef";
                out += "\\u00";
                out.push_back(hex[(c >> 4) & 0xf]);
                out.push_back(hex[c & 0xf]);
            }
            else
            {
                out.push_back(c);
            }
            break;
        }
    }
    return out;
}

void logMessage(LogLevel level, std::string const& event, LogFields const& fields)
{
    if (static_cast<int>(level) > static_cast<int>(gLevel))
    {
        return;
    }
    std::lock_guard lock{gMu};
    if (!gJson)
    {
        std::cerr << levelName(level) << ' ' << event;
        for (auto const& field : fields)
        {
            std::cerr << ' ' << field.first << '=' << field.second;
        }
        std::cerr << '\n';
        return;
    }
    std::cerr << "{\"level\":\"" << levelName(level) << "\",\"event\":\"" << jsonEscape(event) << '"';
    for (auto const& field : fields)
    {
        std::cerr << ",\"" << jsonEscape(field.first) << "\":\"" << jsonEscape(field.second) << '"';
    }
    std::cerr << "}\n";
}
} // namespace replay
