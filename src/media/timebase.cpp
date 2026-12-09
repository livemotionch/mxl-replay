#include "media/timebase.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>

namespace replay
{
std::uint64_t timestampToIndex(std::int64_t rateNumerator, std::int64_t rateDenominator, std::uint64_t timestampNs)
{
    if (rateNumerator == 0 || rateDenominator == 0)
    {
        return UINT64_MAX;
    }
    auto const num = static_cast<__int128>(timestampNs) * static_cast<__int128>(rateNumerator) +
                     static_cast<__int128>(500000000) * static_cast<__int128>(rateDenominator);
    auto const den = static_cast<__int128>(1000000000) * static_cast<__int128>(rateDenominator);
    return static_cast<std::uint64_t>(num / den);
}

std::uint64_t indexToTimestamp(std::int64_t rateNumerator, std::int64_t rateDenominator, std::uint64_t index)
{
    if (rateNumerator == 0 || rateDenominator == 0)
    {
        return UINT64_MAX;
    }
    auto const num = static_cast<__int128>(index) * static_cast<__int128>(rateDenominator) * static_cast<__int128>(1000000000) +
                     static_cast<__int128>(rateNumerator) / 2;
    return static_cast<std::uint64_t>(num / static_cast<__int128>(rateNumerator));
}

std::uint64_t taiNowNs()
{
    timespec ts{};
#if defined(CLOCK_TAI)
    if (clock_gettime(CLOCK_TAI, &ts) != 0)
#endif
    {
        clock_gettime(CLOCK_REALTIME, &ts);
    }
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(ts.tv_nsec);
}

bool parseRateToken(std::string const& text, int& numerator, int& denominator)
{
    numerator = 0;
    denominator = 1;
    if (text.empty())
    {
        return false;
    }
    if (text == "2398" || text == "23.98")
    {
        numerator = 24000;
        denominator = 1001;
        return true;
    }
    if (text == "2997" || text == "29.97")
    {
        numerator = 30000;
        denominator = 1001;
        return true;
    }
    if (text == "5994" || text == "59.94")
    {
        numerator = 60000;
        denominator = 1001;
        return true;
    }
    auto const slash = text.find('/');
    try
    {
        if (slash == std::string::npos)
        {
            numerator = std::stoi(text);
            denominator = 1;
        }
        else
        {
            numerator = std::stoi(text.substr(0, slash));
            denominator = std::stoi(text.substr(slash + 1));
        }
    }
    catch (...)
    {
        return false;
    }
    return numerator > 0 && denominator > 0;
}

namespace
{
std::string& zoneName()
{
    static std::string zone = "TAI";
    return zone;
}
bool tcLocal = false;
} // namespace

bool setTimecodeZone(std::string const& zone)
{
    if (zone.empty() || zone == "TAI")
    {
        zoneName() = "TAI";
        tcLocal = false;
        return true;
    }
    // An IANA name needs its tzdata file (glibc falls back to UTC without a word otherwise); a POSIX TZ string
    // ("CET-1CEST,M3.5.0,M10.5.0/3") does not.
    // A POSIX TZ string: a name of three or more letters (or <…>), then the offset ("CET-1CEST,M3.5.0,M10.5.0/3").
    auto const nameEnd = zone[0] == '<' ? zone.find('>') : zone.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz");
    bool const posix = nameEnd != std::string::npos && nameEnd >= 3 && nameEnd + 1 < zone.size() &&
                       std::string("+-0123456789").find(zone[zone[0] == '<' ? nameEnd + 1 : nameEnd]) != std::string::npos;
    bool const known = zone == "UTC" || posix || std::filesystem::exists(std::filesystem::path("/usr/share/zoneinfo") / zone);
    std::string const use = known ? zone : "UTC";
    ::setenv("TZ", use.c_str(), 1);
    ::tzset();
    zoneName() = use;
    tcLocal = true;
    return known;
}

std::string const& timecodeZone()
{
    return zoneName();
}

std::int64_t timecodeTaiMinusUtcSeconds()
{
    if (!tcLocal)
    {
        return 0;
    }
#if defined(CLOCK_TAI)
    timespec tai{};
    timespec utc{};
    if (clock_gettime(CLOCK_TAI, &tai) == 0 && clock_gettime(CLOCK_REALTIME, &utc) == 0)
    {
        double const d = static_cast<double>(tai.tv_sec - utc.tv_sec) + static_cast<double>(tai.tv_nsec - utc.tv_nsec) / 1e9;
        return static_cast<std::int64_t>(std::llround(d));
    }
#endif
    return 0;
}

std::string formatTimecode(std::uint64_t timestampNs, int numerator, int denominator, bool dropFrame)
{
    if (numerator <= 0 || denominator <= 0)
    {
        return {};
    }
    std::uint64_t const sec = timestampNs / 1000000000ull;
    std::uint64_t const secNs = sec * 1000000000ull;
    auto const index = timestampToIndex(numerator, denominator, timestampNs);
    auto const secIndex = timestampToIndex(numerator, denominator, secNs);
    int frame = index >= secIndex ? static_cast<int>(index - secIndex) : 0;
    int const nominal = (numerator + denominator / 2) / denominator;
    if (nominal > 0 && frame >= nominal)
    {
        frame %= nominal;
    }
    std::tm tm{};
    if (tcLocal)
    {
        // Whole seconds: the frame within the second stays the TAI grain's.
        std::time_t const seconds = static_cast<std::time_t>(static_cast<std::int64_t>(sec) - timecodeTaiMinusUtcSeconds());
        localtime_r(&seconds, &tm);
    }
    else
    {
        std::time_t const seconds = static_cast<std::time_t>(sec);
        gmtime_r(&seconds, &tm);
    }
    char buf[40];
    std::snprintf(buf, sizeof(buf), dropFrame ? "%02d:%02d:%02d;%02d" : "%02d:%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec, frame);
    return buf;
}

std::uint64_t audioSamplesUntil(std::uint64_t index, int rateNumerator, int rateDenominator, int sampleRate)
{
    if (rateNumerator <= 0)
    {
        return 0;
    }
    auto const num = static_cast<__int128>(index) * static_cast<__int128>(sampleRate) * static_cast<__int128>(rateDenominator) +
                     static_cast<__int128>(rateNumerator) / 2;
    return static_cast<std::uint64_t>(num / static_cast<__int128>(rateNumerator));
}

int audioSamplesForFrame(std::uint64_t index, int rateNumerator, int rateDenominator, int sampleRate)
{
    auto const a = audioSamplesUntil(index, rateNumerator, rateDenominator, sampleRate);
    auto const b = audioSamplesUntil(index + 1, rateNumerator, rateDenominator, sampleRate);
    return static_cast<int>(b - a);
}

std::int64_t framePeriodNs(int rateNumerator, int rateDenominator)
{
    if (rateNumerator <= 0)
    {
        return 0;
    }
    return static_cast<std::int64_t>((static_cast<__int128>(1000000000) * rateDenominator + rateNumerator / 2) / rateNumerator);
}
} // namespace replay
