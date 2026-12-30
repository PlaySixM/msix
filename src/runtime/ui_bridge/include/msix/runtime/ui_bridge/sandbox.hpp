// MSix UI bridge: launching the UI-host process inside an isolation boundary (C003 phase 2).
//
// Windows mechanisms, all documented and supported (docs/runtime/UI_ISOLATION_REPORT.md):
//   - AppContainer (CreateAppContainerProfile + PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES):
//     a separate security principal; denied the user's files, registry, credentials, other
//     processes and named objects unless explicitly granted. The REQUIRED shipping level.
//   - Less-privileged AppContainer (LPAC, ALL_APPLICATION_PACKAGES opt-out): stricter still.
//   - Low integrity (lowered token): blocks writes "up" and UIPI messages, but NOT reads of
//     the user's files or registry. Evaluated for comparison only; insufficient on its own.
//   - Job object: kill-on-close, one active process, memory limit, UI restrictions (USER
//     handles, global atoms, clipboard, system parameters, desktop, exit Windows).
// Only explicitly listed handles are inherited (PROC_THREAD_ATTRIBUTE_HANDLE_LIST).
#pragma once

#include "msix/runtime/sdk/errors.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <filesystem>
#include <string>
#include <vector>

namespace msix::rt::ui {

enum class Isolation {
    none,                     ///< same token as the caller (Medium): no boundary
    low_integrity,            ///< Low integrity level only
    low_integrity_restricted, ///< Low integrity, privileges removed, job UI limits
    appcontainer,             ///< AppContainer, no capabilities, job UI limits (shipping level)
    appcontainer_lpac,        ///< less-privileged AppContainer, job UI limits
};

[[nodiscard]] const char* isolation_name(Isolation i) noexcept;

struct LaunchSpec {
    std::filesystem::path executable;       ///< absolute
    std::wstring arguments;                 ///< appended after the quoted executable path
    std::vector<HANDLE> inherit;            ///< the only handles the child inherits
    Isolation isolation = Isolation::appcontainer;
    /// AppContainer moniker, REQUIRED for AppContainer and LPAC: one per product and trust domain
    /// (e.g. "vendor.game.ui.menus"). Never shared between products: the SID, the profile folder
    /// (web storage) and every folder granted to it would be shared too.
    std::wstring container_name;
    bool job_ui_limits = true;              ///< JOB_OBJECT_UILIMIT_* (ignored for Isolation::none)
    bool private_desktop = true;            ///< run on a new hidden desktop (ignored for Isolation::none)
    std::size_t job_memory_limit = 2ull << 30;       ///< per-process commit limit; 0 = none
    std::size_t job_total_memory_limit = 4ull << 30; ///< whole job; 0 = none
    DWORD job_active_processes = 64;        ///< 0 = no limit; CEF needs several; 1 for probes
    DWORD job_cpu_rate_percent = 0;         ///< hard CPU cap for the job (1..100); 0 = none
    /// Extra "NAME=value" variables. The child gets only these and a minimal system set
    /// (SystemRoot, windir, SystemDrive, PATH to System32...), never the game's environment.
    std::vector<std::wstring> environment;
};

/// A launched process with its job. Closing the job (destructor) kills the process.
class Launched {
public:
    Launched() = default;
    Launched(const Launched&) = delete;
    Launched& operator=(const Launched&) = delete;
    Launched(Launched&& o) noexcept;
    Launched& operator=(Launched&& o) noexcept;
    ~Launched();

    [[nodiscard]] HANDLE process() const noexcept { return process_; }
    [[nodiscard]] DWORD pid() const noexcept { return pid_; }
    [[nodiscard]] bool running() const noexcept;
    /// Waits up to `ms` for exit; returns true if exited.
    bool wait(DWORD ms) const noexcept;
    /// Terminates through the job (all processes in it) and waits up to 5 s for exit.
    void kill() noexcept;
    /// Terminates through the job without waiting (safe from any thread).
    void kill_async() noexcept;
    [[nodiscard]] DWORD exit_code() const noexcept;

private:
    friend Result<Launched> launch(const LaunchSpec&);
    HANDLE process_ = nullptr, job_ = nullptr;
    HDESK desktop_ = nullptr;
    DWORD pid_ = 0;
};

/// Holds the executable open (deny write and delete, no reparse points) until it is mapped,
/// creates the process suspended on a private desktop with a minimal environment, assigns it to
/// the job, then resumes it (so it never runs outside the job). Failure codes: E_INVALID_ARGUMENT, E_NOT_FOUND, E_UNSUPPORTED (boundary
/// could not be established: never falls back to a weaker level), E_INTERNAL.
[[nodiscard]] Result<Launched> launch(const LaunchSpec& spec);

/// The AppContainer SID string for `name` (creating the profile if needed).
[[nodiscard]] Result<std::wstring> appcontainer_sid(const std::wstring& name, const std::wstring& display);
/// Deletes the AppContainer profile `name` (test cleanup).
Status delete_appcontainer(const std::wstring& name);
/// Installer-time step: grants the AppContainer read+execute on `directory` (inherited). The
/// directory must be installer/administrator-owned in production (spec §12).
Status grant_appcontainer_read_execute(const std::filesystem::path& directory, const std::wstring& container_name);

/// Integrity RID and AppContainer flag of a process token (for verification).
struct TokenFacts {
    DWORD integrity_rid = 0;
    bool appcontainer = false;
    bool lpac = false;
};
[[nodiscard]] Result<TokenFacts> token_facts(HANDLE process);

/// DEVELOPMENT AND TESTS ONLY: copies `executable` into a fresh folder under %TEMP% that only
/// the AppContainer `container_name` (and the user) may read, standing in for the installer
/// step. Returns the copied executable. Remove the folder with remove_staged().
[[nodiscard]] Result<std::filesystem::path> stage_for_appcontainer(const std::filesystem::path& executable,
                                                                   const std::wstring& container_name);
void remove_staged(const std::filesystem::path& staged_executable) noexcept;

} // namespace msix::rt::ui
