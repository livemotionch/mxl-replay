// GPU flows (REPLAY_GPU_FLOWS, IMPLEMENTATION_PLAN.md 81): libmxl-gpu loaded at run time.
#include "mxl/gpu_flows.hpp"

#include "flow/cuda_flow.hpp"
#include "util/logging.hpp"

#include <mxl-gpu/gpu.h>

#include <dlfcn.h>
#include <unistd.h>

#include <cstdio>
#include <sstream>
#include <type_traits>

namespace replay
{
namespace
{
// libmxl-gpu's functions the replay uses (the 0.1 C API, include/mxl-gpu/gpu.h).
struct Api
{
#define REPLAY_MXL_GPU_FN(name) decltype(&::name) name = nullptr;
    REPLAY_MXL_GPU_FN(mxlGpuStatusName)
    REPLAY_MXL_GPU_FN(mxlGpuCreateReader)
    REPLAY_MXL_GPU_FN(mxlGpuReaderGetMemory)
    REPLAY_MXL_GPU_FN(mxlGpuReaderWaitGrain)
    REPLAY_MXL_GPU_FN(mxlGpuReaderCheckGrain)
    REPLAY_MXL_GPU_FN(mxlGpuReleaseReader)
    REPLAY_MXL_GPU_FN(mxlGpuCreateWriter)
    REPLAY_MXL_GPU_FN(mxlGpuWriterBeginGrain)
    REPLAY_MXL_GPU_FN(mxlGpuWriterCommitGrain)
    REPLAY_MXL_GPU_FN(mxlGpuWriterHeartbeat)
    REPLAY_MXL_GPU_FN(mxlGpuWriterHasReaders)
    REPLAY_MXL_GPU_FN(mxlGpuWriterGeneration)
    REPLAY_MXL_GPU_FN(mxlGpuReleaseWriter)
    REPLAY_MXL_GPU_FN(mxlGpuCudaOrdinal)
    REPLAY_MXL_GPU_FN(mxlGpuCudaAllocate)
    REPLAY_MXL_GPU_FN(mxlGpuCudaImport)
    REPLAY_MXL_GPU_FN(mxlGpuCudaFree)
#undef REPLAY_MXL_GPU_FN
    bool loaded = false;
};

Api const& api()
{
    static Api const value = [] {
        Api a;
        void* lib = dlopen("libmxl-gpu.so.0", RTLD_NOW | RTLD_LOCAL);
        if (lib == nullptr)
        {
            return a;
        }
        bool ok = true;
        auto bind = [&](auto& fn, char const* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name));
            ok = ok && fn != nullptr;
        };
#define REPLAY_MXL_GPU_BIND(name) bind(a.name, #name);
        REPLAY_MXL_GPU_BIND(mxlGpuStatusName)
        REPLAY_MXL_GPU_BIND(mxlGpuCreateReader)
        REPLAY_MXL_GPU_BIND(mxlGpuReaderGetMemory)
        REPLAY_MXL_GPU_BIND(mxlGpuReaderWaitGrain)
        REPLAY_MXL_GPU_BIND(mxlGpuReaderCheckGrain)
        REPLAY_MXL_GPU_BIND(mxlGpuReleaseReader)
        REPLAY_MXL_GPU_BIND(mxlGpuCreateWriter)
        REPLAY_MXL_GPU_BIND(mxlGpuWriterBeginGrain)
        REPLAY_MXL_GPU_BIND(mxlGpuWriterCommitGrain)
        REPLAY_MXL_GPU_BIND(mxlGpuWriterHeartbeat)
        REPLAY_MXL_GPU_BIND(mxlGpuWriterHasReaders)
        REPLAY_MXL_GPU_BIND(mxlGpuWriterGeneration)
        REPLAY_MXL_GPU_BIND(mxlGpuReleaseWriter)
        REPLAY_MXL_GPU_BIND(mxlGpuCudaOrdinal)
        REPLAY_MXL_GPU_BIND(mxlGpuCudaAllocate)
        REPLAY_MXL_GPU_BIND(mxlGpuCudaImport)
        REPLAY_MXL_GPU_BIND(mxlGpuCudaFree)
#undef REPLAY_MXL_GPU_BIND
        a.loaded = ok;
        return a;
    }();
    return value;
}

std::string statusName(mxlGpuStatus status)
{
    auto const& a = api();
    char const* name = a.loaded ? a.mxlGpuStatusName(status) : nullptr;
    return name != nullptr ? name : "MXL_GPU_" + std::to_string(static_cast<int>(status));
}

struct Device
{
    bool ok = false;
    std::string why;
    std::uint8_t uuid[16] = {};
    int ordinal = 0;
    std::string name;
};

Device const& device()
{
    static Device const value = [] {
        Device d;
        if (!cudaFlowAvailable())
        {
            d.why = "no_gpu";
            return d;
        }
        if (!api().loaded)
        {
            d.why = "no_libmxl_gpu";
            return d;
        }
        // Also makes the runtime's primary context current on this thread, which libmxl-gpu's CUDA helpers use.
        if (!gpuDeviceUuid(d.uuid))
        {
            d.why = "no_uuid";
            return d;
        }
        if (api().mxlGpuCudaOrdinal(d.uuid, &d.ordinal) != MXL_GPU_OK)
        {
            d.why = "no_ordinal";
            return d;
        }
        char hex[9];
        std::snprintf(hex, sizeof(hex), "%02x%02x%02x%02x", d.uuid[0], d.uuid[1], d.uuid[2], d.uuid[3]);
        d.name = hex;
        d.ok = true;
        return d;
    }();
    return value;
}

std::string quoted(std::string const& text)
{
    return "\"" + jsonEscape(text) + "\"";
}
} // namespace

bool gpuFlowsAvailable(std::string* why)
{
    auto const& d = device();
    if (why != nullptr)
    {
        *why = d.why;
    }
    return d.ok;
}

std::string gpuFlowsDevice()
{
    return device().name;
}

// ---- writer ----------------------------------------------------------------------------------------------------

std::unique_ptr<GpuFlowWriter> GpuFlowWriter::create(std::string const& domainDir, std::string const& flowId, std::size_t grainSize, std::string& why)
{
    if (!gpuFlowsAvailable(&why))
    {
        return nullptr;
    }
    auto const& a = api();
    // The CUDA helpers work in the context current on the calling thread: the runtime's primary context.
    if (gpuContext() == nullptr)
    {
        why = "no_context";
        return nullptr;
    }
    std::unique_ptr<GpuFlowWriter> writer(new GpuFlowWriter);
    writer->grainSize_ = grainSize;
    mxlGpuWriterConfig config{};
    mxlGpuCudaMemory memory = nullptr;
    auto status = a.mxlGpuCudaAllocate(device().ordinal, grainSize, 8, &config, &writer->base_, &memory);
    if (status != MXL_GPU_OK)
    {
        why = statusName(status);
        return nullptr;
    }
    writer->memory_ = memory;
    config.flags = MXL_GPU_WRITER_NATIVE;
    mxlGpuWriter handle = nullptr;
    // An agent that fills the copy (a reader wanted it before this writer started) lets go within its poll interval.
    status = a.mxlGpuCreateWriter(domainDir.c_str(), flowId.c_str(), &config, 2'000'000'000ull, &handle);
    ::close(config.fd);
    if (status != MXL_GPU_OK)
    {
        why = statusName(status);
        return nullptr; // the destructor frees the memory
    }
    writer->writer_ = handle;
    return writer;
}

GpuFlowWriter::~GpuFlowWriter()
{
    auto const& a = api();
    if (writer_ != nullptr)
    {
        a.mxlGpuReleaseWriter(static_cast<mxlGpuWriter>(writer_));
    }
    // Readers that imported the memory keep it until they free their import.
    if (memory_ != nullptr)
    {
        a.mxlGpuCudaFree(static_cast<mxlGpuCudaMemory>(memory_));
    }
}

GpuFlowWriter::Wrote GpuFlowWriter::write(std::uint64_t index, std::uint8_t const* host, std::size_t bytes, std::uint64_t serial)
{
    auto const& a = api();
    auto* handle = static_cast<mxlGpuWriter>(writer_);
    bool readers = true;
    if (a.mxlGpuWriterHasReaders(handle, &readers) == MXL_GPU_OK && !readers)
    {
        a.mxlGpuWriterHeartbeat(handle);
        return Wrote::Skipped;
    }
    if (bytes != grainSize_)
    {
        return Wrote::Failed;
    }
    std::uint64_t offset = 0;
    if (a.mxlGpuWriterBeginGrain(handle, index, &offset) != MXL_GPU_OK)
    {
        return Wrote::Failed;
    }
    // Returns once the slot is written (the stream synchronised): only then is it published.
    int const how = gpuWriteDeviceGrain(base_ + offset, host, bytes, serial);
    if (how == 0)
    {
        // The slot stays marked as being written: a reader of this grain reads the host grain.
        return Wrote::Failed;
    }
    if (a.mxlGpuWriterCommitGrain(handle, index) != MXL_GPU_OK)
    {
        return Wrote::Failed;
    }
    return how == 1 ? Wrote::Device : Wrote::Upload;
}

std::uint64_t GpuFlowWriter::generation() const
{
    return writer_ != nullptr ? api().mxlGpuWriterGeneration(static_cast<mxlGpuWriter>(writer_)) : 0;
}

// ---- reader ----------------------------------------------------------------------------------------------------

std::unique_ptr<GpuFlowReader> GpuFlowReader::create(std::string const& domainDir, std::string const& flowId, std::string& why)
{
    if (!gpuFlowsAvailable(&why))
    {
        return nullptr;
    }
    mxlGpuReader handle = nullptr;
    auto const status = api().mxlGpuCreateReader(domainDir.c_str(), flowId.c_str(), device().uuid, nullptr, &handle);
    if (status != MXL_GPU_OK)
    {
        why = statusName(status);
        return nullptr;
    }
    std::unique_ptr<GpuFlowReader> reader(new GpuFlowReader);
    reader->reader_ = handle;
    return reader;
}

GpuFlowReader::~GpuFlowReader()
{
    detach();
    if (reader_ != nullptr)
    {
        api().mxlGpuReleaseReader(static_cast<mxlGpuReader>(reader_));
    }
}

void GpuFlowReader::detach()
{
    if (imported_ != nullptr)
    {
        // Every read of it on this thread is done (each encode returns when its work is).
        api().mxlGpuCudaFree(static_cast<mxlGpuCudaMemory>(imported_));
    }
    imported_ = nullptr;
    base_ = 0;
}

bool GpuFlowReader::attach()
{
    auto const& a = api();
    mxlGpuMemory memory{};
    auto status = a.mxlGpuReaderGetMemory(static_cast<mxlGpuReader>(reader_), &memory);
    if (status != MXL_GPU_OK)
    {
        lastStatus_ = statusName(status);
        return false;
    }
    if (gpuContext() == nullptr)
    {
        ::close(memory.fd);
        lastStatus_ = "no_context";
        return false;
    }
    mxlGpuCudaMemory imported = nullptr;
    std::uint64_t base = 0;
    status = a.mxlGpuCudaImport(device().ordinal, &memory, &base, &imported);
    if (status != MXL_GPU_OK)
    {
        if (memory.fd >= 0)
        {
            ::close(memory.fd);
        }
        lastStatus_ = statusName(status);
        return false;
    }
    imported_ = imported;
    base_ = base;
    generation_ = memory.generation;
    grainSize_ = memory.grainSize;
    ++imports_;
    return true;
}

std::uint64_t GpuFlowReader::wait(std::uint64_t index, std::uint64_t timeoutNs)
{
    auto const& a = api();
    auto* handle = static_cast<mxlGpuReader>(reader_);
    // Twice at most: a new filler (STALE) is imported once and asked again.
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        if (imported_ == nullptr && !attach())
        {
            return 0;
        }
        std::uint64_t offset = 0;
        auto const status = a.mxlGpuReaderWaitGrain(handle, generation_, index, timeoutNs, &offset, nullptr);
        if (status == MXL_GPU_OK)
        {
            return base_ + offset;
        }
        lastStatus_ = statusName(status);
        if (status != MXL_GPU_ERR_STALE)
        {
            return 0;
        }
        detach();
    }
    return 0;
}

bool GpuFlowReader::check(std::uint64_t index)
{
    if (imported_ == nullptr)
    {
        return false;
    }
    auto const status = api().mxlGpuReaderCheckGrain(static_cast<mxlGpuReader>(reader_), generation_, index);
    if (status == MXL_GPU_OK)
    {
        return true;
    }
    lastStatus_ = statusName(status);
    if (status == MXL_GPU_ERR_STALE)
    {
        detach();
    }
    return false;
}

// ---- status ----------------------------------------------------------------------------------------------------

GpuFlowsStatus& gpuFlowsStatus()
{
    static GpuFlowsStatus value;
    return value;
}

void GpuFlowsStatus::setProcess(std::string state, std::string reason, std::string device)
{
    std::lock_guard lock{mutex_};
    state_ = std::move(state);
    reason_ = std::move(reason);
    device_ = std::move(device);
}

std::string GpuFlowsStatus::setOutput(int channel, std::string const& state, std::string const& reason, std::string const& flow, std::uint64_t generation)
{
    std::lock_guard lock{mutex_};
    auto& out = outputs_[channel];
    auto previous = out.state;
    out.state = state;
    out.reason = reason;
    out.flow = flow;
    out.generation = generation;
    return previous;
}

void GpuFlowsStatus::countOutput(int channel, GpuFlowWriter::Wrote wrote)
{
    std::lock_guard lock{mutex_};
    auto& out = outputs_[channel];
    switch (wrote)
    {
    case GpuFlowWriter::Wrote::Device:
        ++out.device;
        break;
    case GpuFlowWriter::Wrote::Upload:
        ++out.upload;
        break;
    case GpuFlowWriter::Wrote::Skipped:
        ++out.skipped;
        break;
    case GpuFlowWriter::Wrote::Failed:
        ++out.failed;
        break;
    }
}

std::string GpuFlowsStatus::setInput(int camera, std::string const& state, std::string const& reason, std::string const& flow, std::uint64_t generation,
    std::uint64_t imports)
{
    std::lock_guard lock{mutex_};
    auto& in = inputs_[camera];
    auto previous = in.state;
    in.state = state;
    in.reason = reason;
    in.flow = flow;
    in.generation = generation;
    in.imports = imports;
    return previous;
}

void GpuFlowsStatus::countInput(int camera, Source source)
{
    std::lock_guard lock{mutex_};
    auto& in = inputs_[camera];
    (source == Source::Gpu ? in.gpu : source == Source::Host ? in.host : in.fallback) += 1;
}

GpuFlowsStatus::Output GpuFlowsStatus::output(int channel) const
{
    std::lock_guard lock{mutex_};
    auto const it = outputs_.find(channel);
    return it != outputs_.end() ? it->second : Output{};
}

GpuFlowsStatus::Input GpuFlowsStatus::input(int camera) const
{
    std::lock_guard lock{mutex_};
    auto const it = inputs_.find(camera);
    return it != inputs_.end() ? it->second : Input{};
}

std::string GpuFlowsStatus::json() const
{
    std::lock_guard lock{mutex_};
    std::ostringstream out;
    out << "{\"state\":" << quoted(state_) << ",\"reason\":" << quoted(reason_) << ",\"device\":" << quoted(device_) << ",\"outputs\":[";
    bool first = true;
    for (auto const& [channel, o] : outputs_)
    {
        out << (first ? "" : ",") << "{\"channel\":" << channel << ",\"state\":" << quoted(o.state) << ",\"reason\":" << quoted(o.reason)
            << ",\"flow\":" << quoted(o.flow) << ",\"generation\":" << o.generation << ",\"device\":" << o.device << ",\"upload\":" << o.upload
            << ",\"skipped\":" << o.skipped << ",\"failed\":" << o.failed << '}';
        first = false;
    }
    out << "],\"inputs\":[";
    first = true;
    for (auto const& [camera, i] : inputs_)
    {
        out << (first ? "" : ",") << "{\"camera\":" << camera << ",\"state\":" << quoted(i.state) << ",\"reason\":" << quoted(i.reason)
            << ",\"flow\":" << quoted(i.flow) << ",\"generation\":" << i.generation << ",\"imports\":" << i.imports << ",\"gpu\":" << i.gpu
            << ",\"host\":" << i.host << ",\"fallback\":" << i.fallback << '}';
        first = false;
    }
    out << "]}";
    return out.str();
}

void GpuFlowsStatus::reset()
{
    std::lock_guard lock{mutex_};
    state_ = "off";
    reason_.clear();
    device_.clear();
    outputs_.clear();
    inputs_.clear();
}
} // namespace replay
