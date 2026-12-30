#include "paths.hpp"

#include <array>
#include <cctype>
#include <fstream>
#include <system_error>
#include <vector>

namespace msix::script::detail {
namespace fs = std::filesystem;

namespace {

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

bool reserved_device_name(std::string_view segment) {
    // The device name applies even with an extension ("nul.txt") and trailing spaces.
    const std::string_view stem = segment.substr(0, segment.find('.'));
    static constexpr std::array<std::string_view, 6> fixed = {"con", "prn", "aux", "nul", "conin$", "conout$"};
    for (auto n : fixed)
        if (iequals(stem, n)) return true;
    if (stem.size() == 4 && (iequals(stem.substr(0, 3), "com") || iequals(stem.substr(0, 3), "lpt")) &&
        stem[3] >= '0' && stem[3] <= '9')
        return true;
    // COM and LPT with superscript digits (UTF-8 encoded) are also device names.
    if (stem.size() == 5 && (iequals(stem.substr(0, 3), "com") || iequals(stem.substr(0, 3), "lpt")) &&
        static_cast<unsigned char>(stem[3]) == 0xC2)
        return true;
    return false;
}

/// Component-wise prefix test, case-insensitive (Windows paths).
bool is_inside(const fs::path& root, const fs::path& candidate) {
    auto r = root.begin();
    auto c = candidate.begin();
    for (; r != root.end(); ++r, ++c) {
        if (r->empty()) continue; // trailing separator of the root
        if (c == candidate.end()) return false;
        if (!iequals(utf8(*r), utf8(*c))) return false;
    }
    return true;
}

} // namespace

Status check_relative_path(std::string_view relative) {
    if (relative.empty()) return {ErrorCode::PathRejected, "empty path"};
    if (relative.size() > 260) return {ErrorCode::PathRejected, "path too long"};
    if (relative.front() == '/' || relative.front() == '\\') return {ErrorCode::PathRejected, "absolute path"};
    for (char ch : relative) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7F) return {ErrorCode::PathRejected, "control character in path"};
        if (ch == ':') return {ErrorCode::PathRejected, "':' is not allowed (drive letters, alternate streams)"};
        if (ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|')
            return {ErrorCode::PathRejected, "wildcard or reserved character in path"};
    }
    std::size_t segments = 0, start = 0;
    while (start <= relative.size()) {
        const auto end = relative.find_first_of("/\\", start);
        const std::string_view seg = relative.substr(start, end == std::string_view::npos ? relative.npos : end - start);
        if (seg.empty()) return {ErrorCode::PathRejected, "empty path segment"};
        if (seg == "." || seg == "..") return {ErrorCode::PathRejected, "'.' and '..' are not allowed"};
        if (seg.back() == '.' || seg.back() == ' ') return {ErrorCode::PathRejected, "segment ends with '.' or space"};
        if (reserved_device_name(seg)) return {ErrorCode::PathRejected, "reserved device name"};
        if (++segments > 32) return {ErrorCode::PathRejected, "too many path segments"};
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return {};
}

Result<fs::path> resolve_inside(const fs::path& root, std::string_view relative) {
    if (Status st = check_relative_path(relative); !st) return st;
    std::error_code ec;
    const fs::path canonical_root = fs::canonical(root, ec);
    if (ec) return Status{ErrorCode::IoError, "resource directory not accessible: " + utf8(root)};
    fs::path joined = canonical_root;
    std::size_t start = 0;
    while (true) {
        const auto end = relative.find_first_of("/\\", start);
        joined /= fs::path(std::u8string(reinterpret_cast<const char8_t*>(relative.data() + start),
                                         (end == std::string_view::npos ? relative.size() : end) - start));
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    // Resolve symbolic links and junctions in the existing part of the path, then check
    // that the result did not leave the resource directory.
    const fs::path resolved = fs::weakly_canonical(joined, ec);
    if (ec) return Status{ErrorCode::PathRejected, "path cannot be resolved"};
    if (!is_inside(canonical_root, resolved)) return Status{ErrorCode::PathRejected, "path escapes the resource directory"};
    return resolved;
}

Result<std::string> read_file_limited(const fs::path& file, std::size_t max_bytes) {
    std::error_code ec;
    const auto status = fs::status(file, ec);
    if (ec || !fs::exists(status)) return Status{ErrorCode::NotFound, "file not found: " + utf8(file.filename())};
    if (!fs::is_regular_file(status)) return Status{ErrorCode::PathRejected, "not a regular file"};
    const auto size = fs::file_size(file, ec);
    if (ec) return Status{ErrorCode::IoError, "cannot read file size"};
    if (size > max_bytes) return Status{ErrorCode::LimitExceeded, "file larger than " + std::to_string(max_bytes) + " bytes"};
    std::ifstream in(file, std::ios::binary);
    if (!in) return Status{ErrorCode::IoError, "cannot open file"};
    std::string data(static_cast<std::size_t>(size), '\0');
    in.read(data.data(), static_cast<std::streamsize>(size));
    if (in.gcount() != static_cast<std::streamsize>(size)) return Status{ErrorCode::IoError, "short read"};
    return data;
}

Result<std::string> read_inside(const fs::path& root, std::string_view relative, std::size_t max_bytes) {
    auto path = resolve_inside(root, relative);
    if (!path) return path.error();
    return read_file_limited(path.value(), max_bytes);
}

} // namespace msix::script::detail
