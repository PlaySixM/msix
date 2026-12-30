// External consumer of the MSix scripting and resource framework.
//
// An authoritative-server skeleton that owns the game state (here: a synthetic player
// list), exposes selected native functions to scripts, forwards player events to
// resources, runs their commands and timers, and keeps running when a resource fails.
//
//   msix_scripting_demo <resources-directory>
//
// Runs a scripted demo with checks and prints DEMO PASSED (exit code 0) or the failures.
#include <msix/scripting/scripting.hpp>

#include <chrono>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace msix::script;

namespace {

int g_failures = 0;
void expect(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? " ok " : "FAIL", what);
    if (!ok) ++g_failures;
}

/// The game owns its players; scripts only see what the server chooses to expose.
class SyntheticPlayers {
public:
    explicit SyntheticPlayers(ResourceManager& m) : m_(m) {}

    std::int64_t connect(const std::string& name) {
        const std::int64_t id = next_++;
        players_[id] = name;
        m_.emit("player.connected", Value::map({{"id", id}, {"name", name}}));
        return id;
    }
    void disconnect(std::int64_t id, const std::string& reason) {
        auto it = players_.find(id);
        if (it == players_.end()) return;
        const std::string name = it->second;
        players_.erase(it);
        m_.emit("player.disconnected", Value::map({{"id", id}, {"name", name}, {"reason", reason}}));
    }
    [[nodiscard]] Value list() const {
        Value::Array out;
        for (const auto& [id, name] : players_) out.push_back(Value::map({{"id", id}, {"name", name}}));
        return Value(std::move(out));
    }
    /// Called from a script (through a native function): the disconnect is applied after
    /// the script call returns, because ResourceManager queues events raised meanwhile.
    bool kick(const std::string& name, const std::string& reason) {
        for (const auto& [id, n] : players_)
            if (n == name) {
                disconnect(id, reason);
                return true;
            }
        return false;
    }
    [[nodiscard]] std::size_t count() const { return players_.size(); }

private:
    ResourceManager& m_;
    std::map<std::int64_t, std::string> players_;
    std::int64_t next_ = 1;
};

class Observer final : public IResourceObserver {
public:
    void on_state_changed(const std::string& r, ResourceState from, ResourceState to, const std::string& reason) override {
        std::printf("    state  %-18s %s -> %s %s\n", r.c_str(), to_string(from), to_string(to), reason.c_str());
    }
    void on_script_error(const ScriptErrorInfo& e) override {
        ++errors;
        std::printf("    error  %-18s %s: %s\n", e.resource.c_str(), e.context.c_str(), first_line(e.status.message()).c_str());
    }
    int errors = 0;

private:
    static std::string first_line(const std::string& s) { return s.substr(0, s.find('\n')); }
};

bool contains(const std::vector<std::string>& lines, const std::string& text) {
    for (const auto& l : lines)
        if (l.find(text) != std::string::npos) return true;
    return false;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: msix_scripting_demo <resources-directory>\n");
        return 2;
    }
    (void)verify_dll_abi(); // required first call only for delay-loaded DLLs; harmless otherwise
    const ApiVersion v = library_version();
    std::printf("MSix scripting %d.%d.%d, external consumer demo\n", v.major, v.minor, v.patch);
    if (v.major != MSIX_SCRIPTING_VERSION_MAJOR || v.minor != MSIX_SCRIPTING_VERSION_MINOR) {
        std::printf("incompatible msix_scripting.dll\n");
        return 1;
    }

    // A controllable clock makes the timer phase deterministic and fast.
    auto now = std::chrono::steady_clock::now();
    std::vector<std::string> lines;

    ManagerConfig cfg;
    cfg.resources_directory = argv[1];
    cfg.clock = [&] { return now; };
    cfg.log = [&](LogLevel level, std::string_view resource, std::string_view message) {
        std::string line = std::string(resource.empty() ? "server" : resource) + ": " + std::string(message);
        std::printf("    %-7s %s\n", to_string(level), line.c_str());
        lines.push_back(std::move(line));
    };
    // Permissions are the operator's decision: read access for everyone who asks,
    // kicking only for the admin commands resource.
    cfg.grant_to_all = {"players.read", "commands.register"};
    cfg.grants["examples.commands"] = {"players.kick"};
    cfg.limits.instructions_per_call = 1'000'000;
    cfg.limits.time_per_call = std::chrono::milliseconds(200);

    auto created = ResourceManager::create(std::move(cfg));
    if (!created) {
        std::printf("cannot create the resource manager: %s\n", created.error().message().c_str());
        return 1;
    }
    ResourceManager& m = *created.value();
    Observer observer;
    m.set_observer(&observer);
    SyntheticPlayers players(m);

    m.register_function("players.list", "players.read",
                        [&](const NativeCall&, const Value::Array&) -> Result<Value> { return players.list(); },
                        "Connected players: [{id, name}]");
    m.register_function("players.kick", "players.kick",
                        [&](const NativeCall& call, const Value::Array& args) -> Result<Value> {
                            if (args.empty() || !args[0].is_string()) return Status{ErrorCode::InvalidArgument, "name expected"};
                            const std::string reason = args.size() > 1 ? args[1].as_string() : "kicked by " + std::string(call.resource);
                            if (!players.kick(args[0].as_string(), reason)) return Status{ErrorCode::NotFound, "no such player"};
                            return Value(true);
                        },
                        "Disconnects a player by name");

    std::printf("phase 1: discovery and validation\n");
    const auto ids = m.discover();
    expect(ids.size() == 6, "six example resources discovered");
    expect(m.diagnostics().empty(), "no invalid manifests");
    expect(m.validate().empty(), "all dependencies satisfied, no cycles");

    std::printf("phase 2: start all (dependencies first)\n");
    expect(m.start_all().ok(), "every resource started");
    bool all_started = true;
    for (const auto& r : m.resources()) all_started = all_started && r.state == ResourceState::Started;
    expect(all_started, "all six are running");
    expect(m.commands().size() == 3, "three commands registered");

    std::printf("phase 3: synthetic players connect\n");
    players.connect("alice");
    const auto bob = players.connect("bob");
    players.connect("bot_7");
    expect(contains(lines, "alice joined (source: host); 1 online"), "examples.welcome handled player.connected");
    expect(contains(lines, "Welcome to the server, Alice! (greeting #1)"), "examples.greeter used its config and examples.core exports");
    expect(contains(lines, "handled locally: ") , "examples.faulty handled an expected error itself");

    std::printf("phase 4: commands\n");
    CommandInvoker admin;
    admin.name = "operator";
    admin.console = true;
    auto r = m.execute_command("players", {}, admin);
    expect(r.ok() && r.value().as_string() == "alice, bob, bot_7", "players lists the synthetic players");
    r = m.execute_command("kick", {"bot_7", "spam"}, admin);
    expect(r.ok() && r.value().as_string() == "kicked bot_7 (spam)", "kick used the privileged native function");
    expect(players.count() == 2, "the player was removed by the server");
    expect(contains(lines, "bot_7 left (spam); 2 online"), "the disconnect reached the scripts");
    r = m.execute_command("say", {"maintenance", "at", "noon"}, admin);
    expect(r.ok() && contains(lines, "[announcement from operator via examples.commands] maintenance at noon"),
           "say: an event from one resource reached another");
    expect(m.execute_command("kick", {}, admin).error().code() == ErrorCode::ScriptError, "a command error is reported, not fatal");

    std::printf("phase 5: timers\n");
    for (int i = 0; i < 10; ++i) {
        now += std::chrono::milliseconds(25);
        m.update();
    }
    expect(contains(lines, "100 ms after start"), "one-shot timer fired");
    expect(contains(lines, "countdown finished"), "repeating timer ran three times and cancelled itself");
    expect(m.resource("examples.timers").value().timers == 0, "no timers left");

    std::printf("phase 6: failures stay inside the resource\n");
    const int before = observer.errors;
    m.emit("examples.crash", Value::map({{"reason", "test"}}));
    m.emit("examples.runaway", Value());
    expect(observer.errors == before + 2, "both failures were reported");
    expect(contains(lines, "instruction limit exceeded") || contains(lines, "time limit exceeded"),
           "the endless loop was interrupted");
    expect(m.resource("examples.faulty").value().state == ResourceState::Started, "examples.faulty keeps running");
    m.emit("examples.status", Value());
    expect(contains(lines, "still running; handled 1 errors locally"), "examples.faulty still answers events");

    std::printf("phase 7: restart and stop with dependencies\n");
    expect(m.restart("examples.core").ok(), "restart examples.core");
    expect(m.resource("examples.greeter").value().state == ResourceState::Started, "its dependent was restarted too");
    players.connect("carol");
    expect(contains(lines, "Welcome to the server, Carol! (greeting #1)"), "fresh state after the restart");
    expect(m.stop("examples.core").ok(), "stop examples.core");
    expect(m.resource("examples.greeter").value().state == ResourceState::Stopped, "examples.greeter stopped first");
    expect(contains(lines, "greeter stopping, goodbye"), "its resource.stop handler ran");

    std::printf("phase 8: shutdown\n");
    players.disconnect(bob, "quit");
    m.stop_all();
    expect(m.script_memory_bytes() == 0, "all script instances released");

    if (g_failures != 0) {
        std::printf("DEMO FAILED (%d checks)\n", g_failures);
        return 1;
    }
    std::printf("DEMO PASSED\n");
    return 0;
}
