// Unit tests: MSix framing, sequencing arithmetic, version negotiation, config validation.
#include "test_framework.hpp"

#include "wire.hpp"

#include "msix/transport/config.hpp"
#include "msix/transport/transport.hpp" // kWireFormatVersion

#include <vector>

using namespace msix::net;
using namespace msix::net::wire;

namespace {

std::vector<ChannelConfig> layout() {
    return {{Delivery::Reliable, Priority::Normal}, {Delivery::UnreliableSequenced, Priority::High}};
}

std::vector<std::byte> bytes(std::initializer_list<int> v) {
    std::vector<std::byte> out;
    for (int b : v) out.push_back(static_cast<std::byte>(b));
    return out;
}

DecodeError decode_bytes(const std::vector<std::byte>& b, bool reliable, Frame& f, std::uint32_t max_rel = 1024,
                         std::uint32_t max_unrel = 64) {
    const auto ch = layout();
    return decode(b, reliable, ch, max_rel, max_unrel, f);
}

} // namespace

MSIX_TEST(hello_roundtrip) {
    Hello h;
    h.wire_version = kWireFormatVersion;
    h.application_id = 0xABCDEF01;
    h.versions = {3, 7};
    for (const auto& c : layout()) h.channel_descriptors.push_back(channel_descriptor(c));
    const auto enc = encode_hello(h);
    Frame f;
    CHECK_EQ(decode_bytes(enc, true, f), DecodeError::None);
    CHECK_EQ(f.kind, Frame::Kind::Hello);
    CHECK_EQ(f.hello.wire_version, kWireFormatVersion);
    CHECK_EQ(f.hello.application_id, 0xABCDEF01u);
    CHECK_EQ(f.hello.versions.min, 3u);
    CHECK_EQ(f.hello.versions.max, 7u);
    CHECK(f.hello.channel_descriptors == h.channel_descriptors);
}

MSIX_TEST(control_roundtrips) {
    Frame f;
    CHECK_EQ(decode_bytes(encode_welcome({42}), true, f), DecodeError::None);
    CHECK_EQ(f.kind, Frame::Kind::Welcome);
    CHECK_EQ(f.welcome.version, 42u);
    CHECK_EQ(decode_bytes(encode_reject({DisconnectReason::ServerFull, {1, 4}}), true, f), DecodeError::None);
    CHECK_EQ(f.kind, Frame::Kind::Reject);
    CHECK_EQ(f.reject.reason, DisconnectReason::ServerFull);
    CHECK_EQ(f.reject.versions.max, 4u);
    CHECK_EQ(decode_bytes(encode_goodbye({0xDEAD}), true, f), DecodeError::None);
    CHECK_EQ(f.kind, Frame::Kind::Goodbye);
    CHECK_EQ(f.goodbye.application_code, 0xDEADu);
    CHECK_EQ(decode_bytes(encode_heartbeat(), true, f), DecodeError::None);
    CHECK_EQ(f.kind, Frame::Kind::Heartbeat);
    CHECK_EQ(decode_bytes(encode_heartbeat(), false, f), DecodeError::ControlOnUnreliable);
}

MSIX_TEST(data_header_reliable_and_unreliable) {
    std::byte hdr[kMaxHeader];
    CHECK_EQ(write_data_header(hdr, 0, false, 0), kReliableDataHeader);
    CHECK_EQ(write_data_header(hdr, 1, true, 0xBEEF), kUnreliableDataHeader);
    std::vector<std::byte> frame(hdr, hdr + kUnreliableDataHeader);
    frame.push_back(std::byte{7});
    Frame f;
    CHECK_EQ(decode_bytes(frame, false, f), DecodeError::None);
    CHECK_EQ(f.kind, Frame::Kind::Data);
    CHECK_EQ(f.channel, 1);
    CHECK(f.has_sequence);
    CHECK_EQ(f.sequence, 0xBEEF);
    CHECK_EQ(f.payload.size(), 1u);
}

MSIX_TEST(malformed_frames_are_rejected) {
    Frame f;
    CHECK_EQ(decode_bytes({}, true, f), DecodeError::Empty);
    CHECK_EQ(decode_bytes(bytes({0x40}), true, f), DecodeError::UnknownTag);          // >= 32, not control
    CHECK_EQ(decode_bytes(bytes({0x05, 1}), true, f), DecodeError::UnknownChannel);   // channel 5 not declared
    CHECK_EQ(decode_bytes(bytes({0x00, 1}), false, f), DecodeError::DeliveryMismatch); // reliable ch on unreliable path
    CHECK_EQ(decode_bytes(bytes({0x01, 1, 2}), true, f), DecodeError::DeliveryMismatch);
    CHECK_EQ(decode_bytes(bytes({0x01, 1}), false, f), DecodeError::Truncated);       // sequence needs 2 bytes
    CHECK_EQ(decode_bytes(bytes({0x80, 2, 0, 0, 0, 0}), false, f), DecodeError::ControlOnUnreliable);
    CHECK_EQ(decode_bytes(bytes({0x80, 99}), true, f), DecodeError::UnknownControl);
    CHECK_EQ(decode_bytes(bytes({0x80}), true, f), DecodeError::Truncated);
    CHECK_EQ(decode_bytes(bytes({0x80, 1, 'X', 'X', 'X', 'X'}), true, f), DecodeError::BadMagic);
    CHECK_EQ(decode_bytes(bytes({0x80, 2, 1, 0, 0, 0, 9}), true, f), DecodeError::TrailingBytes);
    CHECK_EQ(decode_bytes(bytes({0x80, 3, 200, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}), true, f), DecodeError::BadReason);
    // A v1-sized REJECT (no application code) is truncated under wire format v2.
    CHECK_EQ(decode_bytes(bytes({0x80, 3, 1, 0, 0, 0, 0, 0, 0, 0, 0}), true, f), DecodeError::Truncated);
    // Hello truncated in the channel descriptor list.
    auto hello = encode_hello({kWireFormatVersion, 1, {1, 1}, {0, 1}});
    hello.pop_back();
    CHECK_EQ(decode_bytes(hello, true, f), DecodeError::Truncated);
}

MSIX_TEST(payload_size_limits_enforced) {
    Frame f;
    std::vector<std::byte> big(1 + 1025, std::byte{0});
    CHECK_EQ(decode_bytes(big, true, f, 1024, 64), DecodeError::PayloadTooLarge);
    big.resize(1 + 1024);
    CHECK_EQ(decode_bytes(big, true, f, 1024, 64), DecodeError::None);
    std::vector<std::byte> u(3 + 65, std::byte{0});
    u[0] = std::byte{1};
    CHECK_EQ(decode_bytes(u, false, f, 1024, 64), DecodeError::PayloadTooLarge);
}

MSIX_TEST(sequence_wraparound) {
    CHECK(sequence_newer(1, 0));
    CHECK(!sequence_newer(0, 1));
    CHECK(!sequence_newer(5, 5));
    CHECK(sequence_newer(0, 65535));       // wrapped
    CHECK(sequence_newer(10, 65530));
    CHECK(!sequence_newer(65530, 10));
    CHECK(sequence_newer(0x7FFF, 0));      // just under half range is newer
    CHECK(!sequence_newer(0x8000, 0));     // half range away counts as old
}

MSIX_TEST(version_negotiation) {
    std::uint32_t v = 0;
    CHECK(negotiate_version({1, 3}, {2, 5}, v));
    CHECK_EQ(v, 3u);
    CHECK(negotiate_version({4, 4}, {1, 9}, v));
    CHECK_EQ(v, 4u);
    CHECK(!negotiate_version({1, 2}, {3, 4}, v));
    CHECK(!negotiate_version({5, 1}, {1, 9}, v)); // inverted range
}

MSIX_TEST(config_validation) {
    TransportConfig c;
    CHECK_EQ(validate(c), ErrorCode::None);
    std::string why;
    c.channels.clear();
    CHECK_EQ(validate(c, &why), ErrorCode::InvalidArgument);
    CHECK(!why.empty());
    c.channels = {{Delivery::UnreliableSequenced, Priority::Normal}};
    CHECK_EQ(validate(c), ErrorCode::InvalidArgument); // channel 0 must be reliable
    c.channels = std::vector<ChannelConfig>(kMaxChannels + 1);
    CHECK_EQ(validate(c), ErrorCode::InvalidArgument);
    c = TransportConfig{};
    c.protocol_versions = {3, 2};
    CHECK_EQ(validate(c), ErrorCode::InvalidArgument);
    c = TransportConfig{};
    c.max_queued_bytes_per_connection = 10;
    CHECK_EQ(validate(c), ErrorCode::InvalidArgument);
}

MSIX_TEST(backend_kind_parsing) {
    BackendKind k{};
    CHECK(parse_backend_kind("GNS", k));
    CHECK_EQ(k, BackendKind::GameNetworkingSockets);
    CHECK(parse_backend_kind("enet", k));
    CHECK_EQ(k, BackendKind::ENet);
    CHECK(parse_backend_kind("msquic", k));
    CHECK_EQ(k, BackendKind::MsQuic);
    CHECK(!parse_backend_kind("tcp", k));
}

// 0.3.1 (audit A-M7): the HELLO prefix (magic, wire version) is frozen. A HELLO from
// another wire format is reported with its version and not parsed further, so the
// server can answer REJECT(VersionMismatch) instead of a malformed-frame close.
MSIX_TEST(hello_from_another_wire_format_reports_its_version) {
    // tag, type Hello, magic "MSIX", wire version 3, then a layout v2 cannot parse.
    auto b = bytes({0x80, 1, 'M', 'S', 'I', 'X', 3, 0xFF});
    Frame f;
    CHECK_EQ(decode_bytes(b, true, f), DecodeError::None);
    CHECK_EQ(f.kind, Frame::Kind::Hello);
    CHECK_EQ(f.hello.wire_version, 3);
    // Only the frozen prefix is required.
    CHECK_EQ(decode_bytes(bytes({0x80, 1, 'M', 'S', 'I', 'X'}), true, f), DecodeError::Truncated);
}

MSIX_TEST(hello_ignores_extension_bytes_after_the_token) {
    Hello h;
    h.wire_version = kWireFormatVersion;
    h.application_id = 7;
    h.versions = {1, 2};
    h.auth_token = {std::byte{0xAA}, std::byte{0xBB}};
    auto enc = encode_hello(h);
    enc.push_back(std::byte{0x42}); // a future optional field
    Frame f;
    CHECK_EQ(decode_bytes(enc, true, f), DecodeError::None);
    CHECK_EQ(f.hello.application_id, 7u);
    CHECK_EQ(f.hello.auth_token.size(), 2u);
}
