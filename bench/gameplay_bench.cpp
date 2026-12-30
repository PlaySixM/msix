// msix_gameplay_bench: preliminary performance of the gameplay services and the session
// lifecycle with synthetic players (Assignment 007).
//
//   msix_gameplay_bench [--players 32,64,128,256] [--rounds 10] [--runs 3] [--json FILE]
//
// For each player count and run, on a fresh SQLite database (WAL, synchronous=FULL):
//   login        connect + create character (first visit)
//   relogin      connect + select character (returning player, after a graceful quit)
//   op.*         one owner thread, every player per round: transfer to another player
//                (with request key), shop purchase, inventory read, character data write
//   lua.play     the same four operations from a Lua command per player (bindings, session checks)
//   autosave     save_all() with every player active
//   suspend/resume  every connection lost, then every player reconnects
//   mt.transfer  8 threads transferring concurrently (writer-serialised throughput)
// Prints the median over runs of each statistic. These measure the services on this
// machine; they are not player capacities of a real game server.
#include "msix/data/sqlite.hpp"
#include "msix/gameplay/script_bindings.hpp"
#include "msix/gameplay/services.hpp"
#include "msix/gameplay/session.hpp"
#include "msix/scripting/scripting.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace gp = msix::gameplay;
namespace data = msix::data;
namespace scr = msix::script;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using scr::Value;

namespace {

struct Stat {
    double p50 = 0, p95 = 0, p99 = 0, max = 0, total_ms = 0, per_s = 0;
    std::size_t n = 0;
};

Stat summarize(std::vector<double> us, double wall_ms) {
    Stat s;
    if (us.empty()) return s;
    std::sort(us.begin(), us.end());
    auto pick = [&](double q) { return us[std::min(us.size() - 1, static_cast<std::size_t>(q * static_cast<double>(us.size() - 1) + 0.5))] / 1000.0; };
    s.p50 = pick(0.50);
    s.p95 = pick(0.95);
    s.p99 = pick(0.99);
    s.max = us.back() / 1000.0;
    s.n = us.size();
    s.total_ms = wall_ms;
    s.per_s = wall_ms > 0 ? static_cast<double>(us.size()) / (wall_ms / 1000.0) : 0;
    return s;
}

template <class F>
double time_us(F&& f) {
    const auto t0 = Clock::now();
    f();
    return std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
}

void write(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

gp::AppearanceCapabilities caps() {
    gp::AppearanceCapabilities c;
    c.archetypes = {"female", "male"};
    c.skin_tones = 12;
    c.hair_styles = 40;
    c.hair_colors = 64;
    return c;
}

Value appearance() { return Value::map({{"schema", 1}, {"archetype", "female"}, {"skin_tone", 3}}); }

std::string name_for(std::size_t i) {
    std::string n = "Player ";
    std::size_t k = i;
    do {
        n += static_cast<char>('a' + k % 26);
        k /= 26;
    } while (k > 0);
    return n;
}

int g_errors = 0;
void check(bool ok, const char* what) {
    if (!ok && g_errors++ < 10) std::fprintf(stderr, "error: %s\n", what);
}

using Results = std::map<std::string, Stat>;

Results run_once(std::size_t players, int rounds, const fs::path& dir) {
    Results r;
    fs::remove_all(dir);
    fs::create_directories(dir);
    auto db = data::Database::open(data::make_sqlite_provider({dir / "bench.db"})).value();
    gp::ServicesConfig sc;
    sc.characters.server_id = "bench";
    sc.appearance = caps();
    sc.economy = gp::EconomyConfig{{{"USD", "Dollar", 1'000'000'000'00, 1'000'000'00}}, 1'000'00, "USD"};
    sc.inventory = gp::InventoryConfig{{{"water", "Water", true, 1'000'000, 1, "", Value(Value::Map{})}}, 50, 0};
    sc.shops = true;
    sc.property = true;
    auto services = gp::GameplayServices::create(*db, sc).value();
    check(services->shops()->define({"kiosk", "Kiosk", "USD", {"system", "shops"}, {{"water", 1, -1}}}).ok(), "shop");
    gp::SyntheticIdentityProvider idp(true);
    gp::SessionConfig cfg;
    cfg.max_sessions = static_cast<std::uint32_t>(players + 8);
    auto co = gp::SessionCoordinator::create(*services, idp, cfg).value();

    // A resource doing the same operations from Lua.
    const fs::path res = dir / "resources";
    write(res / "bench.play" / "resource.toml",
          "[resource]\nid = \"bench.play\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\n"
          "permissions = [\"sessions.read\", \"economy.transfer\", \"shops.buy\", \"inventory.read\", \"characters.data\", \"commands.register\"]\n");
    write(res / "bench.play" / "main.lua", R"(
msix.commands.register("play", "play <session> <to> <n>", function(args)
  local me = msix.session.character({session = args[1]})
  local to = msix.session.character({session = args[2]})
  msix.economy.transfer({from_character = me, from_kind = "cash", to_character = to, to_kind = "bank",
    currency = "USD", amount = 1, reason = "bench", request_key = "lua:" .. me .. ":" .. args[3]})
  msix.shops.purchase({character_id = me, shop_id = "kiosk", def_id = "water", quantity = 1})
  local snap = msix.characters.data.set({character_id = me, key = "n", value = tonumber(args[3])})
  return true
end)
)");
    scr::ManagerConfig mc;
    mc.resources_directory = res;
    mc.grant_to_all = {"sessions.read", "economy.transfer", "shops.buy", "inventory.read", "characters.data", "commands.register"};
    mc.log_level = scr::LogLevel::Error;
    auto rm = scr::ResourceManager::create(mc).value();
    check(gp::bind_gameplay(*rm, *services, {&idp, co.get()}).ok(), "bind");
    rm->discover();
    check(rm->start_all().ok(), "start");

    std::vector<std::string> conn(players), chars(players);
    // First login: connect + create.
    {
        std::vector<double> us;
        const auto t0 = Clock::now();
        for (std::size_t i = 0; i < players; ++i) {
            conn[i] = "c" + std::to_string(i);
            us.push_back(time_us([&] {
                check(co->connect(conn[i], "synthetic:p" + std::to_string(i)).ok(), "connect");
                auto s = co->create_character(conn[i], name_for(i), appearance());
                check(s.ok(), "create");
                if (s) chars[i] = s.value().character.id;
            }));
            rm->update();
        }
        r["login"] = summarize(us, std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
    }
    // Returning players: graceful quit, then connect + select.
    {
        for (std::size_t i = 0; i < players; ++i) check(co->disconnect(conn[i], "quit", true).ok(), "quit");
        rm->update();
        std::vector<double> us;
        const auto t0 = Clock::now();
        for (std::size_t i = 0; i < players; ++i) {
            conn[i] = "r" + std::to_string(i);
            us.push_back(time_us([&] {
                check(co->connect(conn[i], "synthetic:p" + std::to_string(i)).ok(), "reconnect");
                check(co->select_character(conn[i], chars[i]).ok(), "select");
            }));
            rm->update();
        }
        r["relogin"] = summarize(us, std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
    }
    // C++ operations, one owner thread.
    {
        std::vector<double> transfer, purchase, items, dataset;
        const gp::Actor actor{"bench"};
        const auto t0 = Clock::now();
        for (int round = 0; round < rounds; ++round) {
            for (std::size_t i = 0; i < players; ++i) {
                const std::string& me = chars[i];
                const std::string& to = chars[(i + 1) % players];
                transfer.push_back(time_us([&] {
                    check(services->economy()
                              ->transfer_from_character(actor, me, "cash", {"character", to}, "bank", "USD", 1, "bench",
                                                        "op:" + me + ":" + std::to_string(round))
                              .ok(),
                          "transfer");
                }));
                purchase.push_back(time_us([&] { check(services->shops()->purchase(actor, me, "kiosk", "water", 1, "cash").ok(), "purchase"); }));
                items.push_back(time_us([&] {
                    auto c = services->inventory()->container({"character", me}, "main");
                    check(c && services->inventory()->items(c.value().id).ok(), "items");
                }));
                dataset.push_back(time_us([&] { check(services->characters().set_data(me, "bench", "round", Value(round)).ok(), "data"); }));
            }
            co->update();
        }
        const double wall = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        r["op.transfer"] = summarize(transfer, wall);
        r["op.purchase"] = summarize(purchase, wall);
        r["op.inventory_read"] = summarize(items, wall);
        r["op.data_write"] = summarize(dataset, wall);
        std::vector<double> all;
        for (auto* v : {&transfer, &purchase, &items, &dataset}) all.insert(all.end(), v->begin(), v->end());
        r["op.all"] = summarize(all, wall);
    }
    // The same through Lua (bindings, session checks, argument conversion).
    {
        std::vector<double> us;
        const auto t0 = Clock::now();
        for (int round = 0; round < rounds; ++round)
            for (std::size_t i = 0; i < players; ++i)
                us.push_back(time_us([&] {
                    auto res = rm->execute_command("play", {conn[i], conn[(i + 1) % players], std::to_string(round)});
                    if (!res && g_errors < 10) std::fprintf(stderr, "lua play: %s\n", res.error().message().c_str());
                    check(res.ok(), "lua play");
                }));
        r["lua.play(3 ops)"] = summarize(us, std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
    }
    // Autosave with everyone active.
    {
        std::vector<double> us;
        for (int k = 0; k < 5; ++k) us.push_back(time_us([&] { co->save_all(); }));
        r["autosave(all players)"] = summarize(us, 0);
    }
    // Every connection lost, then every player comes back.
    {
        std::vector<double> sus, res_us;
        for (std::size_t i = 0; i < players; ++i) sus.push_back(time_us([&] { check(co->disconnect(conn[i], "", false).ok(), "suspend"); }));
        rm->update();
        for (std::size_t i = 0; i < players; ++i) {
            conn[i] = "z" + std::to_string(i);
            res_us.push_back(time_us([&] {
                auto s = co->connect(conn[i], "synthetic:p" + std::to_string(i));
                check(s && s.value().resumed, "resume");
            }));
        }
        rm->update();
        r["suspend"] = summarize(sus, 0);
        r["resume"] = summarize(res_us, 0);
    }
    // Concurrent writers from 8 threads (C++ hosts that call from worker threads).
    {
        std::vector<std::vector<double>> per(8);
        const gp::Actor actor{"bench-mt"};
        const auto t0 = Clock::now();
        std::vector<std::thread> ts;
        for (int t = 0; t < 8; ++t)
            ts.emplace_back([&, t] {
                for (int round = 0; round < rounds; ++round)
                    for (std::size_t i = static_cast<std::size_t>(t); i < players; i += 8)
                        per[t].push_back(time_us([&] {
                            (void)services->economy()->transfer_from_character(actor, chars[i], "cash", {"character", chars[(i + 3) % players]}, "bank",
                                                                               "USD", 1, "mt");
                        }));
            });
        for (auto& t : ts) t.join();
        std::vector<double> all;
        for (auto& v : per) all.insert(all.end(), v.begin(), v.end());
        r["mt.transfer(8 threads)"] = summarize(all, std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
    }
    {
        std::vector<double> us{time_us([&] { co->close_all("bench done"); })};
        r["close_all"] = summarize(us, 0);
    }
    rm->stop_all();
    rm.reset();
    co.reset();
    services.reset();
    db.reset();
    std::error_code ec;
    r["db_size_kib"].p50 = static_cast<double>(fs::file_size(dir / "bench.db", ec)) / 1024.0;
    return r;
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[v.size() / 2];
}

} // namespace

int main(int argc, char** argv) {
    std::vector<std::size_t> counts{32, 64, 128, 256};
    int rounds = 10, runs = 3;
    std::string json;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string a = argv[i], v = argv[i + 1];
        if (a == "--rounds") rounds = std::atoi(v.c_str());
        else if (a == "--runs") runs = std::atoi(v.c_str());
        else if (a == "--json") json = v;
        else if (a == "--players") {
            counts.clear();
            std::size_t p = 0;
            while (p < v.size()) {
                const auto e = v.find(',', p);
                counts.push_back(static_cast<std::size_t>(std::atoi(v.substr(p, e - p).c_str())));
                if (e == std::string::npos) break;
                p = e + 1;
            }
        }
    }
    const fs::path root = fs::temp_directory_path() / "msix_gameplay_bench";
    std::string out = "[\n";
    std::printf("%-24s %7s %9s %9s %9s %9s %11s\n", "metric", "players", "p50 ms", "p95 ms", "p99 ms", "max ms", "ops/s");
    bool first = true;
    for (const std::size_t n : counts) {
        std::vector<Results> all;
        for (int k = 0; k < runs; ++k) all.push_back(run_once(n, rounds, root / ("n" + std::to_string(n))));
        for (const auto& [metric, s0] : all[0]) {
            std::vector<double> p50, p95, p99, mx, ps;
            for (const auto& res : all) {
                const Stat& s = res.at(metric);
                p50.push_back(s.p50);
                p95.push_back(s.p95);
                p99.push_back(s.p99);
                mx.push_back(s.max);
                ps.push_back(s.per_s);
            }
            if (metric == "db_size_kib") {
                std::printf("%-24s %7zu %9.0f KiB\n", metric.c_str(), n, median(p50));
            } else {
                std::printf("%-24s %7zu %9.3f %9.3f %9.3f %9.3f %11.0f\n", metric.c_str(), n, median(p50), median(p95), median(p99), median(mx),
                            median(ps));
            }
            char line[512];
            std::snprintf(line, sizeof line,
                          "%s  {\"metric\": \"%s\", \"players\": %zu, \"p50_ms\": %.4f, \"p95_ms\": %.4f, \"p99_ms\": %.4f, \"max_ms\": %.4f, \"per_s\": %.1f}",
                          first ? "" : ",\n", metric.c_str(), n, median(p50), median(p95), median(p99), median(mx), median(ps));
            out += line;
            first = false;
        }
    }
    out += "\n]\n";
    if (!json.empty()) std::ofstream(json, std::ios::binary) << out;
    std::error_code ec;
    fs::remove_all(root, ec);
    if (g_errors > 0) {
        std::fprintf(stderr, "%d operation(s) failed\n", g_errors);
        return 1;
    }
    return 0;
}
