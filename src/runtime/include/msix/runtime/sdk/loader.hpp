// MSix runtime SDK: secure loading of an explicitly configured provider library
// (topology T2, ABI spec §3.1 and §12). Header-only, C++20, Windows x64.
//
// Policy, in order:
//   1. The path is absolute and already normalised (no "." or ".." segments) and names a .dll.
//   2. The file is opened read-only with sharing that denies writers and deleters; the
//      handle stays open until LoadLibraryExW has mapped the image, so the checked file
//      is the loaded file (no check-then-use gap).
//   3. Its final path (symlinks and junctions resolved) lies inside one of the explicitly
//      configured trusted directories (also resolved).
//   4. Optional: its SHA-256 equals a configured pin.
//   5. Optional: it carries a valid Authenticode signature (WinVerifyTrust), and the
//      loader also requires a signed image (LOAD_LIBRARY_REQUIRE_SIGNED_TARGET).
//   6. LoadLibraryExW(final path, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | ..._SYSTEM32): the
//      library's own dependencies come only from its folder and System32.
// Nothing here searches for providers, reads the registry or changes process-wide DLL
// search settings (those are the host application's decisions).
//
// Scope: the pin and the signature cover the MAIN image only. Its dependencies load from its
// own folder unverified, so a trusted directory must be writable only by an installer or
// administrator. The Authenticode check accepts any valid signer and skips revocation (no
// publisher pin yet); the identity check after loading runs after DllMain (spec §12, O-6).
#pragma once

#include "msix/runtime/msix_rt_abi.h"
#include "msix/runtime/sdk/errors.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// windows.h first: these depend on its types.
#include <bcrypt.h>
#include <softpub.h>
#include <wintrust.h>

#include <array>
#include <cwctype>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "wintrust.lib")

namespace msix::rt {

using Sha256 = std::array<std::uint8_t, 32>;

struct LoadPolicy {
    /// Absolute directories the library must reside in (after resolving links). Required.
    std::vector<std::filesystem::path> trusted_directories;
    /// If set, the file's SHA-256 must match.
    std::optional<Sha256> sha256;
    /// If true, a valid Authenticode signature is required.
    bool require_signature = false;
};

namespace detail {

struct UniqueHandle {
    HANDLE h = INVALID_HANDLE_VALUE;
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE v) noexcept : h(v) {}
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    ~UniqueHandle() {
        if (h != INVALID_HANDLE_VALUE && h != nullptr)
            CloseHandle(h);
    }
    [[nodiscard]] bool valid() const noexcept { return h != INVALID_HANDLE_VALUE && h != nullptr; }
};

/// Final path of an open handle, without the \\?\ prefix; empty on failure.
inline std::wstring final_path(HANDLE h) {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED);
        if (n == 0)
            return {};
        if (n < buf.size()) {
            buf.resize(n);
            break;
        }
        buf.resize(n + 1);
    }
    if (buf.rfind(L"\\\\?\\UNC\\", 0) == 0)
        return L"\\\\" + buf.substr(8);
    if (buf.rfind(L"\\\\?\\", 0) == 0)
        return buf.substr(4);
    return buf;
}

inline std::wstring lower(std::wstring s) {
    for (auto& c : s)
        c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

/// True if `file` (final path) lies inside `dir` (final path), at a separator boundary.
inline bool is_inside(const std::wstring& file, const std::wstring& dir) {
    std::wstring f = lower(file), d = lower(dir);
    while (!d.empty() && (d.back() == L'\\' || d.back() == L'/'))
        d.pop_back();
    return !d.empty() && f.size() > d.size() + 1 && f.compare(0, d.size(), d) == 0 && f[d.size()] == L'\\';
}

inline bool sha256_of(HANDLE file, Sha256& out) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
        BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
        LARGE_INTEGER zero{};
        ok = SetFilePointerEx(file, zero, nullptr, FILE_BEGIN) != 0;
        std::vector<unsigned char> chunk(1 << 16);
        while (ok) {
            DWORD got = 0;
            if (!ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &got, nullptr)) {
                ok = false;
                break;
            }
            if (got == 0)
                break;
            ok = BCryptHashData(hash, chunk.data(), got, 0) == 0;
        }
        ok = ok && BCryptFinishHash(hash, out.data(), static_cast<ULONG>(out.size()), 0) == 0;
    }
    if (hash)
        BCryptDestroyHash(hash);
    if (alg)
        BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

inline bool authenticode_valid(const std::wstring& path, HANDLE file) {
    WINTRUST_FILE_INFO fi{};
    fi.cbStruct = sizeof fi;
    fi.pcwszFilePath = path.c_str();
    fi.hFile = file;
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    WINTRUST_DATA wd{};
    wd.cbStruct = sizeof wd;
    wd.dwUIChoice = WTD_UI_NONE;
    wd.fdwRevocationChecks = WTD_REVOKE_NONE; // offline-safe; revocation is a deployment policy
    wd.dwUnionChoice = WTD_CHOICE_FILE;
    wd.pFile = &fi;
    wd.dwStateAction = WTD_STATEACTION_VERIFY;
    LONG status = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &wd);
    wd.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &wd);
    return status == ERROR_SUCCESS;
}

} // namespace detail

/// A loaded provider library. Move-only; FreeLibrary on destruction. Destroy it only after
/// every provider instance opened from it has been closed (the Provider class keeps a
/// shared reference for that reason).
class Library {
public:
    Library() = default;
    Library(const Library&) = delete;
    Library& operator=(const Library&) = delete;
    Library(Library&& o) noexcept : module_(std::exchange(o.module_, nullptr)), path_(std::move(o.path_)) {}
    Library& operator=(Library&& o) noexcept {
        if (this != &o) {
            reset();
            module_ = std::exchange(o.module_, nullptr);
            path_ = std::move(o.path_);
        }
        return *this;
    }
    ~Library() { reset(); }

    /// Loads `path` under `policy`. Failure codes: E_INVALID_ARGUMENT (path or policy
    /// malformed), E_NOT_FOUND (cannot open), E_UNSUPPORTED (outside the trusted
    /// directories, digest mismatch, missing signature) or E_INTERNAL (loader failure).
    static Result<Library> load(const std::filesystem::path& path, const LoadPolicy& policy) {
        if (!path.is_absolute() || path != path.lexically_normal() || path.filename().empty())
            return Status(Errc::invalid_argument, "loader: path must be absolute and normalised");
        if (detail::lower(path.extension().wstring()) != L".dll")
            return Status(Errc::invalid_argument, "loader: not a .dll");
        if (policy.trusted_directories.empty())
            return Status(Errc::invalid_argument, "loader: no trusted directory configured");

        detail::UniqueHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                              FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!file.valid())
            return Status(Errc::not_found, "loader: cannot open library");
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(file.h, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            return Status(Errc::invalid_argument, "loader: not a regular file");

        const std::wstring real = detail::final_path(file.h);
        if (real.empty())
            return Status(Errc::internal, "loader: cannot resolve final path");
        bool trusted = false;
        for (const auto& dir : policy.trusted_directories) {
            if (!dir.is_absolute())
                return Status(Errc::invalid_argument, "loader: trusted directory must be absolute");
            detail::UniqueHandle d(CreateFileW(dir.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                               nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
            if (d.valid() && detail::is_inside(real, detail::final_path(d.h))) {
                trusted = true;
                break;
            }
        }
        if (!trusted)
            return Status(Errc::unsupported, "loader: library is outside the trusted directories");

        if (policy.sha256) {
            Sha256 digest{};
            if (!detail::sha256_of(file.h, digest))
                return Status(Errc::internal, "loader: cannot hash library");
            if (digest != *policy.sha256)
                return Status(Errc::unsupported, "loader: SHA-256 does not match the pinned digest");
        }
        if (policy.require_signature && !detail::authenticode_valid(real, file.h))
            return Status(Errc::unsupported, "loader: no valid Authenticode signature");

        DWORD flags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32;
        if (policy.require_signature)
            flags |= LOAD_LIBRARY_REQUIRE_SIGNED_TARGET;
        HMODULE module = LoadLibraryExW(real.c_str(), nullptr, flags);
        if (module == nullptr)
            return Status(Errc::internal, "loader: LoadLibraryExW failed");

        // The module the loader returned must be the file we checked (a same-named module
        // loaded earlier from elsewhere would be a different file).
        std::wstring loaded(32768, L'\0');
        DWORD n = GetModuleFileNameW(module, loaded.data(), static_cast<DWORD>(loaded.size()));
        loaded.resize(n);
        detail::UniqueHandle check(CreateFileW(loaded.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                               nullptr, OPEN_EXISTING, 0, nullptr));
        if (n == 0 || !check.valid() || detail::lower(detail::final_path(check.h)) != detail::lower(real)) {
            FreeLibrary(module);
            return Status(Errc::unsupported, "loader: a different module with this name is already loaded");
        }

        Library lib;
        lib.module_ = module;
        lib.path_ = real;
        return lib;
    }

    [[nodiscard]] bool loaded() const noexcept { return module_ != nullptr; }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    /// The ABI entry point, or nullptr if the library does not export it.
    [[nodiscard]] msix_rt_provider_open_fn provider_entry() const noexcept {
        return reinterpret_cast<msix_rt_provider_open_fn>(symbol(MSIX_RT_PROVIDER_OPEN_SYMBOL));
    }
    [[nodiscard]] void* symbol(const char* name) const noexcept {
        return module_ ? reinterpret_cast<void*>(GetProcAddress(module_, name)) : nullptr;
    }

    void reset() noexcept {
        if (module_ != nullptr)
            FreeLibrary(std::exchange(module_, nullptr));
        path_.clear();
    }

private:
    HMODULE module_ = nullptr;
    std::filesystem::path path_;
};

} // namespace msix::rt
