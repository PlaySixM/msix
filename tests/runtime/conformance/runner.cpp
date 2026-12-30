// Conformance runner: loads one provider DLL through the SDK's secure loader and runs the suite.
//   msix_rt_conformance <absolute path to provider.dll> [--trusted-dir <dir>] [--filter <prefix>]
//                       [--json <report.json>] [--require-full]
// Exit codes: 0 all passed, 1 failures, 2 usage or load error, 3 skips with --require-full.
#include "conformance.hpp"

#include "msix/runtime/sdk/loader.hpp"

#include <crtdbg.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);

    if (argc < 2) {
        std::fputs("usage: msix_rt_conformance <provider.dll> [--trusted-dir <dir>] [--filter <prefix>] "
                   "[--json <file>] [--require-full]\n", stderr);
        return 2;
    }
    // "." and ".." segments are refused, not normalised away (the path names exactly one file).
    const std::filesystem::path raw(argv[1]);
    for (const auto& part : raw)
        if (part == "." || part == "..") {
            std::fputs("provider path must not contain . or .. segments\n", stderr);
            return 2;
        }
    const std::filesystem::path dll = raw.lexically_normal(); // separators only
    msix::rt::LoadPolicy policy;
    msix::rt::conformance::Options options;
    std::filesystem::path json;
    bool require_full = false;
    for (int i = 2; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--trusted-dir" && i + 1 < argc)
            policy.trusted_directories.emplace_back(std::filesystem::path(argv[++i]).lexically_normal());
        else if (a == L"--filter" && i + 1 < argc)
            options.filter = std::filesystem::path(argv[++i]).string();
        else if (a == L"--json" && i + 1 < argc)
            json = argv[++i];
        else if (a == L"--require-full")
            require_full = true;
        else {
            std::fprintf(stderr, "unknown argument: %ls\n", a.c_str());
            return 2;
        }
    }
    if (policy.trusted_directories.empty())
        policy.trusted_directories.push_back(dll.parent_path()); // explicit: the DLL's own folder

    auto lib = msix::rt::Library::load(dll, policy);
    if (!lib) {
        std::fprintf(stderr, "load failed: %s\n", lib.status().message().c_str());
        return 2;
    }
    auto entry = lib->provider_entry();
    if (entry == nullptr) {
        std::fputs("the library does not export msix_rt_provider_open\n", stderr);
        return 2;
    }
    const auto report = msix::rt::conformance::run(entry, options);
    msix::rt::conformance::print(report, stdout);
    if (!json.empty())
        std::ofstream(json) << msix::rt::conformance::to_json(report) << '\n';
    if (report.failed > 0)
        return 1;
    // --require-full: every scenario for a capability the provider claims must run (skips for
    // capabilities it does not offer are fine).
    if (require_full && report.skipped > report.skipped_capability_absent)
        return 3;
    return 0;
}
