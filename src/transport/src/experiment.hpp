// Benchmark-only tuning overrides (not part of the supported configuration).
//
// These replace environment variables that 0.3.0 read inside the shipped DLL (audit
// finding A-M14). They are declared without MSIX_TRANSPORT_API, so the DLL does not
// export them: only programs linked against msix::transport_static (the benchmark
// harness, tests) can set them. Production binaries always run with the defaults.
#pragma once

#include <chrono>
#include <cstdint>

namespace msix::net::detail {

struct ExperimentOverrides {
    /// MsQuic MaxAckDelayMs on both peers; 0 = MsQuic default (25 ms).
    std::uint32_t msquic_max_ack_delay_ms = 0;
    /// GNS poll() sleep slice; negative = backend default (250 us); 0 = yield.
    std::chrono::microseconds gns_poll_slice{-1};
};

/// Set before creating transports; read by backends at start().
void set_experiment_overrides(const ExperimentOverrides& o) noexcept;
[[nodiscard]] ExperimentOverrides experiment_overrides() noexcept;

} // namespace msix::net::detail
