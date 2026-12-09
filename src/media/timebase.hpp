#pragma once

#include <cstdint>
#include <string>

namespace replay
{
// Same 128-bit rounding as dmf-mxl/mxl IndexConversion.hpp at 218ddaa.
std::uint64_t timestampToIndex(std::int64_t rateNumerator, std::int64_t rateDenominator, std::uint64_t timestampNs);
std::uint64_t indexToTimestamp(std::int64_t rateNumerator, std::int64_t rateDenominator, std::uint64_t index);
std::uint64_t taiNowNs();
bool parseRateToken(std::string const& text, int& numerator, int& denominator);
std::string formatTimecode(std::uint64_t timestampNs, int numerator, int denominator, bool dropFrame = false);

// The clock of every timecode formatTimecode makes (REPLAY_TIMEZONE): "TAI" (the default) is the TAI time of day as
// before; any other zone ("UTC", "Europe/Zurich", a POSIX TZ string) is the wall clock there: TAI minus TAI−UTC (the
// host's CLOCK_TAI − CLOCK_REALTIME, whole seconds), in the zone's local time. Set once at startup, before any thread.
// Returns false when the zone is unknown (no tzdata file for it): UTC is used then.
bool setTimecodeZone(std::string const& zone);
std::string const& timecodeZone();
// TAI − UTC in whole seconds as the timecodes use it (0 with zone TAI).
std::int64_t timecodeTaiMinusUtcSeconds();

// 48 kHz samples belonging to video frame `index` (0-based). 50 fps is 960.
// 30000/1001 alternates around 1601.6. 60000/1001 alternates around 800.8.
int audioSamplesForFrame(std::uint64_t index, int rateNumerator, int rateDenominator, int sampleRate = 48000);
std::uint64_t audioSamplesUntil(std::uint64_t index, int rateNumerator, int rateDenominator, int sampleRate = 48000);

std::int64_t framePeriodNs(int rateNumerator, int rateDenominator);
} // namespace replay
