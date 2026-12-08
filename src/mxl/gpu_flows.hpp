#pragma once

// GPU flows (REPLAY_GPU_FLOWS, IMPLEMENTATION_PLAN.md 81): GPU copies of MXL flows through Livemotion's mxl-gpu
// add-on (https://github.com/livemotionch/mxl-gpu, docs/protocol.md there). libmxl-gpu is loaded at run time, so
// a host or an image without it, or without a GPU, runs exactly as before. The channels' outputs publish a native
// GPU copy of their video flow; a camera input whose GPU copy is on the replay's GPU is encoded from there.

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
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
    [[nodiscard]] std::uint64_t generation() const;
    [[nodiscard]] std::size_t grainSize() const { return grainSize_; }

private:
    GpuFlowWriter() = default;
    void* writer_ = nullptr; // mxlGpuWriter
    void* memory_ = nullptr; // mxlGpuCudaMemory
    std::uint64_t base_ = 0;
    std::size_t grainSize_ = 0;
};

// A reader of one flow's GPU copy on the replay's GPU. While it exists it holds the copy's demand, so an agent
// (mxl-gpu-agent) uploads the host flow; it connects in the background and never blocks.
class GpuFlowReader
{
public:
    static std::unique_ptr<GpuFlowReader> create(std::string const& domainDir, std::string const& flowId, std::string& why);
    ~GpuFlowReader();
    GpuFlowReader(GpuFlowReader const&) = delete;
    GpuFlowReader& operator=(GpuFlowReader const&) = delete;

    // The device address of grain `index` in the copy, waiting up to `timeoutNs` for it; 0 when it is not there (no
    // filler, not imported yet, too late, timeout): read the host grain then. Imports the memory again when a new
    // filler took over.
    std::uint64_t wait(std::uint64_t index, std::uint64_t timeoutNs);
    // After the GPU work that read the slot completed: whether it still held grain `index` (else what was read is
    // not valid).
    bool check(std::uint64_t index);
    [[nodiscard]] bool attached() const { return imported_ != nullptr; }
    [[nodiscard]] std::uint64_t generation() const { return generation_; }
    [[nodiscard]] std::uint64_t grainSize() const { return grainSize_; }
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
    std::string lastStatus_;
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
        std::string state = "off"; // off, host (not eligible: reason), waiting (no copy yet), on (imported)
        std::string reason;
        std::string flow;
        std::uint64_t generation = 0;
        std::uint64_t gpu = 0;      // grains encoded from the GPU copy
        std::uint64_t host = 0;     // grains encoded from the host grain (no copy of that grain)
        std::uint64_t fallback = 0; // encoded from the copy, found overwritten after, encoded again from the host
        std::uint64_t imports = 0;
    };
    void setProcess(std::string state, std::string reason, std::string device);
    // Sets the state (and reason, flow, generation) and returns the previous state, so callers log changes once.
    std::string setOutput(int channel, std::string const& state, std::string const& reason, std::string const& flow, std::uint64_t generation);
    void countOutput(int channel, GpuFlowWriter::Wrote wrote);
    std::string setInput(int camera, std::string const& state, std::string const& reason, std::string const& flow, std::uint64_t generation,
        std::uint64_t imports);
    enum class Source
    {
        Gpu,
        Host,
        Fallback
    };
    void countInput(int camera, Source source);
    [[nodiscard]] Output output(int channel) const;
    [[nodiscard]] Input input(int camera) const;
    [[nodiscard]] std::string json() const;
    void reset();

private:
    mutable std::mutex mutex_;
    std::string state_ = "off";
    std::string reason_;
    std::string device_;
    std::map<int, Output> outputs_;
    std::map<int, Input> inputs_;
};
GpuFlowsStatus& gpuFlowsStatus();
} // namespace replay
