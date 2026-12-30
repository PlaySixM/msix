// Character appearance schema 2 (C011): the catalogue, validation, resolution, patches,
// persistence and revisions, restricted items, outfits, the schema 1 migration, previews, the
// msix.appearance bindings and their documentation.
//
// These tests check data and rules only. They say nothing about drawing a character: the demo
// catalogue is synthetic, and no runtime is involved.
#include "test_framework.hpp"

#include "msix/data/sqlite.hpp"
#include "msix/gameplay/appearance.hpp"
#include "msix/gameplay/capability_bindings.hpp"
#include "msix/gameplay/script_bindings.hpp"
#include "msix/gameplay/services.hpp"
#include "msix/gameplay/session.hpp"
#include "msix/scripting/scripting.hpp"

#include "util.hpp"  // detail::from_json (src/gameplay/src)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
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

namespace {

class TempDir {
public:
    TempDir() {
        static std::atomic<int> n{0};
        path_ = fs::temp_directory_path() / ("msix_appearance_tests_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(n++));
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

std::string why(const Status& st) { return std::string(reason_of(st)); }

template <class T>
T val(Result<T> r) {
    if (!r) throw ::msix::test::Failure(__FILE__, __LINE__, "unexpected error: " + r.error().message());
    return std::move(r).value();
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

Value json(const std::string& text) { return val(detail::from_json(text, 4 * 1024 * 1024, 32)); }

Value demo_value() { return json(read_file(fs::path(MSIX_SOURCE_DIR) / "docs" / "gameplay" / "examples" / "appearance-catalogue.demo.json")); }

std::shared_ptr<const AppearanceCatalogue> demo() {
    static auto c = val(AppearanceCatalogue::from_value(demo_value()));
    return c;
}

/// A copy of `v` with `key` set (for one-field variations of a document).
Value with(Value v, std::string_view key, Value x) {
    v.set(key, std::move(x));
    return v;
}

Value doc(std::string model, Value items = Value(Value::Map{}), Value params = Value(Value::Map{})) {
    return Value::map({{"schema", 2}, {"model", std::move(model)}, {"items", std::move(items)}, {"parameters", std::move(params)}});
}

std::string item_in(const Value& resolved, std::string_view slot) {
    const Value* s = resolved.find("items")->find(slot);
    if (s == nullptr) return "";
    if (s->is_array()) return s->as_array().empty() ? "" : s->as_array()[0].find("item")->as_string();
    return s->find("item")->as_string();
}

/// Gameplay services on a fresh SQLite file with the demo catalogue.
struct World {
    TempDir dir;
    std::unique_ptr<data::Database> db;
    std::atomic<std::int64_t> now{1'800'000'000'000};
    std::unique_ptr<GameplayServices> s;
    std::unique_ptr<AppearanceService> app;
    std::vector<std::pair<std::string, Value>> events;
    std::mutex events_mutex;

    explicit World(AppearanceConfig ac = {}) {
        open();
        app = val(AppearanceService::create(*db, s->characters(), demo(), ac, [this] { return now.load(); }, sink()));
    }
    void open() {
        auto d = data::Database::open(data::make_sqlite_provider({dir.path() / "game.db"}));
        CHECK(d.ok());
        db = std::move(d).value();
        ServicesConfig c;
        c.characters.server_id = "test-server";
        c.appearance.archetypes = {"male", "female"};
        c.appearance.skin_tones = 10;
        c.appearance.eye_colors = 6;
        c.clock = [this] { return now.load(); };
        c.economy = EconomyConfig{{{"USD", "Dollar", 1'000'000'00, 500'000'00}}, 0, "USD"};
        s = val(GameplayServices::create(*db, std::move(c)));
        s->set_event_sink(sink());
    }
    /// Closes and reopens the database and services (a server restart).
    void restart() {
        app.reset();
        s.reset();
        db.reset();
        open();
        app = val(AppearanceService::create(*db, s->characters(), demo(), {}, [this] { return now.load(); }, sink()));
    }
    EventSink sink() {
        return [this](std::string_view e, const Value& p) {
            std::lock_guard lock(events_mutex);
            events.emplace_back(std::string(e), p);
        };
    }
    std::string account(const std::string& who) { return val(s->accounts().resolve({"synthetic", who, who})).id; }
    std::string character(const std::string& name, const Value& appearance) {
        std::string who;
        for (char ch : name) who += ch == ' ' ? '-' : static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return val(s->characters().create(account(who), name, appearance)).id;
    }
    std::size_t count(std::string_view event) {
        std::lock_guard lock(events_mutex);
        return static_cast<std::size_t>(std::count_if(events.begin(), events.end(), [&](const auto& e) { return e.first == event; }));
    }
    Value last(std::string_view event) {
        std::lock_guard lock(events_mutex);
        for (auto it = events.rbegin(); it != events.rend(); ++it)
            if (it->first == event) return it->second;
        return Value();
    }
};

} // namespace

// ---- catalogue ------------------------------------------------------------------------------------

MSIX_TEST(the_demo_catalogue_loads_and_describes_its_models) {
    const auto c = demo();
    CHECK_EQ(c->models().size(), 3u);
    CHECK_EQ(c->etag().size(), 16u);
    CHECK_EQ(c->model("robot")->support, Support::Planned);
    const ModelDef& f = *c->model("female");
    CHECK_EQ(f.parameters.at("body.height").min, -0.5);  // model-specific range over the shared one
    CHECK_EQ(f.parameters.at("body.muscle").max, 0.8);
    CHECK_EQ(f.parameters.at("face.age").default_value.as_number(), 0.2);
    CHECK_EQ(f.parameters.count("beard.color"), 0u);  // models differ
    CHECK_EQ(c->model("male")->parameters.count("beard.color"), 1u);
    CHECK_EQ(f.parameters.at("hair.color").count, 8);  // colour count from the palette
    const Value d = val(c->describe_model("female"));
    CHECK_EQ(d.find("parameters")->as_array().size(), f.parameters.size());
    CHECK_EQ(d.find("preview")->find("cameras")->as_array().size(), 3u);
    CHECK_EQ(d.find("traits")->as_array().size(), 5u);
    CHECK_EQ(item_in(*d.find("default"), "top"), std::string("top.tshirt"));
    CHECK(d.find("default")->find("traits") == nullptr);  // the visual part only
    CHECK_EQ(c->describe_models().as_array().size(), 3u);
    const Value shirt = c->describe_item(*c->item("top.police_shirt"));
    CHECK_EQ(shirt.find("requires")->as_array()[0].as_string(), std::string("police"));
    CHECK(c->describe_item(*c->item("top.tshirt")).find("price") != nullptr);
    CHECK(!c->describe_model("nobody").ok());
}

MSIX_TEST(bad_catalogues_are_refused_with_the_path) {
    auto refuse = [](const std::function<void(Value&)>& change, std::string_view path) {
        Value v = demo_value();
        change(v);
        auto r = AppearanceCatalogue::from_value(v);
        if (r.ok()) {
            std::printf("  accepted a catalogue that should fail at %s\n", std::string(path).c_str());
            return false;
        }
        if (r.error().message().find(path) == std::string::npos) {
            std::printf("  '%s' does not name %s\n", r.error().message().c_str(), std::string(path).c_str());
            return false;
        }
        return true;
    };
    CHECK(refuse([](Value& v) { v.set("schema", 2); }, "/schema"));
    CHECK(refuse([](Value& v) { v.set("colour", 1); }, "/colour"));
    CHECK(refuse([](Value& v) { v.set("models", Value(Value::Map{})); v.set("models", Value()); }, "/models"));
    CHECK(refuse([](Value& v) {
        Value items = *v.find("items");
        items.set("top.bad", Value::map({{"slot", "socks"}}));
        v.set("items", items);
    }, "/items/top.bad/slot"));
    CHECK(refuse([](Value& v) {
        Value items = *v.find("items");
        items.set("top.bad", Value::map({{"slot", "top"}, {"conflicts", Value::array({"nothing.here"})}}));
        v.set("items", items);
    }, "/items/top.bad/conflicts"));
    CHECK(refuse([](Value& v) {
        Value params = *v.find("parameters");
        params.set("face.width", Value::map({{"kind", "scalar"}, {"min", 0}, {"max", 1}, {"default", 2}}));
        v.set("parameters", params);
    }, "/parameters/face.width/default"));
    CHECK(refuse([](Value& v) {
        Value params = *v.find("parameters");
        params.set("hair.tone", Value::map({{"kind", "color"}, {"palette", "rainbow"}}));
        v.set("parameters", params);
    }, "/parameters/hair.tone/palette"));
    CHECK(refuse([](Value& v) {
        Value m = *v.find("models");
        Value female = *m.find("female");
        female.set("archetype", Value());
        m.set("female", female);
        v.set("models", m);
    }, "/models/female/archetype"));
    // A list written as an object fails closed (a restriction must never silently vanish).
    CHECK(refuse([](Value& v) {
        Value items = *v.find("items");
        items.set("top.bad", Value::map({{"slot", "top"}, {"requires", Value::map({{"police", true}})}}));
        v.set("items", items);
    }, "/items/top.bad/requires"));
    // A preset that names an item of another model is caught when the catalogue loads.
    CHECK(refuse([](Value& v) {
        Value m = *v.find("models");
        Value male = *m.find("male");
        Value presets = *male.find("presets");
        presets.set("bad", Value::map({{"items", Value::map({{"jewellery", Value::array({"jewellery.earrings"})}})}}));
        male.set("presets", presets);
        m.set("male", male);
        v.set("models", m);
    }, "preset 'bad' of model 'male'"));
    // Default items must fill required slots.
    CHECK(refuse([](Value& v) {
        Value m = *v.find("models");
        Value male = *m.find("male");
        male.set("default_items", Value::map({{"top", "top.tshirt"}}));
        m.set("male", male);
        v.set("models", m);
    }, "/items/legs"));
}

// ---- validation ----------------------------------------------------------------------------------

MSIX_TEST(documents_are_refused_with_a_reason_and_the_field) {
    const auto c = demo();
    auto reason = [&](const Value& d) {
        Status st = c->validate(d);
        return st.ok() ? std::string("ok") : why(st);
    };
    auto message = [&](const Value& d) { return c->validate(d).message(); };
    CHECK_EQ(reason(doc("female")), std::string("ok"));
    CHECK_EQ(reason(with(doc("female"), "schema", 1)), std::string("invalid"));
    CHECK_EQ(reason(with(doc("female"), "colour", 1)), std::string("invalid"));
    CHECK_EQ(reason(doc("ghost")), std::string("unsupported"));
    CHECK_EQ(reason(doc("robot")), std::string("unsupported"));  // planned
    // parameters: types are invalid, ranges and availability are the runtime's (unsupported)
    CHECK_EQ(reason(doc("female", Value(Value::Map{}), Value::map({{"face.jaw_width", "wide"}}))), std::string("invalid"));
    CHECK_EQ(reason(doc("female", Value(Value::Map{}), Value::map({{"face.jaw_width", 1.5}}))), std::string("unsupported"));
    CHECK_EQ(reason(doc("female", Value(Value::Map{}), Value::map({{"body.height", 0.8}}))), std::string("unsupported"));  // female range
    CHECK_EQ(reason(doc("male", Value(Value::Map{}), Value::map({{"body.height", 0.8}}))), std::string("ok"));
    CHECK_EQ(reason(doc("female", Value(Value::Map{}), Value::map({{"beard.color", 1}}))), std::string("unsupported"));
    CHECK_EQ(reason(doc("male", Value(Value::Map{}), Value::map({{"body.tail_length", 0.1}}))), std::string("unsupported"));  // planned
    CHECK_EQ(reason(doc("female", Value(Value::Map{}), Value::map({{"hair.color", 8}}))), std::string("unsupported"));
    CHECK_EQ(reason(doc("female", Value(Value::Map{}), Value::map({{"hair.color", 1.5}}))), std::string("invalid"));
    CHECK(message(doc("female", Value(Value::Map{}), Value::map({{"body.height", 0.8}}))).find("/parameters/body.height") != std::string::npos);
    // items
    CHECK_EQ(reason(doc("female", Value::map({{"top", "legs.jeans"}}))), std::string("unsupported"));         // wrong slot
    CHECK_EQ(reason(doc("male", Value::map({{"jewellery", Value::array({"jewellery.earrings"})}}))), std::string("unsupported"));  // other model
    CHECK_EQ(reason(doc("female", Value::map({{"beard", "beard.full"}}))), std::string("unsupported"));       // no such slot
    CHECK_EQ(reason(doc("female", Value::map({{"top", Value::map({{"item", "top.tshirt"}, {"variant", "green"}})}}))), std::string("unsupported"));
    CHECK_EQ(reason(doc("female", Value::map({{"top", Value::map({{"item", "top.tshirt"}, {"tints", Value::array({1, 2})}})}}))), std::string("unsupported"));
    CHECK_EQ(reason(doc("female", Value::map({{"top", Value::map({{"item", "top.tshirt"}, {"tints", Value::array({10})}})}}))), std::string("unsupported"));
    CHECK_EQ(reason(doc("female", Value::map({{"top", Value::map({{"item", "top.tshirt"}, {"size", "xl"}})}}))), std::string("invalid"));
    CHECK_EQ(reason(doc("female", Value::map({{"top", false}}))), std::string("invalid"));  // required slot left empty
    CHECK_EQ(reason(doc("female", Value::map({{"top", Value::map({{"item", "top.tshirt"}, {"tints", Value::map({{"a", 1}})}})}}))), std::string("invalid"));
    CHECK_EQ(reason(doc("female", Value::map({{"hat", Value::array({"hat.cap"})}}))), std::string("invalid"));  // one-item slot
    CHECK_EQ(reason(doc("male", Value::map({{"tattoo.arms", Value::array({"tattoo.arms.sleeve"})}}))), std::string("unsupported"));  // planned item
    // combinations
    CHECK_EQ(reason(doc("female", Value::map({{"hat", "hat.motorcycle_helmet"}, {"glasses", "glasses.aviators"}}))), std::string("conflict"));
    CHECK_EQ(reason(doc("female", Value::map({{"top", "top.coat"}, {"bag", "bag.backpack"}}))), std::string("conflict"));
    CHECK_EQ(reason(doc("female", Value::map({{"hat", "hat.motorcycle_helmet"}}))), std::string("ok"));
    // multi-item slots
    const Value four = Value::array({"jewellery.ring", "jewellery.chain", "jewellery.earrings"});
    CHECK_EQ(reason(doc("female", Value::map({{"jewellery", four}}))), std::string("ok"));
    CHECK_EQ(reason(doc("female", Value::map({{"jewellery", Value::array({"jewellery.ring", "jewellery.ring"})}}))), std::string("invalid"));
    Value nine{Value::Array{}};
    for (int i = 0; i < 9; ++i) nine.array_ref().emplace_back(i % 2 == 0 ? "tattoo.torso.rose" : "tattoo.torso.anchor");
    CHECK_EQ(reason(doc("female", Value::map({{"tattoo.torso", nine}}))), std::string("unsupported"));
    // traits are roleplay values with their own types
    CHECK_EQ(reason(with(doc("female"), "traits", Value::map({{"age", 30}, {"blood_type", "o"}}))), std::string("ok"));
    CHECK_EQ(reason(with(doc("female"), "traits", Value::map({{"age", 12}}))), std::string("invalid"));
    CHECK_EQ(reason(with(doc("female"), "traits", Value::map({{"blood_type", "x"}}))), std::string("invalid"));
    CHECK_EQ(reason(with(doc("female"), "traits", Value::map({{"star_sign", "leo"}}))), std::string("unsupported"));
    // size
    std::string big(17000, 'a');
    CHECK_EQ(reason(with(doc("female"), "traits", Value::map({{"nationality", big}}))), std::string("invalid"));
}

MSIX_TEST(resolution_layers_defaults_presets_and_choices) {
    const auto c = demo();
    Value r = val(c->resolve(doc("female")));
    CHECK_EQ(item_in(r, "top"), std::string("top.tshirt"));
    CHECK_EQ(r.find("items")->find("top")->find("variant")->as_string(), std::string("white"));  // first variant
    CHECK_EQ(r.find("items")->find("top")->find("tints")->as_array().size(), 1u);              // one per channel
    CHECK_EQ(item_in(r, "hair"), std::string("hair.long"));
    CHECK_EQ(r.find("parameters")->find("skin.tone")->as_int(), 2);
    CHECK_EQ(r.find("parameters")->find("face.jaw_width")->as_number(), 0.0);
    CHECK_EQ(r.find("parameters")->as_map().size(), c->model("female")->parameters.size());
    CHECK(r.find("parameters")->find("body.tail_length") == nullptr);  // planned parameters are left out (male)
    CHECK(val(c->resolve(doc("male"))).find("parameters")->find("body.tail_length") == nullptr);
    // The preset replaces the defaults; the document replaces the preset; false empties.
    Value p = val(c->resolve(with(doc("female", Value::map({{"shoes", false}, {"hat", "hat.cap"}})), "preset", "casual")));
    CHECK_EQ(item_in(p, "top"), std::string("top.hoodie"));
    CHECK_EQ(p.find("items")->find("top")->find("tints")->as_array()[0].as_int(), 3);
    CHECK_EQ(item_in(p, "shoes"), std::string(""));
    CHECK_EQ(item_in(p, "hat"), std::string("hat.cap"));
    CHECK_EQ(p.find("preset")->as_string(), std::string("casual"));
    // covers: a hint for drawing, not a conflict
    Value coat = val(c->resolve(doc("female", Value::map({{"top", "top.coat"}, {"jewellery", Value::array({"jewellery.ring"})}}))));
    CHECK_EQ(coat.find("hidden")->as_array().size(), 1u);
    CHECK_EQ(coat.find("hidden")->as_array()[0].as_string(), std::string("jewellery"));
    // visual() drops roleplay traits
    Value t = val(c->resolve(with(doc("female"), "traits", Value::map({{"age", 30}}))));
    CHECK_EQ(t.find("traits")->find("age")->as_int(), 30);
    CHECK(AppearanceCatalogue::visual(t).find("traits") == nullptr);
}

MSIX_TEST(patches_change_parts_of_a_document) {
    const auto c = demo();
    Value d = with(doc("female", Value::map({{"hat", "hat.cap"}}), Value::map({{"face.chin", 0.5}, {"skin.tone", 4}})), "preset", "casual");
    Value p = val(c->apply_patch(d, Value::map({{"parameters", Value::map({{"face.chin", false}, {"face.lips", -0.2}})},
                                                {"items", Value::map({{"hat", false}, {"glasses", "glasses.aviators"}})},
                                                {"traits", Value::map({{"age", 41}})}})));
    CHECK(p.find("parameters")->find("face.chin") == nullptr);  // back to the default
    CHECK_EQ(p.find("parameters")->find("face.lips")->as_number(), -0.2);
    CHECK_EQ(p.find("parameters")->find("skin.tone")->as_int(), 4);  // untouched
    CHECK(p.find("items")->find("hat")->is_bool());                   // explicitly empty
    CHECK_EQ(p.find("items")->find("glasses")->as_string(), std::string("glasses.aviators"));
    CHECK_EQ(p.find("traits")->find("age")->as_int(), 41);
    CHECK(c->validate(p).ok());
    CHECK(val(c->apply_patch(p, Value::map({{"preset", false}}))).find("preset") == nullptr);
    // A boolean trait stores false; other traits return to their default.
    Value organ = val(c->apply_patch(p, Value::map({{"traits", Value::map({{"organ_donor", false}, {"age", false}})}})));
    CHECK(organ.find("traits")->find("organ_donor")->is_bool());
    CHECK(organ.find("traits")->find("age") == nullptr);
    CHECK(c->validate(organ).ok());
    // Changing the model keeps only what the new model has.
    Value m = val(c->apply_patch(with(d, "items", Value::map({{"jewellery", Value::array({"jewellery.ring"})}, {"hair", "hair.long"}})),
                                 Value::map({{"model", "male"}, {"items", Value::map({{"hair", "hair.short"}})}})));
    CHECK_EQ(m.find("model")->as_string(), std::string("male"));
    CHECK(c->validate(m).ok());
    CHECK(!c->apply_patch(d, Value::map({{"model", "ghost"}})).ok());
    CHECK(!c->apply_patch(d, Value::map({{"skin", 1}})).ok());
}

// ---- persistence, revisions and restrictions ------------------------------------------------------

MSIX_TEST(appearances_persist_with_revisions_across_a_restart) {
    World w;
    const auto me = w.character("Ada Appearance", doc("female", Value::map({{"hat", "hat.cap"}})));
    auto r = val(w.app->get(me));
    CHECK_EQ(r.revision, 1);
    CHECK_EQ(r.schema, 2);
    CHECK_EQ(item_in(r.resolved, "hat"), std::string("hat.cap"));
    r = val(w.app->update(me, Value::map({{"parameters", Value::map({{"face.nose_width", 0.25}})}})));
    CHECK_EQ(r.revision, 2);
    CHECK_EQ(w.last("gameplay.character.appearance_changed").find("revision")->as_int(), 2);
    CHECK_EQ(w.last("gameplay.character.appearance_changed").find("schema")->as_int(), 2);
    // A write based on an old revision is refused.
    CHECK_EQ(why(w.app->set(me, doc("female"), 1).error()), std::string("stale"));
    CHECK_EQ(val(w.app->set(me, doc("female", Value::map({{"shoes", "shoes.boots"}})), 2)).revision, 3);
    // Invalid documents change nothing.
    CHECK_EQ(why(w.app->set(me, doc("female", Value::map({{"top", false}}))).error()), std::string("invalid"));
    CHECK_EQ(val(w.app->get(me)).revision, 3);
    w.restart();
    r = val(w.app->get(me));
    CHECK_EQ(r.revision, 3);
    CHECK_EQ(item_in(r.resolved, "shoes"), std::string("shoes.boots"));
    CHECK(r.resolved.find("parameters")->find("face.nose_width")->as_number() == 0.0);  // set() replaced the document
    // Schema 1 characters keep working beside schema 2 ones.
    const auto old = w.character("Old Schema", Value::map({{"schema", 1}, {"archetype", "male"}, {"skin_tone", 3}}));
    auto o = val(w.app->get(old));
    CHECK_EQ(o.schema, 1);
    CHECK_EQ(o.revision, 1);
    CHECK_EQ(why(w.app->update(old, Value::map({{"parameters", Value::map({{"face.chin", 0.1}})}})).error()), std::string("unsupported"));
    CHECK(w.s->characters().set_appearance(old, Value::map({{"schema", 1}, {"archetype", "male"}, {"skin_tone", 4}})).ok());
    CHECK_EQ(val(w.app->get(old)).revision, 2);
    // Without a catalogue, schema 2 is refused.
    World plain;
    plain.app.reset();
    plain.s->characters().set_appearance_catalogue(nullptr);
    CHECK_EQ(why(plain.s->characters().create(plain.account("nobody"), "No Catalogue", doc("female")).error()), std::string("unsupported"));
}

MSIX_TEST(restricted_items_need_an_entitlement_until_worn) {
    World w;
    const auto me = w.character("Officer Olsen", doc("male"));
    CHECK_EQ(why(w.app->update(me, Value::map({{"items", Value::map({{"top", "top.police_shirt"}})}})).error()), std::string("restricted"));
    CHECK_EQ(why(w.app->update(me, Value::map({{"preset", "police_patrol"}})).error()), std::string("restricted"));  // presets too
    CHECK(!val(w.app->may_wear(me, "top.police_shirt")));
    CHECK(val(w.app->may_wear(me, "top.tshirt")));
    // A new character cannot start in a uniform.
    CHECK_EQ(why(w.s->characters().create(w.account("rookie"), "Rookie Ray", with(doc("male"), "preset", "police_patrol")).error()),
             std::string("restricted"));
    CHECK(w.app->grant(me, "police", "test").ok());
    CHECK(w.app->grant(me, "police", "test").ok());  // granting twice is harmless
    CHECK_EQ(w.count("gameplay.appearance.entitlement_granted"), 1u);
    CHECK(val(w.app->may_wear(me, "top.police_shirt")));
    CHECK(w.app->update(me, Value::map({{"preset", "police_patrol"}})).ok());
    // Revoking does not undress: worn items stay allowed, new restricted items are refused.
    CHECK(w.app->revoke(me, "police").ok());
    CHECK_EQ(why(w.app->revoke(me, "police")), std::string("not-found"));
    CHECK(w.app->update(me, Value::map({{"parameters", Value::map({{"face.chin", 0.3}})}})).ok());
    CHECK(w.app->update(me, Value::map({{"items", Value::map({{"hat", false}})}})).ok());
    CHECK_EQ(why(w.app->update(me, Value::map({{"items", Value::map({{"hat", "hat.police_cap"}})}})).error()), std::string("restricted"));
    // force skips the check (the binding requires appearance.admin for it).
    CHECK(w.app->update(me, Value::map({{"items", Value::map({{"hat", "hat.police_cap"}})}}), std::nullopt, true).ok());
    CHECK_EQ(val(w.app->entitlements(me)).size(), 0u);
    CHECK(!w.app->grant(me, "Bad Tag", "test").ok());
    CHECK_EQ(why(w.app->grant("nobody", "police", "test")), std::string("not-found"));
}

MSIX_TEST(outfits_save_and_restore_the_clothing_only) {
    World w;
    const auto me = w.character("Wanda Wardrobe", doc("female", Value::map({{"tattoo.torso", Value::array({"tattoo.torso.rose"})}})));
    CHECK(w.app->update(me, Value::map({{"preset", "casual"}, {"items", Value::map({{"hat", "hat.cap"}, {"glasses", "glasses.aviators"}})}})).ok());
    CHECK(w.app->save_current_outfit(me, "weekend").ok());
    const auto saved = val(w.s->characters().outfits(me));
    CHECK_EQ(saved.size(), 1u);
    CHECK(saved[0].outfit.find("items")->find("tattoo.torso") == nullptr);  // not an outfit slot
    CHECK(saved[0].outfit.find("items")->find("hat") != nullptr);
    // Change clothes and hair, then put the outfit back on.
    CHECK(w.app->set(me, doc("female", Value::map({{"hair", "hair.buzz"}, {"top", "top.coat"}, {"tattoo.torso", Value::array({"tattoo.torso.rose"})}}))).ok());
    auto r = val(w.app->apply_outfit(me, "weekend"));
    CHECK_EQ(item_in(r.resolved, "top"), std::string("top.hoodie"));       // from the preset
    CHECK_EQ(item_in(r.resolved, "glasses"), std::string("glasses.aviators"));
    CHECK_EQ(item_in(r.resolved, "hair"), std::string("hair.buzz"));        // hair is not part of an outfit
    CHECK_EQ(item_in(r.resolved, "tattoo.torso"), std::string("tattoo.torso.rose"));
    // The older CharacterService path gives the same result.
    CHECK(w.app->set(me, doc("female")).ok());
    const Value applied = val(w.s->characters().apply_outfit(me, "weekend"));
    CHECK_EQ(item_in(val(demo()->resolve(applied)), "hat"), std::string("hat.cap"));
    CHECK_EQ(why(w.app->apply_outfit(me, "missing").error()), std::string("not-found"));
    // An outfit is checked on save: outfit slots only, a valid result.
    CHECK_EQ(why(w.s->characters().save_outfit(me, "bad", Value::map({{"schema", 2}, {"model", "female"},
                                                                       {"items", Value::map({{"hair", "hair.short"}})}}))),
             std::string("invalid"));
    CHECK_EQ(why(w.s->characters().save_outfit(me, "clash", Value::map({{"schema", 2}, {"model", "female"},
                                                                         {"items", Value::map({{"hat", "hat.motorcycle_helmet"}, {"glasses", "glasses.aviators"}})}}))),
             std::string("conflict"));
    // A saved uniform needs the entitlement when it is applied.
    CHECK(w.app->grant(me, "police", "test").ok());
    CHECK(w.app->update(me, Value::map({{"preset", "police_patrol"}})).ok());
    CHECK(w.app->save_current_outfit(me, "uniform").ok());
    CHECK(w.app->apply_outfit(me, "weekend").ok());
    CHECK(w.app->revoke(me, "police").ok());
    CHECK_EQ(why(w.app->apply_outfit(me, "uniform").error()), std::string("restricted"));
    CHECK_EQ(why(w.s->characters().apply_outfit(me, "uniform").error()), std::string("restricted"));
    // Schema 1 outfits do not mix with schema 2 appearances.
    CHECK(w.s->characters().save_outfit(me, "old", Value::map({{"clothing", Value(Value::Array{})}})).ok());
    CHECK_EQ(why(w.app->apply_outfit(me, "old").error()), std::string("unsupported"));
}

MSIX_TEST(schema_1_documents_migrate_where_the_catalogue_says_how) {
    const auto c = demo();
    Value v1 = Value::map({{"schema", 1}, {"archetype", "female"}, {"skin_tone", 3}, {"eye_color", 2},
                           {"hair", Value::map({{"style", 4}, {"color", 5}})},
                           {"clothing", Value::array({Value::map({{"slot", "torso"}, {"drawable", 1}}), Value::map({{"slot", "feet"}, {"drawable", 9}})})},
                           {"tattoos", Value::array({Value::map({{"zone", "torso"}, {"collection", "x"}, {"overlay", "y"}})})}});
    Value m = val(c->migrate_v1(v1));
    const Value& a = *m.find("appearance");
    CHECK_EQ(a.find("model")->as_string(), std::string("female"));
    CHECK_EQ(a.find("parameters")->find("skin.tone")->as_int(), 3);
    CHECK_EQ(a.find("parameters")->find("eyes.color")->as_int(), 2);
    CHECK_EQ(a.find("parameters")->find("hair.color")->as_int(), 5);
    CHECK_EQ(a.find("items")->find("top")->as_string(), std::string("top.tshirt"));
    std::vector<std::string> dropped;
    for (const auto& d : m.find("dropped")->as_array()) dropped.push_back(d.as_string());
    CHECK(std::find(dropped.begin(), dropped.end(), "/hair.style") != dropped.end());
    CHECK(std::find(dropped.begin(), dropped.end(), "/clothing/1") != dropped.end());
    CHECK(std::find(dropped.begin(), dropped.end(), "/tattoos") != dropped.end());
    CHECK(c->validate(a).ok());
    // Values the model cannot take are dropped, not fatal.
    Value outside = val(c->migrate_v1(Value::map({{"schema", 1}, {"archetype", "female"}, {"skin_tone", 10}, {"eye_color", 1}})));
    CHECK(outside.find("appearance")->find("parameters")->find("skin.tone") == nullptr);
    CHECK_EQ(outside.find("appearance")->find("parameters")->find("eyes.color")->as_int(), 1);
    CHECK_EQ(outside.find("dropped")->as_array()[0].as_string(), std::string("/skin_tone"));
    CHECK_EQ(why(c->migrate_v1(Value::map({{"schema", 1}, {"archetype", "custom.robot"}})).error()), std::string("unsupported"));
    CHECK_EQ(why(c->migrate_v1(doc("female")).error()), std::string("invalid"));
}

// ---- previews ---------------------------------------------------------------------------------------

MSIX_TEST(previews_change_nothing_until_committed) {
    World w;
    const auto me = w.character("Pia Preview", doc("female"));
    auto p = val(w.app->begin_preview("s-1", me));
    CHECK_EQ(p.base_revision, 1);
    CHECK_EQ(w.count("gameplay.appearance.preview_started"), 1u);
    p = val(w.app->update_preview(p.id, Value::map({{"parameters", Value::map({{"face.jaw_width", 0.7}})}, {"items", Value::map({{"hat", "hat.cap"}})}})));
    CHECK_EQ(item_in(p.resolved, "hat"), std::string("hat.cap"));
    CHECK_EQ(item_in(val(w.app->get(me)).resolved, "hat"), std::string(""));  // nothing stored yet
    // An invalid change is refused and the preview keeps its state.
    CHECK_EQ(why(w.app->update_preview(p.id, Value::map({{"items", Value::map({{"glasses", "glasses.aviators"}, {"hat", "hat.motorcycle_helmet"}})}})).error()),
             std::string("conflict"));
    CHECK_EQ(item_in(val(w.app->preview(p.id)).resolved, "hat"), std::string("hat.cap"));
    // Views: what the model's runtime offers.
    CHECK(w.app->set_preview_view(p.id, Value::map({{"camera", "face"}, {"heading", 180.0}, {"lighting", "studio"}})).ok());
    CHECK_EQ(why(w.app->set_preview_view(p.id, Value::map({{"camera", "drone"}})).error()), std::string("unsupported"));
    CHECK_EQ(why(w.app->set_preview_view(p.id, Value::map({{"heading", 400.0}})).error()), std::string("invalid"));
    CHECK_EQ(why(w.app->set_preview_view(p.id, Value::map({{"zoom", 2}})).error()), std::string("invalid"));
    CHECK_EQ(val(w.app->preview(p.id)).view.find("camera")->as_string(), std::string("face"));
    CHECK(w.count("gameplay.appearance.preview_changed") >= 2u);
    auto r = val(w.app->commit_preview(p.id));
    CHECK_EQ(r.revision, 2);
    CHECK_EQ(item_in(r.resolved, "hat"), std::string("hat.cap"));
    CHECK_EQ(w.last("gameplay.appearance.preview_ended").find("reason")->as_string(), std::string("committed"));
    CHECK_EQ(w.last("gameplay.appearance.preview_ended").find("revision")->as_int(), 2);
    CHECK_EQ(why(w.app->preview(p.id).error()), std::string("not-found"));
    // A commit after someone else changed the appearance is stale; the preview stays open.
    p = val(w.app->begin_preview("s-1", me));
    CHECK(w.app->update(me, Value::map({{"items", Value::map({{"bag", "bag.backpack"}})}})).ok());
    CHECK_EQ(why(w.app->commit_preview(p.id).error()), std::string("stale"));
    CHECK(w.app->preview(p.id).ok());
    CHECK(w.app->end_preview(p.id).ok());
    CHECK_EQ(w.last("gameplay.appearance.preview_ended").find("reason")->as_string(), std::string("cancelled"));
    // Restricted items: a preview may show them, the commit is checked.
    p = val(w.app->begin_preview("s-1", me));
    CHECK(w.app->update_preview(p.id, Value::map({{"preset", "police_patrol"}})).ok());
    CHECK_EQ(why(w.app->commit_preview(p.id).error()), std::string("restricted"));
}

MSIX_TEST(drafts_owners_replacement_expiry_and_capacity) {
    AppearanceConfig ac;
    ac.max_previews = 2;
    ac.preview_idle_ms = 60'000;
    World w(ac);
    const auto me = w.character("Dora Draft", doc("female"));
    // A draft for a character not created yet.
    auto d = val(w.app->begin_preview("s-new", "", Value("male")));
    CHECK_EQ(d.appearance.find("model")->as_string(), std::string("male"));
    CHECK_EQ(why(w.app->commit_preview(d.id).error()), std::string("unavailable"));
    CHECK_EQ(why(w.app->begin_preview("s-other", "").error()), std::string("invalid"));  // a draft needs a base
    CHECK_EQ(why(w.app->begin_preview("s-other", "", Value("robot")).error()), std::string("unsupported"));
    d = val(w.app->update_preview(d.id, Value::map({{"items", Value::map({{"beard", "beard.full"}})}})));
    // The draft's document is what a creator passes to characters.create.
    const auto made = val(w.s->characters().create(w.account("drafter"), "Drafted Dan", d.appearance));
    CHECK_EQ(item_in(val(w.app->get(made.id)).resolved, "beard"), std::string("beard.full"));
    CHECK(w.app->end_preview(d.id, "created").ok());
    // Several owners may preview one character; an owner's new preview replaces its own old one.
    auto a = val(w.app->begin_preview("s-1", me));
    auto b = val(w.app->begin_preview("s-2", me));
    CHECK(w.app->preview(a.id).ok());
    auto a2 = val(w.app->begin_preview("s-1", me));
    CHECK_EQ(why(w.app->preview(a.id).error()), std::string("not-found"));
    CHECK_EQ(w.last("gameplay.appearance.preview_ended").find("reason")->as_string(), std::string("replaced"));
    CHECK_EQ(w.app->preview_of_owner("s-2")->id, b.id);
    // Each change counts: the version orders notices of one preview.
    CHECK_EQ(a2.version, 1);
    CHECK_EQ(val(w.app->update_preview(a2.id, Value::map({{"items", Value::map({{"hat", "hat.cap"}})}}))).version, 2);
    CHECK_EQ(val(w.app->set_preview_view(a2.id, Value::map({{"camera", "body"}}))).version, 3);
    // Capacity (a2 and b are open).
    CHECK_EQ(why(w.app->begin_preview("s-4", "", Value("female")).error()), std::string("capacity"));
    // A disconnect ends the owner's preview; idle previews expire.
    w.app->forget_owner("s-2");
    CHECK_EQ(w.last("gameplay.appearance.preview_ended").find("reason")->as_string(), std::string("owner-left"));
    CHECK(!w.app->preview_of_owner("s-2"));
    CHECK(w.app->begin_preview("s-3", "", Value("female")).ok());
    w.now += 60'000;
    w.app->update();
    CHECK(!w.app->preview_of_owner("s-3"));
    CHECK_EQ(w.last("gameplay.appearance.preview_ended").find("reason")->as_string(), std::string("expired"));
    CHECK(!AppearanceService::create(*w.db, w.s->characters(), demo(), AppearanceConfig{0}).ok());
}

// ---- script bindings ----------------------------------------------------------------------------------

namespace {

const std::vector<std::string> kAll = {"appearance.read", "appearance.manage", "appearance.admin", "characters.read", "characters.manage"};

struct Script {
    TempDir res;
    std::unique_ptr<script::ResourceManager> rm;
    Status started;

    Script(World& w, const std::vector<std::string>& permissions, const std::string& code, SessionCoordinator* sessions = nullptr,
           Value config = Value(Value::Map{})) {
        std::string list;
        for (const auto& p : permissions) list += (list.empty() ? "\"" : ", \"") + p + "\"";
        res.write("look.case/resource.toml", "[resource]\nid = \"look.case\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\npermissions = [" + list + "]\n");
        res.write("look.case/main.lua", code);
        script::ManagerConfig mc;
        mc.resources_directory = res.path();
        mc.grant_to_all = permissions;
        mc.config_overrides["look.case"] = std::move(config);
        rm = val(script::ResourceManager::create(mc));
        BindingOptions bo;
        bo.sessions = sessions;
        CHECK(bind_gameplay(*rm, *w.s, bo).ok());
        CapabilityBindingOptions o;
        o.sessions = sessions;
        CHECK(bind_appearance(*rm, *w.app, o).ok());
        rm->discover();
        started = rm->start("look.case");
        if (!started) std::printf("  lua: %s\n", started.message().c_str());
    }
    ~Script() {
        if (rm) rm->stop_all();
    }
};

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

MSIX_TEST(scripts_customise_characters_through_msix_appearance) {
    World w;
    const auto me = w.character("Lua Look", doc("female"));
    const std::string code = "local me = msix.config.me\n" + std::string(R"(
local function code_of(ok, err) assert(not ok, 'expected an error'); return tostring(err):match('^([%a-]+):') end
local cat = msix.appearance.catalogue()
assert(#cat.models == 3 and #cat.etag == 16)
local female = msix.appearance.model({model = 'female'})
assert(female.preview.rotation and #female.slots == 11)
local page = msix.appearance.items({model = 'female', slot = 'top', character_id = me, limit = 2})
assert(page.total == 4 and #page.items == 2)
local shirts = msix.appearance.items({model = 'female', tag = 'police', character_id = me})
assert(shirts.total == 3 and shirts.items[1].allowed == false)
assert(msix.appearance.item({item_id = 'top.coat'}).covers[1] == 'jewellery')
assert(msix.appearance.validate({appearance = {schema = 2, model = 'female', items = {top = false}}}).reason == 'invalid')
assert(msix.appearance.validate({appearance = {schema = 2, model = 'female'}}).ok)
local rec = msix.appearance.get({character_id = me})
assert(rec.revision == 1 and rec.valid and rec.resolved.items.top.item == 'top.tshirt')
rec = msix.appearance.update({character_id = me, patch = {parameters = {['face.jaw_width'] = 0.4}, items = {hat = 'hat.cap'}}})
assert(rec.revision == 2 and rec.resolved.parameters['face.jaw_width'] == 0.4)
assert(code_of(pcall(msix.appearance.set, {character_id = me, appearance = {schema = 2, model = 'female'}, expected_revision = 1})) == 'stale')
assert(code_of(pcall(msix.appearance.update, {character_id = me, patch = {items = {top = 'top.police_shirt'}}})) == 'restricted')
msix.appearance.grant({character_id = me, tag = 'police'})
assert(msix.appearance.may_wear({character_id = me, item_id = 'top.police_shirt'}))
rec = msix.appearance.update({character_id = me, patch = {preset = 'police_patrol'}})
msix.appearance.outfits.save_current({character_id = me, name = 'uniform'})
assert(#msix.characters.outfits.list({character_id = me}) == 1)
msix.appearance.update({character_id = me, patch = {preset = false, items = {top = 'top.hoodie', legs = 'legs.jeans', shoes = 'shoes.sneakers', hat = false}}})
rec = msix.appearance.outfits.apply({character_id = me, name = 'uniform'})
assert(rec.resolved.items.top.item == 'top.police_shirt')
msix.appearance.revoke({character_id = me, tag = 'police'})
assert(#msix.appearance.entitlements({character_id = me}) == 0)
rec = msix.appearance.outfits.wear({character_id = me, outfit = {schema = 2, model = 'female', items = {top = 'top.coat'}}})
assert(rec.resolved.items.top.item == 'top.coat' and rec.resolved.items.hat == nil and rec.resolved.items.legs.item == 'legs.jeans')
-- previews
local p = msix.appearance.preview.begin({owner = 's-lua', character_id = me})
p = msix.appearance.preview.update({preview_id = p.preview_id, patch = {parameters = {['skin.tone'] = 5}}})
p = msix.appearance.preview.view({preview_id = p.preview_id, camera = 'face', heading = 90})
assert(p.view.camera == 'face' and msix.appearance.preview.get({owner = 's-lua'}).preview_id == p.preview_id)
rec = msix.appearance.preview.commit({preview_id = p.preview_id})
assert(rec.resolved.parameters['skin.tone'] == 5)
assert(msix.appearance.preview.get({owner = 's-lua'}) == nil)
local d = msix.appearance.preview.begin({owner = 's-new', base = 'male'})
assert(d.appearance.model == 'male')
msix.appearance.preview.cancel({preview_id = d.preview_id})
-- migration and defaults
local m = msix.appearance.migrate({appearance = {schema = 1, archetype = 'male', skin_tone = 1}})
assert(m.appearance.parameters['skin.tone'] == 1)
assert(msix.appearance.default({model = 'male'}).resolved.items.hair.item == 'hair.short')
-- force needs nothing more here: this resource holds appearance.admin
msix.appearance.update({character_id = me, patch = {items = {hat = 'hat.police_cap'}}, force = true})
)");
    Script s(w, kAll, code, nullptr, Value::map({{"me", me}}));
    CHECK(s.started.ok());
}

MSIX_TEST(scripts_need_the_appearance_permissions_and_a_session) {
    World w;
    const auto me = w.character("Perm Look", doc("female"));
    const auto idle = w.character("Idle Look", doc("male"));
    SyntheticIdentityProvider idp(true);
    auto sessions = val(SessionCoordinator::create(*w.s, idp));
    CHECK(sessions->connect("s-1", "synthetic:perm-look").ok());
    CHECK(sessions->select_character("s-1", me).ok());
    // Read only: no changes, no force.
    const std::string reader = "local me = msix.config.me\n" + std::string(R"(
assert(msix.appearance.get({character_id = me}).revision == 1)
assert(not pcall(msix.appearance.update, {character_id = me, patch = {items = {hat = 'hat.cap'}}}))
assert(not pcall(msix.appearance.grant, {character_id = me, tag = 'police'}))
)");
    Script r(w, {"appearance.read"}, reader, sessions.get(), Value::map({{"me", me}}));
    CHECK(r.started.ok());
    // Manage without admin: changes for characters in a session only, and no force.
    const std::string manager = "local me, idle = msix.config.me, msix.config.idle\n" + std::string(R"(
local function code_of(ok, err) assert(not ok, 'expected an error'); return tostring(err):match('^([%a-]+):') end
assert(msix.appearance.update({character_id = me, patch = {items = {hat = 'hat.cap'}}}).revision == 2)
assert(code_of(pcall(msix.appearance.update, {character_id = idle, patch = {items = {hat = 'hat.cap'}}})) == 'no-session')
assert(code_of(pcall(msix.appearance.update, {character_id = me, patch = {}, force = true})) == 'restricted')
local p = msix.appearance.preview.begin({owner = 'preview-of-idle', character_id = idle})
assert(code_of(pcall(msix.appearance.preview.commit, {preview_id = p.preview_id})) == 'no-session')
msix.on('gameplay.character.appearance_changed', function(e) assert(e.session == 's-1' and e.revision >= 2) end)
)");
    Script m(w, {"appearance.read", "appearance.manage"}, manager, sessions.get(), Value::map({{"me", me}, {"idle", idle}}));
    CHECK(m.started.ok());
    CHECK_EQ(item_in(val(w.app->get(me)).resolved, "hat"), std::string("hat.cap"));
    CHECK_EQ(val(w.app->get(idle)).revision, 1);
}

MSIX_TEST(appearance_documentation_index_matches_the_registered_functions) {
    const std::string text = read_file(fs::path(MSIX_SOURCE_DIR) / "docs" / "gameplay" / "appearance.json");
    std::vector<std::string> names;
    for (std::size_t p = 0; (p = text.find("\"name\": \"msix.appearance.", p)) != std::string::npos;) {
        p += 9;
        names.push_back(text.substr(p, text.find('"', p) - p));
    }
    CHECK(names.size() >= 23u);
    std::string lua = "local listed = {}\n";
    for (const auto& n : names) lua += "assert(type(" + n + ") == 'function', '" + n + " missing'); listed['" + n + "'] = true\n";
    lua += "local function walk(prefix, t)\n"
           "  for k, v in pairs(t) do\n"
           "    local name = prefix .. '.' .. k\n"
           "    if type(v) == 'table' then walk(name, v)\n"
           "    elseif type(v) == 'function' then assert(listed[name], name .. ' is not in appearance.json') end\n"
           "  end\n"
           "end\n"
           "walk('msix.appearance', msix.appearance)\n";
    World w;
    Script s(w, kAll, lua);
    CHECK(s.started.ok());
    // The JSON schemas and the index parse.
    for (const char* f : {"docs/gameplay/appearance.json", "schemas/appearance.v2.schema.json", "schemas/appearance-catalogue.v1.schema.json"})
        CHECK(detail::from_json(read_file(fs::path(MSIX_SOURCE_DIR) / f), 4 * 1024 * 1024, 64).ok());
}

MSIX_TEST(appearance_documentation_examples_run) {
    const auto examples = lua_examples(fs::path(MSIX_SOURCE_DIR) / "docs" / "gameplay" / "APPEARANCE.md");
    CHECK(examples.size() >= 5u);
    for (const auto& [name, code] : examples) {
        World w;
        const auto me = val(w.s->characters().create(w.account("doc"), "Doc Look", doc("female"))).id;
        SyntheticIdentityProvider idp(true);
        auto sessions = val(SessionCoordinator::create(*w.s, idp));
        CHECK(sessions->connect("s-doc", "synthetic:doc").ok());
        CHECK(sessions->select_character("s-doc", me).ok());
        const std::string prelude = "local me, session = msix.config.me, msix.config.session\n";
        Script s(w, kAll, prelude + code, sessions.get(), Value::map({{"me", me}, {"session", "s-doc"}}));
        if (!s.started) std::printf("  example '%s' failed\n", name.c_str());
        CHECK(s.started.ok());
    }
}
