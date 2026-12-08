#include "sync/websocket.hpp"

namespace replay::ws
{
std::string frame(Opcode opcode, std::string const& payload, bool mask, std::uint32_t key)
{
    std::string out;
    out.reserve(payload.size() + 14);
    out.push_back(static_cast<char>(0x80 | opcode));
    auto const maskBit = static_cast<std::uint8_t>(mask ? 0x80 : 0);
    auto const size = payload.size();
    if (size < 126)
    {
        out.push_back(static_cast<char>(maskBit | size));
    }
    else if (size < 65536)
    {
        out.push_back(static_cast<char>(maskBit | 126));
        out.push_back(static_cast<char>((size >> 8) & 0xff));
        out.push_back(static_cast<char>(size & 0xff));
    }
    else
    {
        out.push_back(static_cast<char>(maskBit | 127));
        for (int shift = 56; shift >= 0; shift -= 8)
        {
            out.push_back(static_cast<char>((static_cast<std::uint64_t>(size) >> shift) & 0xff));
        }
    }
    if (!mask)
    {
        out += payload;
        return out;
    }
    std::uint8_t const bytes[4] = {static_cast<std::uint8_t>(key >> 24), static_cast<std::uint8_t>(key >> 16), static_cast<std::uint8_t>(key >> 8),
        static_cast<std::uint8_t>(key)};
    for (auto const b : bytes)
    {
        out.push_back(static_cast<char>(b));
    }
    for (std::size_t i = 0; i < size; ++i)
    {
        out.push_back(static_cast<char>(static_cast<std::uint8_t>(payload[i]) ^ bytes[i % 4]));
    }
    return out;
}

std::string closeFrame(int code, std::string const& reason, bool mask)
{
    std::string payload;
    payload.push_back(static_cast<char>((code >> 8) & 0xff));
    payload.push_back(static_cast<char>(code & 0xff));
    // A control frame's payload is at most 125 bytes.
    payload += reason.substr(0, 123);
    return frame(Close, payload, mask);
}

int closeCode(std::string const& payload)
{
    if (payload.size() < 2)
    {
        return 1005;
    }
    return (static_cast<std::uint8_t>(payload[0]) << 8) | static_cast<std::uint8_t>(payload[1]);
}

Decoder::Decoder(bool requireMask, std::size_t maxMessage)
    : requireMask_(requireMask)
    , maxMessage_(maxMessage)
{
}

bool Decoder::feed(char const* data, std::size_t size, std::vector<Message>& out)
{
    if (!error_.empty())
    {
        return false;
    }
    buffer_.append(data, size);
    std::size_t pos = 0;
    auto const fail = [&](std::string why, int code = 1002) {
        error_ = std::move(why);
        errorCode_ = code;
        buffer_.clear();
        return false;
    };
    while (true)
    {
        auto const left = buffer_.size() - pos;
        if (left < 2)
        {
            break;
        }
        auto const b0 = static_cast<std::uint8_t>(buffer_[pos]);
        auto const b1 = static_cast<std::uint8_t>(buffer_[pos + 1]);
        bool const fin = (b0 & 0x80) != 0;
        auto const opcode = static_cast<Opcode>(b0 & 0x0f);
        bool const masked = (b1 & 0x80) != 0;
        if ((b0 & 0x70) != 0)
        {
            return fail("reserved bits set");
        }
        if (requireMask_ && !masked)
        {
            return fail("a client frame must be masked");
        }
        std::uint64_t length = b1 & 0x7f;
        std::size_t head = 2;
        if (length == 126)
        {
            if (left < 4)
            {
                break;
            }
            length = (static_cast<std::uint64_t>(static_cast<std::uint8_t>(buffer_[pos + 2])) << 8) | static_cast<std::uint8_t>(buffer_[pos + 3]);
            head = 4;
        }
        else if (length == 127)
        {
            if (left < 10)
            {
                break;
            }
            length = 0;
            for (int i = 0; i < 8; ++i)
            {
                length = (length << 8) | static_cast<std::uint8_t>(buffer_[pos + 2 + static_cast<std::size_t>(i)]);
            }
            head = 10;
        }
        bool const control = (opcode & 0x8) != 0;
        if (control && (length > 125 || !fin))
        {
            return fail("a control frame is short and unfragmented");
        }
        if (length > maxMessage_ || partial_.size() + length > maxMessage_)
        {
            return fail("message too long", 1009);
        }
        auto const maskSize = masked ? 4u : 0u;
        if (left < head + maskSize + length)
        {
            break;
        }
        std::uint8_t key[4] = {0, 0, 0, 0};
        if (masked)
        {
            for (std::size_t i = 0; i < 4; ++i)
            {
                key[i] = static_cast<std::uint8_t>(buffer_[pos + head + i]);
            }
        }
        std::string payload = buffer_.substr(pos + head + maskSize, static_cast<std::size_t>(length));
        if (masked)
        {
            for (std::size_t i = 0; i < payload.size(); ++i)
            {
                payload[i] = static_cast<char>(static_cast<std::uint8_t>(payload[i]) ^ key[i % 4]);
            }
        }
        pos += head + maskSize + static_cast<std::size_t>(length);
        if (control)
        {
            if (opcode != Close && opcode != Ping && opcode != Pong)
            {
                return fail("unknown control frame");
            }
            out.push_back({opcode, std::move(payload)});
            continue;
        }
        if (opcode == Continuation)
        {
            if (!inMessage_)
            {
                return fail("a continuation without a message");
            }
            partial_ += payload;
        }
        else if (opcode == Text || opcode == Binary)
        {
            if (inMessage_)
            {
                return fail("a new message inside a fragmented one");
            }
            partialOpcode_ = opcode;
            partial_ = std::move(payload);
            inMessage_ = true;
        }
        else
        {
            return fail("unknown opcode");
        }
        if (fin)
        {
            out.push_back({partialOpcode_, std::move(partial_)});
            partial_.clear();
            inMessage_ = false;
        }
    }
    buffer_.erase(0, pos);
    return true;
}
} // namespace replay::ws
