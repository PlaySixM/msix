# Reference host for the gameplay resources; also run as the test gameplay.reference_resources.
add_executable(msix_gameplay_demo main.cpp)
target_link_libraries(msix_gameplay_demo PRIVATE msix::compiler_options msix::gameplay msix::scripting)
