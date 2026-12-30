// MSix server management - symbol visibility and API version.
//
// msix_server ships as a DLL (msix_server.dll) for external consumers and as a
// static library for MSix's own tests:
//   * building the library         -> MSIX_SERVER_BUILDING defined (dllexport)
//   * linking the static library   -> MSIX_SERVER_STATIC defined (no decoration)
//   * consuming the DLL            -> neither defined (dllimport)
// The CMake targets set these definitions; consumers never set them by hand.
#pragma once

#if defined(_WIN32) && !defined(MSIX_SERVER_STATIC)
#if defined(MSIX_SERVER_BUILDING)
#define MSIX_SERVER_API __declspec(dllexport)
#else
#define MSIX_SERVER_API __declspec(dllimport)
#endif
#elif defined(__GNUC__)
#define MSIX_SERVER_API __attribute__((visibility("default")))
#else
#define MSIX_SERVER_API
#endif

/// Server management API version (semantic versioning; independent of the other MSix libraries).
/// While the major version is 0, every minor release may change the ABI.
#define MSIX_SERVER_VERSION_MAJOR 0
#define MSIX_SERVER_VERSION_MINOR 1
#define MSIX_SERVER_VERSION_PATCH 0

namespace msix::server {

struct ApiVersion {
    int major, minor, patch;
};

/// Version of the library actually loaded.
MSIX_SERVER_API ApiVersion library_version() noexcept;

} // namespace msix::server

/// DLL ABI tag: every program built against msix_server.dll imports it, so Windows
/// refuses to start the program next to a DLL of another ABI ("entry point not found").
/// Programs that delay-load the DLL must call msix::server::verify_dll_abi() first.
extern "C" MSIX_SERVER_API int msix_server_abi_0_1() noexcept;

#if defined(_MSC_VER) && !defined(MSIX_SERVER_BUILDING) && !defined(MSIX_SERVER_STATIC)
#pragma comment(linker, "/include:msix_server_abi_0_1")
#endif

namespace msix::server {
/// Calls the DLL ABI tag (see above). Returns the DLL's patch version.
inline int verify_dll_abi() noexcept { return ::msix_server_abi_0_1(); }
} // namespace msix::server

// C runtime check for installed packages: the package config defines one of these.
#if defined(MSIX_SERVER_PACKAGE_CRT_RELEASE) && defined(_DEBUG)
#error "This MSix server install contains Release binaries (/MD), but this code uses the Debug C runtime (/MDd). Build Release or RelWithDebInfo, or use a Debug install."
#endif
#if defined(MSIX_SERVER_PACKAGE_CRT_DEBUG) && !defined(_DEBUG)
#error "This MSix server install contains Debug binaries (/MDd), but this code uses the Release C runtime (/MD). Use a Release install for Release builds."
#endif
