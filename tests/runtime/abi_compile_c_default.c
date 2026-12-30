/* Compile-only check: the header in MSVC's default C mode, which defines no
 * __STDC_VERSION__, so the pre-C11 MSIX_RT_STATIC_ASSERT fallback is exercised. */
#include "msix/runtime/msix_rt_abi.h"

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#error "this check must compile without C11 to exercise the fallback"
#endif

MSIX_RT_STATIC_ASSERT(sizeof(msix_rt_pose) == 40, "fallback assertion is usable by includers");

int msix_rt_compile_c_default_anchor(void) { return (int)MSIX_RT_ABI_VERSION_MAJOR; }
