// Internal helpers shared by socket-based backends (Windows).
#pragma once

#include "msix/transport/types.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

namespace msix::net::detail {

/// Reference-counted WSAStartup/WSACleanup.
class WinsockScope {
public:
    WinsockScope();
    ~WinsockScope();
    WinsockScope(const WinsockScope&) = delete;
    WinsockScope& operator=(const WinsockScope&) = delete;
    [[nodiscard]] bool ok() const noexcept { return ok_; }

private:
    bool ok_ = false;
};

/// Resolves host (numeric or name; empty = wildcard when `passive`) and port.
/// `family` may be AF_UNSPEC, AF_INET or AF_INET6.
[[nodiscard]] std::optional<sockaddr_storage> resolve(const Endpoint& ep, int family, bool passive, int* out_len = nullptr);

[[nodiscard]] Endpoint to_endpoint(const sockaddr* sa);

/// Sleeps for `d` using a high-resolution waitable timer (sub-millisecond on Windows 10 1803+).
void precise_sleep(std::chrono::microseconds d);

} // namespace msix::net::detail
