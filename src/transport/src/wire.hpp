// MSix framing protocol (wire format version 2). Internal header.
//
// Every backend frame starts with a one-byte tag:
//
//   tag 0x00..0x1F  Data frame for application channel `tag`.
//                   Unreliable channels follow the tag with a little-endian u16
//                   sequence number; reliable channels carry the payload directly.
//   tag 0x80        Control frame, followed by a one-byte ControlType and its body.
//                   Control frames are only valid on the reliable path.
//
// Control bodies (all integers little-endian):
//   Hello    u32 magic 'MSIX', u8 wire_version, u32 application_id,
//            u32 version_min, u32 version_max, u8 channel_count,
//            channel_count x u8 channel descriptor (bit0 = unreliable, bits1-2 = priority),
//            u16 auth_token_length, auth_token bytes                         (v2)
//   Welcome  u32 negotiated_version
//   Reject   u8 DisconnectReason, u32 version_min, u32 version_max,
//            u32 application_code                                            (v2)
//   Goodbye  u32 application_code
//   Heartbeat (empty) keeps quiet connections observable for timeout detection
#pragma once

#include "msix/transport/config.hpp"
#include "msix/transport/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace msix::net::wire {

inline constexpr std::uint8_t kControlTag = 0x80;
inline constexpr std::uint32_t kHelloMagic = 0x5849534D; // "MSIX" little-endian
inline constexpr std::size_t kReliableDataHeader = 1;
inline constexpr std::size_t kUnreliableDataHeader = 3;
inline constexpr std::size_t kMaxHeader = kUnreliableDataHeader;

enum class ControlType : std::uint8_t {
    Hello = 1,
    Welcome = 2,
    Reject = 3,
    Goodbye = 4,
    Heartbeat = 5,
};

struct Hello {
    std::uint8_t wire_version = 0;
    std::uint32_t application_id = 0;
    VersionRange versions{};
    std::vector<std::uint8_t> channel_descriptors;
    std::vector<std::byte> auth_token;
};

struct Welcome {
    std::uint32_t version = 0;
};

struct Reject {
    DisconnectReason reason = DisconnectReason::ProtocolError;
    VersionRange versions{};
    std::uint32_t application_code = 0;
};

struct Goodbye {
    std::uint32_t application_code = 0;
};

/// Decoded frame. Exactly one alternative is meaningful, selected by `kind`.
struct Frame {
    enum class Kind : std::uint8_t { Data, Hello, Welcome, Reject, Goodbye, Heartbeat } kind = Kind::Data;
    ChannelId channel = 0;
    bool has_sequence = false;
    std::uint16_t sequence = 0;
    std::span<const std::byte> payload;
    Hello hello;
    Welcome welcome;
    Reject reject;
    Goodbye goodbye;
};

enum class DecodeError : std::uint8_t {
    None,
    Empty,
    UnknownTag,
    UnknownChannel,
    DeliveryMismatch,   ///< Data arrived on the wrong path for its channel.
    Truncated,
    TrailingBytes,
    ControlOnUnreliable,
    UnknownControl,
    BadMagic,
    PayloadTooLarge,
    BadReason,
};

[[nodiscard]] const char* to_string(DecodeError e) noexcept;

/// Channel descriptor byte for HELLO.
[[nodiscard]] std::uint8_t channel_descriptor(const ChannelConfig& c) noexcept;

/// Validates and decodes `bytes`. `channels` is the local channel layout and
/// `reliable` the backend path the frame arrived on.
[[nodiscard]] DecodeError decode(std::span<const std::byte> bytes, bool reliable,
                                 std::span<const ChannelConfig> channels,
                                 std::uint32_t max_reliable_payload, std::uint32_t max_unreliable_payload,
                                 Frame& out);

/// Writes a data header into `out` (at least kMaxHeader bytes) and returns its size.
[[nodiscard]] std::size_t write_data_header(std::byte* out, ChannelId channel, bool unreliable,
                                            std::uint16_t sequence) noexcept;

[[nodiscard]] std::vector<std::byte> encode_hello(const Hello& h);
[[nodiscard]] std::vector<std::byte> encode_welcome(const Welcome& w);
[[nodiscard]] std::vector<std::byte> encode_reject(const Reject& r);
[[nodiscard]] std::vector<std::byte> encode_goodbye(const Goodbye& g);
[[nodiscard]] std::vector<std::byte> encode_heartbeat();

/// True if sequence `a` is newer than `b` under 16-bit wrap-around (RFC 1982 style).
[[nodiscard]] constexpr bool sequence_newer(std::uint16_t a, std::uint16_t b) noexcept {
    return a != b && static_cast<std::uint16_t>(a - b) < 0x8000u;
}

/// Picks the highest version contained in both ranges. Returns false if disjoint
/// or either range is inverted.
[[nodiscard]] bool negotiate_version(VersionRange local, VersionRange remote, std::uint32_t& out) noexcept;

} // namespace msix::net::wire
