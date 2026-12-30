// MSix runtime SDK: mapping persistent gameplay data (the gameplay schemas) onto runtime
// capability contracts (msix.character, msix.world.places). Header-only, C++20, Windows (SHA-256
// via BCrypt). Normative description: docs/runtime/GAMEPLAY_RUNTIME_MAPPING.md.
//
//   A006 appearance.v1 document  --translate_appearance-->  msix_rt_appearance_value[] + rejections
//   runtime catalogue + binding  --capabilities_json----->  A006 capabilities.v1 document
//   A006 property definition     --translate_property---->  place id, instance key, arrival pose
//
// Nothing is guessed: every A006 role reaches a runtime parameter only through an explicit
// binding written by the adapter author for that runtime, and the binding is checked against
// what the provider actually enumerates. Anything unbound, unsupported or out of range is
// rejected with its JSON path ("unsupported: /tattoos/0"), never silently dropped or clamped.
#pragma once

#include "msix/runtime/msix_rt_abi_character.h"
#include "msix/runtime/msix_rt_abi_provisional.h"
#include "msix/runtime/sdk/consumer.hpp"
#include "msix/runtime/sdk/errors.hpp"
#include "msix/runtime/sdk/json.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace msix::rt::gameplay {

// ---- runtime catalogue (what the provider offers) ------------------------------------------

struct ParamInfo {
    std::string id, group;
    std::uint32_t kind = 0, flags = 0;
    double min = 0, max = 0, default_value = 0;
    std::vector<std::string> options; ///< OPTION, COMPONENT, ACCESSORY: ids in provider order
};

struct ArchetypeInfo {
    std::string id;
    std::uint32_t features = 0;
    std::vector<ParamInfo> params;
    [[nodiscard]] const ParamInfo* find(std::string_view p) const {
        for (auto& x : params)
            if (x.id == p)
                return &x;
        return nullptr;
    }
};

struct PlaceInfo {
    std::string id;
    std::uint32_t kind = 0, flags = 0, capacity = 0;
};

struct RuntimeCatalogue {
    std::vector<ArchetypeInfo> archetypes;
    std::vector<PlaceInfo> places;
    [[nodiscard]] const ArchetypeInfo* archetype(std::string_view id) const {
        for (auto& a : archetypes)
            if (a.id == id)
                return &a;
        return nullptr;
    }
    [[nodiscard]] const PlaceInfo* place(std::string_view id) const {
        for (auto& p : places)
            if (p.id == id)
                return &p;
        return nullptr;
    }
};

/// Reads archetypes, parameters, options and places through the ABI (two-call enumeration).
/// Either table may be null. [presentation]
[[nodiscard]] inline Result<RuntimeCatalogue> read_catalogue(const msix_rt_character_api* chr,
                                                             const msix_rt_places_api* places) {
    RuntimeCatalogue c;
    auto sv = [](msix_rt_string_view v) { return std::string(v.data ? v.data : "", v.data ? v.size : 0); };
    if (chr) {
        std::uint32_t n = 0;
        if (failed(chr->enumerate_archetypes(chr->self, nullptr, 0, sizeof(msix_rt_character_archetype_info), &n)))
            return Status(Errc::internal, "enumerate_archetypes");
        std::vector<msix_rt_character_archetype_info> as(n);
        for (auto& a : as)
            a.struct_size = sizeof(a);
        if (n && failed(chr->enumerate_archetypes(chr->self, as.data(), n, sizeof(as[0]), &n)))
            return Status(Errc::internal, "enumerate_archetypes");
        as.resize(n);
        for (auto& a : as) {
            ArchetypeInfo ai;
            ai.id = sv(a.id);
            ai.features = a.features;
            std::uint32_t pn = 0;
            if (failed(chr->enumerate_parameters(chr->self, a.id, nullptr, 0, sizeof(msix_rt_appearance_param_info), &pn)))
                return Status(Errc::internal, "enumerate_parameters");
            std::vector<msix_rt_appearance_param_info> ps(pn);
            for (auto& p : ps)
                p.struct_size = sizeof(p);
            if (pn && failed(chr->enumerate_parameters(chr->self, a.id, ps.data(), pn, sizeof(ps[0]), &pn)))
                return Status(Errc::internal, "enumerate_parameters");
            ps.resize(pn);
            for (auto& p : ps) {
                ParamInfo pi;
                pi.id = sv(p.id);
                pi.group = sv(p.group);
                pi.kind = p.kind;
                pi.flags = p.flags;
                pi.min = p.min;
                pi.max = p.max;
                pi.default_value = p.default_value;
                if (p.option_count) {
                    std::uint32_t on = 0;
                    if (failed(chr->enumerate_options(chr->self, a.id, p.id, nullptr, 0,
                                                      sizeof(msix_rt_appearance_option_info), &on)))
                        return Status(Errc::internal, "enumerate_options");
                    std::vector<msix_rt_appearance_option_info> os(on);
                    for (auto& o : os)
                        o.struct_size = sizeof(o);
                    if (on && failed(chr->enumerate_options(chr->self, a.id, p.id, os.data(), on, sizeof(os[0]), &on)))
                        return Status(Errc::internal, "enumerate_options");
                    os.resize(on);
                    for (auto& o : os)
                        pi.options.push_back(sv(o.id));
                }
                ai.params.push_back(std::move(pi));
            }
            c.archetypes.push_back(std::move(ai));
        }
    }
    if (places) {
        std::uint32_t n = 0;
        if (failed(places->enumerate_places(places->self, nullptr, 0, sizeof(msix_rt_place_info), &n)))
            return Status(Errc::internal, "enumerate_places");
        std::vector<msix_rt_place_info> ps(n);
        for (auto& p : ps)
            p.struct_size = sizeof(p);
        if (n && failed(places->enumerate_places(places->self, ps.data(), n, sizeof(ps[0]), &n)))
            return Status(Errc::internal, "enumerate_places");
        ps.resize(n);
        for (auto& p : ps)
            c.places.push_back(PlaceInfo{sv(p.id), p.kind, p.flags, p.capacity});
    }
    return c;
}

// ---- binding (written by the adapter author, per runtime) -----------------------------------

/// A palette: index -> linear RGB in [0, 1]. Needed only when a palette role (skin tone, eye or
/// hair colour) binds to a COLOR parameter; for an OPTION parameter the option order is the palette.
using Palette = std::vector<std::array<double, 3>>;

struct SlotBinding {
    std::string component; ///< COMPONENT (clothing) or ACCESSORY parameter: drawable = option index
    std::string texture;   ///< optional INTEGER parameter: texture variant; empty = only texture 0
};

/// How one runtime archetype realises A006 roles. An empty string means "not supported".
struct ArchetypeBinding {
    std::string skin_tone, eye_color, hair_style, hair_color, hair_highlight;
    std::string facial_hair_style, facial_hair_color, facial_hair_opacity;
    std::string face_mother, face_father, face_mix;
    std::map<std::string, std::string> face_morphs; ///< A006 morph name -> MORPH/SCALAR parameter
    std::map<std::string, std::string> body;        ///< A006 body name -> SCALAR/MORPH parameter
    std::map<std::string, SlotBinding> clothing;    ///< A006 slot -> component (+ texture)
    std::map<std::string, SlotBinding> accessories; ///< A006 slot -> accessory (+ texture)
    std::map<std::string, std::string> tattoo_zones; ///< A006 zone -> OPTION parameter ("collection/overlay")
    std::map<std::string, Palette> palettes;        ///< COLOR parameter id -> palette
};

struct AppearanceBinding {
    /// A006 archetype name -> runtime archetype id, and how that runtime archetype is bound.
    std::map<std::string, std::string> archetypes;
    std::map<std::string, ArchetypeBinding> by_runtime_archetype;
    std::vector<std::string> extensions; ///< A006 extension namespaces this adapter understands
};

struct BindingProblem {
    std::string archetype, role, problem;
};

namespace detail {

// Provider ranges are checked before use: finite, ordered, and (for indices) small enough that
// the casts below are defined. A parameter that fails is treated as not offered.
inline bool range_ok(const ParamInfo& p) {
    return std::isfinite(p.min) && std::isfinite(p.max) && p.min <= p.max;
}
inline bool integer_index_ok(const ParamInfo& p) { // INTEGER usable as 0..max
    return p.kind == MSIX_RT_PARAM_INTEGER && range_ok(p) && p.min <= 0 && p.max >= 0 && p.max < 2147483647.0;
}
inline bool palette_kind(const ParamInfo& p, const ArchetypeBinding& b) {
    return p.kind == MSIX_RT_PARAM_OPTION || (p.kind == MSIX_RT_PARAM_COLOR && b.palettes.count(p.id));
}
inline bool style_kind(const ParamInfo& p) {
    return p.kind == MSIX_RT_PARAM_OPTION || p.kind == MSIX_RT_PARAM_COMPONENT || p.kind == MSIX_RT_PARAM_ACCESSORY;
}
inline bool unit_kind(const ParamInfo& p) {
    return (p.kind == MSIX_RT_PARAM_SCALAR || p.kind == MSIX_RT_PARAM_MORPH) && range_ok(p) &&
           std::isfinite(p.default_value);
}
inline bool index_kind(const ParamInfo& p) { return p.kind == MSIX_RT_PARAM_OPTION || integer_index_ok(p); }

/// Number of palette entries / options / indices a role parameter offers (0 = unsupported).
inline std::uint32_t count_of(const ParamInfo& p, const ArchetypeBinding& b) {
    if (p.kind == MSIX_RT_PARAM_COLOR) {
        auto it = b.palettes.find(p.id);
        return it == b.palettes.end() ? 0u : static_cast<std::uint32_t>(it->second.size());
    }
    if (p.kind == MSIX_RT_PARAM_INTEGER)
        return integer_index_ok(p) ? static_cast<std::uint32_t>(p.max) + 1u : 0u;
    return static_cast<std::uint32_t>(p.options.size());
}

/// The bound parameter if it exists on the archetype and has an acceptable kind.
template <typename Pred>
const ParamInfo* bound(const ArchetypeInfo& a, const std::string& id, Pred ok) {
    if (id.empty())
        return nullptr;
    const ParamInfo* p = a.find(id);
    return (p && ok(*p)) ? p : nullptr;
}

} // namespace detail

/// Reports binding entries that name parameters the provider does not offer, or whose kind
/// cannot carry the role. Those roles are treated as unsupported.
[[nodiscard]] inline std::vector<BindingProblem> check_binding(const AppearanceBinding& b, const RuntimeCatalogue& c) {
    using namespace detail;
    std::vector<BindingProblem> out;
    for (auto& [name, rid] : b.archetypes)
        if (!c.archetype(rid))
            out.push_back({rid, "archetype " + name, "runtime archetype not offered"});
    for (auto& [rid, ab] : b.by_runtime_archetype) {
        const ArchetypeInfo* a = c.archetype(rid);
        if (!a) {
            out.push_back({rid, "", "runtime archetype not offered"});
            continue;
        }
        auto chk = [&](const char* role, const std::string& id, auto ok) {
            if (id.empty())
                return;
            const ParamInfo* p = a->find(id);
            if (!p)
                out.push_back({rid, role, "parameter " + id + " not offered"});
            else if (!ok(*p))
                out.push_back({rid, role, "parameter " + id + " has a kind that cannot carry this role"});
        };
        auto pal = [&](const ParamInfo& p) { return palette_kind(p, ab); };
        chk("skin_tone", ab.skin_tone, pal);
        chk("eye_color", ab.eye_color, pal);
        chk("hair_color", ab.hair_color, pal);
        chk("hair_highlight", ab.hair_highlight, pal);
        chk("facial_hair_color", ab.facial_hair_color, pal);
        chk("hair_style", ab.hair_style, style_kind);
        chk("facial_hair_style", ab.facial_hair_style, style_kind);
        chk("facial_hair_opacity", ab.facial_hair_opacity, unit_kind);
        chk("face_mix", ab.face_mix, unit_kind);
        chk("face_mother", ab.face_mother, index_kind);
        chk("face_father", ab.face_father, index_kind);
        for (auto& [n, id] : ab.face_morphs)
            chk(("face_morphs." + n).c_str(), id, unit_kind);
        for (auto& [n, id] : ab.body)
            chk(("body." + n).c_str(), id, unit_kind);
        for (auto& [n, s] : ab.clothing) {
            chk(("clothing." + n).c_str(), s.component, [](const ParamInfo& p) { return p.kind == MSIX_RT_PARAM_COMPONENT; });
            chk(("clothing." + n + ".texture").c_str(), s.texture,
                integer_index_ok);
        }
        for (auto& [n, s] : ab.accessories) {
            chk(("accessories." + n).c_str(), s.component, [](const ParamInfo& p) { return p.kind == MSIX_RT_PARAM_ACCESSORY; });
            chk(("accessories." + n + ".texture").c_str(), s.texture,
                integer_index_ok);
        }
        for (auto& [n, id] : ab.tattoo_zones)
            chk(("tattoo_zones." + n).c_str(), id, [](const ParamInfo& p) { return p.kind == MSIX_RT_PARAM_OPTION; });
        for (auto& [id, pal_rgb] : ab.palettes)
            for (auto& rgb : pal_rgb)
                for (double v : rgb)
                    if (!(v >= 0.0 && v <= 1.0)) {
                        out.push_back({rid, "palette " + id, "colour component outside [0, 1]"});
                        goto next_palette;
                    }
    next_palette:;
        // A006 has no capability that marks these unsupported: an unbound one means server-valid
        // documents that use it are rejected here (GAMEPLAY_RUNTIME_MAPPING G-7).
        if (ab.facial_hair_opacity.empty())
            out.push_back({rid, "facial_hair_opacity", "not bound; A006 cannot mark it unsupported (G-7)"});
        if (ab.face_mix.empty())
            out.push_back({rid, "face_mix", "not bound; A006 cannot mark it unsupported (G-7)"});
        // One A006 hair_colors count gates three roles: they must agree, or the count is 0.
        {
            std::uint32_t counts[3]{};
            const std::string* ids[3] = {&ab.hair_color, &ab.hair_highlight, &ab.facial_hair_color};
            for (int i = 0; i < 3; ++i)
                if (const ParamInfo* p = bound(*a, *ids[i], pal))
                    counts[i] = count_of(*p, ab);
            if (counts[0] != 0 && (counts[1] != counts[0] || counts[2] != counts[0]))
                out.push_back({rid, "hair_colors",
                               "hair colour, highlight and facial-hair colour differ; A006 has one count, so "
                               "hair_colors is the smallest (" +
                                   std::to_string(std::min({counts[0], counts[1], counts[2]})) + ") (G-7)"});
        }
        // A parameter bound to two roles would make a valid document report a duplicate.
        std::map<std::string, int> uses;
        for (const std::string* id :
             {&ab.skin_tone, &ab.eye_color, &ab.hair_style, &ab.hair_color, &ab.hair_highlight, &ab.facial_hair_style,
              &ab.facial_hair_color, &ab.facial_hair_opacity, &ab.face_mother, &ab.face_father, &ab.face_mix})
            if (!id->empty())
                ++uses[*id];
        for (auto* m : {&ab.face_morphs, &ab.body, &ab.tattoo_zones})
            for (auto& [n, id] : *m)
                ++uses[id];
        for (auto* m : {&ab.clothing, &ab.accessories})
            for (auto& [n, s] : *m) {
                ++uses[s.component];
                if (!s.texture.empty())
                    ++uses[s.texture];
            }
        for (auto& [id, n] : uses)
            if (n > 1)
                out.push_back({rid, id, "parameter bound to more than one role"});
    }
    return out;
}

// ---- capabilities.v1 ------------------------------------------------------------------------

struct Capabilities {
    std::vector<std::string> archetypes;
    std::uint32_t skin_tones = 0, eye_colors = 0, hair_styles = 0, hair_colors = 0, facial_hair_styles = 0,
                  face_shapes = 0, max_tattoos = 0;
    std::set<std::string> face_morphs, body_parameters, tattoo_zones, extensions;
    struct Range {
        std::uint32_t max_drawable = 0, max_texture = 0;
    };
    std::map<std::string, Range> clothing, accessories;
};

namespace detail {

inline Capabilities capabilities_of(const AppearanceBinding& b, const ArchetypeInfo& a, const ArchetypeBinding& ab) {
    Capabilities k;
    auto pal = [&](const std::string& id) {
        const ParamInfo* p = bound(a, id, [&](const ParamInfo& x) { return palette_kind(x, ab); });
        return p ? count_of(*p, ab) : 0u;
    };
    auto sty = [&](const std::string& id) {
        const ParamInfo* p = bound(a, id, style_kind);
        return p ? static_cast<std::uint32_t>(p->options.size()) : 0u;
    };
    k.skin_tones = pal(ab.skin_tone);
    k.eye_colors = pal(ab.eye_color);
    // A006 checks hair.color, hair.highlight AND facial_hair.color against this one count
    // (characters.cpp at 0697154): publish only what all three can take, so a server-valid
    // document is never refused here. An unbound role makes it 0 (audit C003, G-7).
    k.hair_colors = std::min({pal(ab.hair_color), pal(ab.hair_highlight), pal(ab.facial_hair_color)});
    k.hair_styles = sty(ab.hair_style);
    k.facial_hair_styles = sty(ab.facial_hair_style);
    const ParamInfo* mo = bound(a, ab.face_mother, index_kind);
    const ParamInfo* fa = bound(a, ab.face_father, index_kind);
    if (mo && fa)
        k.face_shapes = std::min(count_of(*mo, ab), count_of(*fa, ab));
    for (auto& [n, id] : ab.face_morphs)
        if (bound(a, id, unit_kind))
            k.face_morphs.insert(n);
    for (auto& [n, id] : ab.body)
        if (bound(a, id, unit_kind))
            k.body_parameters.insert(n);
    auto slots = [&](const std::map<std::string, SlotBinding>& m, std::uint32_t kind, std::map<std::string, Capabilities::Range>& out) {
        for (auto& [n, s] : m) {
            const ParamInfo* p = bound(a, s.component, [&](const ParamInfo& x) { return x.kind == kind; });
            if (!p || p->options.empty())
                continue;
            Capabilities::Range r{static_cast<std::uint32_t>(p->options.size() - 1), 0};
            if (const ParamInfo* t = bound(a, s.texture, integer_index_ok))
                r.max_texture = static_cast<std::uint32_t>(std::max(0.0, t->max));
            out[n] = r;
        }
    };
    slots(ab.clothing, MSIX_RT_PARAM_COMPONENT, k.clothing);
    slots(ab.accessories, MSIX_RT_PARAM_ACCESSORY, k.accessories);
    for (auto& [n, id] : ab.tattoo_zones)
        if (bound(a, id, [](const ParamInfo& x) { return x.kind == MSIX_RT_PARAM_OPTION; }))
            k.tattoo_zones.insert(n);
    // A006 limits only the total count, not tattoos per zone, and a zone takes one overlay here:
    // a total above 1 would let a server-valid document put two in one zone (refused). (G-4)
    k.max_tattoos = k.tattoo_zones.empty() ? 0u : 1u;
    k.extensions.insert(b.extensions.begin(), b.extensions.end());
    return k;
}

inline void intersect(Capabilities& acc, const Capabilities& k) {
    acc.skin_tones = std::min(acc.skin_tones, k.skin_tones);
    acc.eye_colors = std::min(acc.eye_colors, k.eye_colors);
    acc.hair_styles = std::min(acc.hair_styles, k.hair_styles);
    acc.hair_colors = std::min(acc.hair_colors, k.hair_colors);
    acc.facial_hair_styles = std::min(acc.facial_hair_styles, k.facial_hair_styles);
    acc.face_shapes = std::min(acc.face_shapes, k.face_shapes);
    acc.max_tattoos = std::min(acc.max_tattoos, k.max_tattoos);
    auto keep = [](std::set<std::string>& a, const std::set<std::string>& b) {
        for (auto it = a.begin(); it != a.end();)
            it = b.count(*it) ? std::next(it) : a.erase(it);
    };
    keep(acc.face_morphs, k.face_morphs);
    keep(acc.body_parameters, k.body_parameters);
    keep(acc.tattoo_zones, k.tattoo_zones);
    auto ranges = [](std::map<std::string, Capabilities::Range>& a, const std::map<std::string, Capabilities::Range>& b) {
        for (auto it = a.begin(); it != a.end();) {
            auto o = b.find(it->first);
            if (o == b.end()) {
                it = a.erase(it);
                continue;
            }
            it->second.max_drawable = std::min(it->second.max_drawable, o->second.max_drawable);
            it->second.max_texture = std::min(it->second.max_texture, o->second.max_texture);
            ++it;
        }
    };
    ranges(acc.clothing, k.clothing);
    ranges(acc.accessories, k.accessories);
}

} // namespace detail

/// What the runtime can apply for one A006 archetype name, or (empty name) for every bound
/// archetype at once: the intersection, which is all a flat capabilities.v1 document can say.
[[nodiscard]] inline Capabilities derive_capabilities(const AppearanceBinding& b, const RuntimeCatalogue& c,
                                                      std::string_view a006_archetype = {}) {
    Capabilities acc;
    bool first = true;
    for (auto& [name, rid] : b.archetypes) {
        if (!a006_archetype.empty() && name != a006_archetype)
            continue;
        const ArchetypeInfo* a = c.archetype(rid);
        auto it = b.by_runtime_archetype.find(rid);
        if (!a || it == b.by_runtime_archetype.end())
            continue;
        Capabilities k = detail::capabilities_of(b, *a, it->second);
        if (first) {
            acc = std::move(k);
            first = false;
        } else {
            detail::intersect(acc, k);
        }
        acc.archetypes.push_back(name);
    }
    return acc;
}

/// capabilities.v1 JSON (A006 schemas/capabilities.v1.schema.json). Zero counts are written as
/// 0 and empty lists as [], which A006 reads as "unsupported".
[[nodiscard]] inline std::string capabilities_json(const Capabilities& k) {
    std::string o = "{\"schema\":1,\"archetypes\":[";
    auto list = [&](auto& items) {
        bool f = true;
        for (auto& s : items) {
            if (!f)
                o += ',';
            f = false;
            json::quote(o, s);
        }
    };
    list(k.archetypes);
    o += "],\"skin_tones\":" + std::to_string(k.skin_tones) + ",\"eye_colors\":" + std::to_string(k.eye_colors) +
         ",\"hair_styles\":" + std::to_string(k.hair_styles) + ",\"hair_colors\":" + std::to_string(k.hair_colors) +
         ",\"facial_hair_styles\":" + std::to_string(k.facial_hair_styles) +
         ",\"face_shapes\":" + std::to_string(k.face_shapes) + ",\"face_morphs\":[";
    list(k.face_morphs);
    o += "],\"body_parameters\":[";
    list(k.body_parameters);
    auto slots = [&](const std::map<std::string, Capabilities::Range>& m) {
        o += '{';
        bool f = true;
        for (auto& [n, r] : m) {
            if (!f)
                o += ',';
            f = false;
            json::quote(o, n);
            o += ":{\"max_drawable\":" + std::to_string(r.max_drawable) + ",\"max_texture\":" + std::to_string(r.max_texture) + "}";
        }
        o += '}';
    };
    o += "],\"clothing\":";
    slots(k.clothing);
    o += ",\"accessories\":";
    slots(k.accessories);
    o += ",\"tattoo_zones\":[";
    list(k.tattoo_zones);
    o += "],\"max_tattoos\":" + std::to_string(k.max_tattoos) + ",\"extensions\":[";
    list(k.extensions);
    o += "]}";
    return o;
}

// ---- appearance translation ------------------------------------------------------------------

struct Rejection {
    std::string path;   ///< JSON Pointer into the A006 document ("/clothing/2/texture")
    std::string reason; ///< "unsupported", "out of range", "invalid", "unknown", "duplicate"
};

struct AppearanceTranslation {
    std::string runtime_archetype;
    struct Item {
        std::string param, path, text; ///< text backs STRING values
        msix_rt_value value{};
    };
    std::vector<Item> items;
    std::vector<Rejection> rejected;

    [[nodiscard]] bool ok() const noexcept { return rejected.empty(); }
    /// ABI values; views point into this object (valid while it lives and is not modified).
    [[nodiscard]] std::vector<msix_rt_appearance_value> abi() const& {
        std::vector<msix_rt_appearance_value> v;
        v.reserve(items.size());
        for (auto& it : items) {
            msix_rt_appearance_value a{};
            a.param = to_abi(it.param);
            a.value = it.value;
            if (a.value.type == MSIX_RT_VALUE_STRING)
                a.value.as.s = to_abi(it.text);
            v.push_back(a);
        }
        return v;
    }
    /// Refused on a temporary: the views would dangle (`translate_appearance(...).abi()`).
    std::vector<msix_rt_appearance_value> abi() const&& = delete;
    /// The A006 path of the value at `index` (for msix_rt_appearance_issue.index).
    [[nodiscard]] std::string path_of(std::uint32_t index) const {
        return index < items.size() ? items[index].path : std::string("/");
    }
};

struct TranslateOptions {
    bool strict = true;               ///< any rejection discards every value (all or nothing)
    bool clear_unlisted_accessories = true; ///< a full document removes accessories it does not list
};

/// Translates an A006 appearance.v1 document for application through msix.character.
[[nodiscard]] inline AppearanceTranslation translate_appearance(std::string_view document, const AppearanceBinding& b,
                                                                const RuntimeCatalogue& c, TranslateOptions opt = {}) {
    using namespace detail;
    AppearanceTranslation t;
    auto reject = [&](std::string path, const char* why) { t.rejected.push_back({std::move(path), why}); };
    if (document.size() > 16 * 1024) {
        reject("/", "invalid: document above 16 KiB");
        return t;
    }
    json::Value doc;
    json::ParseError pe;
    if (!json::parse(document, doc, pe, json::Limits{16 * 1024, 16})) {
        t.rejected.push_back({"/", std::string("invalid: ") + pe.what + " at byte " + std::to_string(pe.offset)});
        return t;
    }
    if (!doc.is_object()) {
        reject("/", "invalid: not an object");
        return t;
    }
    static const std::set<std::string, std::less<>> known = {"schema", "archetype", "skin_tone", "eye_color", "hair",
                                                             "facial_hair", "face", "body", "clothing", "accessories",
                                                             "tattoos", "extensions"};
    for (auto& [k, v] : doc.object())
        if (!known.count(k))
            reject("/" + json::pointer_token(k), "invalid: unknown member");
    const json::Value* schema = doc.find("schema");
    if (!schema || !schema->is_integer() || schema->number() != 1) {
        reject("/schema", "unsupported: schema version");
        return t;
    }
    const json::Value* arch = doc.find("archetype");
    if (!arch || !arch->is_string()) {
        reject("/archetype", "invalid");
        return t;
    }
    auto an = b.archetypes.find(arch->string());
    const ArchetypeInfo* a = an == b.archetypes.end() ? nullptr : c.archetype(an->second);
    auto abit = a ? b.by_runtime_archetype.find(a->id) : b.by_runtime_archetype.end();
    if (!a || abit == b.by_runtime_archetype.end()) {
        reject("/archetype", "unsupported");
        return t;
    }
    const ArchetypeBinding& ab = abit->second;
    t.runtime_archetype = a->id;
    std::set<std::string> used;

    auto add = [&](const ParamInfo& p, std::string path, msix_rt_value v, std::string text = {}) {
        if (!used.insert(p.id).second) {
            reject(std::move(path), "duplicate");
            return;
        }
        t.items.push_back({p.id, std::move(path), std::move(text), v});
    };
    auto index_of = [&](const json::Value& v, const std::string& path, std::uint32_t count) -> std::optional<std::uint32_t> {
        if (!v.is_integer() || v.number() < 0) {
            reject(path, "invalid");
            return std::nullopt;
        }
        if (v.number() >= count) {
            reject(path, "out of range");
            return std::nullopt;
        }
        return static_cast<std::uint32_t>(v.number());
    };
    // Palette roles: OPTION (index -> option id) or COLOR with a palette (index -> RGB).
    auto palette_role = [&](const std::string& param, const json::Value* v, const std::string& path) {
        if (!v)
            return;
        const ParamInfo* p = bound(*a, param, [&](const ParamInfo& x) { return palette_kind(x, ab); });
        if (!p) {
            reject(path, "unsupported");
            return;
        }
        auto i = index_of(*v, path, count_of(*p, ab));
        if (!i)
            return;
        msix_rt_value val{};
        if (p->kind == MSIX_RT_PARAM_COLOR) {
            const auto& rgb = ab.palettes.at(p->id)[*i];
            val.type = MSIX_RT_VALUE_VEC3;
            val.as.v = {rgb[0], rgb[1], rgb[2]};
            add(*p, path, val);
        } else {
            val.type = MSIX_RT_VALUE_STRING;
            add(*p, path, val, p->options[*i]);
        }
    };
    auto style_role = [&](const std::string& param, const json::Value* v, const std::string& path) {
        if (!v)
            return;
        const ParamInfo* p = bound(*a, param, style_kind);
        if (!p) {
            reject(path, "unsupported");
            return;
        }
        if (auto i = index_of(*v, path, static_cast<std::uint32_t>(p->options.size()))) {
            msix_rt_value val{};
            val.type = MSIX_RT_VALUE_STRING;
            add(*p, path, val, p->options[*i]);
        }
    };
    // [lo, hi] in A006 -> [min, max] of the parameter, linearly.
    auto unit_role = [&](const std::string& param, const json::Value* v, const std::string& path, double lo, double hi) {
        if (!v)
            return;
        const ParamInfo* p = bound(*a, param, unit_kind);
        if (!p) {
            reject(path, "unsupported");
            return;
        }
        if (!v->is_number()) {
            reject(path, "invalid");
            return;
        }
        const double x = v->number();
        if (x < lo || x > hi) {
            reject(path, "out of range");
            return;
        }
        msix_rt_value val{};
        val.type = MSIX_RT_VALUE_FLOAT64;
        if (lo < 0 && p->default_value > p->min && p->default_value < p->max) {
            // Signed A006 values (-1..1): 0 is neutral and lands on the provider's default.
            val.as.f = x < 0 ? p->default_value + x * (p->default_value - p->min)
                             : p->default_value + x * (p->max - p->default_value);
        } else {
            val.as.f = p->min + (x - lo) / (hi - lo) * (p->max - p->min);
        }
        add(*p, path, val);
    };
    auto index_role = [&](const std::string& param, const json::Value* v, const std::string& path) {
        if (!v)
            return;
        const ParamInfo* p = bound(*a, param, index_kind);
        if (!p) {
            reject(path, "unsupported");
            return;
        }
        auto i = index_of(*v, path, count_of(*p, ab));
        if (!i)
            return;
        msix_rt_value val{};
        if (p->kind == MSIX_RT_PARAM_INTEGER) {
            val.type = MSIX_RT_VALUE_INT64;
            val.as.i = static_cast<std::int64_t>(*i);
            add(*p, path, val);
        } else {
            val.type = MSIX_RT_VALUE_STRING;
            add(*p, path, val, p->options[*i]);
        }
    };
    auto object_of = [&](const char* key) -> const json::Value* {
        const json::Value* v = doc.find(key);
        if (v && !v->is_object()) {
            reject(std::string("/") + key, "invalid");
            return nullptr;
        }
        return v;
    };
    auto only = [&](const json::Value* o, const std::string& base, std::initializer_list<const char*> keys) {
        for (auto& [k, v] : o->object())
            if (std::none_of(keys.begin(), keys.end(), [&](const char* x) { return k == x; }))
                reject(base + "/" + json::pointer_token(k), "invalid: unknown member");
    };

    palette_role(ab.skin_tone, doc.find("skin_tone"), "/skin_tone");
    palette_role(ab.eye_color, doc.find("eye_color"), "/eye_color");
    if (const json::Value* h = object_of("hair")) {
        only(h, "/hair", {"style", "color", "highlight"});
        style_role(ab.hair_style, h->find("style"), "/hair/style");
        palette_role(ab.hair_color, h->find("color"), "/hair/color");
        palette_role(ab.hair_highlight, h->find("highlight"), "/hair/highlight");
    }
    if (const json::Value* f = object_of("facial_hair")) {
        only(f, "/facial_hair", {"style", "color", "opacity"});
        style_role(ab.facial_hair_style, f->find("style"), "/facial_hair/style");
        palette_role(ab.facial_hair_color, f->find("color"), "/facial_hair/color");
        unit_role(ab.facial_hair_opacity, f->find("opacity"), "/facial_hair/opacity", 0, 1);
    }
    if (const json::Value* face = object_of("face")) {
        only(face, "/face", {"shape", "morphs"});
        if (const json::Value* s = face->find("shape")) {
            if (!s->is_object()) {
                reject("/face/shape", "invalid");
            } else {
                only(s, "/face/shape", {"mother", "father", "mix"});
                index_role(ab.face_mother, s->find("mother"), "/face/shape/mother");
                index_role(ab.face_father, s->find("father"), "/face/shape/father");
                unit_role(ab.face_mix, s->find("mix"), "/face/shape/mix", 0, 1);
            }
        }
        if (const json::Value* m = face->find("morphs")) {
            if (!m->is_object() || m->object().size() > 64) {
                reject("/face/morphs", "invalid");
            } else {
                for (auto& [n, v] : m->object()) {
                    auto it = ab.face_morphs.find(n);
                    const std::string path = "/face/morphs/" + json::pointer_token(n);
                    if (it == ab.face_morphs.end())
                        reject(path, "unsupported");
                    else
                        unit_role(it->second, &v, path, -1, 1);
                }
            }
        }
    }
    if (const json::Value* body = object_of("body")) {
        if (body->object().size() > 64)
            reject("/body", "invalid");
        else
            for (auto& [n, v] : body->object()) {
                auto it = ab.body.find(n);
                const std::string path = "/body/" + json::pointer_token(n);
                if (it == ab.body.end())
                    reject(path, "unsupported");
                else
                    unit_role(it->second, &v, path, -1, 1);
            }
    }
    auto components = [&](const char* key, const std::map<std::string, SlotBinding>& slots, std::uint32_t kind) {
        std::set<std::string> listed;
        const json::Value* arr = doc.find(key);
        if (arr && (!arr->is_array() || arr->array().size() > 32)) {
            reject(std::string("/") + key, "invalid");
            return; // an invalid list says nothing about what to remove (lenient mode)
        }
        for (std::size_t i = 0; arr && i < arr->array().size(); ++i) {
            const json::Value& e = arr->array()[i];
            const std::string base = std::string("/") + key + "/" + std::to_string(i);
            const json::Value* slot = e.find("slot");
            const json::Value* drawable = e.find("drawable");
            if (!e.is_object() || !slot || !slot->is_string() || !drawable) {
                reject(base, "invalid");
                continue;
            }
            only(&e, base, {"slot", "drawable", "texture"});
            if (!listed.insert(slot->string()).second) {
                reject(base + "/slot", "duplicate");
                continue;
            }
            auto sb = slots.find(slot->string());
            const ParamInfo* p = sb == slots.end()
                                     ? nullptr
                                     : bound(*a, sb->second.component, [&](const ParamInfo& x) { return x.kind == kind; });
            if (!p) {
                reject(base + "/slot", "unsupported");
                continue;
            }
            auto d = index_of(*drawable, base + "/drawable", static_cast<std::uint32_t>(p->options.size()));
            if (!d)
                continue;
            msix_rt_value val{};
            val.type = MSIX_RT_VALUE_STRING;
            add(*p, base + "/drawable", val, p->options[*d]);
            if (const json::Value* tex = e.find("texture")) {
                const ParamInfo* tp = bound(*a, sb->second.texture,
                                            integer_index_ok);
                if (!tp) {
                    // No texture variants: only texture 0 (the drawable itself) is meaningful.
                    if (!tex->is_integer() || tex->number() != 0)
                        reject(base + "/texture", "unsupported");
                } else if (auto ti = index_of(*tex, base + "/texture", static_cast<std::uint32_t>(tp->max) + 1u)) {
                    msix_rt_value tv{};
                    tv.type = MSIX_RT_VALUE_INT64;
                    tv.as.i = *ti;
                    add(*tp, base + "/texture", tv);
                }
            }
        }
        if (kind == MSIX_RT_PARAM_ACCESSORY && opt.clear_unlisted_accessories)
            for (auto& [n, sb] : slots)
                if (!listed.count(n))
                    if (const ParamInfo* p = bound(*a, sb.component, [](const ParamInfo& x) { return x.kind == MSIX_RT_PARAM_ACCESSORY; })) {
                        msix_rt_value none{};
                        none.type = MSIX_RT_VALUE_NULL;
                        add(*p, std::string("/") + key, none); // removed: not listed
                    }
    };
    components("clothing", ab.clothing, MSIX_RT_PARAM_COMPONENT);
    components("accessories", ab.accessories, MSIX_RT_PARAM_ACCESSORY);
    if (const json::Value* tats = doc.find("tattoos")) {
        if (!tats->is_array() || tats->array().size() > 256) {
            reject("/tattoos", "invalid");
        } else {
            for (std::size_t i = 0; i < tats->array().size(); ++i) {
                const json::Value& e = tats->array()[i];
                const std::string base = "/tattoos/" + std::to_string(i);
                const json::Value *zone = e.find("zone"), *col = e.find("collection"), *ov = e.find("overlay");
                if (!e.is_object() || !zone || !zone->is_string() || !col || !col->is_string() || !ov || !ov->is_string()) {
                    reject(base, "invalid");
                    continue;
                }
                auto z = ab.tattoo_zones.find(zone->string());
                const ParamInfo* p = z == ab.tattoo_zones.end()
                                         ? nullptr
                                         : bound(*a, z->second, [](const ParamInfo& x) { return x.kind == MSIX_RT_PARAM_OPTION; });
                if (!p) {
                    reject(base, "unsupported");
                    continue;
                }
                const std::string id = col->string() + "/" + ov->string();
                if (std::find(p->options.begin(), p->options.end(), id) == p->options.end()) {
                    reject(base, "unknown");
                    continue;
                }
                msix_rt_value val{};
                val.type = MSIX_RT_VALUE_STRING;
                add(*p, base, val, id); // a second tattoo in the same zone is a duplicate
            }
        }
    }
    if (const json::Value* ext = doc.find("extensions")) {
        if (!ext->is_object())
            reject("/extensions", "invalid");
        else
            for (auto& [ns, v] : ext->object())
                if (std::find(b.extensions.begin(), b.extensions.end(), ns) == b.extensions.end())
                    reject("/extensions/" + json::pointer_token(ns), "unsupported");
    }
    if (!t.rejected.empty() && opt.strict)
        t.items.clear();
    return t;
}

// ---- properties, interiors and instances --------------------------------------------------------

struct InteriorBinding {
    std::map<std::string, std::string> interiors; ///< A006 abstract interior_id -> runtime place id
};

struct PropertyEntry {
    std::string place;        ///< runtime place id
    std::uint64_t instance = 0; ///< instance key for msix.world.places transition (never 0)
    msix_rt_pose arrival{};   ///< canonical frame (metres), relative to the place
    bool streamed = false, changes_world = false, isolated = false;
    std::vector<Rejection> rejected;
    [[nodiscard]] bool ok() const noexcept { return rejected.empty(); }
};

/// 64-bit instance key of an A006 instance id: the first 8 bytes of SHA-256 (little-endian),
/// so every client derives the same key for "property:apt.1:owner:42". Never 0. nullopt if the
/// hash could not be computed (never a fallback value: that would merge private instances).
[[nodiscard]] inline std::optional<std::uint64_t> instance_key(std::string_view instance_id) {
    std::uint8_t digest[32]{};
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
            ok = BCryptHashData(h, reinterpret_cast<PUCHAR>(const_cast<char*>(instance_id.data())),
                                static_cast<ULONG>(instance_id.size()), 0) == 0 &&
                 BCryptFinishHash(h, digest, sizeof(digest), 0) == 0;
            BCryptDestroyHash(h);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    if (!ok)
        return std::nullopt;
    std::uint64_t k = 0;
    std::memcpy(&k, digest, sizeof(k));
    return k == 0 ? 1 : k;
}

/// Maps an A006 property definition (PROPERTY.md) and its current instance id to a transition.
/// `entry` is read in the MSix canonical frame (metres; heading in degrees).
[[nodiscard]] inline PropertyEntry translate_property(std::string_view definition, std::string_view instance_id,
                                                      const InteriorBinding& b, const RuntimeCatalogue& c) {
    PropertyEntry e;
    auto reject = [&](std::string path, std::string why) { e.rejected.push_back({std::move(path), std::move(why)}); };
    json::Value d;
    json::ParseError pe;
    if (!json::parse(definition, d, pe, json::Limits{16 * 1024, 16}) || !d.is_object()) {
        reject("/", "invalid");
        return e;
    }
    const json::Value *id = d.find("id"), *interior = d.find("interior_id"), *mode = d.find("instance_mode");
    if (!id || !id->is_string() || id->string().empty())
        reject("/id", "invalid");
    if (!interior || !interior->is_string())
        reject("/interior_id", "invalid");
    if (!mode || !mode->is_string())
        reject("/instance_mode", "invalid");
    if (!e.rejected.empty())
        return e;
    const std::string& m = mode->string();
    if (m != "shared" && m != "per_owner" && m != "per_visitor") {
        reject("/instance_mode", "unsupported");
        return e;
    }
    // The instance id must be the one PROPERTY.md prescribes for this property and mode.
    const std::string prefix = "property:" + id->string();
    bool shape_ok = false;
    if (m == "shared") {
        shape_ok = instance_id == prefix;
    } else {
        // property:<id>:owner:<holder> or property:<id>:visitor:<character>; the suffix is a
        // non-empty server id (A006 uses UUIDs) of letters, digits and . _ @ -.
        const std::string mid = m == "per_owner" ? ":owner:" : ":visitor:";
        if (instance_id.size() > prefix.size() + mid.size() && instance_id.substr(0, prefix.size()) == prefix &&
            instance_id.substr(prefix.size(), mid.size()) == mid) {
            const std::string_view who = instance_id.substr(prefix.size() + mid.size());
            shape_ok = who.size() <= 128 && std::all_of(who.begin(), who.end(), [](char ch) {
                           return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                                  ch == '.' || ch == '_' || ch == '@' || ch == '-';
                       });
        }
    }
    if (!shape_ok)
        reject("instance_id", "invalid: does not match the property and its instance_mode");
    auto bi = b.interiors.find(interior->string());
    const PlaceInfo* p = bi == b.interiors.end() ? nullptr : c.place(bi->second);
    if (!p) {
        reject("/interior_id", "unsupported");
        return e;
    }
    if (!(p->flags & MSIX_RT_PLACE_AVAILABLE) || !(p->flags & MSIX_RT_PLACE_ENTERABLE)) {
        reject("/interior_id", "unsupported: not available in this application build");
        return e;
    }
    if (m != "shared" && !(p->flags & MSIX_RT_PLACE_INSTANCEABLE))
        reject("/instance_mode", "unsupported: the interior cannot be instanced");
    e.place = p->id;
    if (const auto k = instance_key(instance_id))
        e.instance = *k;
    else
        reject("instance_id", "invalid: instance key could not be computed");
    e.streamed = (p->flags & MSIX_RT_PLACE_STREAMED) != 0;
    e.changes_world = (p->flags & MSIX_RT_PLACE_CHANGES_WORLD) != 0;
    // Isolated = a private copy: only for per-owner/per-visitor modes on an instanceable place.
    e.isolated = m != "shared" && (p->flags & MSIX_RT_PLACE_INSTANCEABLE) != 0;
    e.arrival.orientation = quat_from_heading(0);
    if (const json::Value* entry = d.find("entry")) {
        const json::Value *x = entry->find("x"), *y = entry->find("y"), *z = entry->find("z"), *h = entry->find("heading");
        const json::Value* world = entry->find("world");
        if (!entry->is_object() || !x || !y || !z || !x->is_number() || !y->is_number() || !z->is_number() ||
            (h && !h->is_number())) {
            reject("/entry", "invalid");
        } else if (world && !(world->is_integer() && world->number() == 0)) {
            // PROPERTY.md does not define `world`; only 0 (the place itself) is understood. Never
            // dropped silently (GAMEPLAY_RUNTIME_MAPPING G-2).
            reject("/entry/world", "unsupported");
        } else if (std::fabs(x->number()) > 1e7 || std::fabs(y->number()) > 1e7 || std::fabs(z->number()) > 1e7) {
            reject("/entry", "out of range");
        } else {
            e.arrival.position = {x->number(), y->number(), z->number()};
            e.arrival.orientation = quat_from_heading(h ? h->number() : 0.0);
        }
    }
    return e;
}

} // namespace msix::rt::gameplay
