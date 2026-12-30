# Builds the versioned ZIP package with CPack, unpacks it into an empty directory and
# builds + runs the reference application against the unpacked package only.
# Inputs: MSIX_BUILD_DIR, WORK_DIR, CPACK, MAKE_PROGRAM, CXX_COMPILER, VERSION
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}/unpacked")

function(run)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "command failed (${rc}): ${ARGN}\n${out}\n${err}")
    endif()
    message("${out}")
endfunction()

run("${CPACK}" -C Release --config "${MSIX_BUILD_DIR}/CPackConfig.cmake" -B "${WORK_DIR}/dist")
set(zip "${WORK_DIR}/dist/msix-transport-${VERSION}-windows-x64.zip")
if(NOT EXISTS "${zip}")
    message(FATAL_ERROR "package not produced: ${zip}")
endif()
file(SHA256 "${zip}" hash)
file(SIZE "${zip}" size)
message("package ${zip}\n  size ${size} bytes\n  sha256 ${hash}")
execute_process(COMMAND ${CMAKE_COMMAND} -E tar xf "${zip}" WORKING_DIRECTORY "${WORK_DIR}/unpacked" RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "cannot unpack ${zip}")
endif()
set(root "${WORK_DIR}/unpacked/msix-transport-${VERSION}-windows-x64")
foreach(f bin/msix_transport.dll bin/msquic.dll bin/msix_certtool.exe lib/msix_transport.lib
          lib/cmake/msix/msixConfig.cmake include/msix/transport/msix_transport.hpp README.md
          share/msix/licenses/msquic.txt share/msix/examples/reference/CMakeLists.txt)
    if(NOT EXISTS "${root}/${f}")
        message(FATAL_ERROR "package is missing ${f}")
    endif()
endforeach()
run(${CMAKE_COMMAND} -S "${root}/share/msix/examples/reference" -B "${WORK_DIR}/build" -G Ninja
    -DCMAKE_BUILD_TYPE=Release "-DCMAKE_PREFIX_PATH=${root}"
    "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}" "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}")
run(${CMAKE_COMMAND} --build "${WORK_DIR}/build")
run("${WORK_DIR}/build/msix_reference.exe" demo)

# 0.3.1 (audit A-H4): the DLL exports its ABI tag and the consumer imports it, so Windows
# refuses to start the program next to a DLL of another 0.x minor version.
get_filename_component(compiler_dir "${CXX_COMPILER}" DIRECTORY)
find_program(DUMPBIN dumpbin HINTS "${compiler_dir}" REQUIRED)
execute_process(COMMAND "${DUMPBIN}" /nologo /exports "${root}/bin/msix_transport.dll" OUTPUT_VARIABLE exports)
string(FIND "${exports}" "msix_transport_abi_0_3" found)
if(found EQUAL -1)
    message(FATAL_ERROR "msix_transport.dll does not export the ABI tag msix_transport_abi_0_3")
endif()
execute_process(COMMAND "${DUMPBIN}" /nologo /imports "${WORK_DIR}/build/msix_reference.exe" OUTPUT_VARIABLE imports)
string(FIND "${imports}" "msix_transport_abi_0_3" found)
if(found EQUAL -1)
    message(FATAL_ERROR "msix_reference.exe does not import the ABI tag: a mismatched DLL would load")
endif()
message("ABI tag exported by the DLL and imported by the consumer")

# 0.3.1 (audit A-L20): a Debug configuration of a multi-config generator against the
# Release-only package fails to compile with a clear message (0.3.0 built it, then it
# aborted at startup). Built only to the compile step that fails; nothing runs.
run(${CMAKE_COMMAND} -S "${root}/share/msix/examples/reference" -B "${WORK_DIR}/build-multi" -G "Ninja Multi-Config"
    "-DCMAKE_PREFIX_PATH=${root}" "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}" "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}")
execute_process(COMMAND ${CMAKE_COMMAND} --build "${WORK_DIR}/build-multi" --config Debug
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(rc EQUAL 0)
    message(FATAL_ERROR "a Debug build against the Release-only package compiled")
endif()
string(FIND "${out}${err}" "This MSix package contains Release binaries" found)
if(found EQUAL -1)
    message(FATAL_ERROR "Debug build failed, but without the package's explanation:\n${out}\n${err}")
endif()
message("Debug configuration refused with a clear #error")
# Single-config Debug (lower-case build type too) is refused the same way: the check
# keys on the C runtime (_DEBUG), not on the configuration name (re-audit R-M4).
run(${CMAKE_COMMAND} -S "${root}/share/msix/examples/reference" -B "${WORK_DIR}/build-debug"
    -G Ninja -DCMAKE_BUILD_TYPE=debug "-DCMAKE_PREFIX_PATH=${root}" "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}"
    "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}")
execute_process(COMMAND ${CMAKE_COMMAND} --build "${WORK_DIR}/build-debug" RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
string(FIND "${out}${err}" "This MSix package contains Release binaries" found)
if(rc EQUAL 0 OR found EQUAL -1)
    message(FATAL_ERROR "single-config debug build was not refused with the package's explanation:
${out}
${err}")
endif()
message("single-config debug refused at compile time")

# Assignment 004: the scripting framework installs as its own component and must not
# change the transport ZIP.
file(GLOB_RECURSE scripting_files "${root}/*scripting*" "${root}/share/msix/licenses/lua.txt")
if(scripting_files)
    message(FATAL_ERROR "the transport package contains scripting files: ${scripting_files}")
endif()
message("transport package contains no scripting files")
# Assignment 005: nor the server management framework.
file(GLOB_RECURSE server_files "${root}/*msix_server*" "${root}/include/msix/server/*" "${root}/share/msix/examples/server_consumer/*"
     "${root}/share/msix/doc/MANAGEMENT_API.md")
if(server_files)
    message(FATAL_ERROR "the transport package contains server management files: ${server_files}")
endif()
message("transport package contains no server management files")
