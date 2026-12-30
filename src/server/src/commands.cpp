// Command-line splitting, argument validation and durations.
#include "msix/server/commands.hpp"

#include "msix/server/access.hpp"

#include <charconv>
#include <format>

namespace msix::server {

namespace {

constexpr std::size_t kMaxLine = 1024;
constexpr std::size_t kMaxWords = 64;
constexpr std::int64_t kMaxDurationSeconds = 365LL * 24 * 3600;

bool valid_word(std::string_view w) {
    if (w.empty() || w.size() > 32 || !(w.front() >= 'a' && w.front() <= 'z')) return false;
    for (char c : w)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
    return true;
}

} // namespace

Result<std::vector<std::string>> split_command_line(std::string_view line) {
    if (line.size() > kMaxLine) return Status{ErrorCode::LimitExceeded, "command line longer than 1024 bytes"};
    std::vector<std::string> words;
    std::string current;
    bool in_word = false, quoted = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        const auto u = static_cast<unsigned char>(c);
        if ((u < 0x20 && c != '\t') || u == 0x7F) return Status{ErrorCode::InvalidArgument, "control character in command line"};
        if (quoted) {
            if (c == '\\' && i + 1 < line.size() && (line[i + 1] == '"' || line[i + 1] == '\\')) {
                current += line[++i];
            } else if (c == '"') {
                quoted = false;
            } else {
                current += c;
            }
            continue;
        }
        if (c == ' ' || c == '\t') {
            if (in_word) {
                words.push_back(std::move(current));
                current.clear();
                in_word = false;
            }
            continue;
        }
        in_word = true;
        if (c == '"') quoted = true;
        else current += c;
        if (words.size() >= kMaxWords) return Status{ErrorCode::LimitExceeded, "more than 64 words"};
    }
    if (quoted) return Status{ErrorCode::InvalidArgument, "unterminated quote"};
    if (in_word) words.push_back(std::move(current));
    if (words.size() > kMaxWords) return Status{ErrorCode::LimitExceeded, "more than 64 words"};
    return words;
}

Result<std::chrono::seconds> parse_duration(std::string_view text) {
    if (text.empty() || text.size() > 32) return Status{ErrorCode::InvalidArgument, "invalid duration"};
    std::int64_t total = 0;
    std::size_t i = 0;
    while (i < text.size()) {
        std::size_t j = i;
        while (j < text.size() && text[j] >= '0' && text[j] <= '9') ++j;
        if (j == i || j == text.size()) return Status{ErrorCode::InvalidArgument, "invalid duration '" + std::string(text) + "' (use 30s, 10m, 2h, 7d)"};
        std::int64_t n = 0;
        const auto [p, ec] = std::from_chars(text.data() + i, text.data() + j, n);
        if (ec != std::errc{} || n > kMaxDurationSeconds) return Status{ErrorCode::InvalidArgument, "duration too long"};
        std::int64_t unit = 0;
        switch (text[j]) {
        case 's': unit = 1; break;
        case 'm': unit = 60; break;
        case 'h': unit = 3600; break;
        case 'd': unit = 86400; break;
        default: return Status{ErrorCode::InvalidArgument, "invalid duration '" + std::string(text) + "' (use 30s, 10m, 2h, 7d)"};
        }
        total += n * unit;
        if (total > kMaxDurationSeconds) return Status{ErrorCode::InvalidArgument, "duration longer than 365 days"};
        i = j + 1;
    }
    if (total < 1) return Status{ErrorCode::InvalidArgument, "duration must be at least 1 second"};
    return std::chrono::seconds(total);
}

std::string format_duration(std::chrono::seconds d) {
    std::int64_t s = d.count();
    if (s <= 0) return "0s";
    std::string out;
    const std::int64_t days = s / 86400, hours = s / 3600 % 24, minutes = s / 60 % 60, secs = s % 60;
    if (days) out += std::to_string(days) + "d";
    if (hours) out += std::to_string(hours) + "h";
    if (minutes) out += std::to_string(minutes) + "m";
    if (secs) out += std::to_string(secs) + "s";
    return out;
}

Status validate_command_spec(const CommandSpec& spec) {
    auto words = split_command_line(spec.name);
    if (!words || words.value().empty() || words.value().size() > 3) return {ErrorCode::InvalidArgument, "command name must be one to three words"};
    for (const auto& w : words.value())
        if (!valid_word(w)) return {ErrorCode::InvalidArgument, "invalid command name '" + spec.name + "'"};
    std::string normalized;
    for (const auto& w : words.value()) normalized += (normalized.empty() ? "" : " ") + w;
    if (normalized != spec.name) return {ErrorCode::InvalidArgument, "command name '" + spec.name + "' must use single spaces"};
    if (spec.description.size() > 256) return {ErrorCode::InvalidArgument, "description longer than 256 characters"};
    if (spec.permission.empty()) {
        if (spec.name != "help") return {ErrorCode::InvalidArgument, "command '" + spec.name + "' needs a permission"};
    } else if (!valid_permission(spec.permission)) {
        return {ErrorCode::InvalidArgument, "invalid permission '" + spec.permission + "'"};
    }
    if (spec.args.size() > 16) return {ErrorCode::InvalidArgument, "more than 16 arguments"};
    bool optional_seen = false;
    for (std::size_t i = 0; i < spec.args.size(); ++i) {
        const auto& a = spec.args[i];
        if (!valid_word(a.name)) return {ErrorCode::InvalidArgument, "invalid argument name '" + a.name + "'"};
        for (std::size_t k = 0; k < i; ++k)
            if (spec.args[k].name == a.name) return {ErrorCode::InvalidArgument, "duplicate argument '" + a.name + "'"};
        if (a.type == ArgType::Text && i + 1 != spec.args.size()) return {ErrorCode::InvalidArgument, "a text argument must be last"};
        if (!a.required) optional_seen = true;
        else if (optional_seen) return {ErrorCode::InvalidArgument, "required argument '" + a.name + "' after an optional one"};
        if (a.min > a.max) return {ErrorCode::InvalidArgument, "argument '" + a.name + "': min > max"};
    }
    return {};
}

std::string command_usage(const CommandSpec& spec) {
    std::string out = spec.name;
    for (const auto& a : spec.args) {
        const std::string label = a.name + (a.type == ArgType::Text ? "..." : "");
        out += a.required ? " <" + label + ">" : " [" + label + "]";
    }
    return out;
}

Result<CommandArgs> parse_command_args(const CommandSpec& spec, const std::vector<std::string>& words) {
    CommandArgs out;
    std::size_t w = 0;
    const auto usage = [&] { return " (usage: " + command_usage(spec) + ")"; };
    for (const auto& a : spec.args) {
        if (w >= words.size()) {
            if (a.required) return Status{ErrorCode::InvalidArgument, "missing argument '" + a.name + "'" + usage()};
            continue;
        }
        CommandArgs::Item item;
        const std::string& word = words[w];
        switch (a.type) {
        case ArgType::Text: {
            std::string text;
            for (std::size_t k = w; k < words.size(); ++k) {
                text += (k == w ? "" : " ") + words[k];
                item.words.push_back(words[k]);
            }
            if (text.size() > 512) return Status{ErrorCode::InvalidArgument, "'" + a.name + "' longer than 512 characters"};
            item.text = std::move(text);
            w = words.size();
            out.set(a.name, std::move(item));
            continue;
        }
        case ArgType::Word:
            if (word.empty() || word.size() > 256) return Status{ErrorCode::InvalidArgument, "'" + a.name + "' must be 1-256 characters"};
            break;
        case ArgType::Integer: {
            std::int64_t n = 0;
            const auto [p, ec] = std::from_chars(word.data(), word.data() + word.size(), n);
            if (ec != std::errc{} || p != word.data() + word.size())
                return Status{ErrorCode::InvalidArgument, "'" + a.name + "' must be an integer" + usage()};
            if (n < a.min || n > a.max)
                return Status{ErrorCode::InvalidArgument, std::format("'{}' must be between {} and {}", a.name, a.min, a.max)};
            item.integer = n;
            break;
        }
        case ArgType::Identity:
            if (!valid_identity(word))
                return Status{ErrorCode::InvalidArgument, "'" + a.name + "' must be an identity like steam:123 (got '" + word.substr(0, 80) + "')"};
            break;
        case ArgType::Duration: {
            auto d = parse_duration(word);
            if (!d) {
                // An optional duration that does not parse is left out, and the word is
                // taken by the next argument (e.g. "ban add steam:1 cheating"), unless it
                // starts with a digit: "400d" or "30M" is a mistyped duration, not a word
                // of the reason (it would turn a timed ban into a permanent one).
                if (!a.required && !(word.front() >= '0' && word.front() <= '9')) continue;
                return Status{ErrorCode::InvalidArgument, "'" + a.name + "': " + d.error().message()};
            }
            item.duration = d.value();
            break;
        }
        }
        item.text = word;
        out.set(a.name, std::move(item));
        ++w;
    }
    if (w < words.size()) return Status{ErrorCode::InvalidArgument, "too many arguments" + usage()};
    return out;
}

} // namespace msix::server
