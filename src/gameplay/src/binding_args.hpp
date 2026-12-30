// Argument access for the native bindings (one table per call). Internal; not installed.
#pragma once

#include "internal.hpp"
#include "msix/gameplay/property.hpp"

#include <charconv>
#include <cmath>

namespace msix::gameplay::bindargs {

using script::Value;

struct ArgError {
    std::string message;
};

/// One map argument per call; a present argument of the wrong type is an error.
class Args {
public:
    explicit Args(const Value::Array& a) : m_(a.empty() ? nil_ : a[0]) {}
    [[nodiscard]] bool ok() const { return m_.is_map(); }
    [[nodiscard]] const Value* opt(std::string_view k) const {
        const Value* v = m_.find(k);
        return v == nullptr || v->is_nil() ? nullptr : v;
    }
    std::string str(std::string_view k) const {
        const Value* v = opt(k);
        if (v == nullptr || !v->is_string()) throw ArgError{"'" + std::string(k) + "' must be a string"};
        if (v->as_string().size() > 256) throw ArgError{"'" + std::string(k) + "' is longer than 256 bytes"};
        return v->as_string();
    }
    /// The field as given (nil when absent).
    Value value(std::string_view k) const {
        const Value* v = opt(k);
        return v != nullptr ? *v : Value();
    }
    std::string str_or(std::string_view k, std::string fallback) const { return opt(k) == nullptr ? fallback : str(k); }
    std::int64_t integer(std::string_view k) const {
        const Value* v = opt(k);
        if (v == nullptr || !v->is_int()) throw ArgError{"'" + std::string(k) + "' must be an integer"};
        return v->as_int();
    }
    std::int64_t integer_or(std::string_view k, std::int64_t fallback) const { return opt(k) == nullptr ? fallback : integer(k); }
    double number(std::string_view k) const {
        const Value* v = opt(k);
        if (v == nullptr || !v->is_number() || !std::isfinite(v->as_number())) throw ArgError{"'" + std::string(k) + "' must be a number"};
        return v->as_number();
    }
    bool boolean(std::string_view k) const {
        const Value* v = opt(k);
        if (v == nullptr || !v->is_bool()) throw ArgError{"'" + std::string(k) + "' must be true or false"};
        return v->as_bool();
    }
    bool boolean_or(std::string_view k, bool fallback) const { return opt(k) == nullptr ? fallback : boolean(k); }
    Value table_or_empty(std::string_view k) const {
        const Value* v = opt(k);
        if (v == nullptr) return Value(Value::Map{});
        if (!v->is_map()) throw ArgError{"'" + std::string(k) + "' must be a table"};
        return *v;
    }
    /// A {kind, id} table under `k`.
    Owner owner_at(std::string_view k) const {
        const Value* o = opt(k);
        if (o == nullptr || !o->is_map()) throw ArgError{"'" + std::string(k) + "' must be {kind = ..., id = ...}"};
        const Value* kind = o->find("kind");
        const Value* id = o->find("id");
        if (kind == nullptr || id == nullptr || !kind->is_string() || !id->is_string()) throw ArgError{"'" + std::string(k) + "' must be {kind = ..., id = ...}"};
        Owner w{kind->as_string(), id->as_string()};
        if (!detail::valid_owner(w)) throw ArgError{"'" + std::string(k) + "' is not a valid owner"};
        return w;
    }
    /// character_id = ... or owner = {kind, id}.
    Owner owner() const { return opt("character_id") != nullptr ? Owner{"character", str("character_id")} : owner_at("owner"); }
    Location location(std::string_view k) const {
        const Value* v = opt(k);
        if (v == nullptr || !v->is_map()) throw ArgError{"'" + std::string(k) + "' must be {x, y, z, heading, world}"};
        Location l;
        auto num = [&](const char* f, double& out, bool required) {
            const Value* x = v->find(f);
            if (x == nullptr || x->is_nil()) {
                if (required) throw ArgError{"'" + std::string(k) + "." + f + "' is required"};
                return;
            }
            if (!x->is_number()) throw ArgError{"'" + std::string(k) + "." + f + "' must be a number"};
            out = x->as_number();
        };
        num("x", l.x, true);
        num("y", l.y, true);
        num("z", l.z, true);
        num("heading", l.heading, false);
        if (const Value* w = v->find("world"); w != nullptr && !w->is_nil()) {
            if (!w->is_string()) throw ArgError{"'" + std::string(k) + ".world' must be a string"};
            l.world = w->as_string();
        }
        return l;
    }
    std::uint64_t generation(std::string_view k) const {
        const std::string s = str(k);
        std::uint64_t g = 0;
        const auto r = std::from_chars(s.data(), s.data() + s.size(), g);
        if (r.ec != std::errc{} || r.ptr != s.data() + s.size() || g == 0) throw ArgError{"'" + std::string(k) + "' must be a decimal generation string"};
        return g;
    }

private:
    static inline const Value nil_{};
    const Value& m_;
};

inline Status bad(std::string_view message) { return failure(ErrorCode::InvalidArgument, reason::kInvalid, message); }

template <class T, class Conv>
Result<Value> out(Result<T> r, Conv conv) {
    if (!r) return r.error();
    return conv(r.value());
}
inline Result<Value> out(const Status& st) {
    if (!st) return st;
    return Value(true);
}

} // namespace msix::gameplay::bindargs
