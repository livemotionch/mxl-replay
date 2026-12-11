#pragma once

#include "app/jobpolicy.hpp"
#include "control/operators.hpp"
#include "flow/dis.hpp"
#include "media/audio.hpp"
#include "media/format.hpp"
#include "media/picture.hpp"
#include "playout/scheduler.hpp"
#include "playout/shotbox.hpp"

#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace replay
{
class ConfigError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

class StartupError : public std::runtime_error
{
public:
    StartupError(int code, std::string const& message)
        : std::runtime_error(message)
        , code_(code)
    {
    }
    [[nodiscard]] int code() const { return code_; }

private:
    int code_;
};

enum class IdleSource
{
    Last,
    Black,
    E2e
};
enum class TcMode
{
    Source,
    Output
};
enum class FlowModuleKind
{
    DisCuda,
    Ofa,
    // NVIDIA Optical Flow through its CUDA interface (libnvidia-opticalflow); falls back to DIS when the
    // driver has no session for this GPU.
    Nvof
};
// Parses dis-cuda, ofa, nvof; false in *ok otherwise.
[[nodiscard]] FlowModuleKind parseFlowModule(std::string const& text, bool* ok = nullptr);

struct CameraConfig
{
    int index = 1;
    std::string label;
    std::string colour = "#3b82f6";
    bool record = true;
    bool audio = true;
    int phases = 1;
    double bufferHours = 2;
    int nativeFps = 0;
};

struct ChannelConfig
{
    int index = 1;
    std::string label;
    IdleSource idle = IdleSource::Last;
    MotionMode motion = MotionMode::Interpolate;
    AudioMode audio = AudioMode::Mute;
    TcMode timecode = TcMode::Source;
    FlowModuleKind flow = FlowModuleKind::DisCuda;
    int atmosCamera = 0;
    bool lockToFirst = false;
    // A rising red tally (IS-07 Program) plays the channel's Cued or Paused shot (CH<n>_PLAY_ON_TALLY).
    bool playOnTally = true;
    // The playlist the channel loops when nothing else plays (CH<n>_IDLE_PLAYLIST; empty: none).
    std::string idlePlaylist;
};

struct Config
{
    std::string hostId;
    std::string stateDir = "/config";
    VideoFormat format;
    int inputs = 4;
    int channels = 2;
    std::string storageDir = "/data/replay";
    // More directories (each on its own volume) the camera buffers' segments rotate over, with
    // storageDir (REPLAY_STORAGE_STRIPES). The library, exports and caches stay in storageDir.
    std::vector<std::string> storageStripes;
    double bufferHours = 2;
    int jpegQuality = 92;
    // The stored picture codec (REPLAY_CODEC: jpeg or vmx) and VMX's settings (REPLAY_VMX_PROFILE,
    // REPLAY_VMX_QUALITY, REPLAY_VMX_THREADS).
    PictureCodec codec = PictureCodec::Jpeg;
    VmxSettings vmx;
    // The largest upload body accepted, in MB (REPLAY_UPLOAD_MAX_MB; 0: no limit).
    int uploadMaxMb = 8192;
    int protectMaxPct = 50;
    FlowModuleKind flowModule = FlowModuleKind::DisCuda;
    InterpPreset preset = InterpPreset::Balanced;
    // REPLAY_INTERP_METHOD: bidir (forward and backward flow splatted to the output's moment, occlusion-aware;
    // the default) or legacy (one forward flow read at the output position, as 1.8.7).
    bool bidirectional = true;
    // REPLAY_RIFE_MODEL: the RIFE ONNX model for clip renders (empty: the image's, when there is one).
    std::string rifeModel;
    // REPLAY_RIFE_PROVIDER: how the RIFE helper runs the model: auto (TensorRT FP16 when its libraries are in the
    // image, CUDA otherwise; the default), tensorrt or cuda.
    std::string rifeProvider = "auto";
    // REPLAY_GPU: what uses the GPU: all (the default) or rife (the RIFE helper's clip renders, and NVENC for the
    // WebRTC previews from pictures composed on the CPU; recording, playout, interpolation, multiviews and exports run
    // on the CPU, as without a GPU).
    std::string gpuUse = "all";
    // REPLAY_GPU_FLOWS: GPU copies of MXL flows (Livemotion's mxl-gpu add-on, IMPLEMENTATION_PLAN.md 81): auto (the
    // default: the channels' outputs publish one, a camera input's on this GPU is recorded from there, when the image
    // has libmxl-gpu and there is a GPU) or off (exactly as before).
    bool gpuFlows = true;
    // REPLAY_RENDER_ENGINES=all: also offer NVOF (live and for renders) and DIS renders; default rife only.
    bool offerNvof = false;
    // REPLAY_JOBS_ON_AIR: local renders and exports while a channel plays a clip or a playlist (run, throttle,
    // pause; default throttle). REPLAY_RENDER_MAX_FPS: a throttled render's output pictures a second (0: no cap).
    JobsOnAir jobsOnAir = JobsOnAir::Throttle;
    double renderMaxFps = 4;
    // Render and export workers (docs/plans/remote-workers.md, docs/worker-protocol.md). REPLAY_WORKERS: name=url,…
    // or name=url#token,… (empty: every job runs here, as without workers). REPLAY_WORKER_TOKEN: the bearer token for
    // every worker without its own (a secret: write-only, never logged or exported, as the tokens in REPLAY_WORKERS). REPLAY_LOCAL_JOBS: fallback (run here when no worker can) or
    // never. REPLAY_WORKER_MAX_MBPS: the upload cap to workers in Mbit/s (0: none).
    std::vector<WorkerEndpoint> workers;
    // REPLAY_WORKERS_FILE: more workers from a file the replay reads again when it changes (WorkerPool::Options).
    std::string workersFile;
    std::string workerToken;
    // REPLAY_WORKER_TOKENS: name:token per worker (secrets), matched to REPLAY_WORKERS by name; an entry's own
    // #token goes first, REPLAY_WORKER_TOKEN last. REPLAY_WORKER_TOKENS_FILE and REPLAY_WORKER_TOKEN_FILE: the same
    // from files read again when they change (WorkerPool::Options).
    std::map<std::string, std::string> workerTokens;
    std::string workerTokensFile;
    std::string workerTokenFile;
    LocalJobs localJobs = LocalJobs::Fallback;
    double workerMaxMbps = 0;
    AudioMode slowmoAudio = AudioMode::Mute;
    // REPLAY_AUDIO_CHANNELS: audio channels per camera and per channel, recorded, played and sent (1–16).
    int audioChannels = 2;
    int rampFrames = 3;
    double hfrSnap = 0.1;
    int segmentSeconds = 10;
    int liveDelayFrames = 2;
    // REPLAY_TIMEZONE: the clock of the timecodes (TAI, UTC or a zone such as Europe/Zurich; setTimecodeZone).
    std::string timezone = "TAI";
    // A channel's output may run this many grains late and catch up before it resyncs (PlayoutGrid::slack).
    int outputSlackGrains = 2;
    // How long a channel's output holds on its last picture, silent, for a frame the disk still reads, before it
    // waits for the read as before (Engine::holdForDisk, 1.8.7-lm.26). 0: never holds.
    int playoutDiskHoldMs = 2000;
    // A connected camera input that records nothing for this long logs recording_stopped.
    double inputStallS = 2;
    bool allowCpuInterp = false;
    double storageMinMbps = 100;
    // Per camera: frames queued in memory for the ring's writer thread (MiB); 0 writes on the recorder's thread.
    int writeQueueMb = 128;
    // Free space each camera storage volume keeps (MiB): below it a camera's ring deletes its oldest
    // unprotected segments before the retention would. 0: 1 % of the volume, 1–20 GiB (1.8.7-lm.33).
    int storageMinFreeMb = 0;
    bool odirect = false;
    bool synthetic = false;
    // REPLAY_SYNTHETIC_FILE: raw v210 pictures of the house raster, looped as every camera's input
    // (each camera from another picture), for measurements without MXL. Empty: flat test fills.
    std::string syntheticFile;
    std::string scanPath = "/Volumes/mxl";
    std::string outputDomainDir;
    std::string outputDomainId;
    std::uint64_t historyDurationNs = 2000000000ull;
    bool cleanupOnExit = false;
    int shutdownTimeoutS = 10;
    bool nmosEnable = true;
    std::string nmosRegistryAddress;
    int nmosRegistryPort = 3210;
    std::string nmosQueryAddress;
    int nmosQueryPort = 3211;
    bool nmosDnsSd = false;
    int nmosPort = 3302;
    std::string nmosSeed;
    std::string nmosLabel;
    bool nmosLabelExplicit = false;
    std::map<std::string, std::vector<std::string>> nmosTags;
    std::string nmosHostAddress;
    bool webEnable = true;
    int webPort = 8150;
    // UI previews (SPECIFICATION.md §8.6): "jpeg" (made on request) or "webrtc" (one H.264 mosaic of
    // every camera and channel, published to MediaMTX). Never both.
    std::string previewMode = "jpeg";
    // The platform's preview contract: a shared MediaMTX (RTSP base), or empty for the built-in one.
    std::string previewPublishUrl;
    std::string previewPathPrefix = "mxl-replay";
    std::string previewWhepUrl;
    std::string previewHlsUrl;
    // The H.264 streams' CBR bitrates (kbit/s): the mosaic and each operator's multiview. A multiview stream fits
    // into previewMultiviewMaxHeight lines (16:9 box, aspect kept, never larger than the house raster).
    int previewBitrateKbps = 5000;
    // PREVIEW_MOSAIC_SCALE: 1 (tiles 640×360 / 480×270, within 1920×1080) or 2 (twice that, within 3840×2160).
    int previewMosaicScale = 1;
    // PREVIEW_OPERATOR_MOSAIC: with operators, one mosaic per operator (its camera tiles at its synced pick) instead of
    // the shared one.
    bool previewOperatorMosaic = false;
    // PREVIEW_MOSAIC_OUTPUT: where the mosaics go (REPLAY_PREVIEW_MODE=webrtc): webrtc (encoded here, published through
    // MediaMTX; the default) or mxl (each mosaic an MXL video sender with NMOS at the mosaic rate, for a platform's
    // preview service to encode on demand; no MediaMTX, no encoder and no multiview streams here).
    std::string previewMosaicOutput = "webrtc";
    int previewMultiviewBitrateKbps = 10000;
    // REPLAY_PREVIEW_ENCODER: the H.264 encoder of the WebRTC preview streams (mosaic and operator multiviews):
    // auto (NVENC where a GPU is, else x264), nvenc (NVENC, x264 with a warning when it cannot open), x264.
    std::string previewEncoder = "auto";
    int previewMultiviewMaxHeight = 1080;
    // PREVIEW_MULTIVIEW_STREAMS: each operator's multiview also as a WebRTC stream (multiview-<n>, the default). false:
    // none; the multiview stays an MXL sender (OP<n>_MULTIVIEW), which a platform's own preview service can show (the
    // built-in page shows its JPEG preview then). Saves an encode (an NVENC session) per operator.
    bool previewMultiviewStreams = true;
    // The built-in MediaMTX: RTSP ingest on 127.0.0.1, WHEP, HLS and ICE (UDP and TCP).
    int mediamtxRtspPort = 8854;
    int mediamtxWhepPort = 8689;
    int mediamtxHlsPort = 8688;
    int mediamtxIcePort = 8489;
    std::string logLevel = "info";
    std::string logFormat = "json";
    std::string configFile;
    std::vector<CameraConfig> cameras;
    std::vector<ChannelConfig> channelList;
    // REPLAY_OPERATORS and OP<n>_*: the control positions; OP<n>_CONTROLLED as stored (docs/plans/multiview.md §1).
    Operators operators;
};

struct LoadedConfig
{
    Config config;
    // Every key that is set: environment, config file and state file (the effective settings).
    std::map<std::string, std::string> flat;
    // The state file's keys set at run time (commands, an import): those that the environment or the config file do not set.
    // Only these are saved again (1.8.2).
    std::map<std::string, std::string> state;
    // State file keys left out because the environment or the config file sets them.
    std::vector<std::string> droppedStateKeys;
};

[[nodiscard]] std::vector<std::string> configKeys();
// A setting of something removed (TSL_ENABLE, …): accepted wherever it is still set, and ignored.
[[nodiscard]] bool retiredConfigKey(std::string const& key);
[[nodiscard]] LoadedConfig loadConfig(std::map<std::string, std::string> const& env, std::map<std::string, std::string> const& file,
    std::map<std::string, std::string> const& state = {});
[[nodiscard]] std::map<std::string, std::string> readConfigFile(std::string const& path);
// The state directory's config.json as replay writes it: a JSON object of strings, read back by readConfigFile.
[[nodiscard]] std::string configFileJson(std::map<std::string, std::string> const& values);
// Writes configFileJson(values) to `path` durably (temp file, fsync, rename, fsync of the directory).
bool writeConfigFile(std::string const& path, std::map<std::string, std::string> const& values, std::string& error);
// loadConfig with the state file at `statePath` (when it exists). A state file that cannot be read or
// loaded while env and `file` load is logged (`state_config_invalid`), renamed to `<path>.bad`, and
// left out: replay starts with env, the config file and the defaults.
[[nodiscard]] LoadedConfig loadStartupConfig(std::map<std::string, std::string> const& env, std::map<std::string, std::string> const& file,
    std::string const& statePath);
[[nodiscard]] std::string stateDirectory(std::map<std::string, std::string> const& env, std::map<std::string, std::string> const& file);
[[nodiscard]] std::string exportKeyValue(Config const& config);
[[nodiscard]] std::string hostnameString();
[[nodiscard]] std::string firstNonLoopbackIpv4();
[[nodiscard]] bool isIpv4Literal(std::string const& text);
[[nodiscard]] std::string nodeLabel(Config const& config);
[[nodiscard]] std::string deviceLabel(Config const& config);

[[nodiscard]] char const* idleName(IdleSource idle);
[[nodiscard]] char const* tcModeName(TcMode mode);
[[nodiscard]] char const* flowModuleName(FlowModuleKind kind);
} // namespace replay
