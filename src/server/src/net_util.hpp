// Address parsing for the configuration and the management API. Internal.
#pragma once

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace msix::server::detail {

struct ParsedAddress {
    int family = AF_INET;
    in_addr v4{};
    in6_addr v6{};
    bool loopback = false;
};

/// An IPv4 or IPv6 literal (no host names, no zone ids, no brackets).
inline std::optional<ParsedAddress> parse_address(std::string_view text) {
    if (text.empty() || text.size() > 45) return std::nullopt;
    const std::string s(text);
    ParsedAddress a;
    if (inet_pton(AF_INET, s.c_str(), &a.v4) == 1) {
        a.family = AF_INET;
        a.loopback = (ntohl(a.v4.s_addr) >> 24) == 127;
        return a;
    }
    if (inet_pton(AF_INET6, s.c_str(), &a.v6) == 1) {
        a.family = AF_INET6;
        static const in6_addr loop = IN6ADDR_LOOPBACK_INIT;
        a.loopback = memcmp(&a.v6, &loop, sizeof(loop)) == 0;
        return a;
    }
    return std::nullopt;
}

} // namespace msix::server::detail
