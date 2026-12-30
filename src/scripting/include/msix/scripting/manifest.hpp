// Resource manifests (resource.toml) and semantic versions. Format: docs/RESOURCE_MANIFEST.md.
#pragma once

#include "msix/scripting/export.hpp"
#include "msix/scripting/status.hpp"
#include "msix/scripting/value.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace msix::script {

/// Semantic version MAJOR.MINOR.PATCH[-PRERELEASE] (build metadata "+..." is accepted
/// and ignored). Comparison follows semver 2.0 precedence.
struct Version {
    std::uint32_t major = 0, minor = 0, patch = 0;
    std::string prerelease;

    [[nodiscard]] MSIX_SCRIPTING_API static Result<Version> parse(std::string_view text);
    [[nodiscard]] MSIX_SCRIPTING_API std::string to_string() const;
    [[nodiscard]] MSIX_SCRIPTING_API int compare(const Version& other) const noexcept; ///< <0, 0, >0
    friend bool operator==(const Version& a, const Version& b) { return a.compare(b) == 0; }
    friend bool operator<(const Version& a, const Version& b) { return a.compare(b) < 0; }
};

/// A version requirement: comma-separated comparators that must all hold, each one of
/// `=1.2.3`, `>1.2`, `>=1.2`, `<2`, `<=2.1`, `^1.2` (same major; for 0.x same minor),
/// `~1.2` (same major and minor), or `*` (any). Missing minor/patch count as 0.
/// Example: ">=1.2, <2.0". Pre-release versions satisfy a requirement only if they
/// are named explicitly (semver convention).
class VersionRequirement {
public:
    [[nodiscard]] MSIX_SCRIPTING_API static Result<VersionRequirement> parse(std::string_view text);
    [[nodiscard]] MSIX_SCRIPTING_API bool matches(const Version& v) const;
    [[nodiscard]] const std::string& text() const noexcept { return text_; }

private:
    enum class Op : std::uint8_t { Eq, Gt, Ge, Lt, Le, Caret, Tilde, Any };
    struct Term {
        Op op = Op::Any;
        Version version;
    };
    std::vector<Term> terms_;
    std::string text_;
};

struct Dependency {
    std::string id;                  ///< Resource id.
    VersionRequirement requirement;  ///< Accepted versions.
};

/// Limits a resource asks for. They can only lower the host's limits, never raise them.
struct RequestedLimits {
    std::uint64_t memory_bytes = 0;          ///< 0 = host default.
    std::uint64_t instructions_per_call = 0; ///< 0 = host default.
};

/// Parsed and validated resource.toml.
struct ResourceManifest {
    std::string id;                      ///< Unique id, e.g. "example.chat".
    std::string name;                    ///< Display name.
    Version version;
    std::string description;
    std::vector<std::string> authors;
    std::string runtime = "lua";         ///< Scripting runtime ("lua").
    int api = MSIX_SCRIPT_API_LEVEL;     ///< Scripting API level the resource targets.
    std::vector<std::string> scripts;    ///< Server scripts, relative paths, in load order.
    std::vector<Dependency> dependencies;
    std::vector<std::string> permissions;///< Requested permissions.
    std::string config_file;             ///< Optional resource configuration (TOML), relative.
    RequestedLimits limits;
    std::filesystem::path directory;     ///< Absolute resource directory (set by the loader).
};

/// Warnings found while loading a manifest (unknown keys and similar).
struct ManifestWarning {
    std::string message;
};

/// Loads `<directory>/resource.toml` and validates it, including that every script and
/// the configuration file stay inside `directory`. Unknown keys produce warnings.
[[nodiscard]] MSIX_SCRIPTING_API Result<ResourceManifest> load_manifest(const std::filesystem::path& directory,
                                                                      std::vector<ManifestWarning>* warnings = nullptr);

/// Parses manifest text (for tests and tools); `directory` is only used for path checks.
[[nodiscard]] MSIX_SCRIPTING_API Result<ResourceManifest> parse_manifest(std::string_view toml_text,
                                                                       const std::filesystem::path& directory,
                                                                       std::vector<ManifestWarning>* warnings = nullptr);

/// Parses a TOML document into a Value map (resource configuration files). At most
/// 64 MiB; configuration files of resources are limited by Limits::max_file_bytes.
[[nodiscard]] MSIX_SCRIPTING_API Result<Value> parse_toml(std::string_view toml_text, std::string_view source_name = {});

/// True if `id` is a valid resource id: 3..64 characters, lower-case letters, digits,
/// '_' and '-', in one or more '.'-separated segments that each start with a letter.
/// The id "host" is reserved.
[[nodiscard]] MSIX_SCRIPTING_API bool valid_resource_id(std::string_view id) noexcept;

} // namespace msix::script
