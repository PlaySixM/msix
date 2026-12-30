// Error reporting for the scripting framework.
#pragma once

#include "msix/scripting/export.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace msix::script {

enum class ErrorCode : std::uint8_t {
    None,
    InvalidArgument,    ///< Bad input from the host (name, path, configuration).
    InvalidManifest,    ///< resource.toml missing, malformed or invalid.
    NotFound,           ///< Unknown resource, command, export or file.
    AlreadyExists,      ///< Duplicate resource id, command, export or function name.
    DependencyMissing,  ///< A declared dependency is not available.
    DependencyVersion,  ///< A dependency's version does not satisfy the constraint.
    DependencyCycle,    ///< Dependencies form a cycle.
    DependencyFailed,   ///< A dependency could not be started.
    InvalidState,       ///< Operation not allowed in the resource's current state.
    PermissionDenied,   ///< The resource lacks the permission for this operation.
    PathRejected,       ///< A path escapes the resource directory or is not allowed.
    ScriptError,        ///< A script raised an error (syntax or runtime).
    LimitExceeded,      ///< Instruction, time, memory, size or count limit reached.
    UnsupportedRuntime, ///< The manifest names a runtime that is not available.
    IoError,            ///< A file could not be read.
};

[[nodiscard]] MSIX_SCRIPTING_API const char* to_string(ErrorCode e) noexcept;

/// Success, or an error code with a human-readable message.
class Status {
public:
    Status() = default;
    Status(ErrorCode code, std::string message = {}) : code_(code), message_(std::move(message)) {}
    [[nodiscard]] bool ok() const noexcept { return code_ == ErrorCode::None; }
    explicit operator bool() const noexcept { return ok(); }
    [[nodiscard]] ErrorCode code() const noexcept { return code_; }
    [[nodiscard]] const std::string& message() const noexcept { return message_; }

private:
    ErrorCode code_ = ErrorCode::None;
    std::string message_;
};

/// A value or a Status describing why there is none.
template <class T>
class Result {
public:
    Result(T value) : value_(std::move(value)) {}
    /// An OK status carries no value: it becomes an InvalidState error (audit A-L3).
    Result(Status error) : error_(error.ok() ? Status{ErrorCode::InvalidState, "result holds no value"} : std::move(error)) {}
    Result(ErrorCode code, std::string message = {})
        : error_(code == ErrorCode::None ? ErrorCode::InvalidState : code, std::move(message)) {}
    [[nodiscard]] bool ok() const noexcept { return value_.has_value(); }
    explicit operator bool() const noexcept { return ok(); }
    /// Throws std::bad_optional_access when there is no value (check ok() first).
    [[nodiscard]] T& value() & { return value_.value(); }
    [[nodiscard]] const T& value() const& { return value_.value(); }
    [[nodiscard]] T&& value() && { return std::move(value_.value()); }
    [[nodiscard]] const Status& error() const noexcept { return error_; }

private:
    std::optional<T> value_;
    Status error_;
};

} // namespace msix::script
