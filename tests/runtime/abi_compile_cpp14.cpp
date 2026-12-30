// Compile-only check: the header in C++14 (no noexcept in function types) under a hostile
// #pragma pack(1), with the golden layout.
#pragma pack(push, 1)
#include "msix/runtime/msix_rt_abi.h"
#pragma pack(pop)

#include "abi_golden.h"

#include <type_traits>

static_assert(std::is_standard_layout<msix_rt_provider>::value, "standard layout");

// Below C++17 a throwing function still converts (noexcept is not part of the type).
static uint64_t MSIX_RT_CALL msix_rt_check_now(void*) { return 0; }
int msix_rt_compile_cpp14_anchor() {
    msix_rt_provider p{};
    p.now_us = &msix_rt_check_now;
    return p.now_us != nullptr ? 0 : 1;
}
