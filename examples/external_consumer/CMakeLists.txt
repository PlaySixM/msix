# MSix reference implementation: a stand-alone application that consumes an
# *installed* MSix package, exactly as an independent team's project would. It uses
# no vcpkg toolchain and nothing from the MSix source tree.
#
#   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=C:/sdk/msix-0.3.0
#   cmake --build build
#   build\msix_reference.exe demo
cmake_minimum_required(VERSION 3.25)
project(msix_reference LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(msix 0.3 CONFIG REQUIRED)

add_executable(msix_reference main.cpp protocol.hpp reference_server.hpp reference_client.hpp)
target_link_libraries(msix_reference PRIVATE msix::transport)
msix_copy_runtime_dlls(msix_reference)
