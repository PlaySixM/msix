// Reference host for the gameplay resources (examples/gameplay/resources).
//
// A minimal "server application" built on the session coordinator. Synthetic players
// connect with a credential, the reference login resource gives them a character, they
// bank, shop, buy an apartment and work; one switches characters, one loses its connection
// and resumes, then the server crashes and recovers their sessions on the same database.
//
//   msix_gameplay_demo <resources-directory> <database-file>
//
// Prints DEMO PASSED (exit code 0) or the failed checks.
#include <msix/data/sqlite.hpp>
#include <msix/gameplay/script_bindings.hpp>
#include <msix/gameplay/services.hpp>
#include <msix/gameplay/session.hpp>
#include <msix/scripting/scripting.hpp>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace data = msix::data;
namespace gp = msix::gameplay;
namespace scr = msix::script;
using msix::script::Value;

namespace {

int g_failures = 0;
void expect(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? " ok " : "FAIL", what);
    if (!ok) ++g_failures;
}

/// What the (synthetic) runtime can show. A real runtime adapter publishes this.
gp::AppearanceCapabilities runtime_capabilities() {
    gp::AppearanceCapabilities c;
    c.archetypes = {"female", "male"};
    c.skin_tones = 12;
    c.hair_styles = 40;
    c.hair_colors = 64;
    c.clothing = {{"torso", {300, 20}}, {"legs", {200, 20}}};
    return c;
}

/// The transport side (SixM in a real server): here it only records what the
/// coordinator asks it to drop.
struct DemoConnections : gp::ISessionHost {
    std::vector<std::string> dropped;
    void disconnect(std::string_view id, std::string_view) override { dropped.emplace_back(id); }
};

/// Everything one run of the server owns, created in order and destroyed in reverse.
struct Server {
    std::unique_ptr<data::Database> db;
    std::unique_ptr<gp::GameplayServices> services;
    gp::SyntheticIdentityProvider identities{true};  // development only
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    DemoConnections connections;
    std::unique_ptr<gp::SessionCoordinator> sessions;
    std::unique_ptr<scr::ResourceManager> resources;

    bool open(const std::filesystem::path& resources_dir, const std::filesystem::path& db_file) {
        auto d = data::Database::open(data::make_sqlite_provider({db_file}));
        if (!d) return std::printf("database: %s\n", d.error().message().c_str()), false;
        db = std::move(d).value();

        gp::ServicesConfig cfg;
        cfg.characters.server_id = "demo-server";
        cfg.characters.max_characters_per_account = 2;
        cfg.appearance = runtime_capabilities();
        cfg.economy = gp::EconomyConfig{{{"USD", "US dollar", 10'000'000'00, 1'000'000'00}}, 100'00, "USD"};  // 100.00 starting cash
        cfg.inventory = gp::InventoryConfig{{}, 30, 50'000};
        cfg.shops = true;
        cfg.property = true;
        auto s = gp::GameplayServices::create(*db, std::move(cfg));
        if (!s) return std::printf("services: %s\n", s.error().message().c_str()), false;
        services = std::move(s).value();

        scr::ManagerConfig rc;
        rc.resources_directory = resources_dir;
        rc.clock = [this] { return now; };
        rc.log_level = scr::LogLevel::Warning;
        rc.log = [](scr::LogLevel, std::string_view r, std::string_view m) { std::printf("    [%.*s] %.*s\n", int(r.size()), r.data(), int(m.size()), m.data()); };
        // The operator grants each resource exactly what it asks for (reviewed once).
        rc.grants["gameplay.characters"] = {"sessions.read", "sessions.manage", "characters.manage", "characters.data", "commands.register"};
        rc.grants["gameplay.banking"] = {"economy.read", "economy.transfer", "commands.register"};
        rc.grants["gameplay.shops"] = {"gameplay.define", "shops.buy", "inventory.read", "inventory.manage", "commands.register"};
        rc.grants["gameplay.apartments"] = {"gameplay.define", "property.read", "property.manage", "commands.register"};
        rc.grants["gameplay.jobs"] = {"economy.admin", "characters.data", "commands.register", "timers"};
        auto rm = scr::ResourceManager::create(std::move(rc));
        if (!rm) return std::printf("resources: %s\n", rm.error().message().c_str()), false;
        resources = std::move(rm).value();
        gp::SessionConfig sc;
        sc.reconnect_grace = std::chrono::minutes(2);
        auto co = gp::SessionCoordinator::create(*services, identities, sc, nullptr, &connections);
        if (!co) return std::printf("sessions: %s\n", co.error().message().c_str()), false;
        sessions = std::move(co).value();
        if (auto st = gp::bind_gameplay(*resources, *services, {&identities, sessions.get()}); !st) return std::printf("bind: %s\n", st.message().c_str()), false;
        resources->discover();
        return resources->start_all().ok();
    }

    /// A connection presents its credential (SixM would call this after its handshake).
    gp::Result<gp::SessionInfo> connect(const std::string& connection, const std::string& token) {
        auto r = sessions->connect(connection, token);
        resources->update();  // deliver session.* events: the login resource picks a character
        std::printf("    connect %s %s -> %s\n", connection.c_str(), token.c_str(),
                    r ? (r.value().resumed ? "resumed" : "authenticated") : r.error().message().c_str());
        return r;
    }
    std::string character_of(const std::string& connection) {
        auto c = sessions->active_character(connection);
        return c ? c.value() : std::string();
    }

    scr::Result<Value> run(const std::string& line) {
        std::vector<std::string> words;
        std::size_t start = 0;
        while (start < line.size()) {
            const auto end = line.find(' ', start);
            words.push_back(line.substr(start, end == std::string::npos ? std::string::npos : end - start));
            if (end == std::string::npos) break;
            start = end + 1;
        }
        const std::string name = words.front();
        words.erase(words.begin());
        auto r = resources->execute_command(name, words);
        resources->update();  // deliver the events it raised
        std::printf("    > %s -> %s\n", line.c_str(), r ? r.value().to_string().c_str() : r.error().message().substr(0, 100).c_str());
        return r;
    }

    std::int64_t balance(const std::string& character, const char* kind) {
        auto a = services->economy()->account({"character", character}, "USD", kind);
        return a ? a.value().balance : -1;
    }

    void close() {
        if (sessions) sessions->close_all("server shutting down");
        resources.reset();   // stops resources first: they use the services
        sessions.reset();
        services.reset();
        db.reset();
    }
    /// The process dies: nothing is closed or saved beyond what was already committed.
    void crash() {
        resources.reset();
        sessions.reset();
        services.reset();
        db.reset();
    }
};

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: msix_gameplay_demo <resources-directory> <database-file>\n");
        return 2;
    }
    std::error_code ec;
    std::filesystem::remove(argv[2], ec);
    std::printf("MSix gameplay reference resources demo\n");

    std::string alice_character, bob_character;
    {
        Server s;
        std::printf("phase 1: start the services, the session coordinator and the five reference resources\n");
        expect(s.open(argv[1], argv[2]), "resources started");
        expect(s.resources->resources().size() == 5, "five resources");

        std::printf("phase 2: players log in; the login resource creates and activates their characters\n");
        expect(s.connect("s1", "synthetic:alice").ok() && s.connect("s2", "synthetic:bob").ok(), "two players authenticated");
        alice_character = s.character_of("s1");
        bob_character = s.character_of("s2");
        expect(!alice_character.empty() && !bob_character.empty(), "each has an active character");
        if (alice_character.empty() || bob_character.empty()) return 1;
        expect(s.balance(alice_character, "cash") == 100'00, "starting cash 100.00");
        auto dup = s.connect("s9", "synthetic:alice");
        expect(!dup && gp::reason_of(dup.error()) == "duplicate", "a second login of alice is refused");
        expect(!s.connect("s9", "not-a-token").ok(), "an invalid credential is refused");

        std::printf("phase 3: banking\n");
        (void)s.services->economy()->grant({"console:local"}, {"character", alice_character}, "USD", "bank", 50'000'00, "loan");
        expect(s.run("deposit s1 2000").ok(), "deposit 20.00");
        expect(s.run("pay s1 s2 1500 pay-1").ok() && s.run("pay s1 s2 1500 pay-1").ok(), "pay 15.00 (sent twice with the same key)");
        expect(s.balance(bob_character, "bank") == 15'00, "paid once");
        expect(!s.run("withdraw s2 999999").ok(), "cannot withdraw more than the balance");

        std::printf("phase 4: shops and inventory\n");
        expect(s.run("buy s1 water 3").ok(), "buy 3 water");
        expect(s.run("buy s1 jacket.denim 1 bank").ok(), "buy a jacket from the bank account");
        expect(!s.run("buy s2 jacket.denim 2").ok(), "bob cannot afford two jackets with his 100.00 starting cash");
        auto inv = s.run("inventory s1");
        expect(inv && inv.value().find("water") && inv.value().find("water")->as_int() == 3, "3 water in the inventory");

        std::printf("phase 5: apartments\n");
        expect(s.run("apartment-buy s1 apt.harbor.1").ok(), "alice buys apartment 1");
        expect(!s.run("apartment-buy s2 apt.harbor.1").ok(), "it is no longer for sale");
        expect(!s.run("apartment-enter s2 apt.harbor.1").ok(), "bob may not enter");
        expect(s.run("apartment-invite s1 apt.harbor.1 s2").ok(), "alice invites bob");
        auto entered = s.run("apartment-enter s2 apt.harbor.1");
        expect(entered && entered.value().find("instance_id")->as_string() == "property:apt.harbor.1:owner:" + alice_character,
               "bob enters alice's instance");

        std::printf("phase 6: jobs and salaries\n");
        expect(s.run("duty s2 courier").ok(), "bob goes on duty");
        s.now += std::chrono::minutes(10);
        s.resources->update();
        expect(s.balance(bob_character, "bank") == 15'00 + 250'00, "salary 250.00 paid");

        std::printf("phase 7: alice switches characters and back\n");
        expect(s.run("character-create s1 Alicia Second").ok(), "a second character is created and played");
        expect(s.character_of("s1") != alice_character && !s.character_of("s1").empty(), "alice now plays Alicia");
        expect(!s.run("buy s1 water 200").ok(), "Alicia has only her own starting cash");
        expect(s.run("character-select s1 Alice").ok() && s.character_of("s1") == alice_character, "back to Alice");

        std::printf("phase 8: bob's connection drops and comes back\n");
        expect(s.sessions->disconnect("s2", "connection lost", false).ok(), "connection lost");
        s.resources->update();
        expect(s.sessions->session("s2") && s.sessions->session("s2")->state == gp::SessionState::Suspended, "bob's session is suspended");
        expect(!s.run("withdraw s2 100").ok(), "nothing can be done for bob meanwhile");
        auto back = s.connect("s3", "synthetic:bob");
        expect(back && back.value().resumed && s.character_of("s3") == bob_character, "bob resumes the same character");
        s.now += std::chrono::minutes(10);
        s.resources->update();
        expect(s.balance(bob_character, "bank") == 15'00 + 250'00, "no salary: losing the connection ended his shift");

        std::printf("phase 9: the server crashes\n");
        s.crash();
    }
    {
        Server s;
        std::printf("phase 10: the server starts again and recovers the sessions\n");
        expect(s.open(argv[1], argv[2]), "resources started on the same database");
        expect(s.sessions->stats().recovered == 2, "two sessions recovered (suspended)");
        auto again = s.connect("s7", "synthetic:alice");
        expect(again && again.value().resumed && s.character_of("s7") == alice_character, "alice reconnects and resumes Alice");
        auto visits = s.services->characters().get_data(alice_character, "gameplay.characters", "visits");
        expect(visits && visits.value().as_int() == 2, "visits: the first login and the switch back (resuming is the same visit)");
        expect(s.balance(alice_character, "bank") == 50'000'00 - 15'00 - 89'00 - 25'000'00 + 20'00, "bank balance kept");
        auto inv = s.run("inventory s7");
        expect(inv && inv.value().find("water") && inv.value().find("water")->as_int() == 3, "items kept");
        auto owned = s.services->property()->of_character(alice_character);
        expect(owned && owned.value().size() == 1 && owned.value()[0].def.id == "apt.harbor.1", "apartment kept");
        auto character = s.services->characters().get(alice_character);
        expect(character && character.value().play_time_ms >= 0, "play time recorded");

        std::printf("phase 11: alice quits; the server shuts down cleanly\n");
        expect(s.sessions->disconnect("s7", "quit", true).ok() && !s.sessions->session("s7"), "alice's session is closed");
        s.close();
        expect(s.sessions == nullptr, "everything released");
    }
    if (g_failures == 0) {
        std::printf("DEMO PASSED\n");
        return 0;
    }
    std::printf("DEMO FAILED: %d check(s)\n", g_failures);
    return 1;
}
