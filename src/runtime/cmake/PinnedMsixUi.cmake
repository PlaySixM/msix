# msix_ui (with its CEF backend), built inside this build tree. Its sources are only read; nothing is written there.
# Name one of:
#   MSIX_RT_MSIX_UI_SOURCE   a folder with msix_ui's sources (src/ui and examples/ui: the launcher-ui tree), used as it is
#   MSIX_RT_MSIX_UI_REPO     a git repository, with MSIX_RT_MSIX_UI_COMMIT the commit taken out of it (git archive)
# and
#   MSIX_RT_MSIX_UI_CACHE    where the pinned CEF and WebView2 archives are, or are downloaded to; their SHA-256 values
#                            are checked by msix_ui's own CMake (CefSdk.cmake, WebView2Sdk.cmake)
include("${MSIX_RUNTIME_ROOT}/official/settings.cmake" OPTIONAL)
set(MSIX_RT_MSIX_UI_SOURCE "" CACHE PATH "Folder with msix_ui's sources (launcher-ui tree)")
set(MSIX_RT_MSIX_UI_REPO "" CACHE PATH "Git repository with msix_ui (read-only)")
set(MSIX_RT_MSIX_UI_COMMIT "" CACHE STRING "Pinned commit of MSIX_RT_MSIX_UI_REPO")
set(MSIX_RT_MSIX_UI_CACHE "${CMAKE_BINARY_DIR}/_downloads" CACHE PATH "Pinned CEF/WebView2 archives")

set(_stage "${CMAKE_BINARY_DIR}/_msix_ui")
set(_stamp "${_stage}/.commit")
set(_have "")
if(EXISTS "${_stamp}")
    file(READ "${_stamp}" _have)
endif()
if(MSIX_RT_MSIX_UI_SOURCE)
    foreach(_part src/ui examples/ui/resources)
        if(NOT IS_DIRECTORY "${MSIX_RT_MSIX_UI_SOURCE}/${_part}")
            message(FATAL_ERROR "MSIX_RT_MSIX_UI_SOURCE: ${MSIX_RT_MSIX_UI_SOURCE} has no ${_part}")
        endif()
        file(COPY "${MSIX_RT_MSIX_UI_SOURCE}/${_part}/" DESTINATION "${_stage}/${_part}")
    endforeach()
    file(COPY "${MSIX_RT_MSIX_UI_SOURCE}/examples/ui/demo_api.json" DESTINATION "${_stage}/examples/ui")
elseif(NOT MSIX_RT_MSIX_UI_REPO OR NOT MSIX_RT_MSIX_UI_COMMIT)
    message(FATAL_ERROR "MSIX_RUNTIME_WITH_CEF_UI_HOST needs msix_ui: set MSIX_RT_MSIX_UI_SOURCE to the launcher-ui tree")
elseif(NOT _have STREQUAL MSIX_RT_MSIX_UI_COMMIT)
    find_package(Git REQUIRED)
    file(REMOVE_RECURSE "${_stage}")
    file(MAKE_DIRECTORY "${_stage}")
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" -C "${MSIX_RT_MSIX_UI_REPO}" archive --format=tar
                -o "${_stage}/msix_ui.tar" "${MSIX_RT_MSIX_UI_COMMIT}"
                src/ui examples/ui/resources examples/ui/demo_api.json
        RESULT_VARIABLE _rc)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "msix_ui: git archive of ${MSIX_RT_MSIX_UI_COMMIT} failed in ${MSIX_RT_MSIX_UI_REPO}")
    endif()
    file(ARCHIVE_EXTRACT INPUT "${_stage}/msix_ui.tar" DESTINATION "${_stage}")
    file(REMOVE "${_stage}/msix_ui.tar")
    file(WRITE "${_stamp}" "${MSIX_RT_MSIX_UI_COMMIT}")
endif()

# msix_ui options: the library and its CEF backend only.
set(MSIX_UI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(MSIX_UI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(MSIX_UI_BUILD_BENCH OFF CACHE BOOL "" FORCE)
set(MSIX_UI_WITH_CEF ON CACHE BOOL "" FORCE)
set(MSIX_UI_DOWNLOAD_CACHE "${MSIX_RT_MSIX_UI_CACHE}" CACHE PATH "" FORCE)
add_subdirectory("${_stage}/src/ui" "${CMAKE_BINARY_DIR}/msix_ui")

set(MSIX_RT_MSIX_UI_STAGE "${_stage}")

# msix_ui_cef_copy_runtime() reads these at call time in the CALLER's scope; take them from the
# msix_ui directory (read only).
foreach(_v CEF_ROOT CEF_BINARY_FILES MSIX_UI_CEF_RUNTIME_DIR MSIX_UI_CEF_RESOURCE_DIR)
    get_directory_property(_val DIRECTORY "${_stage}/src/ui" DEFINITION ${_v})
    set(${_v} "${_val}")
endforeach()
