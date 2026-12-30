// Scripting and resource framework tests (Assignment 004).
#include "test_framework.hpp"

#include "msix/scripting/scripting.hpp"
#include "paths.hpp"
#include "script_clock.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <cstdio>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
inline int GetCurrentProcessId() { return static_cast<int>(::getpid()); }
inline void Sleep(unsigned ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
#endif

using namespace msix::script;
namespace fs = std::filesystem;

namespace {

/// A temporary directory removed at the end of the test.
class TempDir {
public:
    TempDir() {
        static std::atomic<int> counter{0};
        path_ = fs::temp_directory_path() / ("msix_script_tests_" + std::to_string(GetCurrentProcessId()) + "_" +
                                             std::to_string(counter++));
        fs::remove_all(path_);
        fs::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    [[nodiscard]] const fs::path& path() const { return path_; }
    void write(const std::string& rel, const std::string& text) const {
        const fs::path p = path_ / fs::path(rel);
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
    }

private:
    fs::path path_;
};

struct ResourceSpec {
    std::string id;
    std::string version = "1.0.0";
    std::string main = "-- empty\n";
    std::map<std::string, std::string> deps;
    std::vector<std::string> permissions;
    std::string config;   ///< config.toml text (optional)
    std::string extra;    ///< extra manifest lines in [resource]
};

void write_resource(const TempDir& d, const ResourceSpec& s) {
    std::string m = "[resource]\nid = \"" + s.id + "\"\nversion = \"" + s.version + "\"\nscripts = [\"main.lua\"]\n";
    if (!s.permissions.empty()) {
        m += "permissions = [";
        for (std::size_t i = 0; i < s.permissions.size(); ++i) m += (i ? ", \"" : "\"") + s.permissions[i] + "\"";
        m += "]\n";
    }
    if (!s.config.empty()) m += "config = \"config.toml\"\n";
    m += s.extra;
    if (!s.deps.empty()) {
        m += "\n[dependencies]\n";
        for (const auto& [id, req] : s.deps) m += "\"" + id + "\" = \"" + req + "\"\n";
    }
    d.write(s.id + "/resource.toml", m);
    d.write(s.id + "/main.lua", s.main);
    if (!s.config.empty()) d.write(s.id + "/config.toml", s.config);
}

/// Manager plus captured log lines and a "record" native function scripts can call.
struct Fixture {
    TempDir dir;
    std::vector<std::string> log;
    std::vector<Value> records;
    std::unique_ptr<ResourceManager> m;

    explicit Fixture(Limits limits = {}, std::function<void(ManagerConfig&)> tweak = {}) {
        ManagerConfig c;
        c.resources_directory = dir.path();
        c.limits = limits;
        c.log_level = LogLevel::Debug;
        c.log = [this](LogLevel l, std::string_view r, std::string_view msg) {
            log.push_back(std::string(to_string(l)) + " [" + std::string(r) + "] " + std::string(msg));
        };
        if (tweak) tweak(c);
        auto created = ResourceManager::create(std::move(c));
        CHECK(created.ok());
        m = std::move(created).value();
        CHECK(m->register_function("test.record", "",
                                   [this](const NativeCall&, const Value::Array& args) -> Result<Value> {
                                       records.push_back(args.empty() ? Value() : args[0]);
                                       return Value(static_cast<std::int64_t>(records.size()));
                                   })
                  .ok());
    }
    void add(const ResourceSpec& s) {
        write_resource(dir, s);
        CHECK(m->add_resource(dir.path() / s.id).ok());
    }
    [[nodiscard]] ResourceState state(const std::string& id) const { return m->resource(id).value().state; }
    [[nodiscard]] bool logged(std::string_view text) const {
        for (const auto& l : log)
            if (l.find(text) != std::string::npos) return true;
        return false;
    }
};

Limits fast_limits() {
    Limits l;
    l.time_per_call = std::chrono::milliseconds(2000);
    l.start_time = std::chrono::milliseconds(2000);
    return l;
}

} // namespace

// ---- manifests, versions, paths -------------------------------------------------------------

MSIX_TEST(semantic_versions_and_requirements) {
    CHECK(Version::parse("1.2.3").ok());
    CHECK(!Version::parse("1.2").ok());
    CHECK(!Version::parse("01.2.3").ok());
    CHECK(Version::parse("1.2.3-rc.1").value() < Version::parse("1.2.3").value());
    CHECK(Version::parse("1.0.0-alpha").value() < Version::parse("1.0.0-alpha.1").value());
    CHECK(Version::parse("1.0.0-alpha.2").value() < Version::parse("1.0.0-alpha.10").value());
    CHECK(Version::parse("1.2.3+build.5").value() == Version::parse("1.2.3").value());
    const auto v = [](const char* s) { return Version::parse(s).value(); };
    const auto req = [](const char* s) { return VersionRequirement::parse(s).value(); };
    CHECK(req("^1.2").matches(v("1.9.0")));
    CHECK(!req("^1.2").matches(v("2.0.0")));
    CHECK(!req("^1.2").matches(v("1.1.9")));
    CHECK(req("^0.3").matches(v("0.3.5")));
    CHECK(!req("^0.3").matches(v("0.4.0")));
    CHECK(req("~1.2").matches(v("1.2.9")));
    CHECK(!req("~1.2").matches(v("1.3.0")));
    CHECK(req(">=1.0, <2.0").matches(v("1.5.0")));
    CHECK(!req(">=1.0, <2.0").matches(v("2.0.0")));
    CHECK(req("=1.0.0").matches(v("1.0.0")));
    CHECK(req("*").matches(v("7.0.0")));
    CHECK(!req("^1.0").matches(v("1.1.0-beta")));       // pre-releases only when named
    CHECK(req(">=1.1.0-beta").matches(v("1.1.0-beta")));
    CHECK(!VersionRequirement::parse(">=x").ok());
    CHECK(!VersionRequirement::parse("").ok());
}

MSIX_TEST(manifest_validation) {
    TempDir d;
    d.write("main.lua", "");
    const auto parse = [&](const std::string& text) { return parse_manifest(text, d.path()); };
    const std::string base = "[resource]\nid = \"good.id\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\n";
    auto ok = parse(base + "name = \"Good\"\npermissions = [\"players.read\"]\n[dependencies]\n\"core.lib\" = \"^1.0\"\n");
    CHECK(ok.ok());
    CHECK_EQ(ok.value().name, std::string("Good"));
    CHECK_EQ(ok.value().dependencies.size(), 1u);
    CHECK_EQ(ok.value().runtime, std::string("lua"));
    CHECK(!parse("[resource]\nid = \"Bad\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\n").ok());
    CHECK(!parse("[resource]\nid = \"good.id\"\nscripts = [\"main.lua\"]\n").ok());          // no version
    CHECK(!parse("[resource]\nid = \"good.id\"\nversion = \"1.0\"\nscripts = [\"main.lua\"]\n").ok());
    CHECK(!parse("[resource]\nid = \"good.id\"\nversion = \"1.0.0\"\nscripts = []\n").ok());
    CHECK(!parse("[resource]\nid = \"good.id\"\nversion = \"1.0.0\"\nscripts = [\"../x.lua\"]\n").ok());
    CHECK(!parse("[resource]\nid = \"good.id\"\nversion = \"1.0.0\"\nscripts = [\"C:/x.lua\"]\n").ok());
    CHECK(!parse("[resource]\nid = \"good.id\"\nversion = \"1.0.0\"\nscripts = [\"missing.lua\"]\n").ok());
    CHECK(!parse(base + "[dependencies]\n\"good.id\" = \"^1\"\n").ok());               // self dependency
    CHECK(!parse(base + "[dependencies]\n\"core.lib\" = \"banana\"\n").ok());
    CHECK(!parse(base + "api = 99\n").ok());                                           // newer API level
    CHECK(!parse("this is not toml").ok());
    std::vector<ManifestWarning> warnings;
    CHECK(parse_manifest(base + "colour = \"blue\"\n", d.path(), &warnings).ok());
    CHECK_EQ(warnings.size(), 1u);
    CHECK(valid_resource_id("a.b-c_1"));
    CHECK(!valid_resource_id("ab"));
    CHECK(!valid_resource_id("a..b"));
    CHECK(!valid_resource_id("1abc"));
}

MSIX_TEST(path_traversal_is_rejected) {
    using detail::check_relative_path;
    for (const char* bad : {"../x", "a/../../x", "..\\x", "/etc/passwd", "\\\\server\\share\\x", "C:/x", "C:x",
                            "file.txt:stream", "a/./b", "a//b", "con", "NUL.txt", "com1", "lpt9.log", "dir./x",
                            "x ", "a*b", "", "a\tb"})
        CHECK(!check_relative_path(bad).ok());
    for (const char* good : {"main.lua", "lib/util.lua", "lib\\util.lua", "data/config.v2.toml", "console.lua"})
        CHECK(check_relative_path(good).ok());
    TempDir d;
    d.write("res/inside.txt", "ok");
    d.write("secret.txt", "secret");
    CHECK(detail::read_inside(d.path() / "res", "inside.txt", 1024).ok());
    CHECK_EQ(detail::read_inside(d.path() / "res", "../secret.txt", 1024).error().code(), ErrorCode::PathRejected);
    // A junction inside the resource that points outside it is followed and refused.
    const std::string cmd = "cmd /c mklink /J \"" + (d.path() / "res" / "link").string() + "\" \"" + d.path().string() + "\" >nul 2>&1";
    if (std::system(cmd.c_str()) == 0) {
        CHECK_EQ(detail::read_inside(d.path() / "res", "link/secret.txt", 1024).error().code(), ErrorCode::PathRejected);
    }
    CHECK_EQ(detail::read_inside(d.path() / "res", "inside.txt", 1).error().code(), ErrorCode::LimitExceeded);
}

// ---- loading, events, lifecycle -------------------------------------------------------------

MSIX_TEST(resource_loads_and_handles_events) {
    Fixture f;
    f.add({"demo.hello", "1.0.0",
           "msix.log.info('hello from', msix.resource.id, msix.resource.version)\n"
           "msix.on('player.connected', function(p, info) msix.test.record(p.name .. '@' .. info.source) end)\n"});
    CHECK(f.m->start("demo.hello").ok());
    CHECK_EQ(f.state("demo.hello"), ResourceState::Started);
    CHECK(f.logged("hello from\tdemo.hello\t1.0.0"));
    f.m->emit("player.connected", Value::map({{"id", 1}, {"name", "alice"}}));
    CHECK_EQ(f.records.size(), 1u);
    CHECK_EQ(f.records[0].as_string(), std::string("alice@host"));
    const auto info = f.m->resource("demo.hello").value();
    CHECK_EQ(info.listeners, 1u);
    CHECK(info.memory_bytes > 0);
}

MSIX_TEST(discovery_reports_invalid_and_duplicate_resources) {
    Fixture f;
    write_resource(f.dir, {"alpha.one"});
    write_resource(f.dir, {"beta.two"});
    f.dir.write("broken/resource.toml", "[resource]\nid = \"BROKEN\"\n");
    f.dir.write("dup/resource.toml", "[resource]\nid = \"alpha.one\"\nversion = \"2.0.0\"\nscripts = [\"main.lua\"]\n");
    f.dir.write("dup/main.lua", "");
    const auto ids = f.m->discover();
    CHECK_EQ(ids.size(), 2u);
    const auto diags = f.m->diagnostics();
    CHECK_EQ(diags.size(), 2u);
    CHECK(f.m->discover().size() == 2u); // idempotent
    CHECK_EQ(f.m->diagnostics().size(), 2u); // rebuilt per scan, not accumulated (audit A-M3)
}

MSIX_TEST(dependencies_start_in_order) {
    Fixture f;
    f.add({"lib.core", "1.4.0", "msix.test.record('core')\n"});
    f.add({"lib.mid", "2.0.0", "msix.test.record('mid')\n", {{"lib.core", "^1.2"}}});
    f.add({"app.top", "1.0.0", "msix.test.record('top')\n", {{"lib.mid", ">=2.0, <3.0"}, {"lib.core", "*"}}});
    CHECK(f.m->start("app.top").ok());
    CHECK_EQ(f.records.size(), 3u);
    CHECK_EQ(f.records[0].as_string(), std::string("core"));
    CHECK_EQ(f.records[1].as_string(), std::string("mid"));
    CHECK_EQ(f.records[2].as_string(), std::string("top"));
    // Stopping the base stops its dependents first.
    CHECK(f.m->stop("lib.core").ok());
    CHECK_EQ(f.state("app.top"), ResourceState::Stopped);
    CHECK_EQ(f.state("lib.mid"), ResourceState::Stopped);
    CHECK(f.m->validate().empty());
}

MSIX_TEST(circular_and_missing_dependencies_are_rejected) {
    Fixture f;
    f.add({"ring.a", "1.0.0", "", {{"ring.b", "*"}}});
    f.add({"ring.b", "1.0.0", "", {{"ring.c", "*"}}});
    f.add({"ring.c", "1.0.0", "", {{"ring.a", "*"}}});
    f.add({"needs.ghost", "1.0.0", "", {{"ghost.lib", "^1"}}});
    f.add({"old.lib", "1.0.0"});
    f.add({"needs.new", "1.0.0", "", {{"old.lib", "^2"}}});
    const Status cycle = f.m->start("ring.a");
    CHECK_EQ(cycle.code(), ErrorCode::DependencyCycle);
    CHECK(cycle.message().find("ring.a -> ring.b -> ring.c -> ring.a") != std::string::npos);
    CHECK_EQ(f.state("ring.a"), ResourceState::Failed);
    CHECK_EQ(f.state("ring.b"), ResourceState::Stopped); // nothing was started
    CHECK_EQ(f.m->start("needs.ghost").code(), ErrorCode::DependencyMissing);
    CHECK_EQ(f.m->start("needs.new").code(), ErrorCode::DependencyVersion);
    CHECK_EQ(f.m->validate().size(), 5u); // three in the ring, two others
}

MSIX_TEST(start_stop_restart_reloads_files) {
    Fixture f;
    f.add({"demo.reload", "1.0.0", "msix.test.record('v1')\n"});
    CHECK(f.m->start("demo.reload").ok());
    CHECK(f.m->start("demo.reload").ok()); // already started: no-op
    CHECK_EQ(f.records.size(), 1u);
    f.dir.write("demo.reload/main.lua", "msix.test.record('v2')\n");
    CHECK(f.m->restart("demo.reload").ok());
    CHECK_EQ(f.records.back().as_string(), std::string("v2"));
    CHECK(f.m->stop("demo.reload").ok());
    CHECK_EQ(f.state("demo.reload"), ResourceState::Stopped);
    CHECK_EQ(f.m->resource("demo.reload").value().starts, 2u);
    CHECK(f.m->start("demo.reload").ok());
    CHECK_EQ(f.m->stop("no.such").code(), ErrorCode::NotFound);
}

MSIX_TEST(script_errors_are_isolated_and_recovered) {
    Fixture f;
    f.add({"demo.flaky", "1.0.0",
           "msix.on('ping', function(p) if p == 'bad' then error('boom') end msix.test.record(p) end)\n"});
    f.add({"demo.steady", "1.0.0", "msix.on('ping', function(p) msix.test.record('steady:' .. tostring(p)) end)\n"});
    CHECK(f.m->start_all().ok());
    f.m->emit("ping", Value("bad"));
    f.m->emit("ping", Value("good"));
    CHECK_EQ(f.state("demo.flaky"), ResourceState::Started);
    CHECK_EQ(f.m->resource("demo.flaky").value().errors_total, 1u);
    CHECK(f.m->resource("demo.flaky").value().last_error.find("boom") != std::string::npos);
    CHECK(f.logged("main.lua:1: boom"));
    std::size_t steady = 0, good = 0;
    for (const auto& r : f.records) {
        if (r.as_string().starts_with("steady:")) ++steady;
        if (r.as_string() == "good") ++good;
    }
    CHECK_EQ(steady, 2u); // the other resource saw both events
    CHECK_EQ(good, 1u);
    // A syntax error fails the start; fixing the file lets it start again.
    f.add({"demo.syntax", "1.0.0", "this is not lua\n"});
    CHECK_EQ(f.m->start("demo.syntax").code(), ErrorCode::ScriptError);
    CHECK_EQ(f.state("demo.syntax"), ResourceState::Failed);
    f.dir.write("demo.syntax/main.lua", "msix.test.record('fixed')\n");
    CHECK(f.m->start("demo.syntax").ok());
}

MSIX_TEST(repeated_errors_stop_the_resource) {
    Limits l = fast_limits();
    l.errors_before_stop = 3;
    Fixture f(l);
    f.add({"demo.broken", "1.0.0", "msix.on('tick', function() error('always') end)\n"});
    CHECK(f.m->start("demo.broken").ok());
    for (int i = 0; i < 5; ++i) f.m->emit("tick", Value());
    CHECK_EQ(f.state("demo.broken"), ResourceState::Failed);
    CHECK_EQ(f.m->resource("demo.broken").value().errors_total, 3u);
    CHECK_EQ(f.m->resource("demo.broken").value().listeners, 0u);
    CHECK(f.m->start("demo.broken").ok()); // an operator can start it again
}

// ---- limits -----------------------------------------------------------------------------------

MSIX_TEST(infinite_loops_are_interrupted) {
    Limits l = fast_limits();
    l.instructions_per_call = 2'000'000;
    Fixture f(l);
    f.add({"demo.loops", "1.0.0",
           "msix.on('plain', function() while true do end end)\n"
           "msix.on('pcall', function() while true do pcall(function() while true do end end) end end)\n"
           "msix.on('nested', function() pcall(function() while true do pcall(function() while true do end end) end end) end)\n"
           "msix.on('co', function() while true do local c = coroutine.create(function() while true do end end) coroutine.resume(c) end end)\n"
           "msix.on('xp', function() xpcall(function() while true do end end, function() while true do end end) end)\n"
           "msix.on('pattern', function() local s = string.rep('a', 20000) return s:find('.-.-.-.-.-b') end)\n"
           "msix.on('gsub', function() return (string.rep('a', 20000)):gsub('.-.-.-.-b', 'x') end)\n"
           "msix.on('ok', function() msix.test.record('still alive') end)\n"});
    CHECK(f.m->start("demo.loops").ok());
    for (const char* e : {"plain", "pcall", "nested", "co", "xp", "pattern", "gsub"}) {
        const auto t0 = std::chrono::steady_clock::now();
        f.m->emit(e, Value());
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
    }
    CHECK_EQ(f.m->resource("demo.loops").value().errors_total, 7u);
    CHECK(f.logged("(pattern matching)"));
    CHECK(f.logged("instruction limit exceeded"));
    f.m->emit("ok", Value());
    CHECK_EQ(f.records.size(), 1u); // the resource recovered
}

MSIX_TEST(time_limit_interrupts_slow_calls) {
    Limits l = fast_limits();
    l.instructions_per_call = 4'000'000'000ull;
    l.time_per_call = std::chrono::milliseconds(50);
    Fixture f(l);
    f.add({"demo.slow", "1.0.0", "msix.on('slow', function() while true do end end)\n"});
    CHECK(f.m->start("demo.slow").ok());
    const auto t0 = std::chrono::steady_clock::now();
    f.m->emit("slow", Value());
    const auto took = std::chrono::steady_clock::now() - t0;
    CHECK(took >= std::chrono::milliseconds(50));
    CHECK(took < std::chrono::seconds(2));
    CHECK(f.logged("time limit exceeded"));
}

MSIX_TEST(memory_limit_is_enforced_per_resource) {
    Limits l = fast_limits();
    l.memory_bytes = 4 * 1024 * 1024;
    Fixture f(l);
    f.add({"demo.hog", "1.0.0",
           "msix.on('hog', function() local t = {} for i = 1, 1e9 do t[i] = string.rep('x', 1024) .. i end end)\n"
           "msix.on('small', function() local t = {} for i = 1, 1000 do t[i] = i end msix.test.record(#t) end)\n"});
    f.add({"demo.neighbour", "1.0.0", "msix.on('small', function() msix.test.record('neighbour') end)\n"});
    CHECK(f.m->start_all().ok());
    f.m->emit("hog", Value());
    CHECK(f.logged("memory limit exceeded"));
    CHECK(f.m->resource("demo.hog").value().memory_bytes <= l.memory_bytes);
    f.m->emit("small", Value());
    CHECK_EQ(f.records.size(), 2u); // both resources still work
    // A manifest may lower its own limit but not raise it.
    f.add({"demo.tiny", "1.0.0", "local t = {} for i = 1, 1e6 do t[i] = string.rep('y', 100) .. i end\n", {}, {}, "",
           "\n[limits]\nmemory_mb = 1\n"});
    CHECK_EQ(f.m->start("demo.tiny").code(), ErrorCode::LimitExceeded);
}

// ---- sandbox, files, permissions -------------------------------------------------------------

MSIX_TEST(sandbox_removes_dangerous_functions) {
    Fixture f;
    f.add({"demo.sandbox", "1.0.0",
           "local function absent(x) return x == nil end\n"
           "assert(absent(io) and absent(debug) and absent(package) and absent(dofile) and absent(loadfile))\n"
           "assert(absent(os.execute) and absent(os.remove) and absent(os.getenv) and absent(os.exit))\n"
           "assert(absent(string.dump))\n"
           "assert(type(os.time()) == 'number' and type(os.clock()) == 'number')\n"
           "local fn, err = load('\\27Lua' .. string.rep('x', 40))\n"
           "assert(fn == nil and tostring(err):find('binary'), 'binary chunk refused')\n"
           "assert(load('return 1 + 1')() == 2)\n"
           "assert(not pcall(collectgarbage, 'stop'))\n"
           "assert(not pcall(setmetatable, {}, {__gc = function() end}))\n"
           "assert(getmetatable(setmetatable({}, {__index = {}})) ~= nil)\n"
           "local ok, v = xpcall(function() error('x') end, function(m) return 'handled' end)\n"
           "assert(ok == false and v == 'handled')\n"
           "assert(select('#', xpcall(function() return 1, 2, nil end, print)) == 4)\n"
           "assert(('hello world'):find('o w') == 5 and ('k=v'):match('(%w)=(%w)') == 'k')\n"
           "msix.test.record('sandbox ok')\n"});
    const Status st = f.m->start("demo.sandbox");
    if (!st) std::printf("%s\n", st.message().c_str());
    CHECK(st.ok());
    CHECK_EQ(f.records.size(), 1u);
}

MSIX_TEST(file_access_is_confined_to_the_resource) {
    Fixture f;
    f.dir.write("outside.txt", "secret");
    f.dir.write("demo.files/data/info.txt", "inside");
    f.dir.write("demo.files/lib/util.lua", "return { twice = function(x) return 2 * x end }");
    f.add({"demo.files", "1.0.0",
           "msix.test.record(msix.files.read('data/info.txt'))\n"
           "local ok, err = pcall(msix.files.read, '../outside.txt') msix.test.record(tostring(err))\n"
           "ok, err = pcall(msix.files.read, 'C:/Windows/win.ini') msix.test.record(tostring(err))\n"
           "local util = require('lib.util') msix.test.record(util.twice(21))\n"
           "assert(require('lib.util') == util)\n"
           "ok, err = pcall(require, '../outside') msix.test.record(tostring(err))\n"});
    CHECK(f.m->start("demo.files").ok());
    CHECK_EQ(f.records.size(), 5u);
    CHECK_EQ(f.records[0].as_string(), std::string("inside"));
    CHECK(f.records[1].as_string().find("'.' and '..' are not allowed") != std::string::npos);
    CHECK(f.records[2].as_string().find("':' is not allowed") != std::string::npos);
    CHECK_EQ(f.records[3].as_int(), 42);
    CHECK(f.records[4].as_string().find("invalid module name") != std::string::npos);
}

MSIX_TEST(permissions_gate_native_functions_and_commands) {
    Fixture f({}, [](ManagerConfig& c) { c.grants["demo.admin"] = {"players.kick", "commands.register"}; });
    int kicks = 0;
    CHECK(f.m->register_function("players.kick", "players.kick", [&](const NativeCall& call, const Value::Array& a) -> Result<Value> {
        ++kicks;
        return Value(std::string(call.resource) + " kicked " + a.at(0).as_string());
    }).ok());
    CHECK_EQ(f.m->register_function("log.evil", "", [](const NativeCall&, const Value::Array&) -> Result<Value> { return Value(); }).code(),
             ErrorCode::InvalidArgument); // reserved namespace
    const std::string script =
        "local ok, r = pcall(msix.players.kick, 'bob') msix.test.record(tostring(r))\n"
        "ok, r = pcall(msix.commands.register, 'hello', 'says hello', function() return 'hi' end) msix.test.record(tostring(ok))\n"
        "ok, r = pcall(msix.emit, 'player.connected', {}) msix.test.record(tostring(r))\n"
        "msix.test.record(tostring(msix.has_permission('players.kick')))\n";
    f.add({"demo.admin", "1.0.0", script, {}, {"players.kick", "commands.register"}});
    f.add({"demo.guest", "1.0.0", script, {}, {"players.kick"}}); // requested but not granted
    CHECK(f.m->start("demo.admin").ok());
    CHECK(f.m->start("demo.guest").ok());
    CHECK_EQ(kicks, 1);
    CHECK_EQ(f.records[0].as_string(), std::string("demo.admin kicked bob"));
    CHECK_EQ(f.records[1].as_string(), std::string("true"));
    CHECK(f.records[2].as_string().find("reserved for the server") != std::string::npos);
    CHECK_EQ(f.records[3].as_string(), std::string("true"));
    CHECK(f.records[4].as_string().find("requires permission 'players.kick'") != std::string::npos);
    CHECK_EQ(f.records[5].as_string(), std::string("false"));
    CHECK_EQ(f.records[7].as_string(), std::string("false"));
    CHECK(f.logged("permission 'players.kick' requested but not granted"));
    CHECK_EQ(f.m->commands().size(), 1u);
}

// ---- timers, commands, exports, config --------------------------------------------------------

MSIX_TEST(timers_fire_on_schedule_and_can_be_cancelled) {
    auto t = std::chrono::steady_clock::now();
    Fixture f({}, [&](ManagerConfig& c) { c.clock = [&] { return t; }; });
    f.add({"demo.timers", "1.0.0",
           "msix.timer.after(100, function() msix.test.record('once') end)\n"
           "local n = 0\n"
           "local id; id = msix.timer.every(50, function() n = n + 1 msix.test.record('tick' .. n) if n == 3 then msix.timer.cancel(id) end end)\n"});
    CHECK(f.m->start("demo.timers").ok());
    CHECK_EQ(f.m->resource("demo.timers").value().timers, 2u);
    f.m->update();
    CHECK(f.records.empty());
    for (int i = 0; i < 10; ++i) {
        t += std::chrono::milliseconds(50);
        f.m->update();
    }
    std::vector<std::string> seen;
    for (const auto& r : f.records) seen.push_back(r.as_string());
    CHECK((seen == std::vector<std::string>{"tick1", "once", "tick2", "tick3"}));
    CHECK_EQ(f.m->resource("demo.timers").value().timers, 0u);
}

MSIX_TEST(commands_run_with_arguments_and_errors) {
    Fixture f({}, [](ManagerConfig& c) { c.grant_to_all = {"commands.register"}; });
    f.add({"demo.cmds", "1.0.0",
           "msix.commands.register('greet', 'Greets someone', function(args, who) return 'hello ' .. args[1] .. ' from ' .. who.name end)\n"
           "msix.commands.register('fail', 'Always fails', function() error('nope') end)\n",
           {}, {"commands.register"}});
    f.add({"demo.other", "1.0.0", "assert(not pcall(msix.commands.register, 'greet', '', function() end))\n", {}, {"commands.register"}});
    CHECK(f.m->start_all().ok());
    CommandInvoker admin;
    admin.name = "admin";
    admin.console = false;
    auto r = f.m->execute_command("greet", {"world"}, admin);
    CHECK(r.ok());
    CHECK_EQ(r.value().as_string(), std::string("hello world from admin"));
    CHECK_EQ(f.m->execute_command("fail", {}).error().code(), ErrorCode::ScriptError);
    CHECK_EQ(f.m->execute_command("missing", {}).error().code(), ErrorCode::NotFound);
    CHECK_EQ(f.m->commands().size(), 2u);
}

MSIX_TEST(exports_connect_dependent_resources_only) {
    Fixture f;
    f.add({"lib.math", "1.0.0", "msix.exports.define('add', function(a, b) return { sum = a + b } end)\n"});
    f.add({"app.calc", "1.0.0", "msix.test.record(msix.resources.call('lib.math', 'add', 2, 3).sum)\n", {{"lib.math", "^1"}}});
    f.add({"app.rogue", "1.0.0",
           "local ok, err = pcall(msix.resources.call, 'lib.math', 'add', 1, 1) msix.test.record(tostring(err))\n"});
    CHECK(f.m->start("app.calc").ok());
    CHECK(f.m->start("lib.math").ok());
    CHECK(f.m->start("app.rogue").ok());
    CHECK_EQ(f.records[0].as_int(), 5);
    CHECK(f.records[1].as_string().find("only call exports of resources it depends on") != std::string::npos);
}

MSIX_TEST(configuration_files_and_overrides) {
    Fixture f({}, [](ManagerConfig& c) { c.config_overrides["demo.cfg"] = Value::map({{"greeting", "overridden"}}); });
    f.add({"demo.cfg", "1.0.0",
           "msix.test.record(msix.config.greeting) msix.test.record(msix.config.limits.max_players) msix.test.record(msix.config.tags[2])\n",
           {}, {}, "greeting = \"hi\"\ntags = [\"a\", \"b\"]\n[limits]\nmax_players = 32\n"});
    CHECK(f.m->start("demo.cfg").ok());
    CHECK_EQ(f.records[0].as_string(), std::string("overridden"));
    CHECK_EQ(f.records[1].as_int(), 32);
    CHECK_EQ(f.records[2].as_string(), std::string("b"));
    f.dir.write("demo.cfg/config.toml", "greeting = [unclosed");
    CHECK_EQ(f.m->restart("demo.cfg").code(), ErrorCode::InvalidManifest);
}

// ---- unloading, reloads, isolation, re-entrancy -------------------------------------------------

MSIX_TEST(stopping_leaves_no_callbacks_or_timers) {
    auto t = std::chrono::steady_clock::now();
    Fixture f({}, [&](ManagerConfig& c) { c.clock = [&] { return t; }; });
    f.add({"demo.busy", "1.0.0",
           "msix.timer.every(1, function() msix.test.record('timer') end)\n"
           "msix.on('ping', function() msix.test.record('event') end)\n"
           "msix.exports.define('x', function() return 1 end)\n"
           "msix.on('resource.stop', function() msix.test.record('stopping') end)\n"});
    CHECK(f.m->start("demo.busy").ok());
    t += std::chrono::milliseconds(5);
    f.m->update();
    f.m->emit("ping", Value());
    const std::size_t before = f.records.size();
    CHECK(before >= 2u);
    CHECK(f.m->stop("demo.busy").ok());
    CHECK_EQ(f.records.back().as_string(), std::string("stopping"));
    const std::size_t after_stop = f.records.size();
    const auto info = f.m->resource("demo.busy").value();
    CHECK_EQ(info.listeners + info.timers + info.exports + info.commands, 0u);
    CHECK_EQ(info.memory_bytes, 0u);
    for (int i = 0; i < 5; ++i) {
        t += std::chrono::milliseconds(10);
        f.m->update();
        f.m->emit("ping", Value());
    }
    CHECK_EQ(f.records.size(), after_stop); // nothing ran after the stop
    CHECK_EQ(f.m->script_memory_bytes(), 0u);
}

MSIX_TEST(repeated_reloads_do_not_leak) {
    Limits l;
    l.max_starts_per_minute = 0; // 101 starts on purpose
    Fixture f(l);
    f.add({"demo.cycle", "1.0.0",
           "local big = {} for i = 1, 2000 do big[i] = tostring(i) end\n"
           "msix.timer.every(10, function() end) msix.on('e', function() end)\n"});
    CHECK(f.m->start("demo.cycle").ok());
    const auto first = f.m->resource("demo.cycle").value().memory_bytes;
    for (int i = 0; i < 100; ++i) CHECK(f.m->restart("demo.cycle").ok());
    const auto info = f.m->resource("demo.cycle").value();
    CHECK_EQ(info.starts, 101u);
    CHECK_EQ(info.timers, 1u);
    CHECK_EQ(info.listeners, 1u);
    CHECK(info.memory_bytes <= first + first / 10); // same footprint as the first start
}

MSIX_TEST(resources_are_isolated_from_each_other) {
    Fixture f;
    f.add({"demo.one", "1.0.0", "shared = 'one' msix.on('who', function() msix.test.record(shared) end)\n"});
    f.add({"demo.two", "1.0.0", "shared = 'two' string.upper = nil msix.on('who', function() msix.test.record(shared) end)\n"});
    f.add({"demo.three", "1.0.0", "msix.on('who', function() msix.test.record(tostring(shared) .. ':' .. string.upper('x')) end)\n"});
    CHECK(f.m->start_all().ok());
    f.m->emit("who", Value());
    std::vector<std::string> seen;
    for (const auto& r : f.records) seen.push_back(r.as_string());
    std::sort(seen.begin(), seen.end());
    CHECK((seen == std::vector<std::string>{"nil:X", "one", "two"}));
}

MSIX_TEST(lifecycle_calls_from_inside_scripts_are_deferred) {
    Fixture f;
    ResourceManager* mgr = f.m.get();
    CHECK(f.m->register_function("admin.stop_me", "", [mgr](const NativeCall& c, const Value::Array&) -> Result<Value> {
        const Status st = mgr->stop(std::string(c.resource)); // would destroy the running script
        return Value(st.ok());
    }).ok());
    f.add({"demo.self", "1.0.0", "msix.on('quit', function() local r = msix.admin.stop_me() msix.test.record(r) end)\n"});
    CHECK(f.m->start("demo.self").ok());
    f.m->emit("quit", Value());
    CHECK_EQ(f.records.size(), 1u);
    CHECK_EQ(f.state("demo.self"), ResourceState::Stopped); // stopped after the handler returned
}

MSIX_TEST(event_storms_are_bounded_per_update) {
    Limits l = fast_limits();
    l.max_events_per_update = 100;
    l.log_lines_per_second = 5;
    Fixture f(l);
    f.add({"demo.ping", "1.0.0", "msix.on('pong', function() msix.test.record(1) msix.emit('ping') end)\n"
                                  "msix.on('start.game', function() msix.emit('ping') end)\n"});
    f.add({"demo.pong", "1.0.0", "msix.on('ping', function() msix.emit('pong') for i = 1, 20 do msix.log.info('spam', i) end end)\n"});
    CHECK(f.m->start_all().ok());
    f.m->emit("start.game", Value());
    const std::size_t first = f.records.size();
    CHECK(first <= 60u); // half of 100 dispatches are pongs
    f.m->update();
    CHECK(f.records.size() > first); // the rest continues next update, no hang
    std::size_t spam = 0;
    for (const auto& line : f.log)
        if (line.find("spam") != std::string::npos) ++spam;
    CHECK(spam <= 12u);              // burst of 2 x 5 (+ timing slack)
    CHECK(spam >= 5u);               // the burst itself was logged (the rest dropped)
}

MSIX_TEST(values_crossing_the_boundary_are_checked) {
    Limits l = fast_limits();
    l.max_value_bytes = 4096;
    Fixture f(l);
    f.add({"demo.values", "1.0.0",
           "local ok, err = pcall(msix.test.record, function() end) msix.test.record(tostring(err))\n"
           "local t = {} t.self = t ok, err = pcall(msix.test.record, t) msix.test.record(tostring(err))\n"
           "ok, err = pcall(msix.test.record, string.rep('z', 10000)) msix.test.record(tostring(err))\n"
           "ok, err = pcall(msix.test.record, {1, 2, x = 3}) msix.test.record(tostring(err))\n"
           "msix.test.record({1, 2, {a = true, b = 1.5}})\n"});
    CHECK(f.m->start("demo.values").ok());
    CHECK(f.records[0].as_string().find("cannot pass a function") != std::string::npos);
    CHECK(f.records[1].as_string().find("nested too deeply") != std::string::npos);
    CHECK(f.records[2].as_string().find("value too large") != std::string::npos);
    CHECK(f.records[3].as_string().find("keys must be all strings") != std::string::npos);
    const Value& v = f.records[4]; // map order follows Lua's table iteration: compare fields
    CHECK_EQ(v.as_array().size(), 3u);
    CHECK_EQ(v.as_array()[1].as_int(), 2);
    CHECK(v.as_array()[2].find("a")->as_bool());
    CHECK_EQ(v.as_array()[2].find("b")->as_number(), 1.5);
}

MSIX_TEST(manager_configuration_is_validated) {
    ManagerConfig c;
    c.limits.memory_bytes = 1;
    CHECK_EQ(ResourceManager::create(c).error().code(), ErrorCode::InvalidArgument);
    ManagerConfig g;
    g.grants["Not An Id"] = {"x"};
    CHECK_EQ(ResourceManager::create(g).error().code(), ErrorCode::InvalidArgument);
    CHECK(ResourceManager::create(ManagerConfig{}).ok());
    CHECK_EQ(library_version().minor, MSIX_SCRIPTING_VERSION_MINOR);
}

// ---- regression tests for the Assignment 005 phase 0 audit (docs/ASSIGNMENT_004_AUDIT.md) ----

namespace {

const std::string kBusy =
    "local function busy(ms) local t = os.clock() while os.clock() - t < ms / 1000 do end end\n";

double elapsed_ms(std::chrono::steady_clock::time_point since) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - since).count();
}

std::size_t count_of(const std::vector<Value>& records, std::string_view text) {
    return static_cast<std::size_t>(std::count_if(records.begin(), records.end(), [&](const Value& v) { return v.as_string() == text; }));
}

/// A second "language" for register_runtime: proves the extension interface and counts
/// releases (a callback must be released exactly once).
class FakeContext final : public IScriptContext {
public:
    FakeContext(IResourceHost& host, std::map<CallbackId, int>& released) : host_(host), released_(released) {}
    Status run_scripts() override {
        host_.log(LogLevel::Info, "fake runtime running");
        auto listener = host_.add_listener("ping", 7);
        if (!listener) return listener.error();
        auto timer = host_.add_timer(9, std::chrono::milliseconds(1), true);
        if (!timer) return timer.error();
        timer_ = timer.value();
        return {};
    }
    Result<Value> invoke(CallbackId cb, const Value::Array& args) override {
        if (cb == 9) (void)host_.cancel_timer(timer_); // a repeating timer cancelled in its own callback
        host_.log(LogLevel::Info, "fake invoked " + std::to_string(cb));
        return Value(args.size());
    }
    void release(CallbackId cb) override { ++released_[cb]; }
    [[nodiscard]] std::uint64_t memory_used() const override { return 0; }

private:
    IResourceHost& host_;
    std::map<CallbackId, int>& released_;
    std::uint64_t timer_ = 0;
};

class FakeRuntime final : public IScriptRuntime {
public:
    explicit FakeRuntime(std::map<CallbackId, int>& released) : released_(released) {}
    [[nodiscard]] std::string_view language() const override { return "fake"; }
    Result<std::unique_ptr<IScriptContext>> create_context(IResourceHost& host, const ExecutionLimits&) override {
        return std::unique_ptr<IScriptContext>(new FakeContext(host, released_));
    }

private:
    std::map<CallbackId, int>& released_;
};

struct RecordingObserver final : IResourceObserver {
    std::vector<std::string> events;
    bool throw_on_change = false;
    void on_state_changed(const std::string& r, ResourceState, ResourceState to, const std::string&) override {
        events.push_back(r + ":" + to_string(to));
        if (throw_on_change) throw std::runtime_error("observer failure");
    }
    void on_script_error(const ScriptErrorInfo& e) override { events.push_back(e.resource + ":error:" + e.context); }
};

} // namespace

MSIX_TEST(close_handlers_and_string_metatable_are_locked) { // S-C1
    Fixture f;
    f.add({"demo.close", "1.0.0",
           "local ok, err = pcall(function()\n"
           "  coroutine.wrap(function() local g <close> = setmetatable({}, {__close = function() while true do end end})"
           " while true do end end)()\n"
           "end)\n"
           "msix.test.record(tostring(err))\n"
           "msix.test.record(tostring(getmetatable('')))\n"
           "ok, err = pcall(function() getmetatable('').__close = function() end end)\n"
           "msix.test.record(tostring(ok))\n"
           "ok, err = pcall(setmetatable, {}, {__gc = function() end})\n"
           "msix.test.record(tostring(ok))\n"});
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(f.m->start("demo.close").ok());
    CHECK(elapsed_ms(t0) < 5000);
    CHECK(f.records[0].as_string().find("__gc and __close") != std::string::npos);
    CHECK_EQ(f.records[1].as_string(), std::string("false")); // locked metatable
    CHECK_EQ(f.records[2].as_string(), std::string("false"));
    CHECK_EQ(f.records[3].as_string(), std::string("false"));
    // A coroutine killed by a limit leaves the instance usable.
    f.add({"demo.cokill", "1.0.0",
           "msix.on('spin', function() coroutine.wrap(function() while true do end end)() end)\n"
           "msix.on('after', function() msix.test.record('alive') end)\n"});
    CHECK(f.m->start("demo.cokill").ok());
    f.m->emit("spin", Value());
    f.m->emit("after", Value());
    CHECK_EQ(count_of(f.records, "alive"), 1u);
}

MSIX_TEST(c_library_loops_are_bounded) { // S-C2, S-C4 (c)
    Fixture f; // default limits: 5,000,000 instructions and 100 ms per call
    f.add({"demo.loops", "1.0.0",
           "msix.test.record(#string.rep('', math.maxinteger))\n"
           "msix.test.record(#string.rep('', math.maxinteger, ''))\n"
           "local big = setmetatable({}, {__len = function() return 1000000000000 end})\n"
           "local hay = string.rep('a', 1000000)\n"
           "local needle = string.rep('a', 2000) .. 'b'\n"
           "local parens = string.rep('(', 200000)\n"
           "msix.on('move', function() table.move({}, 1, math.maxinteger, 1) end)\n"
           "msix.on('insert', function() table.insert(big, 1, 'x') end)\n"
           "msix.on('remove', function() table.remove(big, 1) end)\n"
           "msix.on('plain', function() for i = 1, 100 do string.find(hay, needle, 1, true) end end)\n"
           "msix.on('balance', function() parens:find('%b()') end)\n"
           "msix.on('greedy', function() hay:find('a*b') end)\n"});
    CHECK(f.m->start("demo.loops").ok());
    CHECK_EQ(f.records[0].as_int(), 0);
    CHECK_EQ(f.records[1].as_int(), 0);
    std::uint64_t errors = 0;
    for (const char* e : {"move", "insert", "remove", "plain", "balance", "greedy"}) {
        const auto t0 = std::chrono::steady_clock::now();
        f.m->emit(e, Value());
        const double ms = elapsed_ms(t0);
        const auto info = f.m->resource("demo.loops").value();
        CHECK_EQ(info.errors_total, ++errors); // interrupted, not completed
        CHECK(info.last_error.find("limit exceeded") != std::string::npos);
        CHECK(ms < 2000);
        if (ms >= 2000) std::printf("  %s took %.0f ms\n", e, ms);
    }
}

MSIX_TEST(queued_events_are_limited_by_size) { // S-C3, S-L2
    Limits l = fast_limits();
    l.max_value_bytes = 64 * 1024;
    l.max_queued_bytes_per_resource = 256 * 1024;
    l.max_queued_bytes = 1024 * 1024;
    Fixture f(l);
    ResourceManager* mgr = f.m.get();
    CHECK(f.m->register_function("test.host_emit", "", [mgr](const NativeCall&, const Value::Array&) -> Result<Value> {
        mgr->emit("server.notice", Value("hi")); // queued: a script is running
        return Value();
    }).ok());
    f.add({"demo.sink", "1.0.0",
           "msix.on('server.notice', function(p) msix.test.record('notice:' .. p) end)\n"
           "msix.on('blob', function() end)\n"});
    f.add({"demo.flood", "1.0.0",
           "local blob = string.rep('x', 60000)\n"
           "msix.on('flood', function()\n"
           "  local sent, err = 0, nil\n"
           "  for i = 1, 1000 do local ok, e = pcall(msix.emit, 'blob', blob) if not ok then err = e break end sent = sent + 1 end\n"
           "  msix.test.record(sent) msix.test.record(tostring(err)) msix.test.host_emit()\n"
           "end)\n"});
    CHECK(f.m->start_all().ok());
    f.m->emit("flood", Value());
    CHECK(f.records.size() >= 3u);
    const auto sent = f.records[0].as_int();
    CHECK(sent >= 1 && sent <= 5); // 256 KiB / 60 KB, not 1000 (60 MB)
    CHECK(f.records[1].as_string().find("quota") != std::string::npos);
    CHECK_EQ(count_of(f.records, "notice:hi"), 1u); // host events have their own queue
    // Delivered events give their quota back.
    f.m->emit("flood", Value());
    CHECK(f.records.size() >= 6u);
    CHECK_EQ(f.records[3].as_int(), sent);
}

MSIX_TEST(one_update_has_a_time_budget) { // S-C5
    Limits l = fast_limits();
    l.instructions_per_call = 1'000'000'000;
    l.time_per_update = std::chrono::milliseconds(50);
    l.resource_time_per_update = std::chrono::milliseconds(50);
    Fixture f(l);
    for (const std::string id : {"demo.t1", "demo.t2", "demo.t3"})
        f.add({id, "1.0.0", kBusy + "msix.timer.after(1, function() busy(30) msix.test.record('" + id + "') end)\n"});
    CHECK(f.m->start_all().ok());
    Sleep(10);
    f.m->update();
    CHECK(!f.records.empty());
    CHECK(f.records.size() < 3u); // 3 x 30 ms does not fit in 50 ms
    for (int i = 0; i < 5 && f.records.size() < 3; ++i) f.m->update();
    CHECK_EQ(f.records.size(), 3u); // the rest ran in later updates
}

MSIX_TEST(one_resource_cannot_use_a_whole_update) { // S-C5
    Limits l = fast_limits();
    l.instructions_per_call = 1'000'000'000;
    l.time_per_update = std::chrono::milliseconds(5000);
    l.resource_time_per_update = std::chrono::milliseconds(20);
    Fixture f(l);
    f.add({"demo.hog", "1.0.0", kBusy + "for i = 1, 5 do msix.timer.after(1, function() busy(15) msix.test.record('hog') end) end\n"});
    f.add({"demo.fair", "1.0.0", "msix.timer.after(1, function() msix.test.record('fair') end)\n"});
    CHECK(f.m->start_all().ok());
    Sleep(10);
    f.m->update();
    CHECK(count_of(f.records, "hog") <= 2u);
    CHECK_EQ(count_of(f.records, "fair"), 1u); // not starved by the hog
    for (int i = 0; i < 10 && count_of(f.records, "hog") < 5; ++i) f.m->update();
    CHECK_EQ(count_of(f.records, "hog"), 5u);
}

MSIX_TEST(delayed_events_keep_their_order) { // S-C5
    Limits l = fast_limits();
    l.instructions_per_call = 1'000'000'000;
    l.time_per_update = std::chrono::milliseconds(5000);
    l.resource_time_per_update = std::chrono::milliseconds(20);
    Fixture f(l);
    f.add({"demo.worker", "1.0.0", kBusy + "msix.on('job', function(n) busy(15) msix.test.record(n) end)\n"});
    f.add({"demo.boss", "1.0.0", "for i = 1, 4 do msix.emit('job', i) end\n"});
    CHECK(f.m->start("demo.worker").ok());
    CHECK(f.m->start("demo.boss").ok());
    CHECK(f.records.size() < 4u);
    for (int i = 0; i < 10 && f.records.size() < 4; ++i) f.m->update();
    CHECK_EQ(f.records.size(), 4u);
    for (std::size_t i = 0; i < f.records.size(); ++i) CHECK_EQ(f.records[i].as_int(), static_cast<std::int64_t>(i + 1));
}

MSIX_TEST(nested_export_calls_share_the_callers_time) { // S-C4 (b)
    Limits l;
    l.instructions_per_call = 1'000'000'000;
    Fixture f(l); // 100 ms per call
    f.add({"lib.slow", "1.0.0", kBusy + "msix.exports.define('work', function() busy(30) return 1 end)\n"});
    f.add({"app.loop", "1.0.0",
           "msix.on('go', function() for i = 1, 50 do msix.resources.call('lib.slow', 'work') end msix.test.record('finished') end)\n",
           {{"lib.slow", "*"}}});
    CHECK(f.m->start("app.loop").ok());
    const auto t0 = std::chrono::steady_clock::now();
    f.m->emit("go", Value());
    CHECK(elapsed_ms(t0) < 1000); // 50 x 30 ms = 1.5 s if every call had its own 100 ms
    CHECK(f.records.empty());
    CHECK(f.m->resource("app.loop").value().last_error.find("time limit exceeded") != std::string::npos);
}

MSIX_TEST(large_maps_convert_in_linear_time) { // S-C4 (a)
    Limits l = fast_limits();
    l.memory_bytes = 128ull * 1024 * 1024;
    l.instructions_per_call = l.start_instructions = 1'000'000'000;
    l.max_value_bytes = 32 * 1024 * 1024;
    l.max_queued_bytes_per_resource = l.max_queued_bytes = 64 * 1024 * 1024;
    Fixture f(l);
    f.add({"demo.map", "1.0.0",
           "local t = {} for i = 1, 100000 do t['k' .. i] = i end\n"
           "local t0 = os.clock() msix.test.record(t) msix.test.record(os.clock() - t0)\n"});
    CHECK(f.m->start("demo.map").ok());
    CHECK_EQ(f.records[0].as_map().size(), 100000u);
    CHECK(f.records[1].as_number() < 2.0); // quadratic insertion took over 10 s
}

MSIX_TEST(dependents_stop_before_their_dependencies) { // A-H1
    Fixture f;
    const auto stopper = [](const std::string& name) {
        return "msix.on('resource.stop', function() msix.test.record('" + name + "') end)\n";
    };
    f.add({"chain.core", "1.0.0", stopper("core")});
    f.add({"chain.mid", "1.0.0", stopper("mid"), {{"chain.core", "*"}}});
    f.add({"chain.top", "1.0.0", stopper("top"), {{"chain.mid", "*"}}});
    CHECK(f.m->start("chain.top").ok());
    CHECK(f.m->stop("chain.core").ok());
    CHECK_EQ(f.records.size(), 3u);
    CHECK_EQ(f.records[0].as_string(), std::string("top"));
    CHECK_EQ(f.records[1].as_string(), std::string("mid"));
    CHECK_EQ(f.records[2].as_string(), std::string("core"));

    f.add({"dia.base", "1.0.0", stopper("base")});
    f.add({"dia.left", "1.0.0", stopper("left"), {{"dia.base", "*"}}});
    f.add({"dia.right", "1.0.0", stopper("right"), {{"dia.base", "*"}}});
    f.add({"dia.app", "1.0.0", stopper("app"), {{"dia.left", "*"}, {"dia.right", "*"}}});
    CHECK(f.m->start("dia.app").ok());
    f.records.clear();
    CHECK(f.m->stop("dia.base").ok());
    std::map<std::string, std::size_t> at;
    for (std::size_t i = 0; i < f.records.size(); ++i) at[f.records[i].as_string()] = i;
    CHECK_EQ(at.size(), 4u);
    CHECK(at["app"] < at["left"] && at["app"] < at["right"]);
    CHECK(at["left"] < at["base"] && at["right"] < at["base"]);
}

MSIX_TEST(restart_loops_are_bounded) { // A-H2
    Fixture f;
    ResourceManager* mgr = f.m.get();
    CHECK(f.m->register_function("admin.restart_me", "", [mgr](const NativeCall& c, const Value::Array&) -> Result<Value> {
        return Value(mgr->restart(std::string(c.resource)).ok());
    }).ok());
    f.add({"demo.loop", "1.0.0", "msix.admin.restart_me()\n"});
    const auto t0 = std::chrono::steady_clock::now();
    (void)f.m->start("demo.loop"); // returns: deferred operations are bounded per call
    for (int i = 0; i < 5; ++i) f.m->update();
    CHECK(elapsed_ms(t0) < 10000);
    auto info = f.m->resource("demo.loop").value();
    CHECK(info.starts <= 10u);
    CHECK_EQ(info.state, ResourceState::Failed);
    CHECK(info.last_error.find("within a minute") != std::string::npos);

    // An observer that restarts every failed resource.
    struct Restarter final : IResourceObserver {
        ResourceManager* m = nullptr;
        int changes = 0;
        void on_state_changed(const std::string& r, ResourceState, ResourceState to, const std::string&) override {
            ++changes;
            if (to == ResourceState::Failed) (void)m->start(r);
        }
        void on_script_error(const ScriptErrorInfo&) override {}
    } restarter;
    restarter.m = mgr;
    f.add({"demo.crash", "1.0.0", "error('boom')\n"});
    f.m->set_observer(&restarter);
    (void)f.m->start("demo.crash");
    for (int i = 0; i < 5; ++i) f.m->update();
    f.m->set_observer(nullptr);
    info = f.m->resource("demo.crash").value();
    CHECK_EQ(info.state, ResourceState::Failed);
    CHECK(info.last_error.find("within a minute") != std::string::npos);
    CHECK(restarter.changes < 100);
}

MSIX_TEST(resources_cannot_be_removed_during_script_calls) { // A-H3
    Fixture f;
    ResourceManager* mgr = f.m.get();
    CHECK(f.m->register_function("admin.remove", "", [mgr](const NativeCall&, const Value::Array& args) -> Result<Value> {
        return Value(to_string(mgr->remove_resource(args.at(0).as_string()).code()));
    }).ok());
    f.add({"demo.victim", "1.0.0"});
    f.add({"demo.remover", "1.0.0", "msix.test.record(msix.admin.remove('demo.victim'))\n"});
    CHECK(f.m->start("demo.remover").ok());
    CHECK_EQ(f.records[0].as_string(), std::string("invalid-state"));
    CHECK(f.m->resource("demo.victim").ok());

    struct Remover final : IResourceObserver {
        ResourceManager* m = nullptr;
        std::vector<ErrorCode> codes;
        void on_state_changed(const std::string& r, ResourceState, ResourceState, const std::string&) override {
            codes.push_back(m->remove_resource(r).code());
        }
        void on_script_error(const ScriptErrorInfo&) override {}
    } remover;
    remover.m = mgr;
    f.m->set_observer(&remover);
    CHECK(f.m->start("demo.victim").ok());
    CHECK(f.m->stop("demo.victim").ok());
    f.m->set_observer(nullptr);
    CHECK(!remover.codes.empty());
    for (auto c : remover.codes) CHECK_EQ(c, ErrorCode::InvalidState);
    CHECK(f.m->remove_resource("demo.victim").ok()); // fine from outside
    CHECK(!f.m->resource("demo.victim").ok());
}

MSIX_TEST(stop_all_and_failed_dependencies_from_inside_requests) { // A-M1, A-M2
    Fixture f;
    ResourceManager* mgr = f.m.get();
    CHECK(f.m->register_function("admin.stop_all", "", [mgr](const NativeCall&, const Value::Array&) -> Result<Value> {
        mgr->stop_all();
        return Value();
    }).ok());
    f.add({"demo.a", "1.0.0"});
    f.add({"demo.b", "1.0.0", "msix.on('halt', function() msix.admin.stop_all() msix.test.record('after') end)\n"});
    CHECK(f.m->start_all().ok());
    f.m->emit("halt", Value());
    CHECK_EQ(count_of(f.records, "after"), 1u);
    CHECK_EQ(f.state("demo.a"), ResourceState::Stopped);
    CHECK_EQ(f.state("demo.b"), ResourceState::Stopped);

    f.add({"dep.base", "1.0.0", "msix.test.record('base') error('boom')\n"});
    f.add({"dep.one", "1.0.0", "", {{"dep.base", "*"}}});
    f.add({"dep.two", "1.0.0", "", {{"dep.base", "*"}}});
    f.records.clear();
    CHECK(!f.m->start_all().ok());
    CHECK_EQ(count_of(f.records, "base"), 1u); // not once per dependent
    CHECK_EQ(f.state("dep.one"), ResourceState::Failed);
    CHECK_EQ(f.state("dep.two"), ResourceState::Failed);
}

MSIX_TEST(resource_ids_belong_to_their_folder) { // S-M1, S-L1, manifest id change
    Fixture f;
    f.dir.write("wrong.folder/resource.toml", "[resource]\nid = \"demo.right\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\n");
    f.dir.write("wrong.folder/main.lua", "");
    CHECK_EQ(f.m->add_resource(f.dir.path() / "wrong.folder").code(), ErrorCode::InvalidManifest);
    CHECK(!valid_resource_id("host"));
    f.add({"demo.same", "1.0.0"});
    CHECK(f.m->start("demo.same").ok());
    CHECK(f.m->stop("demo.same").ok());
    f.dir.write("demo.same/resource.toml", "[resource]\nid = \"demo.other\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\n");
    const auto st = f.m->start("demo.same");
    CHECK(!st.ok());
    CHECK(st.message().find("id changed") != std::string::npos);
}

MSIX_TEST(exports_can_restrict_their_callers) { // S-M2, A-L8
    Fixture f;
    f.add({"lib.vault", "1.0.0",
           "msix.exports.define('open', function() return 'opened' end, {allow = {'app.trusted'}})\n"
           "local ok, err = pcall(msix.exports.define, 'end', function() end) msix.test.record(tostring(err))\n"});
    f.add({"app.trusted", "1.0.0", "msix.test.record(msix.resources.call('lib.vault', 'open'))\n", {{"lib.vault", "*"}}});
    f.add({"app.other", "1.0.0", "local ok, err = pcall(msix.resources.call, 'lib.vault', 'open') msix.test.record(tostring(err))\n",
           {{"lib.vault", "*"}}});
    CHECK(f.m->start("app.trusted").ok());
    CHECK(f.m->start("app.other").ok());
    CHECK_EQ(f.records.size(), 3u);
    CHECK(f.records[0].as_string().find("invalid export name 'end'") != std::string::npos);
    CHECK_EQ(f.records[1].as_string(), std::string("opened"));
    CHECK(f.records[2].as_string().find("does not allow calls from app.other") != std::string::npos);
}

MSIX_TEST(require_cycles_and_log_lines_are_safe) { // S-L4, S-L3
    Fixture f;
    f.add({"demo.req", "1.0.0",
           "for i = 1, 2 do local ok, err = pcall(require, 'a') msix.test.record(tostring(err)) end\n"
           "msix.log.info('line one\\nERROR [admin] forged')\n"});
    f.dir.write("demo.req/a.lua", "require('b') return {}\n");
    f.dir.write("demo.req/b.lua", "require('a') return {}\n");
    CHECK(f.m->start("demo.req").ok());
    CHECK(f.records[0].as_string().find("recursive require of 'a'") != std::string::npos);
    CHECK(f.records[1].as_string().find("recursive require of 'a'") != std::string::npos);
    bool indented = false;
    for (const auto& line : f.log)
        if (line.find("line one") != std::string::npos) indented = line.find("\n    ERROR [admin]") != std::string::npos;
    CHECK(indented);
}

MSIX_TEST(other_runtimes_plug_in_and_callbacks_are_released_once) { // A-L1, A-L9
    Fixture f;
    std::map<CallbackId, int> released;
    CHECK(f.m->register_runtime(std::make_unique<FakeRuntime>(released)).ok());
    CHECK_EQ(f.m->register_runtime(std::make_unique<FakeRuntime>(released)).code(), ErrorCode::AlreadyExists);
    ResourceSpec s{"demo.fake"};
    s.extra = "runtime = \"fake\"\n";
    f.add(s);
    CHECK(f.m->start("demo.fake").ok());
    CHECK(f.logged("fake runtime running"));
    f.m->emit("ping", Value());
    CHECK(f.logged("fake invoked 7"));
    Sleep(5);
    f.m->update(); // the repeating timer cancels itself in its callback
    CHECK(f.logged("fake invoked 9"));
    CHECK_EQ(released[9], 1); // released by the cancel only, not again by the manager
    CHECK_EQ(f.m->resource("demo.fake").value().timers, 0u);
}

MSIX_TEST(observers_see_lifecycle_and_cannot_break_it) { // A-L2, A-L9
    Fixture f;
    RecordingObserver obs;
    f.m->set_observer(&obs);
    f.add({"demo.obs", "1.0.0", "msix.on('bad', function() error('x') end)\n"});
    CHECK(f.m->start("demo.obs").ok());
    f.m->emit("bad", Value());
    CHECK(f.m->stop("demo.obs").ok());
    const std::vector<std::string> expected = {"demo.obs:starting", "demo.obs:started", "demo.obs:error:event bad",
                                               "demo.obs:stopping", "demo.obs:stopped"};
    CHECK(obs.events == expected);
    obs.throw_on_change = true; // an observer's exception does not escape or corrupt state
    CHECK(f.m->start("demo.obs").ok());
    CHECK_EQ(f.state("demo.obs"), ResourceState::Started);
    f.m->set_observer(nullptr);
}

MSIX_TEST(count_and_depth_limits_hold) { // A-L9
    Limits l;
    l.max_timers = 2;
    l.max_call_depth = 2;
    Fixture f(l);
    f.add({"demo.timers", "1.0.0",
           "msix.timer.after(1000, function() end) msix.timer.after(1000, function() end)\n"
           "local ok, err = pcall(msix.timer.after, 1000, function() end) msix.test.record(tostring(err))\n"});
    CHECK(f.m->start("demo.timers").ok());
    CHECK(f.records[0].as_string().find("too many timers") != std::string::npos);
    f.add({"lim.d", "1.0.0", "msix.exports.define('f', function() return 1 end)\n"});
    f.add({"lim.c", "1.0.0", "msix.exports.define('f', function() return msix.resources.call('lim.d', 'f') end)\n", {{"lim.d", "*"}}});
    f.add({"lim.b", "1.0.0", "msix.exports.define('f', function() return msix.resources.call('lim.c', 'f') end)\n", {{"lim.c", "*"}}});
    f.add({"lim.a", "1.0.0", "local ok, err = pcall(msix.resources.call, 'lim.b', 'f') msix.test.record(tostring(err))\n", {{"lim.b", "*"}}});
    CHECK(f.m->start("lim.a").ok());
    CHECK(f.records[1].as_string().find("nested too deeply") != std::string::npos);
}

MSIX_TEST(values_and_results_are_well_defined) { // A-L3, A-L4, A-L5
    Result<int> r{Status{}};
    CHECK(!r.ok());
    CHECK_EQ(r.error().code(), ErrorCode::InvalidState);
    bool threw = false;
    try {
        (void)r.value();
    } catch (const std::bad_optional_access&) {
        threw = true;
    }
    CHECK(threw);
    CHECK_EQ(Value(std::size_t{5}).as_int(), 5);
    CHECK_EQ(Value(std::uint16_t{7}).as_int(), 7);
    CHECK(Value(std::numeric_limits<std::uint64_t>::max()).kind() == Value::Kind::Number);
    const char* none = nullptr;
    CHECK(Value(none).is_nil());
    CHECK(!(Value(std::int64_t{9007199254740993}) == Value(9007199254740992.0)));
    CHECK(!(Value(std::numeric_limits<std::int64_t>::max()) == Value(9223372036854775808.0)));
    CHECK(Value(std::int64_t{3}) == Value(3.0));
    CHECK(!(Value(std::int64_t{1}) == Value(1.5)));

    Fixture f;
    CHECK(f.m->register_function("test.throw_int", "", [](const NativeCall&, const Value::Array&) -> Result<Value> {
        throw 42;
    }).ok());
    f.add({"demo.throw", "1.0.0", "local ok, err = pcall(msix.test.throw_int) msix.test.record(tostring(err))\n"});
    CHECK(f.m->start("demo.throw").ok());
    CHECK(f.records[0].as_string().find("unknown exception") != std::string::npos);
}

MSIX_TEST(new_limits_are_validated) { // A-L6
    ManagerConfig w;
    w.limits.error_window = std::chrono::seconds(0);
    CHECK_EQ(ResourceManager::create(w).error().code(), ErrorCode::InvalidArgument);
    ManagerConfig p;
    p.grants["demo.ok"] = {"Bad Permission"};
    CHECK_EQ(ResourceManager::create(p).error().code(), ErrorCode::InvalidArgument);
    ManagerConfig a;
    a.grant_to_all = {"no spaces"};
    CHECK_EQ(ResourceManager::create(a).error().code(), ErrorCode::InvalidArgument);
    ManagerConfig s;
    s.limits.resource_time_per_update = s.limits.time_per_update + std::chrono::milliseconds(1);
    CHECK_EQ(ResourceManager::create(s).error().code(), ErrorCode::InvalidArgument);
    ManagerConfig q;
    q.limits.max_queued_bytes_per_resource = 10;
    CHECK_EQ(ResourceManager::create(q).error().code(), ErrorCode::InvalidArgument);
}

// ---- time limits count script time, not real time (0.2.3) -----------------------------------------

namespace {

/// Puts the calling thread and `rivals` spinning threads on one core: the calling thread gets a share of it.
class BusyProcessor {
public:
    explicit BusyProcessor(int rivals) {
        pin(true);
        for (int i = 0; i < rivals; ++i)
            threads_.emplace_back([this] {
                pin(true);
                ++running_;
                while (!stop_) {}
            });
        while (running_ < rivals) Sleep(1);
    }
    ~BusyProcessor() {
        stop_ = true;
        for (auto& t : threads_) t.join();
        pin(false);
    }

private:
#if defined(_WIN32)
    static void pin(bool on) {
        DWORD_PTR process = 0, system = 0;
        GetProcessAffinityMask(GetCurrentProcess(), &process, &system);
        SetThreadAffinityMask(GetCurrentThread(), on ? process & (~process + 1) : process); // the lowest core
    }
#else
    static void pin(bool on) {
        static const cpu_set_t all = [] {
            cpu_set_t s;
            pthread_getaffinity_np(pthread_self(), sizeof s, &s);
            return s;
        }();
        cpu_set_t set = all;
        if (on) {
            CPU_ZERO(&set);
            for (int c = 0; c < CPU_SETSIZE; ++c)
                if (CPU_ISSET(c, &all)) {
                    CPU_SET(c, &set);
                    break;
                }
        }
        pthread_setaffinity_np(pthread_self(), sizeof set, &set);
    }
#endif
    std::atomic<bool> stop_{false};
    std::atomic<int> running_{0};
    std::vector<std::thread> threads_;
};

double cpu_ms() { return std::chrono::duration<double, std::milli>(detail::thread_cpu_time()).count(); }

Limits timed(int ms) {
    Limits l;
    l.instructions_per_call = 4'000'000'000ull;
    l.time_per_call = std::chrono::milliseconds(ms);
    return l;
}

void add_wait(Fixture& f) {
    CHECK(f.m->register_function("test.wait", "", [](const NativeCall&, const Value::Array& a) -> Result<Value> {
        Sleep(static_cast<unsigned>(a.at(0).as_int()));
        return Value(true);
    }).ok());
}

} // namespace

MSIX_TEST(processor_time_is_measured) {
    const auto real = std::chrono::steady_clock::now();
    const double cpu = cpu_ms();
    Sleep(100);
    CHECK(cpu_ms() - cpu < 20); // sleeping costs nothing
    while (cpu_ms() - cpu < 60) {}
    CHECK(elapsed_ms(real) >= 95 + 60 * 0.98 - 20); // and it never runs faster than real time
    const auto t0 = std::chrono::steady_clock::now();
    const double c0 = cpu_ms();
    while (elapsed_ms(t0) < 50) {}
    CHECK(cpu_ms() - c0 <= elapsed_ms(t0) * 1.02);
}

MSIX_TEST(slow_saves_do_not_use_up_the_time_limit) {
    Fixture f(timed(50));
    add_wait(f);
    f.add({"demo.save", "1.0.0", "msix.on('pay', function() for i = 1, 4 do msix.test.wait(120) end msix.test.record('all paid') end)\n"});
    f.add({"demo.shop", "1.0.0", "msix.on('buy', function() msix.resources.call('demo.bank', 'pay') msix.test.record('bought') end)\n",
           {{"demo.bank", "*"}}});
    f.add({"demo.bank", "1.0.0", "msix.exports.define('pay', function() msix.test.wait(200) end)\n"});
    CHECK(f.m->start_all().ok());
    const auto t0 = std::chrono::steady_clock::now();
    f.m->emit("pay", Value());
    CHECK(elapsed_ms(t0) > 400);
    f.m->emit("buy", Value());
    CHECK_EQ(f.records.size(), 2u);
    CHECK_EQ(f.m->resource("demo.save").value().errors_total, 0u);
    CHECK_EQ(f.m->resource("demo.shop").value().errors_total, 0u);
}

MSIX_TEST(a_busy_processor_does_not_use_up_the_time_limit) {
    Fixture f(timed(200));
    f.add({"demo.work", "1.0.0",
           "msix.on('work', function(n) local s = 0 for i = 1, n do s = s + i % 7 end msix.test.record(n) end)\n"
           "msix.on('hang', function() while true do end end)\n"});
    CHECK(f.m->start("demo.work").ok());
    double cpu = cpu_ms();
    f.m->emit("work", Value(200'000));
    const auto loops = static_cast<std::int64_t>(200'000 * 70 / std::max(0.05, cpu_ms() - cpu)); // about 70 ms of work
    {
        const BusyProcessor busy(7);
        auto t0 = std::chrono::steady_clock::now();
        f.m->emit("work", Value(loops));
        CHECK(elapsed_ms(t0) > 200); // the limit in real time: it was cut off here before
        CHECK_EQ(f.records.size(), 2u);
        CHECK_EQ(f.m->resource("demo.work").value().errors_total, 0u);
        // A script that hangs is still stopped, after its share of the processor.
        t0 = std::chrono::steady_clock::now();
        cpu = cpu_ms();
        f.m->emit("hang", Value());
        CHECK(cpu_ms() - cpu < 300);
        CHECK(elapsed_ms(t0) < 5000);
    }
    CHECK(f.m->resource("demo.work").value().last_error.find("time limit exceeded") != std::string::npos);
}

MSIX_TEST(endless_loops_stop_at_the_time_limit) {
    Fixture f(timed(50));
    add_wait(f);
    f.add({"demo.loop", "1.0.0",
           "msix.on('plain', function() while true do end end)\n"
           "msix.on('native', function() while true do msix.test.record(1) end end)\n"
           "msix.on('waits', function() while true do msix.test.wait(1) end end)\n"});
    CHECK(f.m->start("demo.loop").ok());
    for (const char* e : {"plain", "native"}) {
        const double cpu = cpu_ms();
        const auto t0 = std::chrono::steady_clock::now();
        f.m->emit(e, Value());
        CHECK(elapsed_ms(t0) >= 49);
        CHECK(cpu_ms() - cpu < 100); // as soon as with a limit on real time
    }
    // Waiting is charged up to 1 ms per call: at most about 50 waits.
    int waits = 0;
    CHECK(f.m->register_function("test.count", "", [&](const NativeCall&, const Value::Array&) -> Result<Value> {
        ++waits;
        Sleep(2);
        return Value(true);
    }).ok());
    f.add({"demo.counts", "1.0.0", "msix.on('count', function() while true do msix.test.count() end end)\n"});
    CHECK(f.m->start("demo.counts").ok());
    f.m->emit("count", Value());
    CHECK(waits >= 20);
    CHECK(waits <= 60);
    f.m->emit("waits", Value());
    CHECK_EQ(f.m->resource("demo.loop").value().errors_total, 3u);
}

MSIX_TEST(real_time_has_a_ceiling) {
    CHECK_EQ(detail::real_time_ceiling(std::chrono::milliseconds(50)).count(), 2000);
    CHECK_EQ(detail::real_time_ceiling(std::chrono::milliseconds(250)).count(), 5000);
    CHECK_EQ(detail::real_time_ceiling(std::chrono::milliseconds(1000)).count(), 10'000);
    CHECK_EQ(detail::real_time_ceiling(std::chrono::milliseconds(60'000)).count(), 120'000);
    Limits l = timed(50);
    l.errors_before_stop = 6;
    l.error_window = std::chrono::seconds(1);
    Fixture f(l);
    add_wait(f);
    f.add({"lib.hang", "1.0.0", "msix.exports.define('hang', function() while true do msix.test.wait(250) end end)\n"});
    f.add({"demo.hang", "1.0.0",
           "msix.on('go', function() while true do pcall(msix.resources.call, 'lib.hang', 'hang') end end)\n",
           {{"lib.hang", "*"}}});
    CHECK(f.m->start_all().ok());
    // One ceiling for the whole chain of calls, whatever they catch.
    auto t0 = std::chrono::steady_clock::now();
    f.m->emit("go", Value());
    CHECK(elapsed_ms(t0) >= 1950);
    CHECK(elapsed_ms(t0) < 3000);
    CHECK(f.logged("time limit exceeded (real time"));
    // Such a call counts as several errors, and the time in it does not age them: the second one stops both.
    CHECK_EQ(f.state("demo.hang"), ResourceState::Started);
    f.m->emit("go", Value());
    CHECK_EQ(f.state("lib.hang"), ResourceState::Failed);
}
