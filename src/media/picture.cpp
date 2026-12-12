#include "media/picture.hpp"

#include "media/jpeg.hpp"
#include "media/v210.hpp"

#include <exception>

namespace replay
{
std::string pictureCodecName(PictureCodec codec)
{
    return codec == PictureCodec::Vmx ? "vmx" : "jpeg";
}

std::vector<std::uint8_t> encodePictureV210(std::uint8_t const* v210, int width, int height, int rowBytes, PictureSettings const& settings)
{
    if (settings.codec == PictureCodec::Vmx)
    {
        return encodeVmxV210(v210, width, height, rowBytes, settings.vmx);
    }
    return encodeJpegV210(v210, width, height, rowBytes, settings.jpegQuality);
}

std::vector<std::uint8_t> encodePicture422(Frame10 const& frame, PictureSettings const& settings)
{
    if (settings.codec == PictureCodec::Vmx)
    {
        return encodeVmx422(frame, settings.vmx);
    }
    return encodeJpeg422(frame, settings.jpegQuality);
}

bool decodePicture422(std::uint8_t const* data, std::size_t size, Frame10& frame)
{
    if (isVmxPicture(data, size))
    {
        return decodeVmx422(data, size, frame);
    }
    return decodeJpeg422(data, size, frame);
}

bool decodePictureToV210(std::uint8_t const* data, std::size_t size, int width, int height, int rowBytes, std::uint8_t* v210)
{
    if (isVmxPicture(data, size))
    {
        return decodeVmxToV210(data, size, width, height, rowBytes, v210);
    }
    return decodeJpegToV210(data, size, width, height, rowBytes, v210);
}

bool decodePicturePreview(std::uint8_t const* data, std::size_t size, int minWidth, Frame10& frame)
{
    if (isVmxPicture(data, size))
    {
        return decodeVmxPreview(data, size, minWidth, frame);
    }
    return decodeJpegPreview(data, size, minWidth, frame);
}

BlendPick blendPick(double phase)
{
    if (phase > 0.02 && phase < 0.98)
    {
        return BlendPick::Blend;
    }
    return phase >= 0.98 ? BlendPick::B : BlendPick::A;
}

std::vector<std::uint8_t> blendPictures422(
    std::uint8_t const* a, std::size_t sizeA, std::uint8_t const* b, std::size_t sizeB, double phase, PictureSettings const& settings)
{
    Frame10 frameA;
    Frame10 frameB;
    if (!decodePicture422(a, sizeA, frameA) || !decodePicture422(b, sizeB, frameB) || frameA.width != frameB.width || frameA.height != frameB.height)
    {
        return {};
    }
    blendInto(frameA, frameB, phase);
    try
    {
        if (settings.codec == PictureCodec::Vmx)
        {
            // At A's quality, not with the rate control of whatever this thread coded before: the same
            // bytes locally and on a worker, on every CPU.
            return encodeVmx422Like(frameA, a, sizeA, settings.vmx);
        }
        return encodePicture422(frameA, settings);
    }
    catch (std::exception const&)
    {
        return {};
    }
}

double pictureBytesPerFrameEstimate(int width, int height, PictureSettings const& settings)
{
    if (settings.codec == PictureCodec::Vmx)
    {
        return vmxBytesPerFrameEstimate(width, height, settings.vmx);
    }
    return bytesPerFrameEstimate(width, height, settings.jpegQuality);
}

double pictureBytesPerHourEstimate(int width, int height, int fpsNum, int fpsDen, PictureSettings const& settings)
{
    if (fpsDen <= 0)
    {
        return 0;
    }
    return pictureBytesPerFrameEstimate(width, height, settings) * static_cast<double>(fpsNum) / static_cast<double>(fpsDen) * 3600.0;
}

double pictureBytesPerHourFloor(int width, int height, int fpsNum, int fpsDen, PictureSettings const& settings)
{
    if (fpsDen <= 0)
    {
        return 0;
    }
    double const frame = settings.codec == PictureCodec::Vmx ? vmxBytesPerFrameEstimate(width, height, settings.vmx)
                                                              : bytesPerFrameFloor(width, height, settings.jpegQuality);
    return frame * static_cast<double>(fpsNum) / static_cast<double>(fpsDen) * 3600.0;
}
} // namespace replay
