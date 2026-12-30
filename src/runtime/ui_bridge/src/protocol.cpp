// MSix UI IPC 1.0 codec (see protocol.hpp).
#include "msix/runtime/ui_bridge/protocol.hpp"

#include <cmath>
#include <limits>

namespace msix::rt::ui::ipc {
namespace {

constexpr std::uint32_t kMaxBody = MSIX_UI_IPC_MAX_MESSAGE - sizeof(msix_ui_ipc_header);
constexpr std::uint32_t kKnownViewFlags =
    MSIX_UI_IPC_VIEW_VISIBLE | MSIX_UI_IPC_VIEW_INPUT | MSIX_UI_IPC_VIEW_TRANSPARENT;

struct TypeInfo {
    std::size_t size;
    bool to_ui, to_game;
    const char* name;
};

TypeInfo info(std::uint16_t t) noexcept {
    switch (t) {
    case MSIX_UI_IPC_HELLO: return {sizeof(msix_ui_ipc_hello), true, false, "HELLO"};
    case MSIX_UI_IPC_HELLO_ACK: return {sizeof(msix_ui_ipc_hello_ack), false, true, "HELLO_ACK"};
    case MSIX_UI_IPC_VIEW_OPEN: return {sizeof(msix_ui_ipc_view_open), true, false, "VIEW_OPEN"};
    case MSIX_UI_IPC_VIEW_STATE: return {sizeof(msix_ui_ipc_view_state), false, true, "VIEW_STATE"};
    case MSIX_UI_IPC_VIEW_SET: return {sizeof(msix_ui_ipc_view_set), true, false, "VIEW_SET"};
    case MSIX_UI_IPC_VIEW_CLOSE: return {sizeof(msix_ui_ipc_view_ref), true, false, "VIEW_CLOSE"};
    case MSIX_UI_IPC_RING: return {sizeof(msix_ui_ipc_ring), false, true, "RING"};
    case MSIX_UI_IPC_RING_ACK: return {sizeof(msix_ui_ipc_ring_ack), true, false, "RING_ACK"};
    case MSIX_UI_IPC_FRAME_READY: return {sizeof(msix_ui_ipc_frame_ready), false, true, "FRAME_READY"};
    case MSIX_UI_IPC_INPUT: return {sizeof(msix_ui_ipc_input), true, false, "INPUT"};
    case MSIX_UI_IPC_FOCUS: return {sizeof(msix_ui_ipc_view_ref), true, false, "FOCUS"};
    case MSIX_UI_IPC_FOCUS_REQUEST: return {sizeof(msix_ui_ipc_view_ref), false, true, "FOCUS_REQUEST"};
    case MSIX_UI_IPC_CURSOR: return {sizeof(msix_ui_ipc_cursor), false, true, "CURSOR"};
    case MSIX_UI_IPC_SURFACE: return {sizeof(msix_ui_ipc_surface), true, false, "SURFACE"};
    case MSIX_UI_IPC_REPAINT: return {sizeof(msix_ui_ipc_view_ref), true, false, "REPAINT"};
    case MSIX_UI_IPC_BRIDGE: return {sizeof(msix_ui_ipc_bridge), true, true, "BRIDGE"};
    case MSIX_UI_IPC_DEVICE_RESET: return {sizeof(msix_ui_ipc_device_reset), true, false, "DEVICE_RESET"};
    case MSIX_UI_IPC_PING: return {sizeof(msix_ui_ipc_ping), true, false, "PING"};
    case MSIX_UI_IPC_PONG: return {sizeof(msix_ui_ipc_pong), false, true, "PONG"};
    case MSIX_UI_IPC_ERROR: return {sizeof(msix_ui_ipc_error), true, true, "ERROR"};
    case MSIX_UI_IPC_SHUTDOWN: return {0, true, false, "SHUTDOWN"};
    default: return {std::numeric_limits<std::size_t>::max(), false, false, "UNKNOWN"};
    }
}

bool rect_ok(const msix_ui_ipc_rect& r) noexcept {
    const auto lim = static_cast<std::int32_t>(MSIX_UI_IPC_MAX_EXTENT);
    return r.width >= 1 && r.height >= 1 && r.width <= lim && r.height <= lim && r.x >= -lim && r.x <= lim &&
           r.y >= -lim && r.y <= lim;
}

bool scale_ok(float s) noexcept { return std::isfinite(s) && s > 0.f && s <= 8.f; }

Decoded refuse(Decoded d, std::uint32_t code, const char* what) noexcept {
    d.error = code;
    d.what = what;
    d.payload = {};
    d.tail = {};
    return d;
}

} // namespace

std::size_t payload_size(std::uint16_t type) noexcept { return info(type).size; }

const char* type_name(std::uint16_t type) noexcept { return info(type).name; }

std::uint32_t check_header(const msix_ui_ipc_header& h) noexcept {
    if (h.length > kMaxBody)
        return MSIX_UI_IPC_ERR_TOO_LARGE;
    if ((h.version >> 8) != (MSIX_UI_IPC_VERSION >> 8))
        return MSIX_UI_IPC_ERR_VERSION;
    const TypeInfo t = info(h.type);
    if (t.size == std::numeric_limits<std::size_t>::max() || h.length < t.size)
        return MSIX_UI_IPC_ERR_MALFORMED;
    return 0;
}

Decoded decode(std::span<const std::uint8_t> m, Dir dir) noexcept {
    Decoded d;
    constexpr auto M = MSIX_UI_IPC_ERR_MALFORMED;
    if (m.size() < sizeof(msix_ui_ipc_header))
        return refuse(d, M, "short header");
    if (m.size() > MSIX_UI_IPC_MAX_MESSAGE)
        return refuse(d, MSIX_UI_IPC_ERR_TOO_LARGE, "message above 64 KiB");
    msix_ui_ipc_header h{};
    std::memcpy(&h, m.data(), sizeof(h));
    d.type = h.type;
    d.version = h.version;
    if (h.length != m.size() - sizeof(h))
        return refuse(d, M, "header length does not match the message");
    if (const auto e = check_header(h); e != 0)
        return refuse(d, e, e == MSIX_UI_IPC_ERR_VERSION ? "major version" : "unknown type or short payload");
    const TypeInfo t = info(h.type);
    if ((dir == Dir::to_ui && !t.to_ui) || (dir == Dir::to_game && !t.to_game))
        return refuse(d, M, "message in the wrong direction");
    d.payload = m.subspan(sizeof(h), t.size);
    const auto rest = m.subspan(sizeof(h) + t.size);
    std::size_t tail = 0;

    switch (h.type) {
    case MSIX_UI_IPC_HELLO: {
        const auto p = d.as<msix_ui_ipc_hello>();
        if (p.reserved0 != 0 || p.version_min > p.version_max || p.max_views < 1 ||
            p.max_views > MSIX_UI_IPC_MAX_VIEWS || p.surface_width < 1 || p.surface_height < 1 ||
            p.surface_width > MSIX_UI_IPC_MAX_EXTENT || p.surface_height > MSIX_UI_IPC_MAX_EXTENT || !scale_ok(p.scale))
            return refuse(d, M, "HELLO fields");
        break;
    }
    case MSIX_UI_IPC_HELLO_ACK: {
        const auto p = d.as<msix_ui_ipc_hello_ack>();
        if (p.reserved0 != 0 || p.reserved1 != 0 || p.engine_name_size > MSIX_UI_IPC_MAX_ENGINE_NAME ||
            p.max_views < 1 || p.max_views > MSIX_UI_IPC_MAX_VIEWS)
            return refuse(d, M, "HELLO_ACK fields");
        tail = p.engine_name_size;
        break;
    }
    case MSIX_UI_IPC_VIEW_OPEN: {
        const auto p = d.as<msix_ui_ipc_view_open>();
        if (p.reserved0 != 0 || (p.flags & ~kKnownViewFlags) != 0 || !rect_ok(p.bounds) || p.resource_id_size < 1 ||
            p.resource_id_size > MSIX_UI_IPC_MAX_ID || p.view_name_size < 1 || p.view_name_size > MSIX_UI_IPC_MAX_ID ||
            p.partition_size > MSIX_UI_IPC_MAX_ID || p.query_size > MSIX_UI_IPC_MAX_QUERY)
            return refuse(d, M, "VIEW_OPEN fields");
        tail = std::size_t{p.resource_id_size} + p.view_name_size + p.partition_size + p.query_size;
        break;
    }
    case MSIX_UI_IPC_VIEW_STATE: {
        const auto p = d.as<msix_ui_ipc_view_state>();
        if (p.state < MSIX_UI_IPC_VIEW_LOADING || p.state > MSIX_UI_IPC_VIEW_CRASHED ||
            (p.view == 0 && p.state != MSIX_UI_IPC_VIEW_FAILED))
            return refuse(d, M, "VIEW_STATE fields");
        break;
    }
    case MSIX_UI_IPC_VIEW_SET: {
        const auto p = d.as<msix_ui_ipc_view_set>();
        if (p.reserved0 != 0 || p.view == 0 || (p.flags & ~kKnownViewFlags) != 0 || !rect_ok(p.bounds))
            return refuse(d, M, "VIEW_SET fields");
        break;
    }
    case MSIX_UI_IPC_VIEW_CLOSE:
    case MSIX_UI_IPC_FOCUS:
    case MSIX_UI_IPC_FOCUS_REQUEST:
    case MSIX_UI_IPC_REPAINT: {
        const auto p = d.as<msix_ui_ipc_view_ref>();
        if (p.reserved0 != 0 || (p.view == 0 && (h.type == MSIX_UI_IPC_VIEW_CLOSE || h.type == MSIX_UI_IPC_FOCUS_REQUEST)))
            return refuse(d, M, "view reference fields");
        break;
    }
    case MSIX_UI_IPC_RING: {
        const auto p = d.as<msix_ui_ipc_ring>();
        if (p.reserved0 != 0 || p.view == 0 || p.generation == 0 || p.slot_count < MSIX_UI_IPC_MIN_RING ||
            p.slot_count > MSIX_UI_IPC_MAX_RING || p.width < 1 || p.height < 1 || p.width > MSIX_UI_IPC_MAX_EXTENT ||
            p.height > MSIX_UI_IPC_MAX_EXTENT || p.dxgi_format != 87u)
            return refuse(d, M, "RING fields");
        tail = std::size_t{p.slot_count} * sizeof(std::uint64_t);
        break;
    }
    case MSIX_UI_IPC_RING_ACK: {
        const auto p = d.as<msix_ui_ipc_ring_ack>();
        if (p.reserved0 != 0 || p.view == 0)
            return refuse(d, M, "RING_ACK fields");
        break;
    }
    case MSIX_UI_IPC_FRAME_READY: {
        const auto p = d.as<msix_ui_ipc_frame_ready>();
        if (p.reserved0 != 0 || p.view == 0 || p.dirty_count > MSIX_UI_IPC_MAX_DIRTY)
            return refuse(d, M, "FRAME_READY fields");
        tail = std::size_t{p.dirty_count} * sizeof(msix_ui_ipc_rect);
        if (rest.size() == tail)
            for (std::size_t i = 0; i < p.dirty_count; ++i) {
                msix_ui_ipc_rect r{};
                std::memcpy(&r, rest.data() + i * sizeof(r), sizeof(r));
                if (r.x < 0 || r.y < 0 || r.width < 0 || r.height < 0)
                    return refuse(d, M, "FRAME_READY dirty rectangle");
            }
        break;
    }
    case MSIX_UI_IPC_INPUT: {
        const auto p = d.as<msix_ui_ipc_input>();
        if (p.reserved0 != 0 || p.view == 0 || p.kind < 1 || p.kind > 9 || p.text_size > MSIX_UI_IPC_MAX_TEXT)
            return refuse(d, M, "INPUT fields");
        tail = p.text_size;
        break;
    }
    case MSIX_UI_IPC_CURSOR: break; // unknown shapes are POINTER (forward compatible)
    case MSIX_UI_IPC_SURFACE: {
        const auto p = d.as<msix_ui_ipc_surface>();
        if (p.reserved0 != 0 || p.width < 1 || p.height < 1 || p.width > MSIX_UI_IPC_MAX_EXTENT ||
            p.height > MSIX_UI_IPC_MAX_EXTENT || !scale_ok(p.scale))
            return refuse(d, M, "SURFACE fields");
        break;
    }
    case MSIX_UI_IPC_BRIDGE: {
        const auto p = d.as<msix_ui_ipc_bridge>();
        if (p.view == 0)
            return refuse(d, M, "BRIDGE view");
        if (p.size > MSIX_UI_IPC_MAX_BRIDGE)
            return refuse(d, MSIX_UI_IPC_ERR_TOO_LARGE, "BRIDGE above 65520 bytes");
        tail = p.size;
        break;
    }
    case MSIX_UI_IPC_DEVICE_RESET:
    case MSIX_UI_IPC_PING: break;
    case MSIX_UI_IPC_PONG: {
        if (d.as<msix_ui_ipc_pong>().reserved0 != 0)
            return refuse(d, M, "PONG fields");
        break;
    }
    case MSIX_UI_IPC_ERROR: {
        const auto p = d.as<msix_ui_ipc_error>();
        if (p.text_size > MSIX_UI_IPC_MAX_ERROR_TEXT)
            return refuse(d, M, "ERROR text");
        tail = p.text_size;
        break;
    }
    case MSIX_UI_IPC_SHUTDOWN: break;
    default: return refuse(d, M, "unknown type");
    }
    if (rest.size() != tail)
        return refuse(d, M, "variable part does not match the declared sizes");
    d.tail = rest;
    return d;
}

Bytes encode_empty(std::uint16_t type) {
    Bytes b(sizeof(msix_ui_ipc_header));
    msix_ui_ipc_header h{};
    h.length = 0;
    h.type = type;
    h.version = MSIX_UI_IPC_VERSION;
    std::memcpy(b.data(), &h, sizeof(h));
    return b;
}

Bytes encode_error(std::uint32_t code, std::string_view text) {
    if (text.size() > MSIX_UI_IPC_MAX_ERROR_TEXT)
        text = text.substr(0, MSIX_UI_IPC_MAX_ERROR_TEXT);
    msix_ui_ipc_error e{code, static_cast<std::uint32_t>(text.size())};
    return encode(MSIX_UI_IPC_ERROR, e, {bytes_of(text)});
}

} // namespace msix::rt::ui::ipc
