// MUST NOT COMPILE (C++17+): a C++ implementation that may throw cannot be stored in an
// ABI function pointer (spec §9). CTest runs this build and expects error C2440.
#include "msix/runtime/msix_rt_abi.h"

static uint64_t MSIX_RT_CALL throwing_now(void*) { return 0; } // not noexcept

int main() {
    msix_rt_provider p{};
    p.now_us = &throwing_now;
    return p.now_us != nullptr ? 0 : 1;
}
