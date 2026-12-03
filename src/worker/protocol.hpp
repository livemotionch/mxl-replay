#pragma once

// The render and export worker protocol, v1 (docs/plans/remote-workers.md §6, docs/worker-protocol.md): the
// constants, the frame-record body (`application/x-replay-frames`), the job specs and the status documents as
// JSON. Shared by the worker (mxl-replay-worker) and the replay's client; it depends only on util/json and the
// standard library (no engine, no libmxl, no sockets).

#include "util/json.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace replay::worker
{
// The protocol's version: the major must match, a newer minor only adds fields.
inline constexpr char const* kProtocolVersion = "1.0";
inline constexpr int kProtocolMajor = 1;
// The content type of a framed body (source uploads, result streams).
inline constexpr char const* kFramesContentType = "application/x-replay-frames";

// The major of a protocol version ("1.0" → 1); nullopt when it is not "<major>.<minor>".
[[nodiscard]] std::optional<int> protocolMajor(std::string const& version);

// ------------------------------------------------------------------------------------------------- frame records

// What a record carries.
enum class RecordKind : std::uint32_t
{
    // Replay → worker: a source picture (and, for an export, that frame's audio). The key is the source key.
    Source = 1,
    // Worker → replay: a rendered picture. The key is the item's `index` in decimal.
    Result = 2,
    // Worker → replay, last in a results stream: the job ended. The key is its final state ("done", "failed",
    // "cancelled"); no picture, no audio. A stream that ends without it ended for another reason (30 s without a
    // new picture, the worker stopping): ask again.
    End = 3
};

// One record: `u32 kind | u32 key length | key | u64 picture bytes | picture | u32 audio bytes | audio`, all
// little endian. Audio is interleaved float32 (as ClipExporter::frame takes it), kept as bytes here.
struct FrameRecord
{
    RecordKind kind = RecordKind::Source;
    std::string key;
    std::vector<std::uint8_t> picture;
    std::vector<std::uint8_t> audio;
};

// The bytes of one record, appended to `out`.
void appendFrameRecord(std::string& out, FrameRecord const& record);
void appendFrameRecord(std::string& out, RecordKind kind, std::string_view key, std::uint8_t const* picture, std::size_t pictureSize,
    std::uint8_t const* audio = nullptr, std::size_t audioSize = 0);
[[nodiscard]] std::string encodeFrameRecord(FrameRecord const& record);

// Audio as bytes, and back (little-endian float32; false when the size is not a multiple of 4).
[[nodiscard]] std::vector<std::uint8_t> audioToBytes(std::vector<float> const& samples);
[[nodiscard]] bool audioFromBytes(std::vector<std::uint8_t> const& bytes, std::vector<float>& samples);

// Decodes records from a byte stream cut anywhere (network reads, file chunks). Feed every piece in order; each
// complete record comes out of feed(). After a malformed record (an unknown kind, a field over its limit) every
// later feed() fails too.
class FrameRecordDecoder
{
public:
    struct Limits
    {
        std::uint32_t maxKey = 1024;
        std::uint64_t maxPicture = 256ull << 20;
        std::uint32_t maxAudio = 64u << 20;
    };
    FrameRecordDecoder();
    explicit FrameRecordDecoder(Limits limits);

    // Appends the records completed by `data` to `out`. False (and error()) when the stream is malformed.
    bool feed(void const* data, std::size_t size, std::vector<FrameRecord>& out);
    // True between records: the stream may end here.
    [[nodiscard]] bool atBoundary() const;
    [[nodiscard]] std::string const& error() const { return error_; }

private:
    enum class Stage
    {
        Kind,
        KeyLength,
        Key,
        PictureLength,
        Picture,
        AudioLength,
        Audio
    };
    Limits limits_;
    Stage stage_ = Stage::Kind;
    std::uint8_t scratch_[8] = {};
    std::size_t scratchHave_ = 0;
    std::uint64_t need_ = 0;
    FrameRecord current_;
    std::string error_;
};

// --------------------------------------------------------------------------------------------------- job keys

// A job key (`<replay node id>.<job id>`, e.g. "3f2a…-…​.render-12"): 1–200 characters of A–Z a–z 0–9 . _ -, not
// starting with '.' and without "..". It names the job's scratch directory on the worker.
[[nodiscard]] bool validJobKey(std::string_view key);
// A source key: 1–1024 bytes, no control characters. The worker never uses it as a file name.
[[nodiscard]] bool validSourceKey(std::string_view key);

// -------------------------------------------------------------------------------------------------- job specs

// One in-between: its place among the render's in-betweens (`order[i]` in Engine::runRender), the source keys
// of the stored pair around it, and the phase between them, in (0, 1).
struct RenderItem
{
    std::int64_t index = 0;
    std::string a;
    std::string b;
    double phase = 0.5;
    bool operator==(RenderItem const&) const = default;
};

// A clip render (kind "render"). Items are in ascending `index`; only those with index >= start_index are
// rendered (a render continued after a worker restart). Results are pictures in `codec` at `quality`.
struct RenderSpec
{
    std::string engine = "rife";
    int quality = 92;
    std::string codec = "jpeg"; // jpeg | vmx
    int width = 1920;
    int height = 1080;
    std::vector<RenderItem> items;
    std::int64_t startIndex = 0;
    bool operator==(RenderSpec const&) const = default;

    [[nodiscard]] std::string toJson() const;
    // False and `error` when a field is missing or out of range.
    [[nodiscard]] static bool fromJson(Json const& json, RenderSpec& out, std::string& error);
    // The items rendered (index >= start_index), in order.
    [[nodiscard]] std::vector<RenderItem> pendingItems() const;
    // The source keys those items need, each once, in the order the render needs them.
    [[nodiscard]] std::vector<std::string> neededSources() const;
};

// One output frame of an export: picture A, or A blended with B at `phase` (both or neither).
struct ExportFrame
{
    std::string a;
    std::optional<std::string> b;
    std::optional<double> phase;
    bool operator==(ExportFrame const&) const = default;
};

// A clip export (kind "export"): ClipExporter::Options and the frames in output order.
//
// Sources: each picture a frame names travels once as a Source record keyed by its source key (the stored
// picture, no audio). With `audio`, frame n's audio travels as a Source record keyed `audio/<n>` (exportAudioKey):
// no picture, interleaved float32 with `audio_channels` per sample frame, as ClipExporter::frame takes it; an empty
// one means silence for that frame. Without `audio`, every frame is silence. A picture key may not start with
// "audio/".
//
// The worker builds each output frame as Engine::runExport does: A as is; with B, `blendPick(phase)`
// (media/picture.hpp): A at phase ≤ 0.02, B at ≥ 0.98, else A and B blended at the phase (GPU when the worker has
// one and `codec` is jpeg, else the CPU) and coded with `codec` at `quality` before the exporter takes it.
struct ExportSpec
{
    std::string format = "mp4"; // mp4 | prores
    int width = 1920;
    int height = 1080;
    int fpsNum = 50;
    int fpsDen = 1;
    int audioChannels = 2;
    bool allowGpu = true;
    std::vector<ExportFrame> frames;
    bool audio = false;
    // How a blended frame is coded before the exporter decodes it (the replay's REPLAY_CODEC and
    // REPLAY_JPEG_QUALITY), so a remote export matches a local one. Optional in JSON (92, jpeg).
    int quality = 92;
    std::string codec = "jpeg"; // jpeg | vmx
    bool operator==(ExportSpec const&) const = default;

    [[nodiscard]] std::string toJson() const;
    [[nodiscard]] static bool fromJson(Json const& json, ExportSpec& out, std::string& error);
    // Every source key the frames name, each once, in output order (with `audio`, `audio/<n>` after frame n's
    // pictures). This is the upload order, and what `GET …/missing` lists until it arrives.
    [[nodiscard]] std::vector<std::string> neededSources() const;
    // Audio sample frames per output frame at 48 kHz (silence is this long).
    [[nodiscard]] std::size_t samplesPerFrame() const;
};

// The source key of output frame n's audio: "audio/<n>".
[[nodiscard]] std::string exportAudioKey(std::size_t frame);
// The frame whose audio `key` carries, or nullopt when it is a picture key.
[[nodiscard]] std::optional<std::size_t> exportAudioFrame(std::string_view key);
// One Source record of an export upload: a stored picture under its source key, or frame n's audio (empty: silence).
void appendExportPictureRecord(std::string& out, std::string_view sourceKey, std::vector<std::uint8_t> const& picture);
void appendExportAudioRecord(std::string& out, std::size_t frame, std::vector<float> const& samples);

enum class JobKind
{
    Render,
    Export
};
[[nodiscard]] char const* jobKindName(JobKind kind);

// The body of `PUT /v1/jobs/{key}`: `{"kind": "render" | "export", "spec": {…}}`.
struct JobRequest
{
    JobKind kind = JobKind::Render;
    RenderSpec render;  // kind render
    ExportSpec exports; // kind export
    bool operator==(JobRequest const& other) const;

    [[nodiscard]] std::string toJson() const;
    [[nodiscard]] static bool fromJson(std::string const& body, JobRequest& out, std::string& error);
};

// ----------------------------------------------------------------------------------------------- status documents

// The state of a job on the worker.
//   waiting:   sources missing (`GET …/missing` lists them)
//   queued:    every source is there, waiting for a slot
//   running:   the engine works (`phase` says what)
//   done / failed / cancelled: final; `error` says why it failed
struct JobStatus
{
    std::string key;
    JobKind kind = JobKind::Render;
    std::string state = "waiting";
    std::string phase = "sources"; // sources | queued | rendering | encoding | done
    // results ready / results total. For an export: frames encoded / frames.
    double progress = 0;
    std::int64_t haveSources = 0;
    std::int64_t sourcesTotal = 0;
    std::int64_t resultsReady = 0; // rendered pictures, counted from start_index
    std::int64_t resultsTotal = 0;
    std::int64_t startIndex = 0;
    // The index of the next result not ready yet (`?from=` to continue), or -1 when all are ready.
    std::int64_t nextIndex = 0;
    std::string error;
    std::uint64_t leaseExpiresNs = 0; // Unix time
    // Exports, once done: the file's size and SHA-256 (base64, as in the download's Digest header), what encoded
    // the video ("x264", "nvenc", "prores"; set once running), and when the worker deletes the file (Unix ns;
    // WORKER_KEEP_FILES_H after the job ended). 0 / empty before.
    std::int64_t fileBytes = 0;
    std::string fileSha256;
    std::string encoder;
    std::uint64_t fileExpiresNs = 0;
    bool operator==(JobStatus const&) const = default;

    [[nodiscard]] std::string toJson() const;
    [[nodiscard]] static bool fromJson(std::string const& body, JobStatus& out, std::string& error);
};

// `GET /v1/status`.
struct WorkerStatus
{
    std::string protocol = kProtocolVersion;
    std::string version;
    std::string gpuName; // empty: no GPU seen
    std::int64_t gpuMemoryMb = 0;
    std::vector<std::string> engines;
    std::vector<std::string> formats;
    std::vector<std::string> codecs;
    int renderSlots = 1;
    int exportSlots = 1;
    int queuedRenders = 0; // waiting or queued
    int queuedExports = 0;
    int runningRenders = 0;
    int runningExports = 0;
    bool accepting = true;
    // "blend" when the fake engine stands in for RIFE (tests); empty otherwise.
    std::string fakeEngine;
    bool operator==(WorkerStatus const&) const = default;

    [[nodiscard]] std::string toJson() const;
    [[nodiscard]] static bool fromJson(std::string const& body, WorkerStatus& out, std::string& error);
};

// A JSON string literal (quoted, escaped).
[[nodiscard]] std::string jsonQuote(std::string_view text);
// The shortest text that reads back as the same double.
[[nodiscard]] std::string jsonNumber(double value);
} // namespace replay::worker
