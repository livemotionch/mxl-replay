#include "util/sha256.hpp"

#include "util/sha1.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <vector>

namespace replay
{
namespace
{
constexpr std::uint32_t kRound[64] = {0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
    0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
    0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
    0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
    0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee,
    0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

constexpr std::uint32_t rotr(std::uint32_t x, int n)
{
    return (x >> n) | (x << (32 - n));
}
} // namespace

Sha256::Sha256()
    : h_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19}
{
}

void Sha256::block(std::uint8_t const* p)
{
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i)
    {
        w[i] = (std::uint32_t(p[i * 4]) << 24) | (std::uint32_t(p[i * 4 + 1]) << 16) | (std::uint32_t(p[i * 4 + 2]) << 8) | std::uint32_t(p[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i)
    {
        auto const s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        auto const s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    auto a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; ++i)
    {
        auto const t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + kRound[i] + w[i];
        auto const t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    h_[0] += a;
    h_[1] += b;
    h_[2] += c;
    h_[3] += d;
    h_[4] += e;
    h_[5] += f;
    h_[6] += g;
    h_[7] += h;
}

void Sha256::update(void const* data, std::size_t size)
{
    auto const* p = static_cast<std::uint8_t const*>(data);
    total_ += size;
    if (have_ > 0)
    {
        auto const take = std::min(size, 64 - have_);
        std::memcpy(buffer_.data() + have_, p, take);
        have_ += take;
        p += take;
        size -= take;
        if (have_ < 64)
        {
            return;
        }
        block(buffer_.data());
        have_ = 0;
    }
    while (size >= 64)
    {
        block(p);
        p += 64;
        size -= 64;
    }
    std::memcpy(buffer_.data(), p, size);
    have_ = size;
}

std::array<std::uint8_t, 32> Sha256::finish()
{
    auto const bits = total_ * 8;
    std::uint8_t pad[72] = {0x80};
    std::size_t const padLength = have_ < 56 ? 56 - have_ : 120 - have_;
    for (int i = 0; i < 8; ++i)
    {
        pad[padLength + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(bits >> (56 - 8 * i));
    }
    update(pad, padLength + 8);
    std::array<std::uint8_t, 32> out{};
    for (int i = 0; i < 8; ++i)
    {
        out[static_cast<std::size_t>(i * 4)] = static_cast<std::uint8_t>(h_[static_cast<std::size_t>(i)] >> 24);
        out[static_cast<std::size_t>(i * 4 + 1)] = static_cast<std::uint8_t>(h_[static_cast<std::size_t>(i)] >> 16);
        out[static_cast<std::size_t>(i * 4 + 2)] = static_cast<std::uint8_t>(h_[static_cast<std::size_t>(i)] >> 8);
        out[static_cast<std::size_t>(i * 4 + 3)] = static_cast<std::uint8_t>(h_[static_cast<std::size_t>(i)]);
    }
    return out;
}

std::array<std::uint8_t, 32> sha256(std::string_view data)
{
    Sha256 hash;
    hash.update(data.data(), data.size());
    return hash.finish();
}

bool sha256File(std::string const& path, std::string& base64, std::uint64_t* bytes)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return false;
    }
    Sha256 hash;
    std::vector<char> chunk(1 << 20);
    std::uint64_t total = 0;
    while (in)
    {
        in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        auto const got = static_cast<std::size_t>(in.gcount());
        if (got == 0)
        {
            break;
        }
        hash.update(chunk.data(), got);
        total += got;
    }
    if (in.bad())
    {
        return false;
    }
    auto const digest = hash.finish();
    base64 = base64Encode(digest.data(), digest.size());
    if (bytes != nullptr)
    {
        *bytes = total;
    }
    return true;
}
} // namespace replay
