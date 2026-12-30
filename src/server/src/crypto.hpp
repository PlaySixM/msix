// Hashing, random numbers and encodings (Windows CNG). Internal.
#pragma once

#include "msix/server/status.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace msix::server::detail {

[[nodiscard]] std::array<std::uint8_t, 32> sha256(std::string_view data);
[[nodiscard]] Status random_bytes(std::uint8_t* out, std::size_t n);
[[nodiscard]] Result<std::vector<std::uint8_t>> pbkdf2_sha256(std::string_view password, const std::vector<std::uint8_t>& salt,
                                                              std::uint32_t iterations, std::size_t length);
[[nodiscard]] std::string base64(const std::uint8_t* data, std::size_t n, bool url);
[[nodiscard]] Result<std::vector<std::uint8_t>> base64_decode(std::string_view text);
[[nodiscard]] std::string hex(const std::uint8_t* data, std::size_t n);
/// Compares without an early exit (the time depends only on the lengths).
[[nodiscard]] bool constant_time_equal(std::string_view a, std::string_view b) noexcept;

} // namespace msix::server::detail
