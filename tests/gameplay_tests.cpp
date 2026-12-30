// Gameplay services and persistence tests (Assignment A006).
#include "test_framework.hpp"

#include "msix/data/sqlite.hpp"
#include "msix/gameplay/script_bindings.hpp"
#include "msix/gameplay/server_adapter.hpp"
#include "msix/gameplay/services.hpp"
#include "msix/scripting/scripting.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <algorithm>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
inline int GetCurrentProcessId() { return static_cast<int>(::getpid()); }
#endif

using namespace msix::gameplay;
namespace data = msix::data;
namespace script = msix::script;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

class TempDir {
public:
    TempDir() {
        static std::atomic<int> n{0};
        path_ = fs::temp_directory_path() / ("msix_gameplay_tests_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(n++));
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

std::unique_ptr<data::Database> open_db(const fs::path& file, data::DatabaseOptions o = {}) {
    auto db = data::Database::open(data::make_sqlite_provider({file}), o);
    if (!db) std::printf("open failed: %s\n", db.error().message().c_str());
    CHECK(db.ok());
    return std::move(db).value();
}

AppearanceCapabilities test_caps() {
    AppearanceCapabilities c;
    c.archetypes = {"male", "female"};
    c.skin_tones = 10;
    c.eye_colors = 8;
    c.hair_styles = 32;
    c.hair_colors = 64;
    c.facial_hair_styles = 10;
    c.face_shapes = 46;
    c.face_morphs = {"nose_width", "jaw_width"};
    c.body_parameters = {"height", "weight"};
    c.clothing = {{"torso", {200, 15}}, {"legs", {150, 15}}, {"feet", {100, 15}}};
    c.accessories = {{"hat", {50, 10}}};
    c.tattoo_zones = {"torso", "left_arm"};
    c.max_tattoos = 2;
    c.extensions = {"acme"};
    return c;
}

Value basic_appearance() {
    return Value::map({{"schema", 1},
                       {"archetype", "female"},
                       {"skin_tone", 3},
                       {"hair", Value::map({{"style", 4}, {"color", 10}})},
                       {"clothing", Value::array({Value::map({{"slot", "torso"}, {"drawable", 12}, {"texture", 1}})})}});
}

/// Services on a fresh SQLite file with every optional module and a controllable clock.
struct World {
    TempDir dir;
    std::unique_ptr<data::Database> db;
    std::atomic<std::int64_t> now{1'800'000'000'000};
    std::unique_ptr<GameplayServices> s;
    std::vector<std::pair<std::string, Value>> events;
    std::mutex events_mutex;
    const Actor actor{"test"};

    explicit World(std::function<void(ServicesConfig&)> tweak = {}, data::DatabaseOptions dbo = {}) {
        db = open_db(dir.path() / "game.db", dbo);
        ServicesConfig c;
        c.characters.server_id = "test-server";
        c.characters.attributes = {{"xp", AttributeDefinition::Type::Integer, 0, 1'000'000, Value(0)},
                                   {"title", AttributeDefinition::Type::Text, 0, 0, Value("rookie")}};
        c.appearance = test_caps();
        c.economy = EconomyConfig{{{"USD", "Dollar", 1'000'000'00, 500'000'00}}, 0, "USD"};
        c.inventory = InventoryConfig{{{"water", "Water", true, 10, 500, "", Value(Value::Map{})},
                                       {"jacket", "Jacket", false, 1, 1000, "torso", Value::map({{"color", "red"}})}},
                                      5, 10'000};
        c.shops = true;
        c.property = true;
        c.clock = [this] { return now.load(); };
        if (tweak) tweak(c);
        auto created = GameplayServices::create(*db, std::move(c));
        if (!created) std::printf("services failed: %s\n", created.error().message().c_str());
        CHECK(created.ok());
        s = std::move(created).value();
        s->set_event_sink([this](std::string_view e, const Value& p) {
            std::lock_guard lock(events_mutex);
            events.emplace_back(std::string(e), p);
        });
    }
    std::string account(const std::string& who) {
        auto a = s->accounts().resolve({"synthetic", who, who});
        CHECK(a.ok());
        return a.value().id;
    }
    std::string character(const std::string& account_id, const std::string& name) {
        auto c = s->characters().create(account_id, name, basic_appearance());
        if (!c) std::printf("create failed: %s\n", c.error().message().c_str());
        CHECK(c.ok());
        return c.value().id;
    }
    std::int64_t balance(const std::string& character_id, const char* kind = "bank") {
        return s->economy()->account({"character", character_id}, "USD", kind).value().balance;
    }
    std::size_t count(std::string_view event) {
        std::lock_guard lock(events_mutex);
        return static_cast<std::size_t>(std::count_if(events.begin(), events.end(), [&](const auto& e) { return e.first == event; }));
    }
};

std::string why(const Status& st) { return std::string(reason_of(st)); }

/// The value of a Result, by value: safe to use in CHECK_EQ and range-for (no dangling temporary).
template <class T>
T val(Result<T> r) {
    if (!r) throw ::msix::test::Failure(__FILE__, __LINE__, "unexpected error: " + r.error().message());
    return std::move(r).value();
}

} // namespace

// ---- persistence ------------------------------------------------------------------------------

MSIX_TEST(migrations_are_versioned_and_checked) {
    TempDir dir;
    auto db = open_db(dir.path() / "m.db");
    std::vector<data::Migration> v1 = {{1, "create", {"CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT NOT NULL)"}}};
    CHECK(db->migrate("demo", v1).ok());
    CHECK(db->migrate("demo", v1).ok()); // idempotent
    CHECK_EQ(val(db->schema_version("demo")), 1);
    auto v2 = v1;
    v2.push_back({2, "add column", {"ALTER TABLE t ADD COLUMN extra TEXT", "CREATE INDEX t_name ON t (name)"}});
    CHECK(db->migrate("demo", v2).ok());
    CHECK_EQ(val(db->schema_version("demo")), 2);
    CHECK_EQ(db->migrate("demo", v1).code(), msix::script::ErrorCode::InvalidState); // downgrade refused
    auto changed = v2;
    changed[0].statements[0] = "CREATE TABLE t (id INTEGER PRIMARY KEY)";
    CHECK_EQ(db->migrate("demo", changed).code(), msix::script::ErrorCode::InvalidState); // edited migration refused
    std::vector<data::Migration> broken = {{1, "bad", {"CREATE TABLE u (x)", "THIS IS NOT SQL"}}};
    CHECK(!db->migrate("broken", broken).ok());
    CHECK_EQ(val(db->schema_version("broken")), 0); // rolled back entirely
    CHECK(db->run_read([](data::Transaction& tx) -> Status {
        auto r = tx.query("SELECT name FROM sqlite_master WHERE name = 'u'");
        return r && r.value().empty() ? Status{} : Status{msix::script::ErrorCode::IoError, "u exists"};
    }).ok());
    CHECK(!db->migrate("gaps", {{2, "skips 1", {"SELECT 1"}}}).ok());
}

MSIX_TEST(transactions_roll_back_and_parameters_are_bound) {
    TempDir dir;
    auto db = open_db(dir.path() / "t.db");
    CHECK(db->migrate("t", {{1, "t", {"CREATE TABLE kv (k TEXT PRIMARY KEY, v INTEGER NOT NULL CHECK (v >= 0))"}}}).ok());
    // An error inside the function rolls everything back.
    Status st = db->run_write([](data::Transaction& tx) -> Status {
        if (auto r = tx.execute("INSERT INTO kv (k, v) VALUES (?, ?)", {"a", 1}); !r) return r.error();
        return {msix::script::ErrorCode::InvalidState, "changed my mind"};
    });
    CHECK(!st.ok());
    // A constraint failure too; and an exception.
    CHECK(!db->run_write([](data::Transaction& tx) -> Status {
        (void)tx.execute("INSERT INTO kv (k, v) VALUES (?, ?)", {"b", 1});
        auto r = tx.execute("INSERT INTO kv (k, v) VALUES (?, ?)", {"c", -1});
        return r ? Status{} : r.error();
    }).ok());
    CHECK(!db->run_write([](data::Transaction& tx) -> Status {
        (void)tx.execute("INSERT INTO kv (k, v) VALUES (?, ?)", {"d", 1});
        throw std::runtime_error("boom");
    }).ok());
    auto n = db->read<std::int64_t>([](data::Transaction& tx) -> Result<std::int64_t> {
        auto r = tx.query_one("SELECT COUNT(*) FROM kv");
        if (!r) return r.error();
        return (*r.value()).integer(0);
    });
    CHECK_EQ(n.value(), 0);
    // Hostile text is data, never SQL.
    const std::string evil = "x'); DROP TABLE kv; --";
    CHECK(db->run_write([&](data::Transaction& tx) -> Status {
        auto r = tx.execute("INSERT INTO kv (k, v) VALUES (?, ?)", {evil, 7});
        return r ? Status{} : r.error();
    }).ok());
    auto got = db->read<std::string>([](data::Transaction& tx) -> Result<std::string> {
        auto r = tx.query_one("SELECT k FROM kv WHERE v = ?", {7});
        if (!r) return r.error();
        return (*r.value()).text(0);
    });
    CHECK_EQ(got.value(), evil);
    // Reads cannot write; one statement per call; parameter count checked.
    CHECK(!db->run_read([](data::Transaction& tx) -> Status {
        auto r = tx.execute("INSERT INTO kv (k, v) VALUES ('z', 1)");
        return r ? Status{} : r.error();
    }).ok());
    CHECK(!db->run_write([](data::Transaction& tx) -> Status {
        auto r = tx.execute("SELECT 1; SELECT 2");
        return r ? Status{} : r.error();
    }).ok());
    CHECK(!db->run_write([](data::Transaction& tx) -> Status {
        auto r = tx.execute("INSERT INTO kv (k, v) VALUES (?, ?)", {"only one"});
        return r ? Status{} : r.error();
    }).ok());
    // Nested synchronous calls are refused instead of deadlocking.
    Status nested;
    CHECK(db->run_write([&](data::Transaction&) -> Status {
        nested = db->run_read([](data::Transaction&) { return Status{}; });
        return {};
    }).ok());
    CHECK_EQ(nested.code(), msix::script::ErrorCode::InvalidState);
}

MSIX_TEST(database_limits_async_and_backup) {
    TempDir dir;
    data::DatabaseOptions o;
    o.max_rows = 5;
    o.request_timeout = 300ms;
    o.max_pending_requests = 4;
    o.read_connections = 1;
    auto db = open_db(dir.path() / "l.db", o);
    CHECK(db->migrate("l", {{1, "n", {"CREATE TABLE n (i INTEGER)"}}}).ok());
    CHECK(db->run_write([](data::Transaction& tx) -> Status {
        for (int i = 0; i < 10; ++i)
            if (auto r = tx.execute("INSERT INTO n (i) VALUES (?)", {i}); !r) return r.error();
        return {};
    }).ok());
    CHECK_EQ(db->run_read([](data::Transaction& tx) -> Status {
        auto r = tx.query("SELECT i FROM n");
        return r ? Status{} : r.error();
    }).code(), msix::script::ErrorCode::LimitExceeded); // more than max_rows
    // Asynchronous work completes on the polling thread.
    std::vector<int> done;
    for (int i = 0; i < 3; ++i)
        CHECK(db->write_async([i](data::Transaction& tx) -> Status {
            auto r = tx.execute("INSERT INTO n (i) VALUES (?)", {100 + i});
            return r ? Status{} : r.error();
        }, [&done, i](Status st) { if (st) done.push_back(i); }).ok());
    for (int k = 0; k < 200 && done.size() < 3; ++k) {
        db->poll();
        std::this_thread::sleep_for(5ms);
    }
    CHECK_EQ(done.size(), 3u);
    // A long operation times out; queued work behind it is never run after its timeout.
    std::atomic<bool> release{false};
    std::thread blocker([&] {
        (void)db->run_write([&](data::Transaction&) -> Status {
            while (!release) std::this_thread::sleep_for(1ms);
            return {};
        });
    });
    std::this_thread::sleep_for(50ms);
    std::atomic<bool> ran{false};
    const Status late = db->run_write([&](data::Transaction&) -> Status {
        ran = true;
        return {};
    });
    CHECK_EQ(late.code(), msix::script::ErrorCode::LimitExceeded);
    release = true;
    blocker.join();
    CHECK(db->run_write([](data::Transaction&) { return Status{}; }).ok()); // the queue drains past the abandoned job
    CHECK(!ran);
    CHECK(db->stats().timed_out >= 1u);
    // Online backup produces a database with the same rows.
    CHECK(db->backup(dir.path() / "backup.db").ok());
    auto copy = open_db(dir.path() / "backup.db");
    auto rows = copy->read<std::int64_t>([](data::Transaction& tx) -> Result<std::int64_t> {
        auto r = tx.query_one("SELECT COUNT(*) FROM n");
        if (!r) return r.error();
        return (*r.value()).integer(0);
    });
    CHECK_EQ(rows.value(), 13);
}

// ---- accounts and characters -----------------------------------------------------------------

MSIX_TEST(accounts_use_an_identity_provider) {
    SyntheticIdentityProvider off(false), on(true);
    CHECK(!off.authenticate("synthetic:alice").ok());
    CHECK(on.authenticate("synthetic:alice").ok());
    CHECK(!on.authenticate("steam:alice").ok());
    CHECK(!on.authenticate("synthetic:al ice").ok());
    World w;
    auto id = on.authenticate("synthetic:alice").value();
    const auto a1 = w.s->accounts().resolve(id).value();
    const auto a2 = w.s->accounts().resolve(id).value();
    CHECK_EQ(a1.id, a2.id); // one account per identity
    CHECK_EQ(a1.identity, std::string("synthetic:alice"));
    CHECK(w.s->accounts().find("synthetic:alice").value().has_value());
    CHECK(!w.s->accounts().resolve({"Bad", "x", ""}).ok());
}

MSIX_TEST(character_lifecycle_slots_and_names) {
    World w([](ServicesConfig& c) {
        c.characters.max_characters_per_account = 2;
        c.characters.reserved_names = {"Admin"};
    });
    const auto acc = w.account("alice");
    const auto other = w.account("bob");
    const auto c1 = w.character(acc, "Jane Doe");
    w.character(acc, "Mary-Ann O'Neil");
    auto full = w.s->characters().create(acc, "Third One", basic_appearance());
    CHECK_EQ(why(full.error()), std::string("slot-limit"));
    // Names: unique per server, case-insensitive, validated.
    CHECK_EQ(why(w.s->characters().create(other, "jane doe", basic_appearance()).error()), std::string("name-taken"));
    CHECK_EQ(why(w.s->characters().create(other, "ADMIN", basic_appearance()).error()), std::string("name-taken"));
    for (const char* bad : {"", "ab", " Jane", "Jane ", "Jane  Doe", "R2D2", "<script>", "x\ny", "Bobby Tables'); DROP"})
        CHECK(!w.s->characters().create(other, bad, basic_appearance()).ok());
    // Selection belongs to the owner and records the time.
    CHECK_EQ(w.s->characters().select(other, c1).error().code(), msix::script::ErrorCode::PermissionDenied);
    w.now += 1000;
    CHECK_EQ(val(w.s->characters().select(acc, c1)).last_played_at, w.now.load());
    // Retirement frees the slot and the name; history stays.
    CHECK(w.s->characters().retire(acc, c1).ok());
    CHECK_EQ(why(w.s->characters().retire(acc, c1)), std::string("retired"));
    CHECK_EQ(why(w.s->characters().select(acc, c1).error()), std::string("retired"));
    CHECK_EQ(val(w.s->characters().list(acc)).size(), 1u);
    CHECK_EQ(val(w.s->characters().list(acc, true)).size(), 2u);
    CHECK(w.s->characters().create(other, "Jane Doe", basic_appearance()).ok());
    CHECK(w.s->characters().create(acc, "Fresh Start", basic_appearance()).ok());
    CHECK_EQ(w.count("gameplay.character.created"), 4u);
    CHECK_EQ(w.count("gameplay.character.retired"), 1u);
    CHECK(!w.s->characters().create("no-such-account", "Nobody Here", basic_appearance()).ok());
}

MSIX_TEST(appearance_is_validated_against_capabilities) {
    const auto caps = test_caps();
    CHECK(validate_appearance(basic_appearance(), caps).ok());
    Value full = Value::map({{"schema", 1},
                             {"archetype", "male"},
                             {"skin_tone", 9},
                             {"eye_color", 2},
                             {"hair", Value::map({{"style", 31}, {"color", 1}, {"highlight", 2}})},
                             {"facial_hair", Value::map({{"style", 3}, {"color", 4}, {"opacity", 0.5}})},
                             {"face", Value::map({{"shape", Value::map({{"mother", 21}, {"father", 0}, {"mix", 0.4}})},
                                                  {"morphs", Value::map({{"nose_width", -0.3}})}})},
                             {"body", Value::map({{"height", 0.1}})},
                             {"clothing", Value::array({Value::map({{"slot", "torso"}, {"drawable", 200}, {"texture", 15}}),
                                                        Value::map({{"slot", "legs"}, {"drawable", 0}})})},
                             {"accessories", Value::array({Value::map({{"slot", "hat"}, {"drawable", 3}})})},
                             {"tattoos", Value::array({Value::map({{"zone", "torso"}, {"collection", "base"}, {"overlay", "dragon_01"}})})},
                             {"extensions", Value::map({{"acme", Value::map({{"glow", true}})}})}});
    CHECK(validate_appearance(full, caps).ok());
    auto with = [&](std::string_view key, Value v) {
        Value a = full;
        a.set(key, std::move(v));
        return validate_appearance(a, caps);
    };
    CHECK_EQ(why(with("schema", Value(2))), std::string("invalid"));
    CHECK_EQ(why(with("archetype", Value("dragon"))), std::string("unsupported"));
    CHECK_EQ(why(with("skin_tone", Value(10))), std::string("unsupported"));
    CHECK_EQ(why(with("skin_tone", Value("pale"))), std::string("invalid"));
    CHECK_EQ(why(with("hair", Value::map({{"style", 32}}))), std::string("unsupported"));
    CHECK_EQ(why(with("body", Value::map({{"wingspan", 0.1}}))), std::string("unsupported"));
    CHECK_EQ(why(with("body", Value::map({{"height", 2.0}}))), std::string("invalid"));
    CHECK_EQ(why(with("clothing", Value::array({Value::map({{"slot", "torso"}, {"drawable", 201}})}))), std::string("unsupported"));
    CHECK_EQ(why(with("clothing", Value::array({Value::map({{"slot", "cape"}, {"drawable", 1}})}))), std::string("unsupported"));
    CHECK(!with("clothing", Value::array({Value::map({{"slot", "torso"}, {"drawable", 1}}), Value::map({{"slot", "torso"}, {"drawable", 2}})})).ok());
    CHECK_EQ(why(with("tattoos", Value::array({Value::map({{"zone", "back"}, {"collection", "a"}, {"overlay", "b"}})}))), std::string("unsupported"));
    CHECK_EQ(why(with("extensions", Value::map({{"other", Value(1)}}))), std::string("unsupported"));
    CHECK_EQ(why(with("wings", Value(true))), std::string("invalid")); // unknown field
    // A runtime without tattoos refuses them.
    auto no_tattoos = caps;
    no_tattoos.max_tattoos = 0;
    CHECK_EQ(why(validate_appearance(full, no_tattoos)), std::string("unsupported"));
    // Capabilities round-trip through Value (as published by an adapter).
    auto again = AppearanceCapabilities::from_value(caps.to_value());
    CHECK(again.ok());
    CHECK(validate_appearance(full, again.value()).ok());
}

MSIX_TEST(outfits_attributes_and_namespaced_data) {
    World w;
    const auto acc = w.account("alice");
    const auto c = w.character(acc, "Jane Doe");
    auto& ch = w.s->characters();
    const Value outfit = Value::map({{"clothing", Value::array({Value::map({{"slot", "legs"}, {"drawable", 5}})})},
                                     {"accessories", Value::array({Value::map({{"slot", "hat"}, {"drawable", 2}})})}});
    CHECK(ch.save_outfit(c, "Night out", outfit).ok());
    CHECK(!ch.save_outfit(c, "Bad", Value::map({{"clothing", Value::array({Value::map({{"slot", "cape"}, {"drawable", 1}})})}})).ok());
    CHECK_EQ(val(ch.outfits(c)).size(), 1u);
    auto applied = ch.apply_outfit(c, "Night out");
    CHECK(applied.ok());
    CHECK_EQ(applied.value().find("clothing")->as_array()[0].find("slot")->as_string(), std::string("legs"));
    CHECK_EQ(val(ch.get(c)).appearance.find("accessories")->as_array().size(), 1u);
    CHECK(ch.delete_outfit(c, "Night out").ok());
    CHECK_EQ(ch.delete_outfit(c, "Night out").code(), msix::script::ErrorCode::NotFound);
    // Attributes: defaults, types, bounds, overflow.
    auto attrs = ch.attributes(c).value();
    CHECK_EQ(attrs.find("xp")->as_int(), 0);
    CHECK_EQ(attrs.find("title")->as_string(), std::string("rookie"));
    CHECK_EQ(val(ch.add_attribute(c, "xp", 250)), 250);
    CHECK(!ch.add_attribute(c, "xp", 1'000'000).ok()); // above max
    CHECK(!ch.set_attribute(c, "xp", Value("lots")).ok());
    CHECK(!ch.set_attribute(c, "unknown", Value(1)).ok());
    CHECK(ch.set_attribute(c, "title", Value("veteran")).ok());
    const Value after = val(ch.attributes(c));
    CHECK_EQ(after.find("title")->as_string(), std::string("veteran"));
    // Data: namespaces are separate.
    CHECK(ch.set_data(c, "jobs", "rank", Value(3)).ok());
    CHECK(ch.set_data(c, "racing", "rank", Value(9)).ok());
    CHECK_EQ(val(ch.get_data(c, "jobs", "rank")).as_int(), 3);
    CHECK_EQ(val(ch.get_data(c, "racing", "rank")).as_int(), 9);
    CHECK(ch.get_data(c, "jobs", "missing").value().is_nil());
    CHECK_EQ(val(ch.data_keys(c, "jobs")).size(), 1u);
    CHECK(!ch.set_data(c, "Bad NS", "k", Value(1)).ok());
    CHECK(!ch.set_data(c, "jobs", "k", Value(std::string(70'000, 'x'))).ok());
    CHECK(ch.delete_data(c, "jobs", "rank").ok());
    CHECK(ch.get_data(c, "jobs", "rank").value().is_nil());
}

// ---- economy --------------------------------------------------------------------------------

MSIX_TEST(money_moves_exactly_once_and_stays_in_bounds) {
    World w;
    auto* eco = w.s->economy();
    const auto acc = w.account("alice");
    const auto alice = w.character(acc, "Alice Smith");
    const auto bob = w.character(w.account("bob"), "Bob Jones");
    CHECK(eco->grant(w.actor, {"character", alice}, "USD", "bank", 100'00, "start").ok());
    // Transfers check funds, amounts and limits.
    auto t = eco->transfer_from_character(w.actor, alice, "bank", {"character", bob}, "bank", "USD", 30'00, "rent share", "k1");
    CHECK(t.ok());
    CHECK_EQ(t.value().from_balance, 70'00);
    CHECK_EQ(t.value().to_balance, 30'00);
    CHECK_EQ(why(eco->transfer_from_character(w.actor, alice, "bank", {"character", bob}, "bank", "USD", 80'00, "too much").error()),
             std::string("insufficient-funds"));
    CHECK_EQ(why(eco->transfer_from_character(w.actor, alice, "bank", {"character", bob}, "bank", "USD", 0, "zero").error()),
             std::string("amount-limit"));
    CHECK_EQ(why(eco->transfer_from_character(w.actor, alice, "bank", {"character", bob}, "bank", "USD", -5, "negative").error()),
             std::string("amount-limit"));
    CHECK_EQ(why(eco->grant(w.actor, {"character", alice}, "USD", "bank", 600'000'00, "huge").error()), std::string("amount-limit"));
    CHECK_EQ(why(eco->transfer_from_character(w.actor, alice, "cash", {"character", bob}, "bank", "USD", 1, "no cash").error()),
             std::string("insufficient-funds"));
    // Idempotency: the same key returns the first result without moving money again.
    auto again = eco->transfer_from_character(w.actor, alice, "bank", {"character", bob}, "bank", "USD", 30'00, "rent share", "k1");
    CHECK(again.ok());
    CHECK(again.value().replayed);
    CHECK_EQ(again.value().transaction_id, t.value().transaction_id);
    CHECK_EQ(w.balance(alice), 70'00);
    CHECK_EQ(why(eco->grant(w.actor, {"character", alice}, "USD", "bank", 1, "other op", "k1").error()), std::string("request-reused"));
    // A different actor has its own key space.
    CHECK(eco->transfer_from_character({"other"}, alice, "bank", {"character", bob}, "bank", "USD", 1'00, "x", "k1").ok());
    // max_balance: the receiver cannot go above the limit.
    CHECK(eco->grant(w.actor, {"character", bob}, "USD", "cash", 499'999'99, "big").ok());
    CHECK(eco->grant(w.actor, {"character", bob}, "USD", "cash", 499'999'99, "big").ok());
    CHECK_EQ(why(eco->grant(w.actor, {"character", bob}, "USD", "cash", 100, "over").error()), std::string("balance-limit"));
    // int64 overflow on an unlimited system account.
    CHECK(eco->define_currency({"GOLD", "Gold", INT64_MAX, INT64_MAX}).ok());
    CHECK(eco->grant(w.actor, {"system", "vault"}, "GOLD", "bank", INT64_MAX - 5, "fill").ok());
    CHECK_EQ(why(eco->grant(w.actor, {"system", "vault"}, "GOLD", "bank", 10, "overflow").error()), std::string("balance-limit"));
    // Deposit and withdrawal; retired characters cannot pay.
    CHECK(eco->move_between_kinds(w.actor, {"character", alice}, "USD", "bank", 20'00).ok());
    CHECK_EQ(w.balance(alice, "cash"), 20'00);
    CHECK(w.s->characters().retire(acc, alice).ok());
    CHECK_EQ(why(eco->transfer_from_character(w.actor, alice, "cash", {"character", bob}, "bank", "USD", 1, "ghost").error()), std::string("not-owner"));
    // The ledger explains every balance.
    for (const auto& who : {alice, bob})
        for (const char* kind : {"cash", "bank"}) {
            const auto account = eco->account({"character", who}, "USD", kind).value();
            std::int64_t sum = 0;
            for (const auto& l : val(eco->ledger(account.id, 1000))) sum += l.delta;
            CHECK_EQ(sum, account.balance);
        }
    CHECK(w.count("gameplay.economy.transaction") >= 5u);
}

MSIX_TEST(concurrent_purchases_never_oversell_or_double_spend) {
    World w;
    auto* eco = w.s->economy();
    auto* shops = w.s->shops();
    CHECK(shops->define({"store", "Store", "USD", {"system", "shops"}, {{"water", 2'00, 10}}}).ok());
    const auto buyer = w.character(w.account("alice"), "Alice Smith");
    CHECK(eco->grant(w.actor, {"character", buyer}, "USD", "cash", 30'00, "budget").ok()); // enough for 15, stock 10
    std::atomic<int> ok{0}, out_of_stock{0}, other{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t)
        threads.emplace_back([&, t] {
            for (int i = 0; i < 4; ++i) {
                auto r = shops->purchase(w.actor, buyer, "store", "water", 1, "cash", "t" + std::to_string(t) + "-" + std::to_string(i));
                if (r) ++ok;
                else if (why(r.error()) == "out-of-stock") ++out_of_stock;
                else ++other;
            }
        });
    for (auto& t : threads) t.join();
    CHECK_EQ(ok.load(), 10);
    CHECK_EQ(out_of_stock.load(), 22);
    CHECK_EQ(other.load(), 0);
    CHECK_EQ(w.balance(buyer, "cash"), 10'00);
    { const auto shop = val(shops->get("store")); CHECK_EQ(shop.listings[0].stock, 0); }
    // 10 units of water, max_stack 10: one stack.
    const auto main = w.s->inventory()->container({"character", buyer}, "main").value();
    std::int64_t units = 0;
    for (const auto& i : val(w.s->inventory()->items(main.id))) units += i.quantity;
    CHECK_EQ(units, 10);
    // The same request key from many threads executes once.
    CHECK(eco->grant(w.actor, {"character", buyer}, "USD", "bank", 50'00, "more").ok());
    std::atomic<int> fresh{0}, replays{0};
    threads.clear();
    for (int t = 0; t < 8; ++t)
        threads.emplace_back([&] {
            auto r = eco->transfer_from_character(w.actor, buyer, "bank", {"system", "charity"}, "bank", "USD", 10'00, "donation", "same-key");
            if (r && r.value().replayed) ++replays;
            else if (r) ++fresh;
        });
    for (auto& t : threads) t.join();
    CHECK_EQ(fresh.load(), 1);
    CHECK_EQ(replays.load(), 7);
    CHECK_EQ(w.balance(buyer, "bank"), 40'00);
}

// ---- inventory and shops --------------------------------------------------------------------

MSIX_TEST(inventory_stacks_capacity_and_equipment) {
    World w;
    auto* inv = w.s->inventory();
    const auto c = w.character(w.account("alice"), "Alice Smith");
    const auto main = inv->container({"character", c}, "main").value(); // 5 slots, weight 10000
    CHECK_EQ(main.slots, 5u);
    CHECK(inv->add(w.actor, main.id, "water", 15).ok()); // 2 stacks (10 + 5)
    CHECK_EQ(val(inv->items(main.id)).size(), 2u);
    CHECK(inv->add(w.actor, main.id, "water", 3).ok()); // fills the second stack
    CHECK_EQ(val(inv->items(main.id)).size(), 2u);
    // Weight: 18 water (500 each) = 9000; a jacket (1000) fits, another would not.
    auto jacket = inv->add(w.actor, main.id, "jacket", 1);
    CHECK(jacket.ok());
    CHECK_EQ(why(inv->add(w.actor, main.id, "jacket", 1).error()), std::string("capacity"));
    CHECK_EQ(val(inv->items(main.id)).size(), 3u); // nothing partial
    CHECK_EQ(jacket.value()[0].metadata.find("color")->as_string(), std::string("red"));
    // Equip and unequip.
    CHECK(inv->equip(c, jacket.value()[0].id).ok());
    CHECK(!inv->equip(c, inv->items(main.id).value()[0].id).ok()); // water has no slot
    CHECK(!inv->move(w.actor, c, jacket.value()[0].id, main.id, 1).ok());
    CHECK(inv->unequip(c, "torso").ok());
    CHECK_EQ(inv->unequip(c, "torso").code(), msix::script::ErrorCode::NotFound);
    // Remove part of a stack, then all of it.
    const auto stack = inv->items(main.id).value()[0];
    CHECK(inv->remove(w.actor, stack.id, 4).ok());
    CHECK(!inv->remove(w.actor, stack.id, 100).ok());
    CHECK(inv->remove(w.actor, stack.id, stack.quantity - 4).ok());
    // Unknown items and bad quantities.
    CHECK(!inv->add(w.actor, main.id, "unicorn", 1).ok());
    CHECK(!inv->add(w.actor, main.id, "water", 0).ok());
    CHECK(!inv->add(w.actor, main.id, "water", -3).ok());
    // Slots: 5 slots, fill them.
    auto other = w.character(w.account("bob"), "Bob Jones");
    const auto bmain = inv->container({"character", other}, "main").value();
    CHECK(inv->add(w.actor, bmain.id, "water", 20).ok()); // 2 slots, 10000 weight
    CHECK_EQ(why(inv->add(w.actor, bmain.id, "water", 1).error()), std::string("capacity"));
    // Another character's container cannot be used.
    const auto mine = inv->items(main.id).value();
    CHECK_EQ(why(inv->move(w.actor, other, mine[0].id, bmain.id, 1).error()), std::string("not-owner"));
}

MSIX_TEST(a_failed_purchase_changes_nothing) {
    World w([](ServicesConfig& c) { c.inventory->character_slots = 1; });
    auto* shops = w.s->shops();
    CHECK(shops->define({"store", "Store", "USD", {"system", "shops"}, {{"jacket", 50'00, 5}, {"water", 1'00, -1}}}).ok());
    const auto c = w.character(w.account("alice"), "Alice Smith");
    CHECK(w.s->economy()->grant(w.actor, {"character", c}, "USD", "cash", 200'00, "budget").ok());
    CHECK(shops->purchase(w.actor, c, "store", "jacket", 1, "cash").ok());
    // The only slot is used: the second jacket cannot be stored, so nothing is charged.
    const auto before = w.balance(c, "cash");
    CHECK_EQ(why(shops->purchase(w.actor, c, "store", "jacket", 1, "cash").error()), std::string("capacity"));
    CHECK_EQ(w.balance(c, "cash"), before);
    { const auto shop = val(shops->get("store")); CHECK_EQ(shop.listings[0].stock, 4); }
    CHECK_EQ(why(shops->purchase(w.actor, c, "store", "jacket", 10, "cash").error()), std::string("out-of-stock"));
    CHECK_EQ(why(shops->purchase(w.actor, c, "store", "water", 1, "bank").error()), std::string("insufficient-funds"));
    CHECK(!shops->purchase(w.actor, c, "store", "unicorn", 1, "cash").ok());
    CHECK(!shops->purchase(w.actor, c, "nope", "water", 1, "cash").ok());
    CHECK(!shops->purchase(w.actor, c, "store", "water", 1, "crypto").ok());
    // The shop's revenue went to its account.
    CHECK_EQ(val(w.s->economy()->account({"system", "shops"}, "USD", "bank")).balance, 50'00);
}

// ---- property ---------------------------------------------------------------------------------

namespace {
PropertyDefinition apartment(const std::string& id) {
    PropertyDefinition d;
    d.id = id;
    d.kind = "apartment";
    d.name = "Apartment " + id;
    d.currency = "USD";
    d.price = 100'000'00;
    d.rent_price = 1'000'00;
    d.rent_period_s = 7 * 24 * 3600;
    d.resale_percent = 60;
    d.interior_id = "interior.apartment_small";
    d.instance_mode = "per_owner";
    d.entry = {10, 20, 30, 90, ""};
    d.exit = {11, 20, 30, 270, ""};
    d.storage_slots = 10;
    return d;
}
} // namespace

MSIX_TEST(properties_can_be_bought_sold_and_shared) {
    World w;
    auto* prop = w.s->property();
    auto* eco = w.s->economy();
    CHECK(prop->define(apartment("apt.1")).ok());
    const auto alice = w.character(w.account("alice"), "Alice Smith");
    const auto bob = w.character(w.account("bob"), "Bob Jones");
    const auto carol = w.character(w.account("carol"), "Carol White");
    CHECK(eco->grant(w.actor, {"character", alice}, "USD", "bank", 150'000'00, "savings").ok());
    CHECK(eco->grant(w.actor, {"character", bob}, "USD", "bank", 150'000'00, "savings").ok());
    CHECK_EQ(val(prop->get("apt.1")).state, std::string("available"));
    CHECK(prop->purchase(w.actor, alice, "apt.1", "bank", "buy-1").ok());
    CHECK(prop->purchase(w.actor, alice, "apt.1", "bank", "buy-1").value().replayed); // duplicate request
    CHECK_EQ(w.balance(alice), 50'000'00);
    CHECK_EQ(why(prop->purchase(w.actor, bob, "apt.1", "bank").error()), std::string("unavailable"));
    CHECK_EQ(val(prop->access_level(alice, "apt.1")), std::string("owner"));
    CHECK_EQ(val(prop->instance_id(bob, "apt.1")), "property:apt.1:owner:" + alice);
    // Access: the owner grants; a guest cannot grant; levels expire.
    CHECK(!prop->can_enter(bob, "apt.1").value());
    CHECK(prop->grant_access(alice, "apt.1", bob, "guest", w.now + 60'000).ok());
    CHECK(prop->can_enter(bob, "apt.1").value());
    CHECK_EQ(why(prop->grant_access(bob, "apt.1", carol, "guest")), std::string("not-owner"));
    w.now += 61'000;
    CHECK(!prop->can_enter(bob, "apt.1").value());
    CHECK(prop->grant_access(alice, "apt.1", bob, "manager").ok());
    CHECK(prop->grant_access(bob, "apt.1", carol, "resident").ok());
    CHECK_EQ(why(prop->grant_access(bob, "apt.1", carol, "manager")), std::string("not-owner")); // managers cannot make managers
    CHECK(prop->revoke_access(bob, "apt.1", carol).ok());
    // Co-owners.
    CHECK(prop->add_co_owner(alice, "apt.1", carol).ok());
    CHECK_EQ(val(prop->access_level(carol, "apt.1")), std::string("co_owner"));
    CHECK_EQ(why(prop->add_co_owner(carol, "apt.1", bob)), std::string("not-owner"));
    // Storage follows access: residents yes, guests no.
    auto* inv = w.s->inventory();
    const auto storage = prop->storage("apt.1").value();
    const auto bob_main = inv->container({"character", bob}, "main").value();
    auto water = inv->add(w.actor, bob_main.id, "water", 2).value();
    CHECK(inv->move(w.actor, bob, water[0].id, storage.id, 1).ok()); // bob is a manager
    CHECK(prop->grant_access(alice, "apt.1", bob, "guest").ok());
    CHECK_EQ(why(inv->move(w.actor, bob, water[0].id, storage.id, 1).error()), std::string("not-owner"));
    // Sale to another character: money and ownership move together.
    auto offer = prop->offer_sale(alice, "apt.1", bob, 160'000'00);
    CHECK(offer.ok());
    CHECK_EQ(why(prop->accept_offer(w.actor, carol, offer.value().id, "bank").error()), std::string("not-owner"));
    CHECK_EQ(why(prop->accept_offer(w.actor, bob, offer.value().id, "bank").error()), std::string("insufficient-funds"));
    CHECK(eco->grant(w.actor, {"character", bob}, "USD", "bank", 50'000'00, "loan").ok());
    CHECK(prop->accept_offer(w.actor, bob, offer.value().id, "bank").ok());
    CHECK_EQ(val(prop->access_level(bob, "apt.1")), std::string("owner"));
    CHECK_EQ(val(prop->access_level(carol, "apt.1")), std::string("none")); // co-ownership ended with the sale
    CHECK_EQ(w.balance(alice), 210'000'00);
    // Sale back to the market refunds resale_percent.
    CHECK(prop->sell_to_market(w.actor, bob, "apt.1").ok());
    CHECK_EQ(val(prop->get("apt.1")).state, std::string("available"));
    CHECK_EQ(w.balance(bob), 40'000'00 + 60'000'00);
    CHECK_EQ(why(prop->sell_to_market(w.actor, bob, "apt.1").error()), std::string("not-owner"));
    CHECK(w.count("gameplay.property.purchased") >= 2u);
}

MSIX_TEST(rentals_extend_and_expire) {
    World w;
    auto* prop = w.s->property();
    CHECK(prop->define(apartment("apt.2")).ok());
    const auto t = w.character(w.account("tina"), "Tina Turner");
    const auto u = w.character(w.account("uma"), "Uma Long");
    CHECK(w.s->economy()->grant(w.actor, {"character", t}, "USD", "bank", 5'000'00, "x").ok());
    CHECK(prop->rent(w.actor, t, "apt.2", 2, "bank").ok());
    const auto week = 7LL * 24 * 3600 * 1000;
    CHECK_EQ(val(prop->get("apt.2")).paid_until, w.now + 2 * week);
    CHECK_EQ(val(prop->get("apt.2")).state, std::string("rented"));
    CHECK_EQ(val(prop->access_level(t, "apt.2")), std::string("tenant"));
    CHECK_EQ(why(prop->rent(w.actor, u, "apt.2", 1, "bank").error()), std::string("unavailable"));
    CHECK_EQ(why(prop->purchase(w.actor, u, "apt.2", "bank").error()), std::string("unavailable"));
    CHECK(prop->rent(w.actor, t, "apt.2", 1, "bank").ok()); // extends
    CHECK_EQ(val(prop->get("apt.2")).paid_until, w.now + 3 * week);
    CHECK(prop->grant_access(t, "apt.2", u, "guest").ok());
    CHECK_EQ(w.balance(t), 2'000'00);
    CHECK(!prop->rent(w.actor, t, "apt.2", 0, "bank").ok());
    w.now += 3 * week + 1;
    auto expired = prop->expire_rentals();
    CHECK_EQ(expired.value().size(), 1u);
    CHECK_EQ(val(prop->access_level(t, "apt.2")), std::string("none"));
    CHECK_EQ(val(prop->access_level(u, "apt.2")), std::string("none")); // the tenant's grants ended too
    CHECK_EQ(val(prop->get("apt.2")).state, std::string("available"));
}

// ---- scripting ---------------------------------------------------------------------------------

MSIX_TEST(lua_resources_use_the_services_with_permissions) {
    World w;
    SyntheticIdentityProvider idp(true);
    TempDir res;
    res.write("demo.bank/resource.toml",
              "[resource]\nid = \"demo.bank\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\n"
              "permissions = [\"accounts.resolve\", \"characters.read\", \"characters.manage\", \"characters.data\", \"economy.read\", "
              "\"economy.transfer\", \"economy.admin\", \"gameplay.define\", \"shops.buy\", \"inventory.read\"]\n");
    res.write("demo.bank/main.lua", R"(
local acc = msix.accounts.authenticate({credential = "synthetic:alice"})
local c = msix.characters.create({account_id = acc.account_id, name = "Alice Smith",
  appearance = {schema = 1, archetype = "female", hair = {style = 2, color = 3}}})
msix.characters.data.set({character_id = c.character_id, key = "visits", value = 1})
msix.economy.grant({character_id = c.character_id, currency = "USD", amount = 5000, reason = "welcome"})
local r = msix.economy.transfer({from_character = c.character_id, from_kind = "bank", to_owner = {kind = "system", id = "fees"},
  currency = "USD", amount = 1200, reason = "fee", request_key = "fee-1"})
msix.test.record({character = c.character_id, balance = r.from_balance})
local ok, err = pcall(msix.economy.transfer, {from_character = c.character_id, from_kind = "bank", to_owner = {kind = "system", id = "fees"},
  currency = "USD", amount = 999999, reason = "too much"})
msix.test.record(tostring(err))
ok, err = pcall(msix.characters.create, {account_id = acc.account_id, name = "x", appearance = {}})
msix.test.record(tostring(err))
ok, err = pcall(msix.economy.balance, "not a table")
msix.test.record(tostring(err))
msix.on("gameplay.economy.transaction", function(p) msix.test.record("event:" .. p.kind) end)
ok, err = pcall(msix.emit, "gameplay.economy.transaction", {kind = "forged"})
msix.test.record(tostring(err))
)");
    res.write("demo.other/resource.toml",
              "[resource]\nid = \"demo.other\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\npermissions = [\"characters.data\"]\n");
    res.write("demo.other/main.lua", R"(
msix.on("probe", function(p)
  msix.test.record(tostring(msix.characters.data.get({character_id = p.id, key = "visits"})))
  local ok, err = pcall(msix.economy.grant, {character_id = p.id, currency = "USD", amount = 1})
  msix.test.record(tostring(err))
end)
)");
    std::vector<Value> records;
    script::ManagerConfig mc;
    mc.resources_directory = res.path();
    mc.grants["demo.bank"] = {"accounts.resolve", "characters.read", "characters.manage", "characters.data", "economy.read",
                              "economy.transfer", "economy.admin", "gameplay.define", "shops.buy", "inventory.read"};
    mc.grants["demo.other"] = {"characters.data"};
    auto rm = script::ResourceManager::create(mc).value();
    CHECK(rm->register_function("test.record", "", [&](const script::NativeCall&, const Value::Array& a) -> Result<Value> {
        records.push_back(a.empty() ? Value() : a[0]);
        return Value(true);
    }).ok());
    CHECK(bind_gameplay(*rm, *w.s, {&idp}).ok());
    rm->discover();
    auto st = rm->start_all();
    if (!st) std::printf("start: %s\n", st.message().c_str());
    CHECK(st.ok());
    CHECK(records.size() >= 5u);
    const std::string character = records[0].find("character")->as_string();
    CHECK_EQ(records[0].find("balance")->as_int(), 3800);
    CHECK(records[1].as_string().find("insufficient-funds") != std::string::npos);
    CHECK(records[2].as_string().find("invalid") != std::string::npos);
    CHECK(records[3].as_string().find("table of named fields") != std::string::npos);
    CHECK(records[4].as_string().find("reserved") != std::string::npos); // scripts cannot forge gameplay events
    // Another resource sees neither the first one's data namespace nor its permissions.
    records.clear();
    rm->emit("probe", Value::map({{"id", character}}));
    CHECK_EQ(records[0].as_string(), std::string("nil"));
    CHECK(records[1].as_string().find("economy.admin") != std::string::npos);
    // Host-side changes reach scripts as gameplay.* events.
    records.clear();
    CHECK(w.s->economy()->grant(w.actor, {"character", character}, "USD", "bank", 100, "bonus").ok());
    CHECK_EQ(records.size(), 1u);
    CHECK_EQ(records[0].as_string(), std::string("event:grant"));
    // The ledger records the resource as the actor.
    const auto acct = w.s->economy()->account({"character", character}, "USD", "bank").value();
    bool by_resource = false;
    for (const auto& l : val(w.s->economy()->ledger(acct.id)))
        if (l.actor == "resource:demo.bank") by_resource = true;
    CHECK(by_resource);
    rm->stop_all();
}

MSIX_TEST(services_can_be_disabled) {
    TempDir dir;
    auto db = open_db(dir.path() / "min.db");
    ServicesConfig c;
    c.appearance = test_caps();
    auto s = GameplayServices::create(*db, c).value();
    CHECK(s->economy() == nullptr);
    CHECK(s->inventory() == nullptr);
    CHECK(s->property() == nullptr);
    CHECK_EQ(val(db->schema_version("gameplay.economy")), 0); // no tables for disabled services
    ServicesConfig bad = c;
    bad.shops = true;
    CHECK(!GameplayServices::create(*db, bad).ok());
    bad = c;
    bad.property = true;
    CHECK(!GameplayServices::create(*db, bad).ok());
    // Natives of disabled services are not registered.
    script::ManagerConfig mc;
    auto rm = script::ResourceManager::create(mc).value();
    CHECK(bind_gameplay(*rm, *s).ok());
    CHECK(rm->register_function("economy.balance", "", [](const script::NativeCall&, const Value::Array&) -> Result<Value> { return Value(); }).ok());
}

MSIX_TEST(state_survives_a_restart_of_the_process) {
    TempDir dir;
    std::string character, account;
    {
        auto db = open_db(dir.path() / "persist.db");
        ServicesConfig c;
        c.appearance = test_caps();
        c.economy = EconomyConfig{{{"USD", "Dollar", 1'000'000'00, 500'000'00}}, 0, ""};
        auto s = GameplayServices::create(*db, c).value();
        account = s->accounts().resolve({"synthetic", "zoe", "Zoe"}).value().id;
        character = s->characters().create(account, "Zoe Quinn", basic_appearance()).value().id;
        CHECK(s->economy()->grant({"t"}, {"character", character}, "USD", "bank", 4242, "x").ok());
    }
    auto db = open_db(dir.path() / "persist.db");
    ServicesConfig c;
    c.appearance = test_caps();
    c.economy = EconomyConfig{{{"USD", "Dollar", 1'000'000'00, 500'000'00}}, 0, ""};
    auto s = GameplayServices::create(*db, c).value();
    CHECK_EQ(val(s->accounts().resolve({"synthetic", "zoe", "Zoe"})).id, account);
    const auto list = s->characters().list(account).value();
    CHECK_EQ(list.size(), 1u);
    CHECK_EQ(list[0].name, std::string("Zoe Quinn"));
    CHECK_EQ(list[0].appearance.find("hair")->find("style")->as_int(), 4);
    CHECK_EQ(val(s->economy()->account({"character", character}, "USD", "bank")).balance, 4242);
}

MSIX_TEST(starting_cash_is_granted_when_a_character_is_created) {
    World w([](ServicesConfig& c) { c.economy->default_starting_cash = 25'00; });
    const auto c = w.character(w.account("newbie"), "New Player");
    // Spendable at once, without anything reading the balance first.
    CHECK(w.s->shops()->define({"kiosk", "Kiosk", "USD", {"system", "shops"}, {{"water", 5'00, -1}}}).ok());
    CHECK(w.s->shops()->purchase(w.actor, c, "kiosk", "water", 1, "cash").ok());
    CHECK_EQ(w.balance(c, "cash"), 20'00);
    // A failed creation (name taken) grants nothing.
    const auto other = w.account("other");
    CHECK(!w.s->characters().create(other, "New Player", basic_appearance()).ok());
    CHECK(w.s->economy()->accounts({"character", "nobody"}).value().empty());
}

// ---- documentation ------------------------------------------------------------------------------

namespace {
/// The ```lua blocks of a document that start with "-- example:".
std::vector<std::pair<std::string, std::string>> lua_examples(const fs::path& doc) {
    std::ifstream in(doc, std::ios::binary);
    std::vector<std::pair<std::string, std::string>> out;
    std::string line, code, name;
    bool inside = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!inside && line == "```lua") {
            inside = true;
            code.clear();
            name.clear();
            continue;
        }
        if (inside && line == "```") {
            inside = false;
            if (!name.empty()) out.emplace_back(name, code);
            continue;
        }
        if (inside) {
            if (code.empty() && line.starts_with("-- example: ")) name = line.substr(12);
            code += line + "\n";
        }
    }
    return out;
}
} // namespace

MSIX_TEST(documentation_examples_run) {
    const auto examples = lua_examples(fs::path(MSIX_SOURCE_DIR) / "docs" / "gameplay" / "SCRIPTING_API.md");
    CHECK(examples.size() >= 8u);
    for (const auto& [name, code] : examples) {
        World w;
        const auto account = w.account("doc");
        const auto me = w.character(account, "Doc Example");
        const auto other = w.character(w.account("doc2"), "Other Example");
        for (const auto& c : {me, other}) {
            CHECK(w.s->economy()->grant(w.actor, {"character", c}, "USD", "bank", 1'000'00, "doc").ok());
            CHECK(w.s->economy()->grant(w.actor, {"character", c}, "USD", "cash", 100'00, "doc").ok());
        }
        CHECK(w.s->shops()->define({"store.general", "General", "USD", {"system", "shops"}, {{"water", 1'50, -1}}}).ok());
        auto apt = PropertyDefinition{};
        apt.id = "apt.doc.1";
        apt.kind = "apartment";
        apt.name = "Doc apartment";
        apt.currency = "USD";
        apt.price = 500'00;
        apt.interior_id = "interior.doc";
        apt.storage_slots = 5;
        CHECK(w.s->property()->define(apt).ok());

        TempDir res;
        res.write("doc.example/resource.toml", "[resource]\nid = \"doc.example\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\n"
                                               "permissions = [\"characters.read\", \"characters.manage\", \"characters.data\", \"economy.read\", "
                                               "\"economy.transfer\", \"economy.admin\", \"inventory.read\", \"inventory.manage\", \"inventory.admin\", \"shops.buy\", "
                                               "\"property.read\", \"property.manage\", \"gameplay.define\", \"sessions.read\", \"sessions.manage\", "
                                               "\"characters.lookup\"]\n");
        res.write("doc.example/main.lua",
                  "local account, me, other, session = msix.config.account, msix.config.me, msix.config.other, msix.config.session\n" + code);
        script::ManagerConfig mc;
        mc.resources_directory = res.path();
        mc.grant_to_all = {"characters.read", "characters.manage", "characters.data", "economy.read", "economy.transfer", "economy.admin",
                           "inventory.read", "inventory.manage", "inventory.admin", "shops.buy", "property.read", "property.manage", "gameplay.define",
                           "sessions.read", "sessions.manage", "characters.lookup"};
        // "sessions..." examples run with a coordinator, in a session of `account` playing `me`.
        SyntheticIdentityProvider idp(true);
        std::unique_ptr<SessionCoordinator> coordinator;
        if (name.starts_with("sessions")) {
            coordinator = SessionCoordinator::create(*w.s, idp).value();
            CHECK(coordinator->connect("s-doc", "synthetic:doc").ok());
            CHECK(coordinator->select_character("s-doc", me).ok());
        }
        mc.config_overrides["doc.example"] = Value::map({{"account", account}, {"me", me}, {"other", other}, {"session", "s-doc"}});
        auto rm = script::ResourceManager::create(mc).value();
        CHECK(bind_gameplay(*rm, *w.s, {nullptr, coordinator.get()}).ok());
        rm->discover();
        const Status st = rm->start("doc.example");
        if (!st) std::printf("  example '%s' failed: %s\n", name.c_str(), st.message().c_str());
        CHECK(st.ok());
        rm->stop_all();
    }
}

MSIX_TEST(documentation_index_matches_the_registered_functions) {
    // Every function in docs/gameplay/index.json exists for a resource holding all permissions,
    // and every msix.<gameplay domain>.* function the resource can see is in the index.
    std::ifstream in(fs::path(MSIX_SOURCE_DIR) / "docs" / "gameplay" / "index.json", std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::string> names;
    for (std::size_t p = 0; (p = text.find("\"name\": \"msix.", p)) != std::string::npos;) {
        p += 9;
        names.push_back(text.substr(p, text.find('"', p) - p));
    }
    CHECK(names.size() >= 60u);
    std::string lua = "local listed = {}\n";
    for (const auto& n : names) lua += "assert(type(" + n + ") == 'function', '" + n + " missing'); listed['" + n + "'] = true\n";
    lua += "local function walk(prefix, t)\n"
           "  for k, v in pairs(t) do\n"
           "    local name = prefix .. '.' .. k\n"
           "    if type(v) == 'table' then walk(name, v)\n"
           "    elseif type(v) == 'function' then assert(listed[name], name .. ' is not in index.json') end\n"
           "  end\n"
           "end\n"
           "for _, d in ipairs({'accounts', 'characters', 'economy', 'inventory', 'shops', 'property', 'session'}) do walk('msix.' .. d, msix[d]) end\n";
    World w;
    SyntheticIdentityProvider idp(true);
    TempDir res;
    const std::string perms = "\"accounts.resolve\", \"characters.read\", \"characters.manage\", \"characters.data\", \"economy.read\", "
                              "\"economy.transfer\", \"economy.admin\", \"inventory.read\", \"inventory.manage\", \"inventory.admin\", \"shops.buy\", "
                              "\"property.read\", \"property.manage\", \"gameplay.define\"";
    res.write("doc.index/resource.toml", "[resource]\nid = \"doc.index\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\npermissions = [" + perms + "]\n");
    res.write("doc.index/main.lua", lua);
    script::ManagerConfig mc;
    mc.resources_directory = res.path();
    mc.grant_to_all = {"accounts.resolve", "characters.read", "characters.manage", "characters.data", "economy.read", "economy.transfer",
                       "economy.admin", "inventory.read", "inventory.manage", "inventory.admin", "shops.buy", "property.read", "property.manage", "gameplay.define"};
    auto rm = script::ResourceManager::create(mc).value();
    auto coordinator = SessionCoordinator::create(*w.s, idp).value();
    CHECK(bind_gameplay(*rm, *w.s, {&idp, coordinator.get()}).ok());
    rm->discover();
    const Status st = rm->start("doc.index");
    if (!st) std::printf("  %s\n", st.message().c_str());
    CHECK(st.ok());
    rm->stop_all();
}

// ---- audit regressions (A006) ---------------------------------------------------------------------

namespace {
/// Starts one Lua resource with the given permissions (all granted) against w's services.
Status run_lua(World& w, const std::vector<std::string>& permissions, const std::string& code) {
    TempDir res;
    std::string list;
    for (const auto& p : permissions) list += (list.empty() ? "\"" : ", \"") + p + "\"";
    res.write("audit.case/resource.toml", "[resource]\nid = \"audit.case\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\npermissions = [" + list + "]\n");
    res.write("audit.case/main.lua", code);
    script::ManagerConfig mc;
    mc.resources_directory = res.path();
    mc.grant_to_all = permissions;
    auto rm = script::ResourceManager::create(mc).value();
    if (Status st = bind_gameplay(*rm, *w.s); !st) return st;
    rm->discover();
    Status st = rm->start("audit.case");
    if (!st) std::printf("  lua: %s\n", st.message().c_str());
    rm->stop_all();
    return st;
}
} // namespace

MSIX_TEST(redefining_a_property_cannot_create_money) {
    World w;
    auto* prop = w.s->property();
    auto def = apartment("apt.r");
    def.price = 100'00;
    def.resale_percent = 50;
    CHECK(prop->define(def).ok());
    const auto o = w.character(w.account("owner"), "Olga Owner");
    CHECK(w.s->economy()->grant(w.actor, {"character", o}, "USD", "bank", 100'00, "x").ok());
    CHECK(prop->purchase(w.actor, o, "apt.r", "bank").ok());
    CHECK_EQ(w.balance(o), 0);
    // Raising the price and resale share after the purchase pays nothing extra.
    def.price = 400'000'00;
    def.resale_percent = 100;
    CHECK(prop->define(def).ok());
    CHECK(prop->sell_to_market(w.actor, o, "apt.r").ok());
    CHECK_EQ(w.balance(o), 100'00); // at most what was paid
    // Lowering the price lowers the refund (never above the current price).
    CHECK(w.s->economy()->grant(w.actor, {"character", o}, "USD", "bank", 400'000'00, "x").ok());
    CHECK(prop->purchase(w.actor, o, "apt.r", "bank").ok());
    def.price = 10'00;
    CHECK(prop->define(def).ok());
    CHECK(prop->sell_to_market(w.actor, o, "apt.r").ok());
    CHECK_EQ(w.balance(o), 100'00 + 10'00);
    // The currency of an owned property cannot change.
    CHECK(w.s->economy()->define_currency({"EUR", "Euro", 1'000'000'00, 500'000'00}).ok());
    def.price = 10'00;
    CHECK(prop->purchase(w.actor, o, "apt.r", "bank").ok());
    def.currency = "EUR";
    CHECK_EQ(why(prop->define(def)), std::string("unavailable"));
}

MSIX_TEST(access_grants_do_not_survive_a_change_of_holder) {
    World w;
    auto* prop = w.s->property();
    auto* inv = w.s->inventory();
    CHECK(prop->define(apartment("apt.g")).ok());
    const auto t = w.character(w.account("t"), "Tess Tenant");
    const auto m = w.character(w.account("m"), "Mona Manager");
    const auto r = w.character(w.account("r"), "Rick Resident");
    const auto n = w.character(w.account("n"), "Nina Next");
    for (const auto& c : {t, n}) CHECK(w.s->economy()->grant(w.actor, {"character", c}, "USD", "bank", 300'000'00, "x").ok());
    const auto week = 7LL * 24 * 3600 * 1000;
    // Path A: the tenant's grants end when the rental lapses, even before expire_rentals runs.
    CHECK(prop->rent(w.actor, t, "apt.g", 1, "bank").ok());
    CHECK(prop->grant_access(t, "apt.g", r, "resident").ok());
    CHECK_EQ(val(prop->access_level(r, "apt.g")), std::string("resident"));
    w.now += week + 1;
    CHECK_EQ(val(prop->access_level(r, "apt.g")), std::string("none"));
    // ... and stay ended when the tenant rents again or someone else rents.
    CHECK(prop->rent(w.actor, n, "apt.g", 1, "bank").ok());
    CHECK_EQ(val(prop->access_level(r, "apt.g")), std::string("none"));
    const auto storage = val(prop->storage("apt.g"));
    CHECK(inv->add(w.actor, storage.id, "water", 2).ok());
    const auto stash = val(inv->items(storage.id));
    const auto r_main = val(inv->container({"character", r}, "main"));
    CHECK_EQ(why(inv->move(w.actor, r, stash[0].id, r_main.id, 1).error()), std::string("not-owner"));
    // Path B: grants made by a manager end with the rental that made the manager.
    CHECK(prop->grant_access(n, "apt.g", m, "manager").ok());
    CHECK(prop->grant_access(m, "apt.g", r, "resident").ok());
    CHECK_EQ(val(prop->access_level(r, "apt.g")), std::string("resident"));
    CHECK(prop->end_rental(n, "apt.g").ok());
    CHECK_EQ(val(prop->access_level(m, "apt.g")), std::string("none"));
    CHECK_EQ(val(prop->access_level(r, "apt.g")), std::string("none"));
    // A purchase starts with no grants.
    CHECK(prop->rent(w.actor, t, "apt.g", 1, "bank").ok());
    CHECK(prop->grant_access(t, "apt.g", r, "guest").ok());
    w.now += week + 1; // lapsed, never ended or expired explicitly
    CHECK(prop->purchase(w.actor, n, "apt.g", "bank").ok());
    CHECK_EQ(val(prop->access_level(r, "apt.g")), std::string("none"));
    // Co-owners: removing one removes the chain of grants it started.
    CHECK(prop->add_co_owner(n, "apt.g", t).ok());
    CHECK(prop->grant_access(t, "apt.g", m, "manager").ok());
    CHECK(prop->grant_access(m, "apt.g", r, "guest").ok());
    CHECK(prop->grant_access(m, "apt.g", r, "resident").ok()); // a manager may change a guest's grant
    CHECK(prop->remove_co_owner(n, "apt.g", t).ok());
    CHECK_EQ(val(prop->access_level(m, "apt.g")), std::string("none"));
    CHECK_EQ(val(prop->access_level(r, "apt.g")), std::string("none"));
    // A manager cannot overwrite (demote) another manager's grant.
    CHECK(prop->grant_access(n, "apt.g", m, "manager").ok());
    CHECK(prop->grant_access(n, "apt.g", t, "manager").ok());
    CHECK_EQ(why(prop->grant_access(m, "apt.g", t, "guest")), std::string("not-owner"));
    CHECK_EQ(val(prop->access_level(t, "apt.g")), std::string("manager"));
    // Revoking a manager revokes the grants it made.
    CHECK(prop->grant_access(m, "apt.g", r, "resident").ok());
    CHECK(prop->revoke_access(n, "apt.g", m).ok());
    CHECK_EQ(val(prop->access_level(r, "apt.g")), std::string("none"));
    // A retired owner has no access.
    CHECK(w.s->characters().retire(w.account("n"), n).ok());
    CHECK_EQ(val(prop->access_level(n, "apt.g")), std::string("none"));
}

MSIX_TEST(request_keys_are_bound_to_their_parameters) {
    World w;
    auto* eco = w.s->economy();
    const auto a = w.character(w.account("a"), "Anna Alpha");
    const auto b = w.character(w.account("b"), "Bert Beta");
    for (const auto& c : {a, b}) CHECK(eco->grant(w.actor, {"character", c}, "USD", "bank", 1'000'00, "x").ok());
    CHECK(!eco->transfer_from_character(w.actor, a, "bank", {"character", b}, "bank", "USD", 100'00, "pay", "k1").value().replayed);
    CHECK(eco->transfer_from_character(w.actor, a, "bank", {"character", b}, "bank", "USD", 100'00, "pay", "k1").value().replayed);
    // Same key, other amount or other payer: refused, nothing moves, no foreign result returned.
    CHECK_EQ(why(eco->transfer_from_character(w.actor, a, "bank", {"character", b}, "bank", "USD", 200'00, "pay", "k1").error()),
             std::string("request-reused"));
    CHECK_EQ(why(eco->transfer_from_character(w.actor, b, "bank", {"character", a}, "bank", "USD", 100'00, "pay", "k1").error()),
             std::string("request-reused"));
    CHECK_EQ(w.balance(a), 900'00);
    CHECK_EQ(w.balance(b), 1'100'00);
    // Shops and inventory too.
    CHECK(w.s->shops()->define({"kiosk", "Kiosk", "USD", {"system", "shops"}, {{"water", 1'00, -1}}}).ok());
    CHECK(w.s->shops()->purchase(w.actor, a, "kiosk", "water", 1, "bank", "s1").ok());
    CHECK_EQ(why(w.s->shops()->purchase(w.actor, a, "kiosk", "water", 2, "bank", "s1").error()), std::string("request-reused"));
}

MSIX_TEST(scripts_get_errors_for_bad_optional_arguments_and_deep_data) {
    World w;
    const auto c = w.character(w.account("lua"), "Lua Tester");
    const auto other = w.character(w.account("other"), "Other Person");
    CHECK(w.s->economy()->grant(w.actor, {"character", c}, "USD", "bank", 1'000'00, "x").ok());
    CHECK(w.s->property()->define(apartment("apt.l")).ok());
    CHECK(w.s->economy()->grant(w.actor, {"character", c}, "USD", "bank", 200'000'00, "x").ok());
    CHECK(w.s->property()->purchase(w.actor, c, "apt.l", "bank").ok());
    const std::string code = "local me, other = '" + c + "', '" + other + R"('
local function code_of(ok, err) assert(not ok, 'expected an error'); return tostring(err):match('^([%a-]+):') end
-- A request_key of the wrong type is an error, not a call without idempotency.
assert(code_of(pcall(msix.economy.transfer, {from_character = me, from_kind = 'bank', to_character = other,
  currency = 'USD', amount = 100, request_key = 5})) == 'invalid')
-- A fractional expiry is an error, not "never expires".
assert(code_of(pcall(msix.property.grant_access, {character_id = me, property_id = 'apt.l', target_id = other,
  level = 'guest', expires_at = 1.5})) == 'invalid')
assert(code_of(pcall(msix.economy.balance, {character_id = me, currency = 'USD', kind = 7})) == 'invalid')
-- Data nested deeper than can be read back is refused when written.
local deep = {}
local t = deep
for i = 1, 20 do t.x = {}; t = t.x end
assert(code_of(pcall(msix.characters.data.set, {character_id = me, key = 'deep', value = deep})) == 'invalid')
assert(code_of(pcall(msix.characters.set_metadata, {character_id = me, metadata = deep})) == 'invalid')
assert(#msix.characters.list({account_id = msix.characters.get({character_id = me}).account_id}) == 1)
-- Reading a balance creates nothing.
local before = #msix.economy.accounts({character_id = other})
local b = msix.economy.balance({character_id = other, currency = 'USD', kind = 'cash'})
assert(b.balance == 0 and b.account_id == '')
assert(#msix.economy.accounts({character_id = other}) == before)
-- Creating items needs inventory.admin.
assert(not pcall(msix.inventory.add, {character_id = me, def_id = 'water', quantity = 1}))
)";
    CHECK(run_lua(w, {"economy.read", "economy.transfer", "property.manage", "characters.read", "characters.manage", "characters.data",
                      "inventory.manage"},
                  code)
              .ok());
}

MSIX_TEST(offers_are_bounded) {
    World w;
    auto* prop = w.s->property();
    CHECK(prop->define(apartment("apt.o")).ok());
    const auto s = w.character(w.account("s"), "Sam Seller");
    CHECK(w.s->economy()->grant(w.actor, {"character", s}, "USD", "bank", 200'000'00, "x").ok());
    CHECK(prop->purchase(w.actor, s, "apt.o", "bank").ok());
    std::vector<std::string> buyers;
    for (int i = 0; i < 17; ++i) buyers.push_back(w.character(w.account("b" + std::to_string(i)), std::string("Buyer ") + char('A' + i)));
    for (int i = 0; i < 16; ++i) CHECK(prop->offer_sale(s, "apt.o", buyers[i], 10, 3600).ok());
    CHECK_EQ(why(prop->offer_sale(s, "apt.o", buyers[16], 10, 3600).error()), std::string("capacity"));
    w.now += 3601'000; // expired offers are cleared, making room
    CHECK(prop->offer_sale(s, "apt.o", buyers[16], 10, 3600).ok());
}

MSIX_TEST(a_timed_out_operation_stops_at_its_next_statement) {
    TempDir dir;
    data::DatabaseOptions o;
    o.request_timeout = 200ms;
    auto db = open_db(dir.path() / "t.db", o);
    CHECK(db->migrate("t", {{1, "t", {"CREATE TABLE t (i INTEGER)"}}}).ok());
    const auto start = std::chrono::steady_clock::now();
    const Status st = db->run_write([](data::Transaction& tx) -> Status {
        for (int i = 0; i < 200; ++i) { // ~4 s of work if nothing stopped it
            if (auto r = tx.execute("INSERT INTO t (i) VALUES (?)", {i}); !r) return r.error();
            std::this_thread::sleep_for(20ms);
        }
        return {};
    });
    const auto took = std::chrono::steady_clock::now() - start;
    CHECK_EQ(st.code(), msix::script::ErrorCode::LimitExceeded);
    CHECK(took < 1500ms);
    CHECK_EQ(db->read<std::int64_t>([](data::Transaction& tx) -> Result<std::int64_t> {
        auto r = tx.query_one("SELECT COUNT(*) FROM t");
        if (!r) return r.error();
        return r.value()->integer(0);
    }).value(), 0); // rolled back
}

MSIX_TEST(server_admin_commands) {
    World w;
    TempDir backups;
    msix::gameplay::ServerCommandOptions opts;
    opts.backup_directory = backups.path() / "b";
    auto cmds = server_commands(*w.s, opts);
    CHECK_EQ(cmds.size(), 4u);
    std::map<std::string, msix::server::CommandHandler> by_name;
    for (auto& [spec, handler] : cmds) {
        CHECK(msix::server::validate_command_spec(spec).ok());
        by_name[spec.name] = handler;
    }
    const msix::server::Invoker admin{"local:admin", msix::server::InvocationSource::Console, {}};
    auto args = [](std::initializer_list<std::pair<const char*, msix::server::CommandArgs::Item>> items) {
        msix::server::CommandArgs a;
        for (const auto& [k, v] : items) a.set(k, v);
        return a;
    };
    const auto c = w.character(w.account("adm"), "Admin Target");
    auto status = by_name["gameplay status"](admin, {});
    CHECK(status.ok());
    CHECK(status.message.find("gameplay.economy=") != std::string::npos);
    auto granted = by_name["gameplay grant"](admin, args({{"character_id", {c}}, {"currency", {"USD"}}, {"amount", {"", 250'00}}}));
    if (!granted.ok()) std::printf("  grant: %s\n", granted.message.c_str());
    CHECK(granted.ok());
    CHECK_EQ(w.balance(c), 250'00);
    CHECK(by_name["gameplay balance"](admin, args({{"character_id", {c}}, {"currency", {"USD"}}})).message.find("bank 25000") != std::string::npos);
    CHECK(!by_name["gameplay grant"](admin, args({{"character_id", {"nobody"}}, {"currency", {"USD"}}, {"amount", {"", 1}}})).ok());
    // Backups go only into the backup folder, under a plain file name.
    CHECK(!by_name["gameplay backup"](admin, args({{"file", {"../escape.db"}}})).ok());
    CHECK(!by_name["gameplay backup"](admin, args({{"file", {"..\\escape.db"}}})).ok());
    CHECK(by_name["gameplay backup"](admin, args({{"file", {"nightly-1.db"}}})).ok());
    CHECK(fs::exists(opts.backup_directory / "nightly-1.db"));
    CHECK(!by_name["gameplay backup"](admin, args({{"file", {"nightly-1.db"}}})).ok()); // never overwrites
    // The ledger names the administrator.
    const auto acc = val(w.s->economy()->account({"character", c}, "USD", "bank"));
    const auto lines = val(w.s->economy()->ledger(acc.id, 10));
    CHECK_EQ(lines[0].actor, std::string("admin:local:admin"));
}

// ---- A007: player sessions ------------------------------------------------------------------------

namespace {
struct FakeHost : ISessionHost {
    std::vector<std::pair<std::string, std::string>> dropped;
    void disconnect(std::string_view id, std::string_view why) override { dropped.emplace_back(std::string(id), std::string(why)); }
};
struct FakeAdmission : IAdmissionPolicy {
    std::set<std::string> banned;
    Decision admit(const AuthenticatedIdentity& who, std::string_view, std::string_view) override {
        if (banned.count(who.id())) return {false, "you are banned"};
        return {true, {}};
    }
};
/// World plus a session coordinator with synthetic identities.
struct SessionWorld : World {
    SyntheticIdentityProvider idp{true};
    FakeHost host;
    FakeAdmission admission;
    std::unique_ptr<SessionCoordinator> c;
    std::vector<std::string> errors;
    explicit SessionWorld(SessionConfig cfg = {}, std::function<void(ServicesConfig&)> tweak = {})
        : World([&](ServicesConfig& sc) {
              sc.economy->default_starting_cash = 100'00;
              if (tweak) tweak(sc);
          }) {
        restart(cfg);
    }
    void restart(SessionConfig cfg) {
        c.reset();
        auto made = SessionCoordinator::create(*s, idp, cfg, &admission, &host);
        if (!made) std::printf("coordinator: %s\n", made.error().message().c_str());
        CHECK(made.ok());
        c = std::move(made).value();
        c->set_event_sink([this](std::string_view e, const Value& p) {
            std::lock_guard lock(events_mutex);
            events.emplace_back(std::string(e), p);
        });
        c->set_error_sink([this](std::string_view what) { errors.emplace_back(what); });
    }
    std::string login(const std::string& conn, const std::string& who) {
        auto r = c->connect(conn, "synthetic:" + who, "127.0.0.1");
        if (!r) std::printf("  connect %s: %s\n", who.c_str(), r.error().message().c_str());
        CHECK(r.ok());
        return r ? r.value().account_id : std::string();
    }
    std::string play(const std::string& conn, const std::string& name) {
        auto r = c->create_character(conn, name, basic_appearance());
        if (!r) std::printf("  create %s: %s\n", name.c_str(), r.error().message().c_str());
        CHECK(r.ok());
        return r ? r.value().character.id : std::string();
    }
    std::string last(std::string_view event, std::string_view field) {
        std::lock_guard lock(events_mutex);
        for (auto it = events.rbegin(); it != events.rend(); ++it)
            if (it->first == event)
                if (const Value* v = it->second.find(field)) return v->is_string() ? v->as_string() : v->to_string();
        return {};
    }
    SessionState state_of(std::string_view id) {
        auto i = c->session(id);
        CHECK(i.has_value());
        return i ? i->state : SessionState::Authenticated;
    }
    std::int64_t rows(std::string_view sql) {
        return db->read<std::int64_t>([&](data::Transaction& tx) -> Result<std::int64_t> {
                     auto r = tx.query_one(sql);
                     if (!r) return r.error();
                     return r.value()->integer(0);
                 })
            .value();
    }
};
SessionConfig fast_sessions() {
    SessionConfig cfg;
    cfg.reconnect_grace = 60'000ms;
    cfg.autosave_interval = 10'000ms;
    cfg.stale_after = 60'000ms;
    return cfg;
}
} // namespace

MSIX_TEST(session_lifecycle_select_switch_and_graceful_disconnect) {
    SessionWorld w(fast_sessions());
    const auto acc = w.login("conn-1", "alice");
    CHECK_EQ(w.state_of("conn-1"), SessionState::Authenticated);
    CHECK_EQ(w.last("session.authenticated", "characters"), std::string("0"));
    CHECK_EQ(why(w.c->active_character("conn-1").error()), std::string("no-character"));
    const auto first = w.play("conn-1", "Alice Smith");
    CHECK_EQ(val(w.c->active_character("conn-1")), first);
    CHECK_EQ(w.last("session.character_activated", "character_id"), first);
    // The snapshot carries the starting cash and the (empty) inventory.
    const auto snap = val(w.c->select_character("conn-1", first));  // idempotent
    CHECK_EQ(snap.accounts.size(), 1u);
    CHECK_EQ(snap.accounts[0].balance, 100'00);
    // Play time accrues while active.
    w.now += 5'000;
    const auto second = w.play("conn-1", "Alice Other");  // creating a second one switches to it
    CHECK_EQ(w.last("session.character_deactivated", "reason"), std::string("switch"));
    CHECK_EQ(val(w.s->characters().get(first)).play_time_ms, 5'000);
    CHECK(!w.c->session_of_character(first));
    CHECK(w.c->session_of_character(second).has_value());
    CHECK(w.c->select_character("conn-1", first).ok());  // and back
    w.now += 2'000;
    CHECK(w.c->disconnect("conn-1", "quit", true).ok());
    CHECK(!w.c->session("conn-1"));
    CHECK_EQ(val(w.s->characters().get(first)).play_time_ms, 7'000);
    CHECK_EQ(w.last("session.closed", "reason"), std::string("quit"));
    CHECK_EQ(w.rows("SELECT COUNT(*) FROM gameplay_sessions"), 0);
    CHECK(!acc.empty());
}

MSIX_TEST(duplicate_logins_are_refused_or_replace_the_old_session) {
    SessionWorld w(fast_sessions());
    w.login("conn-1", "bob");
    w.play("conn-1", "Bob Jones");
    CHECK_EQ(why(w.c->connect("conn-2", "synthetic:bob").error()), std::string("duplicate"));
    CHECK_EQ(why(w.c->connect("conn-1", "synthetic:carl").error()), std::string("invalid"));  // connection id in use
    CHECK_EQ(w.c->sessions().size(), 1u);
    auto cfg = fast_sessions();
    cfg.duplicate_policy = SessionConfig::DuplicatePolicy::Replace;
    w.c->close_all("test");
    w.restart(cfg);
    w.login("conn-1", "bob");
    const auto c1 = val(w.s->characters().list(w.s->accounts().find("synthetic:bob").value()->id))[0].id;
    CHECK(w.c->select_character("conn-1", c1).ok());
    w.login("conn-2", "bob");  // takes over
    CHECK(!w.c->session("conn-1"));
    CHECK_EQ(w.state_of("conn-2"), SessionState::Authenticated);
    CHECK_EQ(w.host.dropped.size(), 1u);
    CHECK_EQ(w.host.dropped[0].first, std::string("conn-1"));
    CHECK(!w.c->session_of_character(c1));  // the old session released the character
    CHECK(w.c->select_character("conn-2", c1).ok());
}

MSIX_TEST(invalid_account_and_character_associations_are_refused) {
    SessionWorld w(fast_sessions());
    w.login("a", "anna");
    const auto annas = w.play("a", "Anna Field");
    w.login("b", "ben");
    CHECK_EQ(why(w.c->select_character("b", annas).error()), std::string("not-owner"));
    CHECK_EQ(why(w.c->select_character("b", "00000000-0000-0000-0000-000000000000").error()), std::string("not-found"));
    CHECK_EQ(why(w.c->select_character("nobody", annas).error()), std::string("no-session"));
    const auto bens = w.play("b", "Ben Hill");
    CHECK(w.c->deactivate("b").ok());
    CHECK(w.s->characters().retire(w.c->session("b")->account_id, bens).ok());
    CHECK_EQ(why(w.c->select_character("b", bens).error()), std::string("retired"));
    CHECK_EQ(w.state_of("b"), SessionState::Authenticated);
    // A character held by another live process (same server id, fresh heartbeat) is in use;
    // once that process's heartbeat is stale, the character can be claimed.
    const auto spare = w.play("b", "Ben Spare");
    CHECK(w.c->deactivate("b").ok());
    CHECK(w.db->run_write([&](data::Transaction& tx) -> Status {
        auto x = tx.execute("INSERT INTO gameplay_sessions (session_id, connection_id, server_id, account_id, character_id, state, connected_at, activated_at, heartbeat_at) "
                            "VALUES ('elsewhere', 'elsewhere', 'other-node', ?, ?, 'active', ?, ?, ?)",
                            {w.c->session("b")->account_id, spare, w.now.load(), w.now.load(), w.now.load()});
        return x ? Status{} : x.error();
    }).ok());
    CHECK_EQ(why(w.c->select_character("b", spare).error()), std::string("in-use"));
    w.now += 61'000;
    CHECK(w.c->select_character("b", spare).ok());
}

MSIX_TEST(unexpected_disconnects_suspend_and_resume_or_expire) {
    SessionWorld w(fast_sessions());
    w.login("c1", "cara");
    const auto ch = w.play("c1", "Cara Moon");
    w.now += 3'000;
    CHECK(w.c->disconnect("c1", "", false).ok());
    CHECK_EQ(w.state_of("c1"), SessionState::Suspended);
    CHECK_EQ(w.last("session.suspended", "character_id"), ch);
    CHECK(!w.c->session_of_character(ch));  // not active while suspended...
    CHECK(w.c->character_held(ch));         // ...but still reserved
    CHECK_EQ(val(w.s->characters().get(ch)).play_time_ms, 3'000);
    // Reconnecting within the grace resumes the same character under the new connection.
    w.now += 30'000;
    auto back = w.c->connect("c2", "synthetic:cara");
    CHECK(back.ok());
    CHECK(back.value().resumed);
    CHECK_EQ(back.value().state, SessionState::Active);
    CHECK_EQ(val(w.c->active_character("c2")), ch);
    CHECK(!w.c->session("c1"));
    CHECK_EQ(w.last("session.character_activated", "resumed"), std::string("true"));
    CHECK_EQ(val(w.s->characters().get(ch)).play_time_ms, 3'000);  // suspended time is not play time
    // Losing the connection again and not coming back: the grace expires.
    CHECK(w.c->disconnect("c2", "", false).ok());
    w.now += 61'000;
    w.c->update();
    CHECK(!w.c->session("c2"));
    CHECK_EQ(w.last("session.character_deactivated", "reason"), std::string("grace_expired"));
    CHECK_EQ(w.last("session.closed", "reason"), std::string("grace_expired"));
    CHECK(!w.c->character_held(ch));
    CHECK_EQ(w.rows("SELECT COUNT(*) FROM gameplay_sessions"), 0);
}

MSIX_TEST(sessions_are_recovered_after_a_server_restart) {
    SessionWorld w(fast_sessions());
    w.login("p1", "dora");
    const auto ch = w.play("p1", "Dora Lane");
    w.login("p2", "eli");  // no character: nothing to recover
    w.now += 4'000;
    w.c->save_all();
    // The process dies: no disconnect, no close.
    w.c.reset();
    w.s.reset();
    auto created = GameplayServices::create(*w.db, [&] {
        ServicesConfig sc;
        sc.characters.server_id = "test-server";
        sc.appearance = test_caps();
        sc.economy = EconomyConfig{{{"USD", "Dollar", 1'000'000'00, 500'000'00}}, 0, "USD"};
        sc.clock = [&w] { return w.now.load(); };
        return sc;
    }());
    CHECK(created.ok());
    w.s = std::move(created).value();
    w.now += 10'000;
    w.restart(fast_sessions());
    CHECK_EQ(w.c->stats().recovered, 1u);
    CHECK_EQ(w.c->sessions().size(), 1u);
    CHECK(w.c->character_held(ch));
    CHECK_EQ(val(w.s->characters().get(ch)).play_time_ms, 4'000);
    auto back = w.c->connect("p9", "synthetic:dora");
    CHECK(back.ok());
    CHECK(back.value().resumed);
    CHECK_EQ(val(w.c->active_character("p9")), ch);
    // eli had no character: a fresh session, nothing resumed.
    auto eli = w.c->connect("p10", "synthetic:eli");
    CHECK(eli.ok());
    CHECK(!eli.value().resumed);
}

MSIX_TEST(capacity_admission_and_autosave) {
    auto cfg = fast_sessions();
    cfg.max_sessions = 2;
    cfg.request_retention = 1h;
    SessionWorld w(cfg);
    w.admission.banned.insert("synthetic:mallory");
    CHECK_EQ(why(w.c->connect("m", "synthetic:mallory").error()), std::string("refused"));
    CHECK(!w.s->accounts().find("synthetic:mallory").value());  // refused before an account was made
    CHECK_EQ(why(w.c->connect("x", "not-a-credential").error()), std::string("unauthenticated"));
    w.login("f1", "fay");
    const auto ch = w.play("f1", "Fay Wong");
    w.login("g1", "gus");
    CHECK_EQ(why(w.c->connect("h1", "synthetic:hal").error()), std::string("full"));
    CHECK(w.c->disconnect("g1", "", false).ok());  // no character: closed, frees the slot
    w.login("h1", "hal");
    // Autosave: hooks, session.save, play time; a failing hook is reported, not fatal.
    int hooked = 0;
    w.c->add_save_hook([&](const SessionInfo& i) -> Status {
        ++hooked;
        return i.character_id == ch ? Status{ErrorCode::IoError, "position store offline"} : Status{};
    });
    CHECK(w.s->economy()->grant(w.actor, {"character", ch}, "USD", "bank", 1, "x", "old-key").ok());
    w.now += 2 * 3600 * 1000;  // past autosave and the retention
    w.c->update();
    CHECK_EQ(hooked, 1);
    CHECK_EQ(w.count("session.save"), 1u);
    CHECK(!w.errors.empty());
    CHECK(w.c->stats().purged_requests >= 1u);
    CHECK_EQ(w.rows("SELECT COUNT(*) FROM requests"), 0);
    CHECK_EQ(val(w.s->characters().get(ch)).play_time_ms, 2 * 3600 * 1000);
    // A failing hook does not block disconnection.
    CHECK(w.c->disconnect("f1", "bye", true).ok());
    CHECK(!w.c->character_held(ch));
}

MSIX_TEST(scripts_need_an_active_session_to_act_as_a_character) {
    SessionWorld w(fast_sessions());
    w.login("s1", "ivy");
    w.login("s2", "jon");
    const auto jon = w.play("s2", "Jon Snowe");
    const auto ivy_acc = w.c->session("s1")->account_id;
    const auto ivy = val(w.s->characters().create(ivy_acc, "Ivy Green", basic_appearance())).id;  // exists, not active
    TempDir res;
    res.write("play.flow/resource.toml",
              "[resource]\nid = \"play.flow\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\n"
              "permissions = [\"sessions.read\", \"sessions.manage\", \"economy.read\", \"economy.transfer\", \"characters.manage\", "
              "\"characters.lookup\"]\n");
    res.write("play.flow/main.lua", "local ivy, jon = '" + ivy + "', '" + jon + R"('
local function code_of(ok, err) assert(not ok, 'expected an error'); return tostring(err):match('^([%a-]+):') end
local activated = {}
msix.on('session.character_activated', function(e) activated[#activated + 1] = e.character_id end)
-- ivy is not playing: acting as her is refused, whatever the resource's permissions.
assert(code_of(pcall(msix.economy.transfer, {from_character = ivy, to_character = jon, currency = 'USD', amount = 1})) == 'no-session')
assert(code_of(pcall(msix.characters.select, {account_id = 'x', character_id = ivy})) == 'no-session')
assert(code_of(pcall(msix.session.character, {session = 's1'})) == 'no-character')
-- The character menu: the session's characters, then selection through the coordinator.
local mine = msix.session.characters({session = 's1'})
assert(#mine == 1 and mine[1].character_id == ivy)
local snap = msix.session.select_character({session = 's1', character_id = ivy})
assert(snap.character.name == 'Ivy Green' and snap.accounts[1].balance == 10000)
assert(msix.session.character({session = 's1'}) == ivy)
local r = msix.economy.transfer({from_character = ivy, from_kind = 'cash', to_character = jon, to_kind = 'cash', currency = 'USD', amount = 500})
assert(r.from_balance == 9500)
-- Selecting another account's character is refused.
assert(code_of(pcall(msix.session.select_character, {session = 's1', character_id = jon})) == 'not-owner')
local found = msix.characters.find({query = 'jo'})
assert(#found == 1 and found[1].name == 'Jon Snowe' and found[1].character_id == jon and found[1].appearance == nil)
assert(code_of(pcall(msix.characters.find, {query = 'j'})) == 'invalid')
-- Events cannot be forged.
assert(not pcall(msix.emit, 'session.character_activated', {}))
)");
    script::ManagerConfig mc;
    mc.resources_directory = res.path();
    mc.grant_to_all = {"sessions.read", "sessions.manage", "economy.read", "economy.transfer", "characters.manage", "characters.lookup"};
    auto rm = script::ResourceManager::create(mc).value();
    CHECK(bind_gameplay(*rm, *w.s, {nullptr, w.c.get()}).ok());
    rm->discover();
    const Status st = rm->start("play.flow");
    if (!st) std::printf("  lua: %s\n", st.message().c_str());
    CHECK(st.ok());
    CHECK_EQ(val(w.c->active_character("s1")), ivy);
    // A resource with gameplay.offline may act for characters that are not playing.
    CHECK(w.c->deactivate("s1").ok());
    TempDir res2;
    res2.write("admin.tool/resource.toml", "[resource]\nid = \"admin.tool\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\n"
                                           "permissions = [\"economy.transfer\", \"gameplay.offline\"]\n");
    res2.write("admin.tool/main.lua", "msix.economy.deposit({character_id = '" + ivy + "', currency = 'USD', amount = 100})\n");
    script::ManagerConfig mc2;
    mc2.resources_directory = res2.path();
    mc2.grant_to_all = {"economy.transfer", "gameplay.offline"};
    auto rm2 = script::ResourceManager::create(mc2).value();
    CHECK(bind_gameplay(*rm2, *w.s, {nullptr, w.c.get()}).ok());
    rm2->discover();
    CHECK(rm2->start("admin.tool").ok());
    rm2->stop_all();
    rm->stop_all();
    w.c->set_event_sink({});
}

MSIX_TEST(property_access_lists_follow_the_effective_grants) {
    World w;
    auto* prop = w.s->property();
    CHECK(prop->define(apartment("apt.list")).ok());
    const auto o = w.character(w.account("o"), "Oscar Owner");
    const auto m = w.character(w.account("m"), "Mia Manager");
    const auto g = w.character(w.account("g"), "Gil Guest");
    CHECK(w.s->economy()->grant(w.actor, {"character", o}, "USD", "bank", 200'000'00, "x").ok());
    CHECK(prop->purchase(w.actor, o, "apt.list", "bank").ok());
    CHECK(prop->grant_access(o, "apt.list", m, "manager").ok());
    CHECK(prop->grant_access(m, "apt.list", g, "guest", w.now + 60'000).ok());
    const auto list = val(prop->access_list(o, "apt.list"));
    CHECK_EQ(list.size(), 2u);
    CHECK_EQ(list[0].level, std::string("guest"));
    CHECK_EQ(list[0].name, std::string("Gil Guest"));
    CHECK_EQ(list[0].granted_by, m);
    CHECK_EQ(val(prop->access_list(m, "apt.list")).size(), 2u);  // managers see the list
    CHECK_EQ(why(prop->access_list(g, "apt.list").error()), std::string("not-owner"));
    w.now += 61'000;  // expired grants are not listed
    CHECK_EQ(val(prop->access_list(o, "apt.list")).size(), 1u);
    // Lookup by name: prefix, case-insensitive, wildcards are literal.
    CHECK_EQ(val(w.s->characters().find("mia")).size(), 1u);
    CHECK_EQ(val(w.s->characters().find("%a")).size(), 0u);
    CHECK_EQ(val(w.s->characters().find("o_")).size(), 0u);
    CHECK_EQ(val(w.s->characters().find("Oscar Owner")).size(), 1u);
}

MSIX_TEST(concurrent_duplicate_and_conflicting_requests) {
    World w;
    auto* eco = w.s->economy();
    auto* prop = w.s->property();
    CHECK(prop->define(apartment("apt.race")).ok());
    std::vector<std::string> buyers;
    for (int i = 0; i < 8; ++i) {
        buyers.push_back(w.character(w.account("r" + std::to_string(i)), std::string("Racer ") + char('A' + i)));
        CHECK(eco->grant(w.actor, {"character", buyers.back()}, "USD", "bank", 150'000'00, "x").ok());
    }
    // Eight buyers race for one apartment: exactly one wins, the others pay nothing.
    std::atomic<int> won{0}, lost{0};
    {
        std::vector<std::thread> ts;
        for (int i = 0; i < 8; ++i)
            ts.emplace_back([&, i] {
                auto r = prop->purchase(w.actor, buyers[i], "apt.race", "bank");
                (r ? won : lost)++;
            });
        for (auto& t : ts) t.join();
    }
    CHECK_EQ(won.load(), 1);
    CHECK_EQ(lost.load(), 7);
    std::int64_t total = 0;
    for (const auto& b : buyers) total += w.balance(b);
    CHECK_EQ(total, 8 * 150'000'00 - 100'000'00);
    // Sixteen threads drain one account with distinct keys: never negative, money conserved.
    const auto rich = buyers[1];
    const std::int64_t rich_start = w.balance(rich);
    const std::int64_t before = w.balance(rich) + w.balance(buyers[7]);
    std::atomic<int> paid{0};
    {
        std::vector<std::thread> ts;
        for (int i = 0; i < 16; ++i)
            ts.emplace_back([&, i] {
                for (int k = 0; k < 20; ++k)
                    if (eco->transfer_from_character(w.actor, rich, "bank", {"character", buyers[7]}, "bank", "USD", 10'000'00, "drain",
                                                     "drain-" + std::to_string(i) + "-" + std::to_string(k)))
                        ++paid;
            });
        for (auto& t : ts) t.join();
    }
    CHECK(w.balance(rich) >= 0);
    CHECK_EQ(w.balance(rich) + w.balance(buyers[7]), before);
    CHECK_EQ(static_cast<std::int64_t>(paid.load()) * 10'000'00, rich_start - w.balance(rich));
    // The same key with conflicting parameters from many threads: one executes, the rest
    // replay (same parameters) or are refused (other parameters).
    std::atomic<int> ran{0}, replayed{0}, reused{0};
    {
        std::vector<std::thread> ts;
        for (int i = 0; i < 12; ++i)
            ts.emplace_back([&, i] {
                const std::int64_t amount = (i % 2 == 0) ? 1'00 : 2'00;
                auto r = eco->transfer_from_character(w.actor, buyers[7], "bank", {"character", rich}, "bank", "USD", amount, "k", "shared-key");
                if (!r) {
                    if (why(r.error()) == "request-reused") ++reused;
                } else if (r.value().replayed) ++replayed;
                else ++ran;
            });
        for (auto& t : ts) t.join();
    }
    CHECK_EQ(ran.load(), 1);
    CHECK_EQ(replayed.load(), 5);
    CHECK_EQ(reused.load(), 6);
}

MSIX_TEST(many_sessions_with_a_failing_resource_and_clean_shutdown) {
    auto cfg = fast_sessions();
    cfg.max_sessions = 128;
    SessionWorld w(cfg);
    TempDir res;
    // One resource throws on every lifecycle event; another counts them. The broken one
    // must not stop the sessions or the other resource.
    res.write("broken.listener/resource.toml", "[resource]\nid = \"broken.listener\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\n");
    res.write("broken.listener/main.lua", "msix.on('session.character_activated', function() error('boom') end)\n");
    res.write("good.listener/resource.toml", "[resource]\nid = \"good.listener\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\n"
                                             "permissions = [\"sessions.read\", \"commands.register\"]\n");
    res.write("good.listener/main.lua", "local count = 0\nmsix.on('session.character_activated', function() count = count + 1 end)\n"
                                        "msix.commands.register('count', 'count', function() return count end)\n");
    script::ManagerConfig mc;
    mc.resources_directory = res.path();
    mc.grant_to_all = {"sessions.read", "commands.register"};
    auto rm = script::ResourceManager::create(mc).value();
    CHECK(bind_gameplay(*rm, *w.s, {nullptr, w.c.get()}).ok());
    rm->discover();
    CHECK(rm->start_all().ok());
    for (int i = 0; i < 100; ++i) {
        const std::string conn = "c" + std::to_string(i);
        w.login(conn, "player" + std::to_string(i));
        w.play(conn, "Player " + std::string(1, char('A' + i % 26)) + std::string(1, char('a' + i / 26)) + "x");
        if (i % 10 == 0) rm->update();
    }
    rm->update();
    CHECK_EQ(w.c->stats().active, 100u);
    auto count = rm->execute_command("count", {});
    CHECK(count.ok());
    CHECK_EQ(count.value().as_int(), 100);
    // Some players lose their connection, some quit; then the server shuts down.
    for (int i = 0; i < 100; i += 3) CHECK(w.c->disconnect("c" + std::to_string(i), "", i % 2 == 0).ok());
    CHECK(w.c->stats().suspended > 0u);
    w.c->close_all("server shutting down");
    rm->update();
    CHECK(w.c->sessions().empty());
    CHECK_EQ(w.rows("SELECT COUNT(*) FROM gameplay_sessions"), 0);
    rm->stop_all();
}

// ---- A007 audit regressions ---------------------------------------------------------------------

namespace {
/// Starts one resource bound to the session world's coordinator.
std::unique_ptr<script::ResourceManager> start_session_resource(SessionWorld& w, TempDir& res, const std::string& id,
                                                                 const std::vector<std::string>& perms, const std::string& code) {
    std::string list;
    for (const auto& p : perms) list += (list.empty() ? "\"" : ", \"") + p + "\"";
    res.write(id + "/resource.toml", "[resource]\nid = \"" + id + "\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\npermissions = [" + list + "]\n");
    res.write(id + "/main.lua", code);
    script::ManagerConfig mc;
    mc.resources_directory = res.path();
    mc.grant_to_all = perms;
    auto rm = script::ResourceManager::create(mc).value();
    CHECK(bind_gameplay(*rm, *w.s, {nullptr, w.c.get()}).ok());
    rm->discover();
    const Status st = rm->start(id);
    if (!st) std::printf("  start %s: %s\n", id.c_str(), st.message().c_str());
    CHECK(st.ok());
    return rm;
}
} // namespace

MSIX_TEST(lifecycle_handlers_may_call_the_coordinator_again) {
    SessionWorld w(fast_sessions());
    TempDir res;
    // Kicks every player on autosave, and on a switch immediately selects a third character.
    auto rm = start_session_resource(w, res, "rude.admin", {"sessions.manage", "sessions.read"}, R"(
msix.on("session.save", function(e)
  if msix.session.get({session = e.session}).display_name ~= "kim" then msix.session.kick({session = e.session, reason = "idle"}) end
end)
msix.on("session.character_deactivated", function(e)
  if e.reason == "switch" then
    local list = msix.session.characters({session = e.session})
    for _, c in ipairs(list) do
      if c.name == "Third Choice" then msix.session.select_character({session = e.session, character_id = c.character_id}) end
    end
  end
end)
)");
    w.c->set_event_sink([&rm](std::string_view e, const Value& p) { rm->emit(e, p); });
    w.login("k1", "kim");
    const auto first = w.play("k1", "First Choice");
    const auto acc = w.c->session("k1")->account_id;
    const auto second = val(w.s->characters().create(acc, "Second Choice", basic_appearance())).id;
    const auto third = val(w.s->characters().create(acc, "Third Choice", basic_appearance())).id;
    // The switch to `second` lets the handler switch again to `third`: one character, consistent maps.
    CHECK(w.c->select_character("k1", second).ok());
    CHECK_EQ(val(w.c->active_character("k1")), third);
    CHECK(!w.c->session_of_character(first));
    CHECK(!w.c->session_of_character(second));
    CHECK(!w.c->character_held(second));
    CHECK(w.c->session_of_character(third).has_value());
    CHECK_EQ(w.rows("SELECT COUNT(*) FROM gameplay_sessions WHERE character_id IS NOT NULL"), 1);
    // Autosave: every handler kicks its player while the coordinator iterates.
    w.login("k2", "lee");
    w.play("k2", "Lee Park");
    w.now += 11'000;
    w.c->update();
    CHECK_EQ(w.c->sessions().size(), 1u);  // lee was kicked mid-autosave; kim stays
    CHECK(w.c->session("k1").has_value());
    CHECK_EQ(w.rows("SELECT COUNT(*) FROM gameplay_sessions"), 1);
    CHECK_EQ(w.host.dropped.size(), 1u);
    // A save hook calling back is refused, without corrupting anything.
    w.login("k3", "max");
    w.play("k3", "Max Ray");
    Status nested;
    w.c->add_save_hook([&](const SessionInfo& i) {
        nested = w.c->kick(i.session_id, "from a hook");
        return Status{};
    });
    w.c->save_all();
    CHECK_EQ(nested.code(), ErrorCode::InvalidState);
    rm->stop_all();
    w.c->set_event_sink({});
}

MSIX_TEST(connection_ids_may_be_reused_after_a_restart) {
    SessionWorld w(fast_sessions());
    w.login("1", "nora");
    const auto ch = w.play("1", "Nora Vale");
    w.c.reset();  // crash
    w.restart(fast_sessions());
    CHECK_EQ(w.c->sessions().size(), 1u);
    CHECK(w.c->sessions()[0].session_id.starts_with("recovered:"));
    // The transport hands out "1" again to someone else: no collision, nothing closed.
    w.login("1", "olaf");
    CHECK(!w.c->disconnect("2", "never connected", false).ok());
    CHECK(w.c->character_held(ch));
    auto back = w.c->connect("2", "synthetic:nora");
    CHECK(back.ok());
    CHECK(back.value().resumed);
    CHECK_EQ(val(w.c->active_character("2")), ch);
}

MSIX_TEST(a_suspended_player_can_resume_on_a_full_server) {
    struct CountingAdmission : IAdmissionPolicy {
        SessionCoordinator** c = nullptr;
        std::size_t cap = 2;
        Decision admit(const AuthenticatedIdentity&, std::string_view, std::string_view) override {
            std::size_t n = 0;
            const auto skip = (*c)->admitting_account();
            for (const auto& i : (*c)->sessions())
                if (i.account_id != skip) ++n;
            return n < cap ? Decision{true, {}} : Decision{false, "The server is full."};
        }
    };
    SessionWorld w(fast_sessions());
    SessionCoordinator* raw = w.c.get();
    CountingAdmission adm;
    adm.c = &raw;
    auto made = SessionCoordinator::create(*w.s, w.idp, fast_sessions(), &adm, &w.host);
    CHECK(made.ok());
    w.c = std::move(made).value();
    raw = w.c.get();
    w.login("a", "pia");
    w.play("a", "Pia Long");
    w.login("b", "quin");
    w.play("b", "Quin Short");
    CHECK(w.c->disconnect("b", "", false).ok());
    CHECK_EQ(why(w.c->connect("c", "synthetic:rose").error()), std::string("refused"));  // full, for someone new
    auto back = w.c->connect("d", "synthetic:quin");
    CHECK(back.ok());
    CHECK(back.value().resumed);
}

MSIX_TEST(a_session_whose_row_disappeared_is_closed) {
    SessionWorld w(fast_sessions());
    w.login("x1", "sam");
    const auto ch = w.play("x1", "Sam Hill");
    CHECK(w.db->run_write([](data::Transaction& tx) -> Status {
        auto x = tx.execute("DELETE FROM gameplay_sessions");
        return x ? Status{} : x.error();
    }).ok());
    w.now += 11'000;
    w.c->update();
    CHECK(!w.c->session("x1"));
    CHECK(!w.c->character_held(ch));
    CHECK_EQ(w.last("session.closed", "reason"), std::string("lost"));
    CHECK_EQ(w.host.dropped.size(), 1u);
    CHECK(!w.errors.empty());
}

MSIX_TEST(audit_followups_for_items_rows_retirement_and_retention) {
    SessionWorld w(fast_sessions());
    w.login("y1", "tia");
    const auto tia = w.play("y1", "Tia Wren");
    const auto tia_acc = w.c->session("y1")->account_id;
    const auto spare = val(w.s->characters().create(tia_acc, "Tia Spare", basic_appearance())).id;
    // inventory.remove acts as the item's owner: refused for an offline character.
    CHECK(w.s->inventory()->add(w.actor, val(w.s->inventory()->container({"character", spare}, "main")).id, "water", 2).ok());
    const auto spare_items = val(w.s->inventory()->items(val(w.s->inventory()->container({"character", spare}, "main")).id));
    TempDir res;
    auto rm = start_session_resource(w, res, "item.taker", {"inventory.manage"},
                                     "local ok, err = pcall(msix.inventory.remove, {item_id = '" + spare_items[0].id +
                                         "', quantity = 1})\nassert(not ok and tostring(err):find('no-session', 1, true))\n");
    rm->stop_all();
    // Retiring a character held by a session is refused by the service itself.
    CHECK_EQ(why(w.s->characters().retire(tia_acc, tia)), std::string("in-use"));
    // A failed release left an orphan row on this server: the character can still be claimed.
    CHECK(w.db->run_write([&](data::Transaction& tx) -> Status {
        auto x = tx.execute("INSERT INTO gameplay_sessions (session_id, connection_id, server_id, account_id, character_id, state, connected_at, "
                            "activated_at, heartbeat_at) VALUES ('orphan-row', 'gone', 'test-server', ?, ?, 'active', 0, 0, ?)",
                            {tia_acc, spare, w.now.load()});
        return x ? Status{} : x.error();
    }).ok());
    CHECK(w.c->select_character("y1", spare).ok());
    // A character retired while its player was away is not resumed.
    CHECK(w.c->disconnect("y1", "", false).ok());
    CHECK(w.db->run_write([&](data::Transaction& tx) -> Status {
        auto x = tx.execute("UPDATE characters SET state = 'retired' WHERE id = ?", {spare});
        return x ? Status{} : x.error();
    }).ok());
    auto back = w.c->connect("y2", "synthetic:tia");
    CHECK(back.ok());
    CHECK(back.value().resumed);
    CHECK_EQ(w.state_of("y2"), SessionState::Authenticated);
    CHECK(!w.c->character_held(spare));
    // Retention: a large backlog of old idempotency records is purged in one update.
    CHECK(w.db->run_write([&](data::Transaction& tx) -> Status {
        for (int i = 0; i < 2500; ++i)
            if (auto x = tx.execute("INSERT INTO requests (actor, request_key, operation, result, created_at) VALUES ('t', ?, 'x', '{}', 0)",
                                    {"k" + std::to_string(i)});
                !x)
                return x.error();
        return {};
    }).ok());
    w.now += 31LL * 24 * 3600 * 1000;
    w.c->update();
    CHECK_EQ(w.rows("SELECT COUNT(*) FROM requests"), 0);
}
