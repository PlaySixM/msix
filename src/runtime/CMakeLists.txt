# MSix runtime compatibility layer.
#
# Builds on its own:  cmake -S src/runtime -B build/runtime
# Not yet referenced from the root CMakeLists.txt (decision, Assignment C001).
# Compilers: MSVC, and clang-cl (-T ClangCL with the Visual Studio generator).
cmake_minimum_required(VERSION 3.25)

project(msix_runtime
    VERSION 0.2.0
    DESCRIPTION "MSix runtime compatibility layer: C ABI and SDK"
    LANGUAGES C CXX)

option(MSIX_RUNTIME_BUILD_TESTS "Build the msix_runtime checks and conformance suite" ON)
option(MSIX_RUNTIME_BUILD_EXAMPLES "Build the example providers and the synthetic host" ON)
option(MSIX_RUNTIME_WITH_CEF_UI_HOST "C004: build the real CEF UI host from the pinned msix_ui (large; MSVC)" OFF)

set(MSIX_RUNTIME_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)

# Keep every DLL and EXE of this project in one folder per configuration, so tests find them.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin/$<CONFIG>)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin/$<CONFIG>)

# The ABI is headers only: no library, no CRT, no compiled dependency for consumers.
add_library(msix_runtime_abi INTERFACE)
add_library(msix::runtime_abi ALIAS msix_runtime_abi)
target_include_directories(msix_runtime_abi INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)

# The C++ SDK (consumer helpers, provider kit) is header-only as well; C++20.
add_library(msix_runtime_sdk INTERFACE)
add_library(msix::runtime_sdk ALIAS msix_runtime_sdk)
target_link_libraries(msix_runtime_sdk INTERFACE msix_runtime_abi)
target_compile_features(msix_runtime_sdk INTERFACE cxx_std_20)

# Warning policy for this project's own targets.
set(MSIX_RT_STRICT_C /W4 /WX)
set(MSIX_RT_STRICT_CXX /W4 /WX /permissive- /EHsc /utf-8)

if(WIN32)
    add_subdirectory(ui_bridge)
endif()

if(MSIX_RUNTIME_WITH_CEF_UI_HOST)
    include(cmake/PinnedMsixUi.cmake)
endif()

if(MSIX_RUNTIME_BUILD_EXAMPLES)
    add_subdirectory(${MSIX_RUNTIME_ROOT}/examples/runtime ${CMAKE_CURRENT_BINARY_DIR}/examples)
endif()

if(MSIX_RUNTIME_BUILD_TESTS)
    enable_testing()
    add_subdirectory(${MSIX_RUNTIME_ROOT}/tests/runtime ${CMAKE_CURRENT_BINARY_DIR}/tests)
endif()
