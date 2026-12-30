#include "script_clock.hpp"

#include <algorithm>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <time.h>
#endif

namespace msix::script::detail {
namespace {

using std::chrono::nanoseconds;

thread_local nanoseconds t_waited{0}; ///< Waiting charged by HostCall on this thread.

nanoseconds real_time() noexcept { return std::chrono::duration_cast<nanoseconds>(RealClock::now().time_since_epoch()); }

#if defined(_WIN32)
/// Cycles of QueryThreadCycleTime per nanosecond, 0 if it does not work. GetThreadTimes is no use here: it
/// advances in steps of a clock interrupt (15.6 ms). Measured by spinning: losing the core during a spin
/// only lowers the result, so the highest of a few is right.
double cycles_per_ns() noexcept {
    static const double rate = [] {
        double best = 0;
        for (int i = 0; i < 5; ++i) {
            ULONG64 c0 = 0, c1 = 0;
            const auto t0 = RealClock::now();
            if (!QueryThreadCycleTime(GetCurrentThread(), &c0)) return 0.0;
            auto t1 = t0;
            while (t1 - t0 < std::chrono::milliseconds(1)) t1 = RealClock::now();
            if (!QueryThreadCycleTime(GetCurrentThread(), &c1) || c1 <= c0) return 0.0;
            t1 = RealClock::now();
            best = std::max(best, static_cast<double>(c1 - c0) / static_cast<double>(std::chrono::duration_cast<nanoseconds>(t1 - t0).count()));
        }
        return best;
    }();
    return rate;
}
#endif

} // namespace

nanoseconds thread_cpu_time() noexcept {
#if defined(_WIN32)
    const double rate = cycles_per_ns();
    ULONG64 cycles = 0;
    if (rate > 0 && QueryThreadCycleTime(GetCurrentThread(), &cycles))
        return nanoseconds(static_cast<long long>(static_cast<double>(cycles) / rate));
#else
    timespec t{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0) return std::chrono::seconds(t.tv_sec) + nanoseconds(t.tv_nsec);
#endif
    return real_time();
}

nanoseconds script_time() noexcept { return thread_cpu_time() + t_waited; }

HostCall::HostCall() noexcept : real_(RealClock::now()), used_(script_time()) {}

HostCall::~HostCall() {
    const auto real = std::chrono::duration_cast<nanoseconds>(RealClock::now() - real_);
    t_waited += std::clamp(real - (script_time() - used_), nanoseconds{0}, kMostWait);
}

std::chrono::milliseconds real_time_ceiling(std::chrono::milliseconds limit) noexcept {
    using std::chrono::milliseconds;
    return std::max(std::clamp(limit * 20, milliseconds(2000), milliseconds(10'000)), limit * 2);
}

} // namespace msix::script::detail
