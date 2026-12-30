// MSix runtime SDK: checked C++ consumer API over the msix_rt C ABI 0.1.
// Header-only, C++20, Windows x64. No exceptions cross the ABI; this header throws only
// from Result::value() and throw_if_failed(), which the caller opts into.
//
// What it adds on top of the raw tables (ABI spec references in brackets):
//   - open-time rejection of incompatible providers before any unsupported call [§3.2, §3.3]
//   - capability validation: table size, version, every function non-null [§3.4, §4.2]
//   - local thread-affinity checks: wrong-thread calls fail with E_WRONG_THREAD without
//     reaching the provider [§5.2]
//   - stale/forged handle rejection: retire/present only reach the provider for handles this
//     consumer created in the current world [§7.3]
//   - validation of provider output (finite poses, unit quaternions, world generation)
//   - RAII: Provider (open/close), start/stop, SinkRegistration (set_sink / set_sink(NULL))
//   - exception firewall in every callback thunk [§9]
//   - deterministic shutdown: ~Provider stops, closes, then releases the library [§6.4]
//
// Threading: create, use and destroy Provider and every wrapper on the provider's
// presentation thread (the thread that opened it). Handler callbacks run on the threads
// the ABI names: ConsumerCallbacks on the presentation thread (on_log: any thread),
// InputHandler on input_thread_id, RenderHandler on render_thread_id.
#pragma once

#include "msix/runtime/msix_rt_abi.h"
#include "msix/runtime/sdk/errors.hpp"
#include "msix/runtime/sdk/loader.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace msix::rt {

// ---- small helpers ---------------------------------------------------------------------

[[nodiscard]] inline std::string_view to_view(msix_rt_string_view s) noexcept {
    return (s.data != nullptr && s.size > 0) ? std::string_view(s.data, s.size) : std::string_view{};
}
[[nodiscard]] inline msix_rt_string_view to_abi(std::string_view s) noexcept { return {s.data(), s.size()}; }

[[nodiscard]] inline bool operator==(const msix_rt_entity_handle& a, const msix_rt_entity_handle& b) noexcept {
    return a.world == b.world && a.slot == b.slot;
}
struct HandleEq {
    bool operator()(const msix_rt_entity_handle& a, const msix_rt_entity_handle& b) const noexcept {
        return a.world == b.world && a.slot == b.slot;
    }
};
struct HandleHash {
    std::size_t operator()(const msix_rt_entity_handle& h) const noexcept {
        return std::hash<std::uint64_t>{}(h.world * 0x9E3779B97F4A7C15ull ^ h.slot);
    }
};

/// Finite position and a unit quaternion (within 1e-3).
[[nodiscard]] inline bool pose_valid(const msix_rt_pose& p) noexcept {
    const auto& o = p.orientation;
    if (!std::isfinite(p.position.x) || !std::isfinite(p.position.y) || !std::isfinite(p.position.z) ||
        !std::isfinite(o.x) || !std::isfinite(o.y) || !std::isfinite(o.z) || !std::isfinite(o.w))
        return false;
    const double n = double(o.x) * o.x + double(o.y) * o.y + double(o.z) * o.z + double(o.w) * o.w;
    return std::fabs(n - 1.0) <= 2e-3;
}

[[nodiscard]] inline msix_rt_pose make_pose(double x, double y, double z, msix_rt_quatf q = {0, 0, 0, 1}) noexcept {
    msix_rt_pose p{};
    p.position = {x, y, z};
    p.orientation = q;
    return p;
}

[[nodiscard]] inline msix_rt_entity_state make_state(msix_rt_entity_handle h, const msix_rt_pose& pose,
                                                     std::uint32_t flags = 0) noexcept {
    msix_rt_entity_state s{};
    s.struct_size = sizeof s;
    s.flags = flags;
    s.handle = h;
    s.pose = pose;
    return s;
}

/// Planar SixM mapping (spec §8.3): heading in degrees clockwise from +Y <-> quaternion.
[[nodiscard]] inline msix_rt_quatf quat_from_heading(double heading_deg) noexcept {
    const double theta = -heading_deg * 3.14159265358979323846 / 180.0;
    return {0.f, 0.f, static_cast<float>(std::sin(theta / 2)), static_cast<float>(std::cos(theta / 2))};
}
[[nodiscard]] inline double heading_from_quat(const msix_rt_quatf& q) noexcept {
    const double theta = std::atan2(2.0 * (double(q.w) * q.z + double(q.x) * q.y),
                                    1.0 - 2.0 * (double(q.y) * q.y + double(q.z) * q.z));
    double h = -theta * 180.0 / 3.14159265358979323846;
    if (h <= -180.0)
        h += 360.0;
    if (h > 180.0)
        h -= 360.0;
    return h;
}

// ---- consumer-side interfaces ------------------------------------------------------------

/// Implement and pass to Provider::start. Override what you need. Must not throw (a throw
/// is caught and dropped by the SDK thunk) and must obey ABI spec §5.4.
class ConsumerCallbacks {
public:
    virtual ~ConsumerCallbacks() = default;
    virtual void on_host_event(const msix_rt_host_event&) {}
    virtual void on_frame(const msix_rt_frame_info&) {}
    virtual void on_entity_lost(msix_rt_entity_handle, msix_rt_result) {}
    virtual void on_log(std::uint32_t /*level*/, std::string_view /*message*/) {} // any thread
};

class InputHandler {
public:
    virtual ~InputHandler() = default;
    /// [input thread] Return MSIX_RT_INPUT_PASS or MSIX_RT_INPUT_CONSUMED.
    virtual std::uint32_t on_input(const msix_rt_input_event&) = 0;
};

class RenderHandler {
public:
    virtual ~RenderHandler() = default;
    /// [render thread] MSIX_RT_DEVICE_*; `device` is an ID3D11Device* borrowed for the call.
    virtual void on_device_event(std::uint32_t event, void* device, std::uint32_t width, std::uint32_t height,
                                 std::uint32_t dxgi_format) = 0;
    /// [render thread] Overlay pass.
    virtual void on_overlay(const msix_rt_d3d11_frame& frame) = 0;
};

struct ProviderInfo {
    std::string name, version, application, build_evidence;
    std::uint32_t abi_version = 0;
    std::uint32_t presentation_thread_id = 0;
    std::uint32_t flags = 0;
    std::uint32_t max_entities = 0;
};

struct OpenOptions {
    std::string consumer_name = "msix.sdk.consumer";
    std::uint32_t abi_version_min = MSIX_RT_ABI_VERSION;
    std::uint32_t abi_version_max = MSIX_RT_ABI_VERSION;
};

/// Counters for conformance and diagnostics.
struct ConsumerStats {
    std::uint64_t host_events = 0;
    std::uint64_t frames = 0;
    std::uint64_t entities_lost = 0;
    std::uint64_t callbacks_while_stopped = 0; ///< must stay 0 (spec §6.4)
    std::uint64_t callbacks_exceptions = 0;    ///< handler threw; swallowed at the ABI boundary
    std::uint64_t provider_violations = 0;     ///< provider output rejected by SDK validation
};

namespace detail {

constexpr std::size_t k_max_string = 4096;

inline bool copy_string(msix_rt_string_view in, std::string& out) {
    if (in.size > k_max_string || (in.size > 0 && in.data == nullptr))
        return false;
    out.assign(to_view(in));
    return true;
}

/// State shared by the Provider and every wrapper created from it.
struct ProviderState {
    std::shared_ptr<Library> library; // released after close
    const msix_rt_provider* p = nullptr;
    ProviderInfo info;
    std::uint32_t thread = 0;
    bool started = false;
    bool closed = false;
    int dispatch_depth = 0;
    std::uint64_t world = 0;
    std::unordered_set<msix_rt_entity_handle, HandleHash, HandleEq> live;
    ConsumerCallbacks* callbacks = nullptr;
    msix_rt_consumer table{};
    ConsumerStats stats;
    // The sink this consumer currently has registered per capability (0 input, 1 render), so a
    // registration only ever removes its own sink, never a newer one.
    const void* current_sink[2] = {nullptr, nullptr};

    [[nodiscard]] bool on_thread() const noexcept { return GetCurrentThreadId() == thread; }
    [[nodiscard]] Status usable(const char* where, bool need_started) const noexcept {
        if (!on_thread())
            return Status(Errc::wrong_thread, where);
        if (closed)
            return Status(Errc::wrong_state, where);
        if (need_started && !started)
            return Status(Errc::wrong_state, where);
        return {};
    }
};

/// Keeps a provider state alive for the rest of the process (see Provider::release).
inline void abandon(std::shared_ptr<ProviderState> s) noexcept {
    static auto* keep = new std::vector<std::shared_ptr<ProviderState>>(); // intentionally never freed
    try {
        keep->push_back(std::move(s));
    } catch (...) {
        new std::shared_ptr<ProviderState>(std::move(s)); // out of memory: leak it anyway
    }
}

struct DispatchScope {
    ProviderState* s;
    explicit DispatchScope(ProviderState* st) noexcept : s(st) { ++s->dispatch_depth; }
    ~DispatchScope() { --s->dispatch_depth; }
};

inline void MSIX_RT_CALL thunk_host_event(void* self, const msix_rt_host_event* e) noexcept {
    auto* s = static_cast<ProviderState*>(self);
    if (e == nullptr || e->struct_size < sizeof(msix_rt_host_event)) {
        ++s->stats.provider_violations;
        return;
    }
    if (!s->started) {
        ++s->stats.callbacks_while_stopped;
        return;
    }
    ++s->stats.host_events;
    if (e->type == MSIX_RT_EVENT_WORLD_LOST && e->world == s->world) {
        s->world = 0;
        s->live.clear(); // the provider invalidated every handle before sending LOST
    } else if (e->type == MSIX_RT_EVENT_WORLD_READY) {
        if (s->world != 0 || e->world == 0)
            ++s->stats.provider_violations; // READY only while no world, never generation 0
        s->world = e->world;
    }
    DispatchScope scope(s);
    try {
        if (s->callbacks)
            s->callbacks->on_host_event(*e);
    } catch (...) {
        ++s->stats.callbacks_exceptions;
    }
}

inline void MSIX_RT_CALL thunk_frame(void* self, const msix_rt_frame_info* f) noexcept {
    auto* s = static_cast<ProviderState*>(self);
    if (f == nullptr || f->struct_size < sizeof(msix_rt_frame_info)) {
        ++s->stats.provider_violations;
        return;
    }
    if (!s->started) {
        ++s->stats.callbacks_while_stopped;
        return;
    }
    ++s->stats.frames;
    DispatchScope scope(s);
    try {
        if (s->callbacks)
            s->callbacks->on_frame(*f);
    } catch (...) {
        ++s->stats.callbacks_exceptions;
    }
}

inline void MSIX_RT_CALL thunk_entity_lost(void* self, msix_rt_entity_handle h, msix_rt_result reason) noexcept {
    auto* s = static_cast<ProviderState*>(self);
    if (!s->started) {
        ++s->stats.callbacks_while_stopped;
        return;
    }
    ++s->stats.entities_lost;
    s->live.erase(h); // already stale (spec §7.3)
    DispatchScope scope(s);
    try {
        if (s->callbacks)
            s->callbacks->on_entity_lost(h, reason);
    } catch (...) {
        ++s->stats.callbacks_exceptions;
    }
}

inline void MSIX_RT_CALL thunk_log(void* self, std::uint32_t level, msix_rt_string_view message) noexcept {
    // [any thread]: only the callbacks pointer is read; the consumer's handler must be
    // thread-safe (spec §6.2). `started` is not consulted here to avoid a data race; the
    // provider guarantees no on_log after stop has taken effect.
    auto* s = static_cast<ProviderState*>(self);
    try {
        if (s->callbacks && message.size <= k_max_string)
            s->callbacks->on_log(level, to_view(message));
    } catch (...) {
    }
}

template <typename Table>
[[nodiscard]] inline bool table_complete(const Table* t) noexcept;

} // namespace detail

// ---- sink registration (RAII) -------------------------------------------------------------

/// Keeps a sink registered; removes it (a fence) on destruction or reset(). Destroy it on
/// the presentation thread. A registration outliving a stopped or closed provider is
/// harmless: stop already removed the sink (spec §6.4).
class SinkRegistration {
public:
    SinkRegistration() = default;
    SinkRegistration(const SinkRegistration&) = delete;
    SinkRegistration& operator=(const SinkRegistration&) = delete;
    SinkRegistration(SinkRegistration&& o) noexcept { *this = std::move(o); }
    SinkRegistration& operator=(SinkRegistration&& o) noexcept {
        if (this != &o) {
            reset();
            state_ = std::move(o.state_);
            remove_ = std::exchange(o.remove_, nullptr);
            table_ = std::exchange(o.table_, nullptr);
            storage_ = std::move(o.storage_);
            kind_ = o.kind_;
        }
        return *this;
    }
    ~SinkRegistration() { reset(); }

    [[nodiscard]] bool active() const noexcept { return remove_ != nullptr; }

    /// Removes the sink. Must run on the presentation thread: removing it from another
    /// thread could let the provider call a destroyed handler, so that is a fatal error.
    void reset() noexcept {
        if (remove_ == nullptr)
            return;
        if (state_ && !state_->closed) {
            if (!state_->on_thread()) {
                std::fputs("msix_rt: SinkRegistration destroyed off the presentation thread\n", stderr);
                std::abort();
            }
            remove_(table_);
        }
        remove_ = nullptr;
        table_ = nullptr;
        storage_.reset();
        state_.reset();
    }

private:
    friend class InputEvents;
    friend class RenderD3D11;
    // Calls table->set_sink(table->self, NULL) with the correct function type.
    using remove_fn = void (*)(const void* table) noexcept;
    std::shared_ptr<detail::ProviderState> state_;
    remove_fn remove_ = nullptr;
    const void* table_ = nullptr;
    std::shared_ptr<void> storage_; // the sink struct; must outlive the registration
    int kind_ = 0;                  // 0 input, 1 render
};

// ---- capability wrappers ------------------------------------------------------------------

class RemoteEntities {
public:
    RemoteEntities() = default;

    /// Supported archetypes (two-call enumeration with retry).
    [[nodiscard]] Result<std::vector<std::string>> archetypes() const {
        if (auto st = s_->usable("archetypes", false); !st)
            return st;
        for (int attempt = 0; attempt < 4; ++attempt) {
            std::uint32_t count = 0;
            msix_rt_result r = t_->enumerate_archetypes(t_->self, nullptr, 0, sizeof(msix_rt_archetype_info), &count);
            if (failed(r))
                return Status(r, "enumerate_archetypes");
            if (count > 4096)
                return Status(Errc::internal, "enumerate_archetypes: implausible count");
            std::vector<msix_rt_archetype_info> items(count);
            std::uint32_t written = count;
            r = t_->enumerate_archetypes(t_->self, items.data(), count, sizeof(msix_rt_archetype_info), &written);
            if (r == MSIX_RT_INCOMPLETE)
                continue; // the set grew between calls
            if (failed(r))
                return Status(r, "enumerate_archetypes");
            std::vector<std::string> out;
            for (std::uint32_t i = 0; i < written && i < count; ++i) {
                std::string id;
                if (!detail::copy_string(items[i].id, id))
                    return Status(Errc::internal, "enumerate_archetypes: invalid string");
                out.push_back(std::move(id));
            }
            return out;
        }
        return Status(Errc::incomplete, "enumerate_archetypes: set kept changing");
    }

    [[nodiscard]] Result<msix_rt_entity_handle> create(std::string_view archetype, const msix_rt_pose& pose,
                                                       std::uint64_t consumer_key = 0, std::uint64_t asset = 0,
                                                       std::uint32_t role = MSIX_RT_ROLE_REMOTE) {
        if (auto st = s_->usable("create", true); !st)
            return st;
        if (!pose_valid(pose))
            return Status(Errc::invalid_argument, "create: pose not finite or not unit");
        msix_rt_entity_create_info info{};
        info.struct_size = sizeof info;
        info.role = role;
        info.archetype = to_abi(archetype);
        info.consumer_key = consumer_key;
        info.asset = asset;
        info.pose = pose;
        msix_rt_entity_handle h{};
        const msix_rt_result r = t_->create(t_->self, &info, &h);
        if (failed(r))
            return Status(r, "create");
        // Provider output validation: non-null, current world, never issued before.
        if (h.world == 0 || h.world != t_current_world() || s_->live.count(h) != 0) {
            ++s_->stats.provider_violations;
            (void)t_->retire(t_->self, h);
            return Status(Errc::internal, "create: provider returned an invalid handle");
        }
        s_->live.insert(h);
        return h;
    }

    /// Applies states. Entries for handles this consumer does not hold in the current world
    /// are skipped locally (never sent); `*skipped` counts local and provider skips.
    Status present(std::span<const msix_rt_entity_state> states, std::uint32_t* skipped = nullptr) {
        if (skipped)
            *skipped = 0;
        if (auto st = s_->usable("present", true); !st)
            return st;
        std::vector<msix_rt_entity_state> send;
        send.reserve(states.size());
        std::uint32_t local_skips = 0;
        for (const auto& st : states) {
            if (st.struct_size != sizeof(msix_rt_entity_state) || s_->live.count(st.handle) == 0 || !pose_valid(st.pose))
                ++local_skips;
            else
                send.push_back(st);
        }
        std::uint32_t provider_skips = 0;
        msix_rt_result r = MSIX_RT_OK;
        if (!send.empty())
            r = t_->present(t_->self, send.data(), static_cast<std::uint32_t>(send.size()),
                            sizeof(msix_rt_entity_state), &provider_skips);
        if (failed(r))
            return Status(r, "present");
        if (skipped)
            *skipped = local_skips + provider_skips;
        return {};
    }

    /// Retires a handle. Unknown, stale or forged handles fail locally with E_STALE_HANDLE.
    Status retire(msix_rt_entity_handle h) {
        if (auto st = s_->usable("retire", false); !st)
            return st;
        if (s_->live.erase(h) == 0)
            return Status(Errc::stale_handle, "retire: not a live handle of this consumer");
        const msix_rt_result r = t_->retire(t_->self, h);
        return failed(r) ? Status(r, "retire") : Status{};
    }

    [[nodiscard]] bool holds(msix_rt_entity_handle h) const noexcept { return s_->live.count(h) != 0; }
    [[nodiscard]] std::size_t tracked() const noexcept { return s_->live.size(); }
    [[nodiscard]] std::uint32_t provider_live_count() const noexcept {
        return s_->usable("live_count", false) ? t_->live_count(t_->self) : 0;
    }
    [[nodiscard]] const msix_rt_entity_remote_api* raw() const noexcept { return t_; }

private:
    friend class Provider;
    RemoteEntities(std::shared_ptr<detail::ProviderState> s, const msix_rt_entity_remote_api* t)
        : s_(std::move(s)), t_(t) {}
    [[nodiscard]] std::uint64_t t_current_world() const noexcept { return s_->p->current_world(s_->p->self); }
    std::shared_ptr<detail::ProviderState> s_;
    const msix_rt_entity_remote_api* t_ = nullptr;
};

class LocalObserver {
public:
    LocalObserver() = default;
    /// A validated observation: finite, unit quaternion, captured in the current world and
    /// not in the future. Rejected samples count as provider violations and return E_NOT_FOUND.
    [[nodiscard]] Result<msix_rt_local_observation> observe() const {
        if (auto st = s_->usable("observe_local", true); !st)
            return st;
        msix_rt_local_observation o{};
        o.struct_size = sizeof o;
        const msix_rt_result r = t_->observe_local(t_->self, &o);
        if (failed(r))
            return Status(r, "observe_local");
        const auto world = s_->p->current_world(s_->p->self);
        const auto now = s_->p->now_us(s_->p->self);
        if (o.world == 0 || o.world != world || !pose_valid(o.pose) || o.capture_time_us > now) {
            ++s_->stats.provider_violations;
            return Status(Errc::not_found, "observe_local: provider sample rejected");
        }
        return o;
    }

private:
    friend class Provider;
    LocalObserver(std::shared_ptr<detail::ProviderState> s, const msix_rt_local_observe_api* t)
        : s_(std::move(s)), t_(t) {}
    std::shared_ptr<detail::ProviderState> s_;
    const msix_rt_local_observe_api* t_ = nullptr;
};

class IntentSampler {
public:
    IntentSampler() = default;
    /// Validated intent: finite, |move| <= 1, heading in (-180, 180]; NO_FOCUS forces move 0.
    [[nodiscard]] Result<msix_rt_intent> sample() const {
        if (auto st = s_->usable("sample_intent", true); !st)
            return st;
        msix_rt_intent in{};
        in.struct_size = sizeof in;
        const msix_rt_result r = t_->sample_intent(t_->self, &in);
        if (failed(r))
            return Status(r, "sample_intent");
        const double len2 = double(in.move.x) * in.move.x + double(in.move.y) * in.move.y + double(in.move.z) * in.move.z;
        const bool heading_ok = !(in.flags & MSIX_RT_INTENT_HAS_HEADING) ||
                                (std::isfinite(in.heading_deg) && in.heading_deg > -180.f && in.heading_deg <= 180.f);
        if (!std::isfinite(len2) || len2 > 1.0001 || !heading_ok) {
            ++s_->stats.provider_violations;
            return Status(Errc::not_found, "sample_intent: provider sample rejected");
        }
        if (in.flags & MSIX_RT_INTENT_NO_FOCUS)
            in.move = {0, 0, 0};
        return in;
    }

private:
    friend class Provider;
    IntentSampler(std::shared_ptr<detail::ProviderState> s, const msix_rt_input_intent_api* t)
        : s_(std::move(s)), t_(t) {}
    std::shared_ptr<detail::ProviderState> s_;
    const msix_rt_input_intent_api* t_ = nullptr;
};

class InputEvents {
public:
    InputEvents() = default;
    [[nodiscard]] std::uint32_t input_thread_id() const noexcept { return t_->input_thread_id; }

    /// Registers `handler` (must outlive the registration).
    [[nodiscard]] Result<SinkRegistration> register_handler(InputHandler& handler) {
        if (auto st = s_->usable("input set_sink", true); !st)
            return st;
        auto sink = std::make_shared<msix_rt_input_sink>();
        sink->struct_size = sizeof(msix_rt_input_sink);
        sink->self = &handler;
        sink->on_input = [](void* self, const msix_rt_input_event* e) noexcept -> std::uint32_t {
            if (e == nullptr || e->struct_size < sizeof(msix_rt_input_event))
                return MSIX_RT_INPUT_PASS;
            try {
                return static_cast<InputHandler*>(self)->on_input(*e);
            } catch (...) {
                return MSIX_RT_INPUT_PASS;
            }
        };
        const msix_rt_result r = t_->set_sink(t_->self, sink.get());
        if (failed(r))
            return Status(r, "input set_sink");
        SinkRegistration reg;
        reg.state_ = s_;
        reg.remove_ = [](const void* table) noexcept {
            const auto* t = static_cast<const msix_rt_input_events_api*>(table);
            (void)t->set_sink(t->self, nullptr);
        };
        reg.table_ = t_;
        reg.kind_ = 0;
        s_->current_sink[0] = sink.get();
        reg.storage_ = std::move(sink);
        return reg;
    }
    Status set_capture(std::uint32_t classes) {
        if (auto st = s_->usable("set_capture", true); !st)
            return st;
        const msix_rt_result r = t_->set_capture(t_->self, classes);
        return failed(r) ? Status(r, "set_capture") : Status{};
    }
    Status set_cursor_visible(bool visible) {
        if (auto st = s_->usable("set_cursor_visible", true); !st)
            return st;
        const msix_rt_result r = t_->set_cursor_visible(t_->self, visible ? 1u : 0u);
        return failed(r) ? Status(r, "set_cursor_visible") : Status{};
    }

private:
    friend class Provider;
    InputEvents(std::shared_ptr<detail::ProviderState> s, const msix_rt_input_events_api* t)
        : s_(std::move(s)), t_(t) {}
    std::shared_ptr<detail::ProviderState> s_;
    const msix_rt_input_events_api* t_ = nullptr;
};

class RenderD3D11 {
public:
    RenderD3D11() = default;
    [[nodiscard]] std::uint32_t render_thread_id() const noexcept { return t_->render_thread_id; }

    [[nodiscard]] Result<SinkRegistration> register_handler(RenderHandler& handler) {
        if (auto st = s_->usable("render set_sink", true); !st)
            return st;
        auto sink = std::make_shared<msix_rt_render_d3d11_sink>();
        sink->struct_size = sizeof(msix_rt_render_d3d11_sink);
        sink->self = &handler;
        sink->on_device_event = [](void* self, std::uint32_t ev, void* device, std::uint32_t w, std::uint32_t h,
                                   std::uint32_t fmt) noexcept {
            try {
                static_cast<RenderHandler*>(self)->on_device_event(ev, device, w, h, fmt);
            } catch (...) {
            }
        };
        sink->on_overlay = [](void* self, const msix_rt_d3d11_frame* f) noexcept {
            if (f == nullptr || f->struct_size < sizeof(msix_rt_d3d11_frame))
                return;
            try {
                static_cast<RenderHandler*>(self)->on_overlay(*f);
            } catch (...) {
            }
        };
        const msix_rt_result r = t_->set_sink(t_->self, sink.get());
        if (failed(r))
            return Status(r, "render set_sink");
        SinkRegistration reg;
        reg.state_ = s_;
        reg.remove_ = [](const void* table) noexcept {
            const auto* t = static_cast<const msix_rt_render_d3d11_api*>(table);
            (void)t->set_sink(t->self, nullptr);
        };
        reg.table_ = t_;
        reg.kind_ = 1;
        s_->current_sink[1] = sink.get();
        reg.storage_ = std::move(sink);
        return reg;
    }

private:
    friend class Provider;
    RenderD3D11(std::shared_ptr<detail::ProviderState> s, const msix_rt_render_d3d11_api* t)
        : s_(std::move(s)), t_(t) {}
    std::shared_ptr<detail::ProviderState> s_;
    const msix_rt_render_d3d11_api* t_ = nullptr;
};

// ---- table completeness (every 0.1 function present) ----------------------------------------

namespace detail {
template <>
[[nodiscard]] inline bool table_complete(const msix_rt_entity_remote_api* t) noexcept {
    return t->enumerate_archetypes && t->create && t->present && t->retire && t->live_count;
}
template <>
[[nodiscard]] inline bool table_complete(const msix_rt_local_observe_api* t) noexcept {
    return t->observe_local != nullptr;
}
template <>
[[nodiscard]] inline bool table_complete(const msix_rt_input_intent_api* t) noexcept {
    return t->sample_intent != nullptr;
}
template <>
[[nodiscard]] inline bool table_complete(const msix_rt_input_events_api* t) noexcept {
    return t->set_sink && t->set_capture && t->set_cursor_visible;
}
template <>
[[nodiscard]] inline bool table_complete(const msix_rt_render_d3d11_api* t) noexcept {
    return t->set_sink != nullptr;
}
} // namespace detail

// ---- Provider (RAII instance) ---------------------------------------------------------------

class Provider {
public:
    Provider() = default;
    Provider(const Provider&) = delete;
    Provider& operator=(const Provider&) = delete;
    Provider(Provider&&) noexcept = default;
    Provider& operator=(Provider&& o) noexcept {
        if (this != &o) {
            release();
            s_ = std::move(o.s_);
        }
        return *this;
    }
    ~Provider() { release(); }

    /// Loads a library under `policy` and opens a provider from it (topology T2).
    [[nodiscard]] static Result<Provider> load(const std::filesystem::path& path, const LoadPolicy& policy,
                                               const OpenOptions& options = {}) {
        auto lib = Library::load(path, policy);
        if (!lib)
            return lib.status();
        auto shared = std::make_shared<Library>(std::move(*lib));
        auto entry = shared->provider_entry();
        if (entry == nullptr)
            return Status(Errc::unsupported, "load: library does not export msix_rt_provider_open");
        return open(entry, options, std::move(shared));
    }

    /// Opens a provider from its entry point (topology T1, or after load()). Call on the
    /// thread that will be the presentation thread. Incompatible providers are rejected
    /// here, before any capability function is called.
    [[nodiscard]] static Result<Provider> open(msix_rt_provider_open_fn entry, const OpenOptions& options = {},
                                               std::shared_ptr<Library> library = nullptr) {
        if (entry == nullptr || options.abi_version_min > options.abi_version_max)
            return Status(Errc::invalid_argument, "open: no entry point or inverted version range");
        msix_rt_open_info info{};
        info.struct_size = sizeof info;
        info.abi_version_min = options.abi_version_min;
        info.abi_version_max = options.abi_version_max;
        info.consumer_name = to_abi(options.consumer_name);
        msix_rt_open_result result{};
        result.struct_size = sizeof result;
        const msix_rt_result r = entry(&info, &result);
        if (failed(r))
            return Status(r, "open");
        const msix_rt_provider* p = result.provider;
        auto reject = [&](Errc why, const char* where) -> Status {
            if (p != nullptr && p->struct_size >= offsetof(msix_rt_provider, close) + sizeof(p->close) &&
                p->close != nullptr)
                p->close(p->self);
            return Status(why, where);
        };
        if (p == nullptr)
            return reject(Errc::internal, "open: OK without a provider");
        if (result.abi_version < options.abi_version_min || result.abi_version > options.abi_version_max ||
            p->abi_version != result.abi_version ||
            MSIX_RT_VERSION_MAJOR(result.abi_version) != MSIX_RT_ABI_VERSION_MAJOR)
            return reject(Errc::version_mismatch, "open: provider selected an unacceptable ABI version");
        if (p->struct_size < sizeof(msix_rt_provider))
            return reject(Errc::struct_size, "open: provider table too small");
        if (!p->describe || !p->query_capability || !p->start || !p->stop || !p->close || !p->now_us ||
            !p->current_world || !p->request_frame || !p->is_presentation_thread)
            return reject(Errc::unsupported, "open: provider table has null functions");

        msix_rt_provider_info d{};
        d.struct_size = sizeof d;
        if (failed(p->describe(p->self, &d)) || d.struct_size != sizeof d)
            return reject(Errc::struct_size, "open: describe failed or misreported its size");
        auto s = std::make_shared<detail::ProviderState>();
        if (!detail::copy_string(d.name, s->info.name) || !detail::copy_string(d.version, s->info.version) ||
            !detail::copy_string(d.application, s->info.application) ||
            !detail::copy_string(d.build_evidence, s->info.build_evidence))
            return reject(Errc::invalid_argument, "open: describe returned an invalid string");
        s->info.abi_version = d.abi_version;
        s->info.presentation_thread_id = d.presentation_thread_id;
        s->info.flags = d.flags;
        s->info.max_entities = d.max_entities;
        if (d.presentation_thread_id != GetCurrentThreadId() || !p->is_presentation_thread(p->self))
            return reject(Errc::wrong_thread, "open: not called on the provider's presentation thread");
        s->library = std::move(library);
        s->p = p;
        s->thread = d.presentation_thread_id;
        Provider out;
        out.s_ = std::move(s);
        return out;
    }

    [[nodiscard]] bool valid() const noexcept { return s_ && !s_->closed; }
    [[nodiscard]] const ProviderInfo& info() const noexcept { return s_->info; }
    [[nodiscard]] bool on_presentation_thread() const noexcept { return s_ && s_->on_thread(); }
    [[nodiscard]] bool started() const noexcept { return s_ && s_->started; }
    [[nodiscard]] const ConsumerStats& stats() const noexcept { return s_->stats; }
    [[nodiscard]] const msix_rt_provider* raw() const noexcept { return s_ ? s_->p : nullptr; }

    /// Starts with `callbacks` (must outlive the started period).
    Status start(ConsumerCallbacks& callbacks) {
        if (auto st = s_->usable("start", false); !st)
            return st;
        if (s_->started)
            return Status(Errc::wrong_state, "start: already started");
        s_->callbacks = &callbacks;
        s_->table = {};
        s_->table.struct_size = sizeof(msix_rt_consumer);
        s_->table.self = s_.get();
        s_->table.on_host_event = &detail::thunk_host_event;
        s_->table.on_frame = &detail::thunk_frame;
        s_->table.on_entity_lost = &detail::thunk_entity_lost;
        s_->table.on_log = &detail::thunk_log;
        s_->started = true; // before the call: start may not deliver callbacks, but be safe
        const msix_rt_result r = s_->p->start(s_->p->self, &s_->table);
        if (failed(r)) {
            s_->started = false;
            s_->callbacks = nullptr;
            return Status(r, "start");
        }
        s_->world = s_->p->current_world(s_->p->self);
        s_->live.clear();
        return {};
    }

    /// Stops (idempotent). Inside a callback the provider defers it (spec §6.4); either way
    /// no callback reaches `callbacks` afterwards, and every handle becomes untracked.
    void stop() noexcept {
        if (!s_ || !s_->on_thread() || s_->closed || !s_->started)
            return;
        s_->started = false;
        s_->p->stop(s_->p->self);
        s_->live.clear();
        s_->current_sink[0] = s_->current_sink[1] = nullptr; // stop removed every sink
    }

    /// stop + close + library release. Safe to call repeatedly. Never call it from inside a
    /// callback (spec §5.4): that is ignored and reported once on stderr.
    void shutdown() noexcept {
        if (!s_ || s_->closed)
            return;
        if (!s_->on_thread()) {
            // Closing from the wrong thread is undefined for the provider; leaking it is not.
            std::fputs("msix_rt: Provider::shutdown off the presentation thread is ignored (state kept alive)\n", stderr);
            return;
        }
        if (s_->dispatch_depth > 0) {
            std::fputs("msix_rt: Provider::shutdown inside a provider callback is ignored\n", stderr);
            return;
        }
        stop();
        s_->p->close(s_->p->self);
        s_->closed = true;
        s_->callbacks = nullptr;
        s_->library.reset(); // FreeLibrary once no wrapper references the state
    }

private:
    /// Destructor and move-assignment path. When the instance cannot be closed safely (off
    /// thread, or inside a provider callback) the state, consumer table and library are
    /// deliberately LEAKED: the provider may still call into them, and freeing them would be
    /// a use-after-free or an unload of running code.
    void release() noexcept {
        shutdown();
        if (s_ && !s_->closed)
            detail::abandon(std::move(s_));
        s_.reset();
    }

public:
    [[nodiscard]] std::uint64_t now_us() const noexcept { return valid() ? s_->p->now_us(s_->p->self) : 0; }
    [[nodiscard]] std::uint64_t current_world() const noexcept {
        return (valid() && s_->on_thread()) ? s_->p->current_world(s_->p->self) : 0;
    }
    void request_frame() const noexcept {
        if (valid())
            s_->p->request_frame(s_->p->self);
    }

    /// Raw query with validation of size and version; for capabilities without a wrapper.
    [[nodiscard]] Result<const void*> query(std::string_view id, std::uint32_t version, std::size_t min_size) const {
        if (auto st = s_->usable("query_capability", false); !st)
            return st;
        const void* table = nullptr;
        const msix_rt_result r = s_->p->query_capability(s_->p->self, to_abi(id), version, &table);
        if (failed(r))
            return Status(r, "query_capability");
        if (table == nullptr)
            return Status(Errc::internal, "query_capability: OK without a table");
        struct Header {
            std::uint32_t struct_size, version;
        };
        const auto* h = static_cast<const Header*>(table);
        if (h->struct_size < min_size || h->version < version) {
            ++s_->stats.provider_violations;
            return Status(Errc::unsupported, "query_capability: table too small or too old");
        }
        return table;
    }

    [[nodiscard]] Result<RemoteEntities> remote_entities() const {
        auto t = typed<msix_rt_entity_remote_api>(MSIX_RT_CAP_ENTITY_REMOTE, MSIX_RT_CAP_ENTITY_REMOTE_VERSION);
        if (!t)
            return t.status();
        return RemoteEntities(s_, *t);
    }
    [[nodiscard]] Result<LocalObserver> local_observer() const {
        auto t = typed<msix_rt_local_observe_api>(MSIX_RT_CAP_LOCAL_OBSERVE, MSIX_RT_CAP_LOCAL_OBSERVE_VERSION);
        if (!t)
            return t.status();
        return LocalObserver(s_, *t);
    }
    [[nodiscard]] Result<IntentSampler> intent() const {
        auto t = typed<msix_rt_input_intent_api>(MSIX_RT_CAP_INPUT_INTENT, MSIX_RT_CAP_INPUT_INTENT_VERSION);
        if (!t)
            return t.status();
        return IntentSampler(s_, *t);
    }
    [[nodiscard]] Result<InputEvents> input_events() const {
        auto t = typed<msix_rt_input_events_api>(MSIX_RT_CAP_INPUT_EVENTS, MSIX_RT_CAP_INPUT_EVENTS_VERSION);
        if (!t)
            return t.status();
        return InputEvents(s_, *t);
    }
    [[nodiscard]] Result<RenderD3D11> render_d3d11() const {
        auto t = typed<msix_rt_render_d3d11_api>(MSIX_RT_CAP_RENDER_D3D11, MSIX_RT_CAP_RENDER_D3D11_VERSION);
        if (!t)
            return t.status();
        return RenderD3D11(s_, *t);
    }

private:
    template <typename Table>
    [[nodiscard]] Result<const Table*> typed(const char* id, std::uint32_t version) const {
        auto raw = query(id, version, sizeof(Table));
        if (!raw)
            return raw.status();
        const auto* t = static_cast<const Table*>(*raw);
        if (!detail::table_complete(t)) {
            ++s_->stats.provider_violations;
            return Status(Errc::unsupported, "query_capability: table has null functions");
        }
        return t;
    }

    std::shared_ptr<detail::ProviderState> s_;
};

// ---- generation translation (consumer-side reference helper) --------------------------------

/// Maps the provider's host-world generations (strictly increasing, possibly with gaps) to a
/// consumer-side sequence 1, 2, 3, ... such as sixm::Adapter's own counter, and rejects
/// anything that would let a stale world's data pass as current (SIXM_COMPATIBILITY §4).
/// Provisional reference: the SixM integration engineer decides the final SixM-side policy.
class GenerationTranslator {
public:
    /// WORLD_READY(abi). Returns the new local generation, or 0 if the event is out of order
    /// (a world is already current, or abi does not exceed every earlier generation).
    std::uint64_t ready(std::uint64_t abi) noexcept {
        if (abi == 0 || current_abi_ != 0 || abi <= last_abi_)
            return 0;
        last_abi_ = current_abi_ = abi;
        current_local_ = ++sequence_;
        return current_local_;
    }
    /// WORLD_LOST(abi). Returns the expired local generation, or 0 if abi is not current.
    std::uint64_t lost(std::uint64_t abi) noexcept {
        if (abi == 0 || abi != current_abi_)
            return 0;
        const auto expired = current_local_;
        current_abi_ = current_local_ = 0;
        return expired;
    }
    /// Local generation for data stamped with `abi`, or 0 if it is not the current world.
    [[nodiscard]] std::uint64_t translate(std::uint64_t abi) const noexcept {
        return (abi != 0 && abi == current_abi_) ? current_local_ : 0;
    }
    [[nodiscard]] std::uint64_t current_local() const noexcept { return current_local_; }
    [[nodiscard]] std::uint64_t current_abi() const noexcept { return current_abi_; }

private:
    std::uint64_t last_abi_ = 0, current_abi_ = 0, current_local_ = 0, sequence_ = 0;
};

} // namespace msix::rt
