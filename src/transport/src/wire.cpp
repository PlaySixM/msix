#include "wire.hpp"

#include "msix/transport/transport.hpp" // kWireFormatVersion

#include <algorithm>
#include <cstring>

namespace msix::net::wire {
namespace {

class Writer {
public:
    explicit Writer(std::size_t reserve) { buf_.reserve(reserve); }
    void u8(std::uint8_t v) { buf_.push_back(static_cast<std::byte>(v)); }
    void u16(std::uint16_t v) {
        u8(static_cast<std::uint8_t>(v));
        u8(static_cast<std::uint8_t>(v >> 8));
    }
    void u32(std::uint32_t v) {
        for (int i = 0; i < 4; ++i) u8(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    void bytes(std::span<const std::byte> b) { buf_.insert(buf_.end(), b.begin(), b.end()); }
    std::vector<std::byte> take() { return std::move(buf_); }

private:
    std::vector<std::byte> buf_;
};

class Reader {
public:
    explicit Reader(std::span<const std::byte> s) : s_(s) {}
    bool u8(std::uint8_t& v) {
        if (s_.size() < 1) return false;
        v = static_cast<std::uint8_t>(s_[0]);
        s_ = s_.subspan(1);
        return true;
    }
    bool u16(std::uint16_t& v) {
        if (s_.size() < 2) return false;
        v = static_cast<std::uint16_t>(static_cast<std::uint8_t>(s_[0]) |
                                       (static_cast<std::uint8_t>(s_[1]) << 8));
        s_ = s_.subspan(2);
        return true;
    }
    bool u32(std::uint32_t& v) {
        if (s_.size() < 4) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(s_[i])) << (8 * i);
        s_ = s_.subspan(4);
        return true;
    }
    void skip(std::size_t n) { s_ = s_.subspan(n); }
    [[nodiscard]] std::span<const std::byte> rest() const { return s_; }
    [[nodiscard]] bool empty() const { return s_.empty(); }

private:
    std::span<const std::byte> s_;
};

DecodeError decode_control(Reader& r, Frame& out) {
    std::uint8_t type = 0;
    if (!r.u8(type)) return DecodeError::Truncated;
    switch (static_cast<ControlType>(type)) {
    case ControlType::Hello: {
        std::uint32_t magic = 0;
        std::uint8_t count = 0;
        Hello& h = out.hello;
        if (!r.u32(magic)) return DecodeError::Truncated;
        if (magic != kHelloMagic) return DecodeError::BadMagic;
        // The magic and the wire version are the frozen prefix of every HELLO. A peer on
        // another wire format is answered with REJECT(VersionMismatch) by the session
        // layer, so the rest of its HELLO (whose layout may differ) is not parsed.
        if (!r.u8(h.wire_version)) return DecodeError::Truncated;
        if (h.wire_version != kWireFormatVersion) {
            out.kind = Frame::Kind::Hello;
            return DecodeError::None;
        }
        if (!r.u32(h.application_id) || !r.u32(h.versions.min) || !r.u32(h.versions.max) || !r.u8(count))
            return DecodeError::Truncated;
        h.channel_descriptors.resize(count);
        for (auto& d : h.channel_descriptors)
            if (!r.u8(d)) return DecodeError::Truncated;
        std::uint16_t token_len = 0;
        if (!r.u16(token_len)) return DecodeError::Truncated;
        if (r.rest().size() < token_len) return DecodeError::Truncated;
        h.auth_token.assign(r.rest().begin(), r.rest().begin() + token_len);
        r.skip(token_len);
        out.kind = Frame::Kind::Hello;
        // Bytes after the token are reserved for optional HELLO extensions within wire
        // format 2 and ignored here. 0.3.0 servers still reject them (TrailingBytes), so
        // clients may only send extensions once 0.3.0 servers are retired.
        return DecodeError::None;
    }
    case ControlType::Welcome:
        if (!r.u32(out.welcome.version)) return DecodeError::Truncated;
        out.kind = Frame::Kind::Welcome;
        break;
    case ControlType::Reject: {
        std::uint8_t reason = 0;
        if (!r.u8(reason) || !r.u32(out.reject.versions.min) || !r.u32(out.reject.versions.max) ||
            !r.u32(out.reject.application_code))
            return DecodeError::Truncated;
        if (reason > static_cast<std::uint8_t>(DisconnectReason::AddressLimit)) return DecodeError::BadReason;
        out.reject.reason = static_cast<DisconnectReason>(reason);
        out.kind = Frame::Kind::Reject;
        break;
    }
    case ControlType::Goodbye:
        if (!r.u32(out.goodbye.application_code)) return DecodeError::Truncated;
        out.kind = Frame::Kind::Goodbye;
        break;
    case ControlType::Heartbeat:
        out.kind = Frame::Kind::Heartbeat;
        break;
    default:
        return DecodeError::UnknownControl;
    }
    return r.empty() ? DecodeError::None : DecodeError::TrailingBytes;
}

} // namespace

const char* to_string(DecodeError e) noexcept {
    switch (e) {
    case DecodeError::None: return "none";
    case DecodeError::Empty: return "empty frame";
    case DecodeError::UnknownTag: return "unknown frame tag";
    case DecodeError::UnknownChannel: return "unknown channel";
    case DecodeError::DeliveryMismatch: return "delivery mode does not match channel";
    case DecodeError::Truncated: return "truncated frame";
    case DecodeError::TrailingBytes: return "trailing bytes after control frame";
    case DecodeError::ControlOnUnreliable: return "control frame on unreliable path";
    case DecodeError::UnknownControl: return "unknown control frame type";
    case DecodeError::BadMagic: return "bad hello magic";
    case DecodeError::PayloadTooLarge: return "payload exceeds configured maximum";
    case DecodeError::BadReason: return "invalid reject reason";
    }
    return "?";
}

std::uint8_t channel_descriptor(const ChannelConfig& c) noexcept {
    return static_cast<std::uint8_t>((c.delivery == Delivery::UnreliableSequenced ? 1u : 0u) |
                                     (static_cast<unsigned>(c.priority) & 3u) << 1);
}

DecodeError decode(std::span<const std::byte> bytes, bool reliable, std::span<const ChannelConfig> channels,
                   std::uint32_t max_reliable_payload, std::uint32_t max_unreliable_payload, Frame& out) {
    if (bytes.empty()) return DecodeError::Empty;
    Reader r(bytes);
    std::uint8_t tag = 0;
    (void)r.u8(tag);

    if (tag == kControlTag) {
        if (!reliable) return DecodeError::ControlOnUnreliable;
        return decode_control(r, out);
    }
    if (tag >= kMaxChannels) return DecodeError::UnknownTag;
    if (tag >= channels.size()) return DecodeError::UnknownChannel;

    const bool unreliable_channel = channels[tag].delivery == Delivery::UnreliableSequenced;
    if (unreliable_channel == reliable) return DecodeError::DeliveryMismatch;

    out.kind = Frame::Kind::Data;
    out.channel = tag;
    out.has_sequence = unreliable_channel;
    if (unreliable_channel && !r.u16(out.sequence)) return DecodeError::Truncated;
    out.payload = r.rest();
    const std::uint32_t limit = unreliable_channel ? max_unreliable_payload : max_reliable_payload;
    if (out.payload.size() > limit) return DecodeError::PayloadTooLarge;
    return DecodeError::None;
}

std::size_t write_data_header(std::byte* out, ChannelId channel, bool unreliable, std::uint16_t sequence) noexcept {
    out[0] = static_cast<std::byte>(channel);
    if (!unreliable) return kReliableDataHeader;
    out[1] = static_cast<std::byte>(sequence & 0xFF);
    out[2] = static_cast<std::byte>(sequence >> 8);
    return kUnreliableDataHeader;
}

std::vector<std::byte> encode_hello(const Hello& h) {
    Writer w(21 + h.channel_descriptors.size() + h.auth_token.size());
    w.u8(kControlTag);
    w.u8(static_cast<std::uint8_t>(ControlType::Hello));
    w.u32(kHelloMagic);
    w.u8(h.wire_version);
    w.u32(h.application_id);
    w.u32(h.versions.min);
    w.u32(h.versions.max);
    w.u8(static_cast<std::uint8_t>(h.channel_descriptors.size()));
    for (auto d : h.channel_descriptors) w.u8(d);
    w.u16(static_cast<std::uint16_t>(h.auth_token.size()));
    w.bytes(h.auth_token);
    return w.take();
}

std::vector<std::byte> encode_welcome(const Welcome& m) {
    Writer w(6);
    w.u8(kControlTag);
    w.u8(static_cast<std::uint8_t>(ControlType::Welcome));
    w.u32(m.version);
    return w.take();
}

std::vector<std::byte> encode_reject(const Reject& m) {
    Writer w(15);
    w.u8(kControlTag);
    w.u8(static_cast<std::uint8_t>(ControlType::Reject));
    w.u8(static_cast<std::uint8_t>(m.reason));
    w.u32(m.versions.min);
    w.u32(m.versions.max);
    w.u32(m.application_code);
    return w.take();
}

std::vector<std::byte> encode_goodbye(const Goodbye& m) {
    Writer w(6);
    w.u8(kControlTag);
    w.u8(static_cast<std::uint8_t>(ControlType::Goodbye));
    w.u32(m.application_code);
    return w.take();
}

std::vector<std::byte> encode_heartbeat() {
    Writer w(2);
    w.u8(kControlTag);
    w.u8(static_cast<std::uint8_t>(ControlType::Heartbeat));
    return w.take();
}

bool negotiate_version(VersionRange local, VersionRange remote, std::uint32_t& out) noexcept {
    if (local.min > local.max || remote.min > remote.max) return false;
    const std::uint32_t lo = std::max(local.min, remote.min);
    const std::uint32_t hi = std::min(local.max, remote.max);
    if (lo > hi) return false;
    out = hi;
    return true;
}

} // namespace msix::net::wire
