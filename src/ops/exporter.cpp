// SPDX-License-Identifier: GPL-3.0-or-later
// Clip exports (SPECIFICATION.md §7.5): a clip's stored pictures and audio into an MP4 (H.264 + AAC) or a MOV
// (ProRes 422 HQ + PCM), with FFmpeg. MP4 on the GPU where there is one: nvJPEG decodes each stored picture into the
// encoder's CUDA frame, NVENC encodes it there; nothing but the bitstream crosses to the host.
// Copyright (C) 2026 the mxl-replay authors

#include "ops/exporter.hpp"

#include "flow/cuda_flow.hpp"
#include "media/frame.hpp"
#include "media/mosaic.hpp"
#include "media/picture.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#if defined(REPLAY_WITH_CUDA)
#include <libavutil/hwcontext_cuda.h>
#endif
}

#include <algorithm>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <future>
#include <thread>

namespace replay
{
namespace
{
std::string avText(int code)
{
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, text, sizeof(text));
    return text;
}

// x264's instruction sets, without AVX-512, on a CPU that has it; nullptr elsewhere (x264 detects them itself).
// x264 (core 164 r3108, Ubuntu 24.04) does not always code the same pictures the same way with its AVX-512
// functions: on the Xeon Gold 5315Y of the GPU test VM the same frames gave another I-frame QP now and then, depending
// on what the thread had run before (the exports of a worker and of the replay differed). Without AVX-512 every
// export of the same frames is the same file. The names are what x264 reports on that CPU minus AVX512; a CPU with
// AVX-512 has all of them. (x264 sets the named flags as given, so the list must not name one the CPU lacks.)
char const* x264AsmFlags()
{
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static bool const avx512 = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("avx2") &&
               __builtin_cpu_supports("fma") && __builtin_cpu_supports("bmi2");
    }();
    return avx512 ? "asm=MMX2,SSE2Fast,SSSE3,SSE4.2,AVX,FMA3,BMI2,AVX2" : nullptr;
#else
    return nullptr;
#endif
}
} // namespace

char const* exportFormatName(ExportFormat format)
{
    return format == ExportFormat::ProRes ? "prores" : "mp4";
}

char const* exportExtension(ExportFormat format)
{
    return format == ExportFormat::ProRes ? "mov" : "mp4";
}

ExportFormat parseExportFormat(std::string const& text, bool* ok)
{
    if (ok != nullptr)
    {
        *ok = text == "mp4" || text == "prores";
    }
    return text == "prores" ? ExportFormat::ProRes : ExportFormat::Mp4;
}

struct ClipExporter::Impl
{
    Options options;
    std::string path;
    std::string partPath;
    AVFormatContext* out = nullptr;
    AVCodecContext* video = nullptr;
    AVCodecContext* audio = nullptr;
    AVStream* videoStream = nullptr;
    AVStream* audioStream = nullptr;
    AVBufferRef* device = nullptr;
    AVBufferRef* frames = nullptr;
    AVPacket* packet = nullptr;
    std::string encoderName;
    bool nvenc = false;
    std::int64_t videoPts = 0;
    std::int64_t audioPts = 0;
    int audioOutChannels = 2;
    // Interleaved float samples not encoded yet (AAC takes fixed frames of 1024).
    std::vector<float> pendingAudio;
    // ProRes: pictures decoded ahead on other threads, encoded in order.
    struct Decoded
    {
        std::future<Frame10> picture;
        std::vector<float> audio;
    };
    std::deque<Decoded> ahead;

    ~Impl()
    {
        close();
    }

    void close()
    {
        ahead.clear();
        if (out != nullptr)
        {
            if (out->pb != nullptr)
            {
                avio_closep(&out->pb);
            }
            avformat_free_context(out);
            out = nullptr;
        }
        avcodec_free_context(&video);
        avcodec_free_context(&audio);
        av_buffer_unref(&frames);
        av_buffer_unref(&device);
        av_packet_free(&packet);
    }

    bool drain(AVCodecContext* ctx, AVStream* stream, std::string& error)
    {
        while (true)
        {
            int const rc = avcodec_receive_packet(ctx, packet);
            if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF)
            {
                return true;
            }
            if (rc < 0)
            {
                error = "encode: " + avText(rc);
                return false;
            }
            av_packet_rescale_ts(packet, ctx->time_base, stream->time_base);
            packet->stream_index = stream->index;
            int const written = av_interleaved_write_frame(out, packet);
            av_packet_unref(packet);
            if (written < 0)
            {
                error = "write: " + avText(written);
                return false;
            }
        }
    }

    bool send(AVCodecContext* ctx, AVStream* stream, AVFrame* frame, std::string& error)
    {
        int const rc = avcodec_send_frame(ctx, frame);
        if (rc < 0 && rc != AVERROR_EOF)
        {
            error = "encode: " + avText(rc);
            return false;
        }
        return drain(ctx, stream, error);
    }

    AVCodecContext* videoContext(AVCodec const* codec)
    {
        AVCodecContext* ctx = avcodec_alloc_context3(codec);
        ctx->width = options.width;
        ctx->height = options.height;
        ctx->time_base = AVRational{options.fpsDen, options.fpsNum};
        ctx->framerate = AVRational{options.fpsNum, options.fpsDen};
        ctx->sample_aspect_ratio = AVRational{1, 1};
        ctx->colorspace = AVCOL_SPC_BT709;
        ctx->color_primaries = AVCOL_PRI_BT709;
        ctx->color_trc = AVCOL_TRC_BT709;
        ctx->color_range = AVCOL_RANGE_MPEG;
        if ((out->oformat->flags & AVFMT_GLOBALHEADER) != 0)
        {
            ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        }
        return ctx;
    }

    // h264_nvenc on CUDA frames in the process's own context. Empty when open, else why not.
    std::string openNvenc()
    {
#if defined(REPLAY_WITH_CUDA)
        AVCodec const* codec = avcodec_find_encoder_by_name("h264_nvenc");
        void* cuda = gpuContext();
        if (codec == nullptr || cuda == nullptr)
        {
            return codec == nullptr ? "h264_nvenc is not in this FFmpeg build" : "no CUDA context";
        }
        device = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_CUDA);
        static_cast<AVCUDADeviceContext*>(reinterpret_cast<AVHWDeviceContext*>(device->data)->hwctx)->cuda_ctx = static_cast<CUcontext>(cuda);
        int rc = av_hwdevice_ctx_init(device);
        if (rc < 0)
        {
            return "CUDA device: " + avText(rc);
        }
        frames = av_hwframe_ctx_alloc(device);
        auto* pool = reinterpret_cast<AVHWFramesContext*>(frames->data);
        pool->format = AV_PIX_FMT_CUDA;
        pool->sw_format = AV_PIX_FMT_NV12;
        pool->width = options.width;
        pool->height = options.height;
        rc = av_hwframe_ctx_init(frames);
        if (rc < 0)
        {
            return "CUDA frames: " + avText(rc);
        }
        video = videoContext(codec);
        video->pix_fmt = AV_PIX_FMT_CUDA;
        video->hw_frames_ctx = av_buffer_ref(frames);
        video->gop_size = std::max(1, options.fpsNum / std::max(1, options.fpsDen));
        video->max_b_frames = 0;
        // Constant quality, high: a clip for sharing that still looks like the source (about 25–40 Mbit/s at 1080p50).
        AVDictionary* dict = nullptr;
        av_dict_set(&dict, "preset", "p5", 0);
        av_dict_set(&dict, "tune", "hq", 0);
        av_dict_set(&dict, "rc", "vbr", 0);
        av_dict_set(&dict, "cq", "19", 0);
        av_dict_set(&dict, "profile", "high", 0);
        video->bit_rate = 0;
        video->rc_max_rate = 60'000'000;
        video->rc_buffer_size = 120'000'000;
        rc = avcodec_open2(video, codec, &dict);
        av_dict_free(&dict);
        if (rc < 0)
        {
            avcodec_free_context(&video);
            return "h264_nvenc: " + avText(rc);
        }
        nvenc = true;
        encoderName = "nvenc";
        return {};
#else
        return "built without CUDA";
#endif
    }

    bool openX264(std::string& error)
    {
        AVCodec const* codec = avcodec_find_encoder_by_name("libx264");
        if (codec == nullptr)
        {
            error = "no H.264 encoder (NVENC unavailable and libx264 not in this FFmpeg build)";
            return false;
        }
        video = videoContext(codec);
        video->pix_fmt = AV_PIX_FMT_NV12;
        video->thread_count = 0;
        AVDictionary* dict = nullptr;
        av_dict_set(&dict, "preset", "veryfast", 0);
        av_dict_set(&dict, "crf", "18", 0);
        if (char const* const asmFlags = x264AsmFlags())
        {
            av_dict_set(&dict, "x264-params", asmFlags, 0);
        }
        int const rc = avcodec_open2(video, codec, &dict);
        av_dict_free(&dict);
        if (rc < 0)
        {
            error = "libx264: " + avText(rc);
            return false;
        }
        encoderName = "x264";
        return true;
    }

    bool openProRes(std::string& error)
    {
        // FFmpeg's "prores" (Anatoliy's encoder) is several times faster than prores_ks at the same profile.
        AVCodec const* codec = avcodec_find_encoder_by_name("prores");
        if (codec == nullptr)
        {
            codec = avcodec_find_encoder_by_name("prores_ks");
        }
        if (codec == nullptr)
        {
            error = "no ProRes encoder in this FFmpeg build";
            return false;
        }
        video = videoContext(codec);
        video->pix_fmt = AV_PIX_FMT_YUV422P10LE;
        video->thread_count = 0;
        video->profile = 3; // HQ
        int const rc = avcodec_open2(video, codec, nullptr);
        if (rc < 0)
        {
            error = "ProRes: " + avText(rc);
            return false;
        }
        encoderName = "prores";
        return true;
    }

    bool openAudio(std::string& error)
    {
        bool const aac = options.format == ExportFormat::Mp4;
        AVCodec const* codec = avcodec_find_encoder(aac ? AV_CODEC_ID_AAC : AV_CODEC_ID_PCM_S24LE);
        if (codec == nullptr)
        {
            error = aac ? "no AAC encoder" : "no PCM encoder";
            return false;
        }
        audioOutChannels = aac ? std::min(2, options.audioChannels) : options.audioChannels;
        audio = avcodec_alloc_context3(codec);
        audio->sample_rate = 48000;
        av_channel_layout_default(&audio->ch_layout, audioOutChannels);
        audio->sample_fmt = aac ? AV_SAMPLE_FMT_FLTP : AV_SAMPLE_FMT_S32;
        audio->time_base = AVRational{1, 48000};
        if (aac)
        {
            audio->bit_rate = 320'000;
        }
        else
        {
            audio->bits_per_raw_sample = 24;
        }
        if ((out->oformat->flags & AVFMT_GLOBALHEADER) != 0)
        {
            audio->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        }
        int const rc = avcodec_open2(audio, codec, nullptr);
        if (rc < 0)
        {
            error = "audio encoder: " + avText(rc);
            return false;
        }
        return true;
    }

    // Encodes whole audio frames of the pending samples (all of them when `flush`).
    bool encodeAudio(bool flush, std::string& error)
    {
        int const in = std::max(1, options.audioChannels);
        int const outCh = audioOutChannels;
        int const frameSize = audio->frame_size > 0 ? audio->frame_size : 1024;
        while (true)
        {
            auto const available = static_cast<int>(pendingAudio.size() / static_cast<std::size_t>(in));
            if (available == 0 || (available < frameSize && !flush))
            {
                return true;
            }
            int const n = audio->frame_size > 0 ? std::min(frameSize, available) : available;
            AVFrame* frame = av_frame_alloc();
            frame->nb_samples = n;
            frame->format = audio->sample_fmt;
            av_channel_layout_copy(&frame->ch_layout, &audio->ch_layout);
            frame->sample_rate = 48000;
            if (av_frame_get_buffer(frame, 0) < 0)
            {
                av_frame_free(&frame);
                error = "no memory for audio";
                return false;
            }
            for (int i = 0; i < n; ++i)
            {
                for (int c = 0; c < outCh; ++c)
                {
                    float const v = std::clamp(pendingAudio[static_cast<std::size_t>(i * in + std::min(c, in - 1))], -1.f, 1.f);
                    if (audio->sample_fmt == AV_SAMPLE_FMT_FLTP)
                    {
                        reinterpret_cast<float*>(frame->data[c])[i] = v;
                    }
                    else
                    {
                        reinterpret_cast<std::int32_t*>(frame->data[0])[i * outCh + c] = static_cast<std::int32_t>(std::lround(v * 2147483392.0));
                    }
                }
            }
            pendingAudio.erase(pendingAudio.begin(), pendingAudio.begin() + static_cast<std::ptrdiff_t>(n) * in);
            frame->pts = audioPts;
            audioPts += n;
            bool const ok = send(audio, audioStream, frame, error);
            av_frame_free(&frame);
            if (!ok)
            {
                return false;
            }
        }
    }

    bool encodeFrame10(Frame10 const& picture, std::string& error)
    {
        AVFrame* frame = av_frame_alloc();
        frame->format = video->pix_fmt;
        frame->width = options.width;
        frame->height = options.height;
        if (av_frame_get_buffer(frame, 0) < 0)
        {
            av_frame_free(&frame);
            error = "no memory for a picture";
            return false;
        }
        if (video->pix_fmt == AV_PIX_FMT_YUV422P10LE)
        {
            // Frame10 is 10-bit 4:2:2 already: rows copied.
            int const cw = options.width / 2;
            for (int y = 0; y < options.height; ++y)
            {
                std::copy_n(&picture.y[static_cast<std::size_t>(y * picture.width)], options.width,
                    reinterpret_cast<std::uint16_t*>(frame->data[0] + y * frame->linesize[0]));
                std::copy_n(&picture.cb[static_cast<std::size_t>(y * (picture.width / 2))], cw,
                    reinterpret_cast<std::uint16_t*>(frame->data[1] + y * frame->linesize[1]));
                std::copy_n(&picture.cr[static_cast<std::size_t>(y * (picture.width / 2))], cw,
                    reinterpret_cast<std::uint16_t*>(frame->data[2] + y * frame->linesize[2]));
            }
        }
        else
        {
            frameToNv12Planes(picture, frame->data[0], frame->linesize[0], frame->data[1], frame->linesize[1]);
        }
        frame->pts = videoPts++;
        bool const ok = send(video, videoStream, frame, error);
        av_frame_free(&frame);
        return ok;
    }

    bool takeAhead(std::string& error)
    {
        auto next = std::move(ahead.front());
        ahead.pop_front();
        Frame10 const picture = next.picture.get();
        if (picture.empty() || picture.width != options.width || picture.height != options.height)
        {
            error = "a stored picture could not be decoded";
            return false;
        }
        if (!encodeFrame10(picture, error))
        {
            return false;
        }
        pendingAudio.insert(pendingAudio.end(), next.audio.begin(), next.audio.end());
        return encodeAudio(false, error);
    }
};

ClipExporter::ClipExporter()
    : impl_(std::make_unique<Impl>())
{
}

ClipExporter::~ClipExporter()
{
    abort();
}

std::string ClipExporter::encoder() const
{
    return impl_->encoderName;
}

bool ClipExporter::open(std::string const& path, Options const& options, std::string& error)
{
    auto& d = *impl_;
    d.options = options;
    d.path = path;
    d.partPath = path + ".part";
    bool const prores = options.format == ExportFormat::ProRes;
    int rc = avformat_alloc_output_context2(&d.out, nullptr, prores ? "mov" : "mp4", d.partPath.c_str());
    if (rc < 0 || d.out == nullptr)
    {
        error = "output: " + avText(rc);
        return false;
    }
    if (prores)
    {
        if (!d.openProRes(error))
        {
            return false;
        }
    }
    else
    {
        std::string why = options.allowGpu ? d.openNvenc() : std::string("REPLAY_PREVIEW_ENCODER=x264");
        if (!why.empty() && !d.openX264(error))
        {
            error += " (NVENC: " + why + ")";
            return false;
        }
    }
    d.videoStream = avformat_new_stream(d.out, nullptr);
    avcodec_parameters_from_context(d.videoStream->codecpar, d.video);
    d.videoStream->time_base = d.video->time_base;
    d.videoStream->avg_frame_rate = d.video->framerate;
    if (options.audioChannels > 0)
    {
        if (!d.openAudio(error))
        {
            return false;
        }
        d.audioStream = avformat_new_stream(d.out, nullptr);
        avcodec_parameters_from_context(d.audioStream->codecpar, d.audio);
        d.audioStream->time_base = d.audio->time_base;
    }
    rc = avio_open(&d.out->pb, d.partPath.c_str(), AVIO_FLAG_WRITE);
    if (rc < 0)
    {
        error = "cannot write " + d.partPath + ": " + avText(rc);
        return false;
    }
    AVDictionary* dict = nullptr;
    // Playable while it downloads from the start: the index first.
    av_dict_set(&dict, "movflags", "+faststart", 0);
    rc = avformat_write_header(d.out, &dict);
    av_dict_free(&dict);
    if (rc < 0)
    {
        error = "header: " + avText(rc);
        return false;
    }
    d.packet = av_packet_alloc();
    return true;
}

bool ClipExporter::frame(std::vector<std::uint8_t> const& picture, std::vector<float> const& audio, std::string& error)
{
    auto& d = *impl_;
    if (d.video == nullptr)
    {
        error = "not open";
        return false;
    }
#if defined(REPLAY_WITH_CUDA)
    if (d.nvenc)
    {
        AVFrame* frame = av_frame_alloc();
        if (av_hwframe_get_buffer(d.frames, frame, 0) < 0 ||
            !gpuJpegToNv12(picture.data(), picture.size(), frame->data[0], frame->linesize[0], frame->data[1], frame->linesize[1], d.options.width,
                d.options.height))
        {
            av_frame_free(&frame);
            error = "a stored picture could not be decoded on the GPU";
            return false;
        }
        frame->pts = d.videoPts++;
        bool const ok = d.send(d.video, d.videoStream, frame, error);
        av_frame_free(&frame);
        if (!ok)
        {
            return false;
        }
        if (d.audio != nullptr)
        {
            d.pendingAudio.insert(d.pendingAudio.end(), audio.begin(), audio.end());
            return d.encodeAudio(false, error);
        }
        return true;
    }
#endif
    // On the CPU: decoded on other threads ahead of the encoder (libjpeg-turbo takes ~10 ms a picture).
    Impl::Decoded next;
    next.picture = std::async(std::launch::async, [picture] {
        Frame10 decoded;
        if (!decodePicture422(picture.data(), picture.size(), decoded))
        {
            return Frame10{};
        }
        return decoded;
    });
    next.audio = d.audio != nullptr ? audio : std::vector<float>{};
    d.ahead.push_back(std::move(next));
    auto const depth = static_cast<std::size_t>(std::max(2u, std::thread::hardware_concurrency() / 2));
    while (d.ahead.size() > depth)
    {
        if (!d.takeAhead(error))
        {
            return false;
        }
    }
    return true;
}

bool ClipExporter::finish(std::string& error)
{
    auto& d = *impl_;
    while (!d.ahead.empty())
    {
        if (!d.takeAhead(error))
        {
            return false;
        }
    }
    if (!d.send(d.video, d.videoStream, nullptr, error))
    {
        return false;
    }
    if (d.audio != nullptr && (!d.encodeAudio(true, error) || !d.send(d.audio, d.audioStream, nullptr, error)))
    {
        return false;
    }
    int const rc = av_write_trailer(d.out);
    if (rc < 0)
    {
        error = "trailer: " + avText(rc);
        return false;
    }
    avio_closep(&d.out->pb);
    std::error_code ec;
    std::filesystem::rename(d.partPath, d.path, ec);
    if (ec)
    {
        error = "rename: " + ec.message();
        return false;
    }
    d.close();
    return true;
}

void ClipExporter::abort()
{
    if (!impl_)
    {
        return;
    }
    bool const partial = impl_->out != nullptr;
    impl_->close();
    if (partial)
    {
        std::error_code ec;
        std::filesystem::remove(impl_->partPath, ec);
    }
}
} // namespace replay
