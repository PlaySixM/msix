/* Compile-only check: the header in C17, included under a hostile #pragma pack(1).
 * The header's own #pragma pack(push, 8) must keep the golden layout. */
#pragma pack(push, 1)
#include "msix/runtime/msix_rt_abi.h"
#pragma pack(pop)

#include "abi_golden.h"

/* An includer's packing must also be restored after the header. */
#pragma pack(push, 1)
struct msix_rt_check_packed {
    char c;
    uint64_t v;
};
#pragma pack(pop)
MSIX_RT_STATIC_ASSERT(sizeof(struct msix_rt_check_packed) == 9, "includer packing restored");

int msix_rt_compile_c17_anchor(void) { return (int)MSIX_RT_ABI_VERSION_MINOR; }
