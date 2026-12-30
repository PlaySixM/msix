// Reference application protocol, built on MSix but owned by the application.
//
// MSix moves opaque bytes; the application defines what they mean. This header shows
// one way to do that: explicit channel roles, explicit little-endian serialisation, a
// message-type byte on the reliable channel, and bounds checks on every read (a peer
// that sends garbage must never crash the reader).
#pragma once

#include <msix/transport/msix_transport.hpp>

#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ref {

using namespace msix::net;

// ---- channel layout: identical on client and server ---------------------------------
inline constexpr ChannelId kEvents = 0;     ///< reliable: join/leave/chat/notices (also carries MSix control)
inline constexpr ChannelId kMovement = 1;   ///< unreliable sequenced: client -> server input
inline constexpr ChannelId kSnapshots = 2;  ///< unreliable sequenced: server -> client world state
inline constexpr std::uint32_t kApplicationId = 0x52454631; // "REF1"

/// Protocol versions: v1 = base, v2 adds a velocity to movement (both still accepted).
inline constexpr VersionRange kServerVersions{1, 2};

inline TransportConfig base_config() {
    TransportConfig c;
    c.backend = BackendKind::MsQuic;
    c.channels = {
        {Delivery::Reliable, Priority::Normal},
        {Delivery::UnreliableSequenced, Priority::High},
        {Delivery::UnreliableSequenced, Priority::High},
    };
    c.application_id = kApplicationId;
    c.protocol_versions = kServerVersions;
    c.timeouts.idle = std::chrono::seconds(10);
    return c;
}

// ---- minimal serialisation ----------------------------------------------------------
class Writer {
public:
    void u8(std::uint8_t v) { b_.push_back(static_cast<std::byte>(v)); }
    void u16(std::uint16_t v) { u8(static_cast<std::uint8_t>(v)); u8(static_cast<std::uint8_t>(v >> 8)); }
    void u32(std::uint32_t v) { for (int i = 0; i < 4; ++i) u8(static_cast<std::uint8_t>(v >> (8 * i))); }
    void f32(float v) { std::uint32_t u; std::memcpy(&u, &v, 4); u32(u); }
    void str(const std::string& s) { u16(static_cast<std::uint16_t>(s.size())); for (char c : s) u8(static_cast<std::uint8_t>(c)); }
    [[nodiscard]] std::span<const std::byte> bytes() const { return b_; }

private:
    std::vector<std::byte> b_;
};

class Reader {
public:
    explicit Reader(std::span<const std::byte> s) : s_(s) {}
    bool u8(std::uint8_t& v) { if (s_.empty()) return false; v = static_cast<std::uint8_t>(s_[0]); s_ = s_.subspan(1); return true; }
    bool u16(std::uint16_t& v) { std::uint8_t a, b; if (!u8(a) || !u8(b)) return false; v = static_cast<std::uint16_t>(a | b << 8); return true; }
    bool u32(std::uint32_t& v) { v = 0; for (int i = 0; i < 4; ++i) { std::uint8_t x; if (!u8(x)) return false; v |= std::uint32_t(x) << (8 * i); } return true; }
    bool f32(float& v) { std::uint32_t u; if (!u32(u)) return false; std::memcpy(&v, &u, 4); return true; }
    bool str(std::string& s, std::size_t max = 256) {
        std::uint16_t n; if (!u16(n) || n > max || n > s_.size()) return false;
        s.assign(reinterpret_cast<const char*>(s_.data()), n); s_ = s_.subspan(n); return true;
    }
    [[nodiscard]] bool done() const { return s_.empty(); }

private:
    std::span<const std::byte> s_;
};

// ---- reliable events (channel kEvents) ----------------------------------------------
enum class EventType : std::uint8_t { Welcome = 1, PlayerJoined = 2, PlayerLeft = 3, Chat = 4, Notice = 5 };

struct Event {
    EventType type{};
    std::uint32_t player = 0;   ///< subject player id
    std::string text;           ///< chat text / notice / player name
};

inline Writer encode(const Event& e) {
    Writer w;
    w.u8(static_cast<std::uint8_t>(e.type));
    w.u32(e.player);
    w.str(e.text);
    return w;
}

inline std::optional<Event> decode_event(std::span<const std::byte> b) {
    Reader r(b);
    Event e;
    std::uint8_t t;
    if (!r.u8(t) || t < 1 || t > 5 || !r.u32(e.player) || !r.str(e.text) || !r.done()) return std::nullopt;
    e.type = static_cast<EventType>(t);
    return e;
}

// ---- movement input (channel kMovement, client -> server) ---------------------------
struct Movement {
    std::uint32_t input_seq = 0;
    float x = 0, y = 0, z = 0;
    float vx = 0, vy = 0, vz = 0;   ///< protocol v2 only
};

inline Writer encode(const Movement& m, std::uint32_t version) {
    Writer w;
    w.u32(m.input_seq);
    w.f32(m.x); w.f32(m.y); w.f32(m.z);
    if (version >= 2) { w.f32(m.vx); w.f32(m.vy); w.f32(m.vz); }
    return w;
}

inline std::optional<Movement> decode_movement(std::span<const std::byte> b, std::uint32_t version) {
    Reader r(b);
    Movement m;
    if (!r.u32(m.input_seq) || !r.f32(m.x) || !r.f32(m.y) || !r.f32(m.z)) return std::nullopt;
    if (version >= 2 && (!r.f32(m.vx) || !r.f32(m.vy) || !r.f32(m.vz))) return std::nullopt;
    return r.done() ? std::optional<Movement>(m) : std::nullopt;
}

// ---- world snapshot (channel kSnapshots, server -> client) --------------------------
struct EntityState {
    std::uint32_t player = 0;
    float x = 0, y = 0, z = 0;
    std::uint32_t last_input = 0;   ///< for client-side reconciliation
};

struct Snapshot {
    std::uint32_t tick = 0;
    std::vector<EntityState> entities;
};

/// Entities per snapshot so a snapshot stays below the 1100-byte unreliable limit.
inline constexpr std::size_t kMaxEntitiesPerSnapshot = 60;

inline Writer encode(const Snapshot& s) {
    Writer w;
    w.u32(s.tick);
    w.u16(static_cast<std::uint16_t>(s.entities.size()));
    for (const auto& e : s.entities) { w.u32(e.player); w.f32(e.x); w.f32(e.y); w.f32(e.z); w.u32(e.last_input); }
    return w;
}

inline std::optional<Snapshot> decode_snapshot(std::span<const std::byte> b) {
    Reader r(b);
    Snapshot s;
    std::uint16_t n;
    if (!r.u32(s.tick) || !r.u16(n) || n > kMaxEntitiesPerSnapshot) return std::nullopt;
    s.entities.resize(n);
    for (auto& e : s.entities)
        if (!r.u32(e.player) || !r.f32(e.x) || !r.f32(e.y) || !r.f32(e.z) || !r.u32(e.last_input)) return std::nullopt;
    return r.done() ? std::optional<Snapshot>(s) : std::nullopt;
}

} // namespace ref
