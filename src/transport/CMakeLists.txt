# msix_transport: engine-independent network transport library.
#
# One set of objects, two packagings:
#   msix::transport         msix_transport.dll + import library. The public package for
#                           external applications: GNS/protobuf/OpenSSL/ENet are linked
#                           inside the DLL, so consumers need only the DLLs and headers.
#   msix::transport_static  static library for MSix's own tools and tests (they also use
#                           internal headers).

set(MSIX_TRANSPORT_SOURCES
    src/common.cpp
    src/transport.cpp
    src/wire.cpp
    src/discovery.cpp
    src/attempt_limiter.cpp
    src/experiment.cpp
    src/platform/crypto_win.cpp
    src/platform/cert_store_win.cpp
    backends/memory_backend.cpp
    backends/net_util.cpp
)
set(MSIX_TRANSPORT_DEPS ws2_32 bcrypt ncrypt crypt32)
set(MSIX_TRANSPORT_DEFS "")

if(MSIX_WITH_GNS)
    find_package(GameNetworkingSockets CONFIG REQUIRED)
    list(APPEND MSIX_TRANSPORT_SOURCES backends/gns_backend.cpp)
    list(APPEND MSIX_TRANSPORT_DEPS GameNetworkingSockets::GameNetworkingSockets_s)
    list(APPEND MSIX_TRANSPORT_DEFS MSIX_WITH_GNS=1)
endif()

if(MSIX_WITH_ENET)
    find_package(unofficial-enet CONFIG REQUIRED)
    list(APPEND MSIX_TRANSPORT_SOURCES backends/enet_backend.cpp)
    # The ENet port only links the Windows libraries for MinGW.
    list(APPEND MSIX_TRANSPORT_DEPS unofficial::enet::enet winmm)
    list(APPEND MSIX_TRANSPORT_DEFS MSIX_WITH_ENET=1)
endif()

if(MSIX_WITH_MSQUIC)
    find_package(msquic CONFIG REQUIRED)
    # Promote so other directories can copy msquic.dll next to their executables.
    set_target_properties(msquic::msquic PROPERTIES IMPORTED_GLOBAL TRUE)
    list(APPEND MSIX_TRANSPORT_SOURCES backends/msquic_backend.cpp)
    list(APPEND MSIX_TRANSPORT_DEPS msquic::msquic)
    list(APPEND MSIX_TRANSPORT_DEFS MSIX_WITH_MSQUIC=1)
endif()

set(MSIX_PUBLIC_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/include")

add_library(msix_transport_obj OBJECT ${MSIX_TRANSPORT_SOURCES})
target_include_directories(msix_transport_obj
    PUBLIC  $<BUILD_INTERFACE:${MSIX_PUBLIC_INCLUDE}>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/backends)
target_compile_features(msix_transport_obj PUBLIC cxx_std_20)
target_compile_definitions(msix_transport_obj PRIVATE MSIX_TRANSPORT_BUILDING ${MSIX_TRANSPORT_DEFS})
target_link_libraries(msix_transport_obj PRIVATE msix::compiler_options ${MSIX_TRANSPORT_DEPS})

add_library(msix_transport SHARED $<TARGET_OBJECTS:msix_transport_obj>)
add_library(msix::transport ALIAS msix_transport)
target_include_directories(msix_transport PUBLIC
    $<BUILD_INTERFACE:${MSIX_PUBLIC_INCLUDE}> $<INSTALL_INTERFACE:include>)
target_compile_features(msix_transport PUBLIC cxx_std_20)
target_link_libraries(msix_transport PRIVATE msix::compiler_options ${MSIX_TRANSPORT_DEPS})
set_target_properties(msix_transport PROPERTIES
    DEBUG_POSTFIX d
    VERSION ${PROJECT_VERSION}
    EXPORT_NAME transport)

add_library(msix_transport_static STATIC $<TARGET_OBJECTS:msix_transport_obj>)
add_library(msix::transport_static ALIAS msix_transport_static)
target_include_directories(msix_transport_static PUBLIC ${MSIX_PUBLIC_INCLUDE})
target_compile_features(msix_transport_static PUBLIC cxx_std_20)
target_compile_definitions(msix_transport_static PUBLIC MSIX_TRANSPORT_STATIC)
target_link_libraries(msix_transport_static PUBLIC ${MSIX_TRANSPORT_DEPS})

# Runtime DLLs that must sit next to executables using MSix.
set(MSIX_TRANSPORT_RUNTIME_DLLS "" CACHE INTERNAL "")
if(MSIX_WITH_MSQUIC)
    set(MSIX_TRANSPORT_RUNTIME_DLLS "$<TARGET_FILE:msquic::msquic>" CACHE INTERNAL "")
endif()

# ---- installation: relocatable package for external applications ------------------
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# Debug and Release installs must not share a prefix: both install bin/msquic.dll and
# msix_certtool.exe under the same names, so the second would replace the first one's
# runtime (audit finding A-M12). Refuse before anything is written.
install(CODE "
    string(TOLOWER \"\${CMAKE_INSTALL_CONFIG_NAME}\" _msix_cfg)
    # Staged installs (DESTDIR) are checked where they write (re-audit R-L8).
    set(_msix_root \"\${CMAKE_INSTALL_PREFIX}\")
    if(NOT \"\$ENV{DESTDIR}\" STREQUAL \"\")
        string(REGEX REPLACE \"^[A-Za-z]:\" \"\" _msix_root \"\${_msix_root}\")
        set(_msix_root \"\$ENV{DESTDIR}\${_msix_root}\")
    endif()
    file(GLOB _msix_existing \"\${_msix_root}/${CMAKE_INSTALL_LIBDIR}/cmake/msix/msixTargets-*.cmake\")
    foreach(_msix_f IN LISTS _msix_existing)
        string(REGEX MATCH \"msixTargets-([a-z]+)\\\\.cmake$\" _msix_m \"\${_msix_f}\")
        set(_msix_other \"\${CMAKE_MATCH_1}\")
        if((_msix_cfg STREQUAL \"debug\") AND NOT (_msix_other STREQUAL \"debug\") OR
           (NOT _msix_cfg STREQUAL \"debug\") AND (_msix_other STREQUAL \"debug\"))
            message(FATAL_ERROR \"\${CMAKE_INSTALL_PREFIX} already holds a \${_msix_other} install of MSix. Debug and \"
                                \"Release installs share bin/msquic.dll: install \${CMAKE_INSTALL_CONFIG_NAME} into a \"
                                \"separate prefix.\")
        endif()
    endforeach()
")

install(TARGETS msix_transport EXPORT msixTargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT msixTargets NAMESPACE msix:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/msix)
configure_package_config_file(${PROJECT_SOURCE_DIR}/cmake/msixConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/msixConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/msix)
# 0.x: minor versions may break the API (see docs/INTEGRATION_GUIDE.md, "API stability").
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/msixConfigVersion.cmake
    VERSION ${PROJECT_VERSION} COMPATIBILITY SameMinorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/msixConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/msixConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/msix)
if(MSIX_WITH_MSQUIC)
    install(FILES $<TARGET_FILE:msquic::msquic> DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
# Licences of everything linked into msix_transport.dll or shipped beside it. A missing
# licence file is an error: a package without them must not be produced (re-audit R-L13).
set(_msix_licensed_ports)
if(MSIX_WITH_GNS)
    list(APPEND _msix_licensed_ports gamenetworkingsockets protobuf abseil openssl utf8-range)
endif()
if(MSIX_WITH_ENET)
    list(APPEND _msix_licensed_ports enet)
endif()
if(MSIX_WITH_MSQUIC)
    list(APPEND _msix_licensed_ports msquic)
endif()
foreach(port IN LISTS _msix_licensed_ports)
    set(lic "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share/${port}/copyright")
    if(NOT EXISTS "${lic}")
        message(FATAL_ERROR "licence file for ${port} not found (${lic}); configure with the vcpkg toolchain")
    endif()
    install(FILES "${lic}" DESTINATION ${CMAKE_INSTALL_DATADIR}/msix/licenses RENAME ${port}.txt)
endforeach()
