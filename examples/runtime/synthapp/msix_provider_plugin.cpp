// MSix runtime provider for SynthApp, implemented as a SynthApp plugin (synthapp_plugin.h).
//
// This is what an integration engineer writes for a real application with a supported
// extension interface: a translation layer between the application's documented API and the
// MSix runtime ABI, built on the provider kit. It shows
//   - unit/axis conversion (SynthApp: cm, left-handed, Y up, Z forward, yaw about +Y),
//   - safe handles over an API whose object ids are reused (the kit's generation-scoped slots),
//   - world serials translated to world generations,
//   - host-initiated entity loss (SynthApp culls far scripted objects),
//   - msix.character over SynthApp's look system, with explicit per-value issues,
//   - msix.world.places over SynthApp's interiors (availability, streaming, transitions),
//   - render and input forwarding, and test-mode hooks for the conformance suite,
//   - the T1 bootstrap: loading a configured consumer module and attaching it.
//
// Plugin args (from SynthApp's --plugin-args), '|' separated:
//   consumer=<absolute path to a consumer DLL>   attach this consumer (T1)
//   trusted=<absolute directory>                  REQUIRED trusted directory for the consumer (admin-writable only)
//   sha256=<64 hex digits> / signed                optional SHA-256 pin / Authenticode requirement
//   consumer-args=<text>                          passed to the consumer's attach
//   test-control                                  expose msix.test.control (test builds of SynthApp only)
#include "synthapp_plugin.h"

#include "msix/runtime/msix_rt_abi_character.h"
#include "msix/runtime/msix_rt_bootstrap.h"
#include "msix/runtime/sdk/consumer.hpp" // to_abi, quaternion helpers
#include "msix/runtime/sdk/loader.hpp"
#include "msix/runtime/sdk/provider_kit.hpp"

#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace pk = msix::rt::pk;
using msix::rt::Errc;
using msix::rt::Result;
using msix::rt::Status;
using msix::rt::to_abi;
using msix::rt::to_view;

namespace {

const sa_host_api* g_host = nullptr;
void* H() { return g_host->host; }

// ---- conversion: SynthApp <-> canonical (spec §8) ------------------------------------------------
// canonical x = right, y = forward, z = up, metres; SynthApp x = right, y = up, z = forward, cm.
// Swapping y and z also converts left-handed to right-handed. Yaw and heading are both
// clockwise from "forward" seen from above, so they carry over unchanged.

msix_rt_pose to_canonical(const sa_transform& t) {
    msix_rt_pose p{};
    p.position = {t.position.x / 100.0, t.position.z / 100.0, t.position.y / 100.0};
    p.orientation = msix::rt::quat_from_heading(t.yaw_deg);
    return p;
}
sa_transform from_canonical(const msix_rt_pose& p) {
    sa_transform t{};
    t.position = {float(p.position.x * 100.0), float(p.position.z * 100.0), float(p.position.y * 100.0)};
    t.yaw_deg = float(msix::rt::heading_from_quat(p.orientation)); // SynthApp has yaw only
    return t;
}

// ---- appearance mapping ------------------------------------------------------------------------

std::uint32_t kind_of(const sa_look_param& p) {
    switch (p.type) {
    case SA_LOOK_NUMBER: return MSIX_RT_PARAM_SCALAR;
    case SA_LOOK_MORPH: return MSIX_RT_PARAM_MORPH;
    case SA_LOOK_COLOR: return MSIX_RT_PARAM_COLOR;
    default:
        if (std::strcmp(p.category, "outfit") == 0)
            return MSIX_RT_PARAM_COMPONENT;
        if (std::strcmp(p.category, "accessory") == 0)
            return MSIX_RT_PARAM_ACCESSORY;
        return MSIX_RT_PARAM_OPTION;
    }
}
const char* group_of(const sa_look_param& p) {
    if (std::strcmp(p.category, "colour") == 0)
        return "color";
    if (std::strcmp(p.category, "outfit") == 0)
        return "clothing";
    return p.category;
}

// Bounds on consumer-driven work (security audit L3).
constexpr std::uint32_t k_max_values = 256;   // appearance values per call
constexpr std::size_t k_max_pending_loads = 32; // concurrent request_load
constexpr double k_max_arrival_m = 1.0e5;       // arrival pose relative to a place

struct PlaceDef {
    std::string id, interior; // interior empty = the exterior region
    std::uint32_t kind = 0, flags = 0, capacity = 0;
    msix_rt_pose entrance{};
};

class SynthProvider final : public pk::Provider,
                            private pk::EntityBackend,
                            private pk::ObservationBackend,
                            private pk::IntentBackend,
                            private pk::RenderTestBackend {
public:
    explicit SynthProvider(bool test_control) : pk::Provider(make_config(test_control)) {
        set_entity_backend(this);
        set_observation_backend(this);
        set_intent_backend(this);
        set_render_test_backend(this);
        enable_input(g_host->main_thread_id(H()));
        enable_render(g_host->render_thread_id(H()));
        build_places();
        init_tables();
        add_capability(MSIX_RT_CAP_CHARACTER, MSIX_RT_CAP_CHARACTER_VERSION, &character_);
        add_capability(MSIX_RT_CAP_PLACES, MSIX_RT_CAP_PLACES_VERSION, &places_);
    }

    // ---- SynthApp callbacks (forwarded by the plugin glue) ----
    void world_loaded() { host_world_ready(); }
    void world_unloading() { host_world_lost(); } // releases our objects while they still exist
    void object_destroyed(sa_object o) {
        spawn_tick_.erase(o);
        model_of_.erase(o);
        host_entity_destroyed(o, MSIX_RT_E_NOT_FOUND); // ignored if not one of ours
    }
    void tick(double dt) {
        poll_places();
        flush_place_events();
        host_frame(static_cast<std::uint64_t>(dt * 1e6));
    }
    void device(int event, void* dev) {
        render_device_event(event == SA_DEVICE_CREATED ? MSIX_RT_DEVICE_CREATED : MSIX_RT_DEVICE_LOST, dev, width_,
                            height_, 87 /* DXGI_FORMAT_B8G8R8A8_UNORM */);
    }
    void render(const sa_render_info& r) {
        width_ = r.width;
        height_ = r.height;
        msix_rt_d3d11_frame f{};
        f.struct_size = sizeof f;
        f.device = r.device;
        f.context = r.context;
        f.render_target = r.render_target;
        f.width = r.width;
        f.height = r.height;
        f.dxgi_format = r.dxgi_format;
        f.frame_index = r.frame;
        render_overlay(f);
    }
    int input(const sa_input& in) {
        msix_rt_input_event e{};
        e.struct_size = sizeof e;
        e.time_us = static_cast<std::uint64_t>(in.time_s * 1e6);
        e.x = in.x;
        e.y = in.y;
        e.virtual_key = in.vk;
        switch (in.type) {
        case SA_INPUT_KEY_DOWN: e.kind = MSIX_RT_INPUT_KEY_DOWN; break;
        case SA_INPUT_KEY_UP: e.kind = MSIX_RT_INPUT_KEY_UP; break;
        case SA_INPUT_CHAR:
            e.kind = MSIX_RT_INPUT_TEXT;
            e.text = to_abi(in.utf8);
            break;
        case SA_INPUT_MOUSE_MOVE: e.kind = MSIX_RT_INPUT_MOUSE_MOVE; break;
        case SA_INPUT_MOUSE_DOWN: e.kind = MSIX_RT_INPUT_MOUSE_DOWN; e.button = std::uint32_t(in.button); break;
        case SA_INPUT_MOUSE_UP: e.kind = MSIX_RT_INPUT_MOUSE_UP; e.button = std::uint32_t(in.button); break;
        case SA_INPUT_WHEEL: e.kind = MSIX_RT_INPUT_MOUSE_WHEEL; e.wheel_delta = in.wheel; break;
        default: return 0;
        }
        post_input(e);
        const std::uint32_t disposition = pump_input();
        const std::uint32_t cls = (e.kind == MSIX_RT_INPUT_TEXT) ? MSIX_RT_CAPTURE_TEXT
                                  : (e.kind >= MSIX_RT_INPUT_KEY_DOWN) ? MSIX_RT_CAPTURE_KEYBOARD
                                                                       : MSIX_RT_CAPTURE_MOUSE;
        return (disposition == MSIX_RT_INPUT_CONSUMED || (captured() & cls)) ? 1 : 0;
    }
    int input_blocked(int keyboard) const {
        return (captured() & (keyboard ? MSIX_RT_CAPTURE_KEYBOARD : MSIX_RT_CAPTURE_MOUSE)) ? 1 : 0;
    }

private:
    static pk::ProviderConfig make_config(bool test_control) {
        pk::ProviderConfig c;
        c.name = "msix.synthapp";
        c.version = "0.2.0";
        c.application = "SynthApp (synthetic validation host)";
        c.build_evidence = "synthapp plugin api " + std::to_string(SA_PLUGIN_API_VERSION);
        c.max_entities = 64;
        c.flags = MSIX_RT_PROVIDER_FRAMES_WHILE_PAUSED;
        c.input_queue_capacity = 64;
        c.enable_test_control = test_control;
        return c;
    }

    // ---- kit hooks ----
    void on_opened() override {
        if (g_host->world_serial(H()) != 0)
            host_world_ready();
    }
    void on_stopped() override {
        (void)places_slot_.replace(nullptr);
        place_events_.clear();
        pending_transition_.reset();
    }
    Status test_pump_frames(std::uint32_t n) override {
        return g_host->test_step(H(), n) == 0 ? Status{} : Status(Errc::unsupported, "test_step");
    }
    Status test_reload_world() override {
        return g_host->test_reload_world(H()) == 0 ? Status{} : Status(Errc::unsupported, "test_reload_world");
    }
    Status test_unload_world() override {
        return g_host->test_unload_world(H()) == 0 ? Status{} : Status(Errc::unsupported, "test_unload_world");
    }
    Status test_load_world() override {
        return g_host->test_load_world(H()) == 0 ? Status{} : Status(Errc::unsupported, "test_load_world");
    }

    // ---- EntityBackend ----
    std::vector<std::string> archetypes() const override {
        std::vector<std::string> out;
        for (std::uint32_t i = 0; i < g_host->model_count(H()); ++i)
            out.emplace_back(g_host->model_name(H(), i));
        return out;
    }
    Result<std::uint64_t> spawn(std::string_view archetype, const msix_rt_pose& pose, std::uint64_t) override {
        const std::string model(archetype);
        const sa_transform t = from_canonical(pose);
        const sa_object o = g_host->spawn(H(), model.c_str(), &t, SA_SPAWN_SCRIPTED);
        if (o == 0)
            return Status(Errc::capacity, "SynthApp spawn failed");
        spawn_tick_[o] = g_host->time_seconds(H());
        model_of_[o] = model;
        return std::uint64_t(o);
    }
    void move(std::uint64_t ref, const msix_rt_entity_state& s) override {
        const sa_transform t = from_canonical(s.pose);
        g_host->set_transform(H(), sa_object(ref), &t);
    }
    void despawn(std::uint64_t ref) noexcept override {
        g_host->destroy(H(), sa_object(ref));
        spawn_tick_.erase(sa_object(ref));
        model_of_.erase(sa_object(ref));
    }

    // ---- ObservationBackend / IntentBackend ----
    Result<pk::ObservationSample> observe() override {
        sa_transform t{};
        if (g_host->player_transform(H(), &t) != 0)
            return Status(Errc::not_found, "no player");
        pk::ObservationSample s;
        s.capture_time_us = pk::qpc_now_us();
        s.pose = to_canonical(t);
        return s;
    }
    pk::IntentSample sample() override {
        float r = 0, f = 0;
        int focused = 1;
        g_host->player_input(H(), &r, &f, &focused);
        pk::IntentSample s;
        s.focused = focused != 0;
        s.move = {r, f, 0.f}; // right -> +X, forward -> +Y
        sa_transform t{};
        if (g_host->player_transform(H(), &t) == 0)
            s.heading_deg = t.yaw_deg;
        return s;
    }

    // ---- RenderTestBackend ----
    Status render_frames(std::uint32_t n) override {
        return g_host->test_render(H(), n) == 0 ? Status{} : Status(Errc::unsupported, "test_render");
    }
    Status simulate_device_loss() override {
        return g_host->test_device_loss(H()) == 0 ? Status{} : Status(Errc::unsupported, "test_device_loss");
    }

    // ---- msix.character ----------------------------------------------------------------------
    struct ArchetypeDesc {
        std::string id;
        std::uint32_t features = 0;
        std::vector<const sa_look_param*> params;
    };

    std::vector<ArchetypeDesc> character_archetypes() const {
        std::vector<ArchetypeDesc> out;
        for (std::uint32_t i = 0; i < g_host->model_count(H()); ++i) {
            const char* m = g_host->model_name(H(), i);
            if (!(g_host->model_flags(H(), m) & SA_MODEL_CHARACTER))
                continue;
            ArchetypeDesc d;
            d.id = m;
            d.features = MSIX_RT_CHAR_RUNTIME_CHANGE; // no LOCAL_READBACK: SynthApp has no player look API
            for (std::uint32_t k = 0; k < g_host->look_param_count(H(), m); ++k) {
                const sa_look_param* p = g_host->look_param(H(), m, k);
                d.params.push_back(p);
                switch (kind_of(*p)) {
                case MSIX_RT_PARAM_SCALAR: d.features |= MSIX_RT_CHAR_BODY_SHAPE; break;
                case MSIX_RT_PARAM_MORPH: d.features |= MSIX_RT_CHAR_FACE_MORPHS; break;
                case MSIX_RT_PARAM_COLOR: d.features |= MSIX_RT_CHAR_COLORS; break;
                case MSIX_RT_PARAM_COMPONENT: d.features |= MSIX_RT_CHAR_CLOTHING; break;
                case MSIX_RT_PARAM_ACCESSORY: d.features |= MSIX_RT_CHAR_ACCESSORIES; break;
                default:
                    if (std::strcmp(p->category, "hair") == 0)
                        d.features |= MSIX_RT_CHAR_HAIR;
                }
            }
            out.push_back(std::move(d));
        }
        return out;
    }
    const ArchetypeDesc* archetype_desc(std::string_view id) {
        for (const auto& a : archetypes_cache_)
            if (a.id == id)
                return &a;
        return nullptr;
    }

    /// Checks one value against a parameter; 0 = fine, else an MSIX_RT_ISSUE_* code.
    static std::uint32_t check_value(const sa_look_param& p, const msix_rt_value& v) {
        switch (kind_of(p)) {
        case MSIX_RT_PARAM_SCALAR:
        case MSIX_RT_PARAM_MORPH:
            if (v.type != MSIX_RT_VALUE_FLOAT64)
                return MSIX_RT_ISSUE_WRONG_TYPE;
            return (std::isfinite(v.as.f) && v.as.f >= p.min && v.as.f <= p.max) ? 0u : MSIX_RT_ISSUE_OUT_OF_RANGE;
        case MSIX_RT_PARAM_COLOR:
            if (v.type != MSIX_RT_VALUE_VEC3)
                return MSIX_RT_ISSUE_WRONG_TYPE;
            for (double c : {v.as.v.x, v.as.v.y, v.as.v.z})
                if (!(std::isfinite(c) && c >= 0.0 && c <= 1.0))
                    return MSIX_RT_ISSUE_OUT_OF_RANGE;
            return 0;
        default: // OPTION, COMPONENT, ACCESSORY
            if (v.type == MSIX_RT_VALUE_NULL)
                return (p.flags & SA_LOOK_ALLOW_NONE) ? 0u : MSIX_RT_ISSUE_UNKNOWN_OPTION;
            if (v.type != MSIX_RT_VALUE_STRING)
                return MSIX_RT_ISSUE_WRONG_TYPE;
            for (std::uint32_t i = 0; i < p.choice_count; ++i)
                if (to_view(v.as.s) == p.choices[i])
                    return 0;
            return MSIX_RT_ISSUE_UNKNOWN_OPTION;
        }
    }

    /// Validates `values`; returns the issues (index, code). `entity` != 0 adds mutability checks.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> collect_issues(const ArchetypeDesc& a, const msix_rt_appearance_value* values,
                                                                        std::uint32_t n, sa_object entity) {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> issues;
        std::vector<std::string_view> seen;
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::string_view key = to_view(values[i].param);
            const sa_look_param* p = nullptr;
            for (const auto* cand : a.params)
                if (key == cand->key)
                    p = cand;
            if (!p) {
                issues.emplace_back(i, MSIX_RT_ISSUE_UNKNOWN_PARAM);
                continue;
            }
            if (std::find(seen.begin(), seen.end(), key) != seen.end()) {
                issues.emplace_back(i, MSIX_RT_ISSUE_DUPLICATE);
                continue;
            }
            seen.push_back(key);
            if (const auto code = check_value(*p, values[i].value)) {
                issues.emplace_back(i, code);
                continue;
            }
            if (entity != 0 && (p->flags & SA_LOOK_SPAWN_ONLY) && spawn_tick_[entity] != g_host->time_seconds(H()))
                issues.emplace_back(i, MSIX_RT_ISSUE_NOT_MUTABLE);
        }
        return issues;
    }

    static msix_rt_result write_issues(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& issues,
                                       msix_rt_appearance_issue* out, std::uint32_t capacity, std::uint32_t stride,
                                       std::uint32_t* count) {
        if (count)
            *count = static_cast<std::uint32_t>(issues.size());
        if (out == nullptr || issues.empty())
            return MSIX_RT_OK;
        if (stride < sizeof(msix_rt_appearance_issue))
            return MSIX_RT_E_STRUCT_SIZE;
        const std::uint32_t n = std::min<std::uint32_t>(capacity, std::uint32_t(issues.size()));
        for (std::uint32_t i = 0; i < n; ++i) {
            auto* it = reinterpret_cast<msix_rt_appearance_issue*>(reinterpret_cast<char*>(out) + std::size_t(i) * stride);
            std::memset(it, 0, stride);
            it->struct_size = sizeof(msix_rt_appearance_issue);
            it->index = issues[i].first;
            it->code = issues[i].second;
        }
        return MSIX_RT_OK;
    }

    static sa_look_value to_look(const sa_look_param& p, const msix_rt_value& v, std::string& storage) {
        sa_look_value lv{};
        lv.type = p.type;
        if (v.type == MSIX_RT_VALUE_FLOAT64)
            lv.number = v.as.f;
        if (v.type == MSIX_RT_VALUE_VEC3) {
            lv.rgb[0] = std::uint8_t(std::lround(v.as.v.x * 255));
            lv.rgb[1] = std::uint8_t(std::lround(v.as.v.y * 255));
            lv.rgb[2] = std::uint8_t(std::lround(v.as.v.z * 255));
        }
        if (v.type == MSIX_RT_VALUE_STRING) {
            storage.assign(to_view(v.as.s));
            lv.choice = storage.c_str();
        }
        return lv;
    }

    template <typename Item>
    static msix_rt_result enumerate_into(std::uint32_t total, Item* items, std::uint32_t capacity, std::uint32_t stride,
                                         std::uint32_t* count, const std::function<void(Item&, std::uint32_t)>& fill) {
        if (count == nullptr)
            return MSIX_RT_E_INVALID_ARGUMENT;
        if (items == nullptr) {
            *count = total;
            return MSIX_RT_OK;
        }
        *count = 0;
        if (stride < sizeof(Item))
            return MSIX_RT_E_STRUCT_SIZE;
        const std::uint32_t n = std::min(capacity, total);
        for (std::uint32_t i = 0; i < n; ++i) {
            auto* it = reinterpret_cast<Item*>(reinterpret_cast<char*>(items) + std::size_t(i) * stride);
            std::memset(it, 0, stride);
            it->struct_size = sizeof(Item);
            fill(*it, i);
        }
        *count = n;
        return n < total ? MSIX_RT_INCOMPLETE : MSIX_RT_OK;
    }

    template <typename F>
    static msix_rt_result guarded(void* self, std::string_view cap, bool needs_started, F&& f) noexcept {
        auto* p = static_cast<SynthProvider*>(self);
        try {
            if (!p->on_thread())
                return MSIX_RT_E_WRONG_THREAD;
            ExtensionCall call(p);
            if (needs_started) {
                if (const auto r = p->extension_call_check(cap); r != MSIX_RT_OK)
                    return r;
            } else if (p->capability_lost(cap)) {
                return MSIX_RT_E_WRONG_STATE;
            }
            return f(*p);
        } catch (...) {
            return MSIX_RT_E_INTERNAL;
        }
    }

    void init_tables() {
        archetypes_cache_ = character_archetypes();
        character_ = {};
        character_.struct_size = sizeof character_;
        character_.version = MSIX_RT_CAP_CHARACTER_VERSION;
        character_.self = this;
        character_.enumerate_archetypes = [](void* s, msix_rt_character_archetype_info* items, std::uint32_t cap,
                                             std::uint32_t stride, std::uint32_t* count) noexcept {
            return guarded(s, MSIX_RT_CAP_CHARACTER, false, [&](SynthProvider& p) {
                return enumerate_into<msix_rt_character_archetype_info>(
                    std::uint32_t(p.archetypes_cache_.size()), items, cap, stride, count,
                    [&](msix_rt_character_archetype_info& it, std::uint32_t i) {
                        const auto& a = p.archetypes_cache_[i];
                        it.id = to_abi(a.id);
                        it.features = a.features;
                        it.parameter_count = std::uint32_t(a.params.size());
                    });
            });
        };
        character_.enumerate_parameters = [](void* s, msix_rt_string_view arch, msix_rt_appearance_param_info* items,
                                             std::uint32_t cap, std::uint32_t stride, std::uint32_t* count) noexcept {
            return guarded(s, MSIX_RT_CAP_CHARACTER, false, [&](SynthProvider& p) -> msix_rt_result {
                const auto* a = p.archetype_desc(to_view(arch));
                if (!a)
                    return MSIX_RT_E_NOT_FOUND;
                return enumerate_into<msix_rt_appearance_param_info>(
                    std::uint32_t(a->params.size()), items, cap, stride, count,
                    [&](msix_rt_appearance_param_info& it, std::uint32_t i) {
                        const sa_look_param& lp = *a->params[i];
                        it.kind = kind_of(lp);
                        it.id = to_abi(lp.key);
                        it.group = to_abi(group_of(lp));
                        it.min = lp.min;
                        it.max = lp.max;
                        it.default_value = lp.def;
                        it.flags = (lp.flags & SA_LOOK_SPAWN_ONLY) ? 0u : MSIX_RT_PARAM_RUNTIME_MUTABLE;
                        it.option_count = lp.choice_count;
                        if (lp.type == SA_LOOK_COLOR) {
                            it.min = 0;
                            it.max = 1;
                        }
                    });
            });
        };
        character_.enumerate_options = [](void* s, msix_rt_string_view arch, msix_rt_string_view param,
                                          msix_rt_appearance_option_info* items, std::uint32_t cap, std::uint32_t stride,
                                          std::uint32_t* count) noexcept {
            return guarded(s, MSIX_RT_CAP_CHARACTER, false, [&](SynthProvider& p) -> msix_rt_result {
                const auto* a = p.archetype_desc(to_view(arch));
                if (!a)
                    return MSIX_RT_E_NOT_FOUND;
                const sa_look_param* lp = nullptr;
                for (const auto* c : a->params)
                    if (to_view(param) == c->key)
                        lp = c;
                if (!lp)
                    return MSIX_RT_E_NOT_FOUND;
                return enumerate_into<msix_rt_appearance_option_info>(
                    lp->choice_count, items, cap, stride, count,
                    [&](msix_rt_appearance_option_info& it, std::uint32_t i) { it.id = to_abi(lp->choices[i]); });
            });
        };
        character_.validate_appearance = [](void* s, msix_rt_string_view arch, const msix_rt_appearance_value* values,
                                            std::uint32_t n, msix_rt_appearance_issue* issues, std::uint32_t cap,
                                            std::uint32_t stride, std::uint32_t* count) noexcept {
            return guarded(s, MSIX_RT_CAP_CHARACTER, false, [&](SynthProvider& p) -> msix_rt_result {
                if (count)
                    *count = 0;
                if ((n > 0 && values == nullptr) || n > k_max_values)
                    return MSIX_RT_E_INVALID_ARGUMENT;
                const auto* a = p.archetype_desc(to_view(arch));
                if (!a)
                    return MSIX_RT_E_NOT_FOUND;
                const auto found = p.collect_issues(*a, values, n, 0);
                const auto r = write_issues(found, issues, cap, stride, count);
                return r != MSIX_RT_OK ? r : (found.empty() ? MSIX_RT_OK : MSIX_RT_E_INVALID_ARGUMENT);
            });
        };
        character_.apply_appearance = [](void* s, msix_rt_entity_handle h, std::uint32_t flags,
                                         const msix_rt_appearance_value* values, std::uint32_t n,
                                         msix_rt_appearance_issue* issues, std::uint32_t cap, std::uint32_t stride,
                                         std::uint32_t* count) noexcept {
            return guarded(s, MSIX_RT_CAP_CHARACTER, true, [&](SynthProvider& p) -> msix_rt_result {
                if (count)
                    *count = 0;
                if ((n > 0 && values == nullptr) || n > k_max_values)
                    return MSIX_RT_E_INVALID_ARGUMENT;
                std::uint64_t ref = 0;
                if (const auto r = p.resolve(h, ref); r != MSIX_RT_OK)
                    return r;
                const auto obj = sa_object(ref);
                const auto* a = p.archetype_desc(p.model_of_[obj]);
                if (!a)
                    return MSIX_RT_E_UNSUPPORTED; // a prop: no appearance
                auto found = p.collect_issues(*a, values, n, obj);
                if (!found.empty() && (flags & MSIX_RT_APPLY_ATOMIC)) {
                    const auto r = write_issues(found, issues, cap, stride, count);
                    return r != MSIX_RT_OK ? r : MSIX_RT_E_INVALID_ARGUMENT;
                }
                struct Undo {
                    std::string key;
                    sa_look_value value;
                    std::string choice;
                    bool has_choice;
                };
                std::vector<Undo> applied;
                for (std::uint32_t i = 0; i < n; ++i) {
                    bool bad = false;
                    for (const auto& f : found)
                        bad = bad || f.first == i;
                    if (bad)
                        continue;
                    const std::string key(to_view(values[i].param));
                    const sa_look_param* lp = nullptr;
                    for (const auto* c : a->params)
                        if (key == c->key)
                            lp = c;
                    std::string storage;
                    const sa_look_value lv = to_look(*lp, values[i].value, storage);
                    sa_look_value before{};
                    const bool had = g_host->get_look(H(), obj, key.c_str(), &before) == 0;
                    const std::string before_choice = before.choice ? before.choice : "";
                    const int rc = g_host->set_look(H(), obj, key.c_str(), &lv);
                    if (rc == 0) {
                        if (had)
                            applied.push_back({key, before, before_choice, before.choice != nullptr});
                        continue;
                    }
                    found.emplace_back(i, rc == -3 ? MSIX_RT_ISSUE_NOT_MUTABLE : MSIX_RT_ISSUE_UNSUPPORTED);
                    if (flags & MSIX_RT_APPLY_ATOMIC) {
                        // The application refused a value validation could not foresee: undo the
                        // ones already applied so that ATOMIC really applies nothing.
                        for (auto it = applied.rbegin(); it != applied.rend(); ++it) {
                            it->value.choice = it->has_choice ? it->choice.c_str() : nullptr;
                            g_host->set_look(H(), obj, it->key.c_str(), &it->value);
                        }
                        const auto r = write_issues(found, issues, cap, stride, count);
                        return r != MSIX_RT_OK ? r : MSIX_RT_E_INVALID_ARGUMENT;
                    }
                }
                return write_issues(found, issues, cap, stride, count);
            });
        };
        character_.get_appearance = [](void* s, msix_rt_entity_handle h, msix_rt_appearance_value* values,
                                       std::uint32_t cap, std::uint32_t* count) noexcept {
            return guarded(s, MSIX_RT_CAP_CHARACTER, true, [&](SynthProvider& p) -> msix_rt_result {
                if (count == nullptr)
                    return MSIX_RT_E_INVALID_ARGUMENT;
                std::uint64_t ref = 0;
                if (const auto r = p.resolve(h, ref); r != MSIX_RT_OK)
                    return r;
                const auto* a = p.archetype_desc(p.model_of_[sa_object(ref)]);
                if (!a)
                    return MSIX_RT_E_UNSUPPORTED;
                const auto total = std::uint32_t(a->params.size());
                if (values == nullptr) {
                    *count = total;
                    return MSIX_RT_OK;
                }
                p.readback_.assign(total, std::string());
                const std::uint32_t n = std::min(cap, total);
                for (std::uint32_t i = 0; i < n; ++i) {
                    const sa_look_param& lp = *a->params[i];
                    sa_look_value lv{};
                    g_host->get_look(H(), sa_object(ref), lp.key, &lv);
                    msix_rt_appearance_value& out = values[i];
                    out = {};
                    out.param = to_abi(lp.key);
                    switch (kind_of(lp)) {
                    case MSIX_RT_PARAM_SCALAR:
                    case MSIX_RT_PARAM_MORPH:
                        out.value.type = MSIX_RT_VALUE_FLOAT64;
                        out.value.as.f = lv.number;
                        break;
                    case MSIX_RT_PARAM_COLOR:
                        out.value.type = MSIX_RT_VALUE_VEC3;
                        out.value.as.v = {lv.rgb[0] / 255.0, lv.rgb[1] / 255.0, lv.rgb[2] / 255.0};
                        break;
                    default:
                        if (lv.choice == nullptr) {
                            out.value.type = MSIX_RT_VALUE_NULL;
                        } else {
                            p.readback_[i] = lv.choice;
                            out.value.type = MSIX_RT_VALUE_STRING;
                            out.value.as.s = to_abi(p.readback_[i]);
                        }
                    }
                }
                *count = n;
                return n < total ? MSIX_RT_INCOMPLETE : MSIX_RT_OK;
            });
        };
        character_.get_local_appearance = [](void* s, msix_rt_string_view*, msix_rt_appearance_value*, std::uint32_t,
                                             std::uint32_t* count) noexcept {
            return guarded(s, MSIX_RT_CAP_CHARACTER, false, [&](SynthProvider&) -> msix_rt_result {
                if (count)
                    *count = 0;
                return MSIX_RT_E_UNSUPPORTED; // SynthApp exposes no player look: reported, not guessed
            });
        };

        places_ = {};
        places_.struct_size = sizeof places_;
        places_.version = MSIX_RT_CAP_PLACES_VERSION;
        places_.self = this;
        places_.enumerate_places = [](void* s, msix_rt_place_info* items, std::uint32_t cap, std::uint32_t stride,
                                      std::uint32_t* count) noexcept {
            return guarded(s, MSIX_RT_CAP_PLACES, false, [&](SynthProvider& p) {
                return enumerate_into<msix_rt_place_info>(std::uint32_t(p.places_list_.size()), items, cap, stride, count,
                                                          [&](msix_rt_place_info& it, std::uint32_t i) {
                                                              const auto& d = p.places_list_[i];
                                                              it.kind = d.kind;
                                                              it.id = to_abi(d.id);
                                                              it.flags = d.flags;
                                                              it.capacity = d.capacity;
                                                              it.entrance = d.entrance;
                                                          });
            });
        };
        places_.place_state = [](void* s, msix_rt_string_view id, std::uint32_t* out) noexcept {
            return guarded(s, MSIX_RT_CAP_PLACES, false, [&](SynthProvider& p) -> msix_rt_result {
                const PlaceDef* d = p.place(to_view(id));
                if (!d || !out)
                    return d ? MSIX_RT_E_INVALID_ARGUMENT : MSIX_RT_E_NOT_FOUND;
                *out = p.state_of(*d);
                return MSIX_RT_OK;
            });
        };
        places_.request_load = [](void* s, msix_rt_string_view id, std::uint64_t* req) noexcept {
            return guarded(s, MSIX_RT_CAP_PLACES, true, [&](SynthProvider& p) -> msix_rt_result {
                const PlaceDef* d = p.place(to_view(id));
                if (!d)
                    return MSIX_RT_E_NOT_FOUND;
                const std::uint64_t r = ++p.next_request_;
                if (req)
                    *req = r;
                if (!(d->flags & MSIX_RT_PLACE_AVAILABLE)) {
                    p.queue_place_event(MSIX_RT_PLACE_EVENT_LOAD_FAILED, d->id, 0, r, MSIX_RT_E_UNSUPPORTED);
                    return MSIX_RT_OK;
                }
                if (d->interior.empty() || g_host->load_interior(H(), d->interior.c_str()) != 0 ||
                    g_host->interior_state(H(), d->interior.c_str()) == 3) {
                    p.queue_place_event(MSIX_RT_PLACE_EVENT_LOADED, d->id, 0, r, MSIX_RT_OK);
                    return MSIX_RT_OK;
                }
                for (const auto& l : p.loading_)
                    if (l.first == d->id) { // already streaming: answer with the same request
                        if (req)
                            *req = l.second;
                        return MSIX_RT_OK;
                    }
                if (p.loading_.size() >= k_max_pending_loads)
                    return MSIX_RT_E_QUEUE_FULL;
                p.loading_.push_back({d->id, r});
                return MSIX_RT_OK;
            });
        };
        places_.release = [](void* s, msix_rt_string_view id) noexcept {
            return guarded(s, MSIX_RT_CAP_PLACES, true, [&](SynthProvider& p) -> msix_rt_result {
                const PlaceDef* d = p.place(to_view(id));
                if (!d)
                    return MSIX_RT_E_NOT_FOUND;
                if (p.pending_transition_ && p.pending_transition_->place == d->id) {
                    // Releasing the target of a pending transition fails that transition.
                    p.queue_place_event(MSIX_RT_PLACE_EVENT_TRANSITION_FAILED, d->id, p.pending_transition_->instance,
                                        p.pending_transition_->request, MSIX_RT_E_NOT_FOUND);
                    p.pending_transition_.reset();
                }
                if (!d->interior.empty())
                    g_host->unload_interior(H(), d->interior.c_str());
                return MSIX_RT_OK;
            });
        };
        places_.transition = [](void* s, msix_rt_string_view id, std::uint64_t instance, const msix_rt_pose* arrival,
                                std::uint64_t* req) noexcept {
            return guarded(s, MSIX_RT_CAP_PLACES, true, [&](SynthProvider& p) -> msix_rt_result {
                const std::string target(to_view(id));
                const PlaceDef* d = target.empty() ? nullptr : p.place(target);
                if (!target.empty() && !d)
                    return MSIX_RT_E_NOT_FOUND;
                if (d && !(d->flags & MSIX_RT_PLACE_ENTERABLE))
                    return MSIX_RT_E_UNSUPPORTED;
                if (arrival && (!msix::rt::pose_valid(*arrival) || std::fabs(arrival->position.x) > k_max_arrival_m ||
                                std::fabs(arrival->position.y) > k_max_arrival_m || std::fabs(arrival->position.z) > k_max_arrival_m))
                    return MSIX_RT_E_INVALID_ARGUMENT;
                // The ABI key is opaque and 64-bit; SynthApp's are 32-bit: translate (stable per key).
                if (instance != 0 && !p.instance_ids_.count(instance) && p.instance_ids_.size() >= 65536)
                    return MSIX_RT_E_CAPACITY;
                if (p.pending_transition_)
                    return MSIX_RT_E_QUEUE_FULL; // one transition at a time
                const std::uint64_t r = ++p.next_request_;
                if (req)
                    *req = r;
                Transition t;
                t.place = target;
                t.interior = d ? d->interior : std::string();
                t.instance = instance;
                t.request = r;
                if (arrival)
                    t.arrival = from_canonical(*arrival);
                else if (d)
                    t.arrival = {{0.f, 0.f, 0.f}, 0.f};
                p.pending_transition_ = t;
                if (!t.interior.empty())
                    g_host->load_interior(H(), t.interior.c_str());
                p.queue_place_event(MSIX_RT_PLACE_EVENT_TRANSITION_STARTED, target, instance, r, MSIX_RT_OK);
                return MSIX_RT_OK;
            });
        };
        places_.current_place = [](void* s, msix_rt_string_view* out, std::uint64_t* instance) noexcept {
            return guarded(s, MSIX_RT_CAP_PLACES, false, [&](SynthProvider& p) -> msix_rt_result {
                std::uint32_t inst = 0;
                const char* interior = g_host->player_interior(H(), &inst);
                if (out) {
                    *out = {};
                    for (const auto& d : p.places_list_)
                        if (interior && d.interior == interior)
                            *out = to_abi(d.id);
                }
                if (instance)
                    *instance = interior ? p.consumer_instance(inst) : 0;
                return MSIX_RT_OK;
            });
        };
        places_.set_sink = [](void* s, const msix_rt_places_sink* sink) noexcept {
            auto* p = static_cast<SynthProvider*>(s);
            if (!p->on_thread())
                return MSIX_RT_E_WRONG_THREAD;
            if (p->in_restricted_callback()) // e.g. inside on_place_event: replace would self-deadlock
                return MSIX_RT_E_WRONG_STATE;
            if (sink == nullptr) {
                (void)p->places_slot_.replace(nullptr);
                return MSIX_RT_OK;
            }
            return guarded(s, MSIX_RT_CAP_PLACES, true, [&](SynthProvider& pp) -> msix_rt_result {
                if (sink->struct_size < sizeof(msix_rt_places_sink) || sink->on_place_event == nullptr)
                    return MSIX_RT_E_INVALID_ARGUMENT;
                (void)pp.places_slot_.replace(sink);
                return MSIX_RT_OK;
            });
        };
    }

    // ---- places implementation ----
    struct Transition {
        std::string place, interior;
        std::uint64_t instance = 0, request = 0;
        sa_transform arrival{};
    };
    struct QueuedPlaceEvent {
        std::uint32_t type;
        std::string place;
        std::uint64_t instance, request;
        msix_rt_result reason;
    };

    void build_places() {
        PlaceDef exterior;
        exterior.id = "region.exterior";
        exterior.kind = MSIX_RT_PLACE_REGION;
        exterior.flags = MSIX_RT_PLACE_AVAILABLE | MSIX_RT_PLACE_ENTERABLE;
        places_list_.push_back(exterior);
        for (std::uint32_t i = 0; i < g_host->interior_count(H()); ++i) {
            const sa_interior_info* in = g_host->interior(H(), i);
            PlaceDef d;
            d.interior = in->name;
            const bool property = (in->flags & SA_INTERIOR_PROPERTY) != 0;
            const bool instanced = (in->flags & SA_INTERIOR_INSTANCED) != 0;
            d.kind = property ? MSIX_RT_PLACE_PROPERTY : instanced ? MSIX_RT_PLACE_INSTANCE_TEMPLATE : MSIX_RT_PLACE_INTERIOR;
            d.id = std::string(property ? "property." : "interior.") + in->name;
            if (!(in->flags & SA_INTERIOR_MISSING))
                d.flags |= MSIX_RT_PLACE_AVAILABLE | MSIX_RT_PLACE_ENTERABLE; // missing: listed, but neither
            if (in->flags & SA_INTERIOR_STREAMED)
                d.flags |= MSIX_RT_PLACE_STREAMED;
            if (instanced)
                d.flags |= MSIX_RT_PLACE_INSTANCEABLE;
            if (in->flags & SA_INTERIOR_RELOADS)
                d.flags |= MSIX_RT_PLACE_CHANGES_WORLD;
            d.capacity = in->capacity;
            d.entrance = to_canonical(in->door);
            places_list_.push_back(d);
        }
    }
    const PlaceDef* place(std::string_view id) const {
        for (const auto& d : places_list_)
            if (d.id == id)
                return &d;
        return nullptr;
    }
    std::uint32_t state_of(const PlaceDef& d) const {
        if (!(d.flags & MSIX_RT_PLACE_AVAILABLE))
            return MSIX_RT_PLACE_STATE_UNAVAILABLE;
        if (d.interior.empty())
            return MSIX_RT_PLACE_STATE_LOADED;
        switch (g_host->interior_state(H(), d.interior.c_str())) {
        case 2: return MSIX_RT_PLACE_STATE_LOADING;
        case 3: return MSIX_RT_PLACE_STATE_LOADED;
        default: return MSIX_RT_PLACE_STATE_AVAILABLE;
        }
    }
    void queue_place_event(std::uint32_t type, std::string place, std::uint64_t instance, std::uint64_t request,
                           msix_rt_result reason) {
        place_events_.push_back({type, std::move(place), instance, request, reason});
    }
    /// Each frame: streaming completions and pending transitions (never inside a consumer call).
    void poll_places() {
        for (auto it = loading_.begin(); it != loading_.end();) {
            const PlaceDef* d = place(it->first);
            if (d && state_of(*d) == MSIX_RT_PLACE_STATE_LOADED) {
                queue_place_event(MSIX_RT_PLACE_EVENT_LOADED, d->id, 0, it->second, MSIX_RT_OK);
                it = loading_.erase(it);
            } else {
                ++it;
            }
        }
        if (pending_transition_) {
            Transition t = *pending_transition_;
            if (!t.interior.empty() && g_host->interior_state(H(), t.interior.c_str()) != 3)
                return; // still streaming
            pending_transition_.reset();
            const int rc = g_host->move_player(H(), t.interior.empty() ? nullptr : t.interior.c_str(),
                                               local_instance(t.instance), &t.arrival);
            queue_place_event(rc == 0 ? MSIX_RT_PLACE_EVENT_TRANSITION_COMPLETED : MSIX_RT_PLACE_EVENT_TRANSITION_FAILED,
                              t.place, t.instance, t.request, rc == 0 ? MSIX_RT_OK : MSIX_RT_E_INTERNAL);
        }
    }
    void flush_place_events() {
        while (!place_events_.empty()) {
            QueuedPlaceEvent q = place_events_.front();
            msix_rt_place_event e{};
            e.struct_size = sizeof e;
            e.type = q.type;
            e.place = to_abi(q.place);
            e.instance = q.instance;
            e.request = q.request;
            e.reason = q.reason;
            const bool delivered = deliver_extension([&] {
                places_slot_.with([&](const msix_rt_places_sink* s) { s->on_place_event(s->self, &e); });
            });
            if (!delivered)
                return; // not now (stopped or inside a consumer call): keep queued
            if (!place_events_.empty())
                place_events_.pop_front();
        }
    }

    std::vector<ArchetypeDesc> archetypes_cache_;
    std::unordered_map<sa_object, double> spawn_tick_;
    std::unordered_map<sa_object, std::string> model_of_;
    std::vector<std::string> readback_;
    std::vector<PlaceDef> places_list_;
    std::vector<std::pair<std::string, std::uint64_t>> loading_;
    std::optional<Transition> pending_transition_;
    std::deque<QueuedPlaceEvent> place_events_;
    pk::SinkSlot<msix_rt_places_sink> places_slot_;
    std::uint64_t next_request_ = 0;
    // Consumer instance keys (64-bit, opaque) <-> SynthApp instance ids (32-bit, 1..).
    std::map<std::uint64_t, std::uint32_t> instance_ids_;
    std::map<std::uint32_t, std::uint64_t> instance_keys_;
    std::uint32_t local_instance(std::uint64_t key) {
        if (key == 0)
            return 0;
        auto [it, added] = instance_ids_.try_emplace(key, static_cast<std::uint32_t>(instance_ids_.size() + 1));
        if (added)
            instance_keys_[it->second] = key;
        return it->second;
    }
    std::uint64_t consumer_instance(std::uint32_t id) const {
        auto it = instance_keys_.find(id);
        return it == instance_keys_.end() ? id : it->second;
    }
    std::uint32_t width_ = 0, height_ = 0;
    msix_rt_character_api character_{};
    msix_rt_places_api places_{};
};

// ---- plugin glue and the T1 bootstrap ------------------------------------------------------------

struct PluginState {
    bool test_control = false;
    std::string consumer_path, trusted_dir, consumer_args, sha256_hex;
    bool require_signature = false;
    msix::rt::Library consumer_lib;
    msix_rt_consumer_detach_fn detach = nullptr;
    void* session = nullptr;
};
PluginState* g_state = nullptr;

SynthProvider* provider() { return static_cast<SynthProvider*>(pk::instance()); }

void parse_args(const char* args, PluginState& st) {
    std::string s = args ? args : "";
    std::size_t pos = 0;
    while (pos <= s.size()) {
        const std::size_t bar = s.find('|', pos);
        const std::string item = s.substr(pos, bar == std::string::npos ? std::string::npos : bar - pos);
        const std::size_t eq = item.find('=');
        const std::string key = item.substr(0, eq), value = eq == std::string::npos ? "" : item.substr(eq + 1);
        if (key == "test-control")
            st.test_control = true;
        else if (key == "consumer")
            st.consumer_path = value;
        else if (key == "trusted")
            st.trusted_dir = value;
        else if (key == "consumer-args")
            st.consumer_args = value;
        else if (key == "sha256")
            st.sha256_hex = value;
        else if (key == "signed")
            st.require_signature = true;
        if (bar == std::string::npos)
            break;
        pos = bar + 1;
    }
}

} // namespace

// The provider entry point (also usable in topology T2 by a consumer that loads this DLL while
// SynthApp hosts it).
MSIX_RT_PK_EXPORT_ENTRY()

namespace {

void attach_consumer() {
    PluginState& st = *g_state;
    if (st.consumer_path.empty())
        return;
    // The trust policy is explicit: a trusted directory is required (it must not be writable by
    // standard users, spec §12), "." and ".." segments are refused rather than normalised away,
    // and a SHA-256 pin or a signature can be required.
    auto has_dots = [](const std::filesystem::path& p) {
        for (const auto& part : p)
            if (part == "." || part == "..")
                return true;
        return false;
    };
    const std::filesystem::path raw(st.consumer_path), raw_dir(st.trusted_dir);
    if (st.trusted_dir.empty() || has_dots(raw) || has_dots(raw_dir)) {
        g_host->log(H(), "msix provider: consumer refused: trusted= is required and paths must not contain . or ..");
        return;
    }
    const std::filesystem::path path = raw.lexically_normal(); // separators only
    msix::rt::LoadPolicy policy;
    policy.trusted_directories.push_back(raw_dir.lexically_normal());
    policy.require_signature = st.require_signature;
    if (!st.sha256_hex.empty()) {
        msix::rt::Sha256 pin{};
        if (st.sha256_hex.size() != 64) {
            g_host->log(H(), "msix provider: consumer refused: sha256= must be 64 hex digits");
            return;
        }
        for (std::size_t i = 0; i < 32; ++i)
            pin[i] = static_cast<std::uint8_t>(std::stoul(st.sha256_hex.substr(i * 2, 2), nullptr, 16));
        policy.sha256 = pin;
    }
    auto lib = msix::rt::Library::load(path, policy);
    if (!lib) {
        g_host->log(H(), ("msix provider: consumer load refused: " + lib.status().message()).c_str());
        return;
    }
    st.consumer_lib = std::move(*lib);
    auto attach = reinterpret_cast<msix_rt_consumer_attach_fn>(st.consumer_lib.symbol(MSIX_RT_CONSUMER_ATTACH_SYMBOL));
    st.detach = reinterpret_cast<msix_rt_consumer_detach_fn>(st.consumer_lib.symbol(MSIX_RT_CONSUMER_DETACH_SYMBOL));
    if (!attach || !st.detach) {
        g_host->log(H(), "msix provider: consumer lacks msix_rt_consumer_attach/detach");
        st.consumer_lib.reset();
        return;
    }
    msix_rt_attach_info info{};
    info.struct_size = sizeof info;
    info.abi_version = MSIX_RT_ABI_VERSION;
    info.open = &msix_rt_provider_open;
    info.args = to_abi(st.consumer_args);
    const msix_rt_result r = attach(&info, &st.session);
    if (MSIX_RT_FAILED(r)) {
        g_host->log(H(), ("msix provider: consumer attach failed: " + std::string(msix::rt::result_name(r))).c_str());
        st.detach = nullptr;
        st.session = nullptr;
        st.consumer_lib.reset();
    }
}

} // namespace

SA_PLUGIN_EXPORT int sa_plugin_init(const sa_host_api* host, const char* args, sa_plugin_api* out) {
    if (host == nullptr || out == nullptr || host->version != SA_PLUGIN_API_VERSION)
        return -1;
    g_host = host;
    g_state = new PluginState();
    parse_args(args, *g_state);
    pk::set_factory([] { return std::make_unique<SynthProvider>(g_state->test_control); });

    // Fill `out` first: in test mode the consumer may drive SynthApp ticks from inside attach.
    out->self = nullptr;
    out->on_tick = [](void*, double dt) {
        if (auto* p = provider())
            p->tick(dt);
    };
    out->on_world_loaded = [](void*, std::uint32_t) {
        if (auto* p = provider())
            p->world_loaded();
    };
    out->on_world_unloading = [](void*, std::uint32_t) {
        if (auto* p = provider())
            p->world_unloading();
    };
    out->on_object_destroyed = [](void*, sa_object o) {
        if (auto* p = provider())
            p->object_destroyed(o);
    };
    out->on_device = [](void*, int ev, void* dev) {
        if (auto* p = provider())
            p->device(ev, dev);
    };
    out->on_render = [](void*, const sa_render_info* r) {
        if (auto* p = provider(); p && r)
            p->render(*r);
    };
    out->on_input = [](void*, const sa_input* in) -> int {
        auto* p = provider();
        return (p && in) ? p->input(*in) : 0;
    };
    out->input_blocked = [](void*, int keyboard) -> int {
        auto* p = provider();
        return p ? p->input_blocked(keyboard) : 0;
    };
    out->on_shutdown = [](void*) {
        PluginState* st = g_state;
        if (st->detach)
            st->detach(st->session); // the consumer stops and closes what it opened
        if (auto* p = provider())
            p->root()->close(p->root()->self); // a consumer that did not close
        st->consumer_lib.reset(); // FreeLibrary after detach and close
        delete st;
        g_state = nullptr;
    };
    attach_consumer();
    return 0;
}
