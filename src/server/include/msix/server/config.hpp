// Server configuration: server.toml plus an optional environment overlay.
//
// Format and every key: docs/SERVER_CONFIGURATION.md. Loading is strict: unknown keys,
// wrong types and out-of-range values are errors that name the file and the key.
#pragma once

#include "msix/server/access.hpp"
#include "msix/server/export.hpp"
#include "msix/server/log.hpp"
#include "msix/server/status.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace msix::server {

struct Endpoint {
    std::string address;   ///< IPv4 or IPv6 literal ("0.0.0.0", "127.0.0.1", "::1").
    std::uint16_t port = 0;
};

/// A management API key: the SHA-256 of a token made with generate_api_token(). The key
/// authenticates as the identity "api:<name>", which gets roles like any identity.
struct ApiKeyConfig {
    std::string name;      ///< 1-32 lower-case letters, digits, '_' or '-'.
    std::string sha256;    ///< 64 lower-case hex digits.
};

struct ServerConfig {
    // [server]
    std::string id;                 ///< Stable unique id, 8-64 of a-z, 0-9 and '-' (a UUID fits).
    std::string name;               ///< 1-64 characters.
    std::string description;        ///< At most 512 characters.
    std::uint32_t max_players = 32; ///< 1-4096.
    std::filesystem::path state_directory = "state";  ///< state.toml and the run marker.
    bool autostart_resources = true;
    // [network]: where the application's game transport listens (the framework only reports it).
    Endpoint game{"0.0.0.0", 30120};
    // [access]
    std::string password_hash;      ///< Empty: no password. See hash_password().
    bool allowlist = false;
    bool maintenance = false;
    std::string maintenance_message = "The server is under maintenance.";
    std::map<std::string, std::vector<std::string>> assignments;  ///< Pinned role assignments.
    // [[roles]]
    std::vector<RoleDefinition> roles;
    // [shutdown]
    std::chrono::seconds grace{10};
    std::vector<std::chrono::seconds> restart_warnings{std::chrono::seconds(600), std::chrono::seconds(300),
                                                      std::chrono::seconds(60), std::chrono::seconds(10)};
    // [logging]
    LogLevel log_level = LogLevel::Info;
    std::filesystem::path log_directory = "logs";
    RotationPolicy log_rotation;
    // [monitoring]
    double cpu_warn_percent = 90.0;
    std::uint64_t memory_warn_mb = 0;          ///< 0: no memory threshold.
    std::uint32_t errors_warn_per_minute = 10;
    // [management_api]
    bool api_enabled = false;
    Endpoint api{"127.0.0.1", 30121};
    bool api_allow_remote = false;             ///< Required to bind a non-loopback address.
    std::uint32_t api_requests_per_minute = 120;     ///< Per client address.
    std::uint32_t api_auth_failures_per_minute = 5;  ///< Per client address.
    std::uint32_t api_max_connections = 8;
    std::chrono::milliseconds api_request_timeout{5000};
    std::vector<ApiKeyConfig> api_keys;

    // Set by load_server_config: relative paths above are resolved against this.
    std::filesystem::path base_directory;
    std::string environment;                   ///< Overlay applied ("" for none).
    std::vector<std::filesystem::path> files;  ///< Files read, in order.
};

struct ConfigDiagnostic {
    std::string file;      ///< "server.toml", "server.production.toml" or "" (cross-key checks).
    std::string key;       ///< Dotted key path, e.g. "management_api.port".
    std::string message;
};

/// Reads `file` (server.toml) and, if `environment` is not empty, the overlay
/// "server.<environment>.toml" next to it, which must exist. Overlay tables merge into
/// the base; overlay values (arrays included) replace. Errors are listed in
/// `diagnostics`; the returned error summarises them.
[[nodiscard]] MSIX_SERVER_API Result<ServerConfig> load_server_config(const std::filesystem::path& file,
                                                                      std::string_view environment = {},
                                                                      std::vector<ConfigDiagnostic>* diagnostics = nullptr);
/// The same from text (tests, tools). `overlay_text` may be empty.
[[nodiscard]] MSIX_SERVER_API Result<ServerConfig> parse_server_config(std::string_view text, std::string_view overlay_text = {},
                                                                       std::vector<ConfigDiagnostic>* diagnostics = nullptr);

/// Configuration as JSON with secrets removed (password hash and key hashes shown only
/// as set/unset), for "config show" and the management API.
[[nodiscard]] MSIX_SERVER_API Json redacted_config(const ServerConfig& config);

// ---- secrets ------------------------------------------------------------------------------

/// PBKDF2-HMAC-SHA256 with a random 16-byte salt:
/// "pbkdf2-sha256$<iterations>$<salt base64>$<hash base64>". Uses Windows CNG.
[[nodiscard]] MSIX_SERVER_API Result<std::string> hash_password(std::string_view password, std::uint32_t iterations = 100'000);
/// Constant-time comparison. False for malformed hashes.
[[nodiscard]] MSIX_SERVER_API bool verify_password(std::string_view password, std::string_view encoded);
/// A new management API token: "msx_" followed by 43 base64url characters (256 random
/// bits). Give the token to the API client; put sha256_hex(token) in the configuration.
[[nodiscard]] MSIX_SERVER_API Result<std::string> generate_api_token();
[[nodiscard]] MSIX_SERVER_API std::string sha256_hex(std::string_view data);

} // namespace msix::server
