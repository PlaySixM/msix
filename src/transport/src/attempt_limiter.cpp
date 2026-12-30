#include "attempt_limiter.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <optional>
#include <vector>

namespace msix::net::detail {

namespace {

std::optional<std::uint16_t> parse_hex_group(std::string_view s) {
    if (s.empty() || s.size() > 4) return std::nullopt;
    std::uint16_t v = 0;
    for (char c : s) {
        int d = -1;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        if (d < 0) return std::nullopt;
        v = static_cast<std::uint16_t>(v << 4 | d);
    }
    return v;
}

/// Dotted IPv4 into two 16-bit groups.
bool parse_ipv4_tail(std::string_view s, std::vector<std::uint16_t>& out) {
    std::array<unsigned, 4> b{};
    std::size_t part = 0, digits = 0;
    for (char c : s) {
        if (c == '.') {
            if (digits == 0 || ++part > 3) return false;
            digits = 0;
        } else if (c >= '0' && c <= '9') {
            b[part] = b[part] * 10 + static_cast<unsigned>(c - '0');
            if (++digits > 3 || b[part] > 255) return false;
        } else {
            return false;
        }
    }
    if (part != 3 || digits == 0) return false;
    out.push_back(static_cast<std::uint16_t>(b[0] << 8 | b[1]));
    out.push_back(static_cast<std::uint16_t>(b[2] << 8 | b[3]));
    return true;
}

bool parse_groups(std::string_view s, std::vector<std::uint16_t>& out, bool allow_ipv4_tail) {
    if (s.empty()) return true;
    std::size_t start = 0;
    for (;;) {
        const std::size_t colon = s.find(':', start);
        const std::string_view g = s.substr(start, colon == std::string_view::npos ? s.npos : colon - start);
        if (colon == std::string_view::npos && allow_ipv4_tail && g.find('.') != std::string_view::npos)
            return parse_ipv4_tail(g, out);
        const auto v = parse_hex_group(g);
        if (!v) return false;
        out.push_back(*v);
        if (colon == std::string_view::npos) return true;
        start = colon + 1;
    }
}

std::optional<std::array<std::uint16_t, 8>> parse_ipv6(std::string_view s) {
    std::vector<std::uint16_t> head, tail;
    const std::size_t dbl = s.find("::");
    if (dbl == std::string_view::npos) {
        if (!parse_groups(s, head, true) || head.size() != 8) return std::nullopt;
    } else {
        if (s.find("::", dbl + 1) != std::string_view::npos) return std::nullopt;
        if (!parse_groups(s.substr(0, dbl), head, false) || !parse_groups(s.substr(dbl + 2), tail, true)) return std::nullopt;
        if (head.size() + tail.size() > 7) return std::nullopt;
    }
    std::array<std::uint16_t, 8> g{};
    std::copy(head.begin(), head.end(), g.begin());
    std::copy(tail.begin(), tail.end(), g.end() - static_cast<std::ptrdiff_t>(tail.size()));
    return g;
}

} // namespace

AddressKeys address_keys(std::string_view host) {
    AddressKeys k;
    k.primary = std::string(host);
    if (host.find(':') == std::string_view::npos) return k;
    std::string_view h = host;
    if (h.size() >= 2 && h.front() == '[' && h.back() == ']') h = h.substr(1, h.size() - 2);
    if (const auto pct = h.find('%'); pct != std::string_view::npos) h = h.substr(0, pct); // zone id
    const auto g = parse_ipv6(h);
    if (!g) return k;
    char buf[80];
    const auto& a = *g;
    if (a[0] == 0 && a[1] == 0 && a[2] == 0 && a[3] == 0 && a[4] == 0 && a[5] == 0xffff) {
        std::snprintf(buf, sizeof buf, "%u.%u.%u.%u", a[6] >> 8, a[6] & 0xff, a[7] >> 8, a[7] & 0xff);
        k.primary = buf;
        return k;
    }
    if ((a[0] & 0xffc0) == 0xfe80) { // link-local: every LAN client shares fe80::/64; key per address
        std::snprintf(buf, sizeof buf, "%x:%x:%x:%x:%x:%x:%x:%x/128", a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
        k.primary = buf;
        return k;
    }
    std::snprintf(buf, sizeof buf, "%x:%x:%x:%x::/64", a[0], a[1], a[2], a[3]);
    k.primary = buf;
    std::snprintf(buf, sizeof buf, "%x:%x:%x::/48", a[0], a[1], a[2]);
    k.aggregate = buf;
    return k;
}

std::string address_key(std::string_view host) { return address_keys(host).primary; }

AttemptLimiter::AttemptLimiter(AttemptRateLimit per_address, AttemptRateLimit total, std::size_t max_tracked)
    : per_address_(per_address), total_(total), max_tracked_(max_tracked) {}

bool AttemptLimiter::take(Bucket& b, const AttemptRateLimit& limit, Clock::time_point now) {
    const double depth = static_cast<double>(std::max<std::uint32_t>(limit.burst, 1));
    const double dt = std::chrono::duration<double>(now - b.last).count();
    b.tokens = std::min(depth, b.tokens + std::max(0.0, dt) * limit.per_second);
    b.last = now;
    if (b.tokens < 1.0) return false;
    b.tokens -= 1.0;
    return true;
}

bool AttemptLimiter::admit(std::string_view address) {
    if (per_address_.per_second <= 0.0 && total_.per_second <= 0.0) return true;
    std::lock_guard lock(mutex_);
    return admit_locked(address, Clock::now());
}

bool AttemptLimiter::admit(std::string_view address, Clock::time_point now) {
    if (per_address_.per_second <= 0.0 && total_.per_second <= 0.0) return true;
    std::lock_guard lock(mutex_);
    return admit_locked(address, now);
}

bool AttemptLimiter::admit_locked(std::string_view address, Clock::time_point now) {
    const bool per_address_on = per_address_.per_second > 0.0;
    const bool total_on = total_.per_second > 0.0;
    // Per-address levels: the address key, plus for IPv6 a looser bucket per /48, so one
    // subscriber with many /64s cannot multiply its budget (re-audit R-M3).
    struct Level {
        std::string key;
        AttemptRateLimit limit;
    };
    std::array<Level, 2> levels;
    std::size_t n = 0;
    if (per_address_on) {
        AddressKeys k = address_keys(address);
        levels[n++] = {std::move(k.primary), per_address_};
        if (!k.aggregate.empty()) {
            AttemptRateLimit wide = per_address_;
            wide.per_second *= kAggregateFactor;
            wide.burst = per_address_.burst > UINT32_MAX / kAggregateFactor ? UINT32_MAX : per_address_.burst * kAggregateFactor;
            levels[n++] = {std::move(k.aggregate), wide};
        }
    }
    // 1. Levels already tracked are checked first, so one noisy address cannot drain
    //    the global budget on attempts that would be refused anyway.
    for (std::size_t i = 0; i < n; ++i) {
        const auto it = buckets_.find(levels[i].key);
        if (it == buckets_.end()) continue;
        Bucket probe = it->second;
        if (!take(probe, levels[i].limit, now)) {
            it->second = probe;
            rejected_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    // 2. The global budget, before a new address is tracked: attempts the global
    //    limit refuses must not fill the per-address table.
    if (total_on) {
        if (!global_init_) {
            global_.tokens = static_cast<double>(std::max<std::uint32_t>(total_.burst, 1));
            global_.last = now;
            global_init_ = true;
        }
        if (!take(global_, total_, now)) {
            rejected_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    // 3. Commit the per-address tokens, tracking new keys if there is room. Looked up
    //    again: an insert may rehash the table and invalidate earlier iterators.
    for (std::size_t i = 0; i < n; ++i) {
        auto it = buckets_.find(levels[i].key);
        if (it == buckets_.end()) {
            // Pruning scans the whole table, so it runs at most every 100 ms even when
            // the table stays full; untracked keys fall back to the global bucket.
            if (buckets_.size() >= max_tracked_ && now - last_prune_ >= std::chrono::milliseconds(100)) prune(now);
            if (buckets_.size() >= max_tracked_) continue;
            Bucket fresh;
            fresh.tokens = static_cast<double>(std::max<std::uint32_t>(levels[i].limit.burst, 1));
            fresh.last = now;
            it = buckets_.emplace(levels[i].key, fresh).first;
        }
        (void)take(it->second, levels[i].limit, now);
    }
    if (now - last_prune_ > std::chrono::seconds(30)) prune(now);
    return true;
}

void AttemptLimiter::prune(Clock::time_point now) {
    last_prune_ = now;
    // An entry whose bucket would be full again carries no information: drop it. The
    // /48 buckets scale burst and rate by the same factor, so they refill equally fast.
    const double depth = static_cast<double>(std::max<std::uint32_t>(per_address_.burst, 1));
    const double refill_s = per_address_.per_second > 0.0 ? depth / per_address_.per_second : 0.0;
    std::erase_if(buckets_, [&](const auto& kv) {
        return std::chrono::duration<double>(now - kv.second.last).count() >= refill_s;
    });
}

std::size_t AttemptLimiter::tracked() const {
    std::lock_guard lock(mutex_);
    return buckets_.size();
}

} // namespace msix::net::detail
