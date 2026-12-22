#pragma once

#include "app/rife_worker.hpp"
#include "app/workers.hpp"
#include "config/config.hpp"
#include "library/tags.hpp"
#include "flow/dis.hpp"
#include "library/catalog.hpp"
#include "media/convert.hpp"
#include "media/frame.hpp"
#include "media/mosaic.hpp"
#include "nmos/ids.hpp"
#include "ops/exporter.hpp"
#include "ops/metrics.hpp"
#include "ops/preview.hpp"
#include "playout/decodeahead.hpp"
#include "playout/flowahead.hpp"
#include "playout/multiview.hpp"
#include "playout/readahead.hpp"
#include "playout/scheduler.hpp"
#include "playout/shotbox.hpp"
#include "playout/transition.hpp"
#include "media/audio.hpp"
#include "record/ring.hpp"
#include "sync/hub.hpp"
#include "sync/store.hpp"
#include "tally/state.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

namespace replay
{
struct GpuPictures;
class AheadTaker;
struct RenderedFrame
{
    std::vector<std::uint8_t> v210;
    std::vector<float> audio;
    std::vector<std::uint8_t> anc;
    // Interlaced house: the second field's ANC grain (`anc` is the first field's).
    std::vector<std::uint8_t> ancSecond;
    std::string timecode;
    std::string motion;
    double speed = 1;
    std::uint64_t positionNs = 0;
    bool black = false;
    bool exact = false;
    int camera = 1;
    // The packed picture the rendering thread still holds on the device (GpuPicture::serial; 0: none): the output's
    // GPU copy is copied from there instead of uploading `v210` (REPLAY_GPU_FLOWS).
    std::uint64_t deviceSerial = 0;
};

struct Route
{
    bool active = false;
    std::string domainId;
    std::string flowId;
    std::string senderId;
    std::string state = "waiting";
};

// Clips of uploaded files play from the library ring, not from a camera.
constexpr int kLibraryCamera = 0;

// Audio-only library items (1.6.0) have ids "audio-N"; their PCM is <library>/audio/<id>.f32.
constexpr char const* kAudioItemPrefix = "audio-";

// Clips and playlist entries play forward at 1 %–200 %: at 0 % or backwards they never reach OUT.
constexpr double kMinClipSpeed = 0.01;
constexpr double kMaxClipSpeed = 2.0;

// The result of a clip edit (updateClip).
enum class ClipEdit
{
    Ok,
    Unknown,      // no such clip
    NoFrame,      // a new IN or OUT has no recorded frame within one frame period
    OutBeforeIn,  // after landing on frames, OUT is before IN
    OverCap,      // the range grows while clips keep REPLAY_PROTECT_MAX_PCT of the storage
};

// What one operator's multiview shows now (docs/plans/multiview.md §3), taken under the engine lock.
struct MultiviewState
{
    std::string label;       // the operator's
    int follow = 0;          // its primary channel
    std::string followLabel;
    std::uint64_t positionNs = 0; // the synced pick's position
    bool live = false;
    std::string state; // the followed channel's: LIVE, PLAY, PAUSE, CUE, END, BLACK
    double speed = 1;
    struct Channel
    {
        int index = 1;
        std::string label;
        std::string state; // LIVE, PLAY, PAUSE, CUE, END, BLACK
        double speed = 1;
        std::string timecode; // of its last output grain
        int tally = 0;        // 0 off, 1 red, 2 green (IS-07)
        bool controlled = false;
        bool primary = false;
        bool hasPicture = false;
    };
    // The operator's channels, in its order.
    std::vector<Channel> channels;
    struct Camera
    {
        int index = 1;
        std::string label;
        std::string colour;
        bool found = false;
        std::uint64_t frameNs = 0;
        std::string timecode; // of the frame shown
        // Every channel showing this camera now (any operator): its number, its label, and whether its tally is red.
        struct On
        {
            int channel = 1;
            std::string label;
            bool red = false;
        };
        std::vector<On> on;
    };
    std::vector<Camera> cameras;
};


class Engine
{
public:
    // Checks the storage and opens the catalog. The buffer is opened by openBuffer().
    // `settings`: every key that is set (the export, the import's base); `state`: the keys set at run time (commands, an import),
    // which saveSettings writes to the state directory's config.json (1.8.2: not the platform's keys).
    explicit Engine(Config config, std::map<std::string, std::string> settings = {}, std::map<std::string, std::string> state = {});
    ~Engine();

    // Indexes the retained segments (minutes for hours of buffer) and protects the
    // clips again. Call once, before recording, playout or the API use the engine.
    void openBuffer();
    [[nodiscard]] bool bufferReady() const { return bufferReady_; }

    [[nodiscard]] Config const& config() const { return config_; }
    [[nodiscard]] Metrics& metrics() { return metrics_; }
    [[nodiscard]] NmosIds const& ids() const { return ids_; }
    // Tests: takes the library as a render does, held by the on-air policy when `onAir`, until the result goes.
    [[nodiscard]] std::shared_ptr<void> holdLibraryForTests(bool onAir)
    {
        uploadMutex_.lock();
        libraryHeld_.store(onAir);
        return std::shared_ptr<void>(nullptr, [this](void*) {
            libraryHeld_.store(false);
            uploadMutex_.unlock();
        });
    }
    // A job's key on a worker (docs/worker-protocol.md "Job keys").
    [[nodiscard]] std::string remoteJobKey(std::string const& jobId) const { return ids_.node + "." + bootNonce_ + "." + jobId; }

    void ingestVideo(int camera, int phase, std::uint64_t taiNs, Frame10 frame);
    // Packed v210 from an MXL grain. One device upload when nvJPEG is active. `lockHost` false: the grain's memory is
    // not page-locked here (a recorder input's grains are locked when its reader opens, gpuPinHost).
    void ingestV210(int camera, int phase, std::uint64_t taiNs, std::uint8_t const* packed, std::size_t bytes, bool lockHost = true);
    // A grain in a GPU copy's slot (REPLAY_GPU_FLOWS, IMPLEMENTATION_PLAN.md 83), in two steps so that the slot is
    // checked between them: stageDeviceGrain unpacks it into the calling thread's picture (the slot's only read, done
    // when it returns), ingestStaged encodes that picture and stores it. False when either fails (nothing stored).
    bool stageDeviceGrain(std::uint64_t address);
    bool ingestStaged(int camera, int phase, std::uint64_t taiNs);
    // Whether recording encodes with nvJPEG (REPLAY_CODEC=jpeg and a GPU this process uses).
    [[nodiscard]] bool recordsOnGpu() const;
    // How many grains behind the current index the recorder reads `camera` (mxl/io.cpp recordBehindGrains: 2, or 3
    // from a GPU copy). Live stands that much behind too (REPLAY_LIVE_DELAY_FRAMES plus the grains beyond 2), so the
    // frame it shows is stored when its grain is rendered (1.8.7-lm.35).
    void setRecordBehind(int camera, int grains);
    // Grains the recorder could not read in time (they left the input ring).
    void countDropped(int camera, std::uint64_t grains);
    void ingestAudio(int camera, std::uint64_t taiNs, std::vector<float> audio, int channels);

    // `audioReady` gets the grain's audio (interleaved, REPLAY_AUDIO_CHANNELS channels) before the picture is rendered (1.8.7),
    // without the engine lock; the returned frame holds it too.
    using AudioReady = std::function<void(std::vector<float> const&)>;
    [[nodiscard]] RenderedFrame render(int channel, std::uint64_t outputTaiNs, AudioReady const& audioReady = {});
    // Plans every channel's flows again (render does it each grain): after a command, so the flows its
    // next grains need start now (SPECIFICATION.md §5.3).
    void planFlows();

    void play(int channel);
    void pause(int channel);
    void live(int channel);
    // Uncue: the channel lets go of its clip or playlist and stays where it is (a playing channel plays on in the
    // buffer, otherwise paused). Its marks stay. A live channel is unchanged.
    void uncue(int channel);
    // Stop (SPECIFICATION.md §7): the channel's idle playlist plays (a paused one resumes); without one the shot
    // ends where it stands (Ended, paused). A live channel without an idle playlist stays live.
    void stop(int channel);
    // CH<n>_IDLE_PLAYLIST, kept in the state directory's config.json; empty: none. A playlist set plays at once,
    // looped, on an ended channel; a busy one plays it at its next clip end, stop or playlist end. False with `error` "unknown playlist" or when it cannot be written.
    bool setIdlePlaylist(int channel, std::string const& id, std::string& error);
    void setSpeed(int channel, double speed);
    void scrubFrames(int channel, int frames);
    void scrubSeconds(int channel, double seconds);
    void setPosition(int channel, std::uint64_t taiNs);
    void markIn(int channel);
    void markOut(int channel);
    // Clears only that mark (1.8.7-lm.13): the clip, playlist, position and transport stay. Without OUT a clip on the
    // channel plays on past where it was.
    void clearIn(int channel);
    void clearOut(int channel);
    void gotoIn(int channel);
    void gotoOut(int channel);
    void setAngle(int channel, int camera);
    void setMotion(int channel, MotionMode mode);
    // The channel's optical flow for interpolation (live: the next flows computed ahead use it).
    void setFlowModule(int channel, FlowModuleKind module);
    // The operating point a flow of `module` is computed with (NVOF only where available).
    [[nodiscard]] OperatingPoint flowOperatingPoint(FlowModuleKind module, InterpPreset preset) const;
    void setAudioMode(int channel, AudioMode mode);
    void setTimecodeMode(int channel, TcMode mode);
    void setLock(int channel, bool enabled);
    // CH<n>_PLAY_ON_TALLY, kept in the state directory's config.json. False with `error` when it cannot be written.
    bool setPlayOnTally(int channel, bool enabled, std::string& error);
    // A report from an IS-07 tally receiver (SPECIFICATION.md §8.8; the stack's docs/tally-is07.md): channel `index`
    // (`camera` false) or camera `index`, its Program or Preview receiver, the value and the receiver's link, and the
    // state's origin and creation timestamps (TAI ns, 0 when not known). A rising red seen on a live link plays the
    // channel's Cued or Paused shot (CH<n>_PLAY_ON_TALLY), as `transport` `play` does; the first state after an
    // activation or a lost link never plays. Observes tally_latency_seconds (receipt - creation).
    void applyTallyInput(bool camera, int index, TallyKind kind, bool value, TallyLink link, std::int64_t originNs, std::int64_t creationNs);

    // Operators (docs/plans/multiview.md §1): only this changes what an operator controls (no channel command, tally,
    // idle playlist or auto-advance does). Kept as OP<n>_CONTROLLED in the state directory's config.json.
    Operators::Control setControl(int op, std::vector<int> const& channels, std::string& error);
    [[nodiscard]] Operators operators() const;
    // The operator's multiview (docs/plans/multiview.md §3): its state (labels included), and a reference to each of
    // its channels' last output picture in `pictures` (one per channel, in its order; null when it has none yet). The
    // pictures are never written into: the composer compares and scales them without the lock, nothing is copied
    // under it. False when the operator is unknown.
    bool multiviewState(int op, MultiviewState& state, std::vector<std::shared_ptr<std::vector<std::uint8_t> const>>* pictures = nullptr) const;
    // The camera's stored frame at `frameNs` decoded at 1/2–1/8 scale, at least `minWidth` wide (decodePicturePreview),
    // without the engine lock. False when there is no such frame.
    // With `unread` (the previews, 1.8.7-lm.42) it never waits for the disk: a frame not in the page cache is not read,
    // `*unread` is set (the caller keeps the tile's last picture), and the frames around it are read ahead at the
    // lowest priority (previewReadAhead).
    bool decodeStoredFrame(int camera, std::uint64_t frameNs, int minWidth, Frame10& frame, bool* unread = nullptr) const;
    // The camera's stored frame nearest `frameNs` as stored (a JPEG, or VMX), without the engine lock: the operators'
    // mosaics decode it on the GPU. False when there is no such frame. `unread` as for decodeStoredFrame.
    bool storedPicture(int camera, std::uint64_t frameNs, std::vector<std::uint8_t>& bytes, bool* unread = nullptr) const;
    // The operator's last composed picture (its composer keeps it here), and its JPEG preview (1280 wide, made at most
    // every 150 ms). The preview is empty for an operator without OP<n>_MULTIVIEW or without a picture yet.
    void keepMultiviewPicture(int op, std::shared_ptr<std::vector<std::uint8_t> const> v210);
    [[nodiscard]] std::vector<std::uint8_t> multiviewPreviewJpeg(int op) const;

    // Empty id and a message in error when protection would exceed the cap. An empty colour
    // keeps the camera's colour. `tags`: tag ids, comma-separated (tagIdsFor makes them from names). `angles` (cameras): one clip per camera in one group, as `allAngles` (which wins).
    // `postRoll`: the clips' post-roll flag (ON by default).
    // `made`: every clip made, in camera order.
    std::string createClip(int channel, std::string const& name, bool allAngles, bool force, std::string& error, std::string const& colour = {},
        std::string const& tags = {}, std::vector<int> const& angles = {}, bool postRoll = true, std::vector<std::string>* made = nullptr);
    // Stores the clip's fields. A new IN or OUT lands on the nearest recorded frame and the
    // protected range moves with it; growing the range at the protection cap needs `force`.
    ClipEdit updateClip(ClipRef clip, bool force = false);
    // False when the id is unknown. The files a deleted range frees are removed by enforcePendingRetention(), which the
    // caller runs without the engine lock (the API: after the command's batch).
    bool deleteClip(std::string const& id);
    void enforcePendingRetention();
    // Tests: called right before a ring removes the segments a deleted clip freed.
    void setRetentionObserver(std::function<void()> observer) { retentionObserver_ = std::move(observer); }
    // A new clip with the clip's fields (not its group), named `name` or "<name> (copy)", protecting the same range.
    // Empty when the id is unknown.
    std::string copyClip(std::string const& id, std::string const& name = {});
    // The shared tag list (docs/concepts/clip-tags.md), kept in the catalog: every tag has an id (1.8.7-lm.16,
    // SPECIFICATION.md §14.1) and every tag a clip has is on it. A clip's `tags` are tag ids.
    struct Tag
    {
        std::string id;
        std::string name;
        std::string colour; // "#rrggbb", or empty
    };
    [[nodiscard]] std::vector<Tag> tags() const;
    // A comma list of names as tag ids (any case finds a tag; a name with none makes one at the list's end).
    std::string tagIdsFor(std::string const& names);
    [[nodiscard]] std::vector<ClipRef> clips() const;
    // Empty id when unknown.
    [[nodiscard]] ClipRef clip(std::string const& id) const;

    std::string createPlaylist(std::string const& name, std::vector<PlaylistEntry> const& entries, bool loop = false, AuxTrack const& aux = {});
    // An aux source: "" (none), a clip or an audio item.
    [[nodiscard]] bool auxSourceExists(std::string const& source) const;
    [[nodiscard]] std::vector<Catalog::AudioItem> audioItems() const;
    // Empty id when unknown.
    [[nodiscard]] Catalog::AudioItem audioItem(std::string const& id) const;
    bool renameAudioItem(std::string const& id, std::string const& name);
    // Removes the item and its file, and the aux of the playlists that use it. False when unknown.
    bool deleteAudioItem(std::string const& id);
    // False when the id is unknown. Entries keep their ids (one without an id is new: the catalog gives it one). A channel
    // playing the playlist stays on its entry (by its id); a channel whose entry goes keeps its clip, position and shot
    // (cued becomes paused; SPECIFICATION.md §14.9).
    bool updatePlaylist(Catalog::Playlist const& playlist);
    bool deletePlaylist(std::string const& id);
    [[nodiscard]] std::vector<Catalog::Playlist> playlists() const;
    // Empty id when unknown.
    [[nodiscard]] Catalog::Playlist playlist(std::string const& id) const;
    // Plays the playlist from its first clip that exists, or from entry `from` (0-based) when it is one whose
    // clip exists; `play` false cues it there (paused, shot Cued). False when there is nothing to play.
    bool playPlaylist(int channel, std::string const& id, bool play = true, int from = -1);
    // Next (SPECIFICATION.md §7): a channel on a playlist cuts to its next entry that plays now (skipped entries and
    // deleted clips passed over; a looped or idle playlist wraps), playing on when it played, else cued there. False
    // with `error` when the channel is not on a playlist or no entry follows.
    bool nextEntry(int channel, std::string& error);

    // Marks (SPECIFICATION.md §7): points in the recording, like an EVS cue point, shared by every operator and kept
    // in the catalog. The newest kMaxMarks are kept.
    struct Mark
    {
        std::string id;
        std::string name;
        std::uint64_t taiNs = 0;
        int camera = 0;
        int channel = 0; // the channel it was marked on; 0: none
        std::uint64_t createdNs = 0;
    };
    static constexpr std::size_t kMaxMarks = 500;
    // The channel's position on its camera. Empty id when the channel is unknown.
    Mark addMark(int channel, std::string const& name);
    // A given point. Empty id when the camera is unknown.
    Mark addMarkAt(std::uint64_t taiNs, int camera, std::string const& name);
    [[nodiscard]] std::vector<Mark> marks() const;
    bool renameMark(std::string const& id, std::string const& name);
    bool deleteMark(std::string const& id);
    void clearMarks();

    // A clip ("upload-N"), or an audio item ("audio-N") for a file with audio and no video. `stored` (optional) runs
    // under the engine lock right after the catalog has the new id, before the lock is let go (/api/v2/uploads: the
    // playlist of `aux_for` and the commit of the upload's batch).
    using Stored = std::function<void(std::string const&)>;
    std::string upload(std::uint8_t const* data, std::size_t size, std::string const& name, std::string& error, Stored const& stored = {});
    // The same for a file on disk (an HTTP upload's body, 1.8.2): read and stored one frame at a time.
    std::string uploadFile(std::string const& path, std::string const& name, std::string& error, Stored const& stored = {});
    // Where the HTTP server writes upload bodies (in the storage directory; emptied at start).
    [[nodiscard]] std::string uploadDirectory() const { return config_.storageDir + "/incoming"; }
    // Whether an upload body of `bytes` may come in: {0, ""}, or {413, reason} over REPLAY_UPLOAD_MAX_MB,
    // or {507, reason} when the disk cannot take the body, about kUploadExpansion times it in frames,
    // the camera buffers' remaining growth and kUploadReserveBytes.
    [[nodiscard]] std::pair<int, std::string> admitUpload(std::uint64_t bytes) const;
    static constexpr std::uint64_t kUploadExpansion = 8;
    static constexpr std::uint64_t kUploadReserveBytes = 1ull << 30;
    // Whether an export file of `bytes` fetched from a worker may be stored, with admitUpload's reasoning (the file,
    // the camera buffers' remaining growth and kUploadReserveBytes; no frames): empty, or why not.
    [[nodiscard]] std::string admitExportFile(std::uint64_t bytes) const;
    // Stops a running upload (shutdown): it fails with "shutting down" after its current frame.
    void stopUploads() { uploadsStopped_.store(true); }

    // Clip renders ahead of time (render ahead): a clip's range at a slow speed, rendered with a better
    // interpolation than live playout can afford (RIFE, NVOF or DIS quality, bidirectional) into a new
    // library clip that plays at 100 %. One job at a time on a worker thread; jobs wait in a queue.
    struct RenderRequest
    {
        std::string clipId;
        // rife, nvof or dis.
        std::string engine;
        double speed = 0.25;
        InterpPreset preset = InterpPreset::Quality;
        // auto (a worker when one can, else here as REPLAY_LOCAL_JOBS says), local, or a worker's name (rife only).
        std::string where = "auto";
    };
    // The job's id; empty and `error` set when it cannot start (unknown clip: error starts with "not found").
    std::string startRender(RenderRequest const& request, std::string& error);
    // Cancels a queued or running job and drops it from the list (a finished one is only dropped).
    bool cancelRender(std::string const& id);
    // Starts the kept RIFE helper (when RIFE renders run here and no render worker is configured), so it is warm before
    // the first render.
    void startRenderWorker();
    [[nodiscard]] std::string rendersJson() const;
    // One job as rendersJson lists it; "null" when unknown.
    [[nodiscard]] std::string renderJson(std::string const& id) const;
    // The engines this replay can render with (rife when the helper, its model and a GPU are there, or a worker is
    // configured).
    [[nodiscard]] std::vector<std::string> renderEngines() const;
    // RIFE can run here: the helper, its model and a GPU.
    [[nodiscard]] bool localRifePossible() const;
    // The render and export workers (REPLAY_WORKERS): GET /api/v2/workers, "[]" without any.
    [[nodiscard]] std::string workersJson() const;
    // Whether `where` names a job's place: "auto", "local" or a configured worker.
    [[nodiscard]] bool validWhere(std::string const& where) const;
    // Polls the workers now (tests; the health thread does it every 5 s).
    void pollWorkers();
    // The waits before a worker call is tried again (docs/plans/remote-workers.md §6.3: 1 s, 4 s, 15 s); tests shorten them.
    void setWorkerRetryBackoff(std::vector<int> milliseconds) { workerBackoffMs_ = std::move(milliseconds); }
    // The stored frames of a camera's ring (kLibraryCamera: the library) from `fromNs` to `toNs` (tests).
    [[nodiscard]] std::vector<StoredFrame> storedFrames(int camera, std::uint64_t fromNs, std::uint64_t toNs) const;
    void stopRenders();

    // The export archive (SPECIFICATION.md §7.5): clips written to files on this server (MP4 or ProRes MOV) for
    // download; kept in <storage>/exports with a JSON sidecar each, so they outlive a restart. One export at a time.
    // `speed`: 0 writes the stored frames as they are (a rendered clip in its slow motion); > 0 plays the clip at that
    // real-time speed as playout does (stored frames stepped speed × the clip's rate per output frame, blended in
    // between; silent unless that is 100 % of a normal clip).
    // `where`: auto, local or a worker's name; exports run here for now (phase 2 moves them), the name is checked.
    std::string startExport(std::string const& clipId, std::string const& format, double speed, std::string& error, std::string const& where = "auto");
    [[nodiscard]] std::string exportsJson() const;
    // One export as exportsJson lists it; "null" when unknown.
    [[nodiscard]] std::string exportJson(std::string const& id) const;
    // A finished export's file and the name it downloads as; false when unknown or not finished.
    bool exportFile(std::string const& id, std::string& path, std::string& downloadName) const;
    // Cancels a running or queued export, or deletes a finished one with its file.
    bool deleteExport(std::string const& id);
    void stopExports();
    std::string exportClip(std::string const& id, std::string& error);
    bool consolidate(std::string const& id, std::string& error);

    void setRoute(int camera, int phase, bool video, Route route, bool persist = false);
    // The recorder's status of a route ("waiting", "running", ...): set only while the route is still the one it
    // read (active, same domain, flow and sender), so an IS-05 activation in between is never overwritten.
    // False when the route changed.
    bool setRouteState(int camera, int phase, bool video, Route const& expected, std::string const& state);
    [[nodiscard]] Route route(int camera, int phase, bool video) const;

    // GET /api/v2/config/export (SPECIFICATION.md §14.12): version 2, clip tags as tag ids, entries with their ids, the
    // tags as [{id, name, colour}]. The import takes version 2 and version 1 (names).
    [[nodiscard]] std::string exportConfigJson() const;
    struct ImportResult
    {
        bool ok = false;
        bool restartRequired = false;
        std::string error;
    };
    ImportResult importConfigJson(std::string const& body);

    [[nodiscard]] std::string statusJson() const;

    // Instance sync (SPECIFICATION.md §14; the stack's docs/ui-and-widgets.md §4.4). The collections, in their order.
    enum SyncCollection : int
    {
        kSyncConfig,
        kSyncChannels,
        kSyncCameras,
        kSyncOperators,
        kSyncClips,
        kSyncPlaylists,
        kSyncTags,
        kSyncMarks,
        kSyncAudio,
    };
    [[nodiscard]] sync::Store& syncStore() { return *syncStore_; }
    // The hub of /api/v2/sync; started by startSync() (main; tests that use it).
    [[nodiscard]] sync::Hub& syncHub() { return *syncHub_; }
    void startSync();
    void stopSync();
    // The answer of a write: the epoch and the rev of its batch (or the newest rev when it changed nothing).
    struct Written
    {
        std::string epoch;
        std::uint64_t rev = 0;
    };
    // Commits everything that changed since the last batch as one batch, under the engine lock: the catalog
    // collections that changed, and channels, cameras, operators and the config compared field by field.
    Written commitSync();
    // A write as one batch (SPECIFICATION.md §14.2): `write` runs under the engine lock and what it changed is committed
    // before the lock is let go, so its answer's rev covers all of it. The v2 commands wrap themselves in this.
    template <typename F>
    auto syncWrite(F&& write) -> std::pair<decltype(write()), Written>
    {
        std::lock_guard lock{mutex_};
        auto result = write();
        return {std::move(result), commitSync()};
    }
    // The channel changed course (SPECIFICATION.md §14.6): its `channels` row and the `picks` rows of the operators
    // following it go out of turn. Lock held or not.
    void courseChanged(int channel);

    // The v2 commands (SPECIFICATION.md §14.8) and what the engine does on them (§14.9). Each takes the engine lock;
    // the API runs it in syncWrite, so everything it changes is in the command's batch. `code` is an error code of
    // §14.8 (empty: done), `members` the fields the answer adds (name, JSON), `current` the JSON of a 409's `current`.
    struct Answer
    {
        int status = 200;
        std::string code;
        std::string message;
        std::string current;
        std::vector<std::pair<std::string, std::string>> members;
        [[nodiscard]] bool ok() const { return code.empty(); }
        Answer& add(std::string name, std::string json)
        {
            members.emplace_back(std::move(name), std::move(json));
            return *this;
        }
    };
    static Answer failed(std::string code, std::string message, std::string current = {});
    // cue / play of a clip, or of a playlist at an entry (empty: its first that plays). A cue of the shot the channel
    // has, still cued, changes nothing; otherwise it is loaded again at IN.
    Answer cueShot(int channel, std::string const& clipId, std::string const& playlistId, std::string const& entryId, bool play);
    // The speed (ramped); below 1 a live channel leaves live and plays; `play` with a speed above 0 plays a channel
    // that stands (cued, paused, ended).
    Answer setSpeedV2(int channel, double speed, bool play);
    // marks {which, edit_clip, force}: the mark, then with `editClip` the loaded clip trimmed or a clip made (§14.9).
    Answer marksV2(int channel, std::string const& which, bool editClip, bool force);
    // angle {camera, edit_clip, force}.
    Answer angleV2(int channel, int camera, bool editClip, bool force);
    Answer gotoMark(int channel, std::string const& markId);
    Answer saveSpeed(int channel);
    struct ClipRequest
    {
        int channel = 1;
        std::string name;
        std::string colour;
        std::vector<std::string> tagIds;
        std::vector<int> angles;
        bool allAngles = false;
        bool postRoll = true;
        bool keepMarks = false;
        bool force = false;
    };
    // POST /clips: IN to OUT as a clip (one per angle); the marks let go on a channel not live without a clip or playlist.
    Answer createClipV2(ClipRequest const& request);
    // PATCH /clips/{id}: `edited` is the clip with the given fields; cued shots of it follow.
    Answer patchClipV2(ClipRef const& edited, bool force);
    Answer clipTag(std::string const& clipId, std::string const& tagId, bool add);
    Answer clipTagByName(std::string const& clipId, std::string const& name);
    Answer createTag(std::string const& name, std::string const& colour);
    // A rename (into another tag's name: the two become one) and/or a colour.
    Answer patchTag(std::string const& id, std::optional<std::string> const& name, std::optional<std::string> const& colour);
    Answer deleteTag(std::string const& id);
    Answer orderTags(std::vector<std::string> const& ids);
    // Entries (SPECIFICATION.md §14.8). `after`: nullopt the end, "" the start, else after that entry.
    Answer addEntry(std::string const& playlistId, PlaylistEntry entry, std::optional<std::string> const& after);
    // One entry, by its id, as `edited` has it.
    Answer replaceEntry(std::string const& playlistId, PlaylistEntry const& edited);
    Answer moveEntry(std::string const& playlistId, std::string const& entryId, std::string const& after);
    Answer deleteEntry(std::string const& playlistId, std::string const& entryId);
    // Every entry through `edit` ("edit all"; the clip's speed is passed for `speed: null`).
    Answer editEntries(std::string const& playlistId, std::function<void(PlaylistEntry&, ClipRef const&)> const& edit);
    Answer clearEntries(std::string const& playlistId);
    // Copy for this entry: a clip from the channel's marks, the entry plays it, the channel cued on it again.
    Answer copyForEntry(std::string const& playlistId, std::string const& entryId, int channel, std::string const& name, bool force);
    // The rev and JSON of an entity of the committed state, or of an item of its keyed list (a playlist's entry), after
    // committing the engine's own changes (if_rev). Null when there is none.
    std::optional<std::pair<std::uint64_t, std::string>> syncFind(int collection, std::string const& id, std::string const& item = {});
    // The rows of every motion stream now, after committing the engine's own changes (the hub's capture).
    // `slow`: the 1/s streams are read now (their tick), else their rows read last.
    sync::Capture syncCapture(bool slow = true);
    [[nodiscard]] std::vector<sync::Stream> syncStreams() const;
    // GET /api/v2/state: the collections in `collections`, the streams in `motion` (by index), at one rev.
    [[nodiscard]] std::string syncStateJson(sync::Mask collections, std::vector<bool> const& motion);
    // Tests: every collection read again now (not compared with anything), as a snapshot's "state" at rev 1. Equal to
    // the committed state but the revs once everything is committed: no change went past a batch.
    [[nodiscard]] std::string syncFreshStateJson();
    // UI previews, made on request (nothing is spent while no UI asks) and kept a little while
    // for other UIs: the channel's last output grain, 640 pixels wide (150 ms); the camera's
    // newest recorded frame (1 s) and a clip's IN frame (until IN changes), decoded at 1/2–1/8
    // scale. Empty when there is no such channel, camera, clip or frame.
    [[nodiscard]] std::vector<std::uint8_t> previewJpeg(int channel) const;
    [[nodiscard]] std::vector<std::uint8_t> cameraPreviewJpeg(int camera) const;
    // The camera's stored frame nearest `taiNs` within half its source period (the synced pick's frame), kept by
    // (camera, frame): empty when there is none that near.
    [[nodiscard]] std::vector<std::uint8_t> cameraPreviewJpegAt(int camera, std::uint64_t taiNs) const;
    // Entries in the preview cache of channels, cameras and clip thumbnails (tests: the synced previews keep their own).
    [[nodiscard]] std::size_t previewCacheSize() const;
    [[nodiscard]] std::vector<std::uint8_t> clipThumbnailJpeg(std::string const& id) const;
    [[nodiscard]] bool gpuInterpolate() const;

    // The WebRTC preview (REPLAY_PREVIEW_MODE=webrtc, SPECIFICATION.md §8.6): every channel and camera
    // (phase 1) draws its tile into `mosaic` on every mosaicStep-th grain. Set before recording and
    // playout start; null (the default) draws nothing. `status` gives the publish state for the status
    // and the metrics.
    void setPreviewMosaic(PreviewMosaic* mosaic);
    void setPreviewStatus(std::function<PreviewStatus()> status);

    // The write throughput measured at start.
    [[nodiscard]] double storageBytesPerSecond() const { return storageBps_; }
    [[nodiscard]] std::uint64_t freeBytes() const;
    // Sets the per-camera recorder and storage metrics (called by /metrics). The recorder's write
    // rate is taken over the time since the last call, at least a second.
    void updateMetrics(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());

    // How far ahead the stored frames a channel plays are read (SPECIFICATION.md §5.3): kReadAheadNs of frames
    // ahead of its position (times the speed above 1), and the first kReadAheadNs of the clip it plays after OUT
    // once OUT is kReadAheadLeadNs (plus the playlist's longest transition) away.
    // 3 s since 1.8.7-lm.26 (1 s before): a network volume's slow reads (300–500 ms) no longer reach the output.
    static constexpr std::uint64_t kReadAheadNs = 3'000'000'000;
    static constexpr std::uint64_t kReadAheadLeadNs = 2'000'000'000;
    // An upload waits this long for a render that the on-air policy holds, then gives up with 409 (kUploadBusy).
    static constexpr std::chrono::seconds kUploadHeldWait{5};
    // Called on the loader thread after each read-ahead with the request and the bytes read (tests).
    void setReadAheadObserver(std::function<void(ReadAhead::Request const&, std::uint64_t)> observer);

private:
    // The tag list (lock held), parsed once per write of it.
    [[nodiscard]] std::vector<Tag> const& storedTags() const;
    mutable std::vector<Tag> tagsCache_;
    mutable std::uint64_t tagsVersion_ = 0;
    mutable bool tagsCached_ = false;
    void storeTags(std::vector<Tag> const& tags);
    // A new tag id past every one of `tags` and every one used before.
    std::string newTagId(std::vector<Tag> const& tags);
    // The first start of 1.8.7-lm.16: names become tags (SPECIFICATION.md §14.1).
    void migrateTags();
    // Sync (lock held): the collections now, the ones whose catalog part changed since the last commit (all: every one).
    // The changes since the last commit (incremental), and every collection read now (a reset, the fresh read).
    std::vector<sync::CollectionState> syncState();
    std::vector<sync::CollectionState> syncFull();
    sync::Entity syncClipEntity(ClipRef const& clip) const;
    sync::Entity syncPlaylistEntity(Catalog::Playlist const& playlist, std::function<ClipRef const*(std::string const&)> const& clip) const;
    // The index of which playlists hold which clips (null entries: the playlist is gone).
    void syncIndexPlaylist(std::string const& id, std::vector<PlaylistEntry> const* entries);
    std::vector<sync::Entity> syncChannels();
    std::vector<sync::Entity> syncCameras() const;
    std::vector<sync::Entity> syncOperators() const;
    sync::Entity syncConfig();
    std::vector<sync::Entity> syncTags() const;
    std::vector<sync::Entity> syncMarks() const;
    std::vector<sync::Entity> syncAudio() const;
    // The rows of every stream at `stampNs` (the tick's tai_ns): a channel's position and countdowns advanced from its last
    // grain to that time at their rates, within their bounds (SPECIFICATION.md §14.5).
    std::vector<std::vector<sync::Row>> syncRows(bool slow, std::uint64_t stampNs);
    // A new epoch at rev 1 with the state as it is (start, an import); lock held.
    void resetSync();
    // Makes the store, the hub and its source (constructor).
    void initSync();
    // A rising red on `channel` (engine lock held): plays its Cued or Paused shot when CH<n>_PLAY_ON_TALLY is set and
    // it is not live; counts tally_plays_total{channel,path} and logs `key`=`value`. True when it played.
    bool playOnTally(int channel, char const* path, char const* key, std::string const& value);
    struct PhaseSlot
    {
        bool present = false;
        Frame10 frame;
        std::uint64_t taiNs = 0;
    };
    struct CameraRuntime
    {
        FrameRing ring;
        std::vector<PhaseSlot> phases;
        std::uint64_t openHouse = 0;
        bool houseOpen = false;
        std::vector<float> audio;
        int audioChannels = 2;
        // The input's audio level (operator screen meters) and when it last had a grain.
        PeakMeter meter;
        std::uint64_t meterNs = 0;
        std::uint64_t recorded = 0;
        std::uint64_t dropped = 0;
        std::uint64_t phaseMissing = 0;
        bool scaled = false;
        // The camera's tally (IS-07 only).
        TallySlot tally;
        // While a channel shows this camera live on the CPU: its last grains as they arrived (v210), so the live
        // channel shows them instead of decoding the stored picture again on its playout thread (on
        // lm-ob1-replay1 that took ~17 ms a grain, and a live frame is never decoded ahead).
        struct RawGrain
        {
            std::uint64_t taiNs = 0;
            std::shared_ptr<std::vector<std::uint8_t> const> v210;
            // Its audio, as it is stored with the frame (the input hands a grain's audio over before its picture).
            std::vector<float> audio;
        };
        std::array<RawGrain, 4> raw{};
        std::size_t rawNext = 0;
        explicit CameraRuntime(FrameRing buffer);
    };
    // A stored picture the output decoded (1.8.3). An upload at a lower frame rate stores each source frame once
    // per house frame (1.8.1): the same JPEG on the next grain is not decoded again. `key`: the GPU decoder's key
    // for it; `v210`: the CPU decode (empty when the GPU decoded it).
    struct DecodedPicture
    {
        std::vector<std::uint8_t> jpeg;
        std::string key;
        std::vector<std::uint8_t> v210;
    };
    // The slots of a channel's DecodeAhead: on the device with a GPU, else v210 grains.
    struct AheadPictures
    {
        std::shared_ptr<GpuPictures> gpu;
        std::array<std::vector<std::uint8_t>, DecodeAhead::kSlots> v210;
        // The JPEG the worker read last (the worker only): a repeat of it is not decoded.
        std::vector<std::uint8_t> lastJpeg;
    };
    struct ChannelRuntime
    {
        Scheduler scheduler;
        Shotbox shot;
        bool liveMode = true;
        bool black = false;
        bool hasIn = false;
        bool hasOut = false;
        std::uint64_t inNs = 0;
        std::uint64_t outNs = 0;
        std::string clipId;
        // The modes the cued clip sets for itself (a clip's motion or audio, when not empty), only while that clip
        // is on the channel (clipModesFor == clipId): the channel's own modes stay. A mode change on the channel
        // drops them.
        std::string clipModesFor;
        std::optional<MotionMode> clipMotion;
        std::optional<AudioMode> clipAudio;
        std::string playlistId;
        int playlistIndex = -1;
        // The playing entry was removed from the playlist while it played: the clip plays on to its OUT, then the
        // entry after `playlistIndex` follows: `goneNext`, the entry that followed the removed one (empty: none), whose
        // place `playlistIndex` is computed from again at every write of the playlist. Cleared by the next cue.
        bool entryGone = false;
        std::string goneNext;
        // The audio fade: 0 audible, 2 silent; each grain moves one step (render).
        int fadeFramesLeft = 0;
        // The house time of the audio the last grain read (0: none yet).
        std::uint64_t audioNs = 0;
        // The output's audio level (operator screen meters) and when it last had a grain.
        PeakMeter meter;
        std::uint64_t meterNs = 0;
        // The synced pick's audio meters (docs/plans/multiview.md §2), one per camera: each camera's stored audio at
        // the position the channel shows, while it is an operator's primary and not live; silent while it stands
        // still (feedPickMeters). pickMetersNs: when they last had a grain (0: not fed).
        std::vector<PeakMeter> pickMeters;
        std::uint64_t pickMetersNs = 0;
        // The audio of each camera read ahead for the pick meters (1.8.7-lm.29): from, to (0, 0: none yet).
        std::vector<std::pair<std::uint64_t, std::uint64_t>> pickAudioAhead;
        Frame10 last;
        // The last output picture, replaced (never written into) each grain: a reader (the multiview, the preview)
        // takes a reference under the lock and reads it without.
        std::shared_ptr<std::vector<std::uint8_t> const> lastV210;
        // The stored picture the last grain decoded (this channel's playout thread only).
        DecodedPicture decoded;
        // A CPU blend's frame B (this channel's playout thread only). The next grain's frame A is often this
        // B: it changes places with `decoded` instead of being decoded or copied again.
        DecodedPicture decodedB;
        // A CPU mix's incoming picture.
        std::vector<std::uint8_t> blendB;
        std::string timecode; // of the last output grain (its ANC)
        // The position and camera of the last rendered grain (a mix: the incoming entry's), which the multiview follows.
        bool rendered = false;
        std::uint64_t renderedNs = 0;
        // The output time (TAI) of the last grain rendered: the position, speeds and countdowns are those at it (sync
        // ticks advance them to their own time, SPECIFICATION.md §14.5). 0: no grain yet.
        std::uint64_t grainNs = 0;
        int renderedCamera = 1;
        std::uint64_t late = 0;
        // The stored pictures of the next grains, decoded ahead on a worker (SPECIFICATION.md §5.1, 1.8.5).
        std::unique_ptr<DecodeAhead> decodeAhead;
        std::shared_ptr<AheadPictures> pictures;
        // The flows of the next grains (SPECIFICATION.md §5.3) and the grains blended without one.
        std::unique_ptr<FlowAhead> ahead;
        LogLimit fallbackLog;
        // The output holds for the disk (holdForDisk): since when (TAI of the first held grain; 0: not holding), when
        // the frames it waits for were last asked for, and the holds logged at most every 10 s.
        std::uint64_t diskHoldSinceNs = 0;
        // Whether its last grain held for the disk (holdForDisk). A channel locked to the first holds with it
        // (1.8.7-lm.42).
        bool diskHolding = false;
        std::uint64_t diskHoldAskedNs = 0;
        LogLimit diskHoldLog;
        // The channel's tally (IS-07) and when red last played the channel (TAI ns).
        TallySlot tally;
        std::uint64_t tallyPlayNs = 0;
        // The channel plays its idle playlist (looped, every entry plays on).
        bool idle = false;
        // The current entry's own audio plays (a playlist entry's `own_audio`; true otherwise).
        bool ownAudio = true;
        // A transition into the current entry (SPECIFICATION.md §7, 1.6.0): the outgoing entry's side.
        struct Mix
        {
            bool active = false;
            Scheduler scheduler; // the outgoing entry, stepping on to its OUT
            std::uint64_t outNs = 0;
            int videoFrames = 0;
            int audioFrames = 0;
            int done = 0; // grains of the transition rendered
            std::int64_t audioSamples = 0; // crossfade samples done
            std::int64_t audioTotal = 0;
            bool ownAudio = true;
            AudioMode audio = AudioMode::Mute;
            std::uint64_t audioNs = 0; // the house time of the outgoing audio read last
        } mix;
        // The playlist the channel's state was read for (playlistId and the catalog version), and what it gave.
        std::string planKey;
        Catalog::Playlist plan;
        // Its entries' playing times (-1: a deleted clip), the longest transition in it, and the aux source's length.
        std::vector<std::int64_t> planLengths;
        int planMaxTransition = 0;
        std::int64_t planAuxLength = 0;
        // The aux track (SPECIFICATION.md §5.4, 1.6.0): the playlist it plays for, its sample position, the run
        // gain (0 paused … 1 playing) and the duck. `auxRestart` starts it from 0 on the next grain.
        std::string auxPlaylist;
        AuxTrack aux;
        std::int64_t auxPosition = 0;
        double auxRun = 0;
        DuckRamp duck;
        bool auxRestart = false;
        double auxGainDb = -120;
        // The aux samples the output thread never waits for (1.8.7-lm.30): the gate (0 … 1) that fades them out in
        // the grain before samples that are not read yet and in again after; since when the aux holds its position
        // for them (TAI of the first held grain, 0: not holding); the samples read ahead (source, from, to).
        double auxGate = 1;
        std::uint64_t auxHoldSinceNs = 0;
        std::uint64_t auxHoldAskedNs = 0;
        std::string auxAheadSource;
        std::int64_t auxAheadFrom = 0;
        std::int64_t auxAheadTo = 0;
        LogLimit auxHoldLog;
        // The frames read ahead of the position (camera -1: none), and what the clip after OUT was read for.
        int readAheadCamera = -1;
        std::uint64_t readAheadFrom = 0;
        std::uint64_t readAheadTo = 0;
        std::string readAheadNext;
        // The first frame the channel shows after OUT (the next entry's IN, the idle playlist's, a loop's IN), set
        // with readAheadNext: decoded ahead before OUT (1.8.6).
        struct
        {
            bool valid = false;
            int camera = 0;
            std::uint64_t inNs = 0;
            double speed = 1; // the speed it plays at
        } nextStart;
    };
    // What finishClip does at OUT (planClipEnd; lock held).
    struct ClipEnd
    {
        EndAction action = EndAction::Freeze; // a looped playlist's wrap is Next
        bool idleNext = false;                // the idle playlist plays its entry `next`
        int next = -1;                        // the playlist entry played or cued next; -1: none
        ClipRef nextClip;
        bool autoAdvance = false;
    };
    // Post-roll at OUT (1.8.7-lm.13, SPECIFICATION.md §7): the channel would freeze there (`plan` ends in a freeze and
    // no idle playlist takes over), its clip has post_roll on, it plays forward and the recording goes on after OUT
    // (a camera's, not an upload's or a rendered clip's). Then it plays on, the clip let go (lock held).
    [[nodiscard]] bool postRolls(int channel, ClipEnd const& plan) const;

    // Encode into `pending`; pushFrames() writes them after the engine lock is released.
    void flushHouse(CameraRuntime& camera, CameraConfig const& cfg, std::vector<StoredFrame>& pending);
    void storeFrame(CameraRuntime& camera, std::uint64_t taiNs, Frame10 const& frame, std::vector<float> const& audio, std::vector<StoredFrame>& pending);
    void pushFrames(CameraRuntime& camera, std::vector<StoredFrame> frames);
    // The ring a clip or channel camera plays from (kLibraryCamera: uploads); null when unknown.
    [[nodiscard]] FrameRing const* ringOf(int camera) const;
    [[nodiscard]] FrameRing* ringOf(int camera);
    void removeStaleCameras();
    // REPLAY_STORAGE_DIR, then the REPLAY_STORAGE_STRIPES.
    [[nodiscard]] std::vector<std::string> storageRoots() const;
    // Camera `index`'s buffer directories: <root>/cam<index> of every root, the list rotated by the
    // camera, so the cameras start their segments on different volumes.
    [[nodiscard]] std::vector<std::string> cameraDirs(int index) const;
    // What the camera buffers still grow into on REPLAY_STORAGE_DIR (uploads and exports go there).
    [[nodiscard]] std::uint64_t cameraGrowthOnPrimary() const;
    void continueSerial();
    Frame10 frameAt(int camera, std::uint64_t taiNs, bool* found) const;
    // The stored frame nearest `taiNs` decoded straight into `v210` (house format). `found` says
    // whether a frame exists; false with found set means it is not in the house format.
    // A picture the channel's worker decoded ahead is copied from there (`ahead`, may be null; `which`: its
    // frame A or B). `last` is the picture this lookup gave the grain before; `other` (may be null) another
    // the channel holds decoded (a blend's other frame), used when the stored picture is that one.
    // A live channel's picture from the camera's raw grains (CameraRuntime::raw), the one nearest `taiNs` within half
    // a frame: false when it is not there.
    bool liveRaw(int camera, std::uint64_t taiNs, std::vector<std::uint8_t>& v210) const;
    // With the engine lock. The newest raw grain's time (0: none kept), and the audio of the one nearest `taiNs`
    // within half a frame (false: none).
    std::uint64_t newestRawNs(int camera) const;
    bool liveRawAudio(int camera, std::uint64_t taiNs, std::vector<float>& audio) const;
    bool v210At(int camera, std::uint64_t taiNs, std::vector<std::uint8_t>& v210, bool* found, DecodedPicture& last, bool* repeated,
        AheadTaker* ahead = nullptr, int which = 0, DecodedPicture* other = nullptr) const;
    // The same lookup, the picture left in `last` (no copy out): `last.v210` holds it when true. A hit on
    // `other` swaps the two, so the picture is not copied either.
    bool decodedV210(int camera, std::uint64_t taiNs, bool* found, DecodedPicture& last, bool* repeated, AheadTaker* ahead, int which,
        DecodedPicture* other) const;
    void finishClip(int channel);
    // What finishClip will do at OUT with the channel on `list` (lock held).
    [[nodiscard]] ClipEnd planClipEnd(ChannelRuntime const& runtime, Catalog::Playlist const& list) const;
    // The entry that plays after `index` (-1: from the first): not skipped, its clip there; `wrap` starts again at
    // the first. -1 when none (lock held).
    [[nodiscard]] int nextPlayable(Catalog::Playlist const& list, int index, bool wrap) const;
    [[nodiscard]] std::vector<Mark> storedMarks() const;
    void storeMarks(std::vector<Mark> const& marks);
    // Posts the stored frames the channel needs soon to the loader thread (lock held, no reads).
    void readAhead(int channel);
    // Whether the grain at `outputTaiNs` holds because a frame it needs (picture or audio, the outgoing entry's in a
    // transition) is not in memory yet (1.8.7-lm.26): it asks the loader for it first and holds at most
    // REPLAY_PLAYOUT_DISK_HOLD_MS, then reads as before. Lock held, no reads.
    bool holdForDisk(int channel, std::uint64_t outputTaiNs);
    // A held grain: the last picture again, silent, at the position the channel holds (lock held; released for
    // `audioReady`).
    RenderedFrame heldGrain(int channel, std::uint64_t outputTaiNs, AudioReady const& audioReady, std::unique_lock<std::recursive_mutex>& lock);
    // The grain's timecode and ANC at `position` (lock held).
    void stampTimecode(RenderedFrame& rendered, ChannelRuntime& runtime, ChannelConfig const& cfg, std::uint64_t position, std::uint64_t outputTaiNs) const;
    // The shotbox countdowns of a channel on `list` (SPECIFICATION.md §8.1): the time to the playlist's end, and to
    // OUT in `clipLeft`; -1 for none (lock held).
    std::int64_t countdowns(ChannelRuntime const& channel, Catalog::Playlist const& list, std::int64_t& clipLeft) const;
    // The same with the entries' playing times given (-1: a deleted clip).
    std::int64_t countdowns(ChannelRuntime const& channel, Catalog::Playlist const& list, std::vector<std::int64_t> const& lengths, std::int64_t& clipLeft) const;
    // The channel's playlist, read again only when it or the catalog changed (lock held).
    Catalog::Playlist const& currentPlaylist(int channel);
    // Starts a mix or crossfade into the next entry when the current one has the transition's length left and
    // finishClip would play the next entry (lock held). The channel moves to the next entry at once.
    void maybeStartTransition(int channel);
    // The aux track mixed into one grain's `pcm` (lock held, released for the reads).
    void mixAux(int channel, std::unique_lock<std::recursive_mutex>& lock, std::vector<float>& pcm, bool still, bool ownAudible, std::uint64_t outputTaiNs);
    // `count` stereo sample frames of an aux source from `position` into `out` (zeros past its end), from memory only
    // (1.8.7-lm.30): false, without waiting, when some of them are not read from the disk yet (an audio item's file
    // not open yet, its pages or a clip frame's audio not in the page cache). Without `out` it only checks.
    // Called on the output thread without the engine lock: the caller read the clip from the catalog.
    bool readAuxSamples(std::string const& source, ClipRef const& clip, std::int64_t position, std::int64_t count, float* out) const;
    // Asks the loader for the aux source's samples [from, to) (a clip frame's audio, an audio item's bytes; urgent:
    // before anything queued).
    void requestAuxAhead(int channel, std::string const& source, ClipRef const& clip, std::int64_t from, std::int64_t to, bool urgent);
    [[nodiscard]] std::int64_t auxLength(std::string const& source) const;
    [[nodiscard]] std::string audioItemPath(std::string const& id) const;
    // The 48 kHz samples of one house frame (1920 at 25p, 1601.6 at 29.97).
    [[nodiscard]] double samplesPerFrame() const;
    // A stored frame's audio with REPLAY_AUDIO_CHANNELS channels (frames keep the channels they were recorded with).
    [[nodiscard]] std::vector<float> fitStoredAudio(std::vector<float> const& stored) const;
    // Plays the channel's idle playlist from its first entry (lock held). False when it has none or no clip of it exists.
    bool startIdle(int channel);
    // Posts the pairs the channel's next grains interpolate to its flow worker. Lock held.
    void planFlows(int channel);
    // Posts the stored frames the channel's next grains show, and the current grain (`current`) does not, to its
    // decode worker. Lock held.
    void planDecodes(int channel, SourcePick const& current, MotionMode motion);
    // The motion and slow-motion audio a channel plays with: its cued clip's own, else the channel's. Lock held.
    MotionMode motionOf(int channel) const;
    AudioMode audioOf(int channel) const;
    // Decodes a planned frame into slot `slot` of `pictures` on the channel's decode worker (no engine lock).
    bool decodeAheadFrame(AheadPictures& pictures, AheadFrame const& frame, int slot, std::uint64_t& storedNs) const;
    // Counts a grain's lookups of pictures decoded ahead.
    void countDecodeAhead(int channel, AheadTaker const& taker);
    // A pair's flow for the channel's worker: on the GPU when there is one (its GPU time is observed), else on the CPU.
    AheadFlow computeFlow(FlowAhead::Pair const& pair, int channel);
    // Back to live on the channel (lock held). Uploads have no live picture: live follows camera 1.
    void goLive(ChannelRuntime& runtime);
    // A live channel's position is the live picture of its next grain (the grain after the last rendered, minus
    // REPLAY_LIVE_DELAY_FRAMES; before its first grain the camera's newest stored frame). Set by live itself and by
    // a scrub or speed from live, not only by the channel's next grain: a command that came before that grain started
    // from where the channel stood before live (1.8.7-lm.31; lock held). Nothing when not live.
    void followLive(ChannelRuntime& runtime) const;
    static void clearMarks(ChannelRuntime& runtime);
    // Lets go of the channel's clip or playlist, its IN and OUT too (uncue, post-roll; lock held).
    static void letGo(ChannelRuntime& runtime);
    // A channel off live stands no further ahead than live (its grain's TAI minus REPLAY_LIVE_DELAY_FRAMES, or the camera's newest stored frame when later): a scrub,
    // a seek or a play faster than 100 % stops there instead of showing frames not recorded yet. `grainNs` is the
    // grain about to show (0: the next after the last rendered). Not on the library's timeline. True when it moved it.
    bool clampToLive(ChannelRuntime& runtime, std::uint64_t grainNs = 0) const;
    // REPLAY_LIVE_DELAY_FRAMES for `camera`, plus the grains its recorder reads beyond 2 (setRecordBehind).
    [[nodiscard]] std::int64_t liveDelayFrames(int camera) const;
    // A cued shot that moves (a scrub, a seek, goto-in/out, an angle) is paused (SPECIFICATION.md §14.9; lock held).
    static void leaveCued(ChannelRuntime& runtime);
    // An ended shot with its clip (or entry) loaded is loaded again at IN, so a play plays it from there instead of
    // ending again at once at OUT (play, the fader with play; lock held). False when it was not ended.
    bool reloadEnded(int channel);
    // The channel is exactly as a cue of `clip` (with `entry`) leaves it: cued, at IN, its marks, camera and speed.
    [[nodiscard]] static bool asCued(ChannelRuntime const& runtime, ClipRef const& clip, PlaylistEntry const* entry);
    // The camera the channel shows from now (cameras.on in the command's batch; the next grain sets it again).
    void showCamera(ChannelRuntime& runtime);
    // After a write changed how `clips` or `entries` play: every channel not live, cued (§14.9) on one of those clips
    // (its single clip, or its entry's clip) or entries, is cued again there; not channel `except` (lock held).
    void recueAfterEdit(std::set<std::string> const& clips, std::set<std::string> const& entries, int except);
    // Clips keep REPLAY_PROTECT_MAX_PCT of the storage budget or more (lock held).
    [[nodiscard]] bool protectionFull() const;
    // A clip that holds a protected range: not one consolidated out of a camera buffer.
    [[nodiscard]] static bool holdsRange(ClipRef const& clip) { return !(clip.library && clip.camera != kLibraryCamera); }
    // Puts the channel on the clip's IN (camera, marks, speed, modes); `entry` is the playlist
    // entry being played, which brings its own speed and end action. Lock held.
    void cueClip(int channel, ClipRef const& clip, PlaylistEntry const* entry);
    // The stored frame nearest taiNs as a small JPEG (decodeJpegPreview); empty when there is none.
    [[nodiscard]] std::vector<std::uint8_t> storedPreview(int camera, std::uint64_t taiNs) const;
    // A preview made less than `maxAge` ago (zero: any age), or empty.
    [[nodiscard]] std::vector<std::uint8_t> recentPreview(std::string const& key, std::chrono::milliseconds maxAge) const;
    void keepPreview(std::string const& key, std::vector<std::uint8_t> const& jpeg) const;
    [[nodiscard]] std::uint64_t sourcePeriod(int camera) const;
    [[nodiscard]] double hfrFactor(int camera) const;
    // Whether the mosaic is drawn for the house grain at `taiNs`.
    [[nodiscard]] bool mosaicDue(std::uint64_t taiNs) const;
    void loadRoutes();
    void saveRoutes() const;
    // One operator's status object, its synced pick included (lock held).
    void writeOperator(std::ostream& out, Operator const& op) const;
    // A meter as the status's `audio_peak_db` (lock held).
    [[nodiscard]] std::string meterJson(PeakMeter const& meter, std::uint64_t fedNs) const;
    // Feeds `channel`'s synced pick meters for the grain at `positionNs` (lock held; released for the reads).
    void feedPickMeters(int channel, std::unique_lock<std::recursive_mutex>& lock, std::uint64_t positionNs, bool still);
    // The synced pick of the operator's primary channel at its last rendered grain (lock held).
    [[nodiscard]] std::vector<MultiviewTile> multiviewPickOf(Operator const& op, std::uint64_t& positionNs) const;
    // Writes settings_ to the state directory's config.json (lock held). False with `error` when it cannot.
    bool saveSettings(std::string& error) const;
    [[nodiscard]] std::string routesPath() const;

    Config config_;
    // The keys the UI set (saved), and every key that is set (exported).
    std::map<std::string, std::string> settings_;
    std::map<std::string, std::string> effective_;
    NmosIds ids_;
    // Random hex made at start: a job key on a worker is `<node>.<boot nonce>.<job id>`, so a job of this run never
    // meets a job of an earlier run with the same id (render-1 again after a restart) that a worker still holds.
    // Stable within the run, so a job's resubmissions are idempotent.
    std::string bootNonce_;
    Metrics metrics_;
    Catalog catalog_;
    mutable std::recursive_mutex mutex_;
    // A raw grain kept for a live channel (CameraRuntime::raw); with mutex_.
    std::condition_variable_any rawArrived_;
    std::vector<CameraRuntime> cameras_;
    std::unique_ptr<FrameRing> library_;
    // One black grain, made once (idle and black channels).
    std::shared_ptr<std::vector<std::uint8_t> const> blackV210_;
    // One upload at a time: each starts after the library's newest frame.
    // A render takes it for the whole render (it appends to the library), timed so an upload can give up while the
    // on-air policy holds that render (libraryHeld_).
    std::timed_mutex uploadMutex_;
    // The render holding uploadMutex_ is held by the on-air policy right now (paused or throttled).
    std::atomic<bool> libraryHeld_{false};
    std::atomic<bool> uploadsStopped_{false};

    struct ExportJob;
    [[nodiscard]] static std::string exportJobJson(ExportJob const& job);
    void exportLoop();
    bool runExport(ExportJob& job, std::string& error);
    // The export on `worker` (and on the next ones after a worker is lost): 1 done, -1 failed or cancelled
    // (`error`), 0 to run it here (REPLAY_LOCAL_JOBS=fallback after the workers gave up).
    int runRemoteExportOf(ExportJob& job, ClipRef const& clip, std::uint64_t period, FrameRing const* ring, double step, int frames, bool keepAudio,
        ClipExporter::Options const& options, std::string worker, std::string& error);
    void loadExportArchive();
    [[nodiscard]] std::string exportDir() const { return config_.storageDir + "/exports"; }
    mutable std::mutex exportMutex_;
    std::condition_variable exportCv_;
    std::vector<std::shared_ptr<ExportJob>> exportJobs_;
    std::thread exportThread_;
    bool exportStop_ = false;
    bool exportArchiveLoaded_ = false;
    std::uint64_t exportSerial_ = 1;

    // The on-air policy's decision for a local job now (docs/plans/remote-workers.md §9.4): the channels under
    // mutex_, a channel playing `ownClipId` (a render's result clip) not counted.
    [[nodiscard]] JobHold jobHold(std::string const& ownClipId) const;
    // Removes the clips of renders that did not finish before a restart, and their library frames (under mutex_).
    void removeUnfinishedRenders();

    struct RenderJob;
    [[nodiscard]] static std::string renderJobJson(RenderJob const& job);
    void renderLoop();
    // Renders the job's pictures and stores them as a library clip; false and `error` on failure.
    bool runRender(RenderJob& job, std::string& error);
    // Where a queued render runs (routeJob with the workers' health).
    [[nodiscard]] JobRoute routeRender(RenderJob const& job, std::vector<std::string> const& exclude = {}) const;
    // Where a queued export runs (routeJob for its format; always possible here).
    [[nodiscard]] JobRoute routeExport(ExportJob const& job, std::vector<std::string> const& exclude = {}) const;
    std::unique_ptr<WorkerPool> workers_;
    std::vector<int> workerBackoffMs_{1000, 4000, 15000};
    // A clip being rendered ahead (by id): where its source is, so playout shows the source beyond the render head.
    // Guarded by mutex_.
    struct RenderLink
    {
        int sourceCamera = 1;
        std::uint64_t sourceInNs = 0;
        double speed = 1;
        std::uint64_t origin = 0;
        std::uint64_t headNs = 0;
        bool any = false;
    };
    std::map<std::string, RenderLink> renderLinks_;
    mutable std::mutex renderMutex_;
    std::condition_variable renderCv_;
    std::vector<std::shared_ptr<RenderJob>> renderJobs_;
    std::thread renderThread_;
    // The RIFE helper kept running between renders (renders go to it one at a time from the render thread).
    std::unique_ptr<RifeWorker> rifeWorker_;
    bool renderStop_ = false;
    std::uint64_t renderSerial_ = 1;
    std::uint64_t cameraBudgetBytes_ = 0; // the camera buffers' size on disk (estimate at start)
    std::string storeUpload(UploadSource const& source, std::string const& name, std::string& error, Stored const& stored = {});
    struct Preview
    {
        std::chrono::steady_clock::time_point made;
        std::vector<std::uint8_t> jpeg;
    };
    mutable std::mutex previewMutex_;
    mutable std::map<std::string, Preview> previews_;
    // The synced camera previews (cameraPreviewJpegAt): the newest few frames per camera, (frame TAI, JPEG).
    static constexpr std::size_t kSyncedPreviewsPerCamera = 8;
    mutable std::map<int, std::deque<std::pair<std::uint64_t, std::vector<std::uint8_t>>>> syncedPreviews_;
    std::atomic<bool> bufferReady_{false};
    // Per camera (1..16): grains beyond 2 its recorder reads behind (setRecordBehind).
    std::array<std::atomic<int>, 17> recordBehindExtra_{};
    std::vector<ChannelRuntime> channels_;
    Operators operators_;
    // Each composing operator's last picture (keepMultiviewPicture).
    mutable std::mutex multiviewMutex_;
    std::map<int, std::shared_ptr<std::vector<std::uint8_t> const>> multiviewPictures_;
    std::map<std::string, Route> routes_;
    bool gpu_ = false;
    double storageBps_ = 0;
    // Bytes the recorder wrote, and the write rate made from them by updateMetrics.
    std::uint64_t writtenBytes_ = 0;
    std::uint64_t rateBytes_ = 0;
    std::chrono::steady_clock::time_point rateAt_ = std::chrono::steady_clock::now();
    double writeBps_ = 0;
    // TAI at construction: a camera's last-frame age counts from here at most.
    std::uint64_t startedNs_ = 0;
    std::uint64_t clipSerial_ = 1;
    // Bumped by every catalog change a channel's cached playlist depends on.
    std::uint64_t catalogVersion_ = 0;
    std::string libraryDir_;
    // Instance sync: the committed state and its ring, the hub, the catalog versions last committed, the channels
    // that changed course since the last capture (with mutex_), and the config's slow fields (render engines, read at
    // most once a second).
    std::unique_ptr<sync::Store> syncStore_;
    std::unique_ptr<sync::Source> syncSource_;
    std::unique_ptr<sync::Hub> syncHub_;
    // Rings whose deleted ranges wait for enforcePendingRetention (with mutex_).
    std::vector<FrameRing*> pendingRetention_;
    std::function<void()> retentionObserver_;
    std::array<std::uint64_t, 5> syncVersions_{};
    std::vector<bool> courseChanged_;
    std::string syncEngines_;
    std::chrono::steady_clock::time_point syncEnginesAt_{};
    std::vector<std::vector<sync::Row>> syncSlowRows_;
    // The clips as last committed (their ranges make the playlists' duration_ns), and which playlists hold which.
    std::unordered_map<std::string, ClipRef> syncClipCache_;
    std::map<std::string, std::set<std::string>> syncClipsOfList_;
    std::map<std::string, std::set<std::string>> syncListsOfClip_;
    PreviewMosaic* mosaic_ = nullptr;
    std::uint64_t mosaicStep_ = 1;
    std::function<PreviewStatus()> previewStatus_;
    std::mutex readAheadMutex_;
    std::function<void(ReadAhead::Request const&, std::uint64_t)> readAheadObserver_;
    // The audio items' files, opened off the output thread (at start, after an upload, by the loader) so the aux
    // track reads them without waiting for an open (1.8.7-lm.30). Path → file (a null file: could not be opened).
    struct AuxFile
    {
        int fd = -1;
        explicit AuxFile(int f) : fd(f) {}
        ~AuxFile();
        AuxFile(AuxFile const&) = delete;
        AuxFile& operator=(AuxFile const&) = delete;
    };
    mutable std::mutex auxFilesMutex_;
    std::map<std::string, std::shared_ptr<AuxFile>> auxFiles_;
    // Opens `path` (not on the output thread) and keeps it; the kept one when it is open already.
    std::shared_ptr<AuxFile> openAuxFile(std::string const& path);
    // The kept file of `path`; `known` false when it was not opened yet (never opens it).
    std::shared_ptr<AuxFile> auxFile(std::string const& path, bool& known) const;
    void closeAuxFile(std::string const& path);
    // The previews' read-ahead (1.8.7-lm.42): what was last asked for each camera. The operator mosaics and the
    // multiview read a camera's frames only from the page cache; these ask the loader, at the lowest priority, for
    // kPreviewReadAheadNs from the frame they show (behind it when they move backwards), again when half of it is
    // shown or when a frame is still not read 500 ms after it was asked for.
    struct PreviewAhead
    {
        std::uint64_t fromNs = 0;
        std::uint64_t toNs = 0;
        std::uint64_t lastNs = 0;
        std::chrono::steady_clock::time_point askedAt{};
    };
    static constexpr std::uint64_t kPreviewReadAheadNs = 1'000'000'000;
    mutable std::mutex previewAheadMutex_;
    mutable std::vector<PreviewAhead> previewAhead_;
    std::optional<StoredFrame> previewStoredFrame(int camera, std::uint64_t frameNs, bool* unread) const;
    void previewReadAhead(int camera, std::uint64_t frameNs, bool unread) const;
    // Last: its thread reads the rings and ends before they are destroyed.
    std::unique_ptr<ReadAhead> readAhead_;
};
} // namespace replay
