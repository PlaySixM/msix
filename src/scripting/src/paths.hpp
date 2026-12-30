// Confinement of resource file access to the resource directory.
#pragma once

#include "msix/scripting/status.hpp"

#include <filesystem>
#include <string>
#include <string_view>

namespace msix::script::detail {

/// Lexical checks on a path supplied by a manifest or a script. Accepts only relative
/// paths of plain segments separated by '/' or '\\'. Rejects: empty paths, absolute,
/// drive-relative and UNC paths, "." and ".." segments, empty segments, ':' (drive
/// letters, NTFS alternate data streams), wildcard and control characters, segments
/// ending in '.' or ' ' (Windows silently strips them), and reserved device names
/// (CON, NUL, COM1, ...), with or without an extension. At most 32 segments, 260 bytes.
[[nodiscard]] Status check_relative_path(std::string_view relative);

/// check_relative_path(), then resolves `relative` under `root` and verifies that the
/// canonical result (symbolic links and junctions resolved) is still inside the
/// canonical root. Returns the canonical path. The file need not exist.
[[nodiscard]] Result<std::filesystem::path> resolve_inside(const std::filesystem::path& root, std::string_view relative);

/// resolve_inside(), then reads a regular file of at most `max_bytes`.
[[nodiscard]] Result<std::string> read_inside(const std::filesystem::path& root, std::string_view relative, std::size_t max_bytes);

/// UTF-8 text of a path. Never throws, unlike path::string() with non-ANSI names (audit S-M4).
[[nodiscard]] inline std::string utf8(const std::filesystem::path& p) {
    const std::u8string s = p.u8string();
    return std::string(reinterpret_cast<const char*>(s.data()), s.size());
}

/// Reads a whole file (manifest loading) with a size limit.
[[nodiscard]] Result<std::string> read_file_limited(const std::filesystem::path& file, std::size_t max_bytes);

} // namespace msix::script::detail
