// Server management framework tests (Assignment 005).
#include "test_framework.hpp"

#include "msix/scripting/scripting.hpp"
#include "msix/server/msix_server.hpp"
#include "msix/server/scripting_adapter.hpp"
#if defined(MSIX_TEST_HAS_TRANSPORT)
#include "msix/server/transport_adapter.hpp"
#endif

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using SOCKET = int;
inline int closesocket(int s) { return ::close(s); }
inline int GetCurrentProcessId() { return static_cast<int>(::getpid()); }
#endif

using namespace msix::server;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

class TempDir {
public:
    TempDir() {
        static std::atomic<int> counter{0};
        path_ = fs::temp_directory_path() / ("msix_server_tests_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(counter++));
        fs::remove_all(path_);
        fs::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    [[nodiscard]] const fs::path& path() const { return path_; }
    void write(const std::string& rel, const std::string& text) const {
        const fs::path p = path_ / rel;
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
    }

private:
    fs::path path_;
};

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream os;
    os << in.rdbuf();
    return os.str();
}

/// Synthetic players: sessions the tests add, with a record of messages and kicks.
class FakeSessions final : public ISessionProvider {
public:
    std::vector<SessionInfo> list;
    std::vector<std::string> messages, kicked;
    std::vector<SessionInfo> sessions() override { return list; }
    Status disconnect(std::string_view id, std::string_view reason) override {
        auto it = std::find_if(list.begin(), list.end(), [&](const SessionInfo& s) { return s.session_id == id; });
        if (it == list.end()) return {ErrorCode::NotFound, "no session"};
        kicked.push_back(std::string(id) + ":" + std::string(reason));
        list.erase(it);
        return {};
    }
    Status send_message(std::string_view id, std::string_view text) override {
        messages.push_back((id.empty() ? "*" : std::string(id)) + ":" + std::string(text));
        return {};
    }
    void add(std::string id, std::string identity) { list.push_back({std::move(id), std::move(identity), "player", "127.0.0.1", {}, 20}); }
};

class FakeResources final : public IResourceController {
public:
    std::map<std::string, std::string> states{{"core", "started"}, {"broken", "failed"}};
    std::vector<std::string> calls;
    std::vector<ResourceStatus> resources() override {
        std::vector<ResourceStatus> out;
        for (const auto& [id, st] : states) out.push_back({id, st, "1.0.0", st == "failed" ? "boom" : "", 1024});
        return out;
    }
    Status act(std::string verb, std::string_view id) {
        calls.push_back(verb + " " + std::string(id));
        if (!states.contains(std::string(id))) return {ErrorCode::NotFound, "unknown resource"};
        states[std::string(id)] = verb == "stop" ? "stopped" : "started";
        return {};
    }
    Status start(std::string_view id) override { return act("start", id); }
    Status stop(std::string_view id) override { return act("stop", id); }
    Status restart(std::string_view id) override { return act("restart", id); }
    Status start_all() override {
        calls.push_back("start_all");
        return {};
    }
    void stop_all() override { calls.push_back("stop_all"); }
};

class FakeComponent final : public IServerComponent {
public:
    FakeComponent(std::string name, std::vector<std::string>& journal, bool fail = false)
        : name_(std::move(name)), journal_(journal), fail_(fail) {}
    std::string name() const override { return name_; }
    Status start() override {
        journal_.push_back("start " + name_);
        if (fail_) return {ErrorCode::IoError, "cannot open the world"};
        return {};
    }
    void stop(std::chrono::milliseconds) override { journal_.push_back("stop " + name_); }

private:
    std::string name_;
    std::vector<std::string>& journal_;
    bool fail_;
};

ServerConfig base_config(const TempDir& dir) {
    ServerConfig c;
    c.id = "test-server-0001";
    c.name = "Test server";
    c.max_players = 4;
    c.state_directory = dir.path() / "state";
    c.log_directory = dir.path() / "logs";
    c.restart_warnings = {60s, 10s};
    c.grace = 1s;
    c.assignments["steam:owner1"] = {"owner"};
    c.assignments["steam:admin1"] = {"admin"};
    c.assignments["steam:mod1"] = {"moderator"};
    return c;
}

/// A server with fake providers, an injectable clock and captured logs.
struct Fixture {
    TempDir dir;
    FakeSessions sessions;
    FakeResources resources;
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    std::chrono::system_clock::time_point wall = std::chrono::system_clock::now();
    std::shared_ptr<std::vector<LogRecord>> logs = std::make_shared<std::vector<LogRecord>>();
    std::shared_ptr<std::mutex> logs_mutex = std::make_shared<std::mutex>();
    std::unique_ptr<ServerManager> m;

    explicit Fixture(std::function<void(ServerConfig&)> tweak = {}, bool start = true) {
        ServerOptions o;
        o.config = base_config(dir);
        if (tweak) tweak(o.config);
        o.sessions = &sessions;
        o.resources = &resources;
        o.log_to_files = false;
        o.clock = [this] { return now; };
        o.wall_clock = [this] { return wall; };
        auto logs_copy = logs;
        auto mutex_copy = logs_mutex;
        o.log_sinks.push_back(std::make_shared<CallbackSink>([logs_copy, mutex_copy](const LogRecord& r) {
            std::lock_guard lock(*mutex_copy);
            logs_copy->push_back(r);
        }));
        auto created = ServerManager::create(std::move(o));
        if (!created) std::printf("create failed: %s\n", created.error().message().c_str());
        CHECK(created.ok());
        m = std::move(created).value();
        if (start) CHECK(m->start().ok());
    }
    CommandResult run(std::string_view identity, std::string_view line, InvocationSource src = InvocationSource::Console) {
        return m->execute(Invoker{std::string(identity), src, {}}, line);
    }
    bool logged(std::string_view text) {
        std::lock_guard lock(*logs_mutex);
        for (const auto& r : *logs) {
            if (r.message.find(text) != std::string::npos) return true;
            for (const auto& f : r.fields)
                if (f.value.find(text) != std::string::npos) return true;
        }
        return false;
    }
};

const Invoker kConsole{std::string(kConsoleIdentity), InvocationSource::Console, {}};

// ---- minimal HTTP client --------------------------------------------------------------------

struct HttpReply {
    int status = 0;
    std::string body;
    Json json;
};

struct WinsockInit {
#if defined(_WIN32)
    WinsockInit() {
        WSADATA w;
        WSAStartup(MAKEWORD(2, 2), &w);
    }
    ~WinsockInit() { WSACleanup(); }
#else
    WinsockInit() {} // user-provided: a guard object, not an unused variable
#endif
};

std::string raw_http(std::uint16_t port, const std::string& request) {
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
#if defined(_WIN32)
    const DWORD timeout = 10000;
#else
    const timeval timeout{10, 0};
#endif
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    if (::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        closesocket(s);
        return {};
    }
    ::send(s, request.data(), static_cast<int>(request.size()), 0);
    std::string out;
    char buf[4096];
    for (int n; (n = ::recv(s, buf, sizeof(buf), 0)) > 0;) out.append(buf, static_cast<std::size_t>(n));
    closesocket(s);
    return out;
}

HttpReply parse_reply(const std::string& raw) {
    HttpReply r;
    if (raw.size() > 12) r.status = std::atoi(raw.substr(9, 3).c_str());
    const auto p = raw.find("\r\n\r\n");
    if (p != std::string::npos) r.body = raw.substr(p + 4);
    if (auto j = Json::parse(r.body)) r.json = j.value();
    return r;
}

HttpReply http(std::uint16_t port, const std::string& method, const std::string& path, const std::string& token,
               const std::string& body = {}) {
    std::string req = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    if (!token.empty()) req += "Authorization: Bearer " + token + "\r\n";
    if (method == "POST") req += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    req += "\r\n" + body;
    return parse_reply(raw_http(port, req));
}

/// Calls update() on the owner thread until `done` (requests from other threads are
/// executed inside update()).
template <class F>
void pump(ServerManager& m, F&& done, std::chrono::milliseconds limit = 10s) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (!done() && std::chrono::steady_clock::now() < end) {
        m.update();
        std::this_thread::sleep_for(1ms);
    }
}

HttpReply call(ServerManager& m, const std::string& method, const std::string& path, const std::string& token,
               const std::string& body = {}) {
    HttpReply r;
    std::atomic<bool> done{false};
    std::thread t([&] {
        r = http(m.api_port(), method, path, token, body);
        done = true;
    });
    pump(m, [&] { return done.load(); });
    t.join();
    return r;
}

struct ApiSetup {
    std::string admin_token, mod_token, viewer_token;
};

ApiSetup enable_api(ServerConfig& c, std::uint32_t rpm = 1000, std::uint32_t failures = 5) {
    ApiSetup s;
    s.admin_token = generate_api_token().value();
    s.mod_token = generate_api_token().value();
    s.viewer_token = generate_api_token().value();
    c.api_enabled = true;
    c.api.port = 0; // any free port
    c.api_requests_per_minute = rpm;
    c.api_auth_failures_per_minute = failures;
    c.api_keys = {{"dashboard", sha256_hex(s.admin_token)}, {"modbot", sha256_hex(s.mod_token)}, {"viewer", sha256_hex(s.viewer_token)}};
    c.roles.push_back({"viewer", "read-only status", {"server.status"}, "", false});
    c.assignments["api:dashboard"] = {"admin"};
    c.assignments["api:modbot"] = {"moderator"};
    c.assignments["api:viewer"] = {"viewer"};
    return s;
}

const char* kValidToml = R"(
[server]
id = "a1b2c3d4-0000-4000-8000-000000000001"
name = "Main"
max_players = 64

[network]
address = "0.0.0.0"
port = 30120

[access]
allowlist = false
[access.assignments]
"steam:1" = ["owner"]
"api:ops" = ["builder"]

[[roles]]
name = "builder"
inherits = "moderator"
permissions = ["resources.*"]

[logging]
level = "debug"
max_files = 3

[management_api]
enabled = true
port = 30121
[[management_api.keys]]
name = "ops"
sha256 = "0000000000000000000000000000000000000000000000000000000000000000"
)";

bool has_diag(const std::vector<ConfigDiagnostic>& d, std::string_view key, std::string_view text = {}) {
    for (const auto& x : d)
        if (x.key == key && x.message.find(text) != std::string::npos) return true;
    return false;
}

} // namespace

// ---- JSON, identities, parsing ---------------------------------------------------------------

MSIX_TEST(json_is_strict_and_round_trips) {
    auto ok = Json::parse(R"( {"a": [1, -2.5e3, true, null, "x\u00e9\ud83d\ude00\n"], "b": {"c": 9007199254740993}} )");
    CHECK(ok.ok());
    const Json& j = ok.value();
    CHECK_EQ(j.find("a")->as_array()[0].as_int(), 1);
    CHECK_EQ(j.find("a")->as_array()[1].as_number(), -2500.0);
    CHECK_EQ(j.find("a")->as_array()[4].as_string(), std::string("x\xc3\xa9\xf0\x9f\x98\x80\n"));
    CHECK_EQ(j.find("b")->find("c")->as_int(), 9007199254740993LL); // integers stay exact
    CHECK(Json::parse(j.dump()).value() == j);
    for (const char* bad : {"", "{", "[1,]", "{\"a\":1,}", "{\"a\":1 \"b\":2}", "01", "1.", ".5", "+1", "\"\\x\"", "\"a\nb\"",
                            "{\"a\":1,\"a\":2}", "\"\\ud800\"", "\"\xc0\xaf\"", "\"\xed\xa0\x80\"", "nul", "[1] [2]", "1e999", "\"\xf4\x90\x80\x80\""})
        CHECK(!Json::parse(bad).ok());
    std::string deep(40, '[');
    deep += std::string(40, ']');
    CHECK(!Json::parse(deep).ok());
    CHECK_EQ(Json::parse(std::string(70 * 1024, ' ')).error().code(), ErrorCode::LimitExceeded);
    CHECK_EQ(Json("a\"b\\c\x01").dump(), std::string("\"a\\\"b\\\\c\\u0001\""));
}

MSIX_TEST(identities_permissions_and_command_lines_are_validated) {
    for (const char* good : {"steam:76561198000000000", "local:alice", "api:dashboard", "discord:a.b_c-d@e"}) CHECK(valid_identity(good));
    for (const char* bad : {"", "steam", ":1", "Steam:1", "steam:", "st eam:1", "steam:a b", "steam:\x01", "averyveryverylongprovider:1",
                            "steam:1:2", "steam:<script>"})
        CHECK(!valid_identity(bad));
    CHECK(valid_permission("players.kick"));
    CHECK(!valid_permission("players.*"));
    CHECK(valid_permission("players.*", true));
    CHECK(!valid_permission("Players.kick"));
    CHECK(!valid_permission("players..kick"));
    CHECK(!valid_permission("*", true));

    auto w = split_command_line(R"(ban add steam:1 "two words" "quote \" and \\ backslash")");
    CHECK(w.ok());
    CHECK_EQ(w.value().size(), 5u);
    CHECK_EQ(w.value()[3], std::string("two words"));
    CHECK_EQ(w.value()[4], std::string("quote \" and \\ backslash"));
    CHECK(!split_command_line("say \"open").ok());
    CHECK(!split_command_line("say \x07").ok());
    CHECK(!split_command_line(std::string(2000, 'a')).ok());
    CHECK_EQ(parse_duration("1h30m").value().count(), 5400);
    CHECK_EQ(parse_duration("7d").value().count(), 7 * 86400);
    for (const char* bad : {"", "10", "m", "5x", "0s", "400d", "-5m"}) CHECK(!parse_duration(bad).ok());
    CHECK_EQ(format_duration(5400s), std::string("1h30m"));

    CommandSpec spec{"ban add", "", "bans.manage",
                     {ArgSpec{"identity", ArgType::Identity}, ArgSpec{"duration", ArgType::Duration, false}, ArgSpec{"reason", ArgType::Text, false}}};
    CHECK(validate_command_spec(spec).ok());
    auto a = parse_command_args(spec, {"steam:1", "cheating", "badly"});
    CHECK(a.ok());
    CHECK(!a.value().has("duration"));
    CHECK_EQ(a.value().text("reason"), std::string("cheating badly"));
    a = parse_command_args(spec, {"steam:1", "2h", "spam"});
    CHECK_EQ(a.value().duration("duration").count(), 7200);
    CHECK(!parse_command_args(spec, {}).ok());
    CHECK(!parse_command_args(spec, {"not-an-identity"}).ok());
    CHECK(!validate_command_spec({"Bad Name", "", "x.y", {}}).ok());
    CHECK(!validate_command_spec({"noperm", "", "", {}}).ok());
    CHECK(!validate_command_spec({"x", "", "a.b", {ArgSpec{"t", ArgType::Text}, ArgSpec{"after", ArgType::Word}}}).ok());
    CHECK(!validate_command_spec({"x", "", "a.b", {ArgSpec{"o", ArgType::Word, false}, ArgSpec{"r", ArgType::Word}}}).ok());
    CHECK_EQ(command_usage(spec), std::string("ban add <identity> [duration] [reason...]"));
    CommandSpec num{"n", "", "a.b", {ArgSpec{"count", ArgType::Integer, true, "", 1, 10}}};
    CHECK(!parse_command_args(num, {"11"}).ok());
    CHECK(!parse_command_args(num, {"3x"}).ok());
    CHECK(!parse_command_args(num, {"3", "4"}).ok());
}

// ---- configuration -------------------------------------------------------------------------

MSIX_TEST(valid_configuration_loads_with_an_environment_overlay) {
    TempDir dir;
    dir.write("server.toml", kValidToml);
    dir.write("server.staging.toml", "[server]\nname = \"Staging\"\n[access]\nmaintenance = true\n");
    std::vector<ConfigDiagnostic> diags;
    auto c = load_server_config(dir.path() / "server.toml", "", &diags);
    if (!c) for (const auto& d : diags) std::printf("  %s %s %s\n", d.file.c_str(), d.key.c_str(), d.message.c_str());
    CHECK(c.ok());
    CHECK_EQ(c.value().name, std::string("Main"));
    CHECK_EQ(c.value().max_players, 64u);
    CHECK(c.value().log_level == LogLevel::Debug);
    CHECK_EQ(c.value().log_rotation.max_files, 3u);
    CHECK(c.value().state_directory.is_absolute());
    auto s = load_server_config(dir.path() / "server.toml", "staging", &diags);
    CHECK(s.ok());
    CHECK_EQ(s.value().name, std::string("Staging"));      // overlay replaces
    CHECK_EQ(s.value().max_players, 64u);                  // base kept
    CHECK(s.value().maintenance);
    CHECK_EQ(s.value().files.size(), 2u);
    CHECK(!load_server_config(dir.path() / "server.toml", "production").ok()); // overlay must exist
    CHECK(!load_server_config(dir.path() / "server.toml", "Bad Env").ok());
    CHECK_EQ(load_server_config(dir.path() / "missing.toml").error().code(), ErrorCode::NotFound);
}

MSIX_TEST(invalid_configurations_are_rejected_with_diagnostics) {
    const std::string base = "[server]\nid = \"abcdefgh\"\nname = \"x\"\n";
    struct Case {
        std::string text;
        std::string key;
        std::string message;
    };
    const std::vector<Case> cases = {
        {"[server]\nname = \"x\"\n", "server.id", "required"},
        {"[server]\nid = \"short\"\nname = \"x\"\n", "server.id", "8-64"},
        {"[server]\nid = \"UPPERCASE-ID\"\nname = \"x\"\n", "server.id", "a-z"},
        {base + "max_players = 0\n", "server.max_players", "between"},
        {base + "max_players = \"ten\"\n", "server.max_players", "integer"},
        {base + "max_player = 10\n", "server.max_player", "unknown key"},
        {base + "[network]\naddress = \"example.com\"\n", "network.address", "IPv4 or IPv6"},
        {base + "[network]\nport = 70000\n", "network.port", "between"},
        {base + "[access]\npassword_hash = \"hunter2\"\n", "access.password_hash", "never the password"},
        {base + "[access.assignments]\n\"Steam:1\" = [\"owner\"]\n", "access.assignments.\"Steam:1\"", "invalid identity"},
        {base + "[access.assignments]\n\"steam:1\" = [\"wizard\"]\n", "access.assignments.\"steam:1\"", "unknown role"},
        {base + "[[roles]]\nname = \"child\"\ninherits = \"parent\"\n[[roles]]\nname = \"parent\"\n", "roles[0]", "before"},
        {base + "[[roles]]\nname = \"god\"\npermissions = [\"*\"]\n", "roles[0]", "owner"},
        {base + "[logging]\nlevel = \"loud\"\n", "logging.level", "unknown log level"},
        {base + "[shutdown]\nrestart_warnings = [0]\n", "shutdown.restart_warnings", "1 to 86400"},
        {base + "[management_api]\nenabled = true\n", "management_api.keys", "no keys"},
        {base + "[management_api]\nenabled = true\naddress = \"0.0.0.0\"\n[[management_api.keys]]\nname = \"k\"\nsha256 = \"" +
             std::string(64, 'a') + "\"\n[access.assignments]\n\"api:k\" = [\"admin\"]\n",
         "management_api.address", "allow_remote"},
        {base + "[[management_api.keys]]\nname = \"k\"\nsha256 = \"nothex\"\n", "management_api.keys[0].sha256", "64"},
        {base + "[[management_api.keys]]\nname = \"k\"\nsha256 = \"" + std::string(64, 'a') + "\"\n", "access.assignments", "no roles"},
    };
    for (const auto& c : cases) {
        std::vector<ConfigDiagnostic> diags;
        auto r = parse_server_config(c.text, {}, &diags);
        if (r.ok() || !has_diag(diags, c.key, c.message)) {
            std::printf("  case for %s did not produce the expected diagnostic:\n", c.key.c_str());
            for (const auto& d : diags) std::printf("    [%s] %s\n", d.key.c_str(), d.message.c_str());
        }
        CHECK(!r.ok());
        CHECK_EQ(r.error().code(), ErrorCode::InvalidConfig);
        CHECK(has_diag(diags, c.key, c.message));
    }
    std::vector<ConfigDiagnostic> diags;
    CHECK(!parse_server_config("[server\nid=", {}, &diags).ok()); // syntax error with a line number
    CHECK(!diags.empty() && diags[0].message.find("line") != std::string::npos);
    // A hand-built configuration is checked by create() too.
    ServerOptions o;
    o.config.id = "bad";
    o.config.name = "x";
    o.log_to_files = false;
    CHECK_EQ(ServerManager::create(o).error().code(), ErrorCode::InvalidConfig);
}

MSIX_TEST(passwords_and_api_tokens_are_hashed) {
    auto h = hash_password("correct horse", 10'000);
    CHECK(h.ok());
    CHECK(h.value().starts_with("pbkdf2-sha256$10000$"));
    CHECK(h.value().find("correct") == std::string::npos);
    CHECK(verify_password("correct horse", h.value()));
    CHECK(!verify_password("correct horsE", h.value()));
    CHECK(!verify_password("correct horse", "pbkdf2-sha256$1$AAAA$AAAA"));
    CHECK(!verify_password("x", "garbage"));
    CHECK(hash_password("x", 10'000).value() != hash_password("x", 10'000).value()); // salted
    const auto t1 = generate_api_token().value(), t2 = generate_api_token().value();
    CHECK(t1 != t2);
    CHECK(t1.starts_with("msx_"));
    CHECK_EQ(t1.size(), 47u);
    CHECK_EQ(sha256_hex("abc"), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
}

// ---- access control ------------------------------------------------------------------------

MSIX_TEST(access_is_default_deny_with_inheritance) {
    AccessControl ac;
    CHECK(!ac.allowed("steam:nobody", "server.status"));
    CHECK(ac.allowed(kConsoleIdentity, "config.manage"));
    CHECK(ac.assign("steam:m", "moderator").ok());
    CHECK(ac.assign("steam:a", "admin").ok());
    CHECK(ac.assign("steam:o", "owner").ok());
    CHECK(ac.allowed("steam:m", "players.kick"));
    CHECK(!ac.allowed("steam:m", "resources.manage"));
    CHECK(ac.allowed("steam:a", "players.kick"));          // inherited from moderator
    CHECK(ac.allowed("steam:a", "resources.manage"));
    CHECK(!ac.allowed("steam:a", "config.manage"));
    CHECK(ac.allowed("steam:o", "anything.at.all"));
    CHECK(ac.define_role({"builder", "", {"resources.*"}, "moderator"}).ok());
    CHECK(ac.assign("steam:b", "builder").ok());
    CHECK(ac.allowed("steam:b", "resources.manage"));      // wildcard
    CHECK(ac.allowed("steam:b", "players.kick"));          // inherited
    CHECK(!ac.allowed("steam:b", "resourcesx.manage"));
    CHECK(!ac.allowed("steam:b", "roles.manage"));
    CHECK(!ac.allowed("Steam:b", "players.kick"));         // malformed identities hold nothing
    CHECK(!ac.allowed("steam:b", "Players.Kick"));
    CHECK_EQ(ac.define_role({"builder", "", {}}).code(), ErrorCode::AlreadyExists);
    CHECK_EQ(ac.define_role({"x", "", {}, "nope"}).code(), ErrorCode::NotFound);
    CHECK(!ac.define_role({"x", "", {"*"}}).ok());
    CHECK(!ac.define_role({"x", "", {}, "owner"}).ok());
    CHECK(!ac.assign("not valid", "admin").ok());
    CHECK_EQ(ac.assign("steam:z", "wizard").code(), ErrorCode::NotFound);
}

MSIX_TEST(privilege_escalation_is_refused) {
    AccessControl ac;
    CHECK(ac.define_role({"helper", "can manage roles but little else", {"roles.manage", "players.kick"}}).ok());
    CHECK(ac.assign("steam:o", "owner", true).ok());
    CHECK(ac.assign("steam:a", "admin").ok());
    CHECK(ac.assign("steam:a2", "admin").ok());
    CHECK(ac.assign("steam:h", "helper").ok());
    // Nobody grants what they do not hold.
    CHECK_EQ(ac.assign_as("steam:h", "steam:x", "admin").code(), ErrorCode::PermissionDenied);
    CHECK_EQ(ac.assign_as("steam:a", "steam:x", "owner").code(), ErrorCode::PermissionDenied);
    // Nobody changes their own roles.
    CHECK_EQ(ac.assign_as("steam:a", "steam:a", "moderator").code(), ErrorCode::PermissionDenied);
    // Nobody demotes someone more privileged.
    CHECK_EQ(ac.revoke_as("steam:h", "steam:a", "admin").code(), ErrorCode::PermissionDenied);
    CHECK_EQ(ac.revoke_as("steam:a", "steam:o", "owner").code(), ErrorCode::PermissionDenied);
    // Without roles.manage, nothing.
    CHECK(ac.assign("steam:m", "moderator").ok());
    CHECK_EQ(ac.assign_as("steam:m", "steam:x", "moderator").code(), ErrorCode::PermissionDenied);
    // Allowed: an admin grants moderator; the owner grants owner.
    CHECK(ac.assign_as("steam:a", "steam:x", "moderator").ok());
    CHECK(ac.assign_as("steam:o", "steam:o2", "owner").ok());
    // Pinned (configuration) assignments and the last owner stay.
    CHECK_EQ(ac.revoke_as("steam:o2", "steam:o", "owner").code(), ErrorCode::InvalidState);
    CHECK(ac.revoke_as("steam:o", "steam:o2", "owner").ok());
    AccessControl solo;
    CHECK(solo.assign("steam:only", "owner").ok());
    CHECK(solo.assign("steam:other", "owner").ok());
    CHECK(solo.revoke_as("steam:only", "steam:other", "owner").ok());
    CHECK(solo.assign("steam:third", "owner").ok());
    CHECK(solo.revoke_as("steam:third", "steam:only", "owner").ok());
    CHECK_EQ(solo.revoke_as(std::string(kConsoleIdentity), "steam:third", "owner").code(), ErrorCode::InvalidState); // last owner
    // Malformed identities.
    CHECK_EQ(ac.assign_as("steam:o", "STEAM:x", "moderator").code(), ErrorCode::InvalidArgument);
    CHECK_EQ(ac.assign_as("bad actor", "steam:x", "moderator").code(), ErrorCode::InvalidArgument);
}

// ---- commands ------------------------------------------------------------------------------

MSIX_TEST(commands_check_permissions_and_arguments) {
    Fixture f;
    f.sessions.add("s1", "steam:player1");
    auto r = f.run("steam:mod1", "players");
    CHECK(r.ok());
    CHECK_EQ(r.data.find("sessions")->as_array().size(), 1u);
    // Moderators cannot manage resources; unknown identities can do nothing.
    CHECK_EQ(f.run("steam:mod1", "resource stop core").code, ErrorCode::PermissionDenied);
    CHECK_EQ(f.run("steam:stranger", "status").code, ErrorCode::PermissionDenied);
    CHECK_EQ(f.run("not-an-identity", "status").code, ErrorCode::InvalidArgument);
    CHECK_EQ(f.run("steam:admin1", "frobnicate").code, ErrorCode::NotFound);
    CHECK_EQ(f.run("steam:admin1", "kick").code, ErrorCode::InvalidArgument);
    CHECK_EQ(f.run("steam:admin1", "audit 5000").code, ErrorCode::InvalidArgument);
    CHECK_EQ(f.run("steam:admin1", "say \"unterminated").code, ErrorCode::InvalidArgument);
    CHECK(f.resources.calls.size() == 1u); // only start_all at start
    // help lists only what the invoker may run.
    const auto help_mod = f.run("steam:mod1", "help").message;
    CHECK(help_mod.find("kick") != std::string::npos);
    CHECK(help_mod.find("resource stop") == std::string::npos);
    CHECK(f.run("steam:stranger", "help").ok());
    // Every attempt is audited, denials included.
    const auto denied_before = f.m->audit().denied();
    (void)f.run("steam:mod1", "config show");
    CHECK_EQ(f.m->audit().denied(), denied_before + 1);
    const auto entries = f.m->audit().recent(1);
    CHECK_EQ(entries.back().actor, std::string("steam:mod1"));
    CHECK_EQ(entries.back().outcome, std::string("denied"));
    // Custom commands: registration, duplicates, exceptions.
    CHECK(f.m->register_command({"game weather", "Set the weather", "game.weather", {ArgSpec{"kind", ArgType::Word}}},
                                [](const Invoker&, const CommandArgs& a) { return CommandResult::success("weather is " + a.text("kind")); })
              .ok());
    CHECK_EQ(f.m->register_command({"kick", "dup", "x.y", {}}, [](const Invoker&, const CommandArgs&) { return CommandResult{}; }).code(),
             ErrorCode::AlreadyExists);
    CHECK(f.m->register_command({"boom", "throws", "x.y", {}}, [](const Invoker&, const CommandArgs&) -> CommandResult {
                  throw std::runtime_error("secret internals");
              }).ok());
    CHECK_EQ(f.run("steam:admin1", "game weather rain").code, ErrorCode::PermissionDenied); // custom permission not granted to admin
    CHECK_EQ(f.run("steam:owner1", "game weather rain").message, std::string("weather is rain"));
    const auto boom = f.run("steam:owner1", "boom");
    CHECK_EQ(boom.code, ErrorCode::Internal);
    CHECK(boom.message.find("secret") == std::string::npos); // details only in the log
    CHECK(f.logged("secret internals"));
}

MSIX_TEST(session_and_policy_commands_work) {
    Fixture f;
    f.sessions.add("s1", "steam:player1");
    f.sessions.add("s2", "steam:admin1");
    CHECK(f.run("steam:mod1", "announce \"Event at 8pm\"").ok());
    CHECK_EQ(f.sessions.messages.back(), std::string("*:Event at 8pm"));
    CHECK(f.run("steam:mod1", "kick s1 spamming chat").ok());
    CHECK_EQ(f.sessions.kicked.back(), std::string("s1:spamming chat"));
    CHECK_EQ(f.run("steam:mod1", "kick s2").code, ErrorCode::PermissionDenied); // a moderator cannot kick an admin
    CHECK_EQ(f.run("steam:mod1", "kick s9").code, ErrorCode::NotFound);
    // Bans disconnect, persist and expire.
    f.sessions.add("s3", "steam:cheater");
    CHECK(f.run("steam:mod1", "ban add steam:cheater 1h aimbot").ok());
    CHECK_EQ(f.sessions.kicked.back(), std::string("s3:banned: aimbot"));
    CHECK_EQ(f.run("steam:mod1", "ban add steam:cheater").code, ErrorCode::AlreadyExists);
    CHECK_EQ(f.run("steam:mod1", "ban add steam:admin1").code, ErrorCode::PermissionDenied); // no banning up
    CHECK_EQ(f.run("steam:mod1", "ban add steam:mod1").code, ErrorCode::InvalidArgument);
    CHECK_EQ(f.m->bans().size(), 1u);
    CHECK(read_file(f.dir.path() / "state" / "state.toml").find("steam:cheater") != std::string::npos);
    f.wall += 2h;
    CHECK(f.m->bans().empty());
    // Allowlist.
    CHECK_EQ(f.run("steam:mod1", "allowlist add steam:friend").code, ErrorCode::PermissionDenied);
    CHECK(f.run("steam:admin1", "allowlist add steam:friend").ok());
    CHECK_EQ(f.run("steam:admin1", "allowlist add steam:friend").code, ErrorCode::AlreadyExists);
    CHECK_EQ(f.run("steam:mod1", "allowlist list").data.find("entries")->as_array().size(), 1u);
    CHECK(f.run("steam:admin1", "allowlist remove steam:friend").ok());
    CHECK_EQ(f.run("steam:admin1", "allowlist remove steam:friend").code, ErrorCode::NotFound);
    // Roles through commands.
    CHECK(f.run("steam:admin1", "role assign steam:newmod moderator").ok());
    CHECK(f.run("steam:newmod", "players").ok());
    CHECK_EQ(f.run("steam:admin1", "role assign steam:newmod owner").code, ErrorCode::PermissionDenied);
    CHECK_EQ(f.run("steam:newmod", "role assign steam:x moderator").code, ErrorCode::PermissionDenied);
    CHECK(read_file(f.dir.path() / "state" / "state.toml").find("steam:newmod") != std::string::npos);
    // Maintenance.
    CHECK(f.run("steam:admin1", "maintenance on \"back soon\"").ok());
    CHECK(f.m->maintenance());
    CHECK(f.run("steam:admin1", "maintenance off").ok());
}

MSIX_TEST(resource_commands_reach_the_controller) {
    Fixture f;
    CHECK(f.run("steam:admin1", "resource list").ok());
    CHECK(f.run("steam:admin1", "resource restart core").ok());
    CHECK(f.run("steam:admin1", "resource stop core").ok());
    CHECK_EQ(f.resources.states["core"], std::string("stopped"));
    CHECK_EQ(f.run("steam:admin1", "resource start missing").code, ErrorCode::NotFound);
    CHECK_EQ(f.resources.calls.back(), std::string("start missing"));

    // With the real resource framework through the adapter.
    TempDir dir;
    dir.write("demo.hello/resource.toml", "[resource]\nid = \"demo.hello\"\nversion = \"1.2.0\"\nscripts = [\"main.lua\"]\npermissions = [\"commands.register\"]\n");
    dir.write("demo.hello/main.lua", "msix.commands.register('hello', 'greets', function(args, who) return 'hello ' .. who.name end)\n");
    dir.write("demo.bad/resource.toml", "[resource]\nid = \"demo.bad\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\n");
    dir.write("demo.bad/main.lua", "error('broken on purpose')\n");
    msix::script::ManagerConfig sc;
    sc.resources_directory = dir.path();
    sc.grant_to_all = {"commands.register"};
    auto rm = msix::script::ResourceManager::create(sc).value();
    rm->discover();
    ScriptingResourceController controller(*rm);
    ServerOptions o;
    o.config = base_config(dir);
    o.resources = &controller;
    o.log_to_files = false;
    auto m = ServerManager::create(std::move(o)).value();
    ScriptingErrorForwarder forward(*m);
    rm->set_observer(&forward);
    CHECK(register_script_command(*m, *rm).ok());
    CHECK(m->start().ok()); // autostart: demo.bad fails, the server still runs
    CHECK(m->state() == ServerState::Running);
    const auto snap = m->snapshot();
    CHECK_EQ(snap.resources.size(), 2u);
    CHECK_EQ(snap.resources_failed, 1u);
    CHECK(snap.health == Health::Degraded);
    CHECK(snap.errors_total >= 1u);
    auto hello = m->execute({"steam:admin1", InvocationSource::Console, {}}, "script hello");
    CHECK(hello.ok());
    CHECK_EQ(hello.message, std::string("hello steam:admin1"));
    CHECK_EQ(m->execute({"steam:mod1", InvocationSource::Console, {}}, "script hello").code, ErrorCode::PermissionDenied);
    CHECK(m->execute(kConsole, "resource stop demo.hello").ok());
    CHECK_EQ(rm->resource("demo.hello").value().state, msix::script::ResourceState::Stopped);
    CHECK(m->stop().ok());
    rm->set_observer(nullptr);
    // The transport adapter compiles against the frozen transport API (no change needed).
#if defined(MSIX_TEST_HAS_TRANSPORT)
    static_assert(std::is_constructible_v<TransportStatsProvider, const msix::net::Transport&>);
#endif
}

// ---- lifecycle -----------------------------------------------------------------------------

MSIX_TEST(startup_and_shutdown_are_ordered_and_graceful) {
    Fixture f({}, false);
    std::vector<std::string> journal;
    CHECK(f.m->add_component(std::make_shared<FakeComponent>("world", journal)).ok());
    CHECK(f.m->add_component(std::make_shared<FakeComponent>("network", journal)).ok());
    CHECK_EQ(f.m->add_component(std::make_shared<FakeComponent>("world", journal)).code(), ErrorCode::AlreadyExists);
    CHECK(f.m->state() == ServerState::Stopped);
    CHECK_EQ(f.m->admit({"steam:p", "p", "1.2.3.4", ""}).code, ErrorCode::InvalidState);
    CHECK(f.m->start().ok());
    CHECK(f.m->state() == ServerState::Running);
    CHECK_EQ(f.m->start().code(), ErrorCode::InvalidState);
    CHECK_EQ(f.m->add_component(std::make_shared<FakeComponent>("late", journal)).code(), ErrorCode::InvalidState);
    CHECK(fs::exists(f.dir.path() / "state" / "server.running"));
    f.sessions.add("s1", "steam:p1");
    f.sessions.add("s2", "steam:p2");
    CHECK(f.m->stop("maintenance window").ok());
    CHECK(f.m->state() == ServerState::Stopped);
    CHECK((journal == std::vector<std::string>{"start world", "start network", "stop network", "stop world"}));
    CHECK(f.sessions.list.empty());
    CHECK_EQ(f.sessions.kicked.size(), 2u);
    CHECK_EQ(f.sessions.kicked[0], std::string("s1:maintenance window"));
    CHECK_EQ(f.sessions.messages.back(), std::string("*:Server: maintenance window"));
    CHECK_EQ(f.resources.calls.back(), std::string("stop_all"));
    CHECK(!fs::exists(f.dir.path() / "state" / "server.running")); // clean stop
    // Graceful restart in-process.
    journal.clear();
    CHECK(f.m->start().ok());
    CHECK(f.m->restart().ok());
    CHECK(f.m->state() == ServerState::Running);
    CHECK((journal == std::vector<std::string>{"start world", "start network", "stop network", "stop world", "start world", "start network"}));
}

MSIX_TEST(failed_startup_rolls_back_and_can_retry) {
    Fixture f({}, false);
    std::vector<std::string> journal;
    auto bad = std::make_shared<FakeComponent>("database", journal, true);
    CHECK(f.m->add_component(std::make_shared<FakeComponent>("world", journal)).ok());
    CHECK(f.m->add_component(bad).ok());
    const Status st = f.m->start();
    CHECK(!st.ok());
    CHECK(st.message().find("database") != std::string::npos);
    CHECK(f.m->state() == ServerState::Failed);
    CHECK((journal == std::vector<std::string>{"start world", "start database", "stop world"})); // rolled back
    CHECK(f.m->snapshot().health == Health::Unhealthy);
    CHECK(f.m->start().code() != ErrorCode::InvalidState); // Failed allows another attempt
}

MSIX_TEST(unclean_shutdown_is_detected_and_state_persists) {
    TempDir dir;
    auto make = [&] {
        ServerOptions o;
        o.config = base_config(dir);
        o.log_to_files = false;
        return ServerManager::create(std::move(o)).value();
    };
    {
        auto m = make();
        CHECK(m->start().ok());
        CHECK(m->add_ban(kConsole, "steam:griefer", std::nullopt, "griefing").ok());
        CHECK(m->allowlist_add(kConsole, "steam:vip").ok());
        CHECK(m->assign_role(kConsole, "steam:helper", "moderator").ok());
        // Simulate a crash: the run marker stays because stop() never runs.
        const auto marker = dir.path() / "state" / "server.running";
        CHECK(fs::exists(marker));
        fs::copy_file(marker, dir.path() / "marker.bak");
    }
    fs::copy_file(dir.path() / "marker.bak", dir.path() / "state" / "server.running", fs::copy_options::overwrite_existing);
    auto m = make();
    CHECK(m->start().ok());
    CHECK(m->snapshot().recovered_from_unclean_shutdown);
    const auto bans = m->bans();
    CHECK_EQ(bans.size(), 1u);
    CHECK_EQ(bans[0].reason, std::string("griefing"));
    CHECK_EQ(m->allowlist().size(), 1u);
    CHECK(m->access().allowed("steam:helper", "players.kick"));
    // A corrupted state file is reported, not silently replaced.
    CHECK(m->stop().ok());
    m.reset();
    std::ofstream(dir.path() / "state" / "state.toml") << "[bans\nbroken";
    auto broken = make();
    CHECK(!broken->start().ok());
    CHECK(broken->state() == ServerState::Failed);
}

MSIX_TEST(scheduled_restart_warns_and_can_be_cancelled) {
    Fixture f;
    int restarts = 0;
    std::string why;
    f.m->set_restart_handler([&](const std::string& reason) {
        ++restarts;
        why = reason;
    });
    CHECK(f.run("steam:admin1", "restart schedule 2m \"weekly update\"").ok());
    CHECK_EQ(f.sessions.messages.back(), std::string("*:Server restart in 2m: weekly update"));
    CHECK_EQ(f.m->restart_in()->count(), 120);
    f.now += 61s;
    f.m->update();
    CHECK_EQ(f.sessions.messages.back(), std::string("*:Server restart in 1m: weekly update"));
    f.now += 50s;
    f.m->update();
    CHECK_EQ(f.sessions.messages.back(), std::string("*:Server restart in 10s: weekly update"));
    CHECK_EQ(restarts, 0);
    f.now += 10s;
    f.m->update();
    CHECK_EQ(restarts, 1);
    CHECK_EQ(why, std::string("weekly update"));
    CHECK(!f.m->restart_in());
    CHECK(f.run("steam:admin1", "restart schedule 30s").ok());
    CHECK(f.run("steam:admin1", "restart cancel").ok());
    f.now += 1min;
    f.m->update();
    CHECK_EQ(restarts, 1);
    CHECK_EQ(f.run("steam:mod1", "restart schedule 1m").code, ErrorCode::PermissionDenied);
    CHECK_EQ(f.run("steam:admin1", "restart cancel").code, ErrorCode::NotFound);
    // Without a handler the restart happens in-process.
    Fixture g;
    CHECK(g.m->schedule_restart(5s, "").ok());
    g.now += 6s;
    g.m->update();
    CHECK(g.m->state() == ServerState::Running);
    CHECK(g.logged("running -> stopping")); // it really restarted
}

// ---- admission ------------------------------------------------------------------------------

MSIX_TEST(admission_applies_bans_maintenance_allowlist_password_capacity) {
    const std::string hash = hash_password("letmein", 10'000).value();
    Fixture f([&](ServerConfig& c) {
        c.password_hash = hash;
        c.max_players = 2;
    });
    auto join = [&](std::string id, std::string pw = "letmein", std::string addr = "10.0.0.1") {
        return f.m->admit({std::move(id), "name", std::move(addr), std::move(pw)});
    };
    CHECK(join("steam:p1").allowed);
    CHECK_EQ(join("steam:p1", "wrong").code, ErrorCode::PermissionDenied);
    CHECK_EQ(join("bad identity").code, ErrorCode::InvalidArgument);
    CHECK_EQ(join(std::string(kConsoleIdentity)).code, ErrorCode::InvalidArgument);
    // Ban with expiry.
    CHECK(f.m->add_ban(kConsole, "steam:p2", 10min, "toxic").ok());
    const auto banned = join("steam:p2");
    CHECK(!banned.allowed);
    CHECK(banned.reason.find("toxic") != std::string::npos);
    f.wall += 11min;
    CHECK(join("steam:p2").allowed);
    // Maintenance: staff (server.join.maintenance) only.
    CHECK(f.m->set_maintenance(true, "Upgrading").ok());
    CHECK_EQ(join("steam:p3").reason, std::string("Upgrading"));
    CHECK(join("steam:admin1").allowed);
    CHECK(f.m->set_maintenance(false).ok());
    // Capacity: admins may exceed it.
    f.sessions.add("s1", "steam:p1");
    f.sessions.add("s2", "steam:p2");
    CHECK_EQ(join("steam:p4").code, ErrorCode::LimitExceeded);
    CHECK(join("steam:admin1").allowed);
    f.sessions.list.clear();
    // Password attempts are limited per address.
    for (int i = 0; i < 5; ++i) CHECK_EQ(join("steam:p5", "guess" + std::to_string(i), "10.9.9.9").code, ErrorCode::PermissionDenied);
    CHECK_EQ(join("steam:p5", "letmein", "10.9.9.9").code, ErrorCode::LimitExceeded); // locked even with the right one
    f.now += 61s;
    CHECK(join("steam:p5", "letmein", "10.9.9.9").allowed);
    const auto snap = f.m->snapshot();
    CHECK(snap.joins_denied >= 9u);
    CHECK(snap.joins_allowed >= 4u);
    CHECK(!f.logged("letmein")); // the password never reaches the log
}

MSIX_TEST(allowlist_admits_only_listed_identities) {
    Fixture f([](ServerConfig& c) { c.allowlist = true; });
    CHECK_EQ(f.m->admit({"steam:guest", "g", "", ""}).code, ErrorCode::PermissionDenied);
    CHECK(f.m->allowlist_add(kConsole, "steam:guest").ok());
    CHECK(f.m->admit({"steam:guest", "g", "", ""}).allowed);
    CHECK(f.m->admit({"steam:admin1", "a", "", ""}).allowed); // allowlist managers are not locked out
    CHECK_EQ(f.m->admit({"steam:mod1", "m", "", ""}).code, ErrorCode::PermissionDenied);
}

// ---- logging and monitoring -----------------------------------------------------------------

MSIX_TEST(logs_rotate_and_redact_secrets) {
    TempDir dir;
    auto sink = RotatingFileSink::open(dir.path() / "logs" / "server.log", {2048, 3});
    CHECK(sink.ok());
    Logger log;
    log.add_sink(sink.value());
    log.add_secret("hunter2-password");
    for (int i = 0; i < 100; ++i)
        log.log(LogLevel::Info, "test", "line " + std::to_string(i) + " with hunter2-password inside",
                {{"api_key", "abc"}, {"monkey", "visible"}, {"user", "bob"}});
    log.log(LogLevel::Debug, "test", "below the level");
    log.flush();
    sink.value()->flush();
    CHECK(fs::exists(dir.path() / "logs" / "server.log"));
    CHECK(fs::exists(dir.path() / "logs" / "server.1.log"));
    CHECK(fs::exists(dir.path() / "logs" / "server.2.log"));
    CHECK(!fs::exists(dir.path() / "logs" / "server.3.log")); // max_files = 3
    for (const char* name : {"server.log", "server.1.log", "server.2.log"}) {
        CHECK(fs::file_size(dir.path() / "logs" / name) <= 2048u);
        const std::string text = read_file(dir.path() / "logs" / name);
        CHECK(text.find("hunter2") == std::string::npos);
        CHECK(text.find("\"api_key\":\"[redacted]\"") != std::string::npos);
        CHECK(text.find("\"monkey\":\"visible\"") != std::string::npos);
        CHECK(text.find("below the level") == std::string::npos);
        std::istringstream lines(text);
        for (std::string line; std::getline(lines, line);) CHECK(Json::parse(line).ok()); // one JSON object per line
    }
    CHECK(read_file(dir.path() / "logs" / "server.log").find("line 99") != std::string::npos);
    CHECK(Logger::sensitive_key("Password"));
    CHECK(Logger::sensitive_key("auth_token"));
    CHECK(Logger::sensitive_key("key"));
    CHECK(!Logger::sensitive_key("keyboard"));
    CHECK(log.redact("Bearer msx_abcdefghijklmnopqrstuvwxyz0123456789").find("msx_abc") == std::string::npos);
    CHECK(!RotatingFileSink::open(dir.path() / "x.log", {10, 3}).ok());
}

MSIX_TEST(server_writes_log_and_audit_files) {
    TempDir dir;
    ServerOptions o;
    o.config = base_config(dir);
    o.config.password_hash = hash_password("s3cret-pass", 10'000).value();
    auto m = ServerManager::create(std::move(o)).value();
    CHECK(m->start().ok());
    (void)m->execute({"steam:mod1", InvocationSource::Console, {}}, "config show");
    (void)m->admit({"steam:p", "p", "1.1.1.1", "s3cret-pass"});
    CHECK(m->stop().ok());
    m.reset();
    const std::string server_log = read_file(dir.path() / "logs" / "server.log");
    const std::string audit_log = read_file(dir.path() / "logs" / "audit.log");
    CHECK(server_log.find("running -> stopping") != std::string::npos);
    CHECK(server_log.find("pbkdf2") == std::string::npos);
    CHECK(audit_log.find("command config show") != std::string::npos);
    CHECK(audit_log.find("\"outcome\":\"denied\"") != std::string::npos);
}

MSIX_TEST(monitoring_reports_health_and_activity) {
    Fixture f([](ServerConfig& c) { c.errors_warn_per_minute = 3; });
    f.sessions.add("s1", "steam:p1");
    auto s = f.m->snapshot();
    CHECK(s.state == ServerState::Running);
    CHECK_EQ(s.sessions, 1u);
    CHECK_EQ(s.max_players, 4u);
    CHECK_EQ(s.resources.size(), 2u);
    CHECK_EQ(s.resources_failed, 1u);
    CHECK(s.health == Health::Degraded);     // a failed resource
    CHECK(s.working_set_bytes > 0u);
    CHECK(s.threads >= 1u);
    CHECK(!s.network.has_value());
    f.resources.states["broken"] = "started";
    CHECK(f.m->snapshot().health == Health::Ok);
    for (int i = 0; i < 3; ++i) f.m->report_error("application", "tick overran by 50 ms, token msx_abcdefghijklmnopqrstuvwxyz");
    s = f.m->snapshot();
    CHECK(s.health == Health::Degraded);
    CHECK_EQ(s.errors_last_minute, 3u);
    CHECK(s.recent_errors.back().message.find("msx_") == std::string::npos);
    f.now += 2min;
    CHECK(f.m->snapshot().health == Health::Ok);
    (void)f.run("steam:mod1", "players");
    (void)f.run("steam:mod1", "config show");
    s = f.m->snapshot();
    CHECK(s.commands_executed >= 1u);
    CHECK(s.commands_denied >= 1u);
    const Json j = to_json(s);
    CHECK_EQ(j.find("health")->find("status")->as_string(), std::string("ok"));
    CHECK(j.find("process")->find("working_set_bytes")->as_int() > 0);
    CHECK(Json::parse(j.dump()).ok());
}

MSIX_TEST(configuration_reload_applies_safe_changes_only) {
    TempDir dir;
    const std::string text = std::string(kValidToml);
    dir.write("server.toml", text);
    ServerOptions o;
    o.config = load_server_config(dir.path() / "server.toml").value();
    o.config_file = dir.path() / "server.toml";
    o.log_to_files = false;
    auto m = ServerManager::create(std::move(o)).value();
    std::string changed = text;
    changed.replace(changed.find("name = \"Main\""), 13, "name = \"Renamed\"");
    changed.replace(changed.find("port = 30120"), 12, "port = 30200");
    changed.replace(changed.find("max_players = 64"), 16, "max_players = 32");
    dir.write("server.toml", changed);
    auto r = m->execute(kConsole, "config reload");
    CHECK(r.ok());
    CHECK_EQ(m->config().name, std::string("Renamed"));
    CHECK_EQ(m->config().max_players, 32u);
    CHECK_EQ(m->config().game.port, 30120u); // needs a restart
    const auto pending = r.data.find("requires_restart")->as_array();
    CHECK(std::any_of(pending.begin(), pending.end(), [](const Json& k) { return k.as_string() == "network"; }));
    dir.write("server.toml", "[server]\nid = 1\n");
    CHECK_EQ(m->execute(kConsole, "config reload").code, ErrorCode::InvalidConfig);
    CHECK_EQ(m->config().name, std::string("Renamed")); // an invalid file changes nothing
    CHECK_EQ(m->execute({"api:ops", InvocationSource::Api, {}}, "config reload").code, ErrorCode::PermissionDenied);
}

// ---- management API ---------------------------------------------------------------------------

MSIX_TEST(management_api_authenticates_and_authorises) {
    WinsockInit wsa;
    ApiSetup keys;
    Fixture f([&](ServerConfig& c) { keys = enable_api(c); });
    f.sessions.add("s1", "steam:p1");
    CHECK(f.m->api_port() != 0);
    auto r = call(*f.m, "GET", "/api/v1/status", keys.admin_token);
    CHECK_EQ(r.status, 200);
    CHECK(r.json.find("ok")->as_bool());
    CHECK_EQ(r.json.find("data")->find("name")->as_string(), std::string("Test server"));
    CHECK_EQ(r.json.find("data")->find("sessions")->as_int(), 1);
    // No key, a wrong key, a malformed header.
    CHECK_EQ(call(*f.m, "GET", "/api/v1/status", "").status, 401);
    CHECK_EQ(call(*f.m, "GET", "/api/v1/status", "msx_not-a-real-token-at-all-000000000000").status, 401);
    // Role-based authorisation.
    CHECK_EQ(call(*f.m, "GET", "/api/v1/status", keys.viewer_token).status, 200);
    CHECK_EQ(call(*f.m, "GET", "/api/v1/sessions", keys.viewer_token).status, 403);
    CHECK_EQ(call(*f.m, "GET", "/api/v1/sessions", keys.mod_token).status, 200);
    CHECK_EQ(call(*f.m, "GET", "/api/v1/config", keys.mod_token).status, 403);
    auto cfg = call(*f.m, "GET", "/api/v1/config", keys.admin_token);
    CHECK_EQ(cfg.status, 200);
    CHECK(cfg.body.find(keys.admin_token) == std::string::npos);
    CHECK(cfg.body.find(sha256_hex(keys.admin_token)) == std::string::npos); // hashes are not shown either
    CHECK_EQ(call(*f.m, "GET", "/api/v1/resources", keys.admin_token).json.find("data")->find("resources")->as_array().size(), 2u);
    CHECK_EQ(call(*f.m, "GET", "/api/v1/health", keys.admin_token).status, 200);
    CHECK_EQ(call(*f.m, "GET", "/api/v1/audit?limit=2", keys.admin_token).json.find("data")->find("entries")->as_array().size(), 2u);
    // Commands through the API use the same permissions as the console.
    auto kick = call(*f.m, "POST", "/api/v1/commands", keys.mod_token, R"({"command":"kick","args":["s1","afk too long"]})");
    CHECK_EQ(kick.status, 200);
    CHECK_EQ(f.sessions.kicked.back(), std::string("s1:afk too long"));
    CHECK_EQ(call(*f.m, "POST", "/api/v1/commands", keys.mod_token, R"({"line":"resource stop core"})").status, 403);
    CHECK_EQ(call(*f.m, "POST", "/api/v1/commands", keys.viewer_token, R"({"line":"status"})").status, 200);
    CHECK_EQ(call(*f.m, "POST", "/api/v1/commands", keys.admin_token, R"({"line":"frobnicate"})").status, 404);
    // The audit trail names the API identity.
    bool seen = false;
    for (const auto& e : f.m->audit().recent(50))
        if (e.actor == "api:modbot" && e.action == "command kick" && e.source == "api") seen = true;
    CHECK(seen);
    CHECK(!f.logged(keys.admin_token));
}

MSIX_TEST(management_api_rejects_malformed_requests) {
    WinsockInit wsa;
    ApiSetup keys;
    Fixture f([&](ServerConfig& c) { keys = enable_api(c); });
    const auto port = f.m->api_port();
    auto raw = [&](const std::string& req) {
        std::string out;
        std::atomic<bool> done{false};
        std::thread t([&] {
            out = raw_http(port, req);
            done = true;
        });
        pump(*f.m, [&] { return done.load(); });
        t.join();
        return parse_reply(out);
    };
    const std::string auth = "Authorization: Bearer " + keys.admin_token + "\r\n";
    CHECK_EQ(raw("BREW /api/v1/status HTTP/1.1\r\n\r\n").status, 405);
    CHECK_EQ(raw("GET /api/v1/status HTTP/2.0\r\n\r\n").status, 400);
    CHECK_EQ(raw("GET api/v1/status HTTP/1.1\r\n\r\n").status, 400);
    CHECK_EQ(raw("GARBAGE\r\n\r\n").status, 400);
    CHECK_EQ(raw("GET /api/v1/status HTTP/1.1\r\n" + auth + auth + "\r\n").status, 400);  // duplicate Authorization
    CHECK_EQ(raw("POST /api/v1/commands HTTP/1.1\r\n" + auth + "Transfer-Encoding: chunked\r\n\r\n").status, 501);
    CHECK_EQ(raw("POST /api/v1/commands HTTP/1.1\r\n" + auth + "Content-Length: 999999\r\n\r\n").status, 413);
    CHECK_EQ(raw("POST /api/v1/commands HTTP/1.1\r\n" + auth + "\r\n").status, 400);     // no Content-Length
    CHECK_EQ(raw("GET /api/v1/status HTTP/1.1\r\nX-Big: " + std::string(9000, 'a') + "\r\n\r\n").status, 431);
    CHECK_EQ(call(*f.m, "POST", "/api/v1/commands", keys.admin_token, "{not json").status, 400);
    CHECK_EQ(call(*f.m, "POST", "/api/v1/commands", keys.admin_token, R"({"line":"status","extra":1})").status, 400);
    CHECK_EQ(call(*f.m, "POST", "/api/v1/commands", keys.admin_token, R"({"command":"kick","args":[1,2]})").status, 400);
    CHECK_EQ(call(*f.m, "POST", "/api/v1/status", keys.admin_token, "{}").status, 405);
    CHECK_EQ(call(*f.m, "GET", "/api/v1/nothing", keys.admin_token).status, 404);
    CHECK_EQ(call(*f.m, "GET", "/api/v2/status", keys.admin_token).status, 404);
    CHECK_EQ(call(*f.m, "GET", "/api/v1/audit?limit=0", keys.admin_token).status, 400);
    const auto r = call(*f.m, "GET", "/api/v1/nothing", keys.admin_token);
    CHECK(!r.json.find("ok")->as_bool());
    CHECK_EQ(r.json.find("error")->find("code")->as_string(), std::string("not-found"));
    CHECK(f.m->snapshot().api_rejected >= 10u);
    // The server still answers properly afterwards.
    CHECK_EQ(call(*f.m, "GET", "/api/v1/status", keys.admin_token).status, 200);
}

MSIX_TEST(management_api_rate_limits_and_locks_out_guessing) {
    WinsockInit wsa;
    ApiSetup keys;
    Fixture f([&](ServerConfig& c) { keys = enable_api(c, 10, 3); });
    // Failed authentication: the third failure locks the address out.
    CHECK_EQ(call(*f.m, "GET", "/api/v1/status", "msx_wrong1xxxxxxxxxxxxxxxxxxxxxxxxx").status, 401);
    CHECK_EQ(call(*f.m, "GET", "/api/v1/status", "msx_wrong2xxxxxxxxxxxxxxxxxxxxxxxxx").status, 401);
    CHECK_EQ(call(*f.m, "GET", "/api/v1/status", "msx_wrong3xxxxxxxxxxxxxxxxxxxxxxxxx").status, 429);
    CHECK_EQ(call(*f.m, "GET", "/api/v1/status", keys.admin_token).status, 429); // even with a valid key, for now
    // Request budget (fresh server).
    Fixture g([&](ServerConfig& c) { keys = enable_api(c, 5, 5); });
    int ok = 0, limited = 0;
    for (int i = 0; i < 8; ++i) {
        const int s = call(*g.m, "GET", "/api/v1/status", keys.admin_token).status;
        if (s == 200) ++ok;
        if (s == 429) ++limited;
    }
    CHECK_EQ(ok, 5);
    CHECK_EQ(limited, 3);
}

MSIX_TEST(management_api_serves_concurrent_operations) {
    WinsockInit wsa;
    ApiSetup keys;
    Fixture f([&](ServerConfig& c) {
        keys = enable_api(c, 100000, 5);
        c.api_max_connections = 8;
    });
    for (int i = 0; i < 10; ++i) f.sessions.add("s" + std::to_string(i), "steam:p" + std::to_string(i));
    std::atomic<int> ok{0}, bad{0}, finished{0};
    std::vector<std::thread> clients;
    for (int t = 0; t < 8; ++t) {
        clients.emplace_back([&, t] {
            for (int i = 0; i < 10; ++i) {
                HttpReply r = (i % 2 == 0) ? http(f.m->api_port(), "GET", "/api/v1/status", keys.admin_token)
                                           : http(f.m->api_port(), "POST", "/api/v1/commands", keys.admin_token,
                                                  "{\"line\":\"ban add steam:t" + std::to_string(t) + "x" + std::to_string(i) + "\"}");
                if (r.status == 200) ++ok;
                else ++bad;
            }
            ++finished;
        });
    }
    // Meanwhile the console issues commands on the owner thread.
    int console_ok = 0;
    pump(*f.m, [&] {
        if (f.run(std::string(kConsoleIdentity), "players").ok()) ++console_ok;
        return finished.load() == 8;
    }, 60s);
    for (auto& c : clients) c.join();
    CHECK_EQ(ok.load(), 80);
    CHECK_EQ(bad.load(), 0);
    CHECK(console_ok > 0);
    CHECK_EQ(f.m->bans().size(), 40u); // every ban command ran exactly once
}

MSIX_TEST(management_api_requests_time_out_without_update) {
    WinsockInit wsa;
    ApiSetup keys;
    Fixture f([&](ServerConfig& c) {
        keys = enable_api(c);
        c.api_request_timeout = 300ms;
    });
    // Nobody calls update(): the request is abandoned and must never run later.
    const auto r = http(f.m->api_port(), "POST", "/api/v1/commands", keys.admin_token, R"({"line":"ban add steam:late"})");
    CHECK_EQ(r.status, 503);
    for (int i = 0; i < 10; ++i) f.m->update();
    CHECK(f.m->bans().empty());
}

MSIX_TEST(api_closes_with_the_server_and_disposal_is_clean) {
    WinsockInit wsa;
    ApiSetup keys;
    std::uint16_t port = 0;
    std::vector<std::string> journal;
    {
        Fixture f([&](ServerConfig& c) { keys = enable_api(c); }, false);
        CHECK(f.m->add_component(std::make_shared<FakeComponent>("world", journal)).ok());
        CHECK(f.m->start().ok());
        port = f.m->api_port();
        CHECK_EQ(call(*f.m, "GET", "/api/v1/status", keys.admin_token).status, 200);
        // The API stays open across an in-process restart.
        CHECK(f.m->restart().ok());
        CHECK_EQ(f.m->api_port(), port);
        CHECK_EQ(call(*f.m, "GET", "/api/v1/status", keys.admin_token).status, 200);
        // Destroyed while running: components stop, the API closes.
    }
    CHECK_EQ(journal.back(), std::string("stop world"));
    CHECK(http(port, "GET", "/api/v1/status", keys.admin_token).status == 0); // connection refused
    // Binding the same port twice fails cleanly.
    Fixture a([&](ServerConfig& c) { keys = enable_api(c); });
    Fixture b([&](ServerConfig& c) {
        keys = enable_api(c);
        c.api.port = a.m->api_port();
    }, false);
    CHECK_EQ(b.m->start().code(), ErrorCode::IoError);
    CHECK(b.m->state() == ServerState::Failed);
}

// ---- regression tests for the independent review of msix_server --------------------------------

MSIX_TEST(reloaded_keys_and_roles_apply_at_restart) { // review 1
    WinsockInit wsa;
    TempDir dir;
    const std::string a = generate_api_token().value(), b = generate_api_token().value();
    auto toml = [&](bool with_b) {
        std::string t = "[server]\nid = \"reload-test-0001\"\nname = \"R\"\n[access.assignments]\n\"api:a\" = [\"admin\"]\n";
        if (with_b) t += "\"api:b\" = [\"admin\"]\n\"steam:x\" = [\"admin\"]\n";
        t += "[management_api]\nenabled = true\nport = 0\n[[management_api.keys]]\nname = \"a\"\nsha256 = \"" + sha256_hex(a) + "\"\n";
        if (with_b) t += "[[management_api.keys]]\nname = \"b\"\nsha256 = \"" + sha256_hex(b) + "\"\n";
        return t;
    };
    dir.write("server.toml", toml(true));
    ServerOptions o;
    o.config = load_server_config(dir.path() / "server.toml").value();
    o.config_file = dir.path() / "server.toml";
    o.log_to_files = false;
    auto m = ServerManager::create(std::move(o)).value();
    CHECK(m->start().ok());
    CHECK_EQ(call(*m, "GET", "/api/v1/status", b).status, 200);
    CHECK(m->access().allowed("steam:x", "players.kick"));
    dir.write("server.toml", toml(false)); // key b leaked: remove it and steam:x's role
    const auto r = m->execute(kConsole, "config reload");
    CHECK(r.ok());
    CHECK_EQ(call(*m, "GET", "/api/v1/status", b).status, 200); // still valid until the restart
    CHECK(m->restart().ok());
    CHECK_EQ(call(*m, "GET", "/api/v1/status", b).status, 401); // revoked
    CHECK_EQ(call(*m, "GET", "/api/v1/status", a).status, 200);
    CHECK(!m->access().allowed("steam:x", "players.kick"));
}

MSIX_TEST(stopping_the_server_from_an_api_command_does_not_deadlock) { // review 2
    WinsockInit wsa;
    ApiSetup keys;
    Fixture f([&](ServerConfig& c) {
        keys = enable_api(c);
        c.assignments["api:dashboard"] = {"owner"};
    });
    ServerManager* m = f.m.get();
    CHECK(m->register_command({"shutdown", "Stop the server", "server.shutdown", {}}, [m](const Invoker&, const CommandArgs&) {
        const Status st = m->stop("remote shutdown");
        return st ? CommandResult::success("stopping") : CommandResult::failure(st.code(), st.message());
    }).ok());
    const auto port = m->api_port();
    const auto r = call(*m, "POST", "/api/v1/commands", keys.admin_token, R"({"line":"shutdown"})");
    CHECK_EQ(r.status, 200); // answered, not hung
    CHECK(m->state() == ServerState::Stopped);
    CHECK_EQ(m->api_port(), 0u); // closed after the request finished
    CHECK_EQ(http(port, "GET", "/api/v1/status", keys.admin_token).status, 0);
}

MSIX_TEST(wildcard_holders_are_not_immune) { // review 3
    Fixture f([](ServerConfig& c) { c.roles.push_back({"vip", "", {"server.join.*"}, "", false}); });
    CHECK(f.m->access().assign("steam:vip", "vip").ok());
    f.sessions.add("s1", "steam:vip");
    CHECK_EQ(f.run("steam:admin1", "kick s1").code, ErrorCode::PermissionDenied); // admin lacks the wildcard
    CHECK(f.run("steam:owner1", "kick s1").ok());
    CHECK(f.run(std::string(kConsoleIdentity), "ban add steam:vip 1h").ok());
    AccessControl ac;
    CHECK(ac.define_role({"broad", "", {"server.*"}}).ok());
    CHECK(ac.define_role({"narrow", "", {"server.join.*"}}).ok());
    CHECK(ac.assign("steam:b", "broad").ok());
    CHECK(ac.assign("steam:n", "narrow").ok());
    CHECK(ac.holds_all("steam:b", {"server.join.*", "server.status"}));
    CHECK(!ac.holds_all("steam:n", {"server.*"}));
    CHECK(ac.may_act_on("steam:b", "steam:n"));
    CHECK(!ac.may_act_on("steam:n", "steam:b"));
}

MSIX_TEST(a_broken_state_file_is_never_overwritten) { // review 4
    TempDir dir;
    dir.write("state/state.toml", "[bans\nbroken but precious");
    ServerOptions o;
    o.config = base_config(dir);
    o.log_to_files = false;
    auto m = ServerManager::create(std::move(o)).value();
    CHECK_EQ(m->add_ban(kConsole, "steam:x", std::nullopt, "").code(), ErrorCode::InvalidState);
    CHECK_EQ(m->allowlist_add(kConsole, "steam:x").code(), ErrorCode::InvalidState);
    CHECK_EQ(m->assign_role(kConsole, "steam:x", "moderator").code(), ErrorCode::InvalidState);
    CHECK(!m->start().ok());
    CHECK_EQ(read_file(dir.path() / "state" / "state.toml"), std::string("[bans\nbroken but precious"));
    // Fixed by the operator: the next start loads it.
    dir.write("state/state.toml", "[bans.'steam:old']\nreason = 'kept'\n");
    CHECK(m->start().ok());
    CHECK_EQ(m->bans().size(), 1u);
    CHECK(m->add_ban(kConsole, "steam:x", std::nullopt, "").ok());
    CHECK_EQ(m->bans().size(), 2u);
}

MSIX_TEST(rejected_requests_cannot_flood_the_audit_trail) { // review 5
    WinsockInit wsa;
    ApiSetup keys;
    Fixture f([&](ServerConfig& c) { keys = enable_api(c, 10000, 1000); });
    const auto before = f.m->audit().total();
    for (int i = 0; i < 30; ++i) CHECK_EQ(http(f.m->api_port(), "GET", "/api/v1/status", "msx_bad").status, 401);
    CHECK(f.m->audit().total() - before <= 2u);
    for (int i = 0; i < 20; ++i) CHECK_EQ(call(*f.m, "GET", "/api/v1/status", keys.admin_token).status, 200);
    CHECK(f.m->audit().total() - before <= 2u); // successful reads are counted, not audited
    CHECK(f.m->snapshot().api_requests >= 50u);
}

MSIX_TEST(password_guessing_is_bounded_server_wide) { // review 8
    const std::string hash = hash_password("pw", 10'000).value();
    Fixture f([&](ServerConfig& c) { c.password_hash = hash; });
    int limited = 0;
    for (int i = 0; i < 60; ++i) {
        const auto d = f.m->admit({"steam:g" + std::to_string(i), "g", "10.1." + std::to_string(i) + ".1", "wrong"});
        if (d.code == ErrorCode::LimitExceeded) ++limited;
    }
    CHECK_EQ(limited, 10); // 50 verified per minute, then refused without hashing
    CHECK_EQ(f.m->admit({"steam:ok", "ok", "10.9.9.9", "pw"}).code, ErrorCode::LimitExceeded); // for now
    f.now += 61s;
    CHECK(f.m->admit({"steam:ok", "ok", "10.9.9.9", "pw"}).allowed);
}

MSIX_TEST(review_input_handling_fixes) { // review 9, 10, 12, 13, 14
    // 10: a mistyped duration is an error, not part of a permanent ban's reason.
    Fixture f;
    CHECK_EQ(f.run("steam:mod1", "ban add steam:p 400d griefing").code, ErrorCode::InvalidArgument);
    CHECK_EQ(f.run("steam:mod1", "ban add steam:p 30M griefing").code, ErrorCode::InvalidArgument);
    CHECK(f.m->bans().empty());
    CHECK(f.run("steam:mod1", "ban add steam:p griefing").ok());
    // 14: reserved identity providers cannot join as players.
    CHECK_EQ(f.m->admit({"api:dashboard", "x", "", ""}).code, ErrorCode::InvalidArgument);
    CHECK_EQ(f.m->admit({"console:local", "x", "", ""}).code, ErrorCode::InvalidArgument);
    // 13: invalid UTF-8 in text is replaced, so the output stays valid JSON.
    const std::string dumped = Json(std::string("bad \xC0\xAF \xED\xA0\x80 end \xE2\x82")).dump();
    CHECK(Json::parse(dumped).ok());
    CHECK(dumped.find("\xEF\xBF\xBD") != std::string::npos);
    CHECK_EQ(Json(std::string("ok \xC3\xA9")).dump(), std::string("\"ok \xC3\xA9\""));
    // 9: words reach a resource command as quoted.
    TempDir dir;
    dir.write("demo.echo/resource.toml", "[resource]\nid = \"demo.echo\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\npermissions = [\"commands.register\"]\n");
    dir.write("demo.echo/main.lua", "msix.commands.register('echo', 'echo', function(args) return table.concat(args, '|') end)\n");
    msix::script::ManagerConfig sc;
    sc.resources_directory = dir.path();
    sc.grant_to_all = {"commands.register"};
    auto rm = msix::script::ResourceManager::create(sc).value();
    rm->discover();
    CHECK(rm->start("demo.echo").ok());
    CHECK(register_script_command(*f.m, *rm).ok());
    CHECK_EQ(f.run(std::string(kConsoleIdentity), R"(script echo "John Smith" 5 "say \"hi\"")").message, std::string("John Smith|5|say \"hi\""));
    // 12: a space before the colon makes the header name invalid.
    WinsockInit wsa;
    ApiSetup keys;
    Fixture g([&](ServerConfig& c) { keys = enable_api(c); });
    std::string out;
    std::atomic<bool> done{false};
    std::thread t([&] {
        out = raw_http(g.m->api_port(), "POST /api/v1/commands HTTP/1.1\r\nAuthorization: Bearer " + keys.admin_token +
                                            "\r\nTransfer-Encoding : chunked\r\nContent-Length: 2\r\n\r\n{}");
        done = true;
    });
    pump(*g.m, [&] { return done.load(); });
    t.join();
    CHECK_EQ(parse_reply(out).status, 400);
}
