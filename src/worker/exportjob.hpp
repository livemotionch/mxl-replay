#pragma once

// The worker's export jobs (docs/plans/remote-workers.md phase 2, docs/worker-protocol.md): an ExportSpec and its
// uploaded sources into a file through ClipExporter, frame by frame as Engine::runExport builds them.

#include "worker/protocol.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace replay::worker
{
// The export formats this build and this host can write: "mp4" when FFmpeg has libx264 or h264_nvenc, "prores"
// when it has a ProRes encoder.
[[nodiscard]] std::vector<std::string> availableExportFormats();
// Whether blends can run on the GPU (nvJPEG; the CUDA build on a host with a device).
[[nodiscard]] bool exportGpuAvailable();
// Sets up the calling thread's GPU stream for exports, when there is a GPU.
void prepareExportThread();
// The file extension of a format ("mp4" → mp4, "prores" → mov).
[[nodiscard]] std::string exportFileExtension(std::string const& format);

// Reads an uploaded source by its key (a stored picture, or `audio/<n>` as float32 bytes); false when it is not
// there. An audio source may be empty.
using ExportSourceReader = std::function<bool(std::string const& key, std::vector<std::uint8_t>& out)>;

// Builds the pictures of an export's output frames: A as is, or A and B by blendPick(phase) — B, or a blend on
// the GPU (nvJPEG, when `gpu`) and else on the CPU, coded with the spec's codec and quality. The last A and B read
// are kept, so a slow-motion export does not read the same source again for every frame.
class ExportFrameBuilder
{
public:
    // `cacheTag` prefixes the GPU's picture keys (the job key): a picture still on the device is reused only
    // within the same job.
    ExportFrameBuilder(ExportSpec const& spec, ExportSourceReader read, bool gpu, std::string cacheTag);
    // The picture of output frame `n`; false and `error` when a source is missing or cannot be decoded.
    bool picture(std::size_t n, std::vector<std::uint8_t>& out, std::string& error);
    // Frame n's audio: the uploaded samples, or silence (spec.samplesPerFrame() × channels) when the spec has none
    // or the record is empty. False and `error` when it is missing or malformed.
    bool audio(std::size_t n, std::vector<float>& out, std::string& error);
    // Blends that fell back to A because neither the GPU nor the CPU could make them (A or B undecodable).
    [[nodiscard]] std::size_t blendFallbacks() const { return blendFallbacks_; }

private:
    bool source(std::string const& key, std::string& cachedKey, std::vector<std::uint8_t>& cached, std::string& error);

    ExportSpec const& spec_;
    ExportSourceReader read_;
    bool gpu_;
    std::string cacheTag_;
    std::string keyA_;
    std::vector<std::uint8_t> bytesA_;
    std::string keyB_;
    std::vector<std::uint8_t> bytesB_;
    std::vector<float> silence_;
    std::size_t blendFallbacks_ = 0;
};

struct ExportRun
{
    // Called before each frame: false cancels (the partial file is removed).
    std::function<bool()> keepGoing;
    // After the exporter opened (what encodes the video), and after each frame (frames done).
    std::function<void(std::string const& encoder)> opened;
    std::function<void(std::size_t framesDone)> progress;
};

// Writes `path` (as path + ".part", renamed at the end) from the spec's frames. False and `error` when a source is
// missing or bad, the exporter fails, or keepGoing() said stop ("cancelled").
bool runExportJob(ExportSpec const& spec, std::string const& path, ExportSourceReader const& read, bool gpu, std::string const& cacheTag,
    ExportRun const& run, std::string& error);
} // namespace replay::worker
