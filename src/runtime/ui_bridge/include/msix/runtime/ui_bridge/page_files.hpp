// A page's files as its UI host finds and reads them inside an AppContainer. Header only: the CEF host (which does not link the
// bridge) and the tests use it.
//
// Paths are compared by their NT name (\Device\HarddiskVolume3\...). The drive letter form of GetFinalPathNameByHandle, which
// std::filesystem::canonical uses, asks the mount manager (\\.\MountPointManager), and on some Windows installations (seen on
// Windows 10 22H2) that device does not let AppContainers in: ERROR_ACCESS_DENIED for every path, although the file can be read.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <string_view>

namespace msix::rt::ui {

struct CloseFileHandle {
    using pointer = HANDLE;
    void operator()(HANDLE h) const noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
    }
};
using FileHandle = std::unique_ptr<void, CloseFileHandle>;

/// The NT name of an open file or folder with every link resolved; "" and GetLastError when Windows does not tell.
inline std::wstring final_name(HANDLE file) {
    for (const DWORD form : {FILE_NAME_NORMALIZED, FILE_NAME_OPENED}) {
        std::wstring name(512, L'\0');
        DWORD n = GetFinalPathNameByHandleW(file, name.data(), static_cast<DWORD>(name.size()), form | VOLUME_NAME_NT);
        if (n >= name.size()) {
            name.resize(n + 1);
            n = GetFinalPathNameByHandleW(file, name.data(), static_cast<DWORD>(name.size()), form | VOLUME_NAME_NT);
        }
        if (n != 0 && n < name.size()) {
            name.resize(n);
            return name;
        }
    }
    return {};
}
inline std::wstring final_name(const std::filesystem::path& path) {
    const HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return {};
    const FileHandle file(h);
    return final_name(h);
}
/// `name` is `folder` or something in it (both from final_name).
inline bool name_within(std::wstring_view name, std::wstring_view folder) {
    if (folder.empty() || name.size() < folder.size() ||
        CompareStringOrdinal(name.data(), static_cast<int>(folder.size()), folder.data(), static_cast<int>(folder.size()), TRUE) != CSTR_EQUAL)
        return false;
    return name.size() == folder.size() || folder.back() == L'\\' || name[folder.size()] == L'\\';
}

/// --content-root: checked once, before any page loads. An absolute local folder (no share, no device path, no link), not the
/// UI host's own folder or anything in it, holding a real folder with a manifest.json for each resource this host serves, and
/// only for a domain of its own (never SixM's first-party "menus" or "hud"). `why`: the refusal, with Windows' error code.
inline bool valid_content_root(const std::wstring& arg, const std::string& domain, const std::set<std::string>& resources,
                               const std::filesystem::path& own_folder, std::filesystem::path& out, std::string& why) {
    namespace fs = std::filesystem;
    const auto refuse = [&why](std::string text) {
        why = std::move(text);
        return false;
    };
    // "" for a real folder (or file), else what is wrong with it.
    const auto wrong = [](const fs::path& p, bool folder) -> std::string {
        const DWORD a = GetFileAttributesW(p.c_str());
        if (a == INVALID_FILE_ATTRIBUTES)
            return "Windows error " + std::to_string(GetLastError());
        if (a & FILE_ATTRIBUTE_REPARSE_POINT)
            return "a link";
        return ((a & FILE_ATTRIBUTE_DIRECTORY) != 0) == folder ? "" : folder ? "a file" : "a folder";
    };
    if (arg.empty() || arg.size() > 1024)
        return refuse("empty or too long");
    if (arg.rfind(L"\\\\", 0) == 0 || arg.rfind(L"//", 0) == 0)
        return refuse("a share or device path");
    const fs::path root(arg);
    if (!root.is_absolute())
        return refuse("not an absolute path");
    for (const auto& part : root)
        if (part == L"..")
            return refuse("a parent reference (..)");
    if (domain == "menus" || domain == "hud")
        return refuse("the first-party domains never serve downloaded content");
    if (const auto w = wrong(root, true); !w.empty())
        return refuse("not a folder: " + w);
    const auto name = final_name(root);
    if (name.empty())
        return refuse("cannot be resolved: Windows error " + std::to_string(GetLastError()));
    if (const auto own = final_name(own_folder); !own.empty() && name_within(name, own))
        return refuse("inside the UI host's own folder");
    if (resources.empty())
        return refuse("no resources to serve");
    for (const auto& id : resources) {
        const bool name_ok = !id.empty() && id.size() <= 64 && id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == std::string::npos;
        if (!name_ok)
            return refuse("resource \"" + id + "\" is not a page id");
        if (const auto w = wrong(root / id, true); !w.empty())
            return refuse("no folder for resource " + id + ": " + w);
        if (const auto w = wrong(root / id / "manifest.json", false); !w.empty())
            return refuse("no manifest.json for resource " + id + ": " + w);
    }
    out = root;
    return true;
}

enum class PageRead { ok, not_found, outside, too_large, failed };

/// `file` (relative, UTF-8) out of the folder `base`, links resolved and never outside it. What is checked is what is read: one handle.
inline PageRead read_page_file(const std::filesystem::path& base, std::string_view file, std::size_t max_bytes, std::string& body) {
    const std::filesystem::path path = base / std::filesystem::path(std::u8string(file.begin(), file.end()));
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_NAME ? PageRead::not_found : PageRead::failed;
    }
    const FileHandle open(h);
    const auto name = final_name(h), folder = final_name(base);
    if (name.empty() || folder.empty())
        return PageRead::failed;
    if (!name_within(name, folder) || name.size() == folder.size())
        return PageRead::outside;
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &info))
        return PageRead::failed;
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        return PageRead::not_found;
    const std::uint64_t size = (std::uint64_t{info.nFileSizeHigh} << 32) | info.nFileSizeLow;
    if (size > max_bytes)
        return PageRead::too_large;
    body.resize(static_cast<std::size_t>(size));
    for (std::size_t at = 0; at < body.size();) {
        DWORD got = 0;
        if (!ReadFile(h, body.data() + at, static_cast<DWORD>((std::min<std::size_t>)(body.size() - at, 1u << 20)), &got, nullptr) || got == 0)
            return PageRead::failed;
        at += got;
    }
    return PageRead::ok;
}

} // namespace msix::rt::ui
