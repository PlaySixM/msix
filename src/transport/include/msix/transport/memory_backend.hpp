// MSix transport — in-process loopback backend for deterministic tests.
//
// Transports using this backend connect to each other inside one process through
// a global registry keyed by port. Nothing touches the network. Fault injection
// options make sequencing and loss handling testable without timing races.
#pragma once

#include "msix/transport/backend.hpp"

#include <cstdint>
#include <memory>

namespace msix::net {

struct MemoryBackendOptions {
    /// Probability in [0,1] that an unreliable frame sent by this backend is dropped.
    double unreliable_loss = 0.0;
    /// Deliver every pair of unreliable frames sent by this backend in swapped order.
    bool reorder_unreliable = false;
    /// Deliver every unreliable frame sent by this backend twice.
    bool duplicate_unreliable = false;
    std::uint32_t seed = 1;
};

[[nodiscard]] MSIX_TRANSPORT_API std::unique_ptr<IBackend> create_memory_backend(const MemoryBackendOptions& options = {});

} // namespace msix::net
