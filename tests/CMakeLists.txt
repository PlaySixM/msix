# Test executables register every test case with CTest individually: after each
# build, the executable is asked for its test list (--list) and the generated
# add_test() calls are included by ctest for the matching configuration.

function(msix_add_test_executable target prefix timeout)
    add_executable(${target} ${ARGN} test_main.cpp)
    target_link_libraries(${target} PRIVATE msix::compiler_options)
    if(TARGET msix::transport_static)
        target_link_libraries(${target} PRIVATE msix::transport_static)
        target_compile_definitions(${target} PRIVATE MSIX_TEST_HAS_TRANSPORT=1)
    endif()
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    if(MSIX_TRANSPORT_RUNTIME_DLLS)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${MSIX_TRANSPORT_RUNTIME_DLLS} $<TARGET_FILE_DIR:${target}>)
    endif()
    set(list_file "${CMAKE_CURRENT_BINARY_DIR}/${target}_tests_$<CONFIG>.cmake")
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -D EXE=$<TARGET_FILE:${target}> -D OUT=${list_file} -D PREFIX=${prefix}
                -D TIMEOUT=${timeout} -P ${CMAKE_CURRENT_SOURCE_DIR}/discover_tests.cmake
        VERBATIM)
    set(include_file "${CMAKE_CURRENT_BINARY_DIR}/${target}_include.cmake")
    file(WRITE ${include_file}
        "if(EXISTS \"${CMAKE_CURRENT_BINARY_DIR}/${target}_tests_\${CTEST_CONFIGURATION_TYPE}.cmake\")\n"
        "  include(\"${CMAKE_CURRENT_BINARY_DIR}/${target}_tests_\${CTEST_CONFIGURATION_TYPE}.cmake\")\n"
        "else()\n"
        "  add_test(${target}_NOT_BUILT ${target}_NOT_BUILT)\n"
        "endif()\n")
    set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES ${include_file})
endfunction()

if(MSIX_BUILD_TRANSPORT)
msix_add_test_executable(msix_unit_tests unit 60
    unit_wire_tests.cpp unit_session_tests.cpp unit_security_tests.cpp)
target_include_directories(msix_unit_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/transport/src)

msix_add_test_executable(msix_integration_tests integration 120
    integration_backend_tests.cpp integration_security_tests.cpp)
target_include_directories(msix_integration_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/transport/src)
target_link_libraries(msix_integration_tests PRIVATE msix::netsim ws2_32)

if(MSIX_BUILD_EXAMPLES)
    msix_add_test_executable(msix_process_tests process 120 process_tests.cpp)
    add_dependencies(msix_process_tests echo_server echo_client)
endif()

if(MSIX_BUILD_BENCH)
    # End-to-end benchmark smoke run: server, network simulator and client simulator
    # as three processes per backend; fails if any scenario is invalid.
    add_test(NAME bench.smoke
        COMMAND msix_bench run --preset smoke --check --base-port 34000
                --out ${CMAKE_CURRENT_BINARY_DIR}/bench_smoke_$<CONFIG>)
    set_tests_properties(bench.smoke PROPERTIES TIMEOUT 300 LABELS bench RUN_SERIAL TRUE)
endif()

# An independent application consumes the *installed* package (no vcpkg, no source tree).
add_test(NAME consumer.install_build_run
    COMMAND ${CMAKE_COMMAND}
        -D MSIX_BUILD_DIR=${PROJECT_BINARY_DIR}
        -D CONFIG=$<CONFIG>
        -D SOURCE_DIR=${PROJECT_SOURCE_DIR}/examples/external_consumer
        -D WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/external_consumer_$<CONFIG>
        -D MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}
        -D CXX_COMPILER=${CMAKE_CXX_COMPILER}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/run_external_consumer.cmake)
set_tests_properties(consumer.install_build_run PROPERTIES TIMEOUT 300 LABELS consumer RUN_SERIAL TRUE)

if(MSIX_BUILD_TOOLS)
    add_test(NAME tools.certtool_workflow
        COMMAND ${CMAKE_COMMAND} -D TOOL=$<TARGET_FILE:msix_certtool>
                -D WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/certtool_$<CONFIG>
                -P ${CMAKE_CURRENT_SOURCE_DIR}/run_certtool.cmake)
    set_tests_properties(tools.certtool_workflow PROPERTIES TIMEOUT 120 LABELS tools)
endif()

# The versioned Release ZIP is self-sufficient: an independent project builds and runs
# the reference application from the unpacked archive alone.
get_filename_component(MSIX_CMAKE_BIN_DIR "${CMAKE_COMMAND}" DIRECTORY)
add_test(NAME package.release_zip_consumer
    COMMAND ${CMAKE_COMMAND}
        -D MSIX_BUILD_DIR=${PROJECT_BINARY_DIR}
        -D WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/package_consumer
        -D CPACK=${MSIX_CMAKE_BIN_DIR}/cpack.exe
        -D VERSION=${PROJECT_VERSION}
        -D MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}
        -D CXX_COMPILER=${CMAKE_CXX_COMPILER}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/run_package_consumer.cmake
    CONFIGURATIONS Release)
set_tests_properties(package.release_zip_consumer PROPERTIES TIMEOUT 600 LABELS package RUN_SERIAL TRUE)
endif() # MSIX_BUILD_TRANSPORT

if(MSIX_BUILD_SCRIPTING)
    # Scripting and resource framework (Assignment 004). It does not use the transport;
    # the shared helper links msix::transport_static as well, which is unused here.
    msix_add_test_executable(msix_scripting_tests scripting 120 scripting_tests.cpp)
    target_link_libraries(msix_scripting_tests PRIVATE msix::scripting_static)
    target_include_directories(msix_scripting_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/scripting/src)
endif()

if(MSIX_BUILD_SCRIPTING AND WIN32) # the check uses dumpbin
    # An independent application consumes the installed scripting component only.
    add_test(NAME consumer.scripting_install_build_run
        COMMAND ${CMAKE_COMMAND}
            -D MSIX_BUILD_DIR=${PROJECT_BINARY_DIR}
            -D CONFIG=$<CONFIG>
            -D WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/scripting_consumer_$<CONFIG>
            -D MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}
            -D CXX_COMPILER=${CMAKE_CXX_COMPILER}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_scripting_consumer.cmake)
    set_tests_properties(consumer.scripting_install_build_run PROPERTIES TIMEOUT 300 LABELS "consumer;scripting" RUN_SERIAL TRUE)
endif()

if(MSIX_BUILD_SERVER AND MSIX_BUILD_SCRIPTING)
    # Server management framework (Assignment 005). Links scripting and the transport only
    # to test the header-only adapters; msix_server itself depends on neither.
    msix_add_test_executable(msix_server_tests server 180 server_tests.cpp)
    target_link_libraries(msix_server_tests PRIVATE msix::server_static msix::scripting_static)
endif()

if(MSIX_BUILD_SERVER AND MSIX_BUILD_SCRIPTING AND WIN32) # the check uses dumpbin
    # An independent application consumes the installed server and scripting components.
    add_test(NAME consumer.server_install_build_run
        COMMAND ${CMAKE_COMMAND}
            -D MSIX_BUILD_DIR=${PROJECT_BINARY_DIR}
            -D CONFIG=$<CONFIG>
            -D WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/server_consumer_$<CONFIG>
            -D MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}
            -D CXX_COMPILER=${CMAKE_CXX_COMPILER}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_server_consumer.cmake)
    set_tests_properties(consumer.server_install_build_run PROPERTIES TIMEOUT 300 LABELS "consumer;server" RUN_SERIAL TRUE)
endif()

if(MSIX_BUILD_GAMEPLAY AND MSIX_BUILD_SCRIPTING)
    # Gameplay services and persistence (Assignment A006).
    msix_add_test_executable(msix_gameplay_tests gameplay 240 gameplay_tests.cpp)
    target_link_libraries(msix_gameplay_tests PRIVATE msix::gameplay_static msix::server_static)
    target_compile_definitions(msix_gameplay_tests PRIVATE MSIX_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    # Gameplay capability services: vitals, world state, vehicles (C009).
    msix_add_test_executable(msix_capability_tests capability 240 capability_tests.cpp)
    target_link_libraries(msix_capability_tests PRIVATE msix::gameplay_static)
    target_compile_definitions(msix_capability_tests PRIVATE MSIX_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    # Character appearance schema 2: catalogue, previews, outfits, restrictions (C011).
    msix_add_test_executable(msix_appearance_tests appearance 240 appearance_tests.cpp)
    target_link_libraries(msix_appearance_tests PRIVATE msix::gameplay_static)
    target_include_directories(msix_appearance_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/gameplay/src")
    target_compile_definitions(msix_appearance_tests PRIVATE MSIX_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
endif()

if(MSIX_BUILD_GAMEPLAY AND MSIX_BUILD_SCRIPTING AND MSIX_BUILD_EXAMPLES)
    # The five reference resources driven by the reference host, across a restart.
    add_test(NAME gameplay.reference_resources
        COMMAND msix_gameplay_demo ${PROJECT_SOURCE_DIR}/examples/gameplay/resources
                ${CMAKE_CURRENT_BINARY_DIR}/gameplay_demo_$<CONFIG>.db)
    set_tests_properties(gameplay.reference_resources PROPERTIES TIMEOUT 120 LABELS gameplay)
endif()
