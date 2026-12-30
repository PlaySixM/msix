// MSix runtime SDK: a small strict JSON reader (header-only, C++20, no dependencies).
//
// For gameplay documents that cross the server/runtime boundary (gameplay_mapping.hpp). Strict
// RFC 8259: no comments, no trailing commas, no leading zeros, UTF-8 validated (overlongs and
// surrogates refused), \u escapes including surrogate pairs, duplicate object keys refused,
// bounded depth and size. Numbers are doubles; is_integer() tells exact integers apart.
#pragma once

#include <charconv>
#include <cmath>
#include <system_error>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace msix::rt::json {

struct Value;
using Object = std::map<std::string, Value, std::less<>>;
using Array = std::vector<Value>;

struct Value {
    std::variant<std::nullptr_t, bool, double, std::string, std::shared_ptr<Array>, std::shared_ptr<Object>> v{nullptr};

    [[nodiscard]] bool is_null() const noexcept { return v.index() == 0; }
    [[nodiscard]] bool is_bool() const noexcept { return v.index() == 1; }
    [[nodiscard]] bool is_number() const noexcept { return v.index() == 2; }
    [[nodiscard]] bool is_string() const noexcept { return v.index() == 3; }
    [[nodiscard]] bool is_array() const noexcept { return v.index() == 4; }
    [[nodiscard]] bool is_object() const noexcept { return v.index() == 5; }
    [[nodiscard]] bool is_integer() const noexcept {
        if (!is_number())
            return false;
        const double d = std::get<2>(v);
        return std::isfinite(d) && std::floor(d) == d && std::fabs(d) <= 9007199254740992.0;
    }
    [[nodiscard]] bool boolean() const { return std::get<1>(v); }
    [[nodiscard]] double number() const { return std::get<2>(v); }
    [[nodiscard]] const std::string& string() const { return std::get<3>(v); }
    [[nodiscard]] const Array& array() const { return *std::get<4>(v); }
    [[nodiscard]] const Object& object() const { return *std::get<5>(v); }
    /// Member of an object, or nullptr.
    [[nodiscard]] const Value* find(std::string_view key) const {
        if (!is_object())
            return nullptr;
        auto it = object().find(key);
        return it == object().end() ? nullptr : &it->second;
    }
};

struct ParseError {
    std::size_t offset = 0;
    const char* what = "";
};

struct Limits {
    std::size_t max_bytes = 1u << 20;
    std::size_t max_depth = 32;
};

namespace detail {

class Parser {
public:
    Parser(std::string_view s, Limits l) : s_(s), lim_(l) {}

    bool run(Value& out, ParseError& err) {
        if (s_.size() > lim_.max_bytes)
            return fail(err, "document too large");
        ws();
        if (!value(out, 0, err))
            return false;
        ws();
        if (i_ != s_.size())
            return fail(err, "trailing characters");
        return true;
    }

private:
    std::string_view s_;
    Limits lim_;
    std::size_t i_ = 0;

    bool fail(ParseError& e, const char* w) {
        e.offset = i_;
        e.what = w;
        return false;
    }
    void ws() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r'))
            ++i_;
    }
    bool lit(std::string_view w) {
        if (s_.substr(i_, w.size()) != w)
            return false;
        i_ += w.size();
        return true;
    }

    bool value(Value& out, std::size_t depth, ParseError& e) {
        if (depth > lim_.max_depth)
            return fail(e, "nesting too deep");
        if (i_ >= s_.size())
            return fail(e, "unexpected end");
        const char c = s_[i_];
        if (c == '{')
            return object(out, depth, e);
        if (c == '[')
            return array(out, depth, e);
        if (c == '"') {
            std::string str;
            if (!string(str, e))
                return false;
            out.v = std::move(str);
            return true;
        }
        if (lit("true")) {
            out.v = true;
            return true;
        }
        if (lit("false")) {
            out.v = false;
            return true;
        }
        if (lit("null")) {
            out.v = nullptr;
            return true;
        }
        return number(out, e);
    }

    bool object(Value& out, std::size_t depth, ParseError& e) {
        ++i_;
        auto obj = std::make_shared<Object>();
        ws();
        if (i_ < s_.size() && s_[i_] == '}') {
            ++i_;
            out.v = obj;
            return true;
        }
        for (;;) {
            ws();
            if (i_ >= s_.size() || s_[i_] != '"')
                return fail(e, "expected a key");
            std::string key;
            if (!string(key, e))
                return false;
            ws();
            if (i_ >= s_.size() || s_[i_] != ':')
                return fail(e, "expected ':'");
            ++i_;
            ws();
            Value v;
            if (!value(v, depth + 1, e))
                return false;
            if (!obj->emplace(std::move(key), std::move(v)).second)
                return fail(e, "duplicate key");
            ws();
            if (i_ < s_.size() && s_[i_] == ',') {
                ++i_;
                continue;
            }
            if (i_ < s_.size() && s_[i_] == '}') {
                ++i_;
                out.v = obj;
                return true;
            }
            return fail(e, "expected ',' or '}'");
        }
    }

    bool array(Value& out, std::size_t depth, ParseError& e) {
        ++i_;
        auto arr = std::make_shared<Array>();
        ws();
        if (i_ < s_.size() && s_[i_] == ']') {
            ++i_;
            out.v = arr;
            return true;
        }
        for (;;) {
            ws();
            Value v;
            if (!value(v, depth + 1, e))
                return false;
            arr->push_back(std::move(v));
            ws();
            if (i_ < s_.size() && s_[i_] == ',') {
                ++i_;
                continue;
            }
            if (i_ < s_.size() && s_[i_] == ']') {
                ++i_;
                out.v = arr;
                return true;
            }
            return fail(e, "expected ',' or ']'");
        }
    }

    static void put_utf8(std::string& o, std::uint32_t cp) {
        if (cp < 0x80) {
            o += static_cast<char>(cp);
        } else if (cp < 0x800) {
            o += static_cast<char>(0xC0 | (cp >> 6));
            o += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            o += static_cast<char>(0xE0 | (cp >> 12));
            o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            o += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            o += static_cast<char>(0xF0 | (cp >> 18));
            o += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            o += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    bool hex4(std::uint32_t& cp, ParseError& e) {
        if (i_ + 4 > s_.size())
            return fail(e, "short \\u escape");
        cp = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = s_[i_++];
            cp <<= 4;
            if (c >= '0' && c <= '9')
                cp |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f')
                cp |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F')
                cp |= static_cast<std::uint32_t>(c - 'A' + 10);
            else
                return fail(e, "bad \\u escape");
        }
        return true;
    }

    bool string(std::string& out, ParseError& e) {
        ++i_; // opening quote
        while (i_ < s_.size()) {
            const auto c = static_cast<unsigned char>(s_[i_]);
            if (c == '"') {
                ++i_;
                return true;
            }
            if (c < 0x20)
                return fail(e, "control character in string");
            if (c == '\\') {
                if (++i_ >= s_.size())
                    return fail(e, "unexpected end");
                const char x = s_[i_++];
                switch (x) {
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
                    if (!hex4(cp, e))
                        return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        std::uint32_t lo = 0;
                        if (!lit("\\u") || !hex4(lo, e) || lo < 0xDC00 || lo > 0xDFFF)
                            return fail(e, "unpaired surrogate");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return fail(e, "unpaired surrogate");
                    }
                    put_utf8(out, cp);
                    break;
                }
                default: return fail(e, "bad escape");
                }
                continue;
            }
            // Raw UTF-8: validate the sequence.
            std::size_t n = c < 0x80 ? 0 : (c >= 0xC2 && c <= 0xDF) ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c >= 0xF0 && c <= 0xF4) ? 3 : 9;
            if (n == 9 || i_ + n >= s_.size())
                return fail(e, "invalid UTF-8");
            for (std::size_t k = 1; k <= n; ++k)
                if ((static_cast<unsigned char>(s_[i_ + k]) & 0xC0) != 0x80)
                    return fail(e, "invalid UTF-8");
            if (n >= 2) {
                const auto c1 = static_cast<unsigned char>(s_[i_ + 1]);
                if ((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 >= 0xA0) || (c == 0xF0 && c1 < 0x90) ||
                    (c == 0xF4 && c1 >= 0x90))
                    return fail(e, "invalid UTF-8");
            }
            out.append(s_.substr(i_, n + 1));
            i_ += n + 1;
        }
        return fail(e, "unterminated string");
    }

    bool number(Value& out, ParseError& e) {
        const std::size_t start = i_;
        if (i_ < s_.size() && s_[i_] == '-')
            ++i_;
        if (i_ >= s_.size() || s_[i_] < '0' || s_[i_] > '9')
            return fail(e, "unexpected character");
        if (s_[i_] == '0') {
            ++i_;
            if (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9')
                return fail(e, "leading zero");
        } else {
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9')
                ++i_;
        }
        if (i_ < s_.size() && s_[i_] == '.') {
            ++i_;
            if (i_ >= s_.size() || s_[i_] < '0' || s_[i_] > '9')
                return fail(e, "bad fraction");
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9')
                ++i_;
        }
        if (i_ < s_.size() && (s_[i_] == 'e' || s_[i_] == 'E')) {
            ++i_;
            if (i_ < s_.size() && (s_[i_] == '+' || s_[i_] == '-'))
                ++i_;
            if (i_ >= s_.size() || s_[i_] < '0' || s_[i_] > '9')
                return fail(e, "bad exponent");
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9')
                ++i_;
        }
        // std::from_chars: independent of the process locale (strtod stops at '.' under a locale
        // with a decimal comma, which would refuse every fractional number).
        const char* first = s_.data() + start;
        const char* last = s_.data() + i_;
        double d = 0;
        const auto r = std::from_chars(first, last, d, std::chars_format::general);
        if (r.ec != std::errc{} || r.ptr != last || !std::isfinite(d))
            return fail(e, "number out of range");
        out.v = d;
        return true;
    }
};

} // namespace detail

/// Parses `text`; on failure returns false and fills `err` (offset and reason).
[[nodiscard]] inline bool parse(std::string_view text, Value& out, ParseError& err, Limits limits = {}) {
    detail::Parser p(text, limits);
    return p.run(out, err);
}

/// Appends `s` as a JSON string literal (quotes and escapes) to `out`.
inline void quote(std::string& out, std::string_view s) {
    static const char* hexd = "0123456789abcdef";
    out += '"';
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c < 0x20) {
            out += "\\u00";
            out += hexd[c >> 4];
            out += hexd[c & 15];
        } else {
            out += static_cast<char>(c);
        }
    }
    out += '"';
}

/// JSON Pointer token escaping (RFC 6901) for paths in diagnostics.
[[nodiscard]] inline std::string pointer_token(std::string_view s) {
    std::string r;
    for (char c : s) {
        if (c == '~')
            r += "~0";
        else if (c == '/')
            r += "~1";
        else
            r += c;
    }
    return r;
}

} // namespace msix::rt::json
