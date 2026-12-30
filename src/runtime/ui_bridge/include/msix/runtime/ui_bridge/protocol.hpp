// MSix UI IPC 1.0 codec (UI_IPC_PROTOCOL.md, msix_ui_ipc.h): building and strictly validating
// messages. Shared by the game-side bridge and the synthetic UI-host peer. No I/O, no threads.
#pragma once

#include "msix/runtime/msix_ui_ipc.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace msix::rt::ui::ipc {

/// Direction of travel: messages the UI host may receive, or messages the game may receive.
enum class Dir { to_ui, to_game };

using Bytes = std::vector<std::uint8_t>;

struct Decoded {
    std::uint32_t error = 0;      ///< 0, or MSIX_UI_IPC_ERR_* describing why the message was refused
    const char* what = "";        ///< static description of the refusal
    std::uint16_t type = 0;
    std::uint16_t version = 0;
    std::span<const std::uint8_t> payload; ///< fixed payload (exactly the struct size)
    std::span<const std::uint8_t> tail;    ///< variable part (exactly what the payload declares)

    [[nodiscard]] bool ok() const noexcept { return error == 0; }
    /// Copy of the fixed payload; T must be the payload struct of `type`.
    template <typename T>
    [[nodiscard]] T as() const noexcept {
        static_assert(std::is_trivially_copyable_v<T>);
        T v{};
        std::memcpy(&v, payload.data(), payload.size() < sizeof(T) ? payload.size() : sizeof(T));
        return v;
    }
};

/// Fixed payload size of a message type (0 for SHUTDOWN); SIZE_MAX for an unknown type.
[[nodiscard]] std::size_t payload_size(std::uint16_t type) noexcept;

/// Validates one complete message (header included) received in direction `dir`. Checks:
/// header length = message size - 8, total <= 64 KiB, known type, correct direction, major
/// version 1, exact payload and tail sizes, every count against its maximum, reserved fields
/// zero, and per-type value ranges. The returned spans point into `message`.
[[nodiscard]] Decoded decode(std::span<const std::uint8_t> message, Dir dir) noexcept;

/// Validates only a header (the reader uses it before reading the rest).
/// Returns 0 or MSIX_UI_IPC_ERR_TOO_LARGE / MALFORMED.
[[nodiscard]] std::uint32_t check_header(const msix_ui_ipc_header& h) noexcept;

/// Builds a message: header, payload struct, then the tail pieces in order.
template <typename T>
[[nodiscard]] Bytes encode(std::uint16_t type, const T& payload,
                           std::initializer_list<std::span<const std::uint8_t>> tails = {}) {
    static_assert(std::is_trivially_copyable_v<T>);
    std::size_t n = sizeof(msix_ui_ipc_header) + sizeof(T);
    for (auto& t : tails)
        n += t.size();
    Bytes b(n);
    msix_ui_ipc_header h{};
    h.length = static_cast<std::uint32_t>(n - sizeof(h));
    h.type = type;
    h.version = MSIX_UI_IPC_VERSION;
    std::memcpy(b.data(), &h, sizeof(h));
    std::memcpy(b.data() + sizeof(h), &payload, sizeof(T));
    std::size_t off = sizeof(h) + sizeof(T);
    for (auto& t : tails) {
        if (!t.empty())
            std::memcpy(b.data() + off, t.data(), t.size());
        off += t.size();
    }
    return b;
}

/// SHUTDOWN (no payload).
[[nodiscard]] Bytes encode_empty(std::uint16_t type);

[[nodiscard]] inline std::span<const std::uint8_t> bytes_of(std::string_view s) noexcept {
    return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}

[[nodiscard]] Bytes encode_error(std::uint32_t code, std::string_view text);

/// Name for logs ("FRAME_READY"); "UNKNOWN" otherwise.
[[nodiscard]] const char* type_name(std::uint16_t type) noexcept;

} // namespace msix::rt::ui::ipc
