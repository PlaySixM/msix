// Library version, ABI tag and enum names.
#include "msix/server/commands.hpp"
#include "msix/server/log.hpp"
#include "msix/server/monitor.hpp"
#include "msix/server/status.hpp"

namespace msix::server {

ApiVersion library_version() noexcept {
    return {MSIX_SERVER_VERSION_MAJOR, MSIX_SERVER_VERSION_MINOR, MSIX_SERVER_VERSION_PATCH};
}

const char* to_string(ErrorCode e) noexcept {
    switch (e) {
    case ErrorCode::None: return "none";
    case ErrorCode::InvalidArgument: return "invalid-argument";
    case ErrorCode::InvalidConfig: return "invalid-config";
    case ErrorCode::NotFound: return "not-found";
    case ErrorCode::AlreadyExists: return "already-exists";
    case ErrorCode::PermissionDenied: return "permission-denied";
    case ErrorCode::Unauthenticated: return "unauthenticated";
    case ErrorCode::InvalidState: return "invalid-state";
    case ErrorCode::LimitExceeded: return "limit-exceeded";
    case ErrorCode::IoError: return "io-error";
    case ErrorCode::Unavailable: return "unavailable";
    case ErrorCode::Internal: return "internal";
    }
    return "?";
}

const char* to_string(ServerState s) noexcept {
    switch (s) {
    case ServerState::Stopped: return "stopped";
    case ServerState::Starting: return "starting";
    case ServerState::Running: return "running";
    case ServerState::Stopping: return "stopping";
    case ServerState::Failed: return "failed";
    }
    return "?";
}

const char* to_string(Health h) noexcept {
    switch (h) {
    case Health::Ok: return "ok";
    case Health::Degraded: return "degraded";
    case Health::Unhealthy: return "unhealthy";
    }
    return "?";
}

const char* to_string(InvocationSource s) noexcept {
    switch (s) {
    case InvocationSource::Console: return "console";
    case InvocationSource::Api: return "api";
    case InvocationSource::Game: return "game";
    case InvocationSource::Internal: return "internal";
    }
    return "?";
}

const char* to_string(LogLevel l) noexcept {
    switch (l) {
    case LogLevel::Trace: return "trace";
    case LogLevel::Debug: return "debug";
    case LogLevel::Info: return "info";
    case LogLevel::Warning: return "warning";
    case LogLevel::Error: return "error";
    case LogLevel::Critical: return "critical";
    }
    return "?";
}

Result<LogLevel> parse_log_level(std::string_view text) {
    for (auto l : {LogLevel::Trace, LogLevel::Debug, LogLevel::Info, LogLevel::Warning, LogLevel::Error, LogLevel::Critical})
        if (text == to_string(l)) return l;
    return Status{ErrorCode::InvalidArgument, "unknown log level '" + std::string(text) +
                                                  "' (trace, debug, info, warning, error, critical)"};
}

} // namespace msix::server

static_assert(MSIX_SERVER_VERSION_MAJOR == 0 && MSIX_SERVER_VERSION_MINOR == 1,
              "rename the DLL ABI tag msix_server_abi_0_1 (export.hpp) for a new ABI version");
extern "C" int msix_server_abi_0_1() noexcept { return MSIX_SERVER_VERSION_PATCH; }
