// MSix gameplay services - symbol visibility and API version.
//
// msix_gameplay ships as a DLL (msix_gameplay.dll) for external consumers and as a
// static library for MSix's own tests:
//   * building the library         -> MSIX_GAMEPLAY_BUILDING defined (dllexport)
//   * linking the static library   -> MSIX_GAMEPLAY_STATIC defined (no decoration)
//   * consuming the DLL            -> neither defined (dllimport)
// The CMake targets set these definitions; consumers never set them by hand.
#pragma once

#if defined(_WIN32) && !defined(MSIX_GAMEPLAY_STATIC)
#if defined(MSIX_GAMEPLAY_BUILDING)
#define MSIX_GAMEPLAY_API __declspec(dllexport)
#else
#define MSIX_GAMEPLAY_API __declspec(dllimport)
#endif
#elif defined(__GNUC__)
#define MSIX_GAMEPLAY_API __attribute__((visibility("default")))
#else
#define MSIX_GAMEPLAY_API
#endif

/// Gameplay services API version (semantic versioning; independent of the other MSix libraries).
/// While the major version is 0, every minor release may change the ABI.
#define MSIX_GAMEPLAY_VERSION_MAJOR 0
#define MSIX_GAMEPLAY_VERSION_MINOR 5
#define MSIX_GAMEPLAY_VERSION_PATCH 1

namespace msix::gameplay {

struct ApiVersion {
    int major, minor, patch;
};

/// Version of the library actually loaded.
MSIX_GAMEPLAY_API ApiVersion library_version() noexcept;

} // namespace msix::gameplay

/// DLL ABI tag: every program built against msix_gameplay.dll imports it, so Windows
/// refuses to start the program next to a DLL of another ABI ("entry point not found").
/// Programs that delay-load the DLL must call msix::gameplay::verify_dll_abi() first.
extern "C" MSIX_GAMEPLAY_API int msix_gameplay_abi_0_5() noexcept;

#if defined(_MSC_VER) && !defined(MSIX_GAMEPLAY_BUILDING) && !defined(MSIX_GAMEPLAY_STATIC)
#pragma comment(linker, "/include:msix_gameplay_abi_0_5")
#endif

namespace msix::gameplay {
/// Calls the DLL ABI tag (see above). Returns the DLL's patch version.
inline int verify_dll_abi() noexcept { return ::msix_gameplay_abi_0_5(); }
} // namespace msix::gameplay

// C runtime check for installed packages: the package config defines one of these.
#if defined(MSIX_GAMEPLAY_PACKAGE_CRT_RELEASE) && defined(_DEBUG)
#error "This MSix gameplay install contains Release binaries (/MD), but this code uses the Debug C runtime (/MDd). Build Release or RelWithDebInfo, or use a Debug install."
#endif
#if defined(MSIX_GAMEPLAY_PACKAGE_CRT_DEBUG) && !defined(_DEBUG)
#error "This MSix gameplay install contains Debug binaries (/MDd), but this code uses the Release C runtime (/MD). Use a Release install for Release builds."
#endif
