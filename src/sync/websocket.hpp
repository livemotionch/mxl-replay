#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// WebSocket frames (RFC 6455) for the sync hub: frames to send, and a decoder of the frames a client sends (masked,
// possibly fragmented, control frames between fragments).
namespace replay::ws
{
enum Opcode : std::uint8_t
{
    Continuation = 0x0,
    Text = 0x1,
    Binary = 0x2,
    Close = 0x8,
    Ping = 0x9,
    Pong = 0xa,
};

// One unfragmented frame. `mask`: a client's frame (tests), masked with `key`.
[[nodiscard]] std::string frame(Opcode opcode, std::string const& payload, bool mask = false, std::uint32_t key = 0x12345678);
// A close frame with its code and reason.
[[nodiscard]] std::string closeFrame(int code, std::string const& reason = {}, bool mask = false);

struct Message
{
    Opcode opcode = Text; // Text, Binary, Close, Ping or Pong (fragments joined)
    std::string payload;
};

class Decoder
{
public:
    // `requireMask`: frames from a client must be masked (a server's decoder); `maxMessage`: longer is an error.
    explicit Decoder(bool requireMask = true, std::size_t maxMessage = 1u << 20);
    // Takes bytes; the complete messages go to `out`. False on a protocol error (`error()` says which); the
    // connection is then to be closed (1002, or 1009 for a message too long).
    bool feed(char const* data, std::size_t size, std::vector<Message>& out);
    [[nodiscard]] std::string const& error() const { return error_; }
    [[nodiscard]] int errorCode() const { return errorCode_; }

private:
    bool requireMask_;
    std::size_t maxMessage_;
    std::string buffer_;
    std::string partial_;
    bool inMessage_ = false;
    Opcode partialOpcode_ = Text;
    std::string error_;
    int errorCode_ = 1002;
};

// The code of a close frame's payload (1005 when it has none).
[[nodiscard]] int closeCode(std::string const& payload);
} // namespace replay::ws
