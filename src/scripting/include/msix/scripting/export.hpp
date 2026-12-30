// MSix scripting - symbol visibility and API version.
//
// msix_scripting ships as a DLL (msix_scripting.dll) for external consumers and as a
// static library for MSix's own tests:
//   * building the library         -> MSIX_SCRIPTING_BUILDING defined (dllexport)
//   * linking the static library   -> MSIX_SCRIPTING_STATIC defined (no decoration)
//   * consuming the DLL            -> neither defined (dllimport)
// The CMake targets set these definitions; consumers never set them by hand.
#pragma once

#if defined(_WIN32) && !defined(MSIX_SCRIPTING_STATIC)
#if defined(MSIX_SCRIPTING_BUILDING)
#define MSIX_SCRIPTING_API __declspec(dllexport)
#else
#define MSIX_SCRIPTING_API __declspec(dllimport)
#endif
#elif defined(__GNUC__)
#define MSIX_SCRIPTING_API __attribute__((visibility("default")))
#else
#define MSIX_SCRIPTING_API
#endif

/// Scripting API version (semantic versioning; independent of the transport version).
/// While the major version is 0, every minor release may change the ABI.
#define MSIX_SCRIPTING_VERSION_MAJOR 0
#define MSIX_SCRIPTING_VERSION_MINOR 2
#define MSIX_SCRIPTING_VERSION_PATCH 0

/// Version of the scripting API that resources declare in their manifest (`api = 1`).
/// It changes only when existing scripts would break.
#define MSIX_SCRIPT_API_LEVEL 1

namespace msix::script {

struct ApiVersion {
    int major, minor, patch;
};

/// Version of the library actually loaded.
MSIX_SCRIPTING_API ApiVersion library_version() noexcept;

} // namespace msix::script

/// DLL ABI tag: every program built against msix_scripting.dll imports it, so Windows
/// refuses to start the program next to a DLL of another ABI ("entry point not found").
/// Programs that delay-load the DLL must call msix::script::verify_dll_abi() first.
extern "C" MSIX_SCRIPTING_API int msix_scripting_abi_0_2() noexcept;

#if defined(_MSC_VER) && !defined(MSIX_SCRIPTING_BUILDING) && !defined(MSIX_SCRIPTING_STATIC)
#pragma comment(linker, "/include:msix_scripting_abi_0_2")
#endif

namespace msix::script {
/// Calls the DLL ABI tag (see above). Returns the DLL's patch version.
inline int verify_dll_abi() noexcept { return ::msix_scripting_abi_0_2(); }
} // namespace msix::script

// C runtime check for installed packages: the package config defines one of these.
#if defined(MSIX_SCRIPTING_PACKAGE_CRT_RELEASE) && defined(_DEBUG)
#error "This MSix scripting install contains Release binaries (/MD), but this code uses the Debug C runtime (/MDd). Build Release or RelWithDebInfo, or use a Debug install."
#endif
#if defined(MSIX_SCRIPTING_PACKAGE_CRT_DEBUG) && !defined(_DEBUG)
#error "This MSix scripting install contains Debug binaries (/MDd), but this code uses the Release C runtime (/MD). Use a Release install for Release builds."
#endif
