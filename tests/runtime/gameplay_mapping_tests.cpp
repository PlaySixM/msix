// Unit tests for sdk/json.hpp and sdk/gameplay_mapping.hpp (C003 phase 4). A hand-built runtime
// catalogue covers roles SynthApp does not offer (texture variants, integer face shapes, tattoos).
#include "msix/runtime/sdk/gameplay_mapping.hpp"

#include <clocale>
#include <cmath>
#include <cstdio>
#include <string>

using namespace msix::rt;
namespace gm = msix::rt::gameplay;

namespace {

int g_fail = 0, g_checks = 0;
#define CHECK(c)                                                                                                      \
    do {                                                                                                              \
        ++g_checks;                                                                                                   \
        if (!(c)) {                                                                                                   \
            ++g_fail;                                                                                                 \
            std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #c);                                                \
        }                                                                                                             \
    } while (0)

bool parses(std::string_view s) {
    json::Value v;
    json::ParseError e;
    return json::parse(s, v, e);
}

void test_json() {
    CHECK(parses("{\"a\":[1,2.5,-0.5e3,true,false,null,\"x\\u00e9\\ud83d\\ude00\"]}")); // escapes, a pair
    json::Value pair;
    json::ParseError pair_err;
    CHECK(json::parse("[\"\\ud83d\\ude00\"]", pair, pair_err) && pair.array()[0].string() == "\xF0\x9F\x98\x80");
    CHECK(!parses(R"({"a":1,"a":2})"));        // duplicate key
    CHECK(!parses(R"({"a":1,})"));             // trailing comma
    CHECK(!parses(R"([01])"));                 // leading zero
    CHECK(!parses("[\"\\ud83d\"]"));           // unpaired surrogate
    CHECK(!parses("[\"\xC0\xAF\"]"));          // overlong UTF-8
    CHECK(!parses("[\"\xED\xA0\x80\"]"));      // encoded surrogate
    CHECK(!parses("[\"a\nb\"]"));              // raw control character
    CHECK(!parses(R"({"a":1} x)"));            // trailing characters
    CHECK(!parses(R"(// comment
{})"));
    CHECK(!parses("[1e999]"));                 // out of range
    std::string deep(40, '[');
    deep += std::string(40, ']');
    CHECK(!parses(deep));                      // depth limit
    json::Value v;
    json::ParseError e;
    CHECK(!json::parse(std::string(100, ' ') + "{}", v, e, json::Limits{64, 8})); // size limit
    CHECK(json::parse(R"({"n":3,"f":3.5})", v, e) && v.find("n")->is_integer() && !v.find("f")->is_integer());
    std::string q;
    json::quote(q, "a\"b\\c\x01");
    CHECK(q == "\"a\\\"b\\\\c\\u0001\"");
    CHECK(json::pointer_token("a/b~c") == "a~1b~0c");
}

gm::RuntimeCatalogue catalogue() {
    gm::RuntimeCatalogue c;
    gm::ArchetypeInfo a;
    a.id = "rt.person";
    auto param = [&](const char* id, std::uint32_t kind, double mn, double mx, std::vector<std::string> opts = {}) {
        gm::ParamInfo p;
        p.id = id;
        p.kind = kind;
        p.min = mn;
        p.max = mx;
        p.options = std::move(opts);
        a.params.push_back(p);
    };
    param("skin", MSIX_RT_PARAM_OPTION, 0, 0, {"s0", "s1", "s2"});
    param("eyes", MSIX_RT_PARAM_COLOR, 0, 0);
    param("mother", MSIX_RT_PARAM_INTEGER, 0, 20);
    param("father", MSIX_RT_PARAM_INTEGER, 0, 30);
    param("mix", MSIX_RT_PARAM_SCALAR, 0, 1);
    param("jaw", MSIX_RT_PARAM_MORPH, 0, 2);
    param("torso", MSIX_RT_PARAM_COMPONENT, 0, 0, {"t0", "t1"});
    param("torso.tex", MSIX_RT_PARAM_INTEGER, 0, 5);
    param("hat", MSIX_RT_PARAM_ACCESSORY, 0, 0, {"h0"});
    param("ink.arm", MSIX_RT_PARAM_OPTION, 0, 0, {"col/a", "col/b"});
    c.archetypes.push_back(a);
    c.places.push_back({"inst.room", MSIX_RT_PLACE_INSTANCE_TEMPLATE,
                        MSIX_RT_PLACE_AVAILABLE | MSIX_RT_PLACE_ENTERABLE | MSIX_RT_PLACE_INSTANCEABLE, 4});
    return c;
}

gm::AppearanceBinding binding() {
    gm::AppearanceBinding b;
    b.archetypes = {{"person", "rt.person"}};
    gm::ArchetypeBinding ab;
    ab.skin_tone = "skin";
    ab.eye_color = "eyes";
    ab.palettes["eyes"] = {{0.1, 0.2, 0.3}, {0.4, 0.5, 0.6}};
    ab.face_mother = "mother";
    ab.face_father = "father";
    ab.face_mix = "mix";
    ab.face_morphs = {{"jaw", "jaw"}};
    ab.clothing = {{"torso", {"torso", "torso.tex"}}};
    ab.accessories = {{"hat", {"hat", ""}}};
    ab.tattoo_zones = {{"arm", "ink.arm"}};
    b.by_runtime_archetype["rt.person"] = ab;
    return b;
}

void test_mapping() {
    const auto c = catalogue();
    const auto b = binding();
    {
        const auto probs = gm::check_binding(b, c); // only the A006 gap: opacity is not bound (G-7)
        CHECK(probs.size() == 1 && probs[0].role == "facial_hair_opacity");
    }
    const auto k = gm::derive_capabilities(b, c, "person");
    CHECK(k.skin_tones == 3 && k.eye_colors == 2 && k.face_shapes == 21 && k.max_tattoos == 1);
    CHECK(k.clothing.at("torso").max_drawable == 1 && k.clothing.at("torso").max_texture == 5);
    const std::string caps = gm::capabilities_json(k);
    json::Value cv;
    json::ParseError pe;
    CHECK(json::parse(caps, cv, pe) && cv.find("schema")->number() == 1); // valid JSON out

    auto t = gm::translate_appearance(
        R"({"schema":1,"archetype":"person","skin_tone":2,"eye_color":1,
            "face":{"shape":{"mother":20,"father":3,"mix":0.25},"morphs":{"jaw":-1}},
            "clothing":[{"slot":"torso","drawable":1,"texture":5}],
            "tattoos":[{"zone":"arm","collection":"col","overlay":"b"}]})",
        b, c);
    CHECK(t.ok());
    auto find = [&](const char* p) -> const gm::AppearanceTranslation::Item* {
        for (auto& i : t.items)
            if (i.param == p)
                return &i;
        return nullptr;
    };
    CHECK(find("skin") && find("skin")->text == "s2");
    CHECK(find("eyes") && find("eyes")->value.type == MSIX_RT_VALUE_VEC3 && find("eyes")->value.as.v.z == 0.6);
    CHECK(find("mother") && find("mother")->value.as.i == 20);
    CHECK(find("mix") && find("mix")->value.as.f == 0.25);
    CHECK(find("jaw") && find("jaw")->value.as.f == 0.0); // -1 -> min of [0, 2]
    CHECK(find("torso.tex") && find("torso.tex")->value.as.i == 5);
    CHECK(find("ink.arm") && find("ink.arm")->text == "col/b");
    CHECK(find("hat") && find("hat")->value.type == MSIX_RT_VALUE_NULL); // unlisted accessory removed
    const auto abi = t.abi();
    CHECK(abi.size() == t.items.size() && std::string(abi[0].param.data, abi[0].param.size) == t.items[0].param);

    // Rejections with paths; strict empties everything, lenient keeps the valid values.
    const char* bad = R"({"schema":1,"archetype":"person","skin_tone":3,"face":{"shape":{"mother":21}},
        "clothing":[{"slot":"torso","drawable":0,"texture":6},{"slot":"torso","drawable":1}],
        "tattoos":[{"zone":"arm","collection":"col","overlay":"zzz"},{"zone":"leg","collection":"c","overlay":"o"}],
        "eye_color":0, "colour":1})";
    auto s = gm::translate_appearance(bad, b, c);
    CHECK(!s.ok() && s.items.empty());
    auto has = [&](const gm::AppearanceTranslation& x, const char* path, const char* why) {
        for (auto& r : x.rejected)
            if (r.path == path && r.reason.rfind(why, 0) == 0)
                return true;
        return false;
    };
    CHECK(has(s, "/skin_tone", "out of range"));
    CHECK(has(s, "/face/shape/mother", "out of range"));
    CHECK(has(s, "/clothing/0/texture", "out of range"));
    CHECK(has(s, "/clothing/1/slot", "duplicate"));
    CHECK(has(s, "/tattoos/0", "unknown"));
    CHECK(has(s, "/tattoos/1", "unsupported"));
    CHECK(has(s, "/colour", "invalid"));
    gm::TranslateOptions lenient;
    lenient.strict = false;
    auto l = gm::translate_appearance(bad, b, c, lenient);
    CHECK(!l.ok() && !l.items.empty()); // eye_color 0 and torso drawable 0 survive

    // Whole-document refusals.
    CHECK(!gm::translate_appearance(R"({"schema":2,"archetype":"person"})", b, c).ok());
    CHECK(!gm::translate_appearance(R"({"schema":1,"archetype":"alien"})", b, c).ok());
    CHECK(!gm::translate_appearance(R"([1,2])", b, c).ok());
    CHECK(!gm::translate_appearance(std::string(17000, ' '), b, c).ok());

    // A binding to a parameter of the wrong kind is reported and treated as unsupported.
    auto wrong = b;
    wrong.by_runtime_archetype["rt.person"].hair_style = "mix"; // a SCALAR cannot be a style
    CHECK(gm::check_binding(wrong, c).size() == 3); // wrong kind, bound twice ("mix"), G-7 gap
    CHECK(!gm::translate_appearance(R"({"schema":1,"archetype":"person","hair":{"style":0}})", wrong, c).ok());

    // Properties.
    gm::InteriorBinding ib;
    ib.interiors = {{"interior.room", "inst.room"}};
    const char* def = R"({"id":"p.1","kind":"house","interior_id":"interior.room","instance_mode":"per_visitor",
                          "entry":{"x":1,"y":2,"z":3,"heading":90}})";
    auto e1 = gm::translate_property(def, "property:p.1:visitor:c-1", ib, c);
    auto e2 = gm::translate_property(def, "property:p.1:visitor:c-2", ib, c);
    CHECK(e1.ok() && e2.ok() && e1.instance != e2.instance && e1.instance != 0 && e1.isolated);
    CHECK(e1.instance == gm::instance_key("property:p.1:visitor:c-1").value()); // deterministic on every client
    CHECK(e1.arrival.position.y == 2.0);
    CHECK(!gm::translate_property(def, "property:p.1:owner:c-1", ib, c).ok()); // wrong shape for the mode
    CHECK(!gm::translate_property(def, "property:p.2:visitor:c-1", ib, c).ok()); // another property's id
    CHECK(!gm::translate_property(R"({"id":"p.1","interior_id":"interior.room","instance_mode":"per_visitor",
                                      "entry":{"x":1e9,"y":0,"z":0}})",
                                  "property:p.1:visitor:c-1", ib, c)
               .ok());
    CHECK(!gm::translate_property(R"({"id":"p.1","interior_id":"interior.room","instance_mode":"lobby"})", "property:p.1", ib, c)
               .ok());
}

// Regressions for the C003 audit findings (mapping side).
void test_audit_regressions() {
    auto c = catalogue();
    auto b = binding();
    auto& ab = b.by_runtime_archetype["rt.person"];

    // H1: one A006 hair_colors count gates hair.color, hair.highlight and facial_hair.color.
    ab.hair_color = "skin"; // 3 options
    CHECK(gm::derive_capabilities(b, c, "person").hair_colors == 0); // highlight, facial colour unbound
    bool reported = false;
    for (auto& p : gm::check_binding(b, c))
        reported |= p.role == "hair_colors";
    CHECK(reported);
    ab.hair_highlight = "eyes";    // palette of 2
    ab.facial_hair_color = "eyes"; // (bound twice: reported, but counts still computed)
    CHECK(gm::derive_capabilities(b, c, "person").hair_colors == 2); // the smallest of 3, 2, 2
    ab.hair_color.clear();
    ab.hair_highlight.clear();
    ab.facial_hair_color.clear();

    // M1: tattoos: one per zone here, A006 only limits the total.
    CHECK(gm::derive_capabilities(b, c, "person").max_tattoos == 1);

    // M4: numbers parse the same under a decimal-comma locale.
    const char* old = std::setlocale(LC_NUMERIC, nullptr);
    const std::string saved = old ? old : "C";
    std::setlocale(LC_NUMERIC, "de-DE");
    json::Value v;
    json::ParseError e;
    CHECK(json::parse("[0.25, -1.5e2]", v, e) && v.array()[0].number() == 0.25 && v.array()[1].number() == -150.0);
    std::setlocale(LC_NUMERIC, saved.c_str());

    // L2: known-answer SHA-256("abc") = ba7816bf 8f01cfea ...: first 8 bytes, little-endian.
    CHECK(gm::instance_key("abc").value() == 0xeacf018fbf1678baull);

    // L1, L7, M3: instance id suffix, shared isolation flag, entry.world.
    gm::InteriorBinding ib;
    ib.interiors = {{"interior.room", "inst.room"}};
    const char* visitor = R"({"id":"p.1","interior_id":"interior.room","instance_mode":"per_visitor"})";
    CHECK(!gm::translate_property(visitor, "property:p.1:visitor:", ib, c).ok());       // empty suffix
    CHECK(gm::translate_property(visitor, "property:p.1:visitor:a", ib, c).ok());       // one character
    CHECK(!gm::translate_property(visitor, "property:p.1:visitor:a/b", ib, c).ok());    // bad character
    auto shared = gm::translate_property(R"({"id":"p.2","interior_id":"interior.room","instance_mode":"shared"})",
                                         "property:p.2", ib, c);
    CHECK(shared.ok() && !shared.isolated);
    CHECK(!gm::translate_property(R"({"id":"p.1","interior_id":"interior.room","instance_mode":"per_visitor",
                                      "entry":{"x":0,"y":0,"z":0,"world":3}})",
                                  "property:p.1:visitor:a", ib, c)
               .ok());
    CHECK(gm::translate_property(R"({"id":"p.1","interior_id":"interior.room","instance_mode":"per_visitor",
                                     "entry":{"x":0,"y":0,"z":0,"world":0}})",
                                 "property:p.1:visitor:a", ib, c)
              .ok());

    // L3: a provider range that is not finite or not ordered is treated as not offered.
    auto bad = c;
    for (auto& p : bad.archetypes[0].params)
        if (p.id == "mix")
            p.max = std::nan("");
    CHECK(!gm::translate_appearance(R"({"schema":1,"archetype":"person","face":{"shape":{"mix":0.5}}})", b, bad).ok());

    // L5: a parameter bound to two roles is reported.
    auto twice = b;
    twice.by_runtime_archetype["rt.person"].eye_color = "skin"; // skin_tone uses it too
    bool dup = false;
    for (auto& p : gm::check_binding(twice, c))
        dup |= p.problem == "parameter bound to more than one role";
    CHECK(dup);
    // L5: an invalid accessories list removes nothing in lenient mode.
    gm::TranslateOptions lenient;
    lenient.strict = false;
    auto l = gm::translate_appearance(R"({"schema":1,"archetype":"person","skin_tone":0,"accessories":7})", b, c, lenient);
    bool cleared = false;
    for (auto& i : l.items)
        cleared |= i.param == "hat";
    CHECK(!cleared);

    // L8: signed values keep the provider's neutral default (0 -> default, -1 -> min, 1 -> max).
    auto neutral = c;
    for (auto& p : neutral.archetypes[0].params)
        if (p.id == "jaw")
            p.default_value = 1.5; // range [0, 2]
    auto n = gm::translate_appearance(R"({"schema":1,"archetype":"person","face":{"morphs":{"jaw":0}}})", b, neutral);
    CHECK(n.ok() && n.items.size() >= 1 && n.items[0].param == "jaw" && n.items[0].value.as.f == 1.5);
    auto lo = gm::translate_appearance(R"({"schema":1,"archetype":"person","face":{"morphs":{"jaw":-1}}})", b, neutral);
    CHECK(lo.ok() && lo.items[0].value.as.f == 0.0);
}

} // namespace

int main() {
    test_json();
    test_mapping();
    test_audit_regressions();
    std::printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
