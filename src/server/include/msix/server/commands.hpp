// Administrative commands: specification, argument parsing and results.
//
// A command line is split into words at spaces; double quotes group words ("a b"), and
// inside quotes \" and \\ escape. Command names are one to three words ("ban add").
// The registry matches the longest registered name, validates the arguments against
// the specification, checks the permission, then calls the handler.
#pragma once

#include "msix/server/export.hpp"
#include "msix/server/json.hpp"
#include "msix/server/status.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace msix::server {

enum class ArgType : std::uint8_t {
    Word,      ///< One word (1-256 characters).
    Integer,   ///< A decimal integer within [min, max].
    Identity,  ///< "provider:id" (see valid_identity).
    Duration,  ///< "30s", "10m", "2h", "7d" (or combinations like "1h30m"), at most 365 days.
    Text,      ///< The rest of the line (must be last).
};

struct ArgSpec {
    std::string name;
    ArgType type = ArgType::Word;
    bool required = true;
    std::string description;
    std::int64_t min = INT64_MIN, max = INT64_MAX;  ///< Integer bounds.
};

struct CommandSpec {
    std::string name;          ///< One to three words, each 1-32 lower-case letters, digits, '_' or '-'.
    std::string description;
    std::string permission;    ///< Required permission. Empty only for "help".
    std::vector<ArgSpec> args; ///< Required arguments before optional ones; Text last.
};

enum class InvocationSource : std::uint8_t { Console, Api, Game, Internal };
[[nodiscard]] MSIX_SERVER_API const char* to_string(InvocationSource s) noexcept;

/// Who runs a command.
struct Invoker {
    std::string identity;      ///< Checked against the access control.
    InvocationSource source = InvocationSource::Console;
    std::string address;       ///< Remote address for API and game invokers (logging only).
};

/// Parsed and validated arguments.
class CommandArgs {
public:
    [[nodiscard]] bool has(std::string_view name) const { return values_.find(std::string(name)) != values_.end(); }
    [[nodiscard]] const std::string& text(std::string_view name) const {
        static const std::string empty;
        auto it = values_.find(std::string(name));
        return it == values_.end() ? empty : it->second.text;
    }
    [[nodiscard]] std::int64_t integer(std::string_view name, std::int64_t fallback = 0) const {
        auto it = values_.find(std::string(name));
        return it == values_.end() ? fallback : it->second.integer;
    }
    [[nodiscard]] std::chrono::seconds duration(std::string_view name, std::chrono::seconds fallback = {}) const {
        auto it = values_.find(std::string(name));
        return it == values_.end() ? fallback : it->second.duration;
    }
    /// For a Text argument: the original words, unchanged (quoting already removed).
    /// Use this, not text(), to pass the words on to something that splits them again.
    [[nodiscard]] const std::vector<std::string>& words(std::string_view name) const {
        static const std::vector<std::string> empty;
        auto it = values_.find(std::string(name));
        return it == values_.end() ? empty : it->second.words;
    }
    struct Item {
        std::string text;
        std::int64_t integer = 0;
        std::chrono::seconds duration{0};
        std::vector<std::string> words;
    };
    void set(std::string name, Item item) { values_[std::move(name)] = std::move(item); }

private:
    std::map<std::string, Item> values_;
};

/// The outcome of a command: a message for people and structured data for programs.
struct CommandResult {
    ErrorCode code = ErrorCode::None;
    std::string message;
    Json data;
    [[nodiscard]] bool ok() const noexcept { return code == ErrorCode::None; }
    static CommandResult success(std::string message, Json data = {}) { return {ErrorCode::None, std::move(message), std::move(data)}; }
    static CommandResult failure(ErrorCode code, std::string message) { return {code, std::move(message), {}}; }
};

using CommandHandler = std::function<CommandResult(const Invoker& invoker, const CommandArgs& args)>;

/// Splits a command line into words (quotes and escapes as described above). Rejects
/// control characters, unterminated quotes, lines over 1024 bytes and more than 64 words.
[[nodiscard]] MSIX_SERVER_API Result<std::vector<std::string>> split_command_line(std::string_view line);
/// Parses a duration ("90s", "5m", "1h30m", "7d"); at most 365 days, at least 1 s.
[[nodiscard]] MSIX_SERVER_API Result<std::chrono::seconds> parse_duration(std::string_view text);
[[nodiscard]] MSIX_SERVER_API std::string format_duration(std::chrono::seconds d);
/// Checks a specification (names, argument order). Used by register_command.
[[nodiscard]] MSIX_SERVER_API Status validate_command_spec(const CommandSpec& spec);
/// Validates `words` (the words after the command name) against `spec`.
[[nodiscard]] MSIX_SERVER_API Result<CommandArgs> parse_command_args(const CommandSpec& spec, const std::vector<std::string>& words);
/// "name <required> [optional] [text...]"
[[nodiscard]] MSIX_SERVER_API std::string command_usage(const CommandSpec& spec);

} // namespace msix::server
