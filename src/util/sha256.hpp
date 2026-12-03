#pragma once

// SHA-256 (FIPS 180-4), streamed: the worker's export files carry `Digest: sha-256=<base64>`
// (docs/worker-protocol.md).

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace replay
{
class Sha256
{
public:
    Sha256();
    void update(void const* data, std::size_t size);
    // The digest; the object is spent afterwards.
    [[nodiscard]] std::array<std::uint8_t, 32> finish();

private:
    void block(std::uint8_t const* p);
    std::array<std::uint32_t, 8> h_;
    std::array<std::uint8_t, 64> buffer_{};
    std::size_t have_ = 0;
    std::uint64_t total_ = 0;
};

[[nodiscard]] std::array<std::uint8_t, 32> sha256(std::string_view data);
// The SHA-256 of a file's content, base64 (as in a Digest header); false when it cannot be read.
[[nodiscard]] bool sha256File(std::string const& path, std::string& base64, std::uint64_t* bytes = nullptr);
} // namespace replay
