foreach(name echo_server echo_client)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE msix::compiler_options msix::transport)
    if(MSIX_TRANSPORT_RUNTIME_DLLS)
        add_custom_command(TARGET ${name} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${MSIX_TRANSPORT_RUNTIME_DLLS} $<TARGET_FILE_DIR:${name}>)
    endif()
endforeach()
