// server.toml loading and validation. Keys: docs/SERVER_CONFIGURATION.md.
#include "msix/server/config.hpp"

#include "net_util.hpp"

#include <algorithm>
#include <fstream>
#include <set>
#include <sstream>

#include <toml++/toml.hpp>

namespace msix::server {

namespace fs = std::filesystem;

namespace {

constexpr std::size_t kMaxConfigBytes = 1024 * 1024;

class Reader {
public:
    explicit Reader(std::vector<ConfigDiagnostic>& diags) : diags_(diags) {}

    void error(const toml::node* n, std::string key, std::string message) {
        std::string file;
        if (n != nullptr && n->source().path) file = fs::path(*n->source().path).filename().string();
        if (n != nullptr && n->source().begin.line != 0) message += " (line " + std::to_string(n->source().begin.line) + ")";
        diags_.push_back({std::move(file), std::move(key), std::move(message)});
    }

    void unknown_keys(const toml::table& t, const std::string& prefix, std::initializer_list<std::string_view> known) {
        for (const auto& [k, v] : t)
            if (std::find(known.begin(), known.end(), k.str()) == known.end())
                error(&v, prefix + std::string(k.str()), "unknown key");
    }

    const toml::table* table(const toml::table& parent, std::string_view key, const std::string& path) {
        const toml::node* n = parent.get(key);
        if (n == nullptr) return nullptr;
        if (!n->is_table()) {
            error(n, path, "must be a table");
            return nullptr;
        }
        return n->as_table();
    }

    void string(const toml::table& t, std::string_view key, const std::string& path, std::string& out, std::size_t min_len,
                std::size_t max_len, bool required = false) {
        const toml::node* n = t.get(key);
        if (n == nullptr) {
            if (required) error(&t, path, "is required");
            return;
        }
        const auto* s = n->as_string();
        if (s == nullptr) return error(n, path, "must be a string");
        if (s->get().size() < min_len || s->get().size() > max_len)
            return error(n, path, "must be " + std::to_string(min_len) + "-" + std::to_string(max_len) + " characters");
        for (char c : s->get())
            if (static_cast<unsigned char>(c) < 0x20 && c != '\t') return error(n, path, "must not contain control characters");
        out = s->get();
    }

    template <class T>
    void integer(const toml::table& t, std::string_view key, const std::string& path, T& out, std::int64_t min, std::int64_t max) {
        const toml::node* n = t.get(key);
        if (n == nullptr) return;
        const auto* i = n->as_integer();
        if (i == nullptr) return error(n, path, "must be an integer");
        if (i->get() < min || i->get() > max)
            return error(n, path, "must be between " + std::to_string(min) + " and " + std::to_string(max));
        out = static_cast<T>(i->get());
    }

    void number(const toml::table& t, std::string_view key, const std::string& path, double& out, double min, double max) {
        const toml::node* n = t.get(key);
        if (n == nullptr) return;
        double v = 0;
        if (const auto* i = n->as_integer()) v = static_cast<double>(i->get());
        else if (const auto* f = n->as_floating_point()) v = f->get();
        else return error(n, path, "must be a number");
        if (!(v >= min && v <= max)) return error(n, path, "must be between " + std::to_string(min) + " and " + std::to_string(max));
        out = v;
    }

    void boolean(const toml::table& t, std::string_view key, const std::string& path, bool& out) {
        const toml::node* n = t.get(key);
        if (n == nullptr) return;
        const auto* b = n->as_boolean();
        if (b == nullptr) return error(n, path, "must be true or false");
        out = b->get();
    }

    std::vector<std::string> strings(const toml::node* n, const std::string& path, std::size_t max_items) {
        std::vector<std::string> out;
        const auto* a = n->as_array();
        if (a == nullptr) {
            error(n, path, "must be an array of strings");
            return out;
        }
        if (a->size() > max_items) error(n, path, "at most " + std::to_string(max_items) + " entries");
        for (const auto& e : *a) {
            const auto* s = e.as_string();
            if (s == nullptr) {
                error(&e, path, "must contain only strings");
                continue;
            }
            out.push_back(s->get());
        }
        return out;
    }

    void endpoint(const toml::table& t, const std::string& prefix, Endpoint& out, bool allow_port_zero) {
        string(t, "address", prefix + "address", out.address, 1, 64);
        if (const toml::node* n = t.get("address"); n != nullptr && n->is_string() && !detail::parse_address(out.address))
            error(n, prefix + "address", "must be an IPv4 or IPv6 address (no host names)");
        integer(t, "port", prefix + "port", out.port, allow_port_zero ? 0 : 1, 65535);
    }

private:
    std::vector<ConfigDiagnostic>& diags_;
};

bool valid_server_id(std::string_view s) {
    if (s.size() < 8 || s.size() > 64) return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}

bool valid_key_name(std::string_view s) {
    if (s.empty() || s.size() > 32 || !(s.front() >= 'a' && s.front() <= 'z')) return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'; });
}

bool valid_password_hash(std::string_view s) {
    if (s.empty()) return true;
    if (!s.starts_with("pbkdf2-sha256$")) return false;
    return std::count(s.begin(), s.end(), '$') == 3;
}

void merge(toml::table& base, const toml::table& overlay) {
    for (const auto& [k, v] : overlay) {
        toml::node* existing = base.get(k);
        if (existing != nullptr && existing->is_table() && v.is_table()) merge(*existing->as_table(), *v.as_table());
        else base.insert_or_assign(k, v);
    }
}

Result<toml::table> parse_toml(std::string_view text, const std::string& name, std::vector<ConfigDiagnostic>& diags) {
    if (text.size() > kMaxConfigBytes) {
        diags.push_back({name, "", "file larger than 1 MiB"});
        return Status{ErrorCode::InvalidConfig, name + ": file larger than 1 MiB"};
    }
    try {
        return toml::parse(text, name);
    } catch (const toml::parse_error& e) {
        std::ostringstream os;
        os << e.description() << " (line " << e.source().begin.line << ", column " << e.source().begin.column << ")";
        diags.push_back({name, "", os.str()});
        return Status{ErrorCode::InvalidConfig, name + ": " + os.str()};
    }
}

ServerConfig read(const toml::table& doc, std::vector<ConfigDiagnostic>& diags) {
    Reader r(diags);
    ServerConfig c;
    r.unknown_keys(doc, "", {"server", "network", "access", "roles", "shutdown", "logging", "monitoring", "management_api"});

    if (const auto* t = r.table(doc, "server", "server")) {
        r.unknown_keys(*t, "server.", {"id", "name", "description", "max_players", "state_directory", "autostart_resources"});
        r.string(*t, "id", "server.id", c.id, 1, 64, true);
        if (!c.id.empty() && !valid_server_id(c.id))
            r.error(t->get("id"), "server.id", "must be 8-64 characters of a-z, 0-9 and '-' (a UUID fits)");
        r.string(*t, "name", "server.name", c.name, 1, 64, true);
        r.string(*t, "description", "server.description", c.description, 0, 512);
        r.integer(*t, "max_players", "server.max_players", c.max_players, 1, 4096);
        std::string state_dir = c.state_directory.string();
        r.string(*t, "state_directory", "server.state_directory", state_dir, 1, 260);
        c.state_directory = fs::path(std::u8string(state_dir.begin(), state_dir.end()));
        r.boolean(*t, "autostart_resources", "server.autostart_resources", c.autostart_resources);
    } else if (doc.get("server") == nullptr) {
        diags.push_back({"", "server", "the [server] table is required (id and name)"});
    }

    if (const auto* t = r.table(doc, "network", "network")) {
        r.unknown_keys(*t, "network.", {"address", "port"});
        r.endpoint(*t, "network.", c.game, false);
    }

    if (const auto* t = r.table(doc, "access", "access")) {
        r.unknown_keys(*t, "access.", {"password_hash", "allowlist", "maintenance", "maintenance_message", "assignments"});
        r.string(*t, "password_hash", "access.password_hash", c.password_hash, 0, 256);
        if (!valid_password_hash(c.password_hash)) {
            r.error(t->get("password_hash"), "access.password_hash", "must be a hash made by hash_password() (\"pbkdf2-sha256$...\"), never the password itself");
            c.password_hash.clear();
        }
        r.boolean(*t, "allowlist", "access.allowlist", c.allowlist);
        r.boolean(*t, "maintenance", "access.maintenance", c.maintenance);
        r.string(*t, "maintenance_message", "access.maintenance_message", c.maintenance_message, 1, 256);
        if (const auto* a = r.table(*t, "assignments", "access.assignments")) {
            for (const auto& [k, v] : *a) {
                const std::string id(k.str());
                const std::string path = "access.assignments.\"" + id + "\"";
                if (!valid_identity(id)) {
                    r.error(&v, path, "invalid identity (use provider:id, e.g. steam:7656...)");
                    continue;
                }
                c.assignments[id] = r.strings(&v, path, 16);
            }
        }
    }

    if (const toml::node* roles = doc.get("roles")) {
        const auto* arr = roles->as_array();
        if (arr == nullptr || !arr->is_array_of_tables()) {
            r.error(roles, "roles", "must be an array of tables ([[roles]])");
        } else {
            for (std::size_t i = 0; i < arr->size(); ++i) {
                const auto& rt = *(*arr)[i].as_table();
                const std::string p = "roles[" + std::to_string(i) + "].";
                r.unknown_keys(rt, p, {"name", "description", "inherits", "permissions"});
                RoleDefinition role;
                r.string(rt, "name", p + "name", role.name, 1, 32, true);
                r.string(rt, "description", p + "description", role.description, 0, 256);
                r.string(rt, "inherits", p + "inherits", role.inherits, 1, 32);
                if (const toml::node* pn = rt.get("permissions")) role.permissions = r.strings(pn, p + "permissions", 256);
                c.roles.push_back(std::move(role));
            }
        }
    }

    if (const auto* t = r.table(doc, "shutdown", "shutdown")) {
        r.unknown_keys(*t, "shutdown.", {"grace_seconds", "restart_warnings"});
        std::int64_t grace = c.grace.count();
        r.integer(*t, "grace_seconds", "shutdown.grace_seconds", grace, 0, 600);
        c.grace = std::chrono::seconds(grace);
        if (const toml::node* n = t->get("restart_warnings")) {
            const auto* a = n->as_array();
            if (a == nullptr || a->size() > 16) {
                r.error(n, "shutdown.restart_warnings", "must be an array of at most 16 integers (seconds)");
            } else {
                std::set<std::int64_t, std::greater<>> values;
                for (const auto& e : *a) {
                    const auto* i = e.as_integer();
                    if (i == nullptr || i->get() < 1 || i->get() > 86400) {
                        r.error(&e, "shutdown.restart_warnings", "entries must be integers from 1 to 86400 (seconds)");
                        continue;
                    }
                    values.insert(i->get());
                }
                c.restart_warnings.clear();
                for (auto v : values) c.restart_warnings.emplace_back(v);
            }
        }
    }

    if (const auto* t = r.table(doc, "logging", "logging")) {
        r.unknown_keys(*t, "logging.", {"level", "directory", "max_file_mb", "max_files"});
        if (const toml::node* n = t->get("level")) {
            const auto* s = n->as_string();
            auto level = s != nullptr ? parse_log_level(s->get()) : Result<LogLevel>(ErrorCode::InvalidArgument, "must be a string");
            if (level) c.log_level = level.value();
            else r.error(n, "logging.level", level.error().message());
        }
        std::string dir = c.log_directory.string();
        r.string(*t, "directory", "logging.directory", dir, 1, 260);
        c.log_directory = fs::path(std::u8string(dir.begin(), dir.end()));
        std::uint64_t mb = c.log_rotation.max_file_bytes / (1024 * 1024);
        r.integer(*t, "max_file_mb", "logging.max_file_mb", mb, 1, 1024);
        c.log_rotation.max_file_bytes = mb * 1024 * 1024;
        r.integer(*t, "max_files", "logging.max_files", c.log_rotation.max_files, 1, 100);
    }

    if (const auto* t = r.table(doc, "monitoring", "monitoring")) {
        r.unknown_keys(*t, "monitoring.", {"cpu_warn_percent", "memory_warn_mb", "errors_warn_per_minute"});
        r.number(*t, "cpu_warn_percent", "monitoring.cpu_warn_percent", c.cpu_warn_percent, 1.0, 100.0);
        r.integer(*t, "memory_warn_mb", "monitoring.memory_warn_mb", c.memory_warn_mb, 0, 1024 * 1024);
        r.integer(*t, "errors_warn_per_minute", "monitoring.errors_warn_per_minute", c.errors_warn_per_minute, 1, 100000);
    }

    if (const auto* t = r.table(doc, "management_api", "management_api")) {
        r.unknown_keys(*t, "management_api.", {"enabled", "address", "port", "allow_remote", "requests_per_minute",
                                               "auth_failures_per_minute", "max_connections", "request_timeout_ms", "keys"});
        r.boolean(*t, "enabled", "management_api.enabled", c.api_enabled);
        r.endpoint(*t, "management_api.", c.api, true);
        r.boolean(*t, "allow_remote", "management_api.allow_remote", c.api_allow_remote);
        r.integer(*t, "requests_per_minute", "management_api.requests_per_minute", c.api_requests_per_minute, 1, 100000);
        r.integer(*t, "auth_failures_per_minute", "management_api.auth_failures_per_minute", c.api_auth_failures_per_minute, 1, 1000);
        r.integer(*t, "max_connections", "management_api.max_connections", c.api_max_connections, 1, 64);
        std::int64_t timeout = c.api_request_timeout.count();
        r.integer(*t, "request_timeout_ms", "management_api.request_timeout_ms", timeout, 100, 60000);
        c.api_request_timeout = std::chrono::milliseconds(timeout);
        if (const toml::node* keys = t->get("keys")) {
            const auto* arr = keys->as_array();
            if (arr == nullptr || !arr->is_array_of_tables()) {
                r.error(keys, "management_api.keys", "must be an array of tables ([[management_api.keys]])");
            } else {
                for (std::size_t i = 0; i < arr->size(); ++i) {
                    const auto& kt = *(*arr)[i].as_table();
                    const std::string p = "management_api.keys[" + std::to_string(i) + "].";
                    r.unknown_keys(kt, p, {"name", "sha256"});
                    ApiKeyConfig k;
                    r.string(kt, "name", p + "name", k.name, 1, 32, true);
                    r.string(kt, "sha256", p + "sha256", k.sha256, 64, 64, true);
                    if (!k.name.empty() && !valid_key_name(k.name)) r.error(kt.get("name"), p + "name", "must be 1-32 of a-z, 0-9, '_' and '-'");
                    if (!k.sha256.empty() && !std::all_of(k.sha256.begin(), k.sha256.end(), [](char ch) {
                            return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
                        }))
                        r.error(kt.get("sha256"), p + "sha256", "must be 64 lower-case hex digits (sha256_hex of the token)");
                    for (const auto& other : c.api_keys)
                        if (other.name == k.name) r.error(kt.get("name"), p + "name", "duplicate key name '" + k.name + "'");
                    c.api_keys.push_back(std::move(k));
                }
            }
        }
    }
    return c;
}

/// Checks across keys: roles, assignments, endpoints.
void cross_check(ServerConfig& c, std::vector<ConfigDiagnostic>& diags) {
    AccessControl ac;
    for (std::size_t i = 0; i < c.roles.size(); ++i) {
        const auto& role = c.roles[i];
        if (role.name.empty()) continue;
        if (Status st = ac.define_role(role); !st) {
            std::string msg = st.message();
            if (st.code() == ErrorCode::NotFound) msg += " (define a parent role before the roles that inherit it)";
            diags.push_back({"", "roles[" + std::to_string(i) + "]", msg});
        }
    }
    for (const auto& [id, roles] : c.assignments)
        for (const auto& role : roles)
            if (!ac.has_role(role)) diags.push_back({"", "access.assignments.\"" + id + "\"", "unknown role '" + role + "'"});
    for (const auto& k : c.api_keys) {
        const std::string identity = "api:" + k.name;
        if (!c.assignments.contains(identity))
            diags.push_back({"", "access.assignments", "API key '" + k.name + "' has no roles: add \"" + identity + "\" = [\"...\"]"});
    }
    if (c.api_enabled) {
        if (c.api_keys.empty()) diags.push_back({"", "management_api.keys", "the management API is enabled but has no keys"});
        const auto addr = detail::parse_address(c.api.address);
        if (addr && !addr->loopback && !c.api_allow_remote)
            diags.push_back({"", "management_api.address",
                             "binding to a non-loopback address needs allow_remote = true (the API has no TLS; see MANAGEMENT_API.md)"});
        if (c.api.port != 0 && c.api.port == c.game.port && c.api.address == c.game.address)
            diags.push_back({"", "management_api.port", "must differ from the game port"});
    }
}

Result<ServerConfig> finish(ServerConfig c, std::vector<ConfigDiagnostic>& diags, std::vector<ConfigDiagnostic>* out) {
    cross_check(c, diags);
    if (out != nullptr) *out = diags;
    if (!diags.empty()) {
        std::string msg = std::to_string(diags.size()) + " configuration error(s): ";
        const auto& d = diags.front();
        msg += (d.file.empty() ? "" : d.file + ": ") + (d.key.empty() ? "" : d.key + ": ") + d.message;
        if (diags.size() > 1) msg += " (and more)";
        return Status{ErrorCode::InvalidConfig, msg};
    }
    return c;
}

Result<std::string> read_file(const fs::path& p) {
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) return Status{ErrorCode::NotFound, "configuration file not found: " + p.string()};
    if (fs::file_size(p, ec) > kMaxConfigBytes) return Status{ErrorCode::InvalidConfig, p.filename().string() + ": file larger than 1 MiB"};
    std::ifstream in(p, std::ios::binary);
    std::ostringstream os;
    os << in.rdbuf();
    if (!in && !in.eof()) return Status{ErrorCode::IoError, "cannot read " + p.string()};
    return os.str();
}

bool valid_environment(std::string_view e) {
    return !e.empty() && e.size() <= 32 && std::all_of(e.begin(), e.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}

} // namespace

Result<ServerConfig> parse_server_config(std::string_view text, std::string_view overlay_text, std::vector<ConfigDiagnostic>* out) {
    std::vector<ConfigDiagnostic> diags;
    auto base = parse_toml(text, "server.toml", diags);
    if (!base) return finish({}, diags, out);
    if (!overlay_text.empty()) {
        auto overlay = parse_toml(overlay_text, "overlay.toml", diags);
        if (!overlay) return finish({}, diags, out);
        merge(base.value(), overlay.value());
    }
    return finish(read(base.value(), diags), diags, out);
}

Result<ServerConfig> load_server_config(const fs::path& file, std::string_view environment, std::vector<ConfigDiagnostic>* out) {
    std::vector<ConfigDiagnostic> diags;
    if (!environment.empty() && !valid_environment(environment)) {
        diags.push_back({"", "", "invalid environment name '" + std::string(environment) + "' (1-32 of a-z, 0-9 and '-')"});
        return finish({}, diags, out);
    }
    auto text = read_file(file);
    if (!text) {
        diags.push_back({file.filename().string(), "", text.error().message()});
        if (out != nullptr) *out = diags;
        return text.error();
    }
    auto base = parse_toml(text.value(), file.filename().string(), diags);
    if (!base) return finish({}, diags, out);
    std::vector<fs::path> files{file};
    if (!environment.empty()) {
        fs::path overlay_file = file;
        overlay_file.replace_filename(file.stem().string() + "." + std::string(environment) + file.extension().string());
        auto overlay_text = read_file(overlay_file);
        if (!overlay_text) {
            diags.push_back({overlay_file.filename().string(), "", "environment '" + std::string(environment) + "': " +
                                                                        overlay_text.error().message()});
            return finish({}, diags, out);
        }
        auto overlay = parse_toml(overlay_text.value(), overlay_file.filename().string(), diags);
        if (!overlay) return finish({}, diags, out);
        merge(base.value(), overlay.value());
        files.push_back(overlay_file);
    }
    ServerConfig c = read(base.value(), diags);
    std::error_code ec;
    c.base_directory = fs::absolute(file, ec).parent_path();
    if (c.state_directory.is_relative()) c.state_directory = c.base_directory / c.state_directory;
    if (c.log_directory.is_relative()) c.log_directory = c.base_directory / c.log_directory;
    c.environment = std::string(environment);
    c.files = std::move(files);
    return finish(std::move(c), diags, out);
}

Json redacted_config(const ServerConfig& c) {
    Json roles = Json::array();
    for (const auto& r : c.roles) {
        Json perms = Json::array();
        for (const auto& p : r.permissions) perms.push(p);
        roles.push(Json::object({{"name", r.name}, {"inherits", r.inherits}, {"permissions", perms}}));
    }
    Json assignments = Json::object();
    for (const auto& [id, list] : c.assignments) {
        Json a = Json::array();
        for (const auto& role : list) a.push(role);
        assignments.set(id, a);
    }
    Json keys = Json::array();
    for (const auto& k : c.api_keys) keys.push(Json::object({{"name", k.name}, {"sha256", "[set]"}}));
    Json warnings = Json::array();
    for (auto w : c.restart_warnings) warnings.push(w.count());
    return Json::object({
        {"server", Json::object({{"id", c.id}, {"name", c.name}, {"description", c.description}, {"max_players", c.max_players},
                                 {"environment", c.environment}, {"autostart_resources", c.autostart_resources}})},
        {"network", Json::object({{"address", c.game.address}, {"port", c.game.port}})},
        {"access", Json::object({{"password", c.password_hash.empty() ? "[none]" : "[set]"}, {"allowlist", c.allowlist},
                                 {"maintenance", c.maintenance}, {"maintenance_message", c.maintenance_message},
                                 {"assignments", assignments}})},
        {"roles", roles},
        {"shutdown", Json::object({{"grace_seconds", c.grace.count()}, {"restart_warnings", warnings}})},
        {"logging", Json::object({{"level", to_string(c.log_level)}, {"max_file_mb", c.log_rotation.max_file_bytes / (1024 * 1024)},
                                  {"max_files", c.log_rotation.max_files}})},
        {"monitoring", Json::object({{"cpu_warn_percent", c.cpu_warn_percent}, {"memory_warn_mb", c.memory_warn_mb},
                                     {"errors_warn_per_minute", c.errors_warn_per_minute}})},
        {"management_api", Json::object({{"enabled", c.api_enabled}, {"address", c.api.address}, {"port", c.api.port},
                                         {"allow_remote", c.api_allow_remote}, {"requests_per_minute", c.api_requests_per_minute},
                                         {"auth_failures_per_minute", c.api_auth_failures_per_minute}, {"keys", keys}})},
    });
}

} // namespace msix::server
