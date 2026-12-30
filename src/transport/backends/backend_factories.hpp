// Internal: factory functions for the compiled-in backends.
#pragma once

#include "msix/transport/backend.hpp"

#include <memory>

namespace msix::net::detail {

std::unique_ptr<IBackend> make_memory_backend();

#if MSIX_WITH_GNS
std::unique_ptr<IBackend> make_gns_backend();
inline constexpr bool kHaveGns = true;
#else
inline std::unique_ptr<IBackend> make_gns_backend() { return nullptr; }
inline constexpr bool kHaveGns = false;
#endif

#if MSIX_WITH_ENET
std::unique_ptr<IBackend> make_enet_backend();
inline constexpr bool kHaveEnet = true;
#else
inline std::unique_ptr<IBackend> make_enet_backend() { return nullptr; }
inline constexpr bool kHaveEnet = false;
#endif

#if MSIX_WITH_MSQUIC
std::unique_ptr<IBackend> make_msquic_backend();
inline constexpr bool kHaveMsQuic = true;
#else
inline std::unique_ptr<IBackend> make_msquic_backend() { return nullptr; }
inline constexpr bool kHaveMsQuic = false;
#endif

} // namespace msix::net::detail
