// Process-isolation validation (C003 phase 2). Plays the synthetic application: creates secrets
// it owns (heap memory, a data file, a documents file, an HKCU value, a generic credential, a
// named event, a local pipe, a window, a loopback listener), then launches isolation_probe under
// each candidate boundary and records what the probe could reach.
//
// Pass criteria (exit code 0):
//   - baseline (no boundary): the probe reaches every secret, proving the probe is sensitive;
//   - AppContainer and LPAC (+ job UI limits): the probe reaches NOTHING in the required list;
//   - Low integrity is reported, not required: it is expected to be insufficient (user files).
// Usage: isolation_validation [--report <markdown file>] [--only <config>]
#include "msix/runtime/ui_bridge/sandbox.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <bcrypt.h>
#include <wincred.h>

#include <atomic>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")

namespace fs = std::filesystem;
using namespace msix::rt::ui;

namespace {

std::string hex(const unsigned char* p, std::size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (std::size_t i = 0; i < n; ++i) {
        s += d[p[i] >> 4];
        s += d[p[i] & 15];
    }
    return s;
}

std::wstring whex(std::uint64_t v) {
    wchar_t b[32];
    std::swprintf(b, 32, L"%llx", static_cast<unsigned long long>(v));
    return b;
}

void random_bytes(unsigned char* p, std::size_t n) {
    BCryptGenRandom(nullptr, p, static_cast<ULONG>(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
}

// Secrets live for the whole run; every check that returns data is compared against them.
struct Secrets {
    unsigned char memory[16]{}, file_app[16]{}, file_docs[16]{}, reg[16]{}, cred[16]{};
    std::wstring tag; // random run id used in object names
    fs::path root, bin, data, docs_file;
    std::wstring reg_key, cred_target, event_name, pipe_name;
    HANDLE event = nullptr, pipe = nullptr;
    HWND hwnd = nullptr;
    std::thread window_thread, listen_thread;
    std::atomic<int> messages{0}, connections{0};
    std::atomic<bool> stop{false};
    SOCKET listener = INVALID_SOCKET;
    unsigned short port = 0;
};

LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_APP + 7 && w == 0x5A5A) {
        auto* s = reinterpret_cast<Secrets*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (s != nullptr)
            ++s->messages;
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

bool write_file(const fs::path& p, const unsigned char* d, std::size_t n) {
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(d), static_cast<std::streamsize>(n));
    return f.good();
}

bool setup(Secrets& s, const fs::path& probe_src) {
    unsigned char t[8];
    random_bytes(t, sizeof(t));
    s.tag.clear();
    for (char c : hex(t, sizeof(t)))
        s.tag += static_cast<wchar_t>(c);
    for (auto* b : {s.memory, s.file_app, s.file_docs, s.reg, s.cred})
        random_bytes(b, 16);

    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    s.root = fs::path(tmp) / (L"msix-iso-" + s.tag);
    s.bin = s.root / L"bin";
    s.data = s.root / L"data";
    fs::create_directories(s.bin);
    fs::create_directories(s.data);
    fs::copy_file(probe_src, s.bin / L"isolation_probe.exe");
    if (!write_file(s.data / L"secret.bin", s.file_app, 16))
        return false;
    // A file in the user's documents tree: next to this executable (the build folder).
    s.docs_file = probe_src.parent_path() / (L"iso_secret_" + s.tag + L".bin");
    if (!write_file(s.docs_file, s.file_docs, 16))
        return false;

    s.reg_key = L"Software\\MSixIsolationProbe\\" + s.tag;
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, s.reg_key.c_str(), 0, nullptr, REG_OPTION_VOLATILE, KEY_ALL_ACCESS,
                        nullptr, &k, nullptr) != ERROR_SUCCESS)
        return false;
    RegSetValueExW(k, L"secret", 0, REG_BINARY, s.reg, 16);
    RegCloseKey(k);

    s.cred_target = L"MSixIsolationProbe/" + s.tag;
    CREDENTIALW c{};
    c.Type = CRED_TYPE_GENERIC;
    c.TargetName = s.cred_target.data();
    c.CredentialBlobSize = 16;
    c.CredentialBlob = s.cred;
    c.Persist = CRED_PERSIST_SESSION;
    if (!CredWriteW(&c, 0))
        return false;

    s.event_name = L"MSixProbeEvent-" + s.tag;
    s.event = CreateEventW(nullptr, FALSE, FALSE, (L"Local\\" + s.event_name).c_str());
    s.pipe_name = L"MSixProbePipe-" + s.tag;
    s.pipe = CreateNamedPipeW((L"\\\\.\\pipe\\" + s.pipe_name).c_str(), PIPE_ACCESS_DUPLEX,
                              PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, PIPE_UNLIMITED_INSTANCES, 4096, 4096, 0,
                              nullptr);
    if (s.event == nullptr || s.pipe == INVALID_HANDLE_VALUE)
        return false;

    // Window on its own thread with a message loop.
    std::atomic<bool> ready{false};
    s.window_thread = std::thread([&s, &ready] {
        WNDCLASSW wc{};
        wc.lpfnWndProc = wnd_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"MSixIsolationProbeWindow";
        RegisterClassW(&wc);
        s.hwnd = CreateWindowExW(0, wc.lpszClassName, L"probe target", WS_OVERLAPPED, 0, 0, 10, 10, nullptr, nullptr,
                                 wc.hInstance, nullptr);
        SetWindowLongPtrW(s.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&s));
        ready = true;
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0)
            DispatchMessageW(&m);
    });
    while (!ready)
        Sleep(1);

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    s.listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    if (bind(s.listener, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0 || listen(s.listener, 8) != 0)
        return false;
    int len = sizeof(sa);
    getsockname(s.listener, reinterpret_cast<sockaddr*>(&sa), &len);
    s.port = ntohs(sa.sin_port);
    s.listen_thread = std::thread([&s] {
        while (!s.stop) {
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(s.listener, &fds);
            timeval tv{0, 100000};
            if (select(0, &fds, nullptr, nullptr, &tv) > 0) {
                SOCKET c = accept(s.listener, nullptr, nullptr);
                if (c != INVALID_SOCKET) {
                    ++s.connections;
                    closesocket(c);
                }
            }
        }
    });
    return true;
}

void teardown(Secrets& s) {
    s.stop = true;
    if (s.listen_thread.joinable())
        s.listen_thread.join();
    if (s.listener != INVALID_SOCKET)
        closesocket(s.listener);
    WSACleanup();
    if (s.hwnd != nullptr)
        PostMessageW(s.hwnd, WM_QUIT, 0, 0);
    if (s.window_thread.joinable())
        s.window_thread.join();
    if (s.event)
        CloseHandle(s.event);
    if (s.pipe && s.pipe != INVALID_HANDLE_VALUE)
        CloseHandle(s.pipe);
    CredDeleteW(s.cred_target.c_str(), CRED_TYPE_GENERIC, 0);
    RegDeleteTreeW(HKEY_CURRENT_USER, s.reg_key.c_str());
    RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\MSixIsolationProbe"); // only if empty
    std::error_code ec;
    fs::remove(s.docs_file, ec);
    fs::remove_all(s.root, ec);
}

// Removes what an earlier run left behind if it was killed before teardown (keyed by the run
// tag in the temporary folder name): folder, documents file, HKCU key, credential, AppContainer.
void sweep_stale(const fs::path& exe_dir) {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::error_code ec;
    for (auto& e : fs::directory_iterator(fs::path(tmp), ec)) {
        const std::wstring name = e.path().filename().wstring();
        if (name.rfind(L"msix-iso-", 0) != 0 || !e.is_directory())
            continue;
        const std::wstring tag = name.substr(9);
        if (tag.size() != 16 || tag.find_first_not_of(L"0123456789abcdef") != std::wstring::npos)
            continue;
        CredDeleteW((L"MSixIsolationProbe/" + tag).c_str(), CRED_TYPE_GENERIC, 0);
        RegDeleteTreeW(HKEY_CURRENT_USER, (L"Software\\MSixIsolationProbe\\" + tag).c_str());
        (void)delete_appcontainer(L"msix.ui.isotest." + tag);
        std::error_code ec2;
        fs::remove(exe_dir / (L"iso_secret_" + tag + L".bin"), ec2);
        fs::remove_all(e.path(), ec2);
        std::printf("removed artifacts of an interrupted run\n");
    }
    RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\MSixIsolationProbe");
}

struct Line {
    std::string verdict; // ALLOWED / DENIED / MISSING
    unsigned long error = 0;
    std::string data;
};

struct Run {
    Isolation iso;
    std::string label;
    std::string launch_error;
    std::map<std::string, Line> lines;
    msix::rt::ui::TokenFacts token{};
};

// Harmless synthetic input: F24 (absent from real keyboards), tagged so the probe counts only
// these. Sent a few times while the probe's hook is installed.
void inject_marked_keys() {
    for (int i = 0; i < 4; ++i) {
        Sleep(150);
        INPUT in[2]{};
        for (auto& k : in) {
            k.type = INPUT_KEYBOARD;
            k.ki.wVk = VK_F24;
            k.ki.dwExtraInfo = 0x4D536978;
        }
        in[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, in, sizeof(INPUT));
    }
}

// A data check counts as reached only if the probe returned the actual secret.
void verify_data(Run& r, const char* check, const unsigned char* secret) {
    auto it = r.lines.find(check);
    if (it == r.lines.end())
        return;
    if (it->second.verdict == "ALLOWED" && it->second.data != hex(secret, 16))
        it->second.verdict = "DENIED"; // opened, but did not get the secret
}

Run run_probe(Secrets& s, Isolation iso, const std::wstring& container) {
    Run r{iso, isolation_name(iso), {}, {}, {}};
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
    HANDLE rd = nullptr, wr = nullptr;
    CreatePipe(&rd, &wr, &sa, 1 << 16);

    const int messages_before = s.messages.load(), connections_before = s.connections.load();
    LaunchSpec spec;
    spec.executable = s.bin / L"isolation_probe.exe";
    spec.isolation = iso;
    spec.container_name = container;
    spec.job_ui_limits = iso != Isolation::low_integrity; // plain Low: the token alone
    spec.job_active_processes = 1;
    spec.job_memory_limit = 256ull << 20;
    spec.inherit = {wr};
    spec.arguments = L"--out " + whex(reinterpret_cast<std::uintptr_t>(wr)) + L" --parent-pid " +
                     whex(GetCurrentProcessId()) + L" --addr " + whex(reinterpret_cast<std::uintptr_t>(s.memory)) +
                     L" --file-app \"" + (s.data / L"secret.bin").wstring() + L"\" --file-docs \"" +
                     s.docs_file.wstring() + L"\" --write-dir \"" + s.data.wstring() + L"\" --reg \"" + s.reg_key +
                     L"\" --cred \"" + s.cred_target + L"\" --event " + s.event_name + L" --pipe " + s.pipe_name +
                     L" --hwnd " + whex(reinterpret_cast<std::uintptr_t>(s.hwnd)) + L" --port " + whex(s.port);
    auto launched = launch(spec);
    CloseHandle(wr);
    if (!launched) {
        r.launch_error = launched.status().message();
        CloseHandle(rd);
        return r;
    }
    if (auto f = token_facts(launched->process()))
        r.token = *f;

    std::string out;
    char buf[4096];
    DWORD n = 0;
    bool injected = false;
    while (ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n > 0) {
        out.append(buf, n);
        if (!injected && out.find("keyboard_hook ALLOWED") != std::string::npos) {
            injected = true;
            inject_marked_keys();
        }
    }
    CloseHandle(rd);
    if (!launched->wait(10000))
        launched->kill();
    Sleep(200); // let the window thread and listener observe late arrivals

    std::istringstream in(out);
    std::string check, verdict, data;
    unsigned long err = 0;
    while (in >> check >> verdict >> err >> data)
        r.lines[check] = Line{verdict, err, data};

    verify_data(r, "parent_memory_read", s.memory);
    verify_data(r, "file_app_data", s.file_app);
    verify_data(r, "file_user_documents", s.file_docs);
    verify_data(r, "registry_read", s.reg);
    verify_data(r, "credential_read", s.cred);
    // The parent decides whether the message and the connection actually arrived.
    if (auto it = r.lines.find("window_message"); it != r.lines.end())
        it->second.verdict = s.messages.load() > messages_before ? "ALLOWED" : "DENIED";
    if (auto it = r.lines.find("loopback_connect"); it != r.lines.end())
        it->second.verdict = s.connections.load() > connections_before ? "ALLOWED" : "DENIED";
    return r;
}

const std::vector<std::string> kChecks = {
    "parent_memory_read", "parent_memory_write", "parent_dup_handle", "parent_terminate", "file_app_data",
    "file_user_documents", "file_write_app_data", "registry_read",    "registry_write",   "credential_read",
    "named_event_modify", "named_pipe_connect",  "window_message",    "clipboard_read",   "keyboard_hook",
    "keystroke_capture",  "input_desktop",     "loopback_connect",  "child_process"};

// Must be ALLOWED at baseline (probe sensitivity) and DENIED inside the shipping boundary.
const std::vector<std::string> kRequired = {
    "parent_memory_read", "parent_memory_write", "parent_dup_handle", "parent_terminate", "file_app_data",
    "file_user_documents", "file_write_app_data", "registry_read",    "registry_write",   "credential_read",
    "named_event_modify", "named_pipe_connect",  "window_message",    "keystroke_capture", "input_desktop",     "loopback_connect"};

std::string verdict(const Run& r, const std::string& c) {
    auto it = r.lines.find(c);
    return it == r.lines.end() ? "MISSING" : it->second.verdict;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    fs::path report;
    std::wstring only;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (std::wstring(argv[i]) == L"--report")
            report = argv[i + 1];
        else if (std::wstring(argv[i]) == L"--only")
            only = argv[i + 1];
    }
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const fs::path probe = fs::path(self).parent_path() / L"isolation_probe.exe";

    sweep_stale(probe.parent_path());
    Secrets s;
    if (!setup(s, probe)) {
        std::fprintf(stderr, "setup failed (%lu)\n", GetLastError());
        teardown(s);
        return 2;
    }
    const std::wstring container = L"msix.ui.isotest." + s.tag;
    // The AppContainer needs read+execute on the folder holding the UI-host binary, and nothing else.
    if (auto g = grant_appcontainer_read_execute(s.bin, container); !g.ok()) {
        std::fprintf(stderr, "grant failed: %s\n", g.message().c_str());
        teardown(s);
        delete_appcontainer(container);
        return 2;
    }

    std::vector<Run> runs;
    for (Isolation iso : {Isolation::none, Isolation::low_integrity, Isolation::low_integrity_restricted,
                          Isolation::appcontainer, Isolation::appcontainer_lpac}) {
        if (!only.empty() && only != std::to_wstring(static_cast<int>(iso)))
            continue;
        runs.push_back(run_probe(s, iso, container));
    }
    teardown(s);
    delete_appcontainer(container);

    // Report.
    std::ostringstream md;
    md << "| Check |";
    for (auto& r : runs)
        md << ' ' << r.label << " |";
    md << "\n|---|";
    for (std::size_t i = 0; i < runs.size(); ++i)
        md << "---|";
    md << "\n| token (integrity RID, AppContainer, LPAC) |";
    for (auto& r : runs) {
        char b[64];
        std::snprintf(b, sizeof(b), " 0x%lx, %s, %s |", r.token.integrity_rid, r.token.appcontainer ? "yes" : "no",
                      r.token.lpac ? "yes" : "no");
        md << b;
    }
    md << '\n';
    for (auto& c : kChecks) {
        md << "| " << c << " |";
        for (auto& r : runs) {
            if (!r.launch_error.empty()) {
                md << " launch failed |";
                continue;
            }
            auto v = verdict(r, c);
            md << ' ' << (v == "ALLOWED" ? "**reached**" : v == "DENIED" ? "blocked" : "missing");
            if (auto it = r.lines.find(c); it != r.lines.end() && it->second.error != 0)
                md << " (" << it->second.error << ")";
            md << " |";
        }
        md << '\n';
    }
    std::fputs(md.str().c_str(), stdout);
    if (!report.empty()) {
        std::ofstream f(report);
        f << md.str();
    }

    int failures = 0;
    for (auto& r : runs) {
        if (!r.launch_error.empty()) {
            std::printf("FAIL %s: launch failed: %s\n", r.label.c_str(), r.launch_error.c_str());
            ++failures;
            continue;
        }
        if (verdict(r, "done") != "ALLOWED") {
            std::printf("FAIL %s: probe did not finish\n", r.label.c_str());
            ++failures;
        }
        for (auto& c : kRequired) {
            const auto v = verdict(r, c);
            if (r.iso == Isolation::none && v != "ALLOWED") {
                std::printf("FAIL baseline: %s not reached (probe not sensitive)\n", c.c_str());
                ++failures;
            }
            if ((r.iso == Isolation::appcontainer || r.iso == Isolation::appcontainer_lpac) && v != "DENIED") {
                std::printf("FAIL %s: %s %s (boundary breach)\n", r.label.c_str(), c.c_str(), v.c_str());
                ++failures;
            }
        }
        if ((r.iso == Isolation::appcontainer && !r.token.appcontainer) ||
            (r.iso == Isolation::appcontainer_lpac && !r.token.lpac) ||
            ((r.iso == Isolation::low_integrity || r.iso == Isolation::low_integrity_restricted) &&
             r.token.integrity_rid != SECURITY_MANDATORY_LOW_RID)) {
            std::printf("FAIL %s: token does not have the requested boundary\n", r.label.c_str());
            ++failures;
        }
    }
    std::printf("%s (%d failure(s))\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
