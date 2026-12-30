# Installs MSix to a temporary prefix, then configures, builds and runs the stand-alone
# examples/external_consumer project against that installation only.
# Inputs: MSIX_BUILD_DIR, CONFIG, SOURCE_DIR, WORK_DIR, MAKE_PROGRAM, CXX_COMPILER
set(prefix "${WORK_DIR}/prefix")
set(build "${WORK_DIR}/build")
file(REMOVE_RECURSE "${WORK_DIR}")

function(run)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "command failed (${rc}): ${ARGN}\n${out}\n${err}")
    endif()
    message("${out}")
endfunction()

run(${CMAKE_COMMAND} --install "${MSIX_BUILD_DIR}" --config ${CONFIG} --prefix "${prefix}")
run(${CMAKE_COMMAND} -S "${SOURCE_DIR}" -B "${build}" -G Ninja
    -DCMAKE_BUILD_TYPE=${CONFIG} "-DCMAKE_PREFIX_PATH=${prefix}"
    "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}" "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}")
run(${CMAKE_COMMAND} --build "${build}")
run("${build}/msix_reference.exe" demo)

# 0.3.1 (audit A-M12): Debug and Release must not share a prefix (they install
# bin/msquic.dll under the same name). Simulate the other configuration's install.
if(CONFIG STREQUAL "Debug")
    set(other "${prefix}/lib/cmake/msix/msixTargets-release.cmake")
else()
    set(other "${prefix}/lib/cmake/msix/msixTargets-debug.cmake")
endif()
file(WRITE "${other}" "# simulated install of the other configuration\n")
execute_process(COMMAND ${CMAKE_COMMAND} --install "${MSIX_BUILD_DIR}" --config ${CONFIG} --prefix "${prefix}"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(rc EQUAL 0)
    message(FATAL_ERROR "installing ${CONFIG} over another configuration's prefix succeeded")
endif()
execute_process(COMMAND ${CMAKE_COMMAND} -S "${SOURCE_DIR}" -B "${WORK_DIR}/build-mixed" -G Ninja
                -DCMAKE_BUILD_TYPE=${CONFIG} "-DCMAKE_PREFIX_PATH=${prefix}"
                "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}" "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
string(FIND "${out}${err}" "both Debug and Release" found)
if(rc EQUAL 0 OR found EQUAL -1)
    message(FATAL_ERROR "find_package accepted a prefix holding Debug and Release installs:\n${out}\n${err}")
endif()
file(REMOVE "${other}")
message("mixed Debug/Release prefix refused at install and configure time")

# Re-audit R-M4: the reverse direction. Code using the Release C runtime against a Debug
# install fails to compile with a clear message (0.3.0 would link /MD code to the /MDd DLL).
if(CONFIG STREQUAL "Debug")
    run(${CMAKE_COMMAND} -S "${SOURCE_DIR}" -B "${WORK_DIR}/build-release-on-debug" -G Ninja
        -DCMAKE_BUILD_TYPE=Release "-DCMAKE_PREFIX_PATH=${prefix}"
        "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}" "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}")
    execute_process(COMMAND ${CMAKE_COMMAND} --build "${WORK_DIR}/build-release-on-debug"
                    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    string(FIND "${out}${err}" "contains Debug binaries" found)
    if(rc EQUAL 0 OR found EQUAL -1)
        message(FATAL_ERROR "a Release build against the Debug install was not refused:\n${out}\n${err}")
    endif()
    message("Release build against the Debug install refused at compile time")
endif()
