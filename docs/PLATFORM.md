# Platform support and deployment

Assignment 002. Supported operating systems, what a deployment must contain, the Windows 10 investigation, and the Linux dedicated-server assessment.

## Support policy

| Platform | Status |
|---|---|
| **Windows 11 x64** | **Primary supported platform.** Built and tested (all CTest suites, benchmarks). |
| Windows Server 2022 / 2025 x64 | Expected to work (same Schannel TLS 1.3 stack as Windows 11), not tested. |
| Windows 10 x64 | **Not supported** by product decision (Assignment 002). Investigation below. |
| Linux x64 (Ubuntu 24.04, GCC 13) | **Server libraries supported (A010):** `msix_scripting`, `msix_server` and `msix_gameplay` build and pass their test suites (`linux-x64` preset). `msix_transport` and the tools built on it remain Windows-only; assessment below. |
| Other (ARM64, macOS, consoles) | Not planned. |

## Minimum requirements (Windows 11 x64)

| Requirement | Why |
|---|---|
| Windows 11 or Windows Server 2022+, x64 | MsQuic's Schannel build needs the OS TLS 1.3 stack (msquic `docs/Platforms.md`). |
| Microsoft Visual C++ 2015–2022 Redistributable (x64), 14.44 or newer (the binaries are built with toolset 14.44; the redistributable must be at least as new) | `msix_transport.dll` and `msquic.dll` use the dynamic CRT (`MSVCP140.dll`, `VCRUNTIME140*.dll`). |
| UDP inbound on the server port | QUIC runs over UDP. One port per server; clients need no inbound rule. |
| Read access to the server certificate's private key | Certificates live in `CurrentUser\My` or `LocalMachine\My` (docs/SECURITY.md). |

The library also calls APIs introduced in Windows 10 1803 (high-resolution waitable timers) and Windows 10 (CNG pseudo-handles); these are present on every supported version.

## What to deploy

| File | Size (Release) | Notes |
|---|---|---|
| `msix_transport.dll` | 6.6 MB | Contains the session layer, the MsQuic adapter and, unless disabled at build time, the GNS backend with protobuf, Abseil and OpenSSL linked in, plus ENet. Building with `-DMSIX_WITH_GNS=OFF -DMSIX_WITH_ENET=OFF` drops those. |
| `msquic.dll` | 0.4 MB | MsQuic 2.6.4, Schannel build. |
| your executable | — | Built with MSVC v143+, `/MD`, C++20. |
| `share/msix/licenses/*.txt` | — | Licence notices of every component in the DLLs (installed by `cmake --install`). |
| `msix_certtool.exe` (optional) | — | Certificate and server-list administration. |

`msix_transport.dll` depends only on Windows system DLLs (`ws2_32`, `bcrypt`, `ncrypt`, `crypt32`, `winmm`, `kernel32`, `advapi32`, `user32`, `dbghelp`), the VC++ runtime and `msquic.dll` (verified with `dumpbin /dependents`). No installer, service registration or kernel component is required.

Consumers must compile with a compatible MSVC toolset and the dynamic CRT, because the public API passes standard-library types (`std::string`, `std::vector`, `std::function`, `std::unique_ptr`) across the DLL boundary. See INTEGRATION_GUIDE.md, "ABI and toolchain".

## Windows 10 investigation (no development done)

| Component | Windows 10 status | What it would take |
|---|---|---|
| MsQuic, Schannel build (current) | **Fails**: Windows 10 Schannel has no TLS 1.3 for QUIC | Build MsQuic with `QUIC_TLS_LIB=quictls` (bundled OpenSSL fork, Apache-2.0). msquic documents this as working on "most Windows 10" versions. Needs changes in the overlay port and a second certificate path: quictls takes PEM/PKCS#12 files, not the Windows store. |
| GNS, ENet backends | Work (no OS TLS dependency) | None, but they cannot authenticate servers. |
| MSix session layer, discovery, CNG crypto | Work (Windows 10 1803+) | None |

Estimate: one to two days, mostly certificate loading from files and a CI leg. Not scheduled, per the decision to prioritise Windows 11.

## Linux server libraries (A010)

`cmake --preset linux-x64` (needs `VCPKG_ROOT`; vcpkg's `transport` feature is left out), then `cmake --build --preset linux-release` and `ctest --preset linux-release`. Install the three components as on Windows (`cmake --install <build> --component scripting|server|gameplay --prefix <sdk>`); they install as `libmsix_*.so.<version>`.

| Windows | Linux |
|---|---|
| CNG (SHA-256, PBKDF2, `BCryptGenRandom`) | OpenSSL libcrypto 3 (system `libssl-dev` to build, `libssl3t64` to run) and `getrandom()` |
| Winsock management API | BSD sockets (`SO_REUSEADDR`, `MSG_NOSIGNAL`) |
| `GetCurrentThreadStackLimits` (Lua stack guard) | `pthread_getattr_np` |
| `GetProcessTimes`, `K32GetProcessMemoryInfo`, Toolhelp | `getrusage`, `/proc/self/status` |
| `MoveFileExW(MOVEFILE_WRITE_THROUGH)` | `fsync` + `rename` + directory `fsync` |

Lua 5.4, toml++ and SQLite are linked into the shared libraries, as on Windows. Results on Ubuntu 24.04 (WSL2): 122/122 tests (scripting, server, gameplay, reference resources).

## Linux transport assessment (Assignment 002)

Most of MSix is portable already. Work items, by component:

| Component | Today | Linux work |
|---|---|---|
| Session layer (`transport.cpp`, `wire.cpp`, `discovery.cpp` parsing), public API | Portable C++20, no OS calls | None. The `MSIX_TRANSPORT_API` macro already maps to `visibility("default")` on GCC/Clang. |
| MsQuic backend | MsQuic is officially supported on Linux (quictls) | Small. Certificate input from PEM/PKCS#12 files (`QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE`) instead of `CERT_CONTEXT`. The pinned-verification path is already byte-based (portable DER). |
| `platform/crypto_win.cpp` (SHA-256, X.509 validity, ECDSA P-256) | Windows CNG | Add `crypto_openssl.cpp` behind the same internal interface (OpenSSL is already a dependency via quictls/GNS). |
| `platform/cert_store_win.cpp`, `certificates.hpp` | Windows certificate stores | On Linux, certificates are files: add file-based `create_self_signed` / `inspect` and make store selection optional in `SecurityConfig`. |
| `backends/net_util.cpp` (Winsock init, high-resolution sleep) | Winsock | BSD sockets need no init; `clock_nanosleep`. |
| GNS backend | GNS supports Linux | Build only. The Linux service thread cannot raise its priority without privileges. |
| ENet backend | Supports Linux | Build only (comparison backend). |
| `msix_netsim`, `msix_bench` | Winsock, named events, `CreateProcess` | Port to `poll`/`epoll`, signals and `posix_spawn`, or keep benchmarking on Windows. |
| Build | CMake presets + vcpkg triplet for Windows | Add a Linux preset and triplet; the vcpkg manifest is portable. |

Estimate: three to five days for a Linux server build of `msix_transport` with MsQuic plus the test suite; benchmarks extra. Nothing in the public API needs to change, except an optional file-based certificate setting.
