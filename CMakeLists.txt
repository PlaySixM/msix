cmake_minimum_required(VERSION 3.25)

project(MSix
    VERSION 0.3.1
    DESCRIPTION "MSix modular multiplayer framework"
    LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# The object libraries feed both the shared and the static packagings.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# The transport library (and the tools, benchmarks and examples built on it) targets
# Windows x64. On Linux x64 (Ubuntu 24.04, GCC 13) the scripting, server and gameplay
# libraries build for dedicated servers; vcpkg's "transport" feature is then left out
# (VCPKG_MANIFEST_NO_DEFAULT_FEATURES=ON, see the "linux-release" preset).
if(WIN32)
    set(MSIX_TRANSPORT_DEFAULT ON)
else()
    set(MSIX_TRANSPORT_DEFAULT OFF)
    message(STATUS "MSix on ${CMAKE_SYSTEM_NAME}: scripting, server and gameplay only (no transport)")
endif()
option(MSIX_BUILD_TRANSPORT "Build the network transport library and the tools built on it" ${MSIX_TRANSPORT_DEFAULT})

option(MSIX_BUILD_TESTS "Build MSix automated tests" ON)
option(MSIX_BUILD_BENCH "Build the MSix transport benchmark tools" ON)
option(MSIX_BUILD_EXAMPLES "Build MSix examples" ON)
option(MSIX_WITH_GNS "Build the GameNetworkingSockets transport backend" ON)
option(MSIX_WITH_ENET "Build the ENet transport backend" ON)
option(MSIX_WITH_MSQUIC "Build the MsQuic transport backend" ON)

include(cmake/MSixCompilerOptions.cmake)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/$<CONFIG>")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/$<CONFIG>")

if(MSIX_BUILD_TRANSPORT)
    add_subdirectory(src/transport)
else()
    set(MSIX_BUILD_BENCH OFF CACHE BOOL "" FORCE)
    set(MSIX_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
endif()
option(MSIX_BUILD_SCRIPTING "Build the scripting and resource framework" ON)
if(MSIX_BUILD_SCRIPTING)
    add_subdirectory(src/scripting)
endif()
option(MSIX_BUILD_SERVER "Build the dedicated server management framework" ON)
if(MSIX_BUILD_SERVER)
    add_subdirectory(src/server)
endif()
option(MSIX_BUILD_GAMEPLAY "Build the optional gameplay services (needs scripting)" ON)
if(MSIX_BUILD_GAMEPLAY AND MSIX_BUILD_SCRIPTING)
    add_subdirectory(src/gameplay)
endif()

option(MSIX_BUILD_TOOLS "Build the msix_certtool administration tool" ON)
if(MSIX_BUILD_TOOLS)
    add_subdirectory(tools/certtool)
endif()

if(MSIX_BUILD_BENCH)
    add_subdirectory(tools/netsim)
    add_subdirectory(bench)
endif()

if(MSIX_BUILD_EXAMPLES)
    if(MSIX_BUILD_TRANSPORT)
        add_subdirectory(examples/echo)
    endif()
    if(MSIX_BUILD_GAMEPLAY AND MSIX_BUILD_SCRIPTING)
        add_subdirectory(examples/gameplay/host)
    endif()
endif()

if(MSIX_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# ---- versioned binary package (cpack -C Release) ---------------------------------------
include(GNUInstallDirs)
install(FILES
    docs/INTEGRATION_GUIDE.md docs/SECURITY.md docs/PLATFORM.md docs/THIRD_PARTY_NOTICES.md
    DESTINATION ${CMAKE_INSTALL_DATADIR}/msix/doc)
install(FILES docs/MIGRATION_0.2_TO_0.3.md docs/RELEASE_NOTES_0.3.1.md DESTINATION ${CMAKE_INSTALL_DATADIR}/msix/doc OPTIONAL)
install(FILES LICENSE DESTINATION . OPTIONAL)
install(DIRECTORY examples/external_consumer/ DESTINATION ${CMAKE_INSTALL_DATADIR}/msix/examples/reference)
configure_file(cmake/PACKAGE_README.md.in ${PROJECT_BINARY_DIR}/PACKAGE_README.md @ONLY)
install(FILES ${PROJECT_BINARY_DIR}/PACKAGE_README.md DESTINATION . RENAME README.md)

if(MSIX_BUILD_TRANSPORT)
set(CPACK_GENERATOR ZIP)
# The scripting framework installs only on request (component "scripting",
# EXCLUDE_FROM_ALL), so the transport ZIP contains the transport alone.
set(CPACK_PACKAGE_NAME "msix-transport")
set(CPACK_PACKAGE_VENDOR "MSix")
set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
set(CPACK_PACKAGE_FILE_NAME "msix-transport-${PROJECT_VERSION}-windows-x64")
set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY ON)
set(CPACK_PACKAGE_DIRECTORY ${PROJECT_SOURCE_DIR}/dist)
include(CPack)
endif()
