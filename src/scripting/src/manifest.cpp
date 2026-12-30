// resource.toml parsing and validation (format: docs/RESOURCE_MANIFEST.md).
#include "msix/scripting/manifest.hpp"

#include "paths.hpp"

#include <algorithm>
#include <cctype>
#include <set>
#include <sstream>

#include <toml++/toml.hpp>

namespace msix::script {
namespace {

constexpr std::size_t kMaxManifestBytes = 64 * 1024;
constexpr std::size_t kMaxConfigBytes = 64 * 1024 * 1024; // resources: Limits::max_file_bytes applies first (audit A-L5)
constexpr int kMaxTomlDepth = 32;

bool valid_permission(std::string_view p) {
    if (p.empty() || p.size() > 64 || !std::islower(static_cast<unsigned char>(p.front()))) return false;
    for (char c : p)
        if (!(std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)) || c == '.' ||
              c == '_' || c == '-'))
            return false;
    return true;
}

Result<Value> to_value(const toml::node& n, int depth) {
    if (depth > kMaxTomlDepth) return Status{ErrorCode::LimitExceeded, "TOML nesting too deep"};
    if (const auto* s = n.as_string()) return Value(s->get());
    if (const auto* i = n.as_integer()) return Value(static_cast<std::int64_t>(i->get()));
    if (const auto* f = n.as_floating_point()) return Value(f->get());
    if (const auto* b = n.as_boolean()) return Value(b->get());
    if (const auto* a = n.as_array()) {
        Value::Array out;
        for (const auto& e : *a) {
            auto v = to_value(e, depth + 1);
            if (!v) return v.error();
            out.push_back(std::move(v).value());
        }
        return Value(std::move(out));
    }
    if (const auto* t = n.as_table()) {
        Value out{Value::Map{}};
        for (const auto& [k, v] : *t) {
            auto cv = to_value(v, depth + 1);
            if (!cv) return cv.error();
            out.set(k.str(), std::move(cv).value());
        }
        return out;
    }
    std::ostringstream os; // dates and times as their TOML text
    if (const auto* d = n.as_date()) os << d->get();
    else if (const auto* tm = n.as_time()) os << tm->get();
    else if (const auto* dt = n.as_date_time()) os << dt->get();
    return Value(os.str());
}

Result<toml::table> parse_document(std::string_view text, std::string_view source) {
    try {
        return toml::parse(text, source);
    } catch (const toml::parse_error& e) {
        std::ostringstream os;
        os << source << ":" << e.source().begin.line << ":" << e.source().begin.column << ": " << e.description();
        return Status{ErrorCode::InvalidManifest, os.str()};
    }
}

class Checker {
public:
    Checker(std::vector<ManifestWarning>* w) : warnings_(w) {}
    void warn(std::string m) {
        if (warnings_ != nullptr) warnings_->push_back({std::move(m)});
    }
    void unknown_keys(const toml::table& t, std::string_view where, std::initializer_list<std::string_view> known) {
        for (const auto& [k, v] : t)
            if (std::find(known.begin(), known.end(), k.str()) == known.end())
                warn("unknown key '" + std::string(k.str()) + "' in " + std::string(where) + " (ignored)");
    }

private:
    std::vector<ManifestWarning>* warnings_;
};

Status bad(std::string m) { return {ErrorCode::InvalidManifest, std::move(m)}; }

Result<std::string> get_string(const toml::table& t, std::string_view key, bool required, std::size_t max_len) {
    const toml::node* n = t.get(key);
    if (n == nullptr) {
        if (required) return bad("missing required key '" + std::string(key) + "'");
        return std::string();
    }
    const auto* s = n->as_string();
    if (s == nullptr) return bad("'" + std::string(key) + "' must be a string");
    if (s->get().size() > max_len) return bad("'" + std::string(key) + "' is longer than " + std::to_string(max_len));
    return std::string(s->get());
}

Result<std::vector<std::string>> get_strings(const toml::table& t, std::string_view key, std::size_t max_items) {
    std::vector<std::string> out;
    const toml::node* n = t.get(key);
    if (n == nullptr) return out;
    const auto* a = n->as_array();
    if (a == nullptr) return bad("'" + std::string(key) + "' must be an array of strings");
    if (a->size() > max_items) return bad("'" + std::string(key) + "' has more than " + std::to_string(max_items) + " entries");
    for (const auto& e : *a) {
        const auto* s = e.as_string();
        if (s == nullptr) return bad("'" + std::string(key) + "' must contain only strings");
        out.push_back(std::string(s->get()));
    }
    return out;
}

Status check_file(const std::filesystem::path& directory, const std::string& rel, std::string_view what, bool must_exist) {
    if (Status st = detail::check_relative_path(rel); !st) return bad(std::string(what) + " '" + rel + "': " + st.message());
    if (!must_exist) return {};
    auto p = detail::resolve_inside(directory, rel);
    if (!p) return bad(std::string(what) + " '" + rel + "': " + p.error().message());
    std::error_code ec;
    if (!std::filesystem::is_regular_file(p.value(), ec)) return bad(std::string(what) + " '" + rel + "' not found");
    return {};
}

} // namespace

bool valid_resource_id(std::string_view id) noexcept {
    if (id.size() < 3 || id.size() > 64) return false;
    if (id == "host") return false; // reserved: the source of host events (audit S-L1)
    bool segment_start = true;
    for (char c : id) {
        if (c == '.') {
            if (segment_start) return false; // empty segment
            segment_start = true;
            continue;
        }
        const bool lower = c >= 'a' && c <= 'z';
        const bool digit = c >= '0' && c <= '9';
        if (segment_start && !lower) return false;
        if (!(lower || digit || c == '_' || c == '-')) return false;
        segment_start = false;
    }
    return !segment_start;
}

Result<Value> parse_toml(std::string_view text, std::string_view source_name) {
    if (text.size() > kMaxConfigBytes) return Status{ErrorCode::LimitExceeded, "configuration file too large"};
    auto doc = parse_document(text, source_name.empty() ? "config" : source_name);
    if (!doc) return Status{ErrorCode::InvalidArgument, doc.error().message()};
    return to_value(doc.value(), 0);
}

Result<ResourceManifest> parse_manifest(std::string_view text, const std::filesystem::path& directory,
                                        std::vector<ManifestWarning>* warnings) {
    if (text.size() > kMaxManifestBytes) return bad("resource.toml is larger than 64 KiB");
    auto parsed = parse_document(text, "resource.toml");
    if (!parsed) return parsed.error();
    const toml::table& doc = parsed.value();
    Checker check(warnings);
    check.unknown_keys(doc, "resource.toml", {"resource", "dependencies", "limits"});
    const auto* res = doc.get_as<toml::table>("resource");
    if (res == nullptr) return bad("missing [resource] table");
    check.unknown_keys(*res, "[resource]",
                       {"id", "name", "version", "description", "authors", "runtime", "api", "scripts", "permissions", "config"});

    ResourceManifest m;
    std::error_code ec;
    m.directory = std::filesystem::absolute(directory, ec);
    const bool on_disk = !directory.empty() && std::filesystem::is_directory(directory, ec);

    auto id = get_string(*res, "id", true, 64);
    if (!id) return id.error();
    m.id = id.value();
    if (!valid_resource_id(m.id))
        return bad("invalid id '" + m.id + "': use 3-64 lower-case letters, digits, '_' or '-', in '.'-separated "
                   "segments that start with a letter ('host' is reserved)");
    auto name = get_string(*res, "name", false, 64);
    if (!name) return name.error();
    m.name = name.value().empty() ? m.id : name.value();
    auto version = get_string(*res, "version", true, 64);
    if (!version) return version.error();
    auto v = Version::parse(version.value());
    if (!v) return bad(v.error().message());
    m.version = v.value();
    auto desc = get_string(*res, "description", false, 1024);
    if (!desc) return desc.error();
    m.description = desc.value();
    auto authors = get_strings(*res, "authors", 32);
    if (!authors) return authors.error();
    m.authors = authors.value();
    auto runtime = get_string(*res, "runtime", false, 32);
    if (!runtime) return runtime.error();
    if (!runtime.value().empty()) m.runtime = runtime.value();
    if (const toml::node* api = res->get("api")) {
        const auto* i = api->as_integer();
        if (i == nullptr) return bad("'api' must be an integer");
        if (i->get() < 1 || i->get() > MSIX_SCRIPT_API_LEVEL)
            return bad("resource requires scripting API level " + std::to_string(i->get()) + "; this server provides " +
                       std::to_string(MSIX_SCRIPT_API_LEVEL));
        m.api = static_cast<int>(i->get());
    }
    auto scripts = get_strings(*res, "scripts", 64);
    if (!scripts) return scripts.error();
    m.scripts = scripts.value();
    if (m.scripts.empty()) return bad("'scripts' must list at least one script");
    std::set<std::string> seen;
    for (const auto& s : m.scripts) {
        if (!seen.insert(s).second) return bad("script '" + s + "' is listed twice");
        if (Status st = check_file(m.directory, s, "script", on_disk); !st) return st;
    }
    auto perms = get_strings(*res, "permissions", 64);
    if (!perms) return perms.error();
    for (const auto& p : perms.value()) {
        if (!valid_permission(p)) return bad("invalid permission name '" + p + "'");
        if (std::find(m.permissions.begin(), m.permissions.end(), p) == m.permissions.end()) m.permissions.push_back(p);
    }
    auto config = get_string(*res, "config", false, 260);
    if (!config) return config.error();
    m.config_file = config.value();
    if (!m.config_file.empty())
        if (Status st = check_file(m.directory, m.config_file, "config", on_disk); !st) return st;

    if (const toml::node* deps = doc.get("dependencies")) {
        const auto* t = deps->as_table();
        if (t == nullptr) return bad("[dependencies] must be a table of \"id\" = \"version requirement\"");
        if (t->size() > 64) return bad("more than 64 dependencies");
        for (const auto& [k, val] : *t) {
            const std::string dep_id(k.str());
            if (!valid_resource_id(dep_id)) return bad("invalid dependency id '" + dep_id + "'");
            if (dep_id == m.id) return bad("a resource cannot depend on itself");
            const auto* s = val.as_string();
            if (s == nullptr) return bad("dependency '" + dep_id + "' must be a version requirement string, e.g. \"^1.0\"");
            auto req = VersionRequirement::parse(s->get());
            if (!req) return bad("dependency '" + dep_id + "': " + req.error().message());
            m.dependencies.push_back({dep_id, std::move(req).value()});
        }
    }
    if (const toml::node* lim = doc.get("limits")) {
        const auto* t = lim->as_table();
        if (t == nullptr) return bad("[limits] must be a table");
        check.unknown_keys(*t, "[limits]", {"memory_mb", "instructions_per_call"});
        if (const toml::node* mem = t->get("memory_mb")) {
            const auto* i = mem->as_integer();
            if (i == nullptr || i->get() < 1 || i->get() > 4096) return bad("'memory_mb' must be an integer from 1 to 4096");
            m.limits.memory_bytes = static_cast<std::uint64_t>(i->get()) * 1024 * 1024;
        }
        if (const toml::node* ins = t->get("instructions_per_call")) {
            const auto* i = ins->as_integer();
            if (i == nullptr || i->get() < 1000) return bad("'instructions_per_call' must be an integer of at least 1000");
            m.limits.instructions_per_call = static_cast<std::uint64_t>(i->get());
        }
    }
    return m;
}

Result<ResourceManifest> load_manifest(const std::filesystem::path& directory, std::vector<ManifestWarning>* warnings) {
    auto text = detail::read_file_limited(directory / "resource.toml", kMaxManifestBytes);
    if (!text) return Status{ErrorCode::InvalidManifest, "resource.toml: " + text.error().message()};
    return parse_manifest(text.value(), directory, warnings);
}

} // namespace msix::script
