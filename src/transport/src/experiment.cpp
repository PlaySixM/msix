#include "experiment.hpp"

#include <mutex>

namespace msix::net::detail {
namespace {
std::mutex g_mutex;
ExperimentOverrides g_overrides;
} // namespace

void set_experiment_overrides(const ExperimentOverrides& o) noexcept {
    std::lock_guard lock(g_mutex);
    g_overrides = o;
}

ExperimentOverrides experiment_overrides() noexcept {
    std::lock_guard lock(g_mutex);
    return g_overrides;
}

} // namespace msix::net::detail
