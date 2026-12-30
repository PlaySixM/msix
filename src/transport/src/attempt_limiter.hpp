// Connection-attempt rate limiting (token buckets per source address and global).
// Thread-safe: MsQuic and GNS consult it from their own threads before any
// handshake work, so floods are refused as early and as cheaply as possible.
#pragma once

#include "msix/transport/config.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace msix::net::detail {

/// Keys under which per-address limits apply.
///  * primary: IPv4 addresses and host names as is; IPv6 reduced to its /64 prefix,
///    because one host or customer controls at least a /64 and could otherwise use a
///    fresh address per attempt; link-local IPv6 (fe80::/10) per full address, because
///    every client on a LAN shares fe80::/64; IPv4-mapped IPv6 as the IPv4 address.
///  * aggregate: for global IPv6 only, the /48 prefix. ISPs delegate /56 or /48 to one
///    subscriber, so the attempt limiter also applies a looser bucket per /48
///    (kAggregateFactor times the per-address limits). Empty otherwise.
/// Unparseable input is used unchanged as the primary key.
struct AddressKeys {
    std::string primary;
    std::string aggregate;
};
AddressKeys address_keys(std::string_view host);
std::string address_key(std::string_view host); ///< address_keys(host).primary
inline constexpr std::uint32_t kAggregateFactor = 16;

class AttemptLimiter {
public:
    using Clock = std::chrono::steady_clock;

    /// `max_tracked` bounds memory: when that many addresses are tracked and idle
    /// ones cannot be pruned, new addresses are judged by the global bucket only.
    AttemptLimiter(AttemptRateLimit per_address, AttemptRateLimit total, std::size_t max_tracked = 65'536);

    /// True if a new connection attempt from `address` may proceed. Consumes tokens.
    /// The clock is read under the lock, so concurrent callers never move time backwards.
    bool admit(std::string_view address);
    /// Same, at an explicit time (tests).
    bool admit(std::string_view address, Clock::time_point now);

    [[nodiscard]] std::uint64_t rejected() const noexcept { return rejected_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::size_t tracked() const;

private:
    struct Bucket {
        double tokens = 0;
        Clock::time_point last{};
    };
    static bool take(Bucket& b, const AttemptRateLimit& limit, Clock::time_point now);
    bool admit_locked(std::string_view address, Clock::time_point now);
    void prune(Clock::time_point now);

    AttemptRateLimit per_address_;
    AttemptRateLimit total_;
    std::size_t max_tracked_;
    mutable std::mutex mutex_;
    Bucket global_;
    bool global_init_ = false;
    std::unordered_map<std::string, Bucket> buckets_;
    Clock::time_point last_prune_{};
    std::atomic<std::uint64_t> rejected_{0};
};

} // namespace msix::net::detail
