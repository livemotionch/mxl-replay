#pragma once

#include "media/frame.hpp"
#include "media/vmx.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace replay
{
// The codec of stored pictures (REPLAY_CODEC). Decoding picks the codec from the picture itself
// (a VMX picture has its own header, anything else is taken as JPEG), so a buffer may hold both.
enum class PictureCodec
{
    Jpeg,
    Vmx
};

struct PictureSettings
{
    PictureCodec codec = PictureCodec::Jpeg;
    int jpegQuality = 92;
    VmxSettings vmx;
};

[[nodiscard]] std::string pictureCodecName(PictureCodec codec);

// Encoders: empty when the codec cannot encode (no VMX on this CPU); JPEG throws like encodeJpeg422.
std::vector<std::uint8_t> encodePictureV210(std::uint8_t const* v210, int width, int height, int rowBytes, PictureSettings const& settings);
std::vector<std::uint8_t> encodePicture422(Frame10 const& frame, PictureSettings const& settings);

bool decodePicture422(std::uint8_t const* data, std::size_t size, Frame10& frame);
bool decodePictureToV210(std::uint8_t const* data, std::size_t size, int width, int height, int rowBytes, std::uint8_t* v210);
bool decodePicturePreview(std::uint8_t const* data, std::size_t size, int minWidth, Frame10& frame);

// One output frame of a clip export at a moment between stored frames A and B (Engine::runExport, the worker's
// export jobs): A as is up to phase 0.02, B from 0.98, a blend of both in between.
enum class BlendPick
{
    A,
    Blend,
    B
};
[[nodiscard]] BlendPick blendPick(double phase);
// The CPU blend of two stored pictures at `phase` (decode both, blendInto, encode with `settings`); empty when one
// does not decode, their sizes differ or the encode fails. VMX: coded like A (encodeVmx422Like), so the bytes
// depend on the pictures and phase alone.
[[nodiscard]] std::vector<std::uint8_t> blendPictures422(
    std::uint8_t const* a, std::size_t sizeA, std::uint8_t const* b, std::size_t sizeB, double phase, PictureSettings const& settings);

// For the storage budget: what detailed pictures take (JPEG: bytesPerFrameEstimate; VMX: the
// profile's largest frame).
[[nodiscard]] double pictureBytesPerFrameEstimate(int width, int height, PictureSettings const& settings);
[[nodiscard]] double pictureBytesPerHourEstimate(int width, int height, int fpsNum, int fpsDen, PictureSettings const& settings);
// Below this the start refuses the buffer (JPEG: bytesPerFrameFloor, the estimate before 1.8.7-lm.36;
// VMX: the estimate).
[[nodiscard]] double pictureBytesPerHourFloor(int width, int height, int fpsNum, int fpsDen, PictureSettings const& settings);
} // namespace replay
