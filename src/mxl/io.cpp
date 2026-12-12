#include "mxl/io.hpp"

#include "domain/scan.hpp"
#include "flow/cuda_flow.hpp"
#include "media/audio.hpp"
#include "media/timebase.hpp"
#include "media/v210.hpp"
#include "mxl/gpu_flows.hpp"
#include "ops/preview.hpp"
#include "util/json.hpp"
#include "util/logging.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <thread>
#include <vector>

#if defined(REPLAY_WITH_MXL)
#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>
#endif

namespace replay
{
VideoInputMode videoInputMode(std::string const& flowDef, VideoFormat const& house)
{
    Json def;
    if (!parseJson(flowDef, def))
    {
        return {};
    }
    auto const* mode = def.get("interlace_mode");
    auto const text = mode != nullptr ? jsonText(*mode) : std::nullopt;
    bool const progressive = !text || *text == "progressive";
    if (!house.interlaced)
    {
        // Progressive house: as 1.7.1 (rate and raster are not checked here yet).
        return progressive ? VideoInputMode{} : VideoInputMode{false, "interlaced"};
    }
    if (!progressive && *text != "interlaced_tff" && *text != "interlaced_bff")
    {
        return {false, "interlaced"};
    }
    if (!progressive && *text == "interlaced_bff")
    {
        return {false, "interlaced_bff"};
    }
    // Interlaced house: the flow's frame rate and raster must be the house's, else it would stall.
    auto const number = [&def](char const* object, char const* key) -> std::optional<std::int64_t> {
        auto const* parent = object != nullptr ? def.get(object) : &def;
        auto const* value = parent != nullptr ? parent->get(key) : nullptr;
        return value != nullptr ? jsonInt(*value) : std::nullopt;
    };
    auto const n = number("grain_rate", "numerator");
    auto const d = number("grain_rate", "denominator").value_or(1);
    if (n && *n * house.rateDen != d * house.rateNum)
    {
        return {false, progressive ? "rate" : "interlaced_rate"};
    }
    if (!n && !progressive)
    {
        return {false, "interlaced_rate"};
    }
    auto const w = number(nullptr, "frame_width");
    auto const h = number(nullptr, "frame_height");
    if ((w && *w != house.width) || (h && *h != house.height))
    {
        return {false, "raster"};
    }
    return {!progressive, {}};
}

#if defined(REPLAY_WITH_MXL)
namespace
{
// The flow's definition (flow_def.json), empty when it cannot be read.
std::string readFlowDef(mxlInstance instance, std::string const& flowId)
{
    std::size_t size = 0;
    auto const first = mxlGetFlowDef(instance, flowId.c_str(), nullptr, &size);
    if (first != MXL_ERR_INVALID_ARG && first != MXL_STATUS_OK)
    {
        return {};
    }
    std::string buffer(size == 0 ? 8192 : size, '\0');
    size = buffer.size();
    if (mxlGetFlowDef(instance, flowId.c_str(), buffer.data(), &size) != MXL_STATUS_OK)
    {
        return {};
    }
    buffer.resize(std::strlen(buffer.c_str()));
    return buffer;
}

// A v210 video flow at the house format (a channel's output, an operator's multiview).
std::string videoFlowDef(std::string const& id, std::string const& label, std::string const& groupHint, VideoFormat const& format)
{
    return std::string("{\"id\":\"") + id + "\",\"format\":\"urn:x-nmos:format:video\",\"label\":\"" + jsonEscape(label) +
           "\",\"tags\":{\"urn:x-nmos:tag:grouphint/v1.0\":[\"" + jsonEscape(groupHint) + "\"]},\"media_type\":\"video/v210\",\"grain_rate\":{\"numerator\":" +
           std::to_string(format.rateNum) + ",\"denominator\":" + std::to_string(format.rateDen) + "},\"frame_width\":" + std::to_string(format.width) +
           ",\"frame_height\":" + std::to_string(format.height) + ",\"interlace_mode\":\"" + (format.interlaced ? "interlaced_tff" : "progressive") +
           "\",\"colorspace\":\"BT709\",\"components\":[{\"name\":\"Y\",\"width\":" + std::to_string(format.width) + ",\"height\":" +
           std::to_string(format.height) + ",\"bit_depth\":10},{\"name\":\"Cb\",\"width\":" + std::to_string(format.width / 2) + ",\"height\":" +
           std::to_string(format.height) + ",\"bit_depth\":10},{\"name\":\"Cr\",\"width\":" + std::to_string(format.width / 2) + ",\"height\":" +
           std::to_string(format.height) + ",\"bit_depth\":10}]}";
}

// How recently a core reader must have read a mosaic's host grains for the next one to be written (deviation 91): two
// seconds, so a reader of one grain a second (the preview's thumbnails) keeps getting valid ones.
constexpr std::uint64_t kMosaicHostWindowNs = 2'000'000'000ull;

// A channel output's GPU copy (REPLAY_GPU_FLOWS): every grain committed on the host is also written into it.
struct GpuOut
{
    GpuFlowWriter* writer = nullptr;
    int channel = 0;
    // The rendered picture still on the device (RenderedFrame::deviceSerial): progressive grains are copied from it.
    std::uint64_t serial = 0;
    Metrics* metrics = nullptr;
};

// Writes grain `grain` (the host payload as committed) into the GPU copy and counts how.
void writeGpuGrain(GpuOut const* gpu, std::uint64_t grain, std::uint8_t const* payload, std::size_t size, bool whole)
{
    if (gpu == nullptr || gpu->writer == nullptr)
    {
        return;
    }
    auto const wrote = gpu->writer->write(grain, payload, size, whole ? gpu->serial : 0);
    gpuFlowsStatus().countOutput(gpu->channel, wrote);
    if (gpu->metrics != nullptr)
    {
        gpu->metrics->inc("gpu_flow_output_grains_total", {{"channel", std::to_string(gpu->channel)},
                                                              {"result", wrote == GpuFlowWriter::Wrote::Device   ? "device"
                                                                         : wrote == GpuFlowWriter::Wrote::Upload ? "upload"
                                                                         : wrote == GpuFlowWriter::Wrote::Skipped ? "skipped"
                                                                                                                  : "failed"}});
    }
}

// Opens grain `grain`, lets `fill(payload, grainSize)` write it, and commits it whole; then the GPU copy's grain, from
// the device picture when `whole` (the grain is the rendered picture) or from the committed payload.
template <typename Fill>
void writeGrain(mxlFlowWriter handle, std::uint64_t grain, Fill&& fill, GpuOut const* gpu = nullptr, bool whole = false)
{
    mxlGrainInfo info{};
    std::uint8_t* payload = nullptr;
    if (mxlFlowWriterOpenGrain(handle, grain, &info, &payload) == MXL_STATUS_OK && payload != nullptr)
    {
        fill(payload, static_cast<std::size_t>(info.grainSize));
        info.flags = 0;
        info.validSlices = info.totalSlices;
        mxlFlowWriterCommitGrain(handle, &info);
        writeGpuGrain(gpu, grain, payload, static_cast<std::size_t>(info.grainSize), whole);
    }
}

// Writes the picture of frame `index`: one grain, or in an interlaced house (shared MXL interlaced convention) two
// fields, grain 2k the first (top) field, grain 2k+1 the second. With `gpu`, each grain also into the GPU copy.
void writePicture(mxlFlowWriter handle, std::uint64_t index, std::vector<std::uint8_t> const& v210, VideoFormat const& format, GpuOut const* gpu = nullptr)
{
    if (handle == nullptr || v210.empty())
    {
        return;
    }
    if (!format.interlaced)
    {
        writeGrain(
            handle, index, [&v210](std::uint8_t* payload, std::size_t size) { std::memcpy(payload, v210.data(), std::min(v210.size(), size)); }, gpu,
            v210.size() >= v210RowBytes(format.width) * static_cast<std::size_t>(format.height));
        return;
    }
    auto const rowBytes = v210RowBytes(format.width);
    auto const fieldBytes = rowBytes * static_cast<std::size_t>(format.height / 2);
    if (v210.size() < 2 * fieldBytes)
    {
        return;
    }
    for (std::uint64_t grain = 2 * index; grain <= 2 * index + 1; ++grain)
    {
        // A field is uploaded from its committed payload (the device holds the frame, not the field).
        writeGrain(
            handle, grain,
            [&](std::uint8_t* payload, std::size_t size) {
                if (size >= fieldBytes)
                {
                    extractField(v210.data(), rowBytes, format.height, fieldParity(grain, false), payload);
                }
            },
            gpu, false);
    }
}
} // namespace
#endif

struct MxlBridge::Impl
{
#if defined(REPLAY_WITH_MXL)
    mxlInstance instance = nullptr;
    struct Writer
    {
        mxlFlowWriter video = nullptr;
        mxlFlowWriter audio = nullptr;
        mxlFlowWriter anc = nullptr;
        // The video's GPU copy (REPLAY_GPU_FLOWS), null when off.
        std::unique_ptr<GpuFlowWriter> gpu;
    };
    std::vector<Writer> writers;
    // Each operator's multiview (OP<n>_MULTIVIEW), by operator index.
    std::map<int, mxlFlowWriter> multiviews;
    // The mosaics as MXL senders (PREVIEW_MOSAIC_OUTPUT=mxl): 0 the shared one, else by operator index.
    std::map<int, mxlFlowWriter> mosaics;
    VideoFormat mosaicFormat;
    // The mosaics' GPU copies and host demand (REPLAY_GPU_FLOWS, deviation 91), by the same key; an entry exists for
    // each mosaic while GPU flows are on, its writer or demand null when it could not be made.
    struct MosaicGpu
    {
        std::unique_ptr<GpuFlowWriter> writer;
        std::unique_ptr<GpuHostDemand> demand;
    };
    std::map<int, MosaicGpu> mosaicGpu;
    struct Reader
    {
        mxlFlowReader handle = nullptr;
        int camera = 0;
        int phase = 0;
        bool video = true;
        std::string flowId;
    };
    std::vector<Reader> readers;
#endif
};

MxlBridge::MxlBridge(Engine& engine)
    : engine_(engine)
    , impl_(new Impl)
{
}

MxlBridge::~MxlBridge()
{
    stop();
    delete impl_;
}

void MxlBridge::start()
{
#if !defined(REPLAY_WITH_MXL)
    logInfo("mxl_disabled", {{"reason", "built without libmxl"}});
#else
    auto const& cfg = engine_.config();
    auto const domain = ensureOutputDomain(cfg.outputDomainDir, cfg.outputDomainId, cfg.historyDurationNs);
    if (domain.status != DomainStatus::Ready)
    {
        logError("mxl_domain_rejected", {{"dir", cfg.outputDomainDir}, {"error", domain.message}});
        int const code = domain.status == DomainStatus::Failed ? 75 : 78;
        throw StartupError(code, domain.message.empty() ? "output domain was rejected" : domain.message);
    }
    impl_->instance = mxlCreateInstance(cfg.outputDomainDir.c_str(), nullptr);
    if (impl_->instance == nullptr)
    {
        logError("mxl_instance_failed", {{"dir", cfg.outputDomainDir}});
        return;
    }
    auto const& ids = engine_.ids();
    mxlRational const rate{cfg.format.rateNum, cfg.format.rateDen};
    (void)rate;
    // GPU flows (REPLAY_GPU_FLOWS, IMPLEMENTATION_PLAN.md 81).
    gpuFlowsStatus().reset();
    std::string gpuWhy = "off";
    bool const gpuFlows = cfg.gpuFlows && gpuFlowsAvailable(&gpuWhy);
    if (!cfg.gpuFlows)
    {
        gpuWhy = "off";
    }
    gpuFlowsStatus().setProcess(gpuFlows ? "on" : cfg.gpuFlows ? "unavailable" : "off", gpuFlows ? std::string{} : gpuWhy,
        gpuFlows ? gpuFlowsDevice() : std::string{});
    gpuFlows_ = gpuFlows;
    if (gpuFlows)
    {
        logInfo("gpu_flows", {{"state", "on"}, {"device", gpuFlowsDevice()}, {"record", engine_.recordsOnGpu() ? "gpu" : "host"}});
    }
    else if (cfg.gpuFlows)
    {
        logInfo("gpu_flows", {{"state", "unavailable"}, {"reason", gpuWhy}});
    }
    // A writer per channel output, created on this thread (libmxl-gpu's CUDA helpers use its current context).
    auto startGpuOutput = [&](Impl::Writer& writer, int channel, std::string const& flowId) {
        auto const rowBytes = v210RowBytes(cfg.format.width);
        auto const grainSize = rowBytes * static_cast<std::size_t>(cfg.format.interlaced ? cfg.format.height / 2 : cfg.format.height);
        std::string why;
        writer.gpu = GpuFlowWriter::create(cfg.outputDomainDir, flowId, grainSize, why);
        LogFields fields{{"channel", std::to_string(channel)}, {"flow", flowId}};
        if (writer.gpu)
        {
            gpuFlowsStatus().setOutput(channel, "on", {}, flowId, writer.gpu->generation());
            fields.emplace_back("state", "on");
            fields.emplace_back("generation", std::to_string(writer.gpu->generation()));
            fields.emplace_back("fields", cfg.format.interlaced ? "true" : "false");
            logInfo("gpu_flow_output", fields);
        }
        else
        {
            gpuFlowsStatus().setOutput(channel, "failed", why, flowId, 0);
            fields.emplace_back("state", "failed");
            fields.emplace_back("reason", why);
            logWarn("gpu_flow_output", fields);
        }
    };
    for (auto const& channel : cfg.channelList)
    {
        Impl::Writer writer;
        auto const videoDef = videoFlowDef(ids.videoFlow(channel.index, cfg.format.token()), channel.label, channel.label + ":Video", cfg.format);
        bool created = false;
        mxlFlowConfigInfo info{};
        if (mxlCreateFlowWriter(impl_->instance, videoDef.c_str(), "{}", &writer.video, &info, &created) != MXL_STATUS_OK)
        {
            logWarn("mxl_video_writer_failed", {{"channel", std::to_string(channel.index)}});
        }
        auto audioDef = std::string("{\"id\":\"") + ids.audioFlow(channel.index) + "\",\"format\":\"urn:x-nmos:format:audio\",\"label\":\"" + channel.label +
                        "\",\"tags\":{\"urn:x-nmos:tag:grouphint/v1.0\":[\"" + channel.label +
                        ":Audio\"]},\"media_type\":\"audio/float32\",\"sample_rate\":{\"numerator\":48000,\"denominator\":1},\"channel_count\":" +
                         std::to_string(cfg.audioChannels) + ",\"bit_depth\":32}";
        mxlCreateFlowWriter(impl_->instance, audioDef.c_str(), "{}", &writer.audio, nullptr, &created);
        // An interlaced video's ANC runs at the field rate (MXL does not double a data flow).
        auto ancDef = std::string("{\"id\":\"") + ids.dataFlow(channel.index, cfg.format.token()) + "\",\"format\":\"urn:x-nmos:format:data\",\"label\":\"" +
                      channel.label + "\",\"tags\":{\"urn:x-nmos:tag:grouphint/v1.0\":[\"" + channel.label +
                      ":Data\"]},\"media_type\":\"video/smpte291\",\"grain_rate\":{\"numerator\":" +
                      std::to_string(cfg.format.rateNum * (cfg.format.interlaced ? 2 : 1)) + ",\"denominator\":" + std::to_string(cfg.format.rateDen) + "}}";
        mxlCreateFlowWriter(impl_->instance, ancDef.c_str(), "{}", &writer.anc, nullptr, &created);
        if (gpuFlows && writer.video != nullptr)
        {
            startGpuOutput(writer, channel.index, ids.videoFlow(channel.index, cfg.format.token()));
        }
        impl_->writers.push_back(std::move(writer));
    }
    // The operators' multiviews (docs/plans/multiview.md §3): video only, in the same output domain.
    for (auto const& op : cfg.operators.list())
    {
        if (!op.multiview)
        {
            continue;
        }
        auto const def = videoFlowDef(ids.multiviewFlow(op.index, cfg.format.token()), op.label + " Multiview", op.label + ":Multiview", cfg.format);
        mxlFlowWriter writer = nullptr;
        bool created = false;
        mxlFlowConfigInfo info{};
        if (mxlCreateFlowWriter(impl_->instance, def.c_str(), "{}", &writer, &info, &created) != MXL_STATUS_OK)
        {
            logWarn("mxl_video_writer_failed", {{"operator", std::to_string(op.index)}});
            continue;
        }
        impl_->multiviews[op.index] = writer;
    }
    // The mosaics (PREVIEW_MOSAIC_OUTPUT=mxl): video only, at the mosaic's size and rate.
    auto const preview = previewPlan(cfg);
    impl_->mosaicFormat = preview.mxlFormat;
    for (int const op : preview.mxlMosaics)
    {
        auto const label = mosaicSenderLabel(cfg, op);
        auto const def = videoFlowDef(ids.mosaicFlow(op, preview.mxlFormat.token()), label, label.substr(0, label.rfind(' ')) + ":Mosaic", preview.mxlFormat);
        mxlFlowWriter writer = nullptr;
        bool created = false;
        mxlFlowConfigInfo info{};
        if (mxlCreateFlowWriter(impl_->instance, def.c_str(), "{}", &writer, &info, &created) != MXL_STATUS_OK)
        {
            logWarn("mxl_mosaic_writer_failed", {{"mosaic", std::to_string(op)}, {"format", preview.mxlFormat.token()}});
            continue;
        }
        impl_->mosaics[op] = writer;
        logInfo("mxl_mosaic_sender", {{"mosaic", std::to_string(op)}, {"label", label}, {"format", preview.mxlFormat.token()}});
        if (gpuFlows)
        {
            // Its GPU copy, written from the picture composed on the GPU (MosaicMxlOutput), and its host grains only
            // while somebody reads them (deviation 91).
            auto const flowId = ids.mosaicFlow(op, preview.mxlFormat.token());
            auto const grainSize = v210RowBytes(preview.mxlFormat.width) * static_cast<std::size_t>(preview.mxlFormat.height);
            auto& gpu = impl_->mosaicGpu[op];
            std::string writerWhy;
            std::string demandWhy;
            gpu.writer = GpuFlowWriter::create(cfg.outputDomainDir, flowId, grainSize, writerWhy);
            gpu.demand = GpuHostDemand::create(impl_->instance, cfg.outputDomainDir, flowId, demandWhy);
            LogFields fields{{"mosaic", std::to_string(op)}, {"flow", flowId}, {"copy", gpu.writer ? "on" : "failed"},
                {"host", gpu.demand ? "on_demand" : "always"}};
            if (!gpu.writer)
            {
                fields.emplace_back("reason", writerWhy);
            }
            if (!gpu.demand)
            {
                fields.emplace_back("host_reason", demandWhy);
            }
            (gpu.writer ? logInfo : logWarn)("gpu_flow_mosaic", fields);
        }
    }
    // The recording budget (IMPLEMENTATION_PLAN.md 83): what the GPU sustains, measured before the inputs start, against
    // what the recorded cameras need. Logged, in the status (config.record_capacity) and the metrics; a configuration
    // over it starts anyway (warned): a replay that refuses to start helps nobody on air.
    if (engine_.recordsOnGpu())
    {
        double const fps = static_cast<double>(cfg.format.rateNum) / static_cast<double>(cfg.format.rateDen);
        int streams = 0;
        for (auto const& camera : cfg.cameras)
        {
            streams += camera.record ? camera.phases : 0;
        }
        if (streams > 0)
        {
            auto const bench = gpuEncodeBenchmark(cfg.format.width, cfg.format.height, cfg.jpegQuality, std::clamp(streams, 1, 8), 12);
            RecordCapacity capacity;
            capacity.msPerGrain = bench.msPerGrain;
            capacity.grainsPerSecond = bench.grainsPerSecond;
            capacity.threads = bench.threads;
            capacity.fps = fps;
            capacity.cameras = fps > 0 ? bench.grainsPerSecond / fps : 0;
            capacity.needed = fps * streams;
            capacity.state = recordCapacityState(capacity.needed, capacity.grainsPerSecond);
            setRecordCapacity(capacity);
            engine_.metrics().set("record_capacity_grains_per_second", {}, capacity.grainsPerSecond);
            engine_.metrics().set("record_needed_grains_per_second", {}, capacity.needed);
            engine_.metrics().set("record_encode_ms_per_grain", {}, capacity.msPerGrain);
            LogFields fields{{"state", capacity.state},
                {"ms_per_grain", std::to_string(capacity.msPerGrain)},
                {"grains_per_s", std::to_string(static_cast<int>(capacity.grainsPerSecond))},
                {"cameras_at_rate", std::to_string(static_cast<int>(capacity.cameras))},
                {"needed_grains_per_s", std::to_string(static_cast<int>(capacity.needed))}};
            (capacity.state == "ok" ? logInfo : logWarn)("record_capacity", fields);
        }
    }
    active_ = true;
    run_ = true;
    for (auto const& camera : cfg.cameras)
    {
        for (int phase = 1; phase <= camera.phases; ++phase)
        {
            threads_.emplace_back([this, index = camera.index, phase] { readInput(index, phase); });
        }
    }
    logInfo("mxl_started", {{"domain", cfg.outputDomainId}});
#endif
}

void MxlBridge::stop()
{
    run_ = false;
    for (auto& thread : threads_)
    {
        if (thread.joinable())
        {
            thread.join();
        }
    }
    threads_.clear();
#if defined(REPLAY_WITH_MXL)
    if (impl_ != nullptr && impl_->instance != nullptr)
    {
        for (auto& writer : impl_->writers)
        {
            // Readers of the GPU copy see it stop (and fall back) before the host flow goes.
            writer.gpu.reset();
            if (writer.video != nullptr)
            {
                mxlReleaseFlowWriter(impl_->instance, writer.video);
            }
            if (writer.audio != nullptr)
            {
                mxlReleaseFlowWriter(impl_->instance, writer.audio);
            }
            if (writer.anc != nullptr)
            {
                mxlReleaseFlowWriter(impl_->instance, writer.anc);
            }
        }
        impl_->writers.clear();
        for (auto& [op, writer] : impl_->multiviews)
        {
            mxlReleaseFlowWriter(impl_->instance, writer);
        }
        impl_->multiviews.clear();
        // Readers of the mosaics' GPU copies see them stop before the host flows go.
        impl_->mosaicGpu.clear();
        for (auto& [op, writer] : impl_->mosaics)
        {
            mxlReleaseFlowWriter(impl_->instance, writer);
        }
        impl_->mosaics.clear();
        for (auto& reader : impl_->readers)
        {
            if (reader.handle != nullptr)
            {
                mxlReleaseFlowReader(impl_->instance, reader.handle);
            }
        }
        impl_->readers.clear();
        mxlDestroyInstance(impl_->instance);
        impl_->instance = nullptr;
    }
#endif
    active_ = false;
}

void MxlBridge::publish(int channel, RenderedFrame const& frame, std::uint64_t taiNs)
{
#if !defined(REPLAY_WITH_MXL)
    (void)channel;
    (void)frame;
    (void)taiNs;
#else
    if (!active_ || channel < 1 || channel > static_cast<int>(impl_->writers.size()))
    {
        return;
    }
    auto const& cfg = engine_.config();
    mxlRational const rate{cfg.format.rateNum, cfg.format.rateDen};
    auto const index = mxlTimestampToIndex(&rate, taiNs);
    auto& writer = impl_->writers[static_cast<std::size_t>(channel - 1)];
    GpuOut const gpu{writer.gpu.get(), channel, frame.deviceSerial, &engine_.metrics()};
    writePicture(writer.video, index, frame.v210, cfg.format, writer.gpu ? &gpu : nullptr);
    // An interlaced house's ANC runs at the field rate: grain 2k the first field's, 2k+1 the second's.
    if (writer.anc != nullptr)
    {
        auto const write = [&writer](std::uint64_t grain, std::vector<std::uint8_t> const& anc) {
            if (!anc.empty())
            {
                writeGrain(writer.anc, grain, [&anc](std::uint8_t* payload, std::size_t size) { std::memcpy(payload, anc.data(), std::min(anc.size(), size)); });
            }
        };
        if (!cfg.format.interlaced)
        {
            write(index, frame.anc);
        }
        else
        {
            write(2 * index, frame.anc);
            write(2 * index + 1, frame.ancSecond);
        }
    }
#endif
}

void MxlBridge::publishMultiview(int op, std::vector<std::uint8_t> const& v210, std::uint64_t taiNs)
{
#if !defined(REPLAY_WITH_MXL)
    (void)op;
    (void)v210;
    (void)taiNs;
#else
    if (!active_)
    {
        return;
    }
    auto const it = impl_->multiviews.find(op);
    if (it == impl_->multiviews.end())
    {
        return;
    }
    auto const& cfg = engine_.config();
    mxlRational const rate{cfg.format.rateNum, cfg.format.rateDen};
    writePicture(it->second, mxlTimestampToIndex(&rate, taiNs), v210, cfg.format);
#endif
}

void MxlBridge::publishMosaic(int op, std::vector<std::uint8_t> const& v210, std::uint64_t taiNs)
{
#if !defined(REPLAY_WITH_MXL)
    (void)op;
    (void)v210;
    (void)taiNs;
#else
    if (!active_)
    {
        return;
    }
    auto const it = impl_->mosaics.find(op);
    if (it == impl_->mosaics.end())
    {
        return;
    }
    auto const& format = impl_->mosaicFormat;
    mxlRational const rate{format.rateNum, format.rateDen};
    writePicture(it->second, mxlTimestampToIndex(&rate, taiNs), v210, format);
#endif
}

bool MxlBridge::publishMosaicInPlace(int op, std::uint64_t taiNs, std::function<void(std::uint8_t*, std::size_t)> const& fill)
{
#if !defined(REPLAY_WITH_MXL)
    (void)op;
    (void)taiNs;
    (void)fill;
    return false;
#else
    if (!active_)
    {
        return false;
    }
    auto const it = impl_->mosaics.find(op);
    if (it == impl_->mosaics.end() || it->second == nullptr)
    {
        return false;
    }
    auto const& format = impl_->mosaicFormat;
    mxlRational const rate{format.rateNum, format.rateDen};
    // The mosaic format is progressive (PreviewPlan::mxlFormat): one grain.
    writeGrain(it->second, mxlTimestampToIndex(&rate, taiNs), fill);
    return true;
#endif
}

bool MxlBridge::mosaicOnGpu(int op) const
{
#if !defined(REPLAY_WITH_MXL)
    (void)op;
    return false;
#else
    return active_ && impl_->mosaicGpu.count(op) > 0;
#endif
}

MxlBridge::MosaicGpuWrite MxlBridge::publishMosaicFromGpu(int op, std::uint64_t taiNs, std::function<bool(std::uint64_t)> const& pack, std::uint64_t scratch)
{
    MosaicGpuWrite result;
#if !defined(REPLAY_WITH_MXL)
    (void)op;
    (void)taiNs;
    (void)pack;
    (void)scratch;
    return result;
#else
    if (!active_)
    {
        return result;
    }
    auto const it = impl_->mosaics.find(op);
    auto const gpuIt = impl_->mosaicGpu.find(op);
    if (it == impl_->mosaics.end() || it->second == nullptr || gpuIt == impl_->mosaicGpu.end())
    {
        return result;
    }
    auto& gpu = gpuIt->second;
    auto const& format = impl_->mosaicFormat;
    mxlRational const rate{format.rateNum, format.rateDen};
    auto const grain = mxlTimestampToIndex(&rate, taiNs);
    auto const rowBytes = v210RowBytes(format.width);
    Labels const labels{{"mosaic", std::to_string(op)}};
    result.flow = true;
    // The copy first (in step with the host grain, mxl-gpu protocol §4 "In step"): packed straight into its slot while
    // the copy has readers (the preview's GPU path).
    std::uint64_t packedAt = 0;
    bool copyFailed = false;
    if (gpu.writer && gpu.writer->hasReaders())
    {
        auto const wrote = gpu.writer->writeDevice(grain, [&](std::uint64_t slot) {
            if (!pack(slot))
            {
                return false;
            }
            packedAt = slot;
            return true;
        });
        result.copy = wrote == GpuFlowWriter::Wrote::Device;
        if (!result.copy)
        {
            packedAt = 0;
            copyFailed = true;
        }
        auto labelled = labels;
        labelled.emplace_back("result", result.copy ? "device" : "failed");
        engine_.metrics().inc("gpu_flow_mosaic_grains_total", labelled);
    }
    // The host payload only while a core reader reads it or a GPU reader fell back to it (or when the copy failed):
    // downloaded from the slot, or packed into `scratch` and downloaded from there. Else the grain is committed marked
    // invalid, with its index and time.
    bool const wanted = copyFailed || !gpu.demand || gpu.demand->wanted(kMosaicHostWindowNs);
    mxlGrainInfo info{};
    std::uint8_t* payload = nullptr;
    if (mxlFlowWriterOpenGrain(it->second, grain, &info, &payload) != MXL_STATUS_OK || payload == nullptr)
    {
        return result;
    }
    bool valid = false;
    if (wanted)
    {
        if (packedAt == 0 && scratch != 0 && pack(scratch))
        {
            packedAt = scratch;
        }
        auto const rows = std::min<std::size_t>(static_cast<std::size_t>(format.height), static_cast<std::size_t>(info.grainSize) / rowBytes);
        valid = packedAt != 0 && rows > 0 &&
                gpuCopyRows(payload, rowBytes, reinterpret_cast<void const*>(static_cast<std::uintptr_t>(packedAt)), rowBytes, rowBytes, rows);
    }
    info.flags = valid ? 0 : MXL_GRAIN_FLAG_INVALID;
    info.validSlices = info.totalSlices;
    mxlFlowWriterCommitGrain(it->second, &info);
    result.host = valid;
    auto labelled = labels;
    labelled.emplace_back("result", valid ? "written" : wanted ? "failed" : "skipped");
    engine_.metrics().inc("mosaic_mxl_host_grains_total", labelled);
    return result;
#endif
}

void MxlBridge::publishAudio(int channel, std::vector<float> const& audio, std::uint64_t taiNs)
{
#if !defined(REPLAY_WITH_MXL)
    (void)channel;
    (void)audio;
    (void)taiNs;
#else
    if (!active_ || channel < 1 || channel > static_cast<int>(impl_->writers.size()))
    {
        return;
    }
    auto const& cfg = engine_.config();
    mxlRational const rate{cfg.format.rateNum, cfg.format.rateDen};
    auto const index = mxlTimestampToIndex(&rate, taiNs);
    auto& writer = impl_->writers[static_cast<std::size_t>(channel - 1)];
    if (writer.audio != nullptr && !audio.empty())
    {
        // The frame's samples [first, end) at 48 kHz, addressed by their end index; each
        // channel has its own ring (`stride` apart), possibly wrapped into two fragments.
        auto const first = audioSamplesUntil(index, cfg.format.rateNum, cfg.format.rateDen, 48000);
        auto const end = audioSamplesUntil(index + 1, cfg.format.rateNum, cfg.format.rateDen, 48000);
        auto const channels = static_cast<std::size_t>(std::max(1, cfg.audioChannels));
        auto const count = std::min(static_cast<std::size_t>(end - first), audio.size() / channels);
        mxlMutableWrappedMultiBufferSlice slices{};
        if (count > 0 && mxlFlowWriterOpenSamples(writer.audio, first + count, count, &slices) == MXL_STATUS_OK)
        {
            for (std::size_t channel = 0; channel < slices.count && channel < channels; ++channel)
            {
                std::size_t sample = 0;
                for (auto const& fragment : slices.base.fragments)
                {
                    auto* out = reinterpret_cast<float*>(static_cast<std::uint8_t*>(fragment.pointer) + channel * slices.stride);
                    for (std::size_t i = 0; i < fragment.size / sizeof(float) && sample < count; ++i, ++sample)
                    {
                        out[i] = audio[sample * channels + channel];
                    }
                }
            }
            mxlFlowWriterCommitSamples(writer.audio);
        }
    }
#endif
}

void MxlBridge::readInput(int camera, int phase)
{
#if defined(REPLAY_WITH_MXL)
    // How long a recorder waits for the newest grain due in its GPU copy (REPLAY_GPU_FLOWS) before it looks at the host
    // grain. Only the newest: a recorder that is behind takes what the ring holds without waiting (IMPLEMENTATION_PLAN.md
    // 83).
    constexpr std::uint64_t kGpuWaitNs = 2'000'000;
    // A reader that has not imported its copy yet may still be connecting: while it is younger than this, a grain that
    // only an invalid host grain has is waited for instead of counted as a gap.
    constexpr std::uint64_t kGpuConnectNs = 1'000'000'000;
    // Behind by at least this many grains: a stall (logged when it is over, with how long and how far).
    constexpr std::uint64_t kBehindGrains = 3;
    auto const& cfg = engine_.config();
    mxlRational const rate{cfg.format.rateNum, cfg.format.rateDen};
    auto const rowBytes = v210RowBytes(cfg.format.width);
    // The reader is kept open while its route stays the same. Opening a reader scans
    // every domain and maps every grain of the flow, so doing it per grain recorded
    // about 9 of 50 grains per camera.
    struct Input
    {
        std::string domainId;
        std::string flowId;
        mxlInstance instance = nullptr;
        mxlFlowReader reader = nullptr;
        std::uint64_t next = 0;
        // Video only: how long the flow keeps a grain, and whether the reader waits for its writer.
        std::uint64_t historyNs = 0;
        ReaderWait wait;
        // An interlaced flow (VideoInputMode): its fields are woven into `frame`.
        bool interlaced = false;
        std::vector<std::uint8_t> frame;
        // The domain's directory, and whether it is a fabrics mirror.
        std::string domainPath;
        bool mirror = false;
        // The flow's GPU copy on this GPU (REPLAY_GPU_FLOWS), while this input is recorded from it; holds its demand.
        std::unique_ptr<GpuFlowReader> gpu;
        // The generation logged last (a new filler is logged once).
        std::uint64_t gpuGeneration = 0;
        // When the reader of the copy was made (mxlGetTime).
        std::uint64_t gpuCreatedNs = 0;
        // Asks the writer for host grains while the copy does not serve (mxlGpuReaderWantHost).
        HostDemandHysteresis hostDemand{50};
        // The fallback log: the first grain from the host, a summary every 10 s, back "on" after 1 s from the copy.
        GpuFallbackLog fallbackLog{50, 10'000'000'000ull};
        // Grains recorded from neither, logged per run.
        GapRun gaps;
        // The flow's grains page-locked on a thread of their own (recorded on the GPU), and whether that is still to
        // be done (the writer had written nothing when the reader opened).
        std::shared_ptr<GpuHostPins> pins;
        bool pinWanted = false;
        std::uint64_t pinRetryNs = 0;
    };
    Input input;
    // A stall: since when (mxlGetTime) the input is at least kBehindGrains behind, and the most it was.
    std::uint64_t behindSinceNs = 0;
    std::uint64_t behindMax = 0;
    // The recorder's encode time in the current second (record_busy_ratio), and that second's start.
    std::uint64_t encodeNs = 0;
    std::uint64_t busySinceNs = 0;
    auto const cameraLabel = std::to_string(camera);
    // GPU flows: the camera's state in the status (phase 1 only), logged when it changes.
    auto const& cameraCfg = cfg.cameras[static_cast<std::size_t>(std::clamp(camera, 1, static_cast<int>(cfg.cameras.size())) - 1)];
    auto gpuState = [&](std::string const& state, std::string const& reason, std::string const& flow, std::uint64_t generation, std::uint64_t imports,
                        bool changed = false) {
        if (!gpuFlows_ || phase != 1)
        {
            return;
        }
        auto const previous = gpuFlowsStatus().setInput(camera, state, reason, flow, generation, imports);
        // Between "on" and "fallback" (the copy late for a grain now and then) the log follows the fallback runs,
        // not every change: the first grain of a run, a summary every 10 s, the end after 1 s on the copy.
        auto runFields = [&](GpuFallbackLog::Line const& line) {
            LogFields fields{{"camera", std::to_string(camera)}, {"flow", flow}};
            fields.emplace_back("grains", std::to_string(line.grains));
            fields.emplace_back("run_grains", std::to_string(line.runGrains));
            fields.emplace_back("run_ms", std::to_string(line.runNs / 1'000'000));
            return fields;
        };
        if (state == "fallback")
        {
            auto const line = input.fallbackLog.fallback(mxlGetTime());
            if (line.say == GpuFallbackLog::Say::Summary)
            {
                auto fields = runFields(line);
                fields.emplace_back("reason", reason);
                logWarn("gpu_flow_input_fallback", fields);
                return;
            }
            if (line.say != GpuFallbackLog::Say::Start)
            {
                return;
            }
        }
        else if (state == "on" && input.fallbackLog.active())
        {
            auto const line = input.fallbackLog.served(mxlGetTime());
            if (line.say == GpuFallbackLog::Say::End)
            {
                auto fields = runFields(line);
                fields.emplace_back("state", state);
                if (generation != 0)
                {
                    fields.emplace_back("generation", std::to_string(generation));
                }
                logInfo("gpu_flow_input", fields);
                return;
            }
            if (line.say == GpuFallbackLog::Say::Summary)
            {
                logWarn("gpu_flow_input_fallback", runFields(line));
            }
            if (!changed)
            {
                return;
            }
        }
        else if (state != "on")
        {
            input.fallbackLog.reset();
        }
        if (previous != state || changed)
        {
            LogFields fields{{"camera", std::to_string(camera)}, {"flow", flow}, {"state", state}};
            if (!reason.empty())
            {
                fields.emplace_back("reason", reason);
            }
            if (generation != 0)
            {
                fields.emplace_back("generation", std::to_string(generation));
            }
            (state == "fallback" ? logWarn : logInfo)("gpu_flow_input", fields);
        }
    };
    // A run of gaps that ended: logged once with its grain range.
    auto logGaps = [&](std::optional<GapRun::Run> const& run) {
        if (!run)
        {
            return;
        }
        logWarn("recording_gap", {{"camera", cameraLabel}, {"phase", std::to_string(phase)}, {"from", std::to_string(run->first)},
                                     {"to", std::to_string(run->last)}, {"grains", std::to_string(run->grains)}, {"reason", run->reason}});
    };
    auto close = [&](Input& open, bool pinned) {
        if (open.reader != nullptr)
        {
            if (pinned)
            {
                // The encoder page-locked this reader's grains; unlock before they are unmapped (after the last copy
                // from them completed: gpuReleaseHostMemory synchronises this thread's stream).
                gpuReleaseHostMemory();
                gpuUnpinHost(open.pins);
            }
            mxlReleaseFlowReader(open.instance, open.reader);
        }
        if (pinned)
        {
            logGaps(open.gaps.flush());
        }
        if (open.instance != nullptr)
        {
            mxlDestroyInstance(open.instance);
        }
        if (pinned && open.gpu)
        {
            // Its demand goes with it: an agent stops uploading a flow nobody reads.
            gpuState("off", "closed", open.flowId, 0, open.gpu->imports());
        }
        open = Input{};
    };
    // Opens the reader for `route` unless it is open already; false when the flow cannot be read yet.
    auto attach = [&](Input& open, Route const& route, bool pinned) -> bool {
        if (open.reader != nullptr && open.domainId == route.domainId && open.flowId == route.flowId)
        {
            return true;
        }
        close(open, pinned);
        auto const domain = resolveDomain(cfg.scanPath, route.domainId);
        if (domain)
        {
            open.instance = mxlCreateInstance(domain->path.c_str(), nullptr);
            open.domainPath = domain->path;
            open.mirror = domain->mirror;
        }
        if (open.instance == nullptr || mxlCreateFlowReader(open.instance, route.flowId.c_str(), nullptr, &open.reader) != MXL_STATUS_OK)
        {
            close(open, pinned);
            return false;
        }
        open.domainId = route.domainId;
        open.flowId = route.flowId;
        return true;
    };
    // Phase 1 also reads the camera's audio: the samples of each video grain's frame time are
    // stored with that frame (SPECIFICATION.md §4.2), as interleaved stereo (mono doubled).
    bool const withAudio = phase == 1 && camera >= 1 && camera <= static_cast<int>(cfg.cameras.size()) &&
                           cfg.cameras[static_cast<std::size_t>(camera - 1)].audio;
    Input audio;
    std::string audioState;
    // A writer may commit a frame's audio a little after its video: wait up to one frame for
    // it. After three misses in a row, wait once every 50 frames only, so a stalled audio flow
    // costs the video at most one frame per 50.
    std::uint64_t audioMisses = 0;
    auto const audioWaitNs = static_cast<std::uint64_t>(framePeriodNs(cfg.format.rateNum, cfg.format.rateDen));
    // Why the last audio read gave no samples: "" (it did), "off" (not routed, or not 48 kHz),
    // "flow_missing" or "no_samples".
    std::string audioProblem;
    auto audioRoute = [&](Route const& route, std::string const& state) {
        if (state != audioState)
        {
            // The route changed meanwhile (an IS-05 activation): forget the state, set it on the new route next time.
            audioState = engine_.setRouteState(camera, 1, false, route, state) ? state : std::string{};
        }
    };
    auto readAudio = [&](std::uint64_t index) -> std::vector<float> {
        auto const route = engine_.route(camera, 1, false);
        audioProblem = "off";
        if (!route.active || route.flowId.empty() || route.domainId.empty())
        {
            close(audio, false);
            audioState.clear();
            audioMisses = 0;
            return {};
        }
        bool const reopened = audio.reader == nullptr || audio.domainId != route.domainId || audio.flowId != route.flowId;
        if (!attach(audio, route, false))
        {
            audioRoute(route, "waiting");
            audioProblem = "flow_missing";
            return {};
        }
        if (reopened)
        {
            audioMisses = 0;
            mxlFlowConfigInfo info{};
            if (mxlFlowReaderGetConfigInfo(audio.reader, &info) != MXL_STATUS_OK || info.common.grainRate.numerator != 48000 ||
                info.common.grainRate.denominator != 1 || info.continuous.channelCount == 0)
            {
                logWarn("mxl_audio_unsupported", {{"camera", std::to_string(camera)}, {"flow", route.flowId}, {"reason", "needs 48 kHz float32 audio"}});
                close(audio, false);
                audioRoute(route, "unsupported");
                return {};
            }
        }
        auto const first = audioSamplesUntil(index, cfg.format.rateNum, cfg.format.rateDen, 48000);
        auto const end = audioSamplesUntil(index + 1, cfg.format.rateNum, cfg.format.rateDen, 48000);
        auto const count = static_cast<std::size_t>(end - first);
        // The samples of [first, end): MXL addresses `count` samples ending at `end`.
        mxlWrappedMultiBufferSlice slices{};
        bool const wait = audioMisses < 3 || audioMisses % 50 == 0;
        auto const status = count == 0 ? MXL_ERR_INVALID_ARG
                            : wait     ? mxlFlowReaderGetSamples(audio.reader, end, count, audioWaitNs, &slices)
                                       : mxlFlowReaderGetSamplesNonBlocking(audio.reader, end, count, &slices);
        if (status != MXL_STATUS_OK || slices.count == 0)
        {
            audioProblem = "no_samples";
            ++audioMisses;
            if (status == MXL_ERR_FLOW_INVALID)
            {
                // Removed or created again (its writer restarted): open it again with the next frame.
                close(audio, false);
            }
            return {};
        }
        audioMisses = 0;
        // The flow's channels, then REPLAY_AUDIO_CHANNELS of them (more are dropped, missing ones silent, mono
        // fills a pair).
        auto const flowChannels = std::min<std::size_t>(slices.count, kMaxAudioChannels);
        std::vector<float> pcm(count * flowChannels, 0.f);
        for (std::size_t channel = 0; channel < flowChannels; ++channel)
        {
            auto const source = channel;
            std::size_t sample = 0;
            for (auto const& fragment : slices.base.fragments)
            {
                auto const* in = reinterpret_cast<float const*>(static_cast<std::uint8_t const*>(fragment.pointer) + source * slices.stride);
                for (std::size_t i = 0; i < fragment.size / sizeof(float) && sample < count; ++i, ++sample)
                {
                    pcm[sample * flowChannels + channel] = in[i];
                }
            }
        }
        audioRoute(route, "running");
        audioProblem.clear();
        return remapChannels(pcm, static_cast<int>(flowChannels), cfg.audioChannels);
    };
    // Logs once when the camera's audio stops while its video records, and again when it is back.
    auto const period = framePeriodNs(cfg.format.rateNum, cfg.format.rateDen);
    AudioWatch audioWatch{static_cast<std::uint64_t>(std::ceil(cfg.inputStallS * 1e9 / static_cast<double>(period)))};
    auto watchAudio = [&](bool samples) {
        if (audioProblem == "off")
        {
            audioWatch.reset();
            return;
        }
        std::uint64_t gap = 0;
        auto const change = audioWatch.frame(samples, &gap);
        if (change == AudioWatch::Change::Stopped)
        {
            logWarn("recording_audio_stopped", {{"camera", std::to_string(camera)}, {"reason", audioProblem}});
        }
        else if (change == AudioWatch::Change::Resumed)
        {
            logInfo("recording_audio_resumed", {{"camera", std::to_string(camera)}, {"gap_ms", std::to_string(gap * static_cast<std::uint64_t>(period) / 1000000)}});
        }
    };
    // Logs once when the camera input stops (InputWatch) and again when it resumes.
    InputWatch watch{static_cast<std::uint64_t>(cfg.inputStallS * 1e9)};
    LogFields const where{{"camera", std::to_string(camera)}, {"phase", std::to_string(phase)}};
    auto stalled = [&](bool open) {
        if (watch.idle(mxlGetTime()))
        {
            auto fields = where;
            fields.emplace_back("reason", watch.reason(open));
            logWarn("recording_stopped", fields);
        }
    };
    // A flow that cannot be recorded (an interlaced one): its route ("<domain>/<flow>") and when it was
    // checked. It is not read; it is checked again once a second, so a writer that makes it again as
    // progressive is recorded.
    std::string unsupportedFlow;
    std::uint64_t unsupportedAtNs = 0;
    // Reads (and encodes) every grain due since the last call; false when nothing was read.
    auto step = [&]() -> bool {
        auto const route = engine_.route(camera, phase, true);
        if (!route.active || route.flowId.empty() || route.domainId.empty())
        {
            close(input, true);
            watch = InputWatch{watch.timeoutNs};
            unsupportedFlow.clear();
            return false;
        }
        auto const flowKey = route.domainId + "/" + route.flowId;
        if (flowKey == unsupportedFlow && mxlGetTime() < unsupportedAtNs + 1000000000ull)
        {
            return false;
        }
        watch.connect(mxlGetTime());
        bool const opening = input.reader == nullptr || input.domainId != route.domainId || input.flowId != route.flowId;
        if (!attach(input, route, true))
        {
            engine_.setRouteState(camera, phase, true, route, "waiting");
            stalled(false);
            return false;
        }
        if (opening)
        {
            auto const mode = videoInputMode(readFlowDef(input.instance, route.flowId), cfg.format);
            auto const& reason = mode.unsupported;
            input.interlaced = mode.interlaced;
            input.frame.assign(mode.interlaced ? v210Size(cfg.format.width, cfg.format.height) : 0, 0);
            if (!reason.empty())
            {
                if (flowKey != unsupportedFlow)
                {
                    auto fields = where;
                    fields.emplace_back("flow", route.flowId);
                    fields.emplace_back("reason", reason);
                    logWarn("mxl_video_unsupported", fields);
                    engine_.metrics().inc("record_unsupported_total", {{"camera", std::to_string(camera)}, {"reason", reason}});
                }
                unsupportedFlow = flowKey;
                unsupportedAtNs = mxlGetTime();
                close(input, true);
                watch = InputWatch{watch.timeoutNs};
                engine_.setRouteState(camera, phase, true, route, "unsupported");
                return false;
            }
            unsupportedFlow.clear();
            // GPU flows: a recorded progressive camera with one phase, coded with nvJPEG, is encoded from its GPU copy
            // on this GPU when there is one. Never in a fabrics mirror (nothing of ours is written into one).
            if (gpuFlows_ && phase == 1)
            {
                char const* why = cameraCfg.phases > 1         ? "hfr"
                                  : !cameraCfg.record          ? "not_recorded"
                                  : !engine_.recordsOnGpu()    ? "cpu"
                                  : input.interlaced           ? "interlaced"
                                  : input.mirror               ? "mirror"
                                                               : nullptr;
                std::string error;
                if (why == nullptr)
                {
                    // A ring of 300 ms: a stall of the GPU that long costs no grain (IMPLEMENTATION_PLAN.md 83).
                    input.gpu = GpuFlowReader::create(input.domainPath, route.flowId, recorderRingSlots(cfg.format.rateNum, cfg.format.rateDen), error);
                    input.gpuCreatedNs = mxlGetTime();
                    why = input.gpu ? nullptr : "reader_failed";
                }
                if (input.gpu)
                {
                    gpuState("waiting", {}, route.flowId, 0, 0);
                    gpuFlowsStatus().setInputRing(camera, 0, recorderRingSlots(cfg.format.rateNum, cfg.format.rateDen), false, 0);
                }
                else
                {
                    gpuState("host", error.empty() ? why : std::string(why) + ": " + error, route.flowId, 0, 0);
                }
            }
            // Recorded on the GPU from the host grains (or falling back to them): every grain slot of the flow is
            // page-locked now, on a thread of its own, not on first use on this thread (IMPLEMENTATION_PLAN.md 83).
            input.pinWanted = engine_.recordsOnGpu() && cameraCfg.record && !input.interlaced;
            input.pinRetryNs = 0;
        }
        if (input.pinWanted && !input.pins && mxlGetTime() >= input.pinRetryNs)
        {
            // The grains' memory, found by reading each grain of the history once (each is its own mapping that lives
            // as long as the reader). For a writer with host grains on demand this read asks it for them for its
            // window, once.
            mxlFlowConfigInfo config{};
            mxlFlowRuntimeInfo runtime{};
            std::vector<std::pair<void const*, std::size_t>> ranges;
            if (mxlFlowReaderGetConfigInfo(input.reader, &config) == MXL_STATUS_OK && mxlFlowReaderGetRuntimeInfo(input.reader, &runtime) == MXL_STATUS_OK &&
                config.discrete.grainCount > 0 && runtime.headIndex != MXL_UNDEFINED_INDEX && runtime.headIndex >= config.discrete.grainCount)
            {
                std::map<void const*, std::size_t> found;
                // One grain past the head too: the slot the writer fills next held the oldest.
                for (std::uint64_t i = runtime.headIndex + 2 - config.discrete.grainCount; i <= runtime.headIndex + 1; ++i)
                {
                    mxlGrainInfo info{};
                    std::uint8_t* payload = nullptr;
                    if (mxlFlowReaderGetGrainNonBlocking(input.reader, i, &info, &payload) == MXL_STATUS_OK && payload != nullptr && info.grainSize > 0)
                    {
                        found[payload] = info.grainSize;
                    }
                }
                ranges.assign(found.begin(), found.end());
            }
            if (!ranges.empty())
            {
                input.pins = gpuPinHost(std::move(ranges));
                input.pinWanted = false;
            }
            else
            {
                input.pinRetryNs = mxlGetTime() + 1'000'000'000ull;
            }
        }
        if (input.historyNs == 0)
        {
            // A grain is readable while the writer writes the next grainCount - 1 grains.
            mxlFlowConfigInfo info{};
            if (mxlFlowReaderGetConfigInfo(input.reader, &info) == MXL_STATUS_OK && info.common.grainRate.numerator > 0 && info.discrete.grainCount > 1)
            {
                auto const period = framePeriodNs(static_cast<int>(info.common.grainRate.numerator), static_cast<int>(info.common.grainRate.denominator));
                input.historyNs = (info.discrete.grainCount - 1) * static_cast<std::uint64_t>(period);
            }
        }
        // Stay two grains behind the current index (three when recorded from the GPU copy: recordBehindGrains) and
        // read every grain since the last one. An input that just moved to the copy is a grain ahead of that: it
        // waits for it instead of starting again (which would record grains twice).
        auto const now = mxlTimestampToIndex(&rate, mxlGetTime());
        auto const behind = recordBehindGrains(input.gpu != nullptr);
        if (phase == 1)
        {
            engine_.setRecordBehind(camera, static_cast<int>(behind));
        }
        auto const last = now > behind ? now - behind : now;
        if (input.next == 0 || input.next > last + 2)
        {
            input.next = last;
        }
        // How far behind the newest grain due the input is (a GPU stall holds every encode up): logged once it caught up.
        {
            auto const behind = input.next <= last ? last + 1 - input.next : 0;
            behindMax = std::max(behindMax, behind);
            if (behind >= kBehindGrains && behindSinceNs == 0)
            {
                behindSinceNs = mxlGetTime();
            }
            else if (behind <= 1 && behindSinceNs != 0)
            {
                auto fields = where;
                fields.emplace_back("grains_max", std::to_string(behindMax));
                fields.emplace_back("ms", std::to_string((mxlGetTime() - behindSinceNs) / 1000000));
                logInfo("recording_caught_up", fields);
                behindSinceNs = 0;
            }
            if (behind <= 1 && behindSinceNs == 0)
            {
                if (input.gpu)
                {
                    gpuFlowsStatus().setInputRing(camera, input.gpu->slots(), recorderRingSlots(cfg.format.rateNum, cfg.format.rateDen),
                        input.gpu->wantsHost(), behindMax);
                }
                behindMax = 0;
            }
        }
        // The share of the last second this thread spent encoding (record_busy_ratio): near 1 it cannot keep up.
        if (auto const t = mxlGetTime(); busySinceNs == 0 || t >= busySinceNs + 1'000'000'000ull)
        {
            if (busySinceNs != 0)
            {
                engine_.metrics().set("record_busy_ratio", {{"camera", cameraLabel}, {"phase", std::to_string(phase)}},
                    static_cast<double>(encodeNs) / static_cast<double>(t - busySinceNs));
            }
            busySinceNs = t;
            encodeNs = 0;
        }
        bool read = false;
        // A grain was recorded: the bookkeeping every path shares.
        auto recorded = [&] {
            input.wait.read();
            logGaps(input.gaps.flush());
            engine_.setRouteState(camera, phase, true, route, "running");
            read = true;
            if (auto const gap = watch.recorded(mxlGetTime()); gap != 0)
            {
                auto fields = where;
                fields.emplace_back("gap_ms", std::to_string(gap / 1000000));
                logInfo("recording_resumed", fields);
            }
        };
        auto timed = [&](auto&& encode) {
            auto const start = std::chrono::steady_clock::now();
            auto const ok = encode();
            auto const ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
            encodeNs += static_cast<std::uint64_t>(ns);
            engine_.metrics().observe("jpeg_encode_seconds", {{"camera", cameraLabel}}, static_cast<double>(ns) / 1e9);
            return ok;
        };
        auto countGpu = [&](GpuFlowsStatus::Source source, char const* label) {
            gpuFlowsStatus().countInput(camera, source);
            engine_.metrics().inc("gpu_flow_record_grains_total", {{"camera", cameraLabel}, {"source", label}});
        };
        // A grain of an input recorded from its GPU copy (IMPLEMENTATION_PLAN.md 83): the slot first; the host grain
        // only when the copy cannot serve it and RAM holds it valid. Never waits when behind, never queues work.
        enum class Took
        {
            Recorded, // stored (from the copy or the host grain)
            Passed,   // not recordable (a gap, counted; or never written): on to the next grain
            Wait,     // not there yet in either: look again later
            Closed,   // the reader failed and was closed
        };
        auto copyGrain = [&]() -> Took {
            auto const grain = input.next;
            auto const tai = mxlIndexToTimestamp(&rate, grain);
            auto const got = input.gpu->wait(grain, grain == last ? kGpuWaitNs : 0);
            if (got.waitedNs > 100'000)
            {
                gpuFlowsStatus().countWait(camera, static_cast<double>(got.waitedNs) / 1e6);
                engine_.metrics().inc("gpu_flow_record_waits_total", {{"camera", cameraLabel}});
            }
            bool overwritten = false;
            bool reencode = false;
            if (got.got == GpuFlowReader::Got::Ok && input.gpu->grainSize() >= v210Size(cfg.format.width, cfg.format.height))
            {
                // Copied out of the slot (the unpack), checked, and only then encoded: an overwritten slot costs no encode.
                bool const staged = timed([&] { return engine_.stageDeviceGrain(got.address); });
                if (staged && input.gpu->check(grain))
                {
                    if (withAudio)
                    {
                        auto pcm = readAudio(grain);
                        watchAudio(!pcm.empty());
                        engine_.ingestAudio(camera, tai, std::move(pcm), cfg.audioChannels);
                    }
                    if (timed([&] { return engine_.ingestStaged(camera, phase, tai); }))
                    {
                        countGpu(GpuFlowsStatus::Source::Copy, "gpu");
                        if (input.hostDemand.served())
                        {
                            input.gpu->wantHost(false);
                        }
                        // A new filler (agent restart, takeover) is logged as a change.
                        bool const filler = input.gpu->generation() != input.gpuGeneration;
                        input.gpuGeneration = input.gpu->generation();
                        gpuState("on", {}, input.flowId, input.gpu->generation(), input.gpu->imports(), filler);
                        recorded();
                        return Took::Recorded;
                    }
                    reencode = true;
                }
                else if (staged)
                {
                    overwritten = true;
                    gpuFlowsStatus().countInput(camera, GpuFlowsStatus::Source::Overwritten);
                }
            }
            // The copy does not serve this grain: gone from the ring (or overwritten while copied), not there yet, or
            // no copy. RAM may: ask its writer for host grains (one that writes them on demand), then look.
            bool const gone = got.got == GpuFlowReader::Got::TooLate || overwritten;
            auto const head = got.got == GpuFlowReader::Got::NotYet ? input.gpu->head() : UINT64_MAX;
            bool const passed = head != UINT64_MAX && head > grain;
            if (input.hostDemand.fellBack())
            {
                input.gpu->wantHost(true);
            }
            mxlGrainInfo info{};
            std::uint8_t* payload = nullptr;
            auto const status = mxlFlowReaderGetGrainNonBlocking(input.reader, grain, &info, &payload);
            bool const valid = status == MXL_STATUS_OK && payload != nullptr && (info.flags & MXL_GRAIN_FLAG_INVALID) == 0 &&
                               info.grainSize >= v210Size(cfg.format.width, cfg.format.height);
            if (valid)
            {
                if (withAudio)
                {
                    auto pcm = readAudio(grain);
                    watchAudio(!pcm.empty());
                    engine_.ingestAudio(camera, tai, std::move(pcm), cfg.audioChannels);
                }
                timed([&] {
                    engine_.ingestV210(camera, phase, tai, payload, info.grainSize, false);
                    return true;
                });
                countGpu(GpuFlowsStatus::Source::Host, "host");
                if (reencode)
                {
                    gpuFlowsStatus().countInput(camera, GpuFlowsStatus::Source::Reencode);
                }
                gpuState(input.gpu->attached() || input.gpuGeneration != 0 ? "fallback" : "waiting", input.gpu->lastStatus(), input.flowId,
                    input.gpu->generation(), input.gpu->imports());
                recorded();
                return Took::Recorded;
            }
            if (status != MXL_STATUS_OK && status != MXL_ERR_OUT_OF_RANGE_TOO_LATE && status != MXL_ERR_OUT_OF_RANGE_TOO_EARLY)
            {
                close(input, true);
                engine_.setRouteState(camera, phase, true, route, "waiting");
                return Took::Closed;
            }
            if (status == MXL_STATUS_OK)
            {
                input.wait.read();
            }
            bool const young = !input.gpu->attached() && mxlGetTime() < input.gpuCreatedNs + kGpuConnectNs;
            if (status == MXL_ERR_OUT_OF_RANGE_TOO_EARLY)
            {
                // Not committed on the host yet. A writer that started or resumed after it never writes it (its head
                // is past it): not a drop, as on the host path. Otherwise it comes (in the copy or in RAM).
                mxlFlowRuntimeInfo runtime{};
                if (mxlFlowReaderGetRuntimeInfo(input.reader, &runtime) == MXL_STATUS_OK && runtime.headIndex != MXL_UNDEFINED_INDEX &&
                    runtime.headIndex > grain && mxlFlowReaderGetGrainNonBlocking(input.reader, grain, &info, &payload) == MXL_ERR_OUT_OF_RANGE_TOO_EARLY)
                {
                    ++watch.skipped;
                    return Took::Passed;
                }
                input.wait.wait(mxlGetTime());
                return Took::Wait;
            }
            if (status == MXL_STATUS_OK && !gone && !passed && (got.got == GpuFlowReader::Got::NotYet || young))
            {
                // Committed invalid on the host (a GPU-only writer) and not yet in the copy: it comes there.
                return Took::Wait;
            }
            if (status == MXL_ERR_OUT_OF_RANGE_TOO_LATE && !input.wait.lateIsDrop(mxlGetTime(), input.historyNs) && !gone)
            {
                // Before the writer started: never written (as on the host path).
                return Took::Passed;
            }
            // Neither has it: a gap, counted (record_dropped_total), never waited for.
            char const* reason = gone ? "ring" : status == MXL_STATUS_OK ? "invalid" : "missing";
            engine_.countDropped(camera, 1);
            countGpu(GpuFlowsStatus::Source::Gap, "gap");
            logGaps(input.gaps.add(grain, 1, reason));
            ++watch.skipped;
            return Took::Passed;
        };
        for (; input.next <= last; ++input.next)
        {
            if (input.gpu)
            {
                auto const took = copyGrain();
                if (took == Took::Recorded || took == Took::Passed)
                {
                    continue;
                }
                break;
            }
            mxlGrainInfo info{};
            std::uint8_t* payload = nullptr;
            // Progressive: grain `next` is the frame. Interlaced: grains 2·next (the first, top field) and
            // 2·next + 1 are woven into input.frame; `grain` is the one that was not readable.
            auto grain = input.interlaced ? 2 * input.next : input.next;
            auto status = mxlFlowReaderGetGrainNonBlocking(input.reader, grain, &info, &payload);
            bool valid = status == MXL_STATUS_OK && payload != nullptr && (info.flags & MXL_GRAIN_FLAG_INVALID) == 0;
            if (input.interlaced && status == MXL_STATUS_OK)
            {
                for (int field = 0; field < 2 && status == MXL_STATUS_OK; ++field)
                {
                    if (field == 1)
                    {
                        ++grain;
                        status = mxlFlowReaderGetGrainNonBlocking(input.reader, grain, &info, &payload);
                        valid = valid && status == MXL_STATUS_OK && payload != nullptr && (info.flags & MXL_GRAIN_FLAG_INVALID) == 0;
                    }
                    valid = valid && info.grainSize >= input.frame.size() / 2;
                    if (valid)
                    {
                        weaveField(payload, rowBytes, cfg.format.height, fieldParity(grain, false), input.frame.data());
                    }
                }
            }
            if (status == MXL_ERR_OUT_OF_RANGE_TOO_LATE)
            {
                // Gone from the history. Not a drop when the reader was waiting for it: the
                // writer started (or resumed) after it, so it was never written.
                if (input.wait.lateIsDrop(mxlGetTime(), input.historyNs))
                {
                    engine_.countDropped(camera, 1);
                    // Logged per run of them, as the GPU path's gaps.
                    logGaps(input.gaps.add(input.next, 1, "history"));
                }
                continue;
            }
            if (status == MXL_ERR_OUT_OF_RANGE_TOO_EARLY)
            {
                // Still incomplete although the writer's head is past it: a writer that started
                // or resumed after this grain never writes it (one that moves on marks a grain
                // it gave up as invalid). Skip it instead of waiting until the history drops it.
                mxlFlowRuntimeInfo runtime{};
                if (mxlFlowReaderGetRuntimeInfo(input.reader, &runtime) == MXL_STATUS_OK && runtime.headIndex > grain &&
                    mxlFlowReaderGetGrainNonBlocking(input.reader, grain, &info, &payload) == MXL_ERR_OUT_OF_RANGE_TOO_EARLY)
                {
                    ++watch.skipped;
                    continue;
                }
                input.wait.wait(mxlGetTime());
                break;
            }
            if (status != MXL_STATUS_OK)
            {
                close(input, true);
                engine_.setRouteState(camera, phase, true, route, "waiting");
                break;
            }
            input.wait.read();
            if (valid)
            {
                if (withAudio)
                {
                    // Taken by the next frame this phase stores, which is this grain's.
                    auto pcm = readAudio(input.next);
                    watchAudio(!pcm.empty());
                    engine_.ingestAudio(camera, mxlIndexToTimestamp(&rate, input.next), std::move(pcm), cfg.audioChannels);
                }
                if (input.interlaced)
                {
                    engine_.ingestV210(camera, phase, mxlIndexToTimestamp(&rate, input.next), input.frame.data(), input.frame.size());
                }
                else
                {
                    timed([&] {
                        engine_.ingestV210(camera, phase, mxlIndexToTimestamp(&rate, input.next), payload, info.grainSize, false);
                        return true;
                    });
                }
                recorded();
            }
            else
            {
                ++watch.skipped;
            }
        }
        if (!read)
        {
            stalled(input.reader != nullptr);
        }
        return read;
    };
    // The thread's GPU state before the first grain (IMPLEMENTATION_PLAN.md 83).
    if (engine_.recordsOnGpu() && cameraCfg.record)
    {
        gpuWarmRecorder(cfg.format.width, cfg.format.height, cfg.jpegQuality);
    }
    while (run_.load())
    {
        if (!step())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    close(input, true);
    close(audio, false);
#else
    (void)engine_;
    (void)camera;
    (void)phase;
#endif
}
} // namespace replay
