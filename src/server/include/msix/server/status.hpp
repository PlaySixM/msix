// Error reporting for the server management framework.
#pragma once

#include "msix/server/export.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace msix::server {

enum class ErrorCode : std::uint8_t {
    None,
    InvalidArgument,   ///< Malformed input: name, identity, command argument, request body.
    InvalidConfig,     ///< Configuration missing, malformed or out of range.
    NotFound,          ///< Unknown command, session, role, resource, ban.
    AlreadyExists,     ///< Duplicate command, role, ban or allowlist entry.
    PermissionDenied,  ///< The identity lacks the permission.
    Unauthenticated,   ///< No or invalid credentials (management API).
    InvalidState,      ///< Not allowed in the current server state.
    LimitExceeded,     ///< Rate limit, size limit, capacity.
    IoError,           ///< A file or socket operation failed.
    Unavailable,       ///< A provider is not connected, or the server did not answer in time.
    Internal,          ///< A bug or an unexpected exception; details are logged, not returned.
};

[[nodiscard]] MSIX_SERVER_API const char* to_string(ErrorCode e) noexcept;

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

/// A value or a Status describing why there is none. A Result built from an OK Status
/// holds an InvalidState error; value() throws std::bad_optional_access without a value.
template <class T>
class Result {
public:
    Result(T value) : value_(std::move(value)) {}
    Result(Status error) : error_(error.ok() ? Status{ErrorCode::InvalidState, "result holds no value"} : std::move(error)) {}
    Result(ErrorCode code, std::string message = {})
        : error_(code == ErrorCode::None ? ErrorCode::InvalidState : code, std::move(message)) {}
    [[nodiscard]] bool ok() const noexcept { return value_.has_value(); }
    explicit operator bool() const noexcept { return ok(); }
    [[nodiscard]] T& value() & { return value_.value(); }
    [[nodiscard]] const T& value() const& { return value_.value(); }
    [[nodiscard]] T&& value() && { return std::move(value_.value()); }
    [[nodiscard]] const Status& error() const noexcept { return error_; }

private:
    std::optional<T> value_;
    Status error_;
};

} // namespace msix::server
