#include "state_store.hpp"

#include <fstream>
#include <sstream>

#include <toml++/toml.hpp>

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace msix::server::detail {

namespace fs = std::filesystem;
using sys_clock = std::chrono::system_clock;

namespace {

constexpr std::size_t kMaxStateBytes = 16 * 1024 * 1024;
constexpr std::size_t kMaxEntries = 100'000;

sys_clock::time_point from_unix(std::int64_t s) { return sys_clock::time_point(std::chrono::seconds(s)); }
std::int64_t to_unix(sys_clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::seconds>(t.time_since_epoch()).count();
}

std::string text_of(const toml::table& t, std::string_view key, std::size_t max_len) {
    if (const auto* s = t.get_as<std::string>(key); s != nullptr && s->get().size() <= max_len) return s->get();
    return {};
}

} // namespace

Status write_file_atomic(const fs::path& file, std::string_view text) {
    std::error_code ec;
    if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
    fs::path tmp = file;
    tmp += ".tmp";
#if defined(_WIN32)
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {ErrorCode::IoError, "cannot create " + tmp.filename().string()};
    DWORD written = 0;
    const BOOL ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size() &&
                    FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        return {ErrorCode::IoError, "cannot write " + tmp.filename().string()};
    }
    if (!MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return {ErrorCode::IoError, "cannot replace " + file.filename().string()};
    }
#else
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return {ErrorCode::IoError, "cannot create " + tmp.filename().string()};
    bool ok = true;
    for (std::size_t done = 0; ok && done < text.size();) {
        const ssize_t n = ::write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) ok = false;
        else done += static_cast<std::size_t>(n);
    }
    ok = ok && ::fsync(fd) == 0;
    ok = (::close(fd) == 0) && ok;
    if (!ok) {
        ::unlink(tmp.c_str());
        return {ErrorCode::IoError, "cannot write " + tmp.filename().string()};
    }
    if (std::rename(tmp.c_str(), file.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return {ErrorCode::IoError, "cannot replace " + file.filename().string()};
    }
    // Make the rename itself durable.
    if (const int dir = ::open(file.has_parent_path() ? file.parent_path().c_str() : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        dir >= 0) {
        ::fsync(dir);
        ::close(dir);
    }
#endif
    return {};
}

Result<PersistedState> load_state(const fs::path& file, std::vector<std::string>* warnings) {
    PersistedState s;
    std::error_code ec;
    if (!fs::exists(file, ec)) return s;
    if (fs::file_size(file, ec) > kMaxStateBytes) return Status{ErrorCode::InvalidConfig, "state file larger than 16 MiB"};
    std::ifstream in(file, std::ios::binary);
    std::ostringstream os;
    os << in.rdbuf();
    toml::table doc;
    try {
        doc = toml::parse(os.str(), file.filename().string());
    } catch (const toml::parse_error& e) {
        return Status{ErrorCode::InvalidConfig, "state file " + file.filename().string() + " is malformed (line " +
                                                    std::to_string(e.source().begin.line) + "): " + std::string(e.description())};
    }
    auto warn = [&](std::string m) {
        if (warnings != nullptr) warnings->push_back(std::move(m));
    };
    if (const auto* bans = doc.get_as<toml::table>("bans")) {
        for (const auto& [k, v] : *bans) {
            const std::string id(k.str());
            const auto* t = v.as_table();
            if (!valid_identity(id) || t == nullptr || s.bans.size() >= kMaxEntries) {
                warn("skipped invalid ban entry '" + id.substr(0, 80) + "'");
                continue;
            }
            Ban b;
            b.identity = id;
            b.reason = text_of(*t, "reason", 512);
            b.by = text_of(*t, "by", 128);
            b.created = from_unix(t->get_as<std::int64_t>("created") ? t->get_as<std::int64_t>("created")->get() : 0);
            if (const auto* e = t->get_as<std::int64_t>("expires"); e != nullptr && e->get() > 0) b.expires = from_unix(e->get());
            s.bans.push_back(std::move(b));
        }
    }
    if (const auto* list = doc.get_as<toml::table>("allowlist")) {
        for (const auto& [k, v] : *list) {
            const std::string id(k.str());
            const auto* t = v.as_table();
            if (!valid_identity(id) || t == nullptr || s.allowlist.size() >= kMaxEntries) {
                warn("skipped invalid allowlist entry '" + id.substr(0, 80) + "'");
                continue;
            }
            AllowlistEntry a;
            a.identity = id;
            a.by = text_of(*t, "by", 128);
            a.added = from_unix(t->get_as<std::int64_t>("added") ? t->get_as<std::int64_t>("added")->get() : 0);
            s.allowlist.push_back(std::move(a));
        }
    }
    if (const auto* roles = doc.get_as<toml::table>("roles")) {
        for (const auto& [k, v] : *roles) {
            const std::string id(k.str());
            const auto* arr = v.as_array();
            if (!valid_identity(id) || arr == nullptr || s.roles.size() >= kMaxEntries) {
                warn("skipped invalid role assignment '" + id.substr(0, 80) + "'");
                continue;
            }
            for (const auto& e : *arr)
                if (const auto* r = e.as_string()) s.roles[id].push_back(r->get());
        }
    }
    return s;
}

Status save_state(const fs::path& file, const PersistedState& s) {
    toml::table doc;
    toml::table bans, allowlist, roles;
    for (const auto& b : s.bans) {
        toml::table t;
        t.insert("reason", b.reason);
        t.insert("by", b.by);
        t.insert("created", to_unix(b.created));
        t.insert("expires", b.expires ? to_unix(*b.expires) : std::int64_t{0});
        bans.insert(b.identity, std::move(t));
    }
    for (const auto& a : s.allowlist) {
        toml::table t;
        t.insert("by", a.by);
        t.insert("added", to_unix(a.added));
        allowlist.insert(a.identity, std::move(t));
    }
    for (const auto& [id, list] : s.roles) {
        toml::array arr;
        for (const auto& r : list) arr.push_back(r);
        roles.insert(id, std::move(arr));
    }
    doc.insert("bans", std::move(bans));
    doc.insert("allowlist", std::move(allowlist));
    doc.insert("roles", std::move(roles));
    std::ostringstream os;
    os << "# Written by the MSix server. Edit only while the server is stopped.\n" << doc << "\n";
    return write_file_atomic(file, os.str());
}

} // namespace msix::server::detail
