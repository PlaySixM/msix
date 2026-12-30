# Example providers and the synthetic host application.

# C++ provider on the provider kit. The test build exposes msix.test.control; a release
# build of a real host must not (see msix_rt_abi_testing.h).
add_library(msix_rt_example_cpp_provider SHARED cpp_provider/cpp_provider.cpp)
target_link_libraries(msix_rt_example_cpp_provider PRIVATE msix::runtime_sdk)
target_compile_options(msix_rt_example_cpp_provider PRIVATE ${MSIX_RT_STRICT_CXX})
target_compile_definitions(msix_rt_example_cpp_provider PRIVATE MSIX_RT_EXAMPLE_TEST_CONTROL=1 MSIX_RT_ENABLE_TEST_CONTROL)

# Minimal provider in plain C (C11); the test build exposes its msix.test.control subset.
add_library(msix_rt_example_minimal_c_provider SHARED minimal_c_provider/minimal_c_provider.c)
set_target_properties(msix_rt_example_minimal_c_provider PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_link_libraries(msix_rt_example_minimal_c_provider PRIVATE msix::runtime_abi)
target_compile_options(msix_rt_example_minimal_c_provider PRIVATE ${MSIX_RT_STRICT_C})
target_compile_definitions(msix_rt_example_minimal_c_provider PRIVATE MINIMAL_PROVIDER_TEST_CONTROL=1)

# ---- SynthApp: synthetic host application with its own plugin interface ---------------------
# The application itself has no MSix dependency at all: it only knows synthapp_plugin.h.
add_executable(msix_rt_synthapp synthapp/synthapp.cpp)
target_compile_features(msix_rt_synthapp PRIVATE cxx_std_20)
target_compile_options(msix_rt_synthapp PRIVATE ${MSIX_RT_STRICT_CXX})

# The MSix provider for SynthApp, as a SynthApp plugin (provider kit + T1 bootstrap).
add_library(msix_rt_synthapp_provider SHARED synthapp/msix_provider_plugin.cpp)
target_include_directories(msix_rt_synthapp_provider PRIVATE synthapp)
target_link_libraries(msix_rt_synthapp_provider PRIVATE msix::runtime_sdk)
# Test builds of SynthApp only: compiles msix.test.control in (still requires the "test-control"
# plugin argument at run time). A shipped provider is built without this definition.
target_compile_definitions(msix_rt_synthapp_provider PRIVATE MSIX_RT_ENABLE_TEST_CONTROL)
target_compile_options(msix_rt_synthapp_provider PRIVATE ${MSIX_RT_STRICT_CXX})

# A consumer module for SynthApp's bootstrap: deterministic demo of every capability.
add_library(msix_rt_synthapp_demo_consumer SHARED synthapp/demo_consumer.cpp)
target_link_libraries(msix_rt_synthapp_demo_consumer PRIVATE msix::runtime_sdk)
target_compile_options(msix_rt_synthapp_demo_consumer PRIVATE ${MSIX_RT_STRICT_CXX})

# ---- Provider template (copy-and-fill; kept building and conformant) ----------------------
add_library(msix_rt_provider_template SHARED templates/provider_template.cpp)
target_link_libraries(msix_rt_provider_template PRIVATE msix::runtime_sdk)
target_compile_options(msix_rt_provider_template PRIVATE ${MSIX_RT_STRICT_CXX})
target_compile_definitions(msix_rt_provider_template PRIVATE MSIX_RT_ENABLE_TEST_CONTROL)

# ---- C003: synthetic UI-host peer (SIMULATED, not CEF) ---------------------------------------
# Self-contained (static CRT) so it runs from a folder only its AppContainer may read.
if(WIN32)
    add_executable(synthetic_ui_peer ui_peer/synthetic_ui_peer.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../../src/runtime/ui_bridge/src/protocol.cpp)
    target_include_directories(synthetic_ui_peer PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../src/runtime/ui_bridge/include)
    target_link_libraries(synthetic_ui_peer PRIVATE msix_runtime_abi)
    target_compile_features(synthetic_ui_peer PRIVATE cxx_std_20)
    target_compile_options(synthetic_ui_peer PRIVATE ${MSIX_RT_STRICT_CXX})
    target_compile_definitions(synthetic_ui_peer PRIVATE UNICODE _UNICODE)
    set_target_properties(synthetic_ui_peer PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# SynthApp UI consumer: the UI bridge inside SynthApp through the runtime ABI (T1).
if(WIN32)
    add_library(msix_rt_synthapp_ui_consumer SHARED synthapp/ui_consumer.cpp)
    target_link_libraries(msix_rt_synthapp_ui_consumer PRIVATE msix_runtime_ui_bridge)
    target_compile_options(msix_rt_synthapp_ui_consumer PRIVATE ${MSIX_RT_STRICT_CXX})
    add_dependencies(msix_rt_synthapp_ui_consumer synthetic_ui_peer)
endif()

# SynthApp gameplay-mapping consumer (C003 phase 4): A006 data -> msix.character / msix.world.places.
add_library(msix_rt_synthapp_mapping_consumer SHARED synthapp/mapping_consumer.cpp)
target_link_libraries(msix_rt_synthapp_mapping_consumer PRIVATE msix::runtime_sdk)
target_compile_options(msix_rt_synthapp_mapping_consumer PRIVATE ${MSIX_RT_STRICT_CXX})

# ---- C004: the real CEF UI host (msix_ui, pinned) --------------------------------
# A self-contained folder bin/<config>/ui_host: the host, msix_ui.dll, msix_ui_cef.dll, the CEF
# runtime and the first-party UI resources. Only this folder is granted to the UI host's
# AppContainer (the game's folders never are).
if(MSIX_RUNTIME_WITH_CEF_UI_HOST)
    add_executable(msix_cef_ui_host WIN32 cef_ui_host/cef_ui_host.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../../src/runtime/ui_bridge/src/protocol.cpp)
    target_include_directories(msix_cef_ui_host PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src/runtime/ui_bridge/include)
    target_link_libraries(msix_cef_ui_host PRIVATE msix::ui msix_runtime_abi)
    target_compile_features(msix_cef_ui_host PRIVATE cxx_std_20)
    target_compile_options(msix_cef_ui_host PRIVATE /W4 /permissive- /EHsc /utf-8)
    target_compile_definitions(msix_cef_ui_host PRIVATE UNICODE _UNICODE)
    set(_uihost_dir ${CMAKE_BINARY_DIR}/bin/$<CONFIG>/ui_host)
    set_target_properties(msix_cef_ui_host PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin/$<CONFIG>/ui_host)
    add_dependencies(msix_cef_ui_host msix_ui_cef)
    msix_ui_cef_copy_runtime(msix_cef_ui_host)
    set(_res ${MSIX_RT_MSIX_UI_STAGE}/examples/ui/resources)
    add_custom_command(TARGET msix_cef_ui_host POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:msix_ui> $<TARGET_FILE:msix_ui_cef> ${_uihost_dir}
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${_res}/character ${_uihost_dir}/ui/character
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${_res}/inventory ${_uihost_dir}/ui/inventory
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${_res}/bank ${_uihost_dir}/ui/bank
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${_res}/hud ${_uihost_dir}/ui/hud
        # C010: the rest of msix_ui's demonstration resources, unchanged; SixM treats every resource
        # it does not ship (dealership, property) as a community resource in its own UI host.
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${_res}/notifications ${_uihost_dir}/ui/notifications
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${_res}/dealership ${_uihost_dir}/ui/dealership
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${_res}/property ${_uihost_dir}/ui/property
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${MSIX_RT_MSIX_UI_STAGE}/examples/ui/demo_api.json ${_uihost_dir}/ui/demo_api.json
        VERBATIM)
endif()
# C004 demonstration consumer for SynthApp (real CEF UI hosts through the runtime ABI).
if(MSIX_RUNTIME_WITH_CEF_UI_HOST)
    add_library(msix_rt_synthapp_cef_demo SHARED synthapp/cef_demo.cpp)
    target_link_libraries(msix_rt_synthapp_cef_demo PRIVATE msix_runtime_ui_bridge)
    target_compile_options(msix_rt_synthapp_cef_demo PRIVATE ${MSIX_RT_STRICT_CXX})
    add_dependencies(msix_rt_synthapp_cef_demo msix_cef_ui_host msix_rt_synthapp msix_rt_synthapp_provider)
endif()
