// MSix UI bridge: isolated process launch (see sandbox.hpp, UI_ISOLATION_REPORT.md).
#include "msix/runtime/ui_bridge/sandbox.hpp"

#include <aclapi.h>
#include <sddl.h>
#include <userenv.h>
#include <bcrypt.h>

#include <memory>
#include <string_view>
#include <utility>

#pragma comment(lib, "userenv.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "bcrypt.lib")

namespace msix::rt::ui {
namespace {

struct HandleCloser {
    void operator()(HANDLE h) const noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
    }
};
using UniqueHandle = std::unique_ptr<void, HandleCloser>;

struct SidFree {
    void operator()(PSID s) const noexcept {
        if (s != nullptr)
            FreeSid(s);
    }
};
using UniqueSid = std::unique_ptr<void, SidFree>;

struct LocalFreer {
    void operator()(void* p) const noexcept {
        if (p != nullptr)
            LocalFree(p);
    }
};

Result<UniqueSid> container_sid(const std::wstring& name, const std::wstring& display) {
    PSID sid = nullptr;
    HRESULT hr = CreateAppContainerProfile(name.c_str(), display.c_str(), display.c_str(), nullptr, 0, &sid);
    if (hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
        hr = DeriveAppContainerSidFromAppContainerName(name.c_str(), &sid);
    if (FAILED(hr) || sid == nullptr)
        return Status(Errc::unsupported, "AppContainer profile could not be created");
    return UniqueSid(sid);
}

// Duplicate of the caller's primary token at Low integrity, optionally with every privilege
// except SeChangeNotify removed (DISABLE_MAX_PRIVILEGE). A restricted or lowered version of the
// caller's own token needs no special privilege for CreateProcessAsUserW.
Result<UniqueHandle> low_token(bool restricted) {
    HANDLE self = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT | TOKEN_ASSIGN_PRIMARY, &self))
        return Status(Errc::internal, "OpenProcessToken");
    UniqueHandle self_h(self);
    HANDLE t = nullptr;
    if (restricted) {
        if (!CreateRestrictedToken(self, DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, 0, nullptr, &t))
            return Status(Errc::unsupported, "CreateRestrictedToken");
    } else if (!DuplicateTokenEx(self, TOKEN_ALL_ACCESS, nullptr, SecurityImpersonation, TokenPrimary, &t)) {
        return Status(Errc::unsupported, "DuplicateTokenEx");
    }
    UniqueHandle token(t);
    PSID low = nullptr;
    if (!ConvertStringSidToSidW(L"S-1-16-4096", &low))
        return Status(Errc::internal, "Low integrity SID");
    std::unique_ptr<void, LocalFreer> low_h(low);
    TOKEN_MANDATORY_LABEL label{};
    label.Label.Attributes = SE_GROUP_INTEGRITY;
    label.Label.Sid = low;
    if (!SetTokenInformation(token.get(), TokenIntegrityLevel, &label,
                             sizeof(label) + GetLengthSid(low)))
        return Status(Errc::unsupported, "SetTokenInformation(TokenIntegrityLevel)");
    return token;
}

UniqueHandle make_job(const LaunchSpec& spec) {
    UniqueHandle job(CreateJobObjectW(nullptr, nullptr));
    if (!job)
        return job;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION ext{};
    ext.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    if (spec.job_memory_limit != 0) {
        ext.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        ext.ProcessMemoryLimit = spec.job_memory_limit;
    }
    if (spec.job_total_memory_limit != 0) { // the whole process tree (CEF has several processes)
        ext.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_JOB_MEMORY;
        ext.JobMemoryLimit = spec.job_total_memory_limit;
    }
    if (spec.job_active_processes != 0) {
        ext.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
        ext.BasicLimitInformation.ActiveProcessLimit = spec.job_active_processes;
    }
    if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &ext, sizeof(ext)))
        return {};
    if (spec.job_cpu_rate_percent != 0) {
        JOBOBJECT_CPU_RATE_CONTROL_INFORMATION cpu{};
        cpu.ControlFlags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP;
        cpu.CpuRate = std::min<DWORD>(spec.job_cpu_rate_percent, 100) * 100; // 1/100 of a percent
        if (!SetInformationJobObject(job.get(), JobObjectCpuRateControlInformation, &cpu, sizeof(cpu)))
            return {};
    }
    if (spec.isolation != Isolation::none && spec.job_ui_limits) {
        JOBOBJECT_BASIC_UI_RESTRICTIONS ui{};
        ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD |
                                 JOB_OBJECT_UILIMIT_WRITECLIPBOARD | JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS |
                                 JOB_OBJECT_UILIMIT_DISPLAYSETTINGS | JOB_OBJECT_UILIMIT_GLOBALATOMS |
                                 JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_EXITWINDOWS;
        if (!SetInformationJobObject(job.get(), JobObjectBasicUIRestrictions, &ui, sizeof(ui)))
            return {};
    }
    return job;
}

// Marks the listed handles inheritable for the duration of one CreateProcess call and restores
// their previous flags afterwards. PROC_THREAD_ATTRIBUTE_HANDLE_LIST limits inheritance to them.
class InheritScope {
public:
    explicit InheritScope(const std::vector<HANDLE>& hs) {
        for (HANDLE h : hs) {
            DWORD flags = 0;
            if (GetHandleInformation(h, &flags)) {
                saved_.emplace_back(h, flags & HANDLE_FLAG_INHERIT);
                SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
            } else {
                ok_ = false;
            }
        }
    }
    ~InheritScope() {
        for (auto& [h, f] : saved_)
            SetHandleInformation(h, HANDLE_FLAG_INHERIT, f);
    }
    InheritScope(const InheritScope&) = delete;
    InheritScope& operator=(const InheritScope&) = delete;
    [[nodiscard]] bool ok() const noexcept { return ok_; }

private:
    std::vector<std::pair<HANDLE, DWORD>> saved_;
    bool ok_ = true;
};

std::wstring sid_string(PSID sid) {
    LPWSTR s = nullptr;
    if (!ConvertSidToStringSidW(sid, &s))
        return {};
    std::wstring r(s);
    LocalFree(s);
    return r;
}

// A private desktop on the interactive window station: windows the UI host creates there are
// never visible, cannot take the foreground and receive no user input (C003 audit). Readable and
// usable by the current user and the given AppContainer SID; labelled Low so Low-integrity
// tokens can use it too. Switching desktops is denied by the job (UILIMIT_DESKTOP).
Result<HDESK> private_desktop(PSID container, std::wstring& name) {
    HANDLE t = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t))
        return Status(Errc::internal, "OpenProcessToken");
    UniqueHandle token(t);
    unsigned char buf[256];
    DWORD len = 0;
    if (!GetTokenInformation(t, TokenUser, buf, sizeof(buf), &len))
        return Status(Errc::internal, "TokenUser");
    const std::wstring user = sid_string(reinterpret_cast<TOKEN_USER*>(buf)->User.Sid);
    // Desktop rights for the UI host: objects, windows and menus; no hooks, journals or switching.
    const DWORD use = DESKTOP_READOBJECTS | DESKTOP_CREATEWINDOW | DESKTOP_CREATEMENU | DESKTOP_WRITEOBJECTS |
                      DESKTOP_ENUMERATE | READ_CONTROL;
    wchar_t ace[32];
    swprintf_s(ace, L"0x%lx", use);
    std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;" + user + L")";
    if (container != nullptr)
        sddl += L"(A;;" + std::wstring(ace) + L";;;" + sid_string(container) + L")";
    sddl += L"S:(ML;;NW;;;LW)";
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr))
        return Status(Errc::internal, "desktop security descriptor");
    std::unique_ptr<void, LocalFreer> sd_h(sd);
    unsigned char r[8];
    BCryptGenRandom(nullptr, r, sizeof(r), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    wchar_t n[64];
    swprintf_s(n, L"msix-ui-%02x%02x%02x%02x%02x%02x%02x%02x", r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    HDESK d = CreateDesktopW(n, nullptr, nullptr, 0, GENERIC_ALL, &sa);
    if (d == nullptr)
        return Status(Errc::unsupported, "launch: private desktop could not be created");
    name = std::wstring(L"WinSta0\\") + n;
    return d; // closed with CloseDesktop by Launched
}

// Minimal environment: the UI host does not inherit the game's variables (tokens, paths).
std::vector<wchar_t> minimal_environment(const std::vector<std::wstring>& extra) {
    std::vector<std::wstring> vars;
    // Profile paths are needed by Windows itself: CreateProcess rewrites LOCALAPPDATA, TEMP and TMP
    // to the AppContainer's own folders and fails (ERROR_ENVVAR_NOT_FOUND) without them. They are
    // paths, not secrets, and the container cannot open the folders they name.
    for (const wchar_t* k : {L"SystemRoot", L"windir", L"SystemDrive", L"NUMBER_OF_PROCESSORS",
                             L"PROCESSOR_ARCHITECTURE", L"OS", L"USERPROFILE", L"LOCALAPPDATA", L"APPDATA",
                             L"TEMP", L"TMP"}) {
        wchar_t v[512];
        const DWORD n = GetEnvironmentVariableW(k, v, 512);
        if (n > 0 && n < 512)
            vars.push_back(std::wstring(k) + L"=" + v);
    }
    wchar_t root[MAX_PATH];
    if (GetEnvironmentVariableW(L"SystemRoot", root, MAX_PATH) > 0)
        vars.push_back(std::wstring(L"PATH=") + root + L"\\System32;" + root);
    for (auto& e : extra)
        if (e.find(L'=') != std::wstring::npos && e.find(L'\0') == std::wstring::npos)
            vars.push_back(e);
    std::sort(vars.begin(), vars.end(), [](const std::wstring& a, const std::wstring& b) {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });
    std::vector<wchar_t> block;
    for (auto& v : vars) {
        block.insert(block.end(), v.begin(), v.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

} // namespace

const char* isolation_name(Isolation i) noexcept {
    switch (i) {
    case Isolation::none: return "medium (none)";
    case Isolation::low_integrity: return "low integrity";
    case Isolation::low_integrity_restricted: return "low + restricted + job UI";
    case Isolation::appcontainer: return "AppContainer + job UI";
    case Isolation::appcontainer_lpac: return "LPAC + job UI";
    }
    return "?";
}

Launched::Launched(Launched&& o) noexcept
    : process_(std::exchange(o.process_, nullptr)), job_(std::exchange(o.job_, nullptr)),
      desktop_(std::exchange(o.desktop_, nullptr)), pid_(std::exchange(o.pid_, 0)) {}

Launched& Launched::operator=(Launched&& o) noexcept {
    if (this != &o) {
        this->~Launched();
        process_ = std::exchange(o.process_, nullptr);
        job_ = std::exchange(o.job_, nullptr);
        desktop_ = std::exchange(o.desktop_, nullptr);
        pid_ = std::exchange(o.pid_, 0);
    }
    return *this;
}

Launched::~Launched() {
    if (job_ != nullptr)
        CloseHandle(job_); // kill-on-close
    if (process_ != nullptr)
        CloseHandle(process_);
    if (desktop_ != nullptr)
        CloseDesktop(desktop_); // the desktop object lives until its last user has gone
    job_ = process_ = nullptr;
    desktop_ = nullptr;
}

bool Launched::running() const noexcept {
    return process_ != nullptr && WaitForSingleObject(process_, 0) == WAIT_TIMEOUT;
}

bool Launched::wait(DWORD ms) const noexcept {
    return process_ == nullptr || WaitForSingleObject(process_, ms) == WAIT_OBJECT_0;
}

void Launched::kill() noexcept {
    if (job_ != nullptr)
        TerminateJobObject(job_, 0xDEAD);
    if (process_ != nullptr)
        WaitForSingleObject(process_, 5000);
}

DWORD Launched::exit_code() const noexcept {
    DWORD c = STILL_ACTIVE;
    if (process_ != nullptr)
        GetExitCodeProcess(process_, &c);
    return c;
}

Result<Launched> launch(const LaunchSpec& spec) {
    if (!spec.executable.is_absolute())
        return Status(Errc::invalid_argument, "launch: executable path must be absolute");
    const bool container = spec.isolation == Isolation::appcontainer || spec.isolation == Isolation::appcontainer_lpac;
    if (container && (spec.container_name.empty() || spec.container_name.size() > 64))
        return Status(Errc::invalid_argument, "launch: a per-product AppContainer name (1..64) is required");
    for (HANDLE h : spec.inherit)
        if (h == nullptr || h == INVALID_HANDLE_VALUE)
            return Status(Errc::invalid_argument, "launch: invalid inherited handle");
    // Hold the executable open, denying writes and deletion, until CreateProcess has mapped it:
    // nobody can replace the file between this check and the launch. Reparse points are refused.
    UniqueHandle image(CreateFileW(spec.executable.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (image.get() == INVALID_HANDLE_VALUE) {
        image.release();
        return Status(Errc::not_found, "launch: executable cannot be opened (missing or being written)");
    }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (!GetFileInformationByHandleEx(image.get(), FileAttributeTagInfo, &tag, sizeof(tag)) ||
        (tag.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
        return Status(Errc::invalid_argument, "launch: executable is not a regular file");

    UniqueHandle job = make_job(spec);
    if (!job)
        return Status(Errc::unsupported, "launch: job object limits could not be applied");

    // Attributes: handle list, AppContainer security capabilities, LPAC policy.
    DWORD attr_count = 0;
    if (!spec.inherit.empty())
        ++attr_count;
    UniqueSid sid;
    if (spec.isolation == Isolation::appcontainer || spec.isolation == Isolation::appcontainer_lpac) {
        auto s = container_sid(spec.container_name, spec.container_name);
        if (!s)
            return s.status();
        sid = std::move(*s);
        ++attr_count;
        if (spec.isolation == Isolation::appcontainer_lpac)
            ++attr_count;
    }
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, attr_count == 0 ? 1 : attr_count, 0, &attr_size);
    std::vector<unsigned char> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!InitializeProcThreadAttributeList(attrs, attr_count == 0 ? 1 : attr_count, 0, &attr_size))
        return Status(Errc::internal, "InitializeProcThreadAttributeList");
    struct AttrGuard {
        LPPROC_THREAD_ATTRIBUTE_LIST a;
        ~AttrGuard() { DeleteProcThreadAttributeList(a); }
    } attr_guard{attrs};

    std::vector<HANDLE> inherit = spec.inherit;
    if (!inherit.empty() &&
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit.data(),
                                   inherit.size() * sizeof(HANDLE), nullptr, nullptr))
        return Status(Errc::internal, "PROC_THREAD_ATTRIBUTE_HANDLE_LIST");

    SECURITY_CAPABILITIES caps{};
    DWORD lpac_policy = PROCESS_CREATION_ALL_APPLICATION_PACKAGES_OPT_OUT;
    if (sid) {
        caps.AppContainerSid = sid.get(); // no capabilities: no network, no libraries, no devices
        if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &caps,
                                       sizeof(caps), nullptr, nullptr))
            return Status(Errc::unsupported, "PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES");
        if (spec.isolation == Isolation::appcontainer_lpac &&
            !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_ALL_APPLICATION_PACKAGES_POLICY,
                                       &lpac_policy, sizeof(lpac_policy), nullptr, nullptr))
            return Status(Errc::unsupported, "PROC_THREAD_ATTRIBUTE_ALL_APPLICATION_PACKAGES_POLICY");
    }

    UniqueHandle token;
    if (spec.isolation == Isolation::low_integrity || spec.isolation == Isolation::low_integrity_restricted) {
        auto t = low_token(spec.isolation == Isolation::low_integrity_restricted);
        if (!t)
            return t.status();
        token = std::move(*t);
    }

    std::wstring cmd = L"\"" + spec.executable.wstring() + L"\"";
    if (!spec.arguments.empty())
        cmd += L" " + spec.arguments;

    HDESK desktop = nullptr;
    std::wstring desktop_name;
    if (spec.isolation != Isolation::none && spec.private_desktop) {
        auto d = private_desktop(sid.get(), desktop_name);
        if (!d)
            return d.status();
        desktop = *d;
    }
    struct DesktopGuard {
        HDESK d;
        ~DesktopGuard() {
            if (d)
                CloseDesktop(d);
        }
    } desktop_guard{desktop};
    std::vector<wchar_t> env;
    if (spec.isolation != Isolation::none)
        env = minimal_environment(spec.environment);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attrs;
    if (desktop)
        si.StartupInfo.lpDesktop = desktop_name.data();
    PROCESS_INFORMATION pi{};
    const DWORD flags = CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW |
                        CREATE_UNICODE_ENVIRONMENT;
    BOOL created = FALSE;
    {
        InheritScope scope(spec.inherit);
        if (!scope.ok())
            return Status(Errc::invalid_argument, "launch: inherited handle is not valid");
        const BOOL inherit_handles = spec.inherit.empty() ? FALSE : TRUE;
        void* environment = env.empty() ? nullptr : env.data();
        if (token)
            created = CreateProcessAsUserW(token.get(), spec.executable.c_str(), cmd.data(), nullptr, nullptr,
                                           inherit_handles, flags, environment, nullptr, &si.StartupInfo, &pi);
        else
            created = CreateProcessW(spec.executable.c_str(), cmd.data(), nullptr, nullptr, inherit_handles, flags,
                                     environment, nullptr, &si.StartupInfo, &pi);
    }
    image.reset(); // mapped by now
    if (!created)
        return Status(GetLastError() == ERROR_ACCESS_DENIED ? Errc::unsupported : Errc::internal,
                      "launch: CreateProcess failed");
    UniqueHandle process(pi.hProcess), thread(pi.hThread);

    // The process must never run outside the job: assign while suspended, else kill it.
    if (!AssignProcessToJobObject(job.get(), pi.hProcess)) {
        TerminateProcess(pi.hProcess, 0xDEAD);
        return Status(Errc::unsupported, "launch: AssignProcessToJobObject failed");
    }
    if (ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
        TerminateJobObject(job.get(), 0xDEAD);
        return Status(Errc::internal, "launch: ResumeThread failed");
    }

    Launched l;
    l.process_ = process.release();
    l.job_ = job.release();
    l.pid_ = pi.dwProcessId;
    l.desktop_ = std::exchange(desktop_guard.d, nullptr);
    return l;
}

Result<std::wstring> appcontainer_sid(const std::wstring& name, const std::wstring& display) {
    auto s = container_sid(name, display);
    if (!s)
        return s.status();
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(s->get(), &text))
        return Status(Errc::internal, "ConvertSidToStringSid");
    std::wstring out(text);
    LocalFree(text);
    return out;
}

Status delete_appcontainer(const std::wstring& name) {
    const HRESULT hr = DeleteAppContainerProfile(name.c_str());
    if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_NOT_FOUND) && hr != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND))
        return Status(Errc::internal, "DeleteAppContainerProfile");
    return Status();
}

namespace {
// True if `dacl` lets `sid` read and execute the folder and everything in it.
bool grants_read_execute(PACL dacl, PSID sid) {
    if (dacl == nullptr)
        return false;
    ACL_SIZE_INFORMATION info{};
    if (!GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation))
        return false;
    constexpr DWORD inherit = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE;
    constexpr DWORD specific = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE, generic = GENERIC_READ | GENERIC_EXECUTE;
    for (DWORD i = 0; i < info.AceCount; ++i) {
        void* ace = nullptr;
        if (!GetAce(dacl, i, &ace) || static_cast<ACE_HEADER*>(ace)->AceType != ACCESS_ALLOWED_ACE_TYPE)
            continue;
        const auto* a = static_cast<ACCESS_ALLOWED_ACE*>(ace);
        if (EqualSid(const_cast<DWORD*>(&a->SidStart), sid) && (a->Header.AceFlags & inherit) == inherit &&
            ((a->Mask & specific) == specific || (a->Mask & generic) == generic))
            return true;
    }
    return false;
}

// A grant rewrites the folder's whole DACL (read, add an entry, write back), so two processes granting
// the same folder at once lost one entry: the second SynthApp client of C005, started together with the
// first, could not load its UI host. Grants are serialised in the logon session and verified.
class GrantLock {
public:
    GrantLock() : m_(CreateMutexW(nullptr, FALSE, L"Local\\msix.rt.ui.acl-grant")) {
        if (m_ != nullptr) {
            const DWORD w = WaitForSingleObject(m_, 120000);
            held_ = w == WAIT_OBJECT_0 || w == WAIT_ABANDONED;
        }
    }
    ~GrantLock() {
        if (held_)
            ReleaseMutex(m_);
        if (m_ != nullptr)
            CloseHandle(m_);
    }
    GrantLock(const GrantLock&) = delete;
    GrantLock& operator=(const GrantLock&) = delete;
    bool held() const { return held_; }

private:
    HANDLE m_;
    bool held_ = false;
};
} // namespace

Status grant_appcontainer_read_execute(const std::filesystem::path& directory, const std::wstring& container_name) {
    auto s = container_sid(container_name, container_name);
    if (!s)
        return s.status();
    GrantLock lock;
    if (!lock.held())
        return Status(Errc::wrong_state, "another process is still granting folder access");
    PACL old_dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetNamedSecurityInfoW(directory.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                              &old_dacl, nullptr, &sd) != ERROR_SUCCESS)
        return Status(Errc::not_found, "GetNamedSecurityInfo");
    std::unique_ptr<void, LocalFreer> sd_h(sd);
    if (grants_read_execute(old_dacl, s->get()))
        return Status(); // already granted: no rewrite, no propagation through the folder
    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = GENERIC_READ | GENERIC_EXECUTE;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    ea.Trustee.ptstrName = static_cast<LPWSTR>(s->get());
    PACL new_dacl = nullptr;
    if (SetEntriesInAclW(1, &ea, old_dacl, &new_dacl) != ERROR_SUCCESS)
        return Status(Errc::internal, "SetEntriesInAcl");
    std::unique_ptr<void, LocalFreer> dacl_h(new_dacl);
    std::wstring path = directory.wstring();
    if (SetNamedSecurityInfoW(path.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, new_dacl,
                              nullptr) != ERROR_SUCCESS)
        return Status(Errc::internal, "SetNamedSecurityInfo");
    PACL now = nullptr;
    PSECURITY_DESCRIPTOR sd2 = nullptr;
    if (GetNamedSecurityInfoW(directory.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &now,
                              nullptr, &sd2) != ERROR_SUCCESS)
        return Status(Errc::internal, "GetNamedSecurityInfo after the grant");
    std::unique_ptr<void, LocalFreer> sd2_h(sd2);
    if (!grants_read_execute(now, s->get())) // someone outside this lock rewrote the DACL meanwhile
        return Status(Errc::internal, "the folder access grant did not persist");
    return Status();
}

Result<TokenFacts> token_facts(HANDLE process) {
    HANDLE t = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &t))
        return Status(Errc::internal, "OpenProcessToken");
    UniqueHandle token(t);
    TokenFacts f;
    unsigned char buf[256];
    DWORD len = 0;
    if (GetTokenInformation(t, TokenIntegrityLevel, buf, sizeof(buf), &len)) {
        auto* label = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf);
        f.integrity_rid = *GetSidSubAuthority(label->Label.Sid, *GetSidSubAuthorityCount(label->Label.Sid) - 1);
    }
    DWORD v = 0;
    if (GetTokenInformation(t, TokenIsAppContainer, &v, sizeof(v), &len))
        f.appcontainer = v != 0;
    v = 0;
    if (GetTokenInformation(t, TokenIsLessPrivilegedAppContainer, &v, sizeof(v), &len))
        f.lpac = v != 0;
    if (!f.lpac && f.appcontainer) {
        // Older builds: the LPAC opt-out is the WIN://NOALLAPPPKG token security attribute.
        DWORD need = 0;
        GetTokenInformation(t, TokenSecurityAttributes, nullptr, 0, &need);
        std::vector<unsigned char> attrs(need);
        if (need != 0 && GetTokenInformation(t, TokenSecurityAttributes, attrs.data(), need, &need)) {
            // TOKEN_SECURITY_ATTRIBUTES_INFORMATION (ntifs.h layout; names are counted strings).
            struct CountedName { USHORT length, maximum; PWSTR buffer; };
            struct AttributeV1 { CountedName name; USHORT type, reserved; ULONG flags, count; void* values; };
            struct Attributes { USHORT version, reserved; ULONG count; const AttributeV1* v1; };
            const auto* info = reinterpret_cast<const Attributes*>(attrs.data());
            const std::wstring_view want = L"WIN://NOALLAPPPKG";
            for (ULONG i = 0; i < info->count; ++i) {
                const auto& n = info->v1[i].name;
                if (n.buffer != nullptr && std::wstring_view(n.buffer, n.length / sizeof(wchar_t)) == want)
                    f.lpac = true;
            }
        }
    }
    return f;
}

} // namespace msix::rt::ui

namespace msix::rt::ui {

void Launched::kill_async() noexcept {
    if (job_ != nullptr)
        TerminateJobObject(job_, 0xDEAD);
}

Result<std::filesystem::path> stage_for_appcontainer(const std::filesystem::path& executable,
                                                     const std::wstring& container_name) {
    wchar_t tmp[MAX_PATH];
    if (GetTempPathW(MAX_PATH, tmp) == 0)
        return Status(Errc::internal, "GetTempPath");
    unsigned char r[8];
    if (!SUCCEEDED(BCryptGenRandom(nullptr, r, sizeof(r), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
        return Status(Errc::internal, "BCryptGenRandom");
    wchar_t tag[32];
    swprintf_s(tag, L"%02x%02x%02x%02x%02x%02x%02x%02x", r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
    const std::filesystem::path dir = std::filesystem::path(tmp) / (std::wstring(L"msix-uihost-") + tag);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec)
        return Status(Errc::internal, "stage: create folder");
    const auto dst = dir / executable.filename();
    std::filesystem::copy_file(executable, dst, ec);
    if (ec)
        return Status(Errc::not_found, "stage: copy");
    if (auto g = grant_appcontainer_read_execute(dir, container_name); !g.ok())
        return g;
    return dst;
}

void remove_staged(const std::filesystem::path& staged_executable) noexcept {
    std::error_code ec;
    const auto dir = staged_executable.parent_path();
    if (dir.filename().wstring().rfind(L"msix-uihost-", 0) == 0)
        std::filesystem::remove_all(dir, ec);
}

} // namespace msix::rt::ui
