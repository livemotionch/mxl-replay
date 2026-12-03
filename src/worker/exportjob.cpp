#include "worker/exportjob.hpp"

#include "flow/cuda_flow.hpp"
#include "media/picture.hpp"
#include "ops/exporter.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
}

#include <algorithm>

namespace replay::worker
{
std::vector<std::string> availableExportFormats()
{
    std::vector<std::string> formats;
    if (avcodec_find_encoder_by_name("libx264") != nullptr || avcodec_find_encoder_by_name("h264_nvenc") != nullptr)
    {
        formats.emplace_back("mp4");
    }
    if (avcodec_find_encoder_by_name("prores") != nullptr || avcodec_find_encoder_by_name("prores_ks") != nullptr)
    {
        formats.emplace_back("prores");
    }
    return formats;
}

bool exportGpuAvailable()
{
    return cudaFlowAvailable();
}

void prepareExportThread()
{
    if (cudaFlowAvailable())
    {
        gpuPrepareThread(GpuPriority::Flow);
    }
}

std::string exportFileExtension(std::string const& format)
{
    return exportExtension(parseExportFormat(format));
}

ExportFrameBuilder::ExportFrameBuilder(ExportSpec const& spec, ExportSourceReader read, bool gpu, std::string cacheTag)
    : spec_(spec)
    , read_(std::move(read))
    , gpu_(gpu && spec.codec == "jpeg")
    , cacheTag_(std::move(cacheTag))
    , silence_(spec.samplesPerFrame() * static_cast<std::size_t>(std::max(1, spec.audioChannels)), 0.f)
{
}

bool ExportFrameBuilder::source(std::string const& key, std::string& cachedKey, std::vector<std::uint8_t>& cached, std::string& error)
{
    if (cachedKey == key && !cached.empty())
    {
        return true;
    }
    // The other slot may hold it (B of one frame is A of the next).
    if (key == keyA_ && !bytesA_.empty() && &cached != &bytesA_)
    {
        cached = bytesA_;
    }
    else if (key == keyB_ && !bytesB_.empty() && &cached != &bytesB_)
    {
        cached = bytesB_;
    }
    else if (!read_(key, cached) || cached.empty())
    {
        cachedKey.clear();
        cached.clear();
        error = "source \"" + key + "\" is missing";
        return false;
    }
    cachedKey = key;
    return true;
}

bool ExportFrameBuilder::picture(std::size_t n, std::vector<std::uint8_t>& out, std::string& error)
{
    if (n >= spec_.frames.size())
    {
        error = "no frame " + std::to_string(n);
        return false;
    }
    auto const& frame = spec_.frames[n];
    auto const pick = frame.b && frame.phase ? blendPick(*frame.phase) : BlendPick::A;
    if (pick == BlendPick::B)
    {
        if (!source(*frame.b, keyB_, bytesB_, error))
        {
            return false;
        }
        out = bytesB_;
        return true;
    }
    if (!source(frame.a, keyA_, bytesA_, error))
    {
        return false;
    }
    if (pick == BlendPick::A)
    {
        out = bytesA_;
        return true;
    }
    if (!source(*frame.b, keyB_, bytesB_, error))
    {
        return false;
    }
    double const phase = *frame.phase;
    // As Engine::runExport: the GPU first (nvJPEG decode, blend, encode at the quality), else the CPU, else A.
    std::vector<std::uint8_t> mixed;
    if (gpu_)
    {
        GpuPicture rendered;
        if (gpuRenderFromJpeg(bytesA_.data(), bytesA_.size(), cacheTag_ + ":" + frame.a, bytesB_.data(), bytesB_.size(), cacheTag_ + ":" + *frame.b,
                static_cast<float>(phase), nullptr, spec_.width, spec_.height, rendered))
        {
            mixed = gpuEncodeLast(spec_.quality);
        }
    }
    if (mixed.empty())
    {
        PictureSettings settings;
        settings.codec = spec_.codec == "vmx" ? PictureCodec::Vmx : PictureCodec::Jpeg;
        settings.jpegQuality = spec_.quality;
        mixed = blendPictures422(bytesA_.data(), bytesA_.size(), bytesB_.data(), bytesB_.size(), phase, settings);
    }
    if (mixed.empty())
    {
        ++blendFallbacks_;
        out = bytesA_;
        return true;
    }
    out = std::move(mixed);
    return true;
}

bool ExportFrameBuilder::audio(std::size_t n, std::vector<float>& out, std::string& error)
{
    if (!spec_.audio)
    {
        out = silence_;
        return true;
    }
    std::vector<std::uint8_t> bytes;
    if (!read_(exportAudioKey(n), bytes))
    {
        error = "the audio of frame " + std::to_string(n) + " is missing";
        return false;
    }
    if (!audioFromBytes(bytes, out))
    {
        error = "the audio of frame " + std::to_string(n) + " is not float32";
        return false;
    }
    if (out.empty())
    {
        // A frame without audio (a rendered clip stores none): silence, so the file always has its audio track.
        out = silence_;
    }
    return true;
}

bool runExportJob(ExportSpec const& spec, std::string const& path, ExportSourceReader const& read, bool gpu, std::string const& cacheTag,
    ExportRun const& run, std::string& error)
{
    ClipExporter::Options options;
    bool known = false;
    options.format = parseExportFormat(spec.format, &known);
    if (!known)
    {
        error = "unknown format " + spec.format;
        return false;
    }
    options.width = spec.width;
    options.height = spec.height;
    options.fpsNum = spec.fpsNum;
    options.fpsDen = spec.fpsDen;
    options.audioChannels = spec.audioChannels;
    options.allowGpu = spec.allowGpu;
    ClipExporter exporter;
    if (!exporter.open(path, options, error))
    {
        return false;
    }
    if (run.opened)
    {
        run.opened(exporter.encoder());
    }
    ExportFrameBuilder builder(spec, read, gpu, cacheTag);
    std::vector<std::uint8_t> picture;
    std::vector<float> audio;
    for (std::size_t n = 0; n < spec.frames.size(); ++n)
    {
        if (run.keepGoing && !run.keepGoing())
        {
            exporter.abort();
            error = "cancelled";
            return false;
        }
        if (!builder.picture(n, picture, error) || !builder.audio(n, audio, error) || !exporter.frame(picture, audio, error))
        {
            exporter.abort();
            return false;
        }
        if (run.progress)
        {
            run.progress(n + 1);
        }
    }
    if (!exporter.finish(error))
    {
        exporter.abort();
        return false;
    }
    return true;
}
} // namespace replay::worker
