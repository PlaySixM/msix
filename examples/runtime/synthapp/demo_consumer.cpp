// Demo consumer for SynthApp (topology T1, msix_rt_bootstrap.h), built on the consumer SDK.
//
// It stands where a multiplayer client (e.g. a SixM ABI adapter) would stand, but runs a fixed,
// deterministic script instead of networking: no replication protocol, no server. It exercises
// every capability SynthApp's provider offers and prints what happened, so a headless run can be
// checked automatically:
//   - three synthetic "remote" characters moving on circles (create / present / retire)
//   - appearance: applied at creation, changed later, invalid requests reported per value
//   - host-initiated loss: one character strays beyond SynthApp's culling distance and is
//     re-created when on_entity_lost arrives
//   - places: stream an interior, transition into it (instance 42), into a world-changing
//     instanced garage (WORLD_LOST/READY: characters rebuilt), and back outside
//   - render overlay (a rectangle via ClearView) and input (F1 toggles keyboard capture)
//
// consumer-args: "trace" prints one line per event.
#include "msix/runtime/msix_rt_abi_character.h"
#include "msix/runtime/msix_rt_bootstrap.h"
#include "msix/runtime/sdk/consumer.hpp"

#include <d3d11_1.h>

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using namespace msix::rt;

namespace {

struct Remote {
    msix_rt_entity_handle handle{};
    std::string archetype;
    double radius_m = 6, phase = 0;
    bool stray = false;
};

class Demo final : public ConsumerCallbacks, public InputHandler, public RenderHandler {
public:
    Status attach(msix_rt_provider_open_fn open, std::string_view args) {
        trace_ = args.find("trace") != std::string_view::npos;
        OpenOptions o;
        o.consumer_name = "msix.demo-consumer";
        auto p = Provider::open(open, o);
        if (!p)
            return p.status();
        provider_ = std::move(*p);
        say("provider " + provider_.info().name + " " + provider_.info().version);
        auto remote = provider_.remote_entities();
        if (!remote)
            return remote.status();
        remote_ = std::move(*remote);
        if (auto c = provider_.query(MSIX_RT_CAP_CHARACTER, 1, sizeof(msix_rt_character_api)))
            character_ = static_cast<const msix_rt_character_api*>(*c);
        if (auto pl = provider_.query(MSIX_RT_CAP_PLACES, 1, sizeof(msix_rt_places_api)))
            places_ = static_cast<const msix_rt_places_api*>(*pl);
        if (auto st = provider_.start(*this); !st)
            return st;
        if (auto in = provider_.input_events()) {
            input_ = std::move(*in);
            if (auto reg = input_.register_handler(*this))
                input_reg_ = std::move(*reg);
        }
        if (auto rd = provider_.render_d3d11()) {
            render_ = std::move(*rd);
            if (auto reg = render_.register_handler(*this))
                render_reg_ = std::move(*reg);
        }
        if (places_) {
            places_sink_.struct_size = sizeof places_sink_;
            places_sink_.self = this;
            places_sink_.on_place_event = [](void* self, const msix_rt_place_event* e) noexcept {
                try {
                    static_cast<Demo*>(self)->on_place(*e);
                } catch (...) {
                }
            };
            places_->set_sink(places_->self, &places_sink_);
            describe_places();
        }
        if (character_)
            describe_characters();
        spawn_all();
        return {};
    }

    void detach() {
        input_reg_.reset();
        render_reg_.reset();
        if (places_)
            places_->set_sink(places_->self, nullptr);
        for (auto& r : remotes_)
            if (remote_.holds(r.handle))
                (void)remote_.retire(r.handle);
        const auto& st = provider_.stats();
        std::printf("[demo] summary created=%d lost=%d recreated=%d presented=%llu appearance_issues=%d "
                    "readback_ok=%d place_events=%d transitions=%d world_changes=%d overlays=%d inputs=%d "
                    "consumed=%d violations=%llu callbacks_while_stopped=%llu\n",
                    created_, lost_, recreated_, static_cast<unsigned long long>(presented_), issues_, readback_ok_,
                    place_events_, transitions_, world_changes_, overlays_, inputs_, consumed_,
                    static_cast<unsigned long long>(st.provider_violations),
                    static_cast<unsigned long long>(st.callbacks_while_stopped));
        provider_.shutdown();
        remote_ = RemoteEntities{};
        input_ = InputEvents{};
        render_ = RenderD3D11{};
    }

    // ---- ConsumerCallbacks ----
    void on_host_event(const msix_rt_host_event& e) override {
        if (e.type == MSIX_RT_EVENT_WORLD_LOST) {
            ++world_changes_;
            say("world lost " + std::to_string(e.world));
            for (auto& r : remotes_)
                r.handle = {}; // the provider invalidated them; rebuild on the next frame (like SixM replicas)
        } else if (e.type == MSIX_RT_EVENT_WORLD_READY) {
            say("world ready " + std::to_string(e.world));
            rebuild_ = true;
        }
    }
    void on_entity_lost(msix_rt_entity_handle h, msix_rt_result reason) override {
        ++lost_;
        for (auto& r : remotes_)
            if (r.handle.world == h.world && r.handle.slot == h.slot) {
                say("entity lost (" + std::string(result_name(reason)) + "): " + r.archetype + ", re-creating closer");
                r.handle = {};
                r.stray = false; // come back within range
                rebuild_ = true;
            }
    }
    void on_frame(const msix_rt_frame_info& f) override {
        frame_ = f.frame_index;
        if (rebuild_ && f.world != 0) {
            rebuild_ = false;
            for (auto& r : remotes_)
                if (r.handle.world == 0 && create(r))
                    ++recreated_;
        }
        animate();
        script();
    }

    // ---- InputHandler ----
    std::uint32_t on_input(const msix_rt_input_event& e) override {
        ++inputs_;
        if (e.kind == MSIX_RT_INPUT_KEY_DOWN && e.virtual_key == 0x70 /* VK_F1 */) {
            chat_open_ = !chat_open_;
            pending_capture_ = true; // applied on the presentation thread (next frame)
            ++consumed_;
            return MSIX_RT_INPUT_CONSUMED;
        }
        if (e.kind == MSIX_RT_INPUT_TEXT && chat_open_) {
            ++consumed_;
            return MSIX_RT_INPUT_CONSUMED;
        }
        return MSIX_RT_INPUT_PASS;
    }

    // ---- RenderHandler ----
    void on_device_event(std::uint32_t ev, void*, std::uint32_t, std::uint32_t, std::uint32_t) override {
        if (ev == MSIX_RT_DEVICE_DETACHED || ev == MSIX_RT_DEVICE_LOST)
            say(ev == MSIX_RT_DEVICE_DETACHED ? "render sink detached" : "render device lost");
    }
    void on_overlay(const msix_rt_d3d11_frame& f) override {
        ++overlays_;
        auto* ctx = static_cast<ID3D11DeviceContext*>(f.context);
        ID3D11DeviceContext1* ctx1 = nullptr;
        if (ctx && SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1)))) {
            const float panel[4] = {chat_open_ ? 0.9f : 0.1f, 0.2f, 0.1f, 1.f};
            const D3D11_RECT rect{8, 8, LONG(std::min<std::uint32_t>(f.width, 120)), LONG(std::min<std::uint32_t>(f.height, 40))};
            ctx1->ClearView(static_cast<ID3D11View*>(f.render_target), panel, &rect, 1);
            ctx1->Release();
        }
    }

private:
    void say(const std::string& s) const {
        if (trace_)
            std::printf("[demo] frame %llu: %s\n", static_cast<unsigned long long>(frame_), s.c_str());
    }

    void spawn_all() {
        remotes_ = {{{}, "synth.human", 6, 0, false}, {{}, "synth.robot", 9, 2, false}, {{}, "synth.human", 4, 4, true}};
        for (auto& r : remotes_)
            create(r);
    }

    bool create(Remote& r) {
        const double rad = r.stray ? 400.0 : r.radius_m; // the stray one starts far away
        auto h = remote_.create(r.archetype, make_pose(rad * std::cos(r.phase), rad * std::sin(r.phase), 0));
        if (!h) {
            say("create failed: " + h.status().message());
            return false;
        }
        r.handle = *h;
        ++created_;
        if (character_)
            dress(r);
        return true;
    }

    // ---- appearance ----
    static msix_rt_appearance_value num(const char* id, double v) {
        msix_rt_appearance_value a{};
        a.param = to_abi(id);
        a.value.type = MSIX_RT_VALUE_FLOAT64;
        a.value.as.f = v;
        return a;
    }
    static msix_rt_appearance_value str(const char* id, const char* v) {
        msix_rt_appearance_value a{};
        a.param = to_abi(id);
        a.value.type = MSIX_RT_VALUE_STRING;
        a.value.as.s = to_abi(v);
        return a;
    }
    static msix_rt_appearance_value rgb(const char* id, double r, double g, double b) {
        msix_rt_appearance_value a{};
        a.param = to_abi(id);
        a.value.type = MSIX_RT_VALUE_VEC3;
        a.value.as.v = {r, g, b};
        return a;
    }

    int apply(msix_rt_entity_handle h, const std::vector<msix_rt_appearance_value>& v, std::uint32_t flags = 0) {
        msix_rt_appearance_issue issues[16]{};
        std::uint32_t n = 0;
        const msix_rt_result r = character_->apply_appearance(character_->self, h, flags, v.data(), std::uint32_t(v.size()),
                                                              issues, 16, sizeof(msix_rt_appearance_issue), &n);
        for (std::uint32_t i = 0; i < n && i < 16; ++i) {
            ++issues_;
            say("appearance issue: " + std::string(to_view(v[issues[i].index].param)) + " code " +
                std::to_string(issues[i].code));
        }
        if (MSIX_RT_FAILED(r))
            say("apply_appearance " + std::string(result_name(r)));
        return static_cast<int>(n);
    }

    void dress(const Remote& r) {
        if (r.archetype == "synth.human") {
            apply(r.handle, {num("body.height", 1.1), num("face.jaw", 0.4), num("face.nose", -0.2), str("hair.style", "hair_long"),
                             rgb("colour.skin", 0.8, 0.6, 0.5), str("outfit.top", "top_jacket_02"),
                             str("outfit.legs", "legs_jeans_01"), str("acc.hat", "hat_cap_01")});
        } else {
            // A robot has no face: the provider must say so explicitly (UNKNOWN_PARAM).
            apply(r.handle, {rgb("colour.paint", 0.2, 0.4, 0.9), str("acc.antenna", "antenna_dish"), num("face.jaw", 0.5)});
        }
        // Read back and compare one value.
        msix_rt_appearance_value back[16]{};
        std::uint32_t n = 16;
        if (character_->get_appearance(character_->self, r.handle, back, 16, &n) == MSIX_RT_OK)
            for (std::uint32_t i = 0; i < n; ++i)
                if (to_view(back[i].param) == (r.archetype == "synth.human" ? "outfit.top" : "acc.antenna") &&
                    back[i].value.type == MSIX_RT_VALUE_STRING)
                    readback_ok_ += to_view(back[i].value.as.s) == (r.archetype == "synth.human" ? "top_jacket_02" : "antenna_dish");
    }

    void describe_characters() {
        std::uint32_t n = 0;
        character_->enumerate_archetypes(character_->self, nullptr, 0, sizeof(msix_rt_character_archetype_info), &n);
        std::vector<msix_rt_character_archetype_info> a(n);
        character_->enumerate_archetypes(character_->self, a.data(), n, sizeof(msix_rt_character_archetype_info), &n);
        for (const auto& x : a)
            say("character archetype " + std::string(to_view(x.id)) + " features 0x" + hex(x.features) + " params " +
                std::to_string(x.parameter_count));
        msix_rt_string_view arch{};
        std::uint32_t c = 0;
        const auto r = character_->get_local_appearance(character_->self, &arch, nullptr, 0, &c);
        say("local appearance readback: " + std::string(result_name(r)));
    }

    void describe_places() {
        std::uint32_t n = 0;
        places_->enumerate_places(places_->self, nullptr, 0, sizeof(msix_rt_place_info), &n);
        std::vector<msix_rt_place_info> p(n);
        places_->enumerate_places(places_->self, p.data(), n, sizeof(msix_rt_place_info), &n);
        for (const auto& x : p) {
            std::uint32_t state = 0;
            places_->place_state(places_->self, x.id, &state);
            say("place " + std::string(to_view(x.id)) + " kind " + std::to_string(x.kind) + " flags 0x" + hex(x.flags) +
                " state " + std::to_string(state));
        }
    }

    static std::string hex(std::uint32_t v) {
        char b[16];
        std::snprintf(b, sizeof b, "%x", v);
        return b;
    }

    // ---- per frame ----
    void animate() {
        std::vector<msix_rt_entity_state> states;
        for (auto& r : remotes_) {
            if (r.handle.world == 0)
                continue;
            const double a = r.phase + static_cast<double>(frame_) * 0.02;
            const double rad = r.stray ? 400.0 : r.radius_m;
            states.push_back(make_state(r.handle, make_pose(rad * std::cos(a), rad * std::sin(a), 0,
                                                            quat_from_heading(std::fmod(a * 57.2957795, 360.0) - 180.0))));
        }
        std::uint32_t skipped = 0;
        if (!states.empty() && remote_.present(states, &skipped))
            presented_ += states.size() - skipped;
    }

    void script() {
        if (pending_capture_) {
            pending_capture_ = false;
            (void)input_.set_capture(chat_open_ ? (MSIX_RT_CAPTURE_KEYBOARD | MSIX_RT_CAPTURE_TEXT) : 0u);
            say(chat_open_ ? "chat open: keyboard captured" : "chat closed");
        }
        if (character_ && frame_ == 200 && !remotes_.empty() && remotes_[0].handle.world != 0) {
            // Runtime change: outfit is mutable, body.height is spawn-only (NOT_MUTABLE), plus an unknown option.
            apply(remotes_[0].handle, {str("outfit.top", "top_hoodie_03"), num("body.height", 0.9), str("acc.glasses", "monocle_99")});
            // Atomic request with an out-of-range morph applies nothing.
            apply(remotes_[0].handle, {num("face.eyes", 3.0), str("outfit.legs", "legs_shorts_02")}, MSIX_RT_APPLY_ATOMIC);
        }
        if (!places_)
            return;
        std::uint64_t req = 0;
        if (frame_ == 60)
            places_->request_load(places_->self, to_abi("interior.apartment_03"), &req);
        if (frame_ == 61)
            places_->request_load(places_->self, to_abi("property.house_12"), &req); // missing from this build
        if (frame_ == 120) {
            msix_rt_pose arrival = make_pose(2, 3, 0);
            places_->transition(places_->self, to_abi("interior.apartment_03"), 42, &arrival, &req);
        }
        if (frame_ == 300)
            places_->transition(places_->self, to_abi("interior.garage_01"), 7, nullptr, &req); // changes the world
        if (frame_ == 450)
            places_->transition(places_->self, to_abi(""), 0, nullptr, &req); // back outside
    }

    void on_place(const msix_rt_place_event& e) {
        ++place_events_;
        if (e.type == MSIX_RT_PLACE_EVENT_TRANSITION_COMPLETED)
            ++transitions_;
        say("place event " + std::to_string(e.type) + " " + std::string(to_view(e.place)) + " instance " +
            std::to_string(e.instance) + " " + std::string(result_name(e.reason)));
    }

    bool trace_ = false;
    Provider provider_;
    RemoteEntities remote_;
    InputEvents input_;
    RenderD3D11 render_;
    SinkRegistration input_reg_, render_reg_;
    const msix_rt_character_api* character_ = nullptr;
    const msix_rt_places_api* places_ = nullptr;
    msix_rt_places_sink places_sink_{};
    std::vector<Remote> remotes_;
    std::uint64_t frame_ = 0, presented_ = 0;
    bool rebuild_ = false, chat_open_ = false, pending_capture_ = false;
    int created_ = 0, lost_ = 0, recreated_ = 0, issues_ = 0, readback_ok_ = 0, place_events_ = 0, transitions_ = 0,
        world_changes_ = 0, overlays_ = 0, inputs_ = 0, consumed_ = 0;
};

} // namespace

MSIX_RT_EXTERN_C __declspec(dllexport) msix_rt_result MSIX_RT_CALL
msix_rt_consumer_attach(const msix_rt_attach_info* info, void** out_session) MSIX_RT_NOEXCEPT {
    try {
        if (!info || !out_session || info->struct_size < sizeof(msix_rt_attach_info) || !info->open)
            return MSIX_RT_E_INVALID_ARGUMENT;
        auto demo = std::make_unique<Demo>();
        const Status st = demo->attach(info->open, to_view(info->args));
        if (!st) {
            std::printf("[demo] attach failed: %s\n", st.message().c_str());
            demo->detach();
            return st.code();
        }
        *out_session = demo.release();
        return MSIX_RT_OK;
    } catch (...) {
        return MSIX_RT_E_INTERNAL;
    }
}

MSIX_RT_EXTERN_C __declspec(dllexport) void MSIX_RT_CALL msix_rt_consumer_detach(void* session) MSIX_RT_NOEXCEPT {
    try {
        auto* demo = static_cast<Demo*>(session);
        if (demo) {
            demo->detach();
            delete demo;
        }
    } catch (...) {
    }
}
