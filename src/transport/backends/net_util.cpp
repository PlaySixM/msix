#include "net_util.hpp"

#include <cstring>
#include <mutex>
#include <thread>

#include <windows.h>

namespace msix::net::detail {
namespace {
std::mutex g_wsa_mutex;
int g_wsa_refs = 0;
} // namespace

WinsockScope::WinsockScope() {
    std::lock_guard lock(g_wsa_mutex);
    if (g_wsa_refs == 0) {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return;
    }
    ++g_wsa_refs;
    ok_ = true;
}

WinsockScope::~WinsockScope() {
    if (!ok_) return;
    std::lock_guard lock(g_wsa_mutex);
    if (--g_wsa_refs == 0) WSACleanup();
}

std::optional<sockaddr_storage> resolve(const Endpoint& ep, int family, bool passive, int* out_len) {
    addrinfo hints{};
    hints.ai_family = family;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    if (passive) hints.ai_flags = AI_PASSIVE;
    const std::string port = std::to_string(ep.port);
    addrinfo* res = nullptr;
    const char* host = ep.host.empty() ? nullptr : ep.host.c_str();
    if (getaddrinfo(host, port.c_str(), &hints, &res) != 0 || res == nullptr) return std::nullopt;
    sockaddr_storage ss{};
    std::memcpy(&ss, res->ai_addr, res->ai_addrlen);
    if (out_len != nullptr) *out_len = static_cast<int>(res->ai_addrlen);
    freeaddrinfo(res);
    return ss;
}

Endpoint to_endpoint(const sockaddr* sa) {
    Endpoint ep;
    char buf[INET6_ADDRSTRLEN] = {};
    if (sa->sa_family == AF_INET) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(sa);
        inet_ntop(AF_INET, &in->sin_addr, buf, sizeof buf);
        ep.port = ntohs(in->sin_port);
    } else if (sa->sa_family == AF_INET6) {
        const auto* in6 = reinterpret_cast<const sockaddr_in6*>(sa);
        inet_ntop(AF_INET6, &in6->sin6_addr, buf, sizeof buf);
        ep.port = ntohs(in6->sin6_port);
    }
    ep.host = buf;
    return ep;
}

void precise_sleep(std::chrono::microseconds d) {
    if (d.count() <= 0) {
        std::this_thread::yield();
        return;
    }
    thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                       TIMER_ALL_ACCESS);
    if (timer == nullptr) {
        std::this_thread::sleep_for(d);
        return;
    }
    LARGE_INTEGER due;
    due.QuadPart = -static_cast<LONGLONG>(d.count()) * 10; // relative, 100 ns units
    if (!SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
        std::this_thread::sleep_for(d);
        return;
    }
    WaitForSingleObject(timer, INFINITE);
}

} // namespace msix::net::detail
