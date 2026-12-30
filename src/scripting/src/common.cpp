// Values, versions of the library, enum names.
#include "msix/scripting/resource_manager.hpp"
#include "msix/scripting/scripting.hpp"

#include <cmath>
#include <cstdio>
#include <format>

namespace msix::script {

ApiVersion library_version() noexcept {
    return {MSIX_SCRIPTING_VERSION_MAJOR, MSIX_SCRIPTING_VERSION_MINOR, MSIX_SCRIPTING_VERSION_PATCH};
}

} // namespace msix::script

static_assert(MSIX_SCRIPTING_VERSION_MAJOR == 0 && MSIX_SCRIPTING_VERSION_MINOR == 2,
              "rename the DLL ABI tag msix_scripting_abi_0_2 (export.hpp) for a new ABI version");
extern "C" int msix_scripting_abi_0_2() noexcept { return MSIX_SCRIPTING_VERSION_PATCH; }

namespace msix::script {

// ---- Value -------------------------------------------------------------------------------

Value Value::map(std::initializer_list<std::pair<std::string_view, Value>> items) {
    Value v{Map{}};
    for (const auto& [k, item] : items) v.set(k, item);
    return v;
}

bool Value::as_bool(bool fallback) const noexcept {
    if (const auto* b = std::get_if<bool>(&v_)) return *b;
    return fallback;
}

std::int64_t Value::as_int(std::int64_t fallback) const noexcept {
    if (const auto* i = std::get_if<std::int64_t>(&v_)) return *i;
    if (const auto* d = std::get_if<double>(&v_)) {
        if (std::isfinite(*d) && *d == std::floor(*d) && *d >= -9.2e18 && *d <= 9.2e18) return static_cast<std::int64_t>(*d);
    }
    return fallback;
}

double Value::as_number(double fallback) const noexcept {
    if (const auto* d = std::get_if<double>(&v_)) return *d;
    if (const auto* i = std::get_if<std::int64_t>(&v_)) return static_cast<double>(*i);
    return fallback;
}

const std::string& Value::as_string() const noexcept {
    static const std::string empty;
    if (const auto* s = std::get_if<std::string>(&v_)) return *s;
    return empty;
}

const Value::Array& Value::as_array() const noexcept {
    static const Array empty;
    if (const auto* a = std::get_if<Array>(&v_)) return *a;
    return empty;
}

const Value::Map& Value::as_map() const noexcept {
    static const Map empty;
    if (const auto* m = std::get_if<Map>(&v_)) return *m;
    return empty;
}

Value::Array& Value::array_ref() {
    if (!is_array()) v_ = Array{};
    return std::get<Array>(v_);
}

Value::Map& Value::map_ref() {
    if (!is_map()) v_ = Map{};
    return std::get<Map>(v_);
}

const Value* Value::find(std::string_view key) const noexcept {
    const auto* m = std::get_if<Map>(&v_);
    if (m == nullptr) return nullptr;
    for (const auto& e : *m)
        if (e.key == key) return &e.value;
    return nullptr;
}

Value& Value::set(std::string_view key, Value v) {
    Map& m = map_ref();
    for (auto& e : m)
        if (e.key == key) {
            e.value = std::move(v);
            return e.value;
        }
    m.push_back(MapEntry{std::string(key), std::move(v)});
    return m.back().value;
}

namespace {

void quote(std::string& out, const std::string& s) {
    out += '"';
    for (char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) out += std::format("\\u{:04x}", static_cast<unsigned>(c));
            else out += c;
        }
    }
    out += '"';
}

void write(std::string& out, const Value& v) {
    switch (v.kind()) {
    case Value::Kind::Nil: out += "null"; break;
    case Value::Kind::Bool: out += v.as_bool() ? "true" : "false"; break;
    case Value::Kind::Int: out += std::to_string(v.as_int()); break;
    case Value::Kind::Number: out += std::format("{}", v.as_number()); break;
    case Value::Kind::String: quote(out, v.as_string()); break;
    case Value::Kind::Array: {
        out += '[';
        bool first = true;
        for (const auto& e : v.as_array()) {
            if (!first) out += ',';
            first = false;
            write(out, e);
        }
        out += ']';
        break;
    }
    case Value::Kind::Map: {
        out += '{';
        bool first = true;
        for (const auto& e : v.as_map()) {
            if (!first) out += ',';
            first = false;
            quote(out, e.key);
            out += ':';
            write(out, e.value);
        }
        out += '}';
        break;
    }
    }
}

} // namespace

std::string Value::to_string() const {
    std::string out;
    write(out, *this);
    return out;
}

bool operator==(const Value& a, const Value& b) {
    if (a.is_number() && b.is_number()) {
        if (a.is_int() && b.is_int()) return a.as_int() == b.as_int();
        if (!a.is_int() && !b.is_int()) return a.as_number() == b.as_number();
        // Int against Number: exact, without rounding the integer to a double (audit A-L4).
        const std::int64_t i = a.is_int() ? a.as_int() : b.as_int();
        const double d = a.is_int() ? b.as_number() : a.as_number();
        if (!std::isfinite(d) || d != std::floor(d) || d < -9223372036854775808.0 || d >= 9223372036854775808.0) return false;
        return static_cast<std::int64_t>(d) == i;
    }
    if (a.kind() != b.kind()) return false;
    switch (a.kind()) {
    case Value::Kind::Nil: return true;
    case Value::Kind::Bool: return a.as_bool() == b.as_bool();
    case Value::Kind::String: return a.as_string() == b.as_string();
    case Value::Kind::Array: return a.as_array() == b.as_array();
    case Value::Kind::Map: return a.as_map() == b.as_map();
    default: return false;
    }
}

const char* to_string(Value::Kind k) noexcept {
    switch (k) {
    case Value::Kind::Nil: return "nil";
    case Value::Kind::Bool: return "boolean";
    case Value::Kind::Int: return "integer";
    case Value::Kind::Number: return "number";
    case Value::Kind::String: return "string";
    case Value::Kind::Array: return "array";
    case Value::Kind::Map: return "map";
    }
    return "?";
}

const char* to_string(ErrorCode e) noexcept {
    switch (e) {
    case ErrorCode::None: return "none";
    case ErrorCode::InvalidArgument: return "invalid-argument";
    case ErrorCode::InvalidManifest: return "invalid-manifest";
    case ErrorCode::NotFound: return "not-found";
    case ErrorCode::AlreadyExists: return "already-exists";
    case ErrorCode::DependencyMissing: return "dependency-missing";
    case ErrorCode::DependencyVersion: return "dependency-version";
    case ErrorCode::DependencyCycle: return "dependency-cycle";
    case ErrorCode::DependencyFailed: return "dependency-failed";
    case ErrorCode::InvalidState: return "invalid-state";
    case ErrorCode::PermissionDenied: return "permission-denied";
    case ErrorCode::PathRejected: return "path-rejected";
    case ErrorCode::ScriptError: return "script-error";
    case ErrorCode::LimitExceeded: return "limit-exceeded";
    case ErrorCode::UnsupportedRuntime: return "unsupported-runtime";
    case ErrorCode::IoError: return "io-error";
    }
    return "?";
}

const char* to_string(LogLevel l) noexcept {
    switch (l) {
    case LogLevel::Debug: return "debug";
    case LogLevel::Info: return "info";
    case LogLevel::Warning: return "warning";
    case LogLevel::Error: return "error";
    }
    return "?";
}

const char* to_string(ResourceState s) noexcept {
    switch (s) {
    case ResourceState::Stopped: return "stopped";
    case ResourceState::Starting: return "starting";
    case ResourceState::Started: return "started";
    case ResourceState::Stopping: return "stopping";
    case ResourceState::Failed: return "failed";
    }
    return "?";
}

} // namespace msix::script
