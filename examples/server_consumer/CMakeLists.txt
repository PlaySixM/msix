# Stand-alone consumer of the installed MSix server management framework, connected to
# the installed MSix scripting framework. It does not use the transport.
cmake_minimum_required(VERSION 3.25)
project(msix_server_consumer CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(msix_server 0.1 CONFIG REQUIRED)
find_package(msix_scripting 0.2 CONFIG REQUIRED)

add_executable(msix_server_demo main.cpp)
target_link_libraries(msix_server_demo PRIVATE msix::server msix::scripting ws2_32)
msix_server_copy_runtime_dlls(msix_server_demo)
msix_scripting_copy_runtime_dlls(msix_server_demo)
