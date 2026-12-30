// Internal helpers: hashing, identifiers, time, JSON for Value. Not installed.
#pragma once

#include "msix/scripting/status.hpp"
#include "msix/scripting/value.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace msix::gameplay::detail {

[[nodiscard]] std::string sha256_hex(std::string_view data);
/// Random (version 4) UUID, lower-case, from the system CSPRNG.
[[nodiscard]] std::string new_uuid();
[[nodiscard]] bool valid_uuid(std::string_view s) noexcept;
[[nodiscard]] std::int64_t unix_ms_now();

/// Value <-> JSON text. Writing rejects nothing (strings are written as UTF-8, invalid
/// bytes replaced); reading is strict (RFC 8259, depth and size limits, no duplicate keys).
[[nodiscard]] std::string to_json(const script::Value& v);
[[nodiscard]] script::Result<script::Value> from_json(std::string_view text, std::size_t max_bytes = 1024 * 1024, int max_depth = 16);
/// Deepest nesting of a value (a scalar is 0, {a = 1} is 1). Stored documents must not
/// exceed kMaxStoredDepth, the depth from_json accepts by default, so they can be read back.
[[nodiscard]] int json_depth(const script::Value& v);
inline constexpr int kMaxStoredDepth = 16;

/// Checked arithmetic for money and quantities.
[[nodiscard]] inline bool add_overflows(std::int64_t a, std::int64_t b) noexcept {
    return (b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b);
}
[[nodiscard]] inline bool mul_overflows(std::int64_t a, std::int64_t b) noexcept {
    if (a == 0 || b == 0) return false;
    if (a > 0) return b > 0 ? a > INT64_MAX / b : b < INT64_MIN / a;
    return b > 0 ? a < INT64_MIN / b : a != 0 && b < INT64_MAX / a;
}

} // namespace msix::gameplay::detail
