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
    // How long a recorder waits for a grain in its GPU copy (REPLAY_GPU_FLOWS) before it takes the host grain.
    constexpr std::uint64_t kGpuWaitNs = 2'000'000;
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
    };
    Input input;
    // GPU flows: the camera's state in the status (phase 1 only), logged when it changes.
    auto const& cameraCfg = cfg.cameras[static_cast<std::size_t>(std::clamp(camera, 1, static_cast<int>(cfg.cameras.size())) - 1)];
    auto gpuState = [&](std::string const& state, std::string const& reason, std::string const& flow, std::uint64_t generation, std::uint64_t imports,
                        bool changed = false) {
        if (!gpuFlows_ || phase != 1)
        {
            return;
        }
        auto const previous = gpuFlowsStatus().setInput(camera, state, reason, flow, generation, imports);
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
    auto close = [&](Input& open, bool pinned) {
        if (open.reader != nullptr)
        {
            if (pinned)
            {
                // The encoder page-locked this reader's grains; unlock before they are unmapped.
                gpuReleaseHostMemory();
            }
            mxlReleaseFlowReader(open.instance, open.reader);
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
                    input.gpu = GpuFlowReader::create(input.domainPath, route.flowId, error);
                    why = input.gpu ? nullptr : "reader_failed";
                }
                if (input.gpu)
                {
                    gpuState("waiting", {}, route.flowId, 0, 0);
                }
                else
                {
                    gpuState("host", error.empty() ? why : std::string(why) + ": " + error, route.flowId, 0, 0);
                }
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
        // Stay two grains behind the current index, as before, and read every grain since the last one.
        auto const now = mxlTimestampToIndex(&rate, mxlGetTime());
        auto const last = now > 2 ? now - 2 : now;
        if (input.next == 0 || input.next > last + 1)
        {
            input.next = last;
        }
        bool read = false;
        for (; input.next <= last; ++input.next)
        {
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
                else if (input.gpu)
                {
                    // The grain from the GPU copy: wait (briefly: the host grain is complete, the agent uploads it
                    // within a millisecond) before, check after the encode; otherwise the host grain as before.
                    DeviceGrain device;
                    auto const grain = input.next;
                    device.address = input.gpu->wait(grain, kGpuWaitNs);
                    if (device.address != 0 && input.gpu->grainSize() != info.grainSize)
                    {
                        device.address = 0;
                    }
                    if (device.address != 0)
                    {
                        device.valid = [&input, grain] { return input.gpu->check(grain); };
                    }
                    engine_.ingestV210(camera, phase, mxlIndexToTimestamp(&rate, grain), payload, info.grainSize, &device);
                    auto const source = device.used ? GpuFlowsStatus::Source::Gpu : device.address != 0 ? GpuFlowsStatus::Source::Fallback
                                                                                                   : GpuFlowsStatus::Source::Host;
                    gpuFlowsStatus().countInput(camera, source);
                    engine_.metrics().inc("gpu_flow_record_grains_total",
                        {{"camera", std::to_string(camera)},
                            {"source", source == GpuFlowsStatus::Source::Gpu ? "gpu" : source == GpuFlowsStatus::Source::Host ? "host" : "fallback"}});
                    if (device.used)
                    {
                        // A new filler (agent restart, takeover) is logged as a change.
                        bool const filler = input.gpu->generation() != input.gpuGeneration;
                        input.gpuGeneration = input.gpu->generation();
                        gpuState("on", {}, input.flowId, input.gpu->generation(), input.gpu->imports(), filler);
                    }
                    else
                    {
                        gpuState(input.gpu->attached() || input.gpuGeneration != 0 ? "fallback" : "waiting", input.gpu->lastStatus(), input.flowId,
                            input.gpu->generation(), input.gpu->imports());
                    }
                }
                else
                {
                    engine_.ingestV210(camera, phase, mxlIndexToTimestamp(&rate, input.next), payload, info.grainSize);
                }
                engine_.setRouteState(camera, phase, true, route, "running");
                read = true;
                if (auto const gap = watch.recorded(mxlGetTime()); gap != 0)
                {
                    auto fields = where;
                    fields.emplace_back("gap_ms", std::to_string(gap / 1000000));
                    logInfo("recording_resumed", fields);
                }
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
