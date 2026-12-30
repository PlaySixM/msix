// External consumer of the MSix server management framework.
//
// A dedicated-server skeleton: it loads server.toml (with the "development" overlay),
// connects a synthetic player provider and the MSix resource framework, registers its
// own administrative command, admits players through the server's policies, manages
// roles, reads diagnostics, calls the authenticated management API over HTTP, and shuts
// down gracefully.
//
//   msix_server_demo <config-directory> <resources-directory>
//
// Prints DEMO PASSED (exit code 0) or the failed checks.
#include <msix/scripting/scripting.hpp>
#include <msix/server/msix_server.hpp>
#include <msix/server/scripting_adapter.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <winsock2.h>
#include <ws2tcpip.h>

namespace srv = msix::server;
namespace scr = msix::script;
namespace fs = std::filesystem;

namespace {

int g_failures = 0;
void expect(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? " ok " : "FAIL", what);
    if (!ok) ++g_failures;
}

/// The game's player sessions. Joins go through ServerManager::admit(); the resource
/// framework hears about them as host events.
class SyntheticPlayers final : public srv::ISessionProvider {
public:
    explicit SyntheticPlayers(scr::ResourceManager& resources) : resources_(resources) {}

    std::vector<srv::SessionInfo> sessions() override {
        std::vector<srv::SessionInfo> out;
        for (const auto& [id, s] : sessions_) out.push_back(s);
        return out;
    }
    srv::Status disconnect(std::string_view id, std::string_view reason) override {
        auto it = sessions_.find(std::string(id));
        if (it == sessions_.end()) return {srv::ErrorCode::NotFound, "no such session"};
        const std::string name = it->second.name;
        sessions_.erase(it);
        std::printf("    game: %s disconnected (%.*s)\n", name.c_str(), static_cast<int>(reason.size()), reason.data());
        resources_.emit("player.disconnected", scr::Value::map({{"id", std::string(id)}, {"name", name}, {"reason", std::string(reason)}}));
        return {};
    }
    srv::Status send_message(std::string_view id, std::string_view text) override {
        std::printf("    game: message to %s: %.*s\n", id.empty() ? "everyone" : std::string(id).c_str(), static_cast<int>(text.size()), text.data());
        messages.emplace_back(text);
        return {};
    }

    /// A player knocks: the server decides.
    srv::JoinDecision join(srv::ServerManager& server, const std::string& identity, const std::string& name, const std::string& password = {}) {
        const auto d = server.admit({identity, name, "127.0.0.1", password});
        if (!d.allowed) {
            std::printf("    game: %s refused: %s\n", name.c_str(), d.reason.c_str());
            return d;
        }
        const std::string id = "s" + std::to_string(next_++);
        sessions_[id] = {id, identity, name, "127.0.0.1", std::chrono::system_clock::now(), 25};
        resources_.emit("player.connected", scr::Value::map({{"id", id}, {"name", name}}));
        return d;
    }
    scr::Value list() const {
        scr::Value::Array out;
        for (const auto& [id, s] : sessions_) out.push_back(scr::Value::map({{"id", id}, {"name", s.name}}));
        return scr::Value(std::move(out));
    }
    std::vector<std::string> messages;

private:
    scr::ResourceManager& resources_;
    std::map<std::string, srv::SessionInfo> sessions_;
    int next_ = 1;
};

/// The game world, started and stopped with the server.
class World final : public srv::IServerComponent {
public:
    std::string name() const override { return "world"; }
    srv::Status start() override {
        running = true;
        std::printf("    game: world loaded\n");
        return {};
    }
    void stop(std::chrono::milliseconds budget) override {
        running = false;
        std::printf("    game: world saved and unloaded (budget %lld ms)\n", static_cast<long long>(budget.count()));
    }
    bool running = false;
    std::string weather = "clear";
};

/// Minimal HTTP client for the demo (a real dashboard would use any HTTP library).
std::pair<int, srv::Json> http(std::uint16_t port, const std::string& method, const std::string& path, const std::string& token,
                               const std::string& body = {}) {
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        closesocket(s);
        return {0, {}};
    }
    std::string req = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    if (!token.empty()) req += "Authorization: Bearer " + token + "\r\n";
    if (method == "POST") req += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    req += "\r\n" + body;
    ::send(s, req.data(), static_cast<int>(req.size()), 0);
    std::string raw;
    char buf[4096];
    for (int n; (n = ::recv(s, buf, sizeof(buf), 0)) > 0;) raw.append(buf, static_cast<std::size_t>(n));
    closesocket(s);
    const int status = raw.size() > 12 ? std::atoi(raw.substr(9, 3).c_str()) : 0;
    const auto p = raw.find("\r\n\r\n");
    auto json = srv::Json::parse(p == std::string::npos ? "" : raw.substr(p + 4));
    return {status, json ? json.value() : srv::Json()};
}

/// An administration tool calls the API from its own thread while the game loop keeps
/// ticking: requests run inside ServerManager::update().
std::pair<int, srv::Json> api(srv::ServerManager& server, const std::string& method, const std::string& path, const std::string& token,
                              const std::string& body = {}) {
    std::pair<int, srv::Json> out;
    std::atomic<bool> done{false};
    std::thread client([&] {
        out = http(server.api_port(), method, path, token, body);
        done = true;
    });
    while (!done) { // the game loop
        server.update();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    client.join();
    return out;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: msix_server_demo <config-directory> <resources-directory>\n");
        return 2;
    }
    (void)srv::verify_dll_abi();
    (void)scr::verify_dll_abi();
    const auto v = srv::library_version();
    std::printf("MSix server management %d.%d.%d, external consumer demo\n", v.major, v.minor, v.patch);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    // ---- 1. configuration --------------------------------------------------------------------
    std::printf("phase 1: configuration (server.toml + development overlay)\n");
    const fs::path config_file = fs::path(argv[1]) / "server.toml";
    std::vector<srv::ConfigDiagnostic> diags;
    auto loaded = srv::load_server_config(config_file, "development", &diags);
    for (const auto& d : diags) std::printf("    config: %s %s: %s\n", d.file.c_str(), d.key.c_str(), d.message.c_str());
    expect(loaded.ok(), "configuration valid");
    if (!loaded) return 1;
    srv::ServerConfig config = std::move(loaded).value();
    expect(config.name == "MSix Example Server (development)", "development overlay applied");
    // A broken file is rejected with the key that is wrong.
    std::vector<srv::ConfigDiagnostic> bad;
    expect(!srv::parse_server_config("[server]\nid = \"abcdefgh\"\nname = \"x\"\nmax_players = 0\n", {}, &bad).ok() &&
               !bad.empty() && bad[0].key == "server.max_players",
           "invalid configuration rejected with a diagnostic");
    // The management API key: generated here, only its hash goes into the configuration.
    const std::string token = srv::generate_api_token().value();
    config.api_enabled = true;
    config.api_keys.push_back({"dashboard", srv::sha256_hex(token)});
    config.assignments["api:dashboard"] = {"admin"};
    config.password_hash = srv::hash_password("open sesame").value();

    // ---- 2. resources and players -------------------------------------------------------------
    std::printf("phase 2: resource framework, synthetic players, server manager\n");
    scr::ManagerConfig rcfg;
    rcfg.resources_directory = argv[2];
    rcfg.grant_to_all = {"players.read", "commands.register"};
    rcfg.grants["examples.commands"] = {"players.kick"};
    auto resources = scr::ResourceManager::create(std::move(rcfg)).value();
    SyntheticPlayers players(*resources);
    resources->register_function("players.list", "players.read",
                                 [&](const scr::NativeCall&, const scr::Value::Array&) -> scr::Result<scr::Value> { return players.list(); });
    resources->register_function("players.kick", "players.kick", [&](const scr::NativeCall&, const scr::Value::Array& args) -> scr::Result<scr::Value> {
        for (const auto& s : players.sessions())
            if (!args.empty() && s.name == args[0].as_string()) return scr::Value(players.disconnect(s.session_id, "kicked by a script").ok());
        return scr::Status{scr::ErrorCode::NotFound, "no such player"};
    });
    resources->discover();
    srv::ScriptingResourceController resource_admin(*resources);

    srv::ServerOptions options;
    options.config = std::move(config);
    options.config_file = config_file;
    options.sessions = &players;
    options.resources = &resource_admin;
    options.log_sinks.push_back(std::make_shared<srv::CallbackSink>([](const srv::LogRecord& r) {
        if (r.level >= srv::LogLevel::Warning || r.category == "server")
            std::printf("    log %-7s %-7s %s\n", srv::to_string(r.level), r.category.c_str(), r.message.c_str());
    }));
    auto created = srv::ServerManager::create(std::move(options));
    expect(created.ok(), "server manager created");
    if (!created) return 1;
    srv::ServerManager& server = *created.value();
    srv::ScriptingErrorForwarder forward(server);
    resources->set_observer(&forward);
    auto world = std::make_shared<World>();
    expect(server.add_component(world).ok(), "world component added");

    // ---- 3. commands ----------------------------------------------------------------------------
    std::printf("phase 3: administrative commands\n");
    expect(server.register_command({"weather", "Set the weather", "world.weather", {srv::ArgSpec{"kind", srv::ArgType::Word}}},
                                   [&](const srv::Invoker&, const srv::CommandArgs& a) {
                                       world->weather = a.text("kind");
                                       return srv::CommandResult::success("weather is now " + world->weather);
                                   })
               .ok(),
           "custom command registered");
    expect(srv::register_script_command(server, *resources).ok(), "resource commands reachable through 'script'");
    expect(server.start().ok() && server.state() == srv::ServerState::Running, "server started (world, then resources)");
    expect(world->running, "world component running");
    const srv::Invoker console{std::string(srv::kConsoleIdentity), srv::InvocationSource::Console, {}};
    expect(server.execute(console, "weather storm").ok() && world->weather == "storm", "console runs the custom command");

    // ---- 4. players and policies ---------------------------------------------------------------
    std::printf("phase 4: players join through the server's policies\n");
    expect(players.join(server, "local:alice", "Alice", "open sesame").allowed, "alice joins with the password");
    expect(!players.join(server, "local:mallory", "Mallory", "guess").allowed, "a wrong password is refused");
    expect(players.join(server, "local:bob", "Bob", "open sesame").allowed, "bob joins");
    resources->update();
    expect(server.execute({"local:alice", srv::InvocationSource::Game, {}}, "players").ok(), "moderator alice lists players");
    expect(server.execute({"local:bob", srv::InvocationSource::Game, {}}, "players").code == srv::ErrorCode::PermissionDenied,
           "bob (no role) is refused");
    expect(server.execute({"local:alice", srv::InvocationSource::Game, {}}, "ban add local:mallory 1d \"password guessing\"").ok(),
           "alice bans mallory for a day");
    expect(!players.join(server, "local:mallory", "Mallory", "open sesame").allowed, "the ban holds even with the password");

    // ---- 5. permissions --------------------------------------------------------------------------
    std::printf("phase 5: roles and permissions\n");
    expect(server.execute(console, "role assign local:carol builder").ok(), "owner gives carol the custom builder role");
    expect(server.execute({"local:carol", srv::InvocationSource::Console, {}}, "resource restart examples.core").ok(),
           "builder restarts a resource");
    expect(server.execute({"local:carol", srv::InvocationSource::Console, {}}, "kick s1").code == srv::ErrorCode::PermissionDenied,
           "builder cannot kick");
    expect(server.execute({"local:alice", srv::InvocationSource::Game, {}}, "role assign local:bob admin").code == srv::ErrorCode::PermissionDenied,
           "a moderator cannot hand out admin");
    expect(server.execute({"local:carol", srv::InvocationSource::Console, {}}, "role assign local:carol owner").code ==
               srv::ErrorCode::PermissionDenied,
           "nobody promotes themselves");

    // ---- 6. diagnostics --------------------------------------------------------------------------
    std::printf("phase 6: diagnostics\n");
    const auto snap = server.snapshot();
    std::printf("    %s\n", srv::to_json(snap).dump().substr(0, 300).c_str());
    expect(snap.sessions == 2 && snap.max_players == 3, "two of three slots in use");
    expect(snap.resources.size() == 6, "six resources reported");
    expect(snap.joins_denied >= 2, "refused joins counted");
    expect(snap.working_set_bytes > 0, "process memory reported");

    // ---- 7. management API ---------------------------------------------------------------------
    std::printf("phase 7: authenticated management API on 127.0.0.1:%u\n", server.api_port());
    auto [s1, status] = api(server, "GET", "/api/v1/status", token);
    expect(s1 == 200 && status.find("data")->find("sessions")->as_int() == 2, "GET /api/v1/status");
    auto [s2, unauth] = api(server, "GET", "/api/v1/status", "");
    expect(s2 == 401, "no key: 401");
    auto [s3, sessions] = api(server, "GET", "/api/v1/sessions", token);
    expect(s3 == 200 && sessions.find("data")->find("sessions")->as_array().size() == 2, "GET /api/v1/sessions");
    auto [s4, kick] = api(server, "POST", "/api/v1/commands", token, R"({"command":"kick","args":["s2","afk"]})");
    expect(s4 == 200 && players.sessions().size() == 1, "POST /api/v1/commands kicks bob");
    auto [s5, cfg] = api(server, "GET", "/api/v1/config", token);
    expect(s5 == 200 && cfg.dump().find(srv::sha256_hex(token)) == std::string::npos, "configuration without secrets");
    auto [s6, health] = api(server, "GET", "/api/v1/health", token);
    expect(s6 == 200 && health.find("data")->find("health") != nullptr, "GET /api/v1/health");

    // ---- 8. graceful shutdown ---------------------------------------------------------------------
    std::printf("phase 8: scheduled restart and graceful shutdown\n");
    const std::uint16_t api_port = server.api_port();
    expect(server.execute(console, "restart schedule 5m update").ok() && server.restart_in().has_value(), "restart scheduled with a warning");
    expect(server.execute(console, "restart cancel").ok(), "and cancelled");
    expect(server.stop("demo finished").ok() && server.state() == srv::ServerState::Stopped, "server stopped");
    expect(players.sessions().empty(), "remaining players were disconnected with the reason");
    expect(!world->running, "world unloaded");
    bool all_stopped = true;
    for (const auto& r : resources->resources()) all_stopped = all_stopped && r.state != scr::ResourceState::Started;
    expect(all_stopped, "resources stopped");
    expect(http(api_port, "GET", "/api/v1/status", token).first == 0, "management API closed (connection refused)");
    resources->set_observer(nullptr);
    created.value().reset();
    WSACleanup();

    if (g_failures == 0) {
        std::printf("DEMO PASSED\n");
        return 0;
    }
    std::printf("DEMO FAILED: %d check(s)\n", g_failures);
    return 1;
}
