// A small JSON value for the management API and structured results.
//
// Strict RFC 8259 parsing with limits on size and nesting; UTF-8 is validated. Objects
// keep insertion order; duplicate keys are rejected when parsing. Numbers without a
// fraction or exponent that fit in 64 bits are integers.
#pragma once

#include "msix/server/export.hpp"
#include "msix/server/status.hpp"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace msix::server {

class Json;
using JsonArray = std::vector<Json>;
using JsonObject = std::vector<std::pair<std::string, Json>>;

class Json {
public:
    enum class Kind : std::uint8_t { Null, Bool, Int, Number, String, Array, Object };

    Json() = default;
    Json(std::nullptr_t) {}
    Json(bool b) : v_(b) {}
    template <class T>
        requires(std::is_integral_v<T> && !std::is_same_v<T, bool>)
    Json(T i) {
        if constexpr (std::is_unsigned_v<T> && sizeof(T) >= sizeof(std::int64_t)) {
            if (i > static_cast<T>(INT64_MAX)) {
                v_ = static_cast<double>(i);
                return;
            }
        }
        v_ = static_cast<std::int64_t>(i);
    }
    Json(double d) : v_(d) {}
    Json(const char* s) {
        if (s != nullptr) v_ = std::string(s);
    }
    Json(std::string s) : v_(std::move(s)) {}
    Json(std::string_view s) : v_(std::string(s)) {}
    Json(JsonArray a);
    Json(JsonObject o);

    [[nodiscard]] MSIX_SERVER_API static Json object(std::initializer_list<std::pair<std::string_view, Json>> items = {});
    [[nodiscard]] MSIX_SERVER_API static Json array(std::initializer_list<Json> items = {});

    [[nodiscard]] Kind kind() const noexcept { return static_cast<Kind>(v_.index()); }
    [[nodiscard]] bool is_null() const noexcept { return kind() == Kind::Null; }
    [[nodiscard]] bool is_bool() const noexcept { return kind() == Kind::Bool; }
    [[nodiscard]] bool is_int() const noexcept { return kind() == Kind::Int; }
    [[nodiscard]] bool is_number() const noexcept { return kind() == Kind::Int || kind() == Kind::Number; }
    [[nodiscard]] bool is_string() const noexcept { return kind() == Kind::String; }
    [[nodiscard]] bool is_array() const noexcept { return kind() == Kind::Array; }
    [[nodiscard]] bool is_object() const noexcept { return kind() == Kind::Object; }

    /// Typed access; the fallback (or an empty object) when the kind differs.
    [[nodiscard]] MSIX_SERVER_API bool as_bool(bool fallback = false) const noexcept;
    [[nodiscard]] MSIX_SERVER_API std::int64_t as_int(std::int64_t fallback = 0) const noexcept;
    [[nodiscard]] MSIX_SERVER_API double as_number(double fallback = 0.0) const noexcept;
    [[nodiscard]] MSIX_SERVER_API const std::string& as_string() const noexcept;
    [[nodiscard]] MSIX_SERVER_API const JsonArray& as_array() const noexcept;
    [[nodiscard]] MSIX_SERVER_API const JsonObject& as_object() const noexcept;

    /// Object lookup; nullptr if this is not an object or the key is missing.
    [[nodiscard]] MSIX_SERVER_API const Json* find(std::string_view key) const noexcept;
    /// Object insert-or-assign (converts to an object first). Returns the stored value.
    MSIX_SERVER_API Json& set(std::string_view key, Json value);
    /// Array append (converts to an array first).
    MSIX_SERVER_API void push(Json value);

    /// Compact JSON text. Strings are written as UTF-8; control characters, '"' and '\'
    /// are escaped. Non-finite numbers are written as null.
    [[nodiscard]] MSIX_SERVER_API std::string dump() const;

    struct ParseLimits {
        std::size_t max_bytes = 64 * 1024;
        int max_depth = 32;
    };
    /// Parses one JSON document (whitespace around it allowed, nothing else).
    [[nodiscard]] MSIX_SERVER_API static Result<Json> parse(std::string_view text, ParseLimits limits);
    [[nodiscard]] static Result<Json> parse(std::string_view text) { return parse(text, ParseLimits{}); }

    friend MSIX_SERVER_API bool operator==(const Json& a, const Json& b);

private:
    std::variant<std::monostate, bool, std::int64_t, double, std::string, JsonArray, JsonObject> v_;
};

inline Json::Json(JsonArray a) : v_(std::move(a)) {}
inline Json::Json(JsonObject o) : v_(std::move(o)) {}

} // namespace msix::server
