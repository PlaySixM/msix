# Stand-alone consumer of the installed MSix scripting framework: an "authoritative
# server" skeleton with a synthetic player provider. It does not use the transport.
cmake_minimum_required(VERSION 3.25)
project(msix_scripting_consumer CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(msix_scripting 0.2 CONFIG REQUIRED)

add_executable(msix_scripting_demo main.cpp)
target_link_libraries(msix_scripting_demo PRIVATE msix::scripting)
msix_scripting_copy_runtime_dlls(msix_scripting_demo)
