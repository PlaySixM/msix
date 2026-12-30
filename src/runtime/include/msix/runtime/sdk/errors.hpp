// MSix runtime SDK: error translation (header-only, C++20).
//
// Every ABI function returns an int32 msix_rt_result. The SDK keeps that value intact and
// adds names, messages and a small Result<T>. Nothing here throws; exceptions are
// opt-in through throw_if_failed() for consumers that prefer them (e.g. SixM).
#pragma once

#include "msix/runtime/msix_rt_abi.h"

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace msix::rt {

/// Named ABI result codes. Values are the ABI values; unknown codes stay representable.
enum class Errc : std::int32_t {
    ok = MSIX_RT_OK,
    incomplete = MSIX_RT_INCOMPLETE,
    invalid_argument = MSIX_RT_E_INVALID_ARGUMENT,
    version_mismatch = MSIX_RT_E_VERSION_MISMATCH,
    struct_size = MSIX_RT_E_STRUCT_SIZE,
    unsupported = MSIX_RT_E_UNSUPPORTED,
    wrong_thread = MSIX_RT_E_WRONG_THREAD,
    wrong_state = MSIX_RT_E_WRONG_STATE,
    world_unavailable = MSIX_RT_E_WORLD_UNAVAILABLE,
    stale_handle = MSIX_RT_E_STALE_HANDLE,
    not_owned = MSIX_RT_E_NOT_OWNED,
    capacity = MSIX_RT_E_CAPACITY,
    queue_full = MSIX_RT_E_QUEUE_FULL,
    not_found = MSIX_RT_E_NOT_FOUND,
    out_of_memory = MSIX_RT_E_OUT_OF_MEMORY,
    device_lost = MSIX_RT_E_DEVICE_LOST,
    internal = MSIX_RT_E_INTERNAL,
};

[[nodiscard]] constexpr bool succeeded(msix_rt_result r) noexcept { return r >= 0; }
[[nodiscard]] constexpr bool failed(msix_rt_result r) noexcept { return r < 0; }

/// Stable identifier for logs ("E_STALE_HANDLE"). Unknown codes map to "UNKNOWN_SUCCESS"
/// or "UNKNOWN_ERROR" (spec §9: newer peers may return codes we do not know).
[[nodiscard]] constexpr std::string_view result_name(msix_rt_result r) noexcept {
    switch (r) {
    case MSIX_RT_OK: return "OK";
    case MSIX_RT_INCOMPLETE: return "INCOMPLETE";
    case MSIX_RT_E_INVALID_ARGUMENT: return "E_INVALID_ARGUMENT";
    case MSIX_RT_E_VERSION_MISMATCH: return "E_VERSION_MISMATCH";
    case MSIX_RT_E_STRUCT_SIZE: return "E_STRUCT_SIZE";
    case MSIX_RT_E_UNSUPPORTED: return "E_UNSUPPORTED";
    case MSIX_RT_E_WRONG_THREAD: return "E_WRONG_THREAD";
    case MSIX_RT_E_WRONG_STATE: return "E_WRONG_STATE";
    case MSIX_RT_E_WORLD_UNAVAILABLE: return "E_WORLD_UNAVAILABLE";
    case MSIX_RT_E_STALE_HANDLE: return "E_STALE_HANDLE";
    case MSIX_RT_E_NOT_OWNED: return "E_NOT_OWNED";
    case MSIX_RT_E_CAPACITY: return "E_CAPACITY";
    case MSIX_RT_E_QUEUE_FULL: return "E_QUEUE_FULL";
    case MSIX_RT_E_NOT_FOUND: return "E_NOT_FOUND";
    case MSIX_RT_E_OUT_OF_MEMORY: return "E_OUT_OF_MEMORY";
    case MSIX_RT_E_DEVICE_LOST: return "E_DEVICE_LOST";
    case MSIX_RT_E_INTERNAL: return "E_INTERNAL";
    default: return r >= 0 ? "UNKNOWN_SUCCESS" : "UNKNOWN_ERROR";
    }
}

/// A result code plus a short static description of where it was produced. `where` must
/// point to storage with static lifetime (a string literal); Status never allocates.
class Status {
public:
    constexpr Status() noexcept = default;
    constexpr Status(msix_rt_result code, const char* where = "") noexcept : code_(code), where_(where) {}
    constexpr Status(Errc code, const char* where = "") noexcept
        : code_(static_cast<msix_rt_result>(code)), where_(where) {}

    [[nodiscard]] constexpr bool ok() const noexcept { return code_ >= 0; }
    [[nodiscard]] constexpr explicit operator bool() const noexcept { return ok(); }
    [[nodiscard]] constexpr msix_rt_result code() const noexcept { return code_; }
    [[nodiscard]] constexpr Errc errc() const noexcept { return static_cast<Errc>(code_); }
    [[nodiscard]] constexpr const char* where() const noexcept { return where_; }
    [[nodiscard]] constexpr std::string_view name() const noexcept { return result_name(code_); }
    [[nodiscard]] std::string message() const {
        std::string m(name());
        if (where_ != nullptr && *where_ != '\0') {
            m += " (";
            m += where_;
            m += ')';
        }
        return m;
    }
    friend constexpr bool operator==(const Status& a, Errc b) noexcept { return a.errc() == b; }

private:
    msix_rt_result code_ = MSIX_RT_OK;
    const char* where_ = "";
};

/// Exception type for throw_if_failed (opt-in).
class Error : public std::runtime_error {
public:
    explicit Error(const Status& s) : std::runtime_error(s.message()), status_(s) {}
    [[nodiscard]] const Status& status() const noexcept { return status_; }

private:
    Status status_;
};

inline void throw_if_failed(const Status& s) {
    if (!s.ok())
        throw Error(s);
}

/// Value or failure Status. A successful Result always holds a value.
template <typename T>
class [[nodiscard]] Result {
    static_assert(!std::is_reference_v<T>, "Result<T&> is not supported");

public:
    Result(T value) noexcept(std::is_nothrow_move_constructible_v<T>) : value_(std::move(value)) {}
    Result(Status failure) noexcept : status_(failure) {
        if (status_.ok()) // a value-less success is a programming error; report it as internal
            status_ = Status(Errc::internal, "Result: success without a value");
    }
    Result(Errc failure, const char* where = "") noexcept : Result(Status(failure, where)) {}

    [[nodiscard]] bool ok() const noexcept { return value_.has_value(); }
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }
    [[nodiscard]] const Status& status() const noexcept { return status_; }
    [[nodiscard]] T& value() & {
        if (!value_)
            throw Error(status_);
        return *value_;
    }
    [[nodiscard]] const T& value() const& {
        if (!value_)
            throw Error(status_);
        return *value_;
    }
    [[nodiscard]] T&& value() && {
        if (!value_)
            throw Error(status_);
        return std::move(*value_);
    }
    [[nodiscard]] T* operator->() noexcept { return &*value_; }
    [[nodiscard]] const T* operator->() const noexcept { return &*value_; }
    [[nodiscard]] T& operator*() noexcept { return *value_; }
    [[nodiscard]] const T& operator*() const noexcept { return *value_; }

private:
    std::optional<T> value_;
    Status status_{};
};

} // namespace msix::rt
