add_library(msix_bench_common STATIC common.cpp)
target_include_directories(msix_bench_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(msix_bench_common PRIVATE msix::compiler_options PUBLIC psapi)

add_executable(msix_bench
    main.cpp server.cpp client.cpp rawudp.cpp netsim_role.cpp runner.cpp)
target_link_libraries(msix_bench PRIVATE msix::compiler_options msix::transport_static msix::netsim msix_bench_common ws2_32)

add_executable(msix_netsim ${PROJECT_SOURCE_DIR}/tools/netsim/main.cpp netsim_role.cpp)
target_link_libraries(msix_netsim PRIVATE msix::compiler_options msix::netsim msix_bench_common)

if(MSIX_TRANSPORT_RUNTIME_DLLS)
    add_custom_command(TARGET msix_bench POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${MSIX_TRANSPORT_RUNTIME_DLLS} $<TARGET_FILE_DIR:msix_bench>)
endif()

if(MSIX_BUILD_SCRIPTING)
    # Scripting framework costs (Assignment 004); independent of the transport.
    add_executable(msix_scripting_bench scripting_bench.cpp)
    target_link_libraries(msix_scripting_bench PRIVATE msix::compiler_options msix::scripting_static)
endif()

if(MSIX_BUILD_SCRIPTING AND MSIX_BUILD_GAMEPLAY)
    # Gameplay services and session lifecycle with synthetic players (Assignment 007).
    add_executable(msix_gameplay_bench gameplay_bench.cpp)
    target_link_libraries(msix_gameplay_bench PRIVATE msix::compiler_options msix::gameplay_static)
endif()
