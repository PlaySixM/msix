# Third-party components and distribution obligations

MSix contains or ships with the open-source components below. Their licences remain in force for those components and must be respected whenever MSix binaries are distributed, including to community server operators.

This summary is not legal advice.

## In this source tree

Everything here is MSix's own work, except:

| Files | From | Licence |
|---|---|---|
| `src/scripting/src/lua_patterns.cpp` (the part below its marker) | Lua 5.4.8, `lstrlib.c`, with the four changes named in the file | MIT, © 1994-2025 Lua.org, PUC-Rio |
| `cmake/vcpkg-ports/gamenetworkingsockets`, `cmake/vcpkg-ports/msquic` | vcpkg's ports of the same names, changed | MIT, © Microsoft Corporation |

The full texts are at the end of this file. Every other component below is downloaded by the build (vcpkg) and is not in the
source tree.

## Components in the Windows x64 package

Versions are those pinned by the vcpkg baseline and overlay ports (see `vcpkg.json`, `cmake/vcpkg-ports/`).

| Component | Version | Licence | How it is shipped | Licence text in the package |
|---|---|---|---|---|
| MsQuic | 2.6.4 | MIT, with its third-party notices | `bin/msquic.dll` (separate DLL) | `share/msix/licenses/msquic.txt` |
| GameNetworkingSockets | 1.6.1 | BSD-3-Clause | Statically linked into `msix_transport.dll` | `share/msix/licenses/gamenetworkingsockets.txt` |
| Protocol Buffers | 7.36.2 (vcpkg port version) | BSD-3-Clause | Statically linked (a GameNetworkingSockets dependency) | `share/msix/licenses/protobuf.txt` |
| Abseil | 20260107.1 | Apache-2.0 | Statically linked (a Protocol Buffers dependency) | `share/msix/licenses/abseil.txt` |
| OpenSSL | 3.5.10 | Apache-2.0 | Statically linked (GameNetworkingSockets crypto) | `share/msix/licenses/openssl.txt` |
| utf8-range | 7.36.2 | MIT | Statically linked (a Protocol Buffers dependency) | `share/msix/licenses/utf8-range.txt` |
| ENet | 1.3.18 | MIT | Statically linked into `msix_transport.dll` | `share/msix/licenses/enet.txt` |

**Modifications.** MSix itself changes no third-party source code, but the pinned vcpkg ports apply build and portability patches when they build the components. The list is recorded in each port's SPDX document, `share/<port>/vcpkg.spdx.json` of the vcpkg installation:

| Component | Patches applied by the vcpkg port |
|---|---|
| Abseil | `003-force-cxx-17`, `fix-gcc13-constexpr-function-pointer`, `fix-heterogeneous_lookup_testing-target`, `fix-mingw-dll`, `fix-nvcc-lookup` |
| Protocol Buffers | `fix-constinit-with-clang-cl`, `fix-default-proto-file-path`, `fix-global-empty-string-abi`, `fix-install-dirs`, `fix-static-build`, `fix-upb`, `fix-utf8-range` |
| OpenSSL | `cmake-config`, `command-line-length`, `script-prefix`, `windows/install-layout`, `windows/install-pdbs` (the `unix/*` patches do not apply on Windows) |
| utf8-range | `fix-cmake` |
| ENet | `fix-export` |
| MsQuic | MSix overlay port: removes `/WX` from its build files (`vcpkg_replace_string`) and pins the xdp-for-windows submodule |
| GameNetworkingSockets | MSix overlay port: build options only (static protobuf, OpenSSL crypto, ICE off) |

Most of these patches touch only build scripts; some touch source files (for example the Protocol Buffers ABI and clang-cl fixes). Apache-2.0 §4(b) requires modified files to carry prominent change notices. Whether that applies to binary distribution of patched builds, and how to satisfy it (for example by shipping this table and the port patch files), should be confirmed by counsel before external distribution.

## Optional components (installed only with their CMake component)

| Component | Version | Licence | Used by | Obligation |
|---|---|---|---|---|
| Lua | 5.4.8 | MIT | `msix_scripting` (statically linked) | Keep the copyright and licence text with binaries |
| toml++ | 3.5.1 | MIT | `msix_scripting` (header-only) | Keep the copyright and licence text with binaries |
| SQLite | 3.54.1 | Public domain ("blessing") | `msix_gameplay` (statically linked; component `gameplay`) | None; attribution is customary |

## Not included in the package

| Component | Licence | Obligation |
|---|---|---|
| Microsoft Visual C++ 2015–2022 Redistributable (x64), 14.44 or newer | Microsoft Software License Terms (Visual Studio "Distributable Code") | Products built on MSix must make it available on target machines, normally by running Microsoft's official installer (`vc_redist.x64.exe`). Redistribution is subject to Microsoft's terms. |
| Windows system components (Schannel TLS, CNG, Winsock) | Part of Windows | None: they are not redistributed. |

## What a distributor must do

These apply to anyone who ships `msix_transport.dll`, `msquic.dll` or programs that contain them, such as game servers given to community operators, or game clients.

1. **Keep the notices.** Ship every file in `share/msix/licenses/` with the binaries, or reproduce their full text in your product's documentation or "third-party notices" screen. MIT, BSD-3-Clause and Apache-2.0 all require the copyright and licence text to accompany binary distributions.
2. **Apache-2.0 (Abseil, OpenSSL), see also "Modifications" above:**
   - Provide a copy of the licence (already in the files above).
   - Keep attribution notices.
   - Both are built from vcpkg-patched sources (see "Modifications"): keep the change record with the distribution, and have counsel confirm how §4(b) applies.
   - Neither upstream project ships a separate NOTICE file for these versions; if a future version adds one, it must be reproduced too.
3. **BSD-3-Clause (GameNetworkingSockets, Protocol Buffers):** do not use the names of the authors or contributors (Valve, Google) to endorse or promote your product without permission.
4. **MsQuic:** keep its MIT licence and its bundled third-party notices together with `msquic.dll`.
5. **No copyleft:** none of these licences sets terms for MSix's own source code. Using a GPL or LGPL component in the future would change that, so any new dependency must be reviewed first.
6. **Export control:** MSix contains cryptography (TLS 1.3 through Schannel and MsQuic, OpenSSL, ECDSA through CNG). Distribution, especially internationally, may need an export-classification review (for example US EAR category 5 part 2 and its mass-market exemptions). This was not assessed.

## Licence texts of the parts in the source tree

### Lua 5.4.8

```text
Copyright © 1994-2025 Lua.org, PUC-Rio.
Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the "Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```

### vcpkg (ports)

```text
MIT License

Copyright (c) Microsoft Corporation

Permission is hereby granted, free of charge, to any person obtaining a copy of this
software and associated documentation files (the "Software"), to deal in the Software
without restriction, including without limitation the rights to use, copy, modify,
merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to the following
conditions:

The above copyright notice and this permission notice shall be included in all copies
or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A
PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE
OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```
