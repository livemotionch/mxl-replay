// GPU flows (REPLAY_GPU_FLOWS, IMPLEMENTATION_PLAN.md 81): libmxl-gpu loaded at run time.
#include "mxl/gpu_flows.hpp"

#include "flow/cuda_flow.hpp"
#include "util/logging.hpp"

#include <mxl-gpu/gpu.h>

#include <dlfcn.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <algorithm>
#include <cstdio>
#include <sstream>
#include <type_traits>

namespace replay
{
namespace
{
// libmxl-gpu's functions the replay uses (the C API, include/mxl-gpu/gpu.h): those of 0.1 are required, those of 0.2
// (mxlGpuReaderWantHost, the host demand) optional, so a 0.1 library still runs (without host demand).
struct Api
{
#define REPLAY_MXL_GPU_FN(name) decltype(&::name) name = nullptr;
    REPLAY_MXL_GPU_FN(mxlGpuStatusName)
    REPLAY_MXL_GPU_FN(mxlGpuCreateReader)
    REPLAY_MXL_GPU_FN(mxlGpuReaderGetMemory)
    REPLAY_MXL_GPU_FN(mxlGpuReaderWaitGrain)
    REPLAY_MXL_GPU_FN(mxlGpuReaderCheckGrain)
    REPLAY_MXL_GPU_FN(mxlGpuReaderGetHead)
    REPLAY_MXL_GPU_FN(mxlGpuReaderWantHost)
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
    REPLAY_MXL_GPU_FN(mxlGpuCreateHostDemandEx)
    REPLAY_MXL_GPU_FN(mxlGpuHostWanted)
    REPLAY_MXL_GPU_FN(mxlGpuReleaseHostDemand)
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
        REPLAY_MXL_GPU_BIND(mxlGpuReaderGetHead)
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
        // 0.2: optional.
        a.mxlGpuReaderWantHost = reinterpret_cast<decltype(a.mxlGpuReaderWantHost)>(dlsym(lib, "mxlGpuReaderWantHost"));
        a.mxlGpuCreateHostDemandEx = reinterpret_cast<decltype(a.mxlGpuCreateHostDemandEx)>(dlsym(lib, "mxlGpuCreateHostDemandEx"));
        a.mxlGpuHostWanted = reinterpret_cast<decltype(a.mxlGpuHostWanted)>(dlsym(lib, "mxlGpuHostWanted"));
        a.mxlGpuReleaseHostDemand = reinterpret_cast<decltype(a.mxlGpuReleaseHostDemand)>(dlsym(lib, "mxlGpuReleaseHostDemand"));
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

GpuFlowWriter::Wrote GpuFlowWriter::writeDevice(std::uint64_t index, std::function<bool(std::uint64_t)> const& fill)
{
    auto const& a = api();
    auto* handle = static_cast<mxlGpuWriter>(writer_);
    std::uint64_t offset = 0;
    if (a.mxlGpuWriterBeginGrain(handle, index, &offset) != MXL_GPU_OK)
    {
        return Wrote::Failed;
    }
    // `fill` returns once the slot is written: only then is it published.
    if (!fill(base_ + offset))
    {
        return Wrote::Failed;
    }
    return a.mxlGpuWriterCommitGrain(handle, index) == MXL_GPU_OK ? Wrote::Device : Wrote::Failed;
}

bool GpuFlowWriter::hasReaders()
{
    auto const& a = api();
    auto* handle = static_cast<mxlGpuWriter>(writer_);
    bool readers = true;
    if (a.mxlGpuWriterHasReaders(handle, &readers) == MXL_GPU_OK && !readers)
    {
        a.mxlGpuWriterHeartbeat(handle);
        return false;
    }
    return true;
}

std::unique_ptr<GpuHostDemand> GpuHostDemand::create(void* mxlInstance, std::string const& domainDir, std::string const& flowId, std::string& why)
{
    auto const& a = api();
    if (!a.loaded || a.mxlGpuCreateHostDemandEx == nullptr || a.mxlGpuHostWanted == nullptr || a.mxlGpuReleaseHostDemand == nullptr)
    {
        why = a.loaded ? "no_host_demand" : "no_libmxl_gpu";
        return nullptr;
    }
    mxlGpuHostDemand handle = nullptr;
    auto const status = a.mxlGpuCreateHostDemandEx(mxlInstance, domainDir.c_str(), flowId.c_str(), &handle);
    if (status != MXL_GPU_OK || handle == nullptr)
    {
        why = statusName(status);
        return nullptr;
    }
    std::unique_ptr<GpuHostDemand> demand(new GpuHostDemand);
    demand->demand_ = handle;
    return demand;
}

GpuHostDemand::~GpuHostDemand()
{
    if (demand_ != nullptr)
    {
        api().mxlGpuReleaseHostDemand(static_cast<mxlGpuHostDemand>(demand_));
    }
}

bool GpuHostDemand::wanted(std::uint64_t windowNs) const
{
    return api().mxlGpuHostWanted(static_cast<mxlGpuHostDemand>(demand_), windowNs);
}

std::uint64_t GpuFlowWriter::generation() const
{
    return writer_ != nullptr ? api().mxlGpuWriterGeneration(static_cast<mxlGpuWriter>(writer_)) : 0;
}

// ---- reader ----------------------------------------------------------------------------------------------------

std::unique_ptr<GpuFlowReader> GpuFlowReader::create(std::string const& domainDir, std::string const& flowId, std::uint32_t slots, std::string& why)
{
    if (!gpuFlowsAvailable(&why))
    {
        return nullptr;
    }
    mxlGpuReader handle = nullptr;
    // A 0.1 library ignores the request (its fillers keep their ring).
    auto const options = slots > 0 ? "{\"slots\": " + std::to_string(slots) + "}" : std::string{};
    auto const status =
        api().mxlGpuCreateReader(domainDir.c_str(), flowId.c_str(), device().uuid, options.empty() ? nullptr : options.c_str(), &handle);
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
    slots_ = memory.slotCount;
    ++imports_;
    return true;
}

GpuFlowReader::Wait GpuFlowReader::wait(std::uint64_t index, std::uint64_t timeoutNs)
{
    auto const& a = api();
    auto* handle = static_cast<mxlGpuReader>(reader_);
    Wait out;
    auto const start = std::chrono::steady_clock::now();
    // Twice at most: a new filler (STALE) is imported once and asked again.
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        if (imported_ == nullptr && !attach())
        {
            break;
        }
        std::uint64_t offset = 0;
        auto const status = a.mxlGpuReaderWaitGrain(handle, generation_, index, timeoutNs, &offset, nullptr);
        if (status == MXL_GPU_OK)
        {
            out.got = Got::Ok;
            out.address = base_ + offset;
            break;
        }
        lastStatus_ = statusName(status);
        if (status == MXL_GPU_ERR_TOO_LATE)
        {
            out.got = Got::TooLate;
            break;
        }
        if (status == MXL_GPU_ERR_TIMEOUT)
        {
            out.got = Got::NotYet;
            break;
        }
        if (status != MXL_GPU_ERR_STALE)
        {
            break;
        }
        detach();
    }
    out.waitedNs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    return out;
}

std::uint64_t GpuFlowReader::head() const
{
    std::uint64_t value = UINT64_MAX;
    if (reader_ == nullptr || api().mxlGpuReaderGetHead(static_cast<mxlGpuReader>(reader_), &value) != MXL_GPU_OK)
    {
        return UINT64_MAX;
    }
    return value;
}

bool GpuFlowReader::wantHost(bool want)
{
    auto const& a = api();
    if (want == wantHost_)
    {
        return true;
    }
    if (a.mxlGpuReaderWantHost == nullptr || a.mxlGpuReaderWantHost(static_cast<mxlGpuReader>(reader_), want) != MXL_GPU_OK)
    {
        return false;
    }
    wantHost_ = want;
    return true;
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
    if (in.flow != flow)
    {
        // Another flow on this camera: its counters start again.
        auto const keep = in.state;
        in = Input{};
        in.state = keep;
    }
    in.state = state;
    in.reason = reason;
    in.flow = flow;
    in.generation = generation;
    in.imports = imports;
    return previous;
}

void GpuFlowsStatus::countInput(int camera, Source source, std::uint64_t grains)
{
    std::lock_guard lock{mutex_};
    auto& in = inputs_[camera];
    switch (source)
    {
    case Source::Copy:
        in.copy += grains;
        break;
    case Source::Host:
        in.host += grains;
        break;
    case Source::Gap:
        in.gaps += grains;
        break;
    case Source::Overwritten:
        in.overwritten += grains;
        break;
    case Source::Reencode:
        in.reencodes += grains;
        break;
    }
}

void GpuFlowsStatus::countWait(int camera, double ms)
{
    std::lock_guard lock{mutex_};
    auto& in = inputs_[camera];
    ++in.waits;
    in.waitMs += ms;
}

void GpuFlowsStatus::setInputRing(int camera, std::uint32_t slots, std::uint32_t wanted, bool wantHost, std::uint64_t behind)
{
    std::lock_guard lock{mutex_};
    auto& in = inputs_[camera];
    in.slots = slots;
    in.wanted = wanted;
    in.wantHost = wantHost;
    in.behindMax = std::max(in.behindMax, behind);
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

namespace
{
std::string fixed(double value, int decimals)
{
    if (!std::isfinite(value))
    {
        value = 0;
    }
    char text[48];
    std::snprintf(text, sizeof(text), "%.*f", decimals, value);
    return text;
}
} // namespace

std::string GpuFlowsStatus::json() const
{
    return render(true);
}

std::string GpuFlowsStatus::stateJson() const
{
    return render(false);
}

std::string GpuFlowsStatus::render(bool counters) const
{
    std::lock_guard lock{mutex_};
    std::ostringstream out;
    out << "{\"state\":" << quoted(state_) << ",\"reason\":" << quoted(reason_) << ",\"device\":" << quoted(device_) << ",\"outputs\":[";
    bool first = true;
    for (auto const& [channel, o] : outputs_)
    {
        out << (first ? "" : ",") << "{\"channel\":" << channel << ",\"state\":" << quoted(o.state) << ",\"reason\":" << quoted(o.reason)
            << ",\"flow\":" << quoted(o.flow) << ",\"generation\":" << o.generation;
        if (counters)
        {
            out << ",\"device\":" << o.device << ",\"upload\":" << o.upload << ",\"skipped\":" << o.skipped << ",\"failed\":" << o.failed;
        }
        out << '}';
        first = false;
    }
    out << "],\"inputs\":[";
    first = true;
    for (auto const& [camera, i] : inputs_)
    {
        out << (first ? "" : ",") << "{\"camera\":" << camera << ",\"state\":" << quoted(i.state) << ",\"reason\":" << quoted(i.reason)
            << ",\"flow\":" << quoted(i.flow) << ",\"generation\":" << i.generation << ",\"slots\":" << i.slots << ",\"wanted_slots\":" << i.wanted
            << ",\"want_host\":" << (i.wantHost ? "true" : "false");
        if (counters)
        {
            out << ",\"imports\":" << i.imports << ",\"copy\":" << i.copy << ",\"host\":" << i.host << ",\"gaps\":" << i.gaps
                << ",\"overwritten\":" << i.overwritten << ",\"waits\":" << i.waits << ",\"wait_ms\":" << fixed(i.waitMs, 3)
                << ",\"reencodes\":" << i.reencodes << ",\"behind_max\":" << i.behindMax;
        }
        out << '}';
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

// ---- recording ---------------------------------------------------------------------------------------------------

std::uint32_t recorderRingSlots(int rateNum, int rateDen)
{
    if (rateNum <= 0 || rateDen <= 0)
    {
        return 15;
    }
    auto const grains = static_cast<std::uint32_t>(std::ceil(0.3 * static_cast<double>(rateNum) / static_cast<double>(rateDen) - 1e-9));
    return std::clamp<std::uint32_t>(grains, 8, 64);
}

namespace
{
std::mutex capacityMutex;
RecordCapacity capacityValue;
} // namespace

std::string recordCapacityState(double needed, double grainsPerSecond)
{
    if (grainsPerSecond <= 0)
    {
        return "unknown";
    }
    if (needed <= 0.7 * grainsPerSecond)
    {
        return "ok";
    }
    return needed <= grainsPerSecond ? "tight" : "over";
}

void setRecordCapacity(RecordCapacity const& capacity)
{
    std::lock_guard lock{capacityMutex};
    capacityValue = capacity;
}

RecordCapacity recordCapacity()
{
    std::lock_guard lock{capacityMutex};
    return capacityValue;
}

std::string recordCapacityJson(RecordCapacity const& c)
{
    return "{\"state\":" + quoted(c.state) + ",\"ms_per_grain\":" + fixed(c.msPerGrain, 3) + ",\"grains_per_s\":" + fixed(c.grainsPerSecond, 1) +
           ",\"threads\":" + std::to_string(c.threads) + ",\"cameras\":" + fixed(c.cameras, 1) + ",\"needed_grains_per_s\":" + fixed(c.needed, 1) +
           ",\"fps\":" + fixed(c.fps, 3) + "}";
}
} // namespace replay
