// Strict JSON parser and writer (RFC 8259) with size and depth limits.
#include "msix/server/json.hpp"

#include <charconv>
#include <cmath>
#include <format>

namespace msix::server {

Json Json::object(std::initializer_list<std::pair<std::string_view, Json>> items) {
    Json j{JsonObject{}};
    for (const auto& [k, v] : items) j.set(k, v);
    return j;
}

Json Json::array(std::initializer_list<Json> items) { return Json{JsonArray(items)}; }

bool Json::as_bool(bool fallback) const noexcept {
    if (const auto* b = std::get_if<bool>(&v_)) return *b;
    return fallback;
}

std::int64_t Json::as_int(std::int64_t fallback) const noexcept {
    if (const auto* i = std::get_if<std::int64_t>(&v_)) return *i;
    if (const auto* d = std::get_if<double>(&v_))
        if (std::isfinite(*d) && *d == std::floor(*d) && *d >= -9.2e18 && *d <= 9.2e18) return static_cast<std::int64_t>(*d);
    return fallback;
}

double Json::as_number(double fallback) const noexcept {
    if (const auto* d = std::get_if<double>(&v_)) return *d;
    if (const auto* i = std::get_if<std::int64_t>(&v_)) return static_cast<double>(*i);
    return fallback;
}

const std::string& Json::as_string() const noexcept {
    static const std::string empty;
    if (const auto* s = std::get_if<std::string>(&v_)) return *s;
    return empty;
}

const JsonArray& Json::as_array() const noexcept {
    static const JsonArray empty;
    if (const auto* a = std::get_if<JsonArray>(&v_)) return *a;
    return empty;
}

const JsonObject& Json::as_object() const noexcept {
    static const JsonObject empty;
    if (const auto* o = std::get_if<JsonObject>(&v_)) return *o;
    return empty;
}

const Json* Json::find(std::string_view key) const noexcept {
    const auto* o = std::get_if<JsonObject>(&v_);
    if (o == nullptr) return nullptr;
    for (const auto& [k, v] : *o)
        if (k == key) return &v;
    return nullptr;
}

Json& Json::set(std::string_view key, Json value) {
    if (!is_object()) v_ = JsonObject{};
    auto& o = std::get<JsonObject>(v_);
    for (auto& [k, v] : o)
        if (k == key) {
            v = std::move(value);
            return v;
        }
    o.emplace_back(std::string(key), std::move(value));
    return o.back().second;
}

void Json::push(Json value) {
    if (!is_array()) v_ = JsonArray{};
    std::get<JsonArray>(v_).push_back(std::move(value));
}

namespace {

/// Length of a valid UTF-8 sequence at s[i] (strict: no overlongs, surrogates or values
/// beyond U+10FFFF), or 0 if it is invalid.
std::size_t utf8_length(std::string_view s, std::size_t i) {
    const auto b0 = static_cast<unsigned char>(s[i]);
    std::size_t n = 0;
    std::uint32_t cp = 0;
    if (b0 >= 0xC2 && b0 <= 0xDF) { n = 1; cp = b0 & 0x1F; }
    else if (b0 >= 0xE0 && b0 <= 0xEF) { n = 2; cp = b0 & 0x0F; }
    else if (b0 >= 0xF0 && b0 <= 0xF4) { n = 3; cp = b0 & 0x07; }
    else return 0;
    if (i + n >= s.size()) return 0;
    for (std::size_t k = 1; k <= n; ++k) {
        const auto b = static_cast<unsigned char>(s[i + k]);
        if ((b & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (b & 0x3F);
    }
    if ((n == 2 && cp < 0x800) || (n == 3 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
    return n + 1;
}

void write_string(std::string& out, std::string_view s) {
    out += '"';
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char ch = s[i];
        const auto c = static_cast<unsigned char>(ch);
        if (c >= 0x80) {
            // Text from players and scripts may not be valid UTF-8: replace invalid bytes
            // with U+FFFD so the output is always valid JSON.
            const std::size_t n = utf8_length(s, i);
            if (n == 0) {
                out += "\xEF\xBF\xBD";
            } else {
                out.append(s.substr(i, n));
                i += n - 1;
            }
            continue;
        }
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        default:
            if (c < 0x20 || c == 0x7F) out += std::format("\\u{:04x}", static_cast<unsigned>(c));
            else out += ch;
        }
    }
    out += '"';
}

void write(std::string& out, const Json& j) {
    switch (j.kind()) {
    case Json::Kind::Null: out += "null"; break;
    case Json::Kind::Bool: out += j.as_bool() ? "true" : "false"; break;
    case Json::Kind::Int: out += std::to_string(j.as_int()); break;
    case Json::Kind::Number: {
        const double d = j.as_number();
        if (!std::isfinite(d)) {
            out += "null";
        } else {
            // Shortest round-trip form; keep a fraction so it parses back as a number,
            // not an integer ("2500.0", not "2500").
            const std::string text = std::format("{}", d);
            out += text;
            if (text.find_first_of(".eE") == std::string::npos) out += ".0";
        }
        break;
    }
    case Json::Kind::String: write_string(out, j.as_string()); break;
    case Json::Kind::Array: {
        out += '[';
        bool first = true;
        for (const auto& e : j.as_array()) {
            if (!first) out += ',';
            first = false;
            write(out, e);
        }
        out += ']';
        break;
    }
    case Json::Kind::Object: {
        out += '{';
        bool first = true;
        for (const auto& [k, v] : j.as_object()) {
            if (!first) out += ',';
            first = false;
            write_string(out, k);
            out += ':';
            write(out, v);
        }
        out += '}';
        break;
    }
    }
}

class Parser {
public:
    Parser(std::string_view text, int max_depth) : s_(text), max_depth_(max_depth) {}

    Result<Json> document() {
        skip_ws();
        Json v;
        if (Status st = value(v, 0); !st) return st;
        skip_ws();
        if (pos_ != s_.size()) return fail("unexpected data after the JSON value");
        return v;
    }

private:
    Status fail(std::string_view what) const {
        return {ErrorCode::InvalidArgument, std::format("invalid JSON at byte {}: {}", pos_, what)};
    }
    void skip_ws() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\n' || s_[pos_] == '\r')) ++pos_;
    }
    bool literal(std::string_view word) {
        if (s_.substr(pos_, word.size()) != word) return false;
        pos_ += word.size();
        return true;
    }

    Status value(Json& out, int depth) {
        if (depth > max_depth_) return fail("nested too deeply");
        if (pos_ >= s_.size()) return fail("unexpected end");
        switch (s_[pos_]) {
        case '{': return object(out, depth);
        case '[': return array(out, depth);
        case '"': {
            std::string str;
            if (Status st = string(str); !st) return st;
            out = Json(std::move(str));
            return {};
        }
        case 't': if (literal("true")) { out = Json(true); return {}; } return fail("invalid literal");
        case 'f': if (literal("false")) { out = Json(false); return {}; } return fail("invalid literal");
        case 'n': if (literal("null")) { out = Json(); return {}; } return fail("invalid literal");
        default: return number(out);
        }
    }

    Status object(Json& out, int depth) {
        ++pos_; // '{'
        JsonObject o;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            out = Json(std::move(o));
            return {};
        }
        while (true) {
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != '"') return fail("expected a string key");
            std::string key;
            if (Status st = string(key); !st) return st;
            for (const auto& [k, v] : o)
                if (k == key) return fail("duplicate key '" + key + "'");
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':') return fail("expected ':'");
            ++pos_;
            skip_ws();
            Json v;
            if (Status st = value(v, depth + 1); !st) return st;
            o.emplace_back(std::move(key), std::move(v));
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < s_.size() && s_[pos_] == '}') {
                ++pos_;
                out = Json(std::move(o));
                return {};
            }
            return fail("expected ',' or '}'");
        }
    }

    Status array(Json& out, int depth) {
        ++pos_; // '['
        JsonArray a;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            out = Json(std::move(a));
            return {};
        }
        while (true) {
            skip_ws();
            Json v;
            if (Status st = value(v, depth + 1); !st) return st;
            a.push_back(std::move(v));
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < s_.size() && s_[pos_] == ']') {
                ++pos_;
                out = Json(std::move(a));
                return {};
            }
            return fail("expected ',' or ']'");
        }
    }

    static void append_utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    bool hex4(std::uint32_t& v) {
        if (pos_ + 4 > s_.size()) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<std::uint32_t>(c - 'A' + 10);
            else return false;
        }
        return true;
    }

    /// Validates one UTF-8 sequence starting at pos_ (strict: no overlongs, no surrogates).
    bool utf8_sequence(std::string& out) {
        const auto b0 = static_cast<unsigned char>(s_[pos_]);
        int n = 0;
        std::uint32_t cp = 0;
        if (b0 >= 0xC2 && b0 <= 0xDF) { n = 1; cp = b0 & 0x1F; }
        else if (b0 >= 0xE0 && b0 <= 0xEF) { n = 2; cp = b0 & 0x0F; }
        else if (b0 >= 0xF0 && b0 <= 0xF4) { n = 3; cp = b0 & 0x07; }
        else return false;
        if (pos_ + static_cast<std::size_t>(n) >= s_.size()) return false; // truncated sequence
        for (int i = 1; i <= n; ++i) {
            const auto b = static_cast<unsigned char>(s_[pos_ + static_cast<std::size_t>(i)]);
            if ((b & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (b & 0x3F);
        }
        if ((n == 2 && cp < 0x800) || (n == 3 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        out.append(s_.substr(pos_, static_cast<std::size_t>(n) + 1));
        pos_ += static_cast<std::size_t>(n) + 1;
        return true;
    }

    Status string(std::string& out) {
        ++pos_; // '"'
        while (true) {
            if (pos_ >= s_.size()) return fail("unterminated string");
            const auto c = static_cast<unsigned char>(s_[pos_]);
            if (c == '"') {
                ++pos_;
                return {};
            }
            if (c < 0x20) return fail("control character in string");
            if (c == '\\') {
                ++pos_;
                if (pos_ >= s_.size()) return fail("unterminated escape");
                const char e = s_[pos_++];
                switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    std::uint32_t cp = 0;
                    if (!hex4(cp)) return fail("invalid \\u escape");
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        std::uint32_t low = 0;
                        if (pos_ + 2 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') return fail("unpaired surrogate");
                        pos_ += 2;
                        if (!hex4(low) || low < 0xDC00 || low > 0xDFFF) return fail("unpaired surrogate");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return fail("unpaired surrogate");
                    }
                    append_utf8(out, cp);
                    break;
                }
                default: return fail("invalid escape");
                }
                continue;
            }
            if (c < 0x80) {
                out += static_cast<char>(c);
                ++pos_;
                continue;
            }
            if (!utf8_sequence(out)) return fail("invalid UTF-8");
        }
    }

    Status number(Json& out) {
        const std::size_t start = pos_;
        bool integral = true;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size()) return fail("invalid number");
        if (s_[pos_] == '0') {
            ++pos_;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        } else {
            return fail("unexpected character");
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            integral = false;
            ++pos_;
            const std::size_t digits = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
            if (pos_ == digits) return fail("invalid number");
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            integral = false;
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            const std::size_t digits = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
            if (pos_ == digits) return fail("invalid number");
        }
        const char* b = s_.data() + start;
        const char* e = s_.data() + pos_;
        if (integral) {
            std::int64_t i = 0;
            const auto [p, ec] = std::from_chars(b, e, i);
            if (ec == std::errc{} && p == e) {
                out = Json(i);
                return {};
            }
        }
        double d = 0;
        const auto [p, ec] = std::from_chars(b, e, d);
        if (ec != std::errc{} || p != e || !std::isfinite(d)) return fail("number out of range");
        out = Json(d);
        return {};
    }

    std::string_view s_;
    std::size_t pos_ = 0;
    int max_depth_;
};

} // namespace

std::string Json::dump() const {
    std::string out;
    write(out, *this);
    return out;
}

Result<Json> Json::parse(std::string_view text, ParseLimits limits) {
    if (text.size() > limits.max_bytes) return Status{ErrorCode::LimitExceeded, "JSON document too large"};
    return Parser(text, limits.max_depth).document();
}

bool operator==(const Json& a, const Json& b) {
    if (a.is_number() && b.is_number()) {
        if (a.is_int() && b.is_int()) return a.as_int() == b.as_int();
        if (!a.is_int() && !b.is_int()) return a.as_number() == b.as_number();
        return false; // an integer and a fraction/exponent number are different JSON values here
    }
    if (a.kind() != b.kind()) return false;
    switch (a.kind()) {
    case Json::Kind::Null: return true;
    case Json::Kind::Bool: return a.as_bool() == b.as_bool();
    case Json::Kind::String: return a.as_string() == b.as_string();
    case Json::Kind::Array: return a.as_array() == b.as_array();
    case Json::Kind::Object: return a.as_object() == b.as_object();
    default: return false;
    }
}

} // namespace msix::server
