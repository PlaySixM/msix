// Persistent server state (state.toml): bans, allowlist, runtime role assignments. Internal.
#pragma once

#include "msix/server/server.hpp"

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace msix::server::detail {

struct PersistedState {
    std::vector<Ban> bans;
    std::vector<AllowlistEntry> allowlist;
    std::map<std::string, std::vector<std::string>> roles;  ///< identity -> runtime roles
};

/// A missing file is an empty state. Invalid entries are skipped and reported in `warnings`.
[[nodiscard]] Result<PersistedState> load_state(const std::filesystem::path& file, std::vector<std::string>* warnings);
/// Writes atomically: a temporary file in the same directory, flushed, then renamed over
/// the old one, so a crash leaves either the old or the new state.
[[nodiscard]] Status save_state(const std::filesystem::path& file, const PersistedState& state);
/// Writes `text` to `file` atomically (as save_state).
[[nodiscard]] Status write_file_atomic(const std::filesystem::path& file, std::string_view text);

} // namespace msix::server::detail
