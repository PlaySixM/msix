# msix_scripting: scripting and resource framework (Assignment 004).
#
# Independent of the network transport: it neither links nor includes msix_transport.
# One set of objects, two packagings (as for the transport):
#   msix::scripting         msix_scripting.dll + import library (Lua and toml++ inside)
#   msix::scripting_static  static library for MSix's own tests (also internal headers)
set(MSIX_SCRIPTING_VERSION 0.2.0)

find_package(unofficial-lua-cpp CONFIG REQUIRED)
find_package(tomlplusplus CONFIG REQUIRED)

set(MSIX_SCRIPTING_SOURCES
    src/common.cpp
    src/semver.cpp
    src/manifest.cpp
    src/paths.cpp
    src/script_clock.cpp
    src/lua_runtime.cpp
    src/lua_patterns.cpp
    src/resource_manager.cpp
)
set(MSIX_SCRIPTING_DEPS lua-cpp tomlplusplus::tomlplusplus)
set(MSIX_SCRIPTING_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/include")

add_library(msix_scripting_obj OBJECT ${MSIX_SCRIPTING_SOURCES})
target_include_directories(msix_scripting_obj
    PUBLIC  $<BUILD_INTERFACE:${MSIX_SCRIPTING_INCLUDE}>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(msix_scripting_obj PUBLIC cxx_std_20)
target_compile_definitions(msix_scripting_obj PRIVATE MSIX_SCRIPTING_BUILDING $<$<BOOL:${WIN32}>:TOML_HEADER_ONLY=1>)
target_link_libraries(msix_scripting_obj PRIVATE msix::compiler_options ${MSIX_SCRIPTING_DEPS})

add_library(msix_scripting SHARED $<TARGET_OBJECTS:msix_scripting_obj>)
add_library(msix::scripting ALIAS msix_scripting)
target_include_directories(msix_scripting PUBLIC
    $<BUILD_INTERFACE:${MSIX_SCRIPTING_INCLUDE}> $<INSTALL_INTERFACE:include>)
target_compile_features(msix_scripting PUBLIC cxx_std_20)
target_link_libraries(msix_scripting PRIVATE msix::compiler_options ${MSIX_SCRIPTING_DEPS})
set_target_properties(msix_scripting PROPERTIES
    DEBUG_POSTFIX d
    VERSION ${MSIX_SCRIPTING_VERSION}
    EXPORT_NAME scripting)

add_library(msix_scripting_static STATIC $<TARGET_OBJECTS:msix_scripting_obj>)
add_library(msix::scripting_static ALIAS msix_scripting_static)
target_include_directories(msix_scripting_static PUBLIC ${MSIX_SCRIPTING_INCLUDE})
target_compile_features(msix_scripting_static PUBLIC cxx_std_20)
target_compile_definitions(msix_scripting_static PUBLIC MSIX_SCRIPTING_STATIC)
target_link_libraries(msix_scripting_static PUBLIC ${MSIX_SCRIPTING_DEPS})

# ---- installation (component "scripting"; not part of the transport ZIP) ------------------
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
install(TARGETS msix_scripting EXPORT msix_scriptingTargets COMPONENT scripting EXCLUDE_FROM_ALL
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} COMPONENT scripting EXCLUDE_FROM_ALL)
install(EXPORT msix_scriptingTargets NAMESPACE msix:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/msix_scripting
    COMPONENT scripting EXCLUDE_FROM_ALL)
configure_package_config_file(${PROJECT_SOURCE_DIR}/cmake/msix_scriptingConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/msix_scriptingConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/msix_scripting)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/msix_scriptingConfigVersion.cmake
    VERSION ${MSIX_SCRIPTING_VERSION} COMPATIBILITY SameMinorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/msix_scriptingConfig.cmake
              ${CMAKE_CURRENT_BINARY_DIR}/msix_scriptingConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/msix_scripting COMPONENT scripting EXCLUDE_FROM_ALL)
foreach(port lua tomlplusplus)
    set(lic "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share/${port}/copyright")
    if(NOT EXISTS "${lic}")
        message(FATAL_ERROR "licence file for ${port} not found (${lic}); configure with the vcpkg toolchain")
    endif()
    install(FILES "${lic}" DESTINATION ${CMAKE_INSTALL_DATADIR}/msix/licenses RENAME ${port}.txt COMPONENT scripting EXCLUDE_FROM_ALL)
endforeach()
install(DIRECTORY ${PROJECT_SOURCE_DIR}/examples/resources/ DESTINATION ${CMAKE_INSTALL_DATADIR}/msix/examples/resources
    COMPONENT scripting EXCLUDE_FROM_ALL)
install(DIRECTORY ${PROJECT_SOURCE_DIR}/examples/scripting_consumer/ DESTINATION ${CMAKE_INSTALL_DATADIR}/msix/examples/scripting_consumer
    COMPONENT scripting EXCLUDE_FROM_ALL)
install(FILES
    ${PROJECT_SOURCE_DIR}/docs/SCRIPTING_ARCHITECTURE.md ${PROJECT_SOURCE_DIR}/docs/SCRIPTING_API.md
    ${PROJECT_SOURCE_DIR}/docs/RESOURCE_MANIFEST.md ${PROJECT_SOURCE_DIR}/docs/SCRIPTING_SECURITY.md
    DESTINATION ${CMAKE_INSTALL_DATADIR}/msix/doc COMPONENT scripting EXCLUDE_FROM_ALL)
