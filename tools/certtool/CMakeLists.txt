add_executable(msix_certtool main.cpp)
target_link_libraries(msix_certtool PRIVATE msix::compiler_options msix::transport)
install(TARGETS msix_certtool RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
if(MSIX_TRANSPORT_RUNTIME_DLLS)
    add_custom_command(TARGET msix_certtool POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${MSIX_TRANSPORT_RUNTIME_DLLS} $<TARGET_FILE_DIR:msix_certtool>)
endif()
