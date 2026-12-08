#pragma once

#include <string>
#include <utility>
#include <vector>

namespace replay
{
enum class LogLevel
{
    Error,
    Warn,
    Info,
    Debug
};

using LogFields = std::vector<std::pair<std::string, std::string>>;

void setLogLevel(LogLevel level);
void setLogFormatJson(bool json);
LogLevel parseLogLevel(std::string const& text);
void logMessage(LogLevel level, std::string const& event, LogFields const& fields = {});

inline void logInfo(std::string const& event, LogFields const& fields = {})
{
    logMessage(LogLevel::Info, event, fields);
}
inline void logWarn(std::string const& event, LogFields const& fields = {})
{
    logMessage(LogLevel::Warn, event, fields);
}
inline void logError(std::string const& event, LogFields const& fields = {})
{
    logMessage(LogLevel::Error, event, fields);
}

// JSON string content; a byte sequence that is not UTF-8 is written as U+FFFD, so the output is always valid UTF-8
// (sync sends text frames: a browser closes a socket on invalid UTF-8).
std::string jsonEscape(std::string const& text);
// The length of the UTF-8 sequence at `text[i]` (1–4), or 0 when it is not one (a stray or missing continuation byte, an
// overlong form, a surrogate, past U+10FFFF).
std::size_t utf8Sequence(std::string const& text, std::size_t i);
// Strict UTF-8, and the number of code points of a valid string.
bool validUtf8(std::string const& text);
std::size_t codePoints(std::string const& text);
} // namespace replay
