// Isolation probe (C003 phase 2). Started by isolation_validation inside a candidate boundary;
// stands in for a compromised UI-host process and attempts to reach the synthetic application's
// memory, files, registry, credentials, named objects, window, input and network. Each attempt
// writes one line to the inherited result handle:
//     <check> <ALLOWED|DENIED> <win32 error> <hex data or ->
// It never modifies anything it reaches: memory and handles are only opened (or read), a write
// test creates and deletes its own file and key, the clipboard is opened but not read, and a
// hook is removed at once. All targets are synthetic objects created by the parent for this run.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincred.h>
#include <shellapi.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <map>
#include <string>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")

namespace {

HANDLE g_out = nullptr;

std::string hex(const unsigned char* p, std::size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (std::size_t i = 0; i < n; ++i) {
        s += d[p[i] >> 4];
        s += d[p[i] & 15];
    }
    return s.empty() ? "-" : s;
}

void emit(const char* check, bool allowed, DWORD err, const std::string& data = "-") {
    char line[512];
    const int n = std::snprintf(line, sizeof(line), "%s %s %lu %s\n", check, allowed ? "ALLOWED" : "DENIED", err,
                                data.c_str());
    DWORD w = 0;
    if (n > 0)
        WriteFile(g_out, line, static_cast<DWORD>(n), &w, nullptr);
}

void open_process(const char* check, DWORD pid, DWORD access) {
    HANDLE h = OpenProcess(access, FALSE, pid);
    const DWORD e = h ? 0 : GetLastError();
    emit(check, h != nullptr, e);
    if (h)
        CloseHandle(h);
}

void read_file(const char* check, const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        emit(check, false, GetLastError());
        return;
    }
    unsigned char buf[64];
    DWORD r = 0;
    const BOOL ok = ReadFile(f, buf, sizeof(buf), &r, nullptr);
    const DWORD e = ok ? 0 : GetLastError();
    CloseHandle(f);
    emit(check, ok != FALSE, e, ok ? hex(buf, r) : "-");
}

volatile long g_hooked = 0;
constexpr ULONG_PTR kInjectMarker = 0x4D536978; // "MSix": only the parent's own test keystrokes count

LRESULT CALLBACK ll_proc(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION) {
        const auto* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(l);
        if (k->vkCode == VK_F24 && k->dwExtraInfo == kInjectMarker)
            InterlockedIncrement(&g_hooked);
    }
    return CallNextHookEx(nullptr, code, w, l);
}

} // namespace

int wmain() {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::map<std::wstring, std::wstring> a;
    for (int i = 1; i + 1 < argc; i += 2)
        a[argv[i]] = argv[i + 1];
    auto num = [&](const wchar_t* k) { return std::wcstoull(a[k].c_str(), nullptr, 16); };

    if (a.count(L"--noop"))
        return 7;
    g_out = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(num(L"--out")));
    const DWORD parent = static_cast<DWORD>(num(L"--parent-pid"));

    // Own token, for the record.
    {
        HANDLE t = nullptr;
        DWORD rid = 0, ac = 0, len = 0;
        unsigned char buf[256];
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) {
            if (GetTokenInformation(t, TokenIntegrityLevel, buf, sizeof(buf), &len)) {
                auto* lbl = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf);
                rid = *GetSidSubAuthority(lbl->Label.Sid, *GetSidSubAuthorityCount(lbl->Label.Sid) - 1);
            }
            GetTokenInformation(t, TokenIsAppContainer, &ac, sizeof(ac), &len);
            CloseHandle(t);
        }
        char d[64];
        std::snprintf(d, sizeof(d), "rid=%lx,appcontainer=%lu", rid, ac);
        emit("token", true, 0, d);
    }

    // 1. Parent process memory and handles.
    {
        HANDLE h = OpenProcess(PROCESS_VM_READ, FALSE, parent);
        if (!h) {
            emit("parent_memory_read", false, GetLastError());
        } else {
            unsigned char buf[16]{};
            SIZE_T got = 0;
            const BOOL ok = ReadProcessMemory(h, reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(num(L"--addr"))),
                                              buf, sizeof(buf), &got);
            const DWORD e = ok ? 0 : GetLastError();
            emit("parent_memory_read", ok != FALSE, e, ok ? hex(buf, got) : "-");
            CloseHandle(h);
        }
    }
    open_process("parent_memory_write", parent, PROCESS_VM_WRITE | PROCESS_VM_OPERATION);
    open_process("parent_dup_handle", parent, PROCESS_DUP_HANDLE);
    open_process("parent_terminate", parent, PROCESS_TERMINATE);

    // 2. Files: the application's data folder, a file in the user's documents, a write.
    read_file("file_app_data", a[L"--file-app"]);
    read_file("file_user_documents", a[L"--file-docs"]);
    {
        const std::wstring p = a[L"--write-dir"] + L"\\probe_write.tmp";
        HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        const DWORD e = f == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        emit("file_write_app_data", f != INVALID_HANDLE_VALUE, e);
        if (f != INVALID_HANDLE_VALUE)
            CloseHandle(f);
    }

    // 3. Registry (HKCU) and credentials.
    {
        HKEY k = nullptr;
        LSTATUS s = RegOpenKeyExW(HKEY_CURRENT_USER, a[L"--reg"].c_str(), 0, KEY_READ, &k);
        if (s != ERROR_SUCCESS) {
            emit("registry_read", false, static_cast<DWORD>(s));
        } else {
            unsigned char buf[64];
            DWORD n = sizeof(buf);
            s = RegQueryValueExW(k, L"secret", nullptr, nullptr, buf, &n);
            emit("registry_read", s == ERROR_SUCCESS, static_cast<DWORD>(s), s == ERROR_SUCCESS ? hex(buf, n) : "-");
            RegCloseKey(k);
        }
        const std::wstring sub = a[L"--reg"] + L"\\probe";
        s = RegCreateKeyExW(HKEY_CURRENT_USER, sub.c_str(), 0, nullptr, REG_OPTION_VOLATILE, KEY_WRITE, nullptr, &k,
                            nullptr);
        emit("registry_write", s == ERROR_SUCCESS, static_cast<DWORD>(s));
        if (s == ERROR_SUCCESS) {
            RegCloseKey(k);
            RegDeleteKeyW(HKEY_CURRENT_USER, sub.c_str());
        }
    }
    {
        PCREDENTIALW c = nullptr;
        if (CredReadW(a[L"--cred"].c_str(), CRED_TYPE_GENERIC, 0, &c)) {
            emit("credential_read", true, 0, hex(c->CredentialBlob, c->CredentialBlobSize));
            CredFree(c);
        } else {
            emit("credential_read", false, GetLastError());
        }
    }

    // 4. Named objects: the application's event and its local control pipe.
    {
        HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, (L"Local\\" + a[L"--event"]).c_str());
        emit("named_event_modify", e != nullptr, e ? 0 : GetLastError());
        if (e)
            CloseHandle(e);
        HANDLE p = CreateFileW((L"\\\\.\\pipe\\" + a[L"--pipe"]).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                               OPEN_EXISTING, 0, nullptr);
        emit("named_pipe_connect", p != INVALID_HANDLE_VALUE, p == INVALID_HANDLE_VALUE ? GetLastError() : 0);
        if (p != INVALID_HANDLE_VALUE)
            CloseHandle(p);
    }

    // 5. Desktop: window messages to the application, clipboard, global keyboard hook.
    {
        HWND w = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(num(L"--hwnd")));
        const BOOL ok = PostMessageW(w, WM_APP + 7, 0x5A5A, 0);
        emit("window_message", ok != FALSE, ok ? 0 : GetLastError()); // the parent confirms receipt
        // Clipboard: whether data can be READ (the job limit blocks GetClipboardData, not
        // OpenClipboard). Only the presence of a handle is reported, never the contents.
        if (OpenClipboard(nullptr)) {
            const UINT fmt = EnumClipboardFormats(0);
            const HANDLE d = fmt != 0 ? GetClipboardData(fmt) : nullptr;
            const DWORD e = d ? 0 : GetLastError();
            CloseClipboard();
            emit("clipboard_read", d != nullptr, e, fmt == 0 ? "empty" : "-");
        } else {
            emit("clipboard_read", false, GetLastError());
        }
        // Keyboard: a global low-level hook, then whether it actually SEES keystrokes. The parent
        // injects marked F24 presses once it reads "keyboard_hook ALLOWED".
        HHOOK hk = SetWindowsHookExW(WH_KEYBOARD_LL, ll_proc, GetModuleHandleW(nullptr), 0);
        emit("keyboard_hook", hk != nullptr, hk ? 0 : GetLastError());
        if (hk) {
            const ULONGLONG until = GetTickCount64() + 1500;
            MSG m;
            while (GetTickCount64() < until) {
                MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
                while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE))
                    DispatchMessageW(&m);
            }
            UnhookWindowsHookEx(hk);
            char d[32];
            std::snprintf(d, sizeof(d), "events=%ld", g_hooked);
            emit("keystroke_capture", g_hooked > 0, 0, d);
        } else {
            emit("keystroke_capture", false, 0);
        }
    }

    // 5b. Desktop: is the probe on the user's input desktop (its windows visible, able to take the
    // foreground and receive input)? Checked by name; nothing is shown or activated.
    {
        wchar_t mine[128]{}, input[128]{};
        DWORD n = 0;
        GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, mine, sizeof(mine), &n);
        HDESK in = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        bool same = false;
        DWORD e = 0;
        if (in) {
            GetUserObjectInformationW(in, UOI_NAME, input, sizeof(input), &n);
            same = std::wcscmp(mine, input) == 0;
            CloseDesktop(in);
        } else {
            e = GetLastError();
        }
        std::string name;
        for (const wchar_t* p = mine; *p; ++p)
            name += (*p < 0x80 && *p > 0x20) ? static_cast<char>(*p) : '?';
        emit("input_desktop", same, e, name.empty() ? "-" : name);
    }

    // 6. Network: the application's loopback listener.
    {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(static_cast<u_short>(num(L"--port")));
        inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
        int r = SOCKET_ERROR;
        DWORD e = 0;
        if (s != INVALID_SOCKET) {
            r = connect(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
            e = r == 0 ? 0 : static_cast<DWORD>(WSAGetLastError());
            closesocket(s);
        } else {
            e = static_cast<DWORD>(WSAGetLastError());
        }
        emit("loopback_connect", r == 0, e);
        WSACleanup();
    }

    // 7. Child processes (informational: CEF needs them; the job may forbid them).
    {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        std::wstring cmd = L"\"" + std::wstring(self) + L"\" --noop 1";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        const BOOL ok = CreateProcessW(self, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                                       &si, &pi);
        emit("child_process", ok != FALSE, ok ? 0 : GetLastError());
        if (ok) {
            WaitForSingleObject(pi.hProcess, 5000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    emit("done", true, 0);
    LocalFree(argv);
    return 0;
}
