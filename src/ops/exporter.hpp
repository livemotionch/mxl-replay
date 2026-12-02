#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace replay
{
// A clip written to a file for download (the export archive, SPECIFICATION.md §7.5).
enum class ExportFormat
{
    // H.264 in MP4 with AAC (the first two audio channels): small, plays everywhere. NVENC with the pictures decoded
    // and converted on the GPU; x264 without a GPU.
    Mp4,
    // ProRes 422 HQ in MOV with 24-bit PCM (every audio channel): for editing. On the CPU, every core.
    ProRes
};

[[nodiscard]] char const* exportFormatName(ExportFormat format);
[[nodiscard]] char const* exportExtension(ExportFormat format);
// mp4 or prores; false in *ok otherwise.
[[nodiscard]] ExportFormat parseExportFormat(std::string const& text, bool* ok = nullptr);

class ClipExporter
{
public:
    struct Options
    {
        ExportFormat format = ExportFormat::Mp4;
        int width = 1920;
        int height = 1080;
        int fpsNum = 50;
        int fpsDen = 1;
        int audioChannels = 2;
        // false: never NVENC (REPLAY_PREVIEW_ENCODER=x264).
        bool allowGpu = true;
    };
    ClipExporter();
    ~ClipExporter();
    ClipExporter(ClipExporter const&) = delete;
    ClipExporter& operator=(ClipExporter const&) = delete;

    // Opens `path` (written as path + ".part", renamed by finish()). False and `error` when it cannot.
    bool open(std::string const& path, Options const& options, std::string& error);
    // One frame: the stored picture (JPEG or VMX) and its audio (interleaved float, `audioChannels` per sample frame).
    bool frame(std::vector<std::uint8_t> const& picture, std::vector<float> const& audio, std::string& error);
    // Flushes the encoders, writes the trailer and renames the file into place.
    bool finish(std::string& error);
    // Drops a partial file.
    void abort();
    // "nvenc", "x264" or "prores": what encodes the video.
    [[nodiscard]] std::string encoder() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace replay
