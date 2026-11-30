#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace replay
{
enum class AudioMode
{
    Mute,
    Stretch,
    Follow
};

[[nodiscard]] char const* audioModeName(AudioMode mode);
[[nodiscard]] AudioMode parseAudioMode(std::string const& text, bool* ok = nullptr);

// Pitch-preserving stretch. Output length is round(input.size() / speed) per channel.
// Phase vocoder is tried first; WSOLA is the fallback when the block is shorter than one window.
struct StretchResult
{
    std::vector<float> samples;
    bool usedWsola = false;
};

[[nodiscard]] StretchResult timeStretch(std::vector<float> const& interleaved, int channels, double speed);

// Linear resample. Pitch follows the speed. `follow` uses this.
[[nodiscard]] std::vector<float> resampleLinear(std::vector<float> const& interleaved, int channels, double speed);

// Fade from full scale to silence across `fadeFrames` frames. `frameInFade` is 0-based.
void applyMuteFade(std::vector<float>& interleaved, int frameInFade, int fadeFrames);
// Fade from silence to full scale across `fadeFrames` frames. `frameInFade` is 0-based.
void applyFadeIn(std::vector<float>& interleaved, int frameInFade, int fadeFrames);

constexpr int kMaxAudioChannels = 16;

// Interleaved PCM from `from` channels to `to` (REPLAY_AUDIO_CHANNELS): the channels both have stay, more are silent,
// fewer are dropped. Mono fills the first two (as a stereo pair); a single output channel takes the mean of a pair.
[[nodiscard]] std::vector<float> remapChannels(std::vector<float> const& interleaved, int from, int to);
// The channels of a stored frame's audio: its samples over the samples a frame holds (`samplesPerFrame`, 1920 at
// 25p; 1601.6 at 29.97). Frames are stored with the channels of their time, and a recording keeps them when
// REPLAY_AUDIO_CHANNELS changes. 0 when empty.
[[nodiscard]] int storedAudioChannels(std::size_t floats, double samplesPerFrame);

// Audio meters (operator screen): the sample peak of each channel over the last grains. `feed` takes a grain's
// interleaved PCM; `peakDb` is the highest peak of the newest `grains` grains per channel in dBFS, kFloorDb when
// silent. It only reads, so any number of status readers can call it.
struct PeakMeter
{
    static constexpr int kGrains = 8;
    static constexpr float kFloorDb = -100.f;
    std::array<std::array<float, kMaxAudioChannels>, kGrains> peaks{};
    int next = 0;
    int filled = 0;
    int channels = 0;
    void feed(std::vector<float> const& interleaved, int channels);
    void clear();
    [[nodiscard]] std::vector<float> peakDb(int grains) const;
};
// How many grains make about 150 ms at this grain period (1..PeakMeter::kGrains).
[[nodiscard]] int meterGrains(std::int64_t framePeriodNs);

[[nodiscard]] std::vector<std::uint8_t> writeWav(std::vector<float> const& interleaved, int channels, int sampleRate);
} // namespace replay
