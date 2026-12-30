// The clock script time limits are measured with (0.2.3).
//
// A limit on real time cuts off scripts that did little work: on a busy server the process waits for a
// core, on a slow disk a script waits for its save. Script time is therefore the processor time of the
// calling thread, plus a little for waiting inside host calls (HostCall), and only a much larger ceiling
// counts real time.
#pragma once

#include <chrono>

namespace msix::script::detail {

using RealClock = std::chrono::steady_clock;

/// Processor time the calling thread has used since an arbitrary start. Never runs faster than real time.
/// If the system cannot measure it, real time.
[[nodiscard]] std::chrono::nanoseconds thread_cpu_time() noexcept;

/// The calling thread's script time: its processor time plus the waits HostCall charged.
[[nodiscard]] std::chrono::nanoseconds script_time() noexcept;

/// Put around a call into the host. Waiting in it (a database write, a file) counts as script time only up
/// to kMostWait: a slow save does not use up a script's limit, while a script that calls the host without
/// end is stopped about as fast as by real time.
class HostCall {
public:
    HostCall() noexcept;
    ~HostCall();
    HostCall(const HostCall&) = delete;
    HostCall& operator=(const HostCall&) = delete;
    static constexpr std::chrono::nanoseconds kMostWait = std::chrono::milliseconds(1);

private:
    RealClock::time_point real_;
    std::chrono::nanoseconds used_;
};

/// The most real time a call with this script time limit may take: 20 times the limit, at least 2 s and at
/// most 10 s (never less than twice the limit).
[[nodiscard]] std::chrono::milliseconds real_time_ceiling(std::chrono::milliseconds limit) noexcept;

} // namespace msix::script::detail
