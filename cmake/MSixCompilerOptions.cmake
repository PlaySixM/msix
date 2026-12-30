# Common warning and code-generation settings applied to MSix-owned targets.
add_library(msix_compiler_options INTERFACE)
add_library(msix::compiler_options ALIAS msix_compiler_options)

if(MSVC)
    target_compile_options(msix_compiler_options INTERFACE
        /W4 /permissive- /utf-8 /Zc:__cplusplus /Zc:preprocessor /EHsc
        /wd4324  # structure padded due to alignment specifier
        $<$<CONFIG:Release>:/O2 /Oi /Gy>)
    target_compile_definitions(msix_compiler_options INTERFACE
        WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
    target_link_options(msix_compiler_options INTERFACE $<$<CONFIG:Release>:/OPT:REF /OPT:ICF>)
else()
    # -Wno-missing-field-initializers: designated initializers that leave members at their
    # defaults are intended (MSVC has no such warning).
    target_compile_options(msix_compiler_options INTERFACE -Wall -Wextra -Wpedantic -Wno-missing-field-initializers)
endif()

option(MSIX_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)
if(MSIX_WARNINGS_AS_ERRORS)
    target_compile_options(msix_compiler_options INTERFACE $<IF:$<BOOL:${MSVC}>,/WX,-Werror>)
endif()
