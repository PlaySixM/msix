#include "util.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <format>

#if defined(_WIN32)
#include <windows.h>
#include <bcrypt.h>
#else
#include <openssl/evp.h>
#include <sys/random.h>
#include <cerrno>
#include <cstdlib>
#endif

namespace msix::gameplay::detail {

using script::ErrorCode;
using script::Result;
using script::Status;
using script::Value;

std::string sha256_hex(std::string_view data) {
    unsigned char h[32] = {};
#if defined(_WIN32)
    BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
               static_cast<ULONG>(data.size()), h, sizeof(h));
#else
    unsigned int len = 0;
    EVP_Digest(data.data(), data.size(), h, &len, EVP_sha256(), nullptr);
#endif
    std::string out;
    for (unsigned char c : h) out += std::format("{:02x}", c);
    return out;
}

std::string new_uuid() {
    unsigned char b[16] = {};
#if defined(_WIN32)
    const bool ok = BCRYPT_SUCCESS(BCryptGenRandom(nullptr, b, sizeof(b), BCRYPT_USE_SYSTEM_PREFERRED_RNG));
#else
    ssize_t got = -1;
    do got = getrandom(b, sizeof(b), 0);
    while (got < 0 && errno == EINTR);
    const bool ok = got == static_cast<ssize_t>(sizeof(b));
#endif
    if (!ok) {
        // The system RNG does not fail in practice; never fall back to a predictable id.
        std::abort();
    }
    b[6] = static_cast<unsigned char>((b[6] & 0x0F) | 0x40);
    b[8] = static_cast<unsigned char>((b[8] & 0x3F) | 0x80);
    std::string s;
    for (int i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) s += '-';
        s += std::format("{:02x}", b[i]);
    }
    return s;
}

bool valid_uuid(std::string_view s) noexcept {
    if (s.size() != 36) return false;
    for (std::size_t i = 0; i < 36; ++i) {
        const char c = s[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

std::int64_t unix_ms_now() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// ---- JSON writer -------------------------------------------------------------------------------

namespace {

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
            const std::size_t n = utf8_length(s, i);
            if (n == 0) out += "\xEF\xBF\xBD";
            else {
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
        default:
            if (c < 0x20 || c == 0x7F) out += std::format("\\u{:04x}", static_cast<unsigned>(c));
            else out += ch;
        }
    }
    out += '"';
}

void write(std::string& out, const Value& v) {
    switch (v.kind()) {
    case Value::Kind::Nil: out += "null"; break;
    case Value::Kind::Bool: out += v.as_bool() ? "true" : "false"; break;
    case Value::Kind::Int: out += std::to_string(v.as_int()); break;
    case Value::Kind::Number: {
        const double d = v.as_number();
        if (!std::isfinite(d)) out += "null";
        else {
            const std::string t = std::format("{}", d);
            out += t;
            if (t.find_first_of(".eE") == std::string::npos) out += ".0";
        }
        break;
    }
    case Value::Kind::String: write_string(out, v.as_string()); break;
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
            write_string(out, e.key);
            out += ':';
            write(out, e.value);
        }
        out += '}';
        break;
    }
    }
}

// ---- JSON reader -------------------------------------------------------------------------------

class Parser {
public:
    Parser(std::string_view s, int max_depth) : s_(s), max_depth_(max_depth) {}

    Result<Value> document() {
        ws();
        Value v;
        if (Status st = value(v, 0); !st) return st;
        ws();
        if (pos_ != s_.size()) return fail("unexpected data after the value");
        return v;
    }

private:
    Status fail(std::string_view what) const {
        return {ErrorCode::InvalidArgument, std::format("invalid JSON at byte {}: {}", pos_, what)};
    }
    void ws() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\n' || s_[pos_] == '\r')) ++pos_;
    }
    bool lit(std::string_view w) {
        if (s_.substr(pos_, w.size()) != w) return false;
        pos_ += w.size();
        return true;
    }
    Status value(Value& out, int depth) {
        if (depth > max_depth_) return fail("nested too deeply");
        if (pos_ >= s_.size()) return fail("unexpected end");
        switch (s_[pos_]) {
        case '{': {
            ++pos_;
            Value m{Value::Map{}};
            ws();
            if (pos_ < s_.size() && s_[pos_] == '}') {
                ++pos_;
                out = std::move(m);
                return {};
            }
            while (true) {
                ws();
                if (pos_ >= s_.size() || s_[pos_] != '"') return fail("expected a key");
                std::string key;
                if (Status st = str(key); !st) return st;
                if (m.find(key) != nullptr) return fail("duplicate key");
                ws();
                if (pos_ >= s_.size() || s_[pos_] != ':') return fail("expected ':'");
                ++pos_;
                ws();
                Value v;
                if (Status st = value(v, depth + 1); !st) return st;
                m.map_ref().push_back({std::move(key), std::move(v)});
                ws();
                if (pos_ < s_.size() && s_[pos_] == ',') {
                    ++pos_;
                    continue;
                }
                if (pos_ < s_.size() && s_[pos_] == '}') {
                    ++pos_;
                    out = std::move(m);
                    return {};
                }
                return fail("expected ',' or '}'");
            }
        }
        case '[': {
            ++pos_;
            Value::Array a;
            ws();
            if (pos_ < s_.size() && s_[pos_] == ']') {
                ++pos_;
                out = Value(std::move(a));
                return {};
            }
            while (true) {
                ws();
                Value v;
                if (Status st = value(v, depth + 1); !st) return st;
                a.push_back(std::move(v));
                ws();
                if (pos_ < s_.size() && s_[pos_] == ',') {
                    ++pos_;
                    continue;
                }
                if (pos_ < s_.size() && s_[pos_] == ']') {
                    ++pos_;
                    out = Value(std::move(a));
                    return {};
                }
                return fail("expected ',' or ']'");
            }
        }
        case '"': {
            std::string t;
            if (Status st = str(t); !st) return st;
            out = Value(std::move(t));
            return {};
        }
        case 't': if (lit("true")) { out = Value(true); return {}; } return fail("invalid literal");
        case 'f': if (lit("false")) { out = Value(false); return {}; } return fail("invalid literal");
        case 'n': if (lit("null")) { out = Value(); return {}; } return fail("invalid literal");
        default: return number(out);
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
    static void utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) {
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
    Status str(std::string& out) {
        ++pos_;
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
                        std::uint32_t lo = 0;
                        if (pos_ + 2 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') return fail("unpaired surrogate");
                        pos_ += 2;
                        if (!hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return fail("unpaired surrogate");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return fail("unpaired surrogate");
                    }
                    utf8(out, cp);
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
            const std::size_t n = utf8_length(s_, pos_);
            if (n == 0) return fail("invalid UTF-8");
            out.append(s_.substr(pos_, n));
            pos_ += n;
        }
    }
    Status number(Value& out) {
        const std::size_t start = pos_;
        bool integral = true;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size()) return fail("invalid number");
        if (s_[pos_] == '0') ++pos_;
        else if (s_[pos_] >= '1' && s_[pos_] <= '9')
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        else return fail("unexpected character");
        if (pos_ < s_.size() && s_[pos_] == '.') {
            integral = false;
            const std::size_t d = ++pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
            if (pos_ == d) return fail("invalid number");
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            integral = false;
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            const std::size_t d = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
            if (pos_ == d) return fail("invalid number");
        }
        const char* b = s_.data() + start;
        const char* e = s_.data() + pos_;
        if (integral) {
            std::int64_t i = 0;
            const auto [p, ec] = std::from_chars(b, e, i);
            if (ec == std::errc{} && p == e) {
                out = Value(i);
                return {};
            }
        }
        double d = 0;
        const auto [p, ec] = std::from_chars(b, e, d);
        if (ec != std::errc{} || p != e || !std::isfinite(d)) return fail("number out of range");
        out = Value(d);
        return {};
    }

    std::string_view s_;
    std::size_t pos_ = 0;
    int max_depth_;
};

} // namespace

int json_depth(const Value& v) {
    int deepest = 0;
    if (v.is_array()) {
        for (const auto& x : v.as_array()) deepest = std::max(deepest, 1 + json_depth(x));
        return std::max(deepest, 1);
    }
    if (v.is_map()) {
        for (const auto& [k, x] : v.as_map()) deepest = std::max(deepest, 1 + json_depth(x));
        return std::max(deepest, 1);
    }
    return 0;
}

std::string to_json(const Value& v) {
    std::string out;
    write(out, v);
    return out;
}

Result<Value> from_json(std::string_view text, std::size_t max_bytes, int max_depth) {
    if (text.size() > max_bytes) return Status{ErrorCode::LimitExceeded, "JSON document too large"};
    return Parser(text, max_depth).document();
}

} // namespace msix::gameplay::detail
