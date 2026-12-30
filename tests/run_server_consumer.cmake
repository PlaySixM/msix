# Installs the server and scripting components to a temporary prefix, builds the
# stand-alone examples/server_consumer against them and runs its demo.
# Also checks that neither the consumer nor msix_server.dll depends on the transport,
# and that msix_server.dll does not depend on the scripting framework either.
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

foreach(component server scripting)
    run(${CMAKE_COMMAND} --install "${MSIX_BUILD_DIR}" --config ${CONFIG} --component ${component} --prefix "${prefix}")
endforeach()
if(EXISTS "${prefix}/bin/msix_transport.dll" OR EXISTS "${prefix}/bin/msix_transportd.dll")
    message(FATAL_ERROR "the server component installed the transport")
endif()
run(${CMAKE_COMMAND} -S "${prefix}/share/msix/examples/server_consumer" -B "${build}" -G Ninja
    -DCMAKE_BUILD_TYPE=${CONFIG} "-DCMAKE_PREFIX_PATH=${prefix}"
    "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}" "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}")
run(${CMAKE_COMMAND} --build "${build}")

get_filename_component(compiler_dir "${CXX_COMPILER}" DIRECTORY)
find_program(DUMPBIN dumpbin HINTS "${compiler_dir}" REQUIRED)
execute_process(COMMAND "${DUMPBIN}" /nologo /dependents "${build}/msix_server_demo.exe" OUTPUT_VARIABLE deps)
string(TOLOWER "${deps}" deps)
if(deps MATCHES "msix_transport")
    message(FATAL_ERROR "the server consumer depends on the transport:\n${deps}")
endif()
if(NOT deps MATCHES "msix_server" OR NOT deps MATCHES "msix_scripting")
    message(FATAL_ERROR "the server consumer does not import msix_server and msix_scripting:\n${deps}")
endif()
file(GLOB server_dll "${prefix}/bin/msix_server*.dll")
if(NOT server_dll)
    message(FATAL_ERROR "msix_server DLL not installed in ${prefix}/bin")
endif()
execute_process(COMMAND "${DUMPBIN}" /nologo /dependents ${server_dll} OUTPUT_VARIABLE dll_deps)
string(TOLOWER "${dll_deps}" dll_deps)
if(dll_deps MATCHES "msix_transport|msix_scripting|lua|msquic|gamenetworkingsockets")
    message(FATAL_ERROR "msix_server depends on another MSix library or its dependencies:\n${dll_deps}")
endif()

run("${build}/msix_server_demo.exe" "${prefix}/share/msix/examples/server_consumer/config" "${prefix}/share/msix/examples/resources")
