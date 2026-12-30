# msix_server: dedicated server management framework (Assignment 005).
#
# Independent of the network transport and of the scripting framework: it links neither.
# Header-only adapters (scripting_adapter.hpp, transport_adapter.hpp) connect them in
# programs that link both. Packagings, as for the other libraries:
#   msix::server          msix_server.dll + import library (toml++ inside)
#   msix::server_static   static library for MSix's own tests (also internal headers)
set(MSIX_SERVER_VERSION 0.1.0)

find_package(tomlplusplus CONFIG REQUIRED)

set(MSIX_SERVER_SOURCES
    src/common.cpp
    src/json.cpp
    src/crypto.cpp
    src/access.cpp
    src/log.cpp
    src/commands.cpp
    src/config.cpp
    src/state_store.cpp
    src/api_server.cpp
    src/server.cpp
)
if(WIN32)
    set(MSIX_SERVER_DEPS tomlplusplus::tomlplusplus ws2_32 bcrypt)
else()
    find_package(OpenSSL REQUIRED COMPONENTS Crypto) # SHA-256 and PBKDF2 (system libcrypto)
    find_package(Threads REQUIRED)
    set(MSIX_SERVER_DEPS tomlplusplus::tomlplusplus OpenSSL::Crypto Threads::Threads)
endif()
set(MSIX_SERVER_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/include")

add_library(msix_server_obj OBJECT ${MSIX_SERVER_SOURCES})
target_include_directories(msix_server_obj
    PUBLIC  $<BUILD_INTERFACE:${MSIX_SERVER_INCLUDE}>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(msix_server_obj PUBLIC cxx_std_20)
target_compile_definitions(msix_server_obj PRIVATE MSIX_SERVER_BUILDING $<$<BOOL:${WIN32}>:TOML_HEADER_ONLY=1>)
target_link_libraries(msix_server_obj PRIVATE msix::compiler_options ${MSIX_SERVER_DEPS})

add_library(msix_server SHARED $<TARGET_OBJECTS:msix_server_obj>)
add_library(msix::server ALIAS msix_server)
target_include_directories(msix_server PUBLIC
    $<BUILD_INTERFACE:${MSIX_SERVER_INCLUDE}> $<INSTALL_INTERFACE:include>)
target_compile_features(msix_server PUBLIC cxx_std_20)
target_link_libraries(msix_server PRIVATE msix::compiler_options ${MSIX_SERVER_DEPS})
set_target_properties(msix_server PROPERTIES
    DEBUG_POSTFIX d
    VERSION ${MSIX_SERVER_VERSION}
    EXPORT_NAME server)

add_library(msix_server_static STATIC $<TARGET_OBJECTS:msix_server_obj>)
add_library(msix::server_static ALIAS msix_server_static)
target_include_directories(msix_server_static PUBLIC ${MSIX_SERVER_INCLUDE})
target_compile_features(msix_server_static PUBLIC cxx_std_20)
target_compile_definitions(msix_server_static PUBLIC MSIX_SERVER_STATIC)
target_link_libraries(msix_server_static PUBLIC ${MSIX_SERVER_DEPS})

# ---- installation (component "server"; not part of the transport ZIP) ---------------------
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
install(TARGETS msix_server EXPORT msix_serverTargets COMPONENT server EXCLUDE_FROM_ALL
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} COMPONENT server EXCLUDE_FROM_ALL)
install(EXPORT msix_serverTargets NAMESPACE msix:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/msix_server
    COMPONENT server EXCLUDE_FROM_ALL)
configure_package_config_file(${PROJECT_SOURCE_DIR}/cmake/msix_serverConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/msix_serverConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/msix_server)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/msix_serverConfigVersion.cmake
    VERSION ${MSIX_SERVER_VERSION} COMPATIBILITY SameMinorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/msix_serverConfig.cmake
              ${CMAKE_CURRENT_BINARY_DIR}/msix_serverConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/msix_server COMPONENT server EXCLUDE_FROM_ALL)
set(lic "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share/tomlplusplus/copyright")
if(NOT EXISTS "${lic}")
    message(FATAL_ERROR "licence file for tomlplusplus not found (${lic}); configure with the vcpkg toolchain")
endif()
install(FILES "${lic}" DESTINATION ${CMAKE_INSTALL_DATADIR}/msix/licenses RENAME tomlplusplus.txt COMPONENT server EXCLUDE_FROM_ALL)
install(DIRECTORY ${PROJECT_SOURCE_DIR}/examples/server_consumer/ DESTINATION ${CMAKE_INSTALL_DATADIR}/msix/examples/server_consumer
    COMPONENT server EXCLUDE_FROM_ALL)
install(FILES
    ${PROJECT_SOURCE_DIR}/docs/SERVER_MANAGEMENT_ARCHITECTURE.md ${PROJECT_SOURCE_DIR}/docs/SERVER_CONFIGURATION.md
    ${PROJECT_SOURCE_DIR}/docs/ADMIN_COMMANDS.md ${PROJECT_SOURCE_DIR}/docs/PERMISSIONS.md
    ${PROJECT_SOURCE_DIR}/docs/MANAGEMENT_API.md
    DESTINATION ${CMAKE_INSTALL_DATADIR}/msix/doc COMPONENT server EXCLUDE_FROM_ALL)
