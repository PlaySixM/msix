// MSix transport — symbol visibility and API version.
//
// msix_transport ships as a DLL (msix_transport.dll) for external consumers and as a
// static library for MSix's own tools and tests:
//   * building the library         -> MSIX_TRANSPORT_BUILDING defined (dllexport)
//   * linking the static library   -> MSIX_TRANSPORT_STATIC defined (no decoration)
//   * consuming the DLL            -> neither defined (dllimport)
// The CMake targets set these definitions; consumers never set them by hand.
#pragma once

#if defined(_WIN32) && !defined(MSIX_TRANSPORT_STATIC)
#if defined(MSIX_TRANSPORT_BUILDING)
#define MSIX_TRANSPORT_API __declspec(dllexport)
#else
#define MSIX_TRANSPORT_API __declspec(dllimport)
#endif
#elif defined(__GNUC__)
#define MSIX_TRANSPORT_API __attribute__((visibility("default")))
#else
#define MSIX_TRANSPORT_API
#endif

/// Public API version (semantic versioning). See docs/INTEGRATION_GUIDE.md, "API stability".
#define MSIX_TRANSPORT_VERSION_MAJOR 0
#define MSIX_TRANSPORT_VERSION_MINOR 3
#define MSIX_TRANSPORT_VERSION_PATCH 1

namespace msix::net {

struct ApiVersion {
    int major, minor, patch;
};

/// Version of the library actually loaded (may differ from the headers' version when the
/// DLL is replaced). While the major version is 0, every minor release may break the ABI,
/// so a loaded DLL is compatible only if major AND minor equal MSIX_TRANSPORT_VERSION_MAJOR
/// and MSIX_TRANSPORT_VERSION_MINOR (any patch). From 1.0: same major, loaded minor >=
/// header minor. The DLL ABI tag below enforces the 0.x rule when the program starts.
MSIX_TRANSPORT_API ApiVersion library_version() noexcept;

} // namespace msix::net

/// DLL ABI tag (0.3.1). Its name carries the ABI version (major and, while major is 0,
/// minor). Every program built against the DLL imports it (see the pragma below), so
/// Windows refuses to start the program next to an msix_transport.dll of another ABI,
/// or next to the 0.3.0 DLL (which predates the tag), with "entry point not found",
/// instead of letting it run with mismatched struct layouts (audit finding A-H4).
/// Exception: programs that delay-load msix_transport.dll resolve imports only when
/// first called; they must call msix::net::verify_dll_abi() before any other MSix call.
/// Programs built against 0.3.0 import no tag and are not protected against later DLLs.
/// Returns MSIX_TRANSPORT_VERSION_PATCH of the DLL.
extern "C" MSIX_TRANSPORT_API int msix_transport_abi_0_3() noexcept;

#if defined(_MSC_VER) && !defined(MSIX_TRANSPORT_BUILDING) && !defined(MSIX_TRANSPORT_STATIC)
#pragma comment(linker, "/include:msix_transport_abi_0_3")
#endif

namespace msix::net {
/// Calls the DLL ABI tag. Programs that delay-load msix_transport.dll must call this once
/// at startup, before any other MSix function: with a DLL of another ABI the delay-load
/// helper then fails (the process ends) instead of running with mismatched layouts.
/// Harmless for normally linked programs. Returns the DLL's patch version.
inline int verify_dll_abi() noexcept { return ::msix_transport_abi_0_3(); }
} // namespace msix::net


// C runtime check for installed packages (re-audit R-M4). The package's CMake config
// records which C runtime its DLL uses; _DEBUG is defined exactly when a translation
// unit uses the Debug runtime (/MDd). A mismatch would pass std::string and std::vector
// between two different runtimes and crash at run time, so it is refused here, for every
// generator and configuration name. (Non-CMake consumers do not get the define.)
#if defined(MSIX_TRANSPORT_PACKAGE_CRT_RELEASE) && defined(_DEBUG)
#error "This MSix package contains Release binaries (/MD), but this code uses the Debug C runtime (/MDd). Build the Release or RelWithDebInfo configuration (RelWithDebInfo for debugging), or use a Debug install of MSix (share/msix/doc/INTEGRATION_GUIDE.md, section 1)."
#endif
#if defined(MSIX_TRANSPORT_PACKAGE_CRT_DEBUG) && !defined(_DEBUG)
#error "This MSix install contains Debug binaries (/MDd), but this code uses the Release C runtime (/MD). Point CMAKE_PREFIX_PATH at a Release install or package of MSix for Release builds (share/msix/doc/INTEGRATION_GUIDE.md, section 1)."
#endif
