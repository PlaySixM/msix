# Building MSix

SixM's own BUILDING.md builds the parts a SixM server needs. This page builds MSix alone.

## Windows x64, Visual Studio 2022

You need the C++ workload and CMake 3.25 or newer. `scripts\msix.cmd <command>` runs a command with Visual Studio 2022 and its vcpkg set up; set
`VCPKG_ROOT` first to use another vcpkg. The first run builds the libraries it needs, which takes a while.

```bat
scripts\msix.cmd cmake --preset windows-x64
scripts\msix.cmd cmake --build --preset release
scripts\msix.cmd ctest --preset release
```

`-DVCPKG_MANIFEST_NO_DEFAULT_FEATURES=ON -DMSIX_BUILD_TRANSPORT=OFF` leaves the transport and its three libraries out.

## Ubuntu 24.04 (scripting, server, gameplay)

```bash
sudo apt install build-essential cmake ninja-build git curl zip unzip tar pkg-config
export VCPKG_ROOT=<vcpkg at 085a2c3559229d0f0828d8eabc5d8acecefef2ba>
cmake --preset linux-x64
cmake --build --preset linux-release
ctest --preset linux-release
```

## The runtime's page host

`src/runtime` has its own CMake project. It needs the UI library of the launcher tree: `-DMSIX_RT_MSIX_UI_SOURCE=<launcher tree>`.
