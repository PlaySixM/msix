// msix_bench: benchmark tool for the MSix transport layer.
//
//   msix_bench run      --preset smoke|scale|impair|jitter|burst|burst-light|resilience|all [--backends gns,enet,msquic]
//                       [--filter text] [--repeat N] [--out dir]
//   msix_bench server   --backend gns --port 27015 [--idle-timeout-ms 10000] [--report file]
//   msix_bench client   --backend gns --server 127.0.0.1:27015 --clients 64 [--duration-s 10] ...
//   msix_bench netsim   --listen-port 27016 --server-port 27015 [--rtt-ms 50 --loss 0.01 ...]
//   msix_bench rawudp-server / rawudp-client  (unreliable echo baseline over plain Winsock UDP)
//
// Experiment variables (benchmark harness only; the shipped msix_transport.dll does not
// read the environment):
//   MSIX_MSQUIC_MAX_ACK_DELAY_MS  1..16383  MsQuic MaxAckDelayMs on both peers
//   MSIX_GNS_POLL_SLICE_US        0..100000 GNS poll() sleep slice (0 = yield)
#include "common.hpp"
#include "roles.hpp"

#include "../src/transport/src/experiment.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

/// Reads an integer environment variable in [lo, hi]; false (and a message) if it is
/// set but invalid, so a typo never silently changes an experiment.
bool env_int(const char* name, long lo, long hi, long& out, bool& present) {
    present = false;
    char* raw = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&raw, &len, name) != 0 || raw == nullptr) return true;
    const std::string v(raw);
    std::free(raw);
    if (v.empty()) return true;
    char* end = nullptr;
    const long n = std::strtol(v.c_str(), &end, 10);
    if (end == v.c_str() || *end != '\0' || n < lo || n > hi) {
        std::fprintf(stderr, "%s=%s is invalid (expected %ld..%ld)\n", name, v.c_str(), lo, hi);
        return false;
    }
    out = n;
    present = true;
    return true;
}

bool apply_experiment_variables() {
    msix::net::detail::ExperimentOverrides o;
    long v = 0;
    bool present = false;
    if (!env_int("MSIX_MSQUIC_MAX_ACK_DELAY_MS", 1, 16383, v, present)) return false;
    if (present) o.msquic_max_ack_delay_ms = static_cast<std::uint32_t>(v);
    if (!env_int("MSIX_GNS_POLL_SLICE_US", 0, 100000, v, present)) return false;
    if (present) o.gns_poll_slice = std::chrono::microseconds(v);
    msix::net::detail::set_experiment_overrides(o);
    return true;
}

} // namespace

int main(int argc, char** argv) {
    using namespace msix::bench;
    if (argc < 2) {
        std::fprintf(stderr, "usage: msix_bench <run|server|client|netsim|rawudp-server|rawudp-client> [--options]\n");
        return 2;
    }
    if (!apply_experiment_variables()) return 2;
    const std::string role = argv[1];
    const Args args(argc, argv, 2);
    if (role == "run") return run_runner(args, argv[0]);
    if (role == "server") return run_server(args);
    if (role == "client") return run_client(args);
    if (role == "netsim") return run_netsim(args);
    if (role == "rawudp-server") return run_rawudp_server(args);
    if (role == "rawudp-client") return run_rawudp_client(args);
    std::fprintf(stderr, "unknown role '%s'\n", role.c_str());
    return 2;
}
