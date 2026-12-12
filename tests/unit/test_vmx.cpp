#include <doctest/doctest.h>

#include "config/config.hpp"
#include "media/jpeg.hpp"
#include "media/picture.hpp"
#include "media/v210.hpp"
#include "media/vmx.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace replay;

namespace
{
// A smooth picture with some texture: gradients, a soft circle and a little noise, 10-bit.
Frame10 testPicture(int width, int height)
{
    Frame10 frame;
    frame.allocate(width, height);
    std::uint32_t seed = 7;
    auto noise = [&] { return static_cast<int>(((seed = seed * 1103515245u + 12345u) >> 16) % 9) - 4; };
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            double const dx = x - width / 2.0;
            double const dy = y - height / 2.0;
            bool const inside = dx * dx + dy * dy < (height / 3.0) * (height / 3.0);
            int const v = 64 + (x * 700) / width + (inside ? 120 : 0) + noise();
            frame.y[static_cast<std::size_t>(y * width + x)] = static_cast<std::uint16_t>(std::clamp(v, 64, 940));
        }
        for (int x = 0; x < width / 2; ++x)
        {
            frame.cb[static_cast<std::size_t>(y * (width / 2) + x)] = static_cast<std::uint16_t>(256 + (y * 500) / height);
            frame.cr[static_cast<std::size_t>(y * (width / 2) + x)] = static_cast<std::uint16_t>(768 - (x * 1000) / width);
        }
    }
    return frame;
}

double psnrY(Frame10 const& a, Frame10 const& b)
{
    double sum = 0;
    for (std::size_t i = 0; i < a.y.size(); ++i)
    {
        double const d = static_cast<double>(a.y[i]) - static_cast<double>(b.y[i]);
        sum += d * d;
    }
    double const mse = sum / static_cast<double>(a.y.size());
    return mse <= 0 ? 99.0 : 10.0 * std::log10(1023.0 * 1023.0 / mse);
}

std::map<std::string, std::string> env(std::filesystem::path const& dir)
{
    return {{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
        {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"},
        {"NMOS_HOST_ADDRESS", "10.4.4.4"}, {"HOST_ID", "ci"}};
}
} // namespace

TEST_CASE("REPLAY_CODEC and the VMX settings")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-vmx-config";
    std::filesystem::remove_all(dir);
    auto const statePath = (dir / "state" / "config.json").string();
    auto e = env(dir);
    auto loaded = loadStartupConfig(e, {}, statePath);
    CHECK(loaded.config.codec == PictureCodec::Jpeg);
    CHECK(loaded.config.vmx.profile == 99);
    CHECK(loaded.config.vmx.quality == 0);
    CHECK(loaded.config.vmx.threads == 1);
    e["REPLAY_CODEC"] = "VMX";
    e["REPLAY_VMX_PROFILE"] = "omt_sq";
    e["REPLAY_VMX_QUALITY"] = "90";
    e["REPLAY_VMX_THREADS"] = "2";
    loaded = loadStartupConfig(e, {}, statePath);
    CHECK(loaded.config.codec == PictureCodec::Vmx);
    CHECK(loaded.config.vmx.profile == 166);
    CHECK(loaded.config.vmx.quality == 90);
    CHECK(loaded.config.vmx.threads == 2);
    CHECK(exportKeyValue(loaded.config).find("REPLAY_CODEC=vmx\n") != std::string::npos);
    CHECK(exportKeyValue(loaded.config).find("REPLAY_VMX_PROFILE=omt_sq\n") != std::string::npos);
    for (auto const& [key, value] : std::map<std::string, std::string>{
             {"REPLAY_CODEC", "png"}, {"REPLAY_VMX_PROFILE", "best"}, {"REPLAY_VMX_QUALITY", "99"}, {"REPLAY_VMX_THREADS", "0"}})
    {
        auto bad = env(dir);
        bad[key] = value;
        CHECK_THROWS_AS((void)loadStartupConfig(bad, {}, statePath), ConfigError);
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("VMX profile names")
{
    for (auto const* name : {"lq", "sq", "hq", "omt_lq", "omt_sq", "omt_hq"})
    {
        CHECK(vmxProfileName(parseVmxProfile(name)) == name);
    }
    CHECK(parseVmxProfile("HQ") == -1);
}

TEST_CASE("VMX pictures: 10-bit round trip, v210, previews, and a buffer that holds JPEG too")
{
    if (!vmxAvailable())
    {
        MESSAGE("VMX is not available on this CPU: skipped");
        return;
    }
    // 1926 is not a multiple of 6: the last v210 group is partial.
    for (int const width : {1920, 1926, 64})
    {
        int const height = width == 64 ? 32 : 1080;
        auto const picture = testPicture(width, height);
        std::vector<std::uint8_t> packed(v210Size(width, height));
        packV210(picture, packed.data(), 0);

        PictureSettings settings;
        settings.codec = PictureCodec::Vmx;
        settings.vmx.quality = 98;
        auto const fromV210 = encodePictureV210(packed.data(), width, height, 0, settings);
        auto const fromFrame = encodePicture422(picture, settings);
        REQUIRE_FALSE(fromV210.empty());
        CHECK(isVmxPicture(fromV210.data(), fromV210.size()));
        Frame10 decoded;
        REQUIRE(decodePicture422(fromV210.data(), fromV210.size(), decoded));
        // The same samples reach the codec either way. Not the same bytes: libvmx leaves bits of the
        // frame before in a slice's padding. And only at a width that is a multiple of 16: past the
        // edge of a narrower picture the last chroma block reads plane padding libvmx never clears,
        // so its edge pixels vary a little (1926 here; house rasters are multiples of 16).
        Frame10 decodedFromFrame;
        REQUIRE(decodePicture422(fromFrame.data(), fromFrame.size(), decodedFromFrame));
        if (width % 16 == 0)
        {
            CHECK(decodedFromFrame.y == decoded.y);
            CHECK(decodedFromFrame.cb == decoded.cb);
            CHECK(decodedFromFrame.cr == decoded.cr);
        }
        else
        {
            CHECK(psnrY(decodedFromFrame, decoded) > 50.0);
        }
        CHECK(decoded.width == width);
        CHECK(decoded.height == height);
        CHECK(psnrY(picture, decoded) > 45.0);

        // Straight into v210: the same picture as the 16-bit decode, packed.
        std::vector<std::uint8_t> straight(v210Size(width, height), 0xAA);
        REQUIRE(decodePictureToV210(fromV210.data(), fromV210.size(), width, height, 0, straight.data()));
        std::vector<std::uint8_t> viaFrame(v210Size(width, height));
        packV210(decoded, viaFrame.data(), 0);
        CHECK(straight == viaFrame);
        CHECK_FALSE(decodePictureToV210(fromV210.data(), fromV210.size(), width + 6, height, 0, straight.data()));

        Frame10 small;
        REQUIRE(decodePicturePreview(fromV210.data(), fromV210.size(), 16, small));
        CHECK(small.width >= 16);
        CHECK(small.width <= width);
        if (width >= 1920)
        {
            REQUIRE(decodePicturePreview(fromV210.data(), fromV210.size(), 384, small));
            CHECK(small.width >= 384);
            CHECK(small.width <= 960);
            // The middle of the preview is the circle, brighter than the left edge.
            CHECK(small.y[static_cast<std::size_t>(small.height / 2 * small.width + small.width / 2)] >
                  small.y[static_cast<std::size_t>(small.height / 2 * small.width + 2)]);
        }
    }

    // JPEG and VMX side by side: each decodes with its own codec.
    auto const picture = testPicture(64, 32);
    auto const jpeg = encodeJpeg422(picture, 92);
    CHECK_FALSE(isVmxPicture(jpeg.data(), jpeg.size()));
    Frame10 decoded;
    CHECK(decodePicture422(jpeg.data(), jpeg.size(), decoded));
    PictureSettings settings;
    settings.codec = PictureCodec::Vmx;
    auto const vmx = encodePicture422(picture, settings);
    CHECK(decodePicture422(vmx.data(), vmx.size(), decoded));
    CHECK(pictureBytesPerFrameEstimate(1920, 1080, settings) > 100000);

    // Damaged pictures fail without crashing.
    std::vector<std::uint8_t> cut(vmx.begin(), vmx.begin() + static_cast<std::ptrdiff_t>(vmx.size() / 2));
    (void)decodePicture422(cut.data(), cut.size(), decoded);
    std::vector<std::uint8_t> header(vmx.begin(), vmx.begin() + 13);
    CHECK_FALSE(decodePicture422(header.data(), header.size(), decoded));
    auto odd = vmx;
    odd[4] = 63; // width 63: odd
    CHECK_FALSE(decodePicture422(odd.data(), odd.size(), decoded));
}

TEST_CASE("VMX: a picture coded like another is the same bytes whatever the thread coded before")
{
    if (!vmxAvailable())
    {
        MESSAGE("VMX is not available on this CPU: skipped");
        return;
    }
    auto const picture = testPicture(64, 32);
    PictureSettings settings;
    settings.codec = PictureCodec::Vmx;
    // The stream encoder's rate control: a small picture is under the profile's target, so each
    // picture is coded at a higher quality than the last, up to libvmx's maximum (98).
    // On a thread of its own: this thread's encoder may have coded 64 × 32 pictures in other tests.
    std::vector<int> qualities;
    std::vector<std::vector<std::uint8_t>> likes;
    std::thread([&] {
        for (int i = 0; i < 16; ++i)
        {
            auto const stream = encodePicture422(picture, settings);
            int quality = 0;
            int dcShift = -1;
            CHECK(vmxPictureCoding(stream.data(), stream.size(), quality, dcShift));
            CHECK(dcShift == 0); // HQ
            qualities.push_back(quality);
            // Coded like each stream picture: its quality, and the same bytes as that picture.
            auto const like = encodeVmx422Like(picture, stream.data(), stream.size(), settings.vmx);
            CHECK(like == stream);
            likes.push_back(like);
        }
    }).join();
    REQUIRE(qualities.size() == 16);
    CHECK(qualities.front() == 80);
    CHECK(qualities.back() == 98);
    CHECK(std::is_sorted(qualities.begin(), qualities.end()));
    // On another thread, whose stream encoder is at another quality: the same bytes again.
    std::vector<std::vector<std::uint8_t>> fresh;
    std::thread([&] {
        for (int i = 0; i < 5; ++i)
        {
            (void)encodePicture422(picture, settings);
        }
        for (auto const& like : likes)
        {
            fresh.push_back(encodeVmx422Like(picture, like.data(), like.size(), settings.vmx));
        }
    }).join();
    CHECK(fresh == likes);

    // A DC shift (SQ) comes from the picture too, and settings.quality when it is not VMX.
    PictureSettings sq = settings;
    sq.vmx.profile = parseVmxProfile("sq");
    sq.vmx.quality = 70;
    auto const sqPicture = encodePicture422(picture, sq);
    int quality = 0;
    int dcShift = 0;
    REQUIRE(vmxPictureCoding(sqPicture.data(), sqPicture.size(), quality, dcShift));
    CHECK(dcShift == 3);
    CHECK(encodeVmx422Like(picture, sqPicture.data(), sqPicture.size(), settings.vmx) == sqPicture);
    auto const jpeg = encodeJpeg422(picture, 90);
    CHECK_FALSE(vmxPictureCoding(jpeg.data(), jpeg.size(), quality, dcShift));
    auto const fixed = encodeVmx422Like(picture, jpeg.data(), jpeg.size(), sq.vmx);
    REQUIRE(vmxPictureCoding(fixed.data(), fixed.size(), quality, dcShift));
    CHECK(fixed == sqPicture);
    // Without VMX and without settings.quality: where a fresh encoder of the profile starts (HQ: 80).
    auto const start = encodeVmx422Like(picture, jpeg.data(), jpeg.size(), settings.vmx);
    REQUIRE(vmxPictureCoding(start.data(), start.size(), quality, dcShift));
    CHECK(quality == 80);
    CHECK(start == likes.front());
}

TEST_CASE("VMX: a fixed-quality picture is the same bytes on every CPU and with any libvmx thread count")
{
    if (!vmxAvailable())
    {
        MESSAGE("VMX is not available on this CPU: skipped");
        return;
    }
    // The SHA-256 the Threadripper 3970X (Zen 2) and the EPYC Genoa (AVX-512) both gave (2026-12-03). libvmx has
    // one SIMD path (AVX2 + BMI2) and codes its slices independently: a different hash means that changed.
    Frame10 picture;
    picture.allocate(1920, 1080);
    std::uint32_t seed = 3;
    for (auto* plane : {&picture.y, &picture.cb, &picture.cr})
    {
        for (std::size_t i = 0; i < plane->size(); ++i)
        {
            seed = seed * 1103515245u + 12345u;
            (*plane)[i] = static_cast<std::uint16_t>(64 + (i * 7 % 700) + ((seed >> 16) % 64));
        }
    }
    auto hex = [](std::vector<std::uint8_t> const& bytes) {
        auto const digest = sha256(std::string_view(reinterpret_cast<char const*>(bytes.data()), bytes.size()));
        std::string out;
        for (auto const b : digest)
        {
            char pair[3];
            std::snprintf(pair, sizeof pair, "%02x", b);
            out += pair;
        }
        return out;
    };
    for (int const threads : {1, 4})
    {
        CAPTURE(threads);
        VmxSettings settings;
        settings.quality = 90;
        settings.threads = threads;
        auto const coded = encodeVmx422Like(picture, nullptr, 0, settings);
        CHECK(coded.size() == 1098142);
        CHECK(hex(coded) == "90eb33a8fe2b7449166178786ef68c629c84842fb60a4c186db75f8c903b0271");
    }
}

#if defined(REPLAY_WITH_VMX)
#include <vmxcodec_v210.h>

namespace
{
// Every 10-bit sample of a picture different (a hash of its place), so a sample put in the wrong place shows.
Frame10 scrambled(int width, int height, std::uint32_t seed)
{
    Frame10 frame;
    frame.allocate(width, height);
    for (auto* plane : {&frame.y, &frame.cb, &frame.cr})
    {
        for (auto& sample : *plane)
        {
            seed = seed * 1103515245u + 12345u;
            sample = static_cast<std::uint16_t>((seed >> 12) & 0x3ffu);
        }
    }
    return frame;
}
} // namespace

TEST_CASE("VMX v210 slices: unpacked to the 16-bit planes and packed back, every sample in place, nothing past the row")
{
    if (!vmxAvailable())
    {
        MESSAGE("VMX is not available on this CPU: skipped");
        return;
    }
    // Widths around the SIMD loop's end and partial v210 groups (width not a multiple of 6).
    for (int const width : {2, 4, 6, 8, 12, 14, 16, 18, 20, 22, 24, 30, 32, 34, 36, 38, 40, 46, 48, 50, 62, 64, 66, 96, 100, 718, 720, 1280, 1918, 1920})
    {
        CAPTURE(width);
        int const height = 3;
        auto const frame = scrambled(width, height, static_cast<std::uint32_t>(width));
        int const rowBytes = VMX_V210RowBytes(width);
        CHECK(rowBytes == static_cast<int>(v210RowBytes(width)));
        std::vector<std::uint8_t> v210(static_cast<std::size_t>(rowBytes) * height);
        packV210(frame, v210.data(), rowBytes);
        // Planes with a stride past the row, filled with a marker the conversion must leave alone.
        int const cw = width / 2;
        int const yStride = width + 24;
        int const cStride = cw + 24;
        constexpr std::uint16_t kMarker = 0xbeef;
        std::vector<std::uint16_t> y(static_cast<std::size_t>(yStride) * height, kMarker);
        std::vector<std::uint16_t> u(static_cast<std::size_t>(cStride) * height, kMarker);
        std::vector<std::uint16_t> v(static_cast<std::size_t>(cStride) * height, kMarker);
        VMX_V210ToPlanar(v210.data(), rowBytes, reinterpret_cast<BYTE*>(y.data()), yStride * 2, reinterpret_cast<BYTE*>(u.data()), cStride * 2,
            reinterpret_cast<BYTE*>(v.data()), cStride * 2, VMX_SIZE{width, height});
        bool samples = true;
        bool untouched = true;
        for (int row = 0; row < height; ++row)
        {
            for (int x = 0; x < yStride; ++x)
            {
                auto const got = y[static_cast<std::size_t>(row * yStride + x)];
                if (x < width)
                {
                    samples = samples && got == static_cast<std::uint16_t>(frame.y[static_cast<std::size_t>(row * width + x)] << 6);
                }
                else
                {
                    untouched = untouched && got == kMarker;
                }
            }
            for (int x = 0; x < cStride; ++x)
            {
                auto const gotU = u[static_cast<std::size_t>(row * cStride + x)];
                auto const gotV = v[static_cast<std::size_t>(row * cStride + x)];
                if (x < cw)
                {
                    samples = samples && gotU == static_cast<std::uint16_t>(frame.cb[static_cast<std::size_t>(row * cw + x)] << 6) &&
                              gotV == static_cast<std::uint16_t>(frame.cr[static_cast<std::size_t>(row * cw + x)] << 6);
                }
                else
                {
                    untouched = untouched && gotU == kMarker && gotV == kMarker;
                }
            }
        }
        CHECK(samples);
        CHECK(untouched);
        // And back: the v210 groups as packV210 wrote them, the row's padding left alone.
        std::vector<std::uint8_t> back(v210.size(), 0xa5);
        VMX_PlanarToV210(reinterpret_cast<BYTE*>(y.data()), yStride * 2, reinterpret_cast<BYTE*>(u.data()), cStride * 2,
            reinterpret_cast<BYTE*>(v.data()), cStride * 2, back.data(), rowBytes, VMX_SIZE{width, height});
        std::size_t const groupBytes = static_cast<std::size_t>((width + 5) / 6) * 16u;
        bool same = true;
        bool padding = true;
        for (int row = 0; row < height; ++row)
        {
            auto const* a = v210.data() + static_cast<std::size_t>(row) * rowBytes;
            auto const* b = back.data() + static_cast<std::size_t>(row) * rowBytes;
            same = same && std::equal(a, a + groupBytes, b);
            padding = padding && std::all_of(b + groupBytes, b + rowBytes, [](std::uint8_t byte) { return byte == 0xa5; });
        }
        CHECK(same);
        CHECK(padding);
    }
}

TEST_CASE("VMX from v210: the same bytes as the P216 path, decoded back to the same v210, at any thread count")
{
    if (!vmxAvailable())
    {
        MESSAGE("VMX is not available on this CPU: skipped");
        return;
    }
    struct Size
    {
        int width;
        int height;
    };
    // 1080 ends in a half slice, 1280 in a partial v210 group, 720 has a chroma plane libvmx codes without AVX2.
    for (auto const size : {Size{1920, 1080}, Size{1280, 720}, Size{720, 576}, Size{64, 32}})
    {
        for (int const threads : {1, 3})
        {
            CAPTURE(size.width);
            CAPTURE(threads);
            auto const frame = testPicture(size.width, size.height);
            int const rowBytes = static_cast<int>(v210RowBytes(size.width));
            std::vector<std::uint8_t> v210(static_cast<std::size_t>(rowBytes) * size.height);
            packV210(frame, v210.data(), rowBytes);
            VmxSettings settings;
            settings.quality = 90;
            settings.threads = threads;
            {
                // The replay's rows (whole 16-byte groups, not padded to 128) go the direct way, not the P216 one.
                auto* instance = VMX_Create(VMX_SIZE{size.width, size.height}, VMX_PROFILE_HQ, VMX_COLORSPACE_BT709);
                REQUIRE(instance != nullptr);
                CHECK(VMX_EncodeV210(instance, v210.data(), rowBytes, 0) == VMX_ERR_OK);
                CHECK(VMX_EncodeV210(instance, v210.data(), rowBytes - 16, 0) == VMX_ERR_INVALID_PARAMETERS);
                CHECK(VMX_EncodeV210(instance, v210.data(), rowBytes, 1) == VMX_ERR_INVALID_PARAMETERS);
                VMX_Destroy(instance);
            }
            auto const fromV210 = encodeVmxV210(v210.data(), size.width, size.height, rowBytes, settings);
            auto const fromP216 = encodeVmx422(frame, settings); // Frame10 → P216 → VMX_EncodeP216
            REQUIRE(!fromV210.empty());
            CHECK(fromV210 == fromP216);
            // Decoded straight to v210 (each slice packed from its planes) against P216 → Frame10 → v210.
            std::vector<std::uint8_t> direct(v210.size(), 0);
            REQUIRE(decodeVmxToV210(fromV210.data(), fromV210.size(), size.width, size.height, rowBytes, direct.data()));
            Frame10 decoded;
            REQUIRE(decodeVmx422(fromV210.data(), fromV210.size(), decoded));
            std::vector<std::uint8_t> viaFrame(v210.size(), 0);
            packV210(decoded, viaFrame.data(), rowBytes);
            CHECK(direct == viaFrame);
            CHECK(psnrY(frame, decoded) > 40.0);
        }
    }
}
#endif
