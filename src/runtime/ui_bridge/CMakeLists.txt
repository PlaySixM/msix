# Application-side UI bridge (C003): isolated UI-host launch, UI IPC 1.0 client, shared-texture
# ring consumer. Static library; Windows only (D3D11, Win32 process isolation).
add_library(msix_runtime_ui_bridge STATIC
    src/sandbox.cpp
    src/protocol.cpp
    src/bridge.cpp
    src/overlay.cpp)
add_library(msix::runtime_ui_bridge ALIAS msix_runtime_ui_bridge)
target_include_directories(msix_runtime_ui_bridge PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(msix_runtime_ui_bridge PUBLIC msix_runtime_sdk)
target_compile_options(msix_runtime_ui_bridge PRIVATE ${MSIX_RT_STRICT_CXX})
target_compile_definitions(msix_runtime_ui_bridge PUBLIC UNICODE _UNICODE)
