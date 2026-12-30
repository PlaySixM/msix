// Library version and ABI tag.
#include "msix/gameplay/export.hpp"

namespace msix::gameplay {
ApiVersion library_version() noexcept {
    return {MSIX_GAMEPLAY_VERSION_MAJOR, MSIX_GAMEPLAY_VERSION_MINOR, MSIX_GAMEPLAY_VERSION_PATCH};
}
} // namespace msix::gameplay

static_assert(MSIX_GAMEPLAY_VERSION_MAJOR == 0 && MSIX_GAMEPLAY_VERSION_MINOR == 5,
              "rename the DLL ABI tag msix_gameplay_abi_0_5 (export.hpp) for a new ABI version");
extern "C" int msix_gameplay_abi_0_5() noexcept { return MSIX_GAMEPLAY_VERSION_PATCH; }
