# msix_gameplay: optional gameplay services and persistence (Assignment A006).
#
# Depends on msix_scripting (Value, Status, and the script bindings through
# ResourceManager) and on SQLite (private). Independent of the transport and of
# msix_server; a header-only adapter (server_adapter.hpp) connects the latter.
#   msix::gameplay          msix_gameplay.dll + import library (SQLite inside)
#   msix::gameplay_static   static library for MSix's own tests (also internal headers)
set(MSIX_GAMEPLAY_VERSION 0.5.2)

find_package(unofficial-sqlite3 CONFIG REQUIRED)

set(MSIX_GAMEPLAY_SOURCES
    src/common.cpp
    src/util.cpp
    src/database.cpp
    src/sqlite_provider.cpp
    src/services.cpp
    src/characters.cpp
    src/economy.cpp
    src/inventory.cpp
    src/property.cpp
    src/bindings.cpp
    src/session.cpp
    src/vitals.cpp
    src/world_state.cpp
    src/vehicles.cpp
    src/instances.cpp
    src/capability_bindings.cpp
    src/appearance.cpp
    src/appearance_service.cpp
    src/appearance_bindings.cpp
)
set(MSIX_GAMEPLAY_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/include")

add_library(msix_gameplay_obj OBJECT ${MSIX_GAMEPLAY_SOURCES})
target_include_directories(msix_gameplay_obj
    PUBLIC  $<BUILD_INTERFACE:${MSIX_GAMEPLAY_INCLUDE}>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(msix_gameplay_obj PUBLIC cxx_std_20)
target_compile_definitions(msix_gameplay_obj PRIVATE MSIX_GAMEPLAY_BUILDING)
# The scripting headers are used as from the DLL (dllimport), like any consumer.
target_link_libraries(msix_gameplay_obj PRIVATE msix::compiler_options msix::scripting unofficial::sqlite3::sqlite3)

add_library(msix_gameplay SHARED $<TARGET_OBJECTS:msix_gameplay_obj>)
add_library(msix::gameplay ALIAS msix_gameplay)
target_include_directories(msix_gameplay PUBLIC
    $<BUILD_INTERFACE:${MSIX_GAMEPLAY_INCLUDE}> $<INSTALL_INTERFACE:include>)
target_compile_features(msix_gameplay PUBLIC cxx_std_20)
if(WIN32)
    set(MSIX_GAMEPLAY_CRYPTO bcrypt)
else()
    find_package(OpenSSL REQUIRED COMPONENTS Crypto) # SHA-256 (system libcrypto)
    set(MSIX_GAMEPLAY_CRYPTO OpenSSL::Crypto)
endif()
target_link_libraries(msix_gameplay PUBLIC msix::scripting PRIVATE msix::compiler_options unofficial::sqlite3::sqlite3 ${MSIX_GAMEPLAY_CRYPTO})
set_target_properties(msix_gameplay PROPERTIES
    DEBUG_POSTFIX d
    VERSION ${MSIX_GAMEPLAY_VERSION}
    EXPORT_NAME gameplay)

# The static flavour for tests is built from its own objects: they must see the
# scripting headers as a static library (no dllimport).
add_library(msix_gameplay_static STATIC ${MSIX_GAMEPLAY_SOURCES})
add_library(msix::gameplay_static ALIAS msix_gameplay_static)
target_include_directories(msix_gameplay_static PUBLIC ${MSIX_GAMEPLAY_INCLUDE} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(msix_gameplay_static PUBLIC cxx_std_20)
target_compile_definitions(msix_gameplay_static PUBLIC MSIX_GAMEPLAY_STATIC)
target_link_libraries(msix_gameplay_static PUBLIC msix::scripting_static unofficial::sqlite3::sqlite3 ${MSIX_GAMEPLAY_CRYPTO} PRIVATE msix::compiler_options)

# ---- installation (component "gameplay"; not part of the transport ZIP) -------------------
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
install(TARGETS msix_gameplay EXPORT msix_gameplayTargets COMPONENT gameplay EXCLUDE_FROM_ALL
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} COMPONENT gameplay EXCLUDE_FROM_ALL)
install(EXPORT msix_gameplayTargets NAMESPACE msix:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/msix_gameplay
    COMPONENT gameplay EXCLUDE_FROM_ALL)
configure_package_config_file(${PROJECT_SOURCE_DIR}/cmake/msix_gameplayConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/msix_gameplayConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/msix_gameplay)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/msix_gameplayConfigVersion.cmake
    VERSION ${MSIX_GAMEPLAY_VERSION} COMPATIBILITY SameMinorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/msix_gameplayConfig.cmake
              ${CMAKE_CURRENT_BINARY_DIR}/msix_gameplayConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/msix_gameplay COMPONENT gameplay EXCLUDE_FROM_ALL)
set(lic "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share/sqlite3/copyright")
if(EXISTS "${lic}")
    install(FILES "${lic}" DESTINATION ${CMAKE_INSTALL_DATADIR}/msix/licenses RENAME sqlite3.txt COMPONENT gameplay EXCLUDE_FROM_ALL)
endif()
install(DIRECTORY ${PROJECT_SOURCE_DIR}/examples/gameplay/ DESTINATION ${CMAKE_INSTALL_DATADIR}/msix/examples/gameplay
    COMPONENT gameplay EXCLUDE_FROM_ALL)
install(DIRECTORY ${PROJECT_SOURCE_DIR}/docs/gameplay/ DESTINATION ${CMAKE_INSTALL_DATADIR}/msix/doc/gameplay
    COMPONENT gameplay EXCLUDE_FROM_ALL)
install(DIRECTORY ${PROJECT_SOURCE_DIR}/schemas/ DESTINATION ${CMAKE_INSTALL_DATADIR}/msix/schemas
    COMPONENT gameplay EXCLUDE_FROM_ALL)
