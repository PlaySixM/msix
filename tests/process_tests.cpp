// Multi-process tests: the echo example server and client run as independent
// processes and talk over real sockets.
#include "test_framework.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <thread>

namespace fs = std::filesystem;

namespace {

fs::path exe_dir() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return fs::path(buf).parent_path();
}

struct Proc {
    PROCESS_INFORMATION pi{};
    bool ok = false;
    explicit Proc(const std::string& cmd) {
        STARTUPINFOA si{};
        si.cb = sizeof si;
        std::string c = cmd;
        ok = CreateProcessA(nullptr, c.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi) != 0;
    }
    ~Proc() {
        if (!ok) return;
        if (WaitForSingleObject(pi.hProcess, 0) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 99);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    int wait(DWORD ms) {
        if (WaitForSingleObject(pi.hProcess, ms) != WAIT_OBJECT_0) return -1;
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        return static_cast<int>(code);
    }
};

void run_echo(const std::string& backend) {
    const fs::path dir = exe_dir();
    const fs::path ready = fs::temp_directory_path() / std::format("msix-echo-{}-{}.ready", backend, GetCurrentProcessId());
    fs::remove(ready);
    const std::string stop_name = std::format("Local\\msix-echo-test-{}", GetCurrentProcessId());
    HANDLE stop = CreateEventA(nullptr, TRUE, FALSE, stop_name.c_str());
    Proc server(std::format("\"{}\" --backend {} --port 0 --dev-certificate 1 --ready-file \"{}\" --stop-event {}",
                            (dir / "echo_server.exe").string(), backend, ready.string(), stop_name));
    CHECK(server.ok);
    std::string port, fingerprint;
    for (int i = 0; i < 1000 && fingerprint.empty(); ++i) {
        std::ifstream f(ready);
        std::getline(f, port);
        std::getline(f, fingerprint);
        if (fingerprint.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(!port.empty());
    CHECK(!fingerprint.empty());
    // MsQuic: the client pins the fingerprint the server published (the secure path).
    // GNS/ENet cannot authenticate servers, so the client must opt out explicitly.
    const std::string security = fingerprint == "-" ? "--insecure 1" : "--pin " + fingerprint;
    if (backend == "msquic") CHECK(fingerprint != "-");
    Proc client(std::format("\"{}\" --backend {} --port {} --count 2000 {}", (dir / "echo_client.exe").string(), backend,
                            port, security));
    CHECK(client.ok);
    CHECK_EQ(client.wait(60'000), 0);
    SetEvent(stop);
    CHECK_EQ(server.wait(15'000), 0);
    CloseHandle(stop);
    fs::remove(ready);
}

} // namespace

MSIX_TEST(echo_processes_gns) { run_echo("gns"); }
MSIX_TEST(echo_processes_enet) { run_echo("enet"); }
MSIX_TEST(echo_processes_msquic) { run_echo("msquic"); }
