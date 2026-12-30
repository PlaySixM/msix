# MSix overlay port for MsQuic v2.6.4.
#
# Why an overlay: the vcpkg registry at the pinned baseline ships MsQuic 2.4.8, and
# the v2.4 branch reached end of support on 2026-09-01 (msquic docs/Release.md).
# The registry port cannot be bumped as-is because v2.6 replaced the QUIC_TLS
# option with QUIC_TLS_LIB. This port builds the upstream release tarball with
# Schannel (Windows' built-in TLS 1.3), so no OpenSSL is compiled.
vcpkg_check_linkage(ONLY_DYNAMIC_LIBRARY)

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO microsoft/msquic
    REF "v${VERSION}"
    SHA512 26d139ea703e7ef7f086e51b9f70dd5955225bcd13a52ee2ed40c5536298bfb1cdcc0c04bc834dfc33afb4d4ca6747794b81c11f457a32893e2a99b0cef3c305
    HEAD_REF main
)

# xdp-for-windows headers (submodule commit pinned by msquic v2.6.4).
vcpkg_from_github(
    OUT_SOURCE_PATH XDP_SOURCE_PATH
    REPO microsoft/xdp-for-windows
    REF d372b52577a724e04fa4c06acb90bbfa4719fc25
    SHA512 a95c5c035ad623e6da2d5fcfd910e4d88dae352ff153b32e07f9b787d83fb6de2645e7c8eda61320569b5080a7c618020e566546841ce609acc5e034aae662c9
    HEAD_REF release/1.4
)
file(REMOVE_RECURSE "${SOURCE_PATH}/submodules/xdp-for-windows")
file(MAKE_DIRECTORY "${SOURCE_PATH}/submodules/xdp-for-windows/published")
file(COPY "${XDP_SOURCE_PATH}/published/external" DESTINATION "${SOURCE_PATH}/submodules/xdp-for-windows/published")

# Upstream treats warnings as errors; newer MSVC /analyze rules flag upstream code.
vcpkg_replace_string("${SOURCE_PATH}/CMakeLists.txt" "set(QUIC_WARNING_FLAGS /WX /W4" "set(QUIC_WARNING_FLAGS /W4")

string(COMPARE EQUAL "${VCPKG_CRT_LINKAGE}" "static" STATIC_CRT)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        -DQUIC_TLS_LIB=schannel
        -DQUIC_BUILD_SHARED=ON
        -DQUIC_BUILD_TEST=OFF
        -DQUIC_BUILD_PERF=OFF
        -DQUIC_BUILD_TOOLS=OFF
        -DQUIC_SOURCE_LINK=OFF
        -DQUIC_EMBED_GIT_HASH=OFF
        -DQUIC_PDBALTPATH=OFF
        "-DQUIC_STATIC_LINK_CRT=${STATIC_CRT}"
        "-DQUIC_STATIC_LINK_PARTIAL_CRT=${STATIC_CRT}"
    MAYBE_UNUSED_VARIABLES
        QUIC_PDBALTPATH
)

vcpkg_cmake_install()
vcpkg_cmake_config_fixup(PACKAGE_NAME msquic CONFIG_PATH share/msquic)
vcpkg_copy_pdbs()

file(REMOVE_RECURSE
    "${CURRENT_PACKAGES_DIR}/debug/include"
    "${CURRENT_PACKAGES_DIR}/debug/share"
)

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE" "${SOURCE_PATH}/THIRD-PARTY-NOTICES")
