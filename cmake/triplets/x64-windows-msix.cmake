# MSix triplet: static libraries linked against the dynamic MSVC CRT (/MD).
# MsQuic's vcpkg port only supports dynamic linkage, so it alone is built as a DLL.
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)

if(PORT STREQUAL "msquic")
    set(VCPKG_LIBRARY_LINKAGE dynamic)
endif()
