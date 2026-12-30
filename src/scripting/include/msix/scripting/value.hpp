// Language-neutral values exchanged between the host, resources and scripts: event
// payloads, command results, export arguments, native function arguments, configuration.
#pragma once

#include "msix/scripting/export.hpp"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace msix::script {

struct MapEntry;

/// A plain data value: nil, boolean, 64-bit integer, double, UTF-8 string, array or
/// string-keyed map (insertion-ordered, unique keys). Functions, userdata and cycles cannot
/// be represented, which is what lets values cross between isolated script instances
/// safely: they are always copied.
class Value {
public:
    enum class Kind : std::uint8_t { Nil, Bool, Int, Number, String, Array, Map };
    using Array = std::vector<Value>;
    using Map = std::vector<MapEntry>;

    Value() = default;
    Value(std::nullptr_t) {}
    Value(bool b);
    /// Any integer type. Unsigned values above INT64_MAX are stored as Number (audit A-L4).
    template <class T>
        requires(std::is_integral_v<T> && !std::is_same_v<T, bool>)
    Value(T i);
    Value(double d);
    Value(const char* s); ///< nullptr gives nil.
    Value(std::string s);
    Value(std::string_view s);
    Value(Array a);
    Value(Map m);

    static Value array(std::initializer_list<Value> items);
    MSIX_SCRIPTING_API static Value map(std::initializer_list<std::pair<std::string_view, Value>> items);

    [[nodiscard]] Kind kind() const noexcept { return static_cast<Kind>(v_.index()); }
    [[nodiscard]] bool is_nil() const noexcept { return kind() == Kind::Nil; }
    [[nodiscard]] bool is_bool() const noexcept { return kind() == Kind::Bool; }
    [[nodiscard]] bool is_int() const noexcept { return kind() == Kind::Int; }
    [[nodiscard]] bool is_number() const noexcept { return kind() == Kind::Number || kind() == Kind::Int; }
    [[nodiscard]] bool is_string() const noexcept { return kind() == Kind::String; }
    [[nodiscard]] bool is_array() const noexcept { return kind() == Kind::Array; }
    [[nodiscard]] bool is_map() const noexcept { return kind() == Kind::Map; }

    /// Typed access; return the fallback (or an empty object) when the kind differs.
    [[nodiscard]] MSIX_SCRIPTING_API bool as_bool(bool fallback = false) const noexcept;
    [[nodiscard]] MSIX_SCRIPTING_API std::int64_t as_int(std::int64_t fallback = 0) const noexcept; ///< Int or integral Number
    [[nodiscard]] MSIX_SCRIPTING_API double as_number(double fallback = 0.0) const noexcept;        ///< Int or Number
    [[nodiscard]] MSIX_SCRIPTING_API const std::string& as_string() const noexcept;
    [[nodiscard]] MSIX_SCRIPTING_API const Array& as_array() const noexcept;
    [[nodiscard]] MSIX_SCRIPTING_API const Map& as_map() const noexcept;
    /// Mutable access; converts to an empty Array / Map first if the kind differs.
    MSIX_SCRIPTING_API Array& array_ref();
    MSIX_SCRIPTING_API Map& map_ref();

    /// Map lookup; nullptr if this is not a map or the key is missing.
    [[nodiscard]] MSIX_SCRIPTING_API const Value* find(std::string_view key) const noexcept;
    /// Map insert-or-assign (converts to a map first). Returns the stored value.
    MSIX_SCRIPTING_API Value& set(std::string_view key, Value v);

    /// Debug text (JSON-like). Not a stable serialisation format.
    [[nodiscard]] MSIX_SCRIPTING_API std::string to_string() const;


private:
    std::variant<std::monostate, bool, std::int64_t, double, std::string, Array, Map> v_;
};

struct MapEntry {
    std::string key;
    Value value;
};

/// Deep equality (an Int and a Number are equal when exactly the same number).
[[nodiscard]] MSIX_SCRIPTING_API bool operator==(const Value& a, const Value& b);
inline bool operator==(const MapEntry& a, const MapEntry& b) { return a.key == b.key && a.value == b.value; }

// Defined after MapEntry: they instantiate the variant, which needs every alternative.
inline Value::Value(bool b) : v_(b) {}
template <class T>
    requires(std::is_integral_v<T> && !std::is_same_v<T, bool>)
inline Value::Value(T i) {
    if constexpr (std::is_unsigned_v<T> && sizeof(T) >= sizeof(std::int64_t)) {
        if (i > static_cast<T>(INT64_MAX)) {
            v_ = static_cast<double>(i);
            return;
        }
    }
    v_ = static_cast<std::int64_t>(i);
}
inline Value::Value(double d) : v_(d) {}
inline Value::Value(const char* s) {
    if (s != nullptr) v_ = std::string(s);
}
inline Value::Value(std::string s) : v_(std::move(s)) {}
inline Value::Value(std::string_view s) : v_(std::string(s)) {}
inline Value::Value(Array a) : v_(std::move(a)) {}
inline Value::Value(Map m) : v_(std::move(m)) {}
inline Value Value::array(std::initializer_list<Value> items) { return Value(Array(items)); }

[[nodiscard]] MSIX_SCRIPTING_API const char* to_string(Value::Kind k) noexcept;

} // namespace msix::script
