# Installs only the scripting component to a temporary prefix, builds the stand-alone
# examples/scripting_consumer against it and runs its demo with the example resources.
# Also checks that the consumer does not depend on the network transport.
# Inputs: MSIX_BUILD_DIR, CONFIG, WORK_DIR, MAKE_PROGRAM, CXX_COMPILER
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

run(${CMAKE_COMMAND} --install "${MSIX_BUILD_DIR}" --config ${CONFIG} --component scripting --prefix "${prefix}")
if(EXISTS "${prefix}/bin/msix_transport.dll" OR EXISTS "${prefix}/bin/msix_transportd.dll")
    message(FATAL_ERROR "the scripting component installed the transport")
endif()
run(${CMAKE_COMMAND} -S "${prefix}/share/msix/examples/scripting_consumer" -B "${build}" -G Ninja
    -DCMAKE_BUILD_TYPE=${CONFIG} "-DCMAKE_PREFIX_PATH=${prefix}"
    "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}" "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}")
run(${CMAKE_COMMAND} --build "${build}")

get_filename_component(compiler_dir "${CXX_COMPILER}" DIRECTORY)
find_program(DUMPBIN dumpbin HINTS "${compiler_dir}" REQUIRED)
execute_process(COMMAND "${DUMPBIN}" /nologo /dependents "${build}/msix_scripting_demo.exe" OUTPUT_VARIABLE deps)
string(TOLOWER "${deps}" deps)
if(deps MATCHES "msix_transport")
    message(FATAL_ERROR "the scripting consumer depends on the transport:\n${deps}")
endif()
if(NOT deps MATCHES "msix_scripting")
    message(FATAL_ERROR "the scripting consumer does not import msix_scripting:\n${deps}")
endif()
# The scripting DLL itself must not pull in the transport or its dependencies either.
file(GLOB scripting_dll "${prefix}/bin/msix_scripting*.dll")
if(NOT scripting_dll)
    message(FATAL_ERROR "msix_scripting DLL not installed in ${prefix}/bin")
endif()
execute_process(COMMAND "${DUMPBIN}" /nologo /dependents ${scripting_dll} OUTPUT_VARIABLE dll_deps)
string(TOLOWER "${dll_deps}" dll_deps)
if(dll_deps MATCHES "msix_transport|msquic|gamenetworkingsockets|ws2_32")
    message(FATAL_ERROR "msix_scripting depends on the network stack:\n${dll_deps}")
endif()

run("${build}/msix_scripting_demo.exe" "${prefix}/share/msix/examples/resources")
