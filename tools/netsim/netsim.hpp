// MSix network condition simulator: a UDP relay that applies latency, jitter,
// loss, duplication, reordering and blackout windows to traffic between clients
// and one server. Every client source address gets its own upstream socket, so the
// server sees one distinct peer address per client, as it would on a real network.
//
// It shapes UDP only. TCP traffic cannot be impaired in user mode on Windows
// without a packet-interception driver (see docs/BENCHMARK_RESULTS.md).
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace msix::netsim {

struct Impairment {
    double rtt_ms = 0.0;          ///< Added round-trip latency, split evenly across both directions.
    double jitter_ms = 0.0;       ///< Uniform +/- jitter applied per packet per direction (may reorder).
    double loss = 0.0;            ///< Independent drop probability per packet per direction.
    double duplicate = 0.0;       ///< Probability a packet is delivered twice.
    double reorder = 0.0;         ///< Probability a packet is held back by reorder_delay_ms.
    double reorder_delay_ms = 10.0;
    double blackout_start_ms = -1.0; ///< Drop everything in [start, start+duration) after start-up (<0 = off).
    double blackout_ms = 0.0;
};

struct Config {
    std::string listen_host = "127.0.0.1";
    std::uint16_t listen_port = 0;      ///< 0 = pick a free port (see NetSim::bound_port()).
    std::string server_host = "127.0.0.1";
    std::uint16_t server_port = 0;
    Impairment impair{};
    std::uint32_t seed = 1;
};

/// Cumulative counters for one direction.
struct DirectionStats {
    std::uint64_t packets_in = 0;
    std::uint64_t bytes_in = 0;
    std::uint64_t packets_out = 0;
    std::uint64_t bytes_out = 0;
    std::uint64_t dropped_loss = 0;
    std::uint64_t dropped_blackout = 0;
    std::uint64_t duplicated = 0;
    std::uint64_t reordered = 0;
    /// Packets entering the simulator by UDP payload size: <64, <128, <256, <512, <1024, <1280, >=1280.
    std::uint64_t size_hist[7] = {};
};

struct Sample {
    std::int64_t unix_us = 0;     ///< Wall-clock time of the sample (comparable across processes).
    DirectionStats to_server;
    DirectionStats to_client;
};

struct Stats {
    DirectionStats to_server;
    DirectionStats to_client;
    std::uint64_t flows = 0;
    double max_release_lag_ms = 0.0;   ///< Worst lateness of a packet versus its scheduled release.
    double mean_release_lag_ms = 0.0;
    std::vector<Sample> timeline;      ///< One sample per second.
};

class NetSim {
public:
    explicit NetSim(Config cfg);
    ~NetSim();
    NetSim(const NetSim&) = delete;
    NetSim& operator=(const NetSim&) = delete;

    /// Binds the listening socket and starts the relay threads.
    bool start(std::string& error);
    /// Stops the relay and joins its threads. Idempotent.
    void stop();
    [[nodiscard]] std::uint16_t bound_port() const noexcept;
    /// Starts a blackout of `duration_ms` now (thread-safe).
    void trigger_blackout(double duration_ms);
    /// Snapshot of the counters (thread-safe).
    [[nodiscard]] Stats stats() const;

    struct Impl;

private:
    Impl* impl_;
};

/// Current wall-clock time in microseconds since the Unix epoch (precise, system-wide).
std::int64_t unix_now_us();

} // namespace msix::netsim
