#pragma once

// GPU flows (REPLAY_GPU_FLOWS, IMPLEMENTATION_PLAN.md 81): GPU copies of MXL flows through Livemotion's mxl-gpu
// add-on (https://github.com/livemotionch/mxl-gpu, docs/protocol.md there). libmxl-gpu is loaded at run time, so
// a host or an image without it, or without a GPU, runs exactly as before. The channels' outputs publish a native
// GPU copy of their video flow; a camera input whose GPU copy is on the replay's GPU is encoded from there.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace replay
{
// Whether GPU flows can run in this process: libmxl-gpu loaded, a CUDA device, its UUID and driver ordinal known.
// Checked once; `why` gets the reason when not ("no_gpu", "no_libmxl_gpu", "no_uuid", "no_ordinal").
[[nodiscard]] bool gpuFlowsAvailable(std::string* why = nullptr);
// The replay's GPU as the add-on names it: the first 4 bytes of its UUID in hex (the copies' g-<uuid8>), or empty.
[[nodiscard]] std::string gpuFlowsDevice();

// The native writer of one flow's GPU copy: a ring of slots on the replay's GPU that it fills itself, so no agent
// uploads that flow (MXL_GPU_WRITER_NATIVE).
class GpuFlowWriter
{
public:
    // Null when it cannot (`why`: the libmxl-gpu status, e.g. "MXL_GPU_ERR_LOCKED").
    static std::unique_ptr<GpuFlowWriter> create(std::string const& domainDir, std::string const& flowId, std::size_t grainSize, std::string& why);
    ~GpuFlowWriter();
    GpuFlowWriter(GpuFlowWriter const&) = delete;
    GpuFlowWriter& operator=(GpuFlowWriter const&) = delete;

    enum class Wrote
    {
        Failed,  // the slot stays unpublished; readers of that grain read the host grain
        Device,  // copied on the device from the picture the calling thread rendered
        Upload,  // uploaded from the host grain
        Skipped, // nobody reads the copy: nothing written (a heartbeat only)
    };
    // Grain `index` (`bytes` of `host`, the grain as committed on the host): from the device picture `serial` names
    // (GpuPicture::serial) when the calling thread still holds it, else uploaded; published once it is there.
    Wrote write(std::uint64_t index, std::uint8_t const* host, std::size_t bytes, std::uint64_t serial);
    // Grain `index` written by `fill(slot)` (the slot's device address, grainSize() bytes; true once it is written there and
    // the work completed), published only then: a picture made on the GPU (the MXL mosaic, deviation 91). Device on
    // success, Failed when `fill` fails (the slot stays unpublished). Does not look whether anybody reads the copy.
    Wrote writeDevice(std::uint64_t index, std::function<bool(std::uint64_t)> const& fill);
    // Whether a reader holds the copy's demand (true when the library cannot tell); heartbeats the copy when none does.
    [[nodiscard]] bool hasReaders();
    [[nodiscard]] std::uint64_t generation() const;
    [[nodiscard]] std::size_t grainSize() const { return grainSize_; }

private:
    GpuFlowWriter() = default;
    void* writer_ = nullptr; // mxlGpuWriter
    void* memory_ = nullptr; // mxlGpuCudaMemory
    std::uint64_t base_ = 0;
    std::size_t grainSize_ = 0;
};

// Whether a flow's host grains are wanted (mxl-gpu 0.2 host demand, mxlGpuHostWanted): a core MXL reader read them within
// the window (its lastReadTime), or a GPU reader that fell back to them asks for them (mxlGpuReaderWantHost). A writer
// that makes its pictures on the GPU writes the host payload only then, and commits the other host grains marked
// MXL_GRAIN_FLAG_INVALID (they still carry the index and time).
class GpuHostDemand
{
public:
    // Null when the library cannot (`why`); the writer then writes every host grain. `mxlInstance`: the writer's own.
    static std::unique_ptr<GpuHostDemand> create(void* mxlInstance, std::string const& domainDir, std::string const& flowId, std::string& why);
    ~GpuHostDemand();
    GpuHostDemand(GpuHostDemand const&) = delete;
    GpuHostDemand& operator=(GpuHostDemand const&) = delete;
    [[nodiscard]] bool wanted(std::uint64_t windowNs) const;

private:
    GpuHostDemand() = default;
    void* demand_ = nullptr; // mxlGpuHostDemand
};

// A reader of one flow's GPU copy on the replay's GPU. While it exists it holds the copy's demand, so an agent
// (mxl-gpu-agent) uploads the host flow; it connects in the background and never blocks.
class GpuFlowReader
{
public:
    // `slots`: the ring this reader needs (mxl-gpu 0.2 `{"slots": N}`; 0: the filler's own).
    static std::unique_ptr<GpuFlowReader> create(std::string const& domainDir, std::string const& flowId, std::uint32_t slots, std::string& why);
    ~GpuFlowReader();
    GpuFlowReader(GpuFlowReader const&) = delete;
    GpuFlowReader& operator=(GpuFlowReader const&) = delete;

    enum class Got
    {
        Ok,       // in its slot: `address`
        TooLate,  // its slot holds a newer grain: it left the ring
        NotYet,   // not published (yet): the timeout passed
        NotReady, // no filler, a stale heartbeat, not imported yet
    };
    struct Wait
    {
        Got got = Got::NotReady;
        std::uint64_t address = 0;
        std::uint64_t waitedNs = 0;
    };
    // Grain `index` in the copy, waiting up to `timeoutNs` for it (0: only look). Imports the memory again when a new
    // filler took over.
    Wait wait(std::uint64_t index, std::uint64_t timeoutNs);
    // After the GPU work that read the slot completed: whether it still held grain `index` (else what was read is
    // not valid).
    bool check(std::uint64_t index);
    // The newest grain the filler published, UINT64_MAX when none or not ready.
    [[nodiscard]] std::uint64_t head() const;
    // Ask the flow's writer for its host grains (mxl-gpu 0.2, mxlGpuReaderWantHost) or let go; false when the library
    // cannot (0.1) or the lock failed.
    bool wantHost(bool want);
    [[nodiscard]] bool wantsHost() const { return wantHost_; }
    [[nodiscard]] bool attached() const { return imported_ != nullptr; }
    [[nodiscard]] std::uint64_t generation() const { return generation_; }
    [[nodiscard]] std::uint64_t grainSize() const { return grainSize_; }
    // The imported ring's slots (0 before the first import).
    [[nodiscard]] std::uint32_t slots() const { return slots_; }
    // The last status that was not OK ("" none), for the logs.
    [[nodiscard]] std::string const& lastStatus() const { return lastStatus_; }
    // Imports done (the first one and one per new filler).
    [[nodiscard]] std::uint64_t imports() const { return imports_; }

private:
    GpuFlowReader() = default;
    bool attach();
    void detach();
    void* reader_ = nullptr;   // mxlGpuReader
    void* imported_ = nullptr; // mxlGpuCudaMemory
    std::uint64_t base_ = 0;
    std::uint64_t generation_ = 0;
    std::uint64_t grainSize_ = 0;
    std::uint64_t imports_ = 0;
    std::uint32_t slots_ = 0;
    bool wantHost_ = false;
    std::string lastStatus_;
};

// The ring a recorder asks for (IMPLEMENTATION_PLAN.md 83): 300 ms of grains, at least 8 (15 at 50 Hz, 18 at 59.94,
// 8 at 25), at most 64 (the protocol's limit).
[[nodiscard]] std::uint32_t recorderRingSlots(int rateNum, int rateDen);

// When a recorder asks the writer of a GPU copy for host grains (mxlGpuReaderWantHost): on the first grain it takes
// from the host, off again after `releaseAfter` grains in a row from the copy (about a second).
class HostDemandHysteresis
{
public:
    explicit HostDemandHysteresis(std::uint64_t releaseAfter) : releaseAfter_(releaseAfter) {}
    // A grain the copy could not serve: true when the demand goes on now.
    bool fellBack()
    {
        streak_ = 0;
        bool const change = !on_;
        on_ = true;
        return change;
    }
    // A grain from the copy: true when the demand goes off now.
    bool served()
    {
        if (!on_)
        {
            return false;
        }
        if (++streak_ < releaseAfter_)
        {
            return false;
        }
        on_ = false;
        streak_ = 0;
        return true;
    }
    [[nodiscard]] bool on() const { return on_; }

private:
    std::uint64_t releaseAfter_;
    std::uint64_t streak_ = 0;
    bool on_ = false;
};

// The `gpu_flow_input` fallback log of one recorded input (1.8.7-lm.35): the first grain recorded from the host
// instead of the copy starts a run and is logged once; while the run lasts its grains are summed up in one line every
// `summaryNs`; it ends — logged once, back "on" — after `onAfter` grains in a row from the copy. Before, every change
// between "on" and "fallback" was logged: ~40 lines a second on lm-ob1-replay1 while the copies came late. Pure; the
// caller logs what it says. Times are the caller's clock (mxlGetTime).
class GpuFallbackLog
{
public:
    enum class Say
    {
        Nothing,
        Start,   // the run starts: log the fallback (with its reason)
        Summary, // `grains` more from the host since the last line
        End,     // back on the copy: `runGrains` from the host in `runNs`
    };
    struct Line
    {
        Say say = Say::Nothing;
        std::uint64_t grains = 0;    // Summary, End: from the host since the last line
        std::uint64_t runGrains = 0; // Summary, End: from the host in the whole run
        std::uint64_t runNs = 0;     // Summary, End: since the run started
    };

    GpuFallbackLog(std::uint64_t onAfter, std::uint64_t summaryNs) : onAfter_(onAfter), summaryNs_(summaryNs) {}

    // A grain recorded from the host because the copy could not serve it.
    Line fallback(std::uint64_t nowNs)
    {
        streak_ = 0;
        Line line;
        if (!active_)
        {
            active_ = true;
            startNs_ = lineNs_ = nowNs;
            run_ = 1;
            pending_ = 0;
            line.say = Say::Start;
            return line;
        }
        ++run_;
        ++pending_;
        return summaryDue(nowNs);
    }
    // A grain recorded from the copy.
    Line served(std::uint64_t nowNs)
    {
        if (!active_)
        {
            return {};
        }
        if (++streak_ >= onAfter_)
        {
            Line line{Say::End, pending_, run_, nowNs - startNs_};
            reset();
            return line;
        }
        return summaryDue(nowNs);
    }
    // The input closed or went to another state: forget the run (that change is logged by itself).
    void reset()
    {
        active_ = false;
        streak_ = 0;
        run_ = 0;
        pending_ = 0;
    }
    [[nodiscard]] bool active() const { return active_; }

private:
    Line summaryDue(std::uint64_t nowNs)
    {
        if (pending_ == 0 || nowNs < lineNs_ + summaryNs_)
        {
            return {};
        }
        Line line{Say::Summary, pending_, run_, nowNs - startNs_};
        pending_ = 0;
        lineNs_ = nowNs;
        return line;
    }

    std::uint64_t onAfter_;
    std::uint64_t summaryNs_;
    bool active_ = false;
    std::uint64_t streak_ = 0;
    std::uint64_t run_ = 0;
    std::uint64_t pending_ = 0;
    std::uint64_t startNs_ = 0;
    std::uint64_t lineNs_ = 0;
};

// How many grains behind the current index a recorder reads an input (1.8.7-lm.35). From the host grain 2, as
// before. From the flow's GPU copy 3: an SDI input (mxl-decklink since 1.0.8-lm.7) stamps a frame with its start, so
// the frame is complete up to one period after its grain's end, and the copy (mxl-gpu-agent, after the host commit,
// the uploads of inputs whose frames come at the same instant queued behind one another) follows a few ms later:
// on lm-ob1-replay1 (8 SDI inputs, GTX 1080 Ti) 4–29 ms after the grain's end, depending on the inputs' phase against
// the TAI grid, against the 20 ms (+ the 2 ms wait) of 2 grains at 50p: 10–25 % of the grains from the host, for
// ~40 minutes of every hour.
constexpr std::uint64_t recordBehindGrains(bool fromGpuCopy)
{
    return fromGpuCopy ? 3 : 2;
}

// Consecutive grains a recorder could not record (gaps), logged once per run of them: `add` per gap, `flush` when a
// grain is recorded again (or the input closes). Pure; the caller logs what `flush` returns.
class GapRun
{
public:
    struct Run
    {
        std::uint64_t first = 0;
        std::uint64_t last = 0;
        std::uint64_t grains = 0;
        std::string reason;
    };
    // Grains [first, first + count) not recorded for `reason` ("ring": gone from the copy and from RAM, "invalid":
    // the host grain marked invalid and no copy of it, "missing": in neither, "history": gone from RAM on the host
    // path). A run of another reason, or not contiguous, is handed back.
    std::optional<Run> add(std::uint64_t first, std::uint64_t count, std::string const& reason)
    {
        std::optional<Run> done;
        if (run_.grains != 0 && (run_.reason != reason || run_.last + 1 != first))
        {
            done = run_;
            run_ = {};
        }
        if (run_.grains == 0)
        {
            run_.first = first;
            run_.reason = reason;
        }
        run_.last = first + count - 1;
        run_.grains += count;
        return done;
    }
    std::optional<Run> flush()
    {
        if (run_.grains == 0)
        {
            return std::nullopt;
        }
        auto done = run_;
        run_ = {};
        return done;
    }

private:
    Run run_;
};

// What the status JSON shows as "gpu_flows" (SPECIFICATION.md §10): the process's state, and per channel output and
// per camera input their state and counters. Thread-safe; one per process.
class GpuFlowsStatus
{
public:
    struct Output
    {
        std::string state = "off"; // off, on, failed
        std::string reason;
        std::string flow;
        std::uint64_t generation = 0;
        std::uint64_t device = 0;  // grains copied on the device
        std::uint64_t upload = 0;  // grains uploaded from the host grain
        std::uint64_t skipped = 0; // grains while nobody read the copy
        std::uint64_t failed = 0;
    };
    struct Input
    {
        std::string state = "off"; // off, host (not eligible: reason), waiting (no copy yet), on (imported), fallback
        std::string reason;
        std::string flow;
        std::uint64_t generation = 0;
        std::uint32_t slots = 0;     // the imported ring's slots
        std::uint32_t wanted = 0;    // the ring asked for
        bool wantHost = false;       // asks the writer for host grains (mxlGpuReaderWantHost)
        std::uint64_t copy = 0;      // grains recorded from the GPU copy
        std::uint64_t host = 0;      // grains recorded from the host grain (the copy could not serve them)
        std::uint64_t gaps = 0;      // grains recorded from neither (left the ring and RAM, or invalid in RAM without a copy)
        std::uint64_t overwritten = 0; // copied out of the slot, found overwritten after (then host or gap; no encode lost)
        std::uint64_t waits = 0;     // waits for the copy of the newest grain that took over 0.1 ms
        double waitMs = 0;           // their time
        std::uint64_t reencodes = 0; // encodes thrown away (an encode failed and the grain was encoded again)
        std::uint64_t imports = 0;
        std::uint64_t behindMax = 0; // the most grains the input was behind the newest due
    };
    void setProcess(std::string state, std::string reason, std::string device);
    // Sets the state (and reason, flow, generation) and returns the previous state, so callers log changes once.
    std::string setOutput(int channel, std::string const& state, std::string const& reason, std::string const& flow, std::uint64_t generation);
    void countOutput(int channel, GpuFlowWriter::Wrote wrote);
    std::string setInput(int camera, std::string const& state, std::string const& reason, std::string const& flow, std::uint64_t generation,
        std::uint64_t imports);
    enum class Source
    {
        Copy,
        Host,
        Gap,
        Overwritten,
        Reencode,
    };
    void countInput(int camera, Source source, std::uint64_t grains = 1);
    void countWait(int camera, double ms);
    void setInputRing(int camera, std::uint32_t slots, std::uint32_t wanted, bool wantHost, std::uint64_t behind);
    [[nodiscard]] Output output(int channel) const;
    [[nodiscard]] Input input(int camera) const;
    [[nodiscard]] std::string json() const;
    // The same without the counters (states, rings, host demand): what instance sync shows, changing only with a state.
    [[nodiscard]] std::string stateJson() const;
    void reset();

private:
    [[nodiscard]] std::string render(bool counters) const;
    mutable std::mutex mutex_;
    std::string state_ = "off";
    std::string reason_;
    std::string device_;
    std::map<int, Output> outputs_;
    std::map<int, Input> inputs_;
};
GpuFlowsStatus& gpuFlowsStatus();

// The GPU's recording budget (IMPLEMENTATION_PLAN.md 83), measured at start (gpuEncodeBenchmark) when cameras record
// on the GPU, with REPLAY_GPU_FLOWS on or off.
struct RecordCapacity
{
    std::string state = "unknown"; // unknown (not measured), ok, tight (over 70 % of it), over (more than it)
    double msPerGrain = 0;         // one grain's unpack and encode, alone on the GPU
    double grainsPerSecond = 0;    // what `threads` threads encoding at once sustain
    int threads = 0;
    double cameras = 0;    // grainsPerSecond at the house rate: cameras at one phase the GPU records
    double needed = 0;     // grains per second the recorded cameras (and their phases) need
    double fps = 0;        // the house rate
};
// The state for a measured figure: ok up to 70 % of it (playout, interpolation and previews share the GPU), tight
// up to it, over above.
[[nodiscard]] std::string recordCapacityState(double needed, double grainsPerSecond);
void setRecordCapacity(RecordCapacity const& capacity);
[[nodiscard]] RecordCapacity recordCapacity();
[[nodiscard]] std::string recordCapacityJson(RecordCapacity const& capacity);
} // namespace replay
