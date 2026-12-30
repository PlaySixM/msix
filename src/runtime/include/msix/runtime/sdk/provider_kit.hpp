// MSix runtime SDK: provider development kit (header-only, C++20, Windows x64).
//
// An application with a supported extension interface implements a few backend interfaces
// (spawn/move/despawn its own objects, observe its local participant, sample intent). The
// kit implements every ABI 0.1 table on top of them and enforces the specification:
//
//   thread affinity [§5.1-5.2]          struct sizes and strides [§4.2]
//   generation-scoped, never-reused handles in one slot space [§7.2, §7.3]
//   world lost/ready ordering, handles invalidated before LOST [§6.3]
//   no callback from inside a consumer call (events queue until the next dispatch) [§5.4]
//   forbidden calls inside on_host_event / on_entity_lost return E_WRONG_STATE [§5.4]
//   deferred stop completing before the outermost dispatch returns [§6.4]
//   stop releases entities, capture, cursor, every sink (render gets DEVICE_DETACHED) [§6.4]
//   set_sink fences, no lock held while calling the consumer [§5.5]
//   bounded, coalescing input queue with dropped_before [§5.6]
//   exception firewall on every ABI function [§9]
//
// The application drives the host side: host_world_ready/lost, host_frame,
// host_entity_destroyed, render_overlay/render_device_event (render thread),
// post_input/pump_input (input thread). See docs/runtime/PROVIDER_SDK_GUIDE.md.
#pragma once

#include "msix/runtime/msix_rt_abi.h"
#include "msix/runtime/msix_rt_abi_testing.h"
#include "msix/runtime/sdk/errors.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace msix::rt::pk {

[[nodiscard]] inline std::uint64_t qpc_now_us() noexcept {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    const auto q = static_cast<std::uint64_t>(c.QuadPart), hz = static_cast<std::uint64_t>(f.QuadPart);
    return (q / hz) * 1000000u + (q % hz) * 1000000u / hz;
}

// ---- configuration and backends -------------------------------------------------------------

struct ProviderConfig {
    std::string name = "example.provider";     ///< reverse-domain provider id
    std::string version = "0.0.0";
    std::string application = "example application";
    std::string build_evidence;                ///< build id or hash for evidence records
    std::uint32_t max_entities = 256;          ///< consumer-created entities alive at once
    std::uint32_t flags = 0;                   ///< MSIX_RT_PROVIDER_*
    std::uint32_t input_queue_capacity = 256;  ///< bounded input queue (spec §5.6)
    /// Expose msix.test.control. Honoured ONLY when the provider is compiled with
    /// MSIX_RT_ENABLE_TEST_CONTROL defined (test builds); otherwise ignored, so a runtime flag
    /// can never enable it in a release build.
    bool enable_test_control = false;
    /// Positions beyond this distance from the origin (any axis, metres) are invalid input.
    double world_bound_m = 1.0e7;
    /// Longest wait in set_sink(NULL)/stop for the render thread to deliver DEVICE_DETACHED.
    std::uint32_t render_detach_timeout_ms = 2000;
};

/// Remote entities: kinematic, non-simulated application objects (spec §7.3).
class EntityBackend {
public:
    virtual ~EntityBackend() = default;
    /// Archetype ids this application can present (e.g. "sixm.marker"). Read once at start.
    [[nodiscard]] virtual std::vector<std::string> archetypes() const = 0;
    /// Spawns an object with AI, physics authority and persistence disabled. Returns an
    /// application reference (any non-zero value unique among live objects).
    [[nodiscard]] virtual Result<std::uint64_t> spawn(std::string_view archetype, const msix_rt_pose& pose,
                                                      std::uint64_t asset) = 0;
    /// Applies a presented state (canonical frame; convert to application units here).
    virtual void move(std::uint64_t app_ref, const msix_rt_entity_state& state) = 0;
    /// Destroys an object the consumer retired, or that stop/world loss releases.
    virtual void despawn(std::uint64_t app_ref) noexcept = 0;
};

struct ObservationSample {
    std::uint64_t capture_time_us = 0; ///< provider clock (qpc_now_us)
    msix_rt_pose pose{};               ///< canonical frame
    std::optional<msix_rt_vec3f> velocity;
};

class ObservationBackend {
public:
    virtual ~ObservationBackend() = default;
    /// The local participant's pose; E_NOT_FOUND if there is none right now.
    [[nodiscard]] virtual Result<ObservationSample> observe() = 0;
};

struct IntentSample {
    msix_rt_vec3f move{};               ///< canonical frame, length <= 1
    std::optional<float> heading_deg;   ///< clockwise from +Y, (-180, 180]
    bool focused = true;                ///< false: the kit reports NO_FOCUS and zero move
};

class IntentBackend {
public:
    virtual ~IntentBackend() = default;
    [[nodiscard]] virtual IntentSample sample() = 0;
};

/// Optional: lets msix.test.control drive rendering (render_frames, simulate_device_loss).
class RenderTestBackend {
public:
    virtual ~RenderTestBackend() = default;
    virtual Status render_frames(std::uint32_t n) = 0;
    virtual Status simulate_device_loss() = 0;
};

// ---- sink slot: registration with a fence, no lock held across the call --------------------

template <typename Sink>
class SinkSlot {
public:
    /// [presentation] Replaces the sink and waits until no call into the old one is running.
    /// Returns the old sink.
    const Sink* replace(const Sink* next) {
        std::unique_lock lock(m_);
        const Sink* old = current_;
        current_ = next;
        cv_.wait(lock, [&] { return inflight_ == 0; });
        return old;
    }
    /// Calls f(sink) if a sink is registered; returns false if none.
    template <typename F>
    bool with(F&& f) {
        const Sink* s;
        {
            std::lock_guard lock(m_);
            s = current_;
            if (s == nullptr)
                return false;
            ++inflight_;
        }
        f(s);
        {
            std::lock_guard lock(m_);
            --inflight_;
        }
        cv_.notify_all();
        return true;
    }
    [[nodiscard]] bool registered() const {
        std::lock_guard lock(m_);
        return current_ != nullptr;
    }

private:
    mutable std::mutex m_;
    std::condition_variable cv_;
    const Sink* current_ = nullptr;
    int inflight_ = 0;
};

class Provider;

namespace detail {
inline std::function<std::unique_ptr<Provider>()>& factory() {
    static std::function<std::unique_ptr<Provider>()> f;
    return f;
}
inline std::unique_ptr<Provider>& instance_slot() {
    static std::unique_ptr<Provider> p;
    return p;
}
template <typename F>
inline msix_rt_result firewall(F&& f) noexcept {
    try {
        return f();
    } catch (const std::bad_alloc&) {
        return MSIX_RT_E_OUT_OF_MEMORY;
    } catch (...) {
        return MSIX_RT_E_INTERNAL;
    }
}
inline bool finite_pose(const msix_rt_pose& p) noexcept {
    const auto& o = p.orientation;
    return std::isfinite(p.position.x) && std::isfinite(p.position.y) && std::isfinite(p.position.z) &&
           std::isfinite(o.x) && std::isfinite(o.y) && std::isfinite(o.z) && std::isfinite(o.w);
}
inline bool sv_eq(msix_rt_string_view a, std::string_view b) noexcept {
    return a.size == b.size() && (b.empty() || (a.data != nullptr && std::memcmp(a.data, b.data(), b.size()) == 0));
}
} // namespace detail

/// The provider factory used by the exported entry point. Set it before the consumer opens
/// the provider (e.g. in the application's plugin initialisation).
inline void set_factory(std::function<std::unique_ptr<Provider>()> f) { detail::factory() = std::move(f); }

/// The live provider instance of this module, or nullptr (opened by the consumer, not closed).
[[nodiscard]] inline Provider* instance() noexcept { return detail::instance_slot().get(); }

// ---- the provider -------------------------------------------------------------------------

class Provider {
public:
    explicit Provider(ProviderConfig config) : cfg_(std::move(config)) {}
    virtual ~Provider() = default;
    Provider(const Provider&) = delete;
    Provider& operator=(const Provider&) = delete;

    // -- setup: call in the factory, before the provider is returned --
    void set_entity_backend(EntityBackend* b) noexcept { entities_backend_ = b; }
    void set_observation_backend(ObservationBackend* b) noexcept { observe_backend_ = b; }
    void set_intent_backend(IntentBackend* b) noexcept { intent_backend_ = b; }
    void set_render_test_backend(RenderTestBackend* b) noexcept { render_test_backend_ = b; }
    /// Offers msix.input.events; on_input runs on `input_thread_id` (0 = presentation thread).
    void enable_input(std::uint32_t input_thread_id = 0) noexcept {
        input_enabled_ = true;
        input_thread_ = input_thread_id;
    }
    /// Offers msix.render.d3d11; sink calls run on `render_thread_id` (0 = presentation thread).
    void enable_render(std::uint32_t render_thread_id = 0) noexcept {
        render_enabled_ = true;
        render_thread_ = render_thread_id;
    }
    /// Registers an additional (e.g. vendor or provisional) capability table, valid until close.
    void add_capability(std::string id, std::uint32_t version, const void* table) {
        extra_caps_.push_back({std::move(id), version, table});
    }

    // -- host side: presentation thread --
    /// A new world is ready for entity creation (spec §6.3). No-op if one is already current.
    void host_world_ready() {
        if (!on_thread() || world_ != 0)
            return;
        world_ = ++last_world_;
        enqueue_host_event(MSIX_RT_EVENT_WORLD_READY, world_);
        flush();
    }
    /// The current world is going away: releases every consumer entity while the context is
    /// valid, invalidates the handles, then sends WORLD_LOST (spec §6.3).
    void host_world_lost() {
        if (!on_thread() || world_ == 0)
            return;
        release_all_entities();
        const auto expired = world_;
        world_ = 0;
        enqueue_host_event(MSIX_RT_EVENT_WORLD_LOST, expired);
        flush();
    }
    /// The host destroyed an object on its own (or materialisation failed): the handle becomes
    /// stale and the consumer receives on_entity_lost. The kit does not call despawn.
    void host_entity_destroyed(std::uint64_t app_ref, msix_rt_result reason) {
        if (!on_thread())
            return;
        auto it = by_ref_.find(app_ref);
        if (it == by_ref_.end())
            return;
        const Entity& gone = entities_.at(it->second);
        const msix_rt_entity_handle h{gone.world, it->second};
        if (gone.pending)
            --pending_;
        entities_.erase(it->second);
        by_ref_.erase(it);
        queue_.push_back(Event{Event::entity_lost, 0, 0, {}, h, reason});
        flush();
    }
    /// Pause, resume, focus, exit or capability-lost notifications.
    void host_event(std::uint32_t type, std::string_view capability = {}) {
        if (!on_thread())
            return;
        if (type == MSIX_RT_EVENT_PAUSED)
            paused_ = true;
        else if (type == MSIX_RT_EVENT_RESUMED)
            paused_ = false;
        Event e{Event::host_event, type, world_, std::string(capability), {}, 0};
        queue_.push_back(std::move(e));
        flush();
    }
    /// A capability stopped working: its functions return E_WRONG_STATE from now on and the
    /// consumer receives CAPABILITY_LOST with its id (spec §3.4).
    void host_capability_lost(std::string_view id) {
        if (!on_thread() || capability_lost(id))
            return;
        lost_caps_.emplace_back(id);
        host_event(MSIX_RT_EVENT_CAPABILITY_LOST, id);
    }
    [[nodiscard]] bool capability_lost(std::string_view id) const {
        return std::find(lost_caps_.begin(), lost_caps_.end(), id) != lost_caps_.end();
    }
    /// Host-initiated teardown without the consumer (spec §6.4): performs the effects of stop
    /// (entities, capture, sinks with DETACHED, fences); nothing is delivered afterwards.
    void host_force_stop() {
        if (!on_thread() || !started_)
            return;
        if (dispatch_depth_ > 0)
            stop_pending_ = true;
        else
            do_stop();
    }
    /// True inside a host-event, entity-lost or sink callback: [presentation] world-acting
    /// calls and set_sink must be refused there (spec §5.4).
    [[nodiscard]] bool in_restricted_callback() const noexcept { return in_host_event_ || sink_depth_ > 0; }
    /// One host frame at the stable sync point: queued events, then on_frame.
    void host_frame(std::uint64_t delta_us) {
        if (!on_thread() || consumer_depth_ > 0 || dispatch_depth_ > 0)
            return;
        flush();
        if (!started_)
            return;
        const bool requested = frame_requested_.exchange(false);
        msix_rt_frame_info f{};
        f.struct_size = sizeof f;
        f.flags = (paused_ ? MSIX_RT_FRAME_PAUSED : 0u) | (requested ? MSIX_RT_FRAME_REQUESTED : 0u);
        f.frame_index = ++frame_index_;
        f.now_us = qpc_now_us();
        f.world = world_;
        f.delta_us = delta_us;
        dispatch(false, [&] { consumer_->on_frame(consumer_->self, &f); });
    }
    /// True once after request_frame was called (for hosts that pause their loop).
    [[nodiscard]] bool consume_frame_request() noexcept { return frame_requested_.exchange(false); }
    /// Marks a pending creation as materialised; the last presented state is applied.
    void host_materialized(std::uint64_t app_ref) {
        if (!on_thread())
            return;
        auto it = by_ref_.find(app_ref);
        if (it == by_ref_.end())
            return;
        auto& e = entities_.at(it->second);
        if (!e.pending)
            return;
        e.pending = false;
        --pending_;
        if (e.has_state)
            entities_backend_->move(e.app_ref, e.last);
    }
    /// Sends a log line to the consumer [any thread]. Dropped when not started, and dropped on
    /// the presentation thread while a consumer call runs (no nested callbacks; spec §5.6
    /// allows dropping log lines).
    void log(std::uint32_t level, std::string_view message) {
        if (on_thread() && consumer_depth_ > 0)
            return;
        log_slot_.with([&](const msix_rt_consumer* c) {
            if (c->on_log)
                c->on_log(c->self, level, {message.data(), message.size()});
        });
    }

    // -- host side: render thread --
    void render_device_event(std::uint32_t event, void* device, std::uint32_t w, std::uint32_t h, std::uint32_t fmt) {
        {
            std::lock_guard lock(render_m_);
            if (event == MSIX_RT_DEVICE_LOST)
                device_ = nullptr;
            else if (event == MSIX_RT_DEVICE_CREATED)
                device_ = device;
            width_ = w;
            height_ = h;
            format_ = fmt;
        }
        service_render();
        sink_dispatch([&] {
            render_slot_.with([&](const msix_rt_render_d3d11_sink* s) {
                count_delivery();
                s->on_device_event(s->self, event, event == MSIX_RT_DEVICE_LOST ? nullptr : device, w, h, fmt);
                // CREATED delivered: this sink has its device; LOST: it needs a new CREATED.
                created_for_.store(event == MSIX_RT_DEVICE_LOST ? nullptr : s);
            });
        });
    }
    /// Overlay pass after the scene, before present.
    void render_overlay(const msix_rt_d3d11_frame& frame) {
        {
            // A provider opened after the device was created learns about it from frames.
            std::lock_guard lock(render_m_);
            if (device_ == nullptr && frame.device != nullptr) {
                device_ = frame.device;
                width_ = frame.width;
                height_ = frame.height;
                format_ = frame.dxgi_format;
            }
        }
        service_render();
        sink_dispatch([&] {
            render_slot_.with([&](const msix_rt_render_d3d11_sink* s) {
                // A sink that has not seen CREATED for this device gets it before its first overlay
                // (tracked per sink, so a sink published concurrently cannot miss it).
                if (created_for_.load() != s) {
                    count_delivery();
                    s->on_device_event(s->self, MSIX_RT_DEVICE_CREATED, frame.device, frame.width, frame.height,
                                       frame.dxgi_format);
                    created_for_.store(s);
                }
                count_delivery();
                s->on_overlay(s->self, &frame);
            });
        });
    }
    /// Delivers a pending DEVICE_DETACHED. Call each render-thread iteration, also when not
    /// rendering a frame, so set_sink on the presentation thread never waits long.
    void service_render() {
        const msix_rt_render_d3d11_sink* detach = nullptr;
        void* dev = nullptr;
        std::uint32_t w = 0, h = 0, fmt = 0;
        {
            std::lock_guard lock(render_m_);
            detach = std::exchange(pending_detach_, nullptr);
            dev = device_;
            w = width_;
            h = height_;
            fmt = format_;
        }
        if (detach != nullptr) {
            count_delivery_forced(); // DETACHED is the expected last call, also during stop
            detach->on_device_event(detach->self, MSIX_RT_DEVICE_DETACHED, dev, w, h, fmt);
            {
                std::lock_guard lock(render_m_);
                detach_done_ = true;
            }
            render_cv_.notify_all();
        }
    }
    /// Tell the kit whether the render thread is running. While it is not, DETACHED is
    /// delivered on the presentation thread (COM Release is free-threaded).
    void set_render_thread_running(bool running) {
        std::lock_guard lock(render_m_);
        render_running_ = running;
    }

    // -- host side: input --
    /// [any thread] Queues an OS input event (bounded; mouse moves coalesce; oldest dropped).
    void post_input(const msix_rt_input_event& ev) {
        std::lock_guard lock(input_m_);
        QueuedInput q{ev, ev.kind == MSIX_RT_INPUT_TEXT ? std::string(kit_view(ev.text)) : std::string{}};
        if (ev.kind == MSIX_RT_INPUT_MOUSE_MOVE && !input_queue_.empty() &&
            input_queue_.back().ev.kind == MSIX_RT_INPUT_MOUSE_MOVE) {
            input_queue_.back() = std::move(q);
            return;
        }
        if (input_queue_.size() >= std::max<std::uint32_t>(1, cfg_.input_queue_capacity)) {
            input_queue_.pop_front();
            ++input_dropped_pending_;
            ++input_dropped_total_;
        }
        input_queue_.push_back(std::move(q));
    }
    /// [input thread] Delivers queued input; returns the disposition of the last event.
    std::uint32_t pump_input() {
        std::uint32_t last = MSIX_RT_INPUT_PASS;
        for (;;) {
            QueuedInput q;
            std::uint64_t dropped;
            {
                std::lock_guard lock(input_m_);
                if (input_queue_.empty())
                    return last;
                q = std::move(input_queue_.front());
                input_queue_.pop_front();
                dropped = std::exchange(input_dropped_pending_, 0);
            }
            q.ev.struct_size = sizeof(msix_rt_input_event);
            q.ev.dropped_before = dropped;
            if (q.ev.kind == MSIX_RT_INPUT_TEXT)
                q.ev.text = {q.text.data(), q.text.size()};
            last = MSIX_RT_INPUT_PASS;
            sink_dispatch([&] {
                input_slot_.with([&](const msix_rt_input_sink* s) {
                    count_delivery();
                    last = s->on_input(s->self, &q.ev);
                });
            });
        }
    }
    /// Input classes the consumer captured (MSIX_RT_CAPTURE_*): withhold them from gameplay.
    [[nodiscard]] std::uint32_t captured() const noexcept { return capture_.load(); }
    [[nodiscard]] bool cursor_visible() const noexcept { return cursor_.load(); }

    // -- state --
    [[nodiscard]] std::uint64_t world() const noexcept { return world_; }
    [[nodiscard]] bool started() const noexcept { return started_; }
    [[nodiscard]] std::uint32_t presentation_thread() const noexcept { return thread_; }
    [[nodiscard]] bool on_thread() const noexcept { return GetCurrentThreadId() == thread_; }
    /// Valid input pose: finite, inside world_bound_m on every axis, unit quaternion (1e-3).
    [[nodiscard]] bool pose_ok(const msix_rt_pose& p) const noexcept {
        if (!detail::finite_pose(p))
            return false;
        const double b = cfg_.world_bound_m;
        if (std::fabs(p.position.x) > b || std::fabs(p.position.y) > b || std::fabs(p.position.z) > b)
            return false;
        const auto& o = p.orientation;
        const double n = double(o.x) * o.x + double(o.y) * o.y + double(o.z) * o.z + double(o.w) * o.w;
        return std::fabs(n - 1.0) <= 2e-3;
    }
    [[nodiscard]] std::uint32_t live_entities() const noexcept {
        std::uint32_t n = 0;
        for (const auto& [slot, e] : entities_)
            n += e.world == world_ ? 1u : 0u;
        return n;
    }
    /// The application reference of a consumer-created entity of the current world: OK, or
    /// E_STALE_HANDLE (unknown, retired, other world) or E_WRONG_THREAD. For extension
    /// capabilities that act on entities (e.g. msix.character).
    [[nodiscard]] msix_rt_result resolve(msix_rt_entity_handle h, std::uint64_t& app_ref) const noexcept {
        if (!on_thread())
            return MSIX_RT_E_WRONG_THREAD;
        auto it = entities_.find(h.slot);
        if (h.world == 0 || h.world != world_ || it == entities_.end() || it->second.world != h.world)
            return MSIX_RT_E_STALE_HANDLE;
        app_ref = it->second.app_ref;
        return MSIX_RT_OK;
    }
    /// True while a consumer call into the provider is running (extension capabilities must
    /// not deliver callbacks then: queue and deliver from the next frame).
    [[nodiscard]] bool in_consumer_call() const noexcept { return consumer_depth_ > 0; }
    /// Prologue for extension capability functions: thread, started, not inside a host-event
    /// callback. Returns OK to proceed.
    [[nodiscard]] msix_rt_result extension_call_check(std::string_view cap = {}) const {
        if (!on_thread())
            return MSIX_RT_E_WRONG_THREAD;
        if (!started_ || in_restricted_callback() || (!cap.empty() && capability_lost(cap)))
            return MSIX_RT_E_WRONG_STATE;
        return MSIX_RT_OK;
    }

    [[nodiscard]] const msix_rt_provider* root() const noexcept { return &root_; }
    [[nodiscard]] const ProviderConfig& config() const noexcept { return cfg_; }

protected:
    /// Hooks for the application (presentation thread).
    /// After open: tables exist and the presentation thread is known. A host whose world is
    /// already loaded calls host_world_ready() here (no consumer is started yet, so nothing
    /// is delivered; the consumer reads current_world() after start).
    virtual void on_opened() {}
    virtual void on_started() {}
    virtual void on_stopped() {}
    /// Before the instance is destroyed: join application threads that call the kit.
    virtual void on_closing() {}
    /// Test hooks (msix.test.control). Override to run the application's own loop or world.
    virtual Status test_pump_frames(std::uint32_t n) {
        for (std::uint32_t i = 0; i < n; ++i)
            host_frame(16667);
        return {};
    }
    virtual Status test_unload_world() {
        host_world_lost();
        return {};
    }
    virtual Status test_load_world() {
        host_world_ready();
        return {};
    }
    /// Default: unload then load. Override when the application reloads in one step.
    virtual Status test_reload_world() {
        auto st = test_unload_world();
        return st ? test_load_world() : st;
    }
    virtual Status test_pump_input() {
        const std::uint32_t t = input_thread_ ? input_thread_ : thread_;
        if (GetCurrentThreadId() != t)
            return Status(Errc::unsupported, "pump_input: input thread is not the presentation thread");
        pump_input();
        return {};
    }
    /// Delivers an extension capability's callback with the kit's rules: only when started,
    /// never inside a consumer call (returns false: keep it queued), host-event context for
    /// the forbidden-call rule, deferred stop completing after the outermost dispatch.
    /// Wrap each extension capability function body in this scope: it marks a consumer call
    /// (no callback is delivered inside it, spec §5.4).
    struct ExtensionCall {
        Provider* p;
        explicit ExtensionCall(Provider* pp) noexcept : p(pp) { ++p->consumer_depth_; }
        ~ExtensionCall() { --p->consumer_depth_; }
        ExtensionCall(const ExtensionCall&) = delete;
        ExtensionCall& operator=(const ExtensionCall&) = delete;
    };

    template <typename F>
    bool deliver_extension(F&& f) {
        if (!on_thread() || !started_ || consumer_ == nullptr || consumer_depth_ > 0)
            return false;
        dispatch(true, std::forward<F>(f));
        return true;
    }

    /// Validates an asset id passed to create (spec §7.3). Default: assets unsupported.
    [[nodiscard]] virtual bool asset_valid(std::uint64_t /*asset*/) const { return false; }

private:
    friend msix_rt_result open_entry(const msix_rt_open_info*, msix_rt_open_result*) noexcept;

    struct Entity {
        std::uint64_t world = 0;
        std::uint64_t app_ref = 0;
        bool pending = false;
        bool has_state = false;
        msix_rt_entity_state last{};
    };
    struct Event {
        enum Kind { host_event, entity_lost } kind;
        std::uint32_t type;
        std::uint64_t world;
        std::string capability;
        msix_rt_entity_handle handle;
        msix_rt_result reason;
    };
    struct QueuedInput {
        msix_rt_input_event ev{};
        std::string text;
    };
    struct ExtraCap {
        std::string id;
        std::uint32_t version;
        const void* table;
    };

    /// Counts a consumer call for the no-nested-callback rule and for lose-world-in-call tests.
    struct CallGuard {
        Provider* p;
        explicit CallGuard(Provider* pp) noexcept : p(pp) { ++p->consumer_depth_; }
        ~CallGuard() { --p->consumer_depth_; }
    };

    // ---- delivery ----
    void count_delivery() noexcept {
        ++delivered_;
        if (on_thread() && consumer_depth_ > 0) // consumer_depth_ is presentation-thread state
            ++nested_;
        if (stop_complete_.load()) // set only after every stop fence (sink calls in flight are fine)
            ++after_stop_;
    }
    /// Sink callbacks delivered on the presentation thread count as a dispatch: [presentation]
    /// calls inside them are refused, stop is deferred, set_sink cannot self-deadlock.
    template <typename F>
    void sink_dispatch(F&& f) {
        if (!on_thread()) {
            f();
            return;
        }
        ++dispatch_depth_;
        ++sink_depth_;
        f();
        --sink_depth_;
        --dispatch_depth_;
        if (dispatch_depth_ == 0 && stop_pending_)
            do_stop();
    }
    template <typename F>
    void dispatch(bool host_event_context, F&& f) {
        if (!started_ || consumer_ == nullptr)
            return;
        ++dispatch_depth_;
        const bool prev = in_host_event_;
        in_host_event_ = host_event_context;
        count_delivery();
        f();
        in_host_event_ = prev;
        --dispatch_depth_;
        if (dispatch_depth_ == 0 && stop_pending_)
            do_stop();
    }
    void enqueue_host_event(std::uint32_t type, std::uint64_t world) {
        queue_.push_back(Event{Event::host_event, type, world, {}, {}, 0});
    }
    /// Delivers queued events unless inside a consumer call or another dispatch.
    void flush() {
        if (consumer_depth_ > 0 || dispatch_depth_ > 0)
            return;
        while (started_ && !queue_.empty()) {
            Event e = std::move(queue_.front());
            queue_.pop_front();
            if (e.kind == Event::host_event) {
                msix_rt_host_event he{};
                he.struct_size = sizeof he;
                he.type = e.type;
                he.world = e.world;
                he.capability = {e.capability.data(), e.capability.size()};
                dispatch(true, [&] { consumer_->on_host_event(consumer_->self, &he); });
            } else if (consumer_->on_entity_lost != nullptr) {
                dispatch(true, [&] { consumer_->on_entity_lost(consumer_->self, e.handle, e.reason); });
            }
        }
        if (!started_)
            queue_.clear();
    }

    /// Bookkeeping is cleared BEFORE despawn: an application whose destroy re-enters the kit
    /// (host_entity_destroyed from inside despawn) finds nothing and nothing is invalidated.
    void release_all_entities() noexcept {
        std::unordered_map<std::uint64_t, Entity> doomed;
        doomed.swap(entities_);
        by_ref_.clear();
        pending_ = 0;
        for (auto& [slot, e] : doomed)
            entities_backend_->despawn(e.app_ref);
    }

    void do_stop() {
        stop_pending_ = false;
        if (!started_)
            return;
        started_ = false; // no new presentation-thread dispatch from here on
        if (entities_backend_)
            release_all_entities();
        capture_ = 0;
        cursor_ = true;
        (void)input_slot_.replace(nullptr);
        detach_render_sink();
        (void)log_slot_.replace(nullptr); // fences on_log from other threads
        consumer_ = nullptr;
        queue_.clear();
        {
            std::lock_guard lock(input_m_); // input posted before stop never reaches a later consumer
            input_queue_.clear();
            input_dropped_pending_ = 0;
        }
        stop_complete_.store(true); // after every fence: any later delivery is a violation
        on_stopped();
    }

    /// [presentation] Removes the render sink; the old sink gets DEVICE_DETACHED as its last call.
    void detach_render_sink(const msix_rt_render_d3d11_sink* next = nullptr) {
        const msix_rt_render_d3d11_sink* old = render_slot_.replace(next);
        if (old == nullptr)
            return;
        std::unique_lock lock(render_m_);
        if (device_ == nullptr)
            return;
        const std::uint32_t rt = render_thread_ ? render_thread_ : thread_;
        if (GetCurrentThreadId() == rt || !render_running_) {
            void* dev = device_;
            lock.unlock();
            count_delivery_forced();
            old->on_device_event(old->self, MSIX_RT_DEVICE_DETACHED, dev, width_, height_, format_);
            return;
        }
        pending_detach_ = old;
        detach_done_ = false;
        // Bounded: a render thread that waits for this (presentation) thread would otherwise
        // deadlock. After the timeout DETACHED is delivered here (COM Release is free-threaded);
        // hosts should still call service_render() regularly (PROVIDER_SDK_GUIDE §4.7).
        render_cv_.wait_for(lock, std::chrono::milliseconds(cfg_.render_detach_timeout_ms),
                            [&] { return detach_done_ || !render_running_; });
        if (!detach_done_) { // render thread stopped or did not service in time
            pending_detach_ = nullptr;
            void* dev = device_;
            lock.unlock();
            count_delivery_forced();
            old->on_device_event(old->self, MSIX_RT_DEVICE_DETACHED, dev, width_, height_, format_);
        }
    }
    void count_delivery_forced() noexcept { ++delivered_; } // DETACHED during stop is expected

    // ---- ABI: root ----
    static msix_rt_result MSIX_RT_CALL describe_(void* self, msix_rt_provider_info* out) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        return detail::firewall([&] {
            if (out == nullptr)
                return MSIX_RT_E_INVALID_ARGUMENT;
            if (out->struct_size < sizeof(msix_rt_provider_info))
                return MSIX_RT_E_STRUCT_SIZE;
            out->struct_size = sizeof(msix_rt_provider_info);
            out->abi_version = MSIX_RT_ABI_VERSION;
            out->name = {p->cfg_.name.data(), p->cfg_.name.size()};
            out->version = {p->cfg_.version.data(), p->cfg_.version.size()};
            out->application = {p->cfg_.application.data(), p->cfg_.application.size()};
            out->build_evidence = {p->cfg_.build_evidence.data(), p->cfg_.build_evidence.size()};
            out->presentation_thread_id = p->thread_;
            out->flags = p->cfg_.flags;
            out->max_entities = p->cfg_.max_entities;
            out->reserved0 = 0;
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL query_(void* self, msix_rt_string_view id, std::uint32_t version,
                                              const void** out) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        return detail::firewall([&] {
            if (out == nullptr)
                return MSIX_RT_E_INVALID_ARGUMENT;
            *out = nullptr;
            if (!p->on_thread())
                return MSIX_RT_E_WRONG_THREAD;
            for (const auto& c : p->caps_) {
                if (detail::sv_eq(id, c.id)) {
                    if (version > c.version)
                        return MSIX_RT_E_UNSUPPORTED;
                    *out = c.table;
                    return MSIX_RT_OK;
                }
            }
            return MSIX_RT_E_UNSUPPORTED;
        });
    }
    static msix_rt_result MSIX_RT_CALL start_(void* self, const msix_rt_consumer* c) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        return detail::firewall([&] {
            if (!p->on_thread())
                return MSIX_RT_E_WRONG_THREAD;
            if (c == nullptr)
                return MSIX_RT_E_INVALID_ARGUMENT;
            if (c->struct_size < sizeof(msix_rt_consumer))
                return MSIX_RT_E_STRUCT_SIZE;
            if (p->started_)
                return MSIX_RT_E_WRONG_STATE;
            if (c->on_host_event == nullptr || c->on_frame == nullptr)
                return MSIX_RT_E_INVALID_ARGUMENT;
            p->consumer_ = c;
            p->started_ = true;
            p->stop_complete_.store(false);
            p->queue_.clear();
            (void)p->log_slot_.replace(c);
            p->on_started();
            return MSIX_RT_OK;
        });
    }
    static void MSIX_RT_CALL stop_(void* self) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        (void)detail::firewall([&] {
            if (!p->on_thread() || !p->started_)
                return MSIX_RT_OK;
            if (p->dispatch_depth_ > 0)
                p->stop_pending_ = true; // completes when the outermost dispatch returns
            else
                p->do_stop();
            return MSIX_RT_OK;
        });
    }
    static void MSIX_RT_CALL close_(void* self) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        (void)detail::firewall([&] {
            if (!p->on_thread() || p->dispatch_depth_ > 0 || p->consumer_depth_ > 0)
                return MSIX_RT_OK; // wrong thread or re-entrant teardown: ignored (spec §5.4)
            p->do_stop();
            p->on_closing();
            detail::instance_slot().reset(); // destroys *p; touch nothing afterwards
            return MSIX_RT_OK;
        });
    }
    static std::uint64_t MSIX_RT_CALL now_us_(void*) MSIX_RT_NOEXCEPT { return qpc_now_us(); }
    static std::uint64_t MSIX_RT_CALL current_world_(void* self) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        return p->on_thread() ? p->world_ : 0;
    }
    static void MSIX_RT_CALL request_frame_(void* self) MSIX_RT_NOEXCEPT {
        static_cast<Provider*>(self)->frame_requested_.store(true);
    }
    static std::uint32_t MSIX_RT_CALL is_presentation_thread_(void* self) MSIX_RT_NOEXCEPT {
        return static_cast<Provider*>(self)->on_thread() ? 1u : 0u;
    }

    /// Common prologue for world-acting consumer calls of capability `cap`. OK to proceed.
    msix_rt_result world_call_check(std::string_view cap) {
        if (!on_thread())
            return MSIX_RT_E_WRONG_THREAD;
        if (!started_ || in_restricted_callback() || capability_lost(cap))
            return MSIX_RT_E_WRONG_STATE;
        if (lose_world_in_next_call_) {
            lose_world_in_next_call_ = false;
            host_world_lost(); // queued: we are inside a consumer call (no nested delivery)
            return MSIX_RT_E_WORLD_UNAVAILABLE;
        }
        return MSIX_RT_OK;
    }

    // ---- ABI: msix.entity.remote ----
    static msix_rt_result MSIX_RT_CALL enumerate_archetypes_(void* self, msix_rt_archetype_info* items,
                                                             std::uint32_t capacity, std::uint32_t stride,
                                                             std::uint32_t* count) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        return detail::firewall([&] {
            if (!p->on_thread())
                return MSIX_RT_E_WRONG_THREAD;
            if (count == nullptr)
                return MSIX_RT_E_INVALID_ARGUMENT;
            const auto total = static_cast<std::uint32_t>(p->archetypes_.size());
            if (items == nullptr) {
                *count = total;
                return MSIX_RT_OK;
            }
            *count = 0;
            if (stride < sizeof(msix_rt_archetype_info))
                return MSIX_RT_E_STRUCT_SIZE;
            const std::uint32_t n = std::min(capacity, total);
            for (std::uint32_t i = 0; i < n; ++i) {
                auto* it = reinterpret_cast<msix_rt_archetype_info*>(reinterpret_cast<char*>(items) + std::size_t(i) * stride);
                std::memset(it, 0, stride);
                it->struct_size = sizeof(msix_rt_archetype_info);
                it->id = {p->archetypes_[i].data(), p->archetypes_[i].size()};
            }
            *count = n;
            return n < total ? MSIX_RT_INCOMPLETE : MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL create_(void* self, const msix_rt_entity_create_info* info,
                                               msix_rt_entity_handle* out) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        if (out != nullptr)
            *out = {};
        return detail::firewall([&]() -> msix_rt_result {
            if (!p->on_thread()) // before CallGuard: a wrong-thread call has no side effect
                return MSIX_RT_E_WRONG_THREAD;
            CallGuard guard(p);
            if (info == nullptr || out == nullptr)
                return MSIX_RT_E_INVALID_ARGUMENT;
            if (const auto r = p->world_call_check(MSIX_RT_CAP_ENTITY_REMOTE); r != MSIX_RT_OK)
                return r;
            if (info->struct_size < sizeof(msix_rt_entity_create_info))
                return MSIX_RT_E_STRUCT_SIZE;
            if (p->world_ == 0)
                return MSIX_RT_E_WORLD_UNAVAILABLE;
            if (info->role != MSIX_RT_ROLE_REMOTE)
                return MSIX_RT_E_UNSUPPORTED;
            if (info->archetype.data == nullptr && info->archetype.size != 0)
                return MSIX_RT_E_INVALID_ARGUMENT;
            const std::string_view arch(info->archetype.data ? info->archetype.data : "", info->archetype.size);
            if (std::find(p->archetypes_.begin(), p->archetypes_.end(), arch) == p->archetypes_.end())
                return MSIX_RT_E_UNSUPPORTED;
            if (!p->pose_ok(info->pose))
                return MSIX_RT_E_INVALID_ARGUMENT;
            if (info->asset != 0 && !p->asset_valid(info->asset))
                return MSIX_RT_E_NOT_FOUND;
            if (p->live_entities() >= p->cfg_.max_entities)
                return MSIX_RT_E_CAPACITY;
            if (p->max_pending_ > 0 && p->pending_ >= p->max_pending_)
                return MSIX_RT_E_QUEUE_FULL;
            auto ref = p->entities_backend_->spawn(arch, info->pose, info->asset);
            if (!ref)
                return ref.status().code();
            if (*ref == 0 || p->by_ref_.count(*ref) != 0) {
                p->entities_backend_->despawn(*ref);
                return MSIX_RT_E_INTERNAL;
            }
            const std::uint64_t slot = ++p->next_slot_; // one never-reused slot space
            Entity e;
            e.world = p->world_;
            e.app_ref = *ref;
            e.pending = p->max_pending_ > 0;
            p->pending_ += e.pending ? 1u : 0u;
            p->entities_.emplace(slot, e);
            p->by_ref_.emplace(*ref, slot);
            *out = {p->world_, slot};
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL present_(void* self, const msix_rt_entity_state* states, std::uint32_t count,
                                                std::uint32_t stride, std::uint32_t* skipped) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        if (skipped != nullptr)
            *skipped = 0;
        return detail::firewall([&]() -> msix_rt_result {
            if (!p->on_thread()) // before CallGuard: a wrong-thread call has no side effect
                return MSIX_RT_E_WRONG_THREAD;
            CallGuard guard(p);
            if (count > 0 && states == nullptr)
                return MSIX_RT_E_INVALID_ARGUMENT;
            if (const auto r = p->world_call_check(MSIX_RT_CAP_ENTITY_REMOTE); r != MSIX_RT_OK)
                return r;
            if (count > 0 && stride < sizeof(msix_rt_entity_state))
                return MSIX_RT_E_STRUCT_SIZE;
            if (p->world_ == 0)
                return MSIX_RT_E_WORLD_UNAVAILABLE;
            std::uint32_t skip = 0;
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto* s = reinterpret_cast<const msix_rt_entity_state*>(reinterpret_cast<const char*>(states) +
                                                                              std::size_t(i) * stride);
                auto it = p->entities_.find(s->handle.slot);
                if (s->struct_size != stride || it == p->entities_.end() || it->second.world != s->handle.world ||
                    s->handle.world != p->world_ || !p->pose_ok(s->pose)) {
                    ++skip;
                    continue;
                }
                it->second.last = *s;
                it->second.last.struct_size = sizeof(msix_rt_entity_state);
                it->second.has_state = true;
                if (!it->second.pending)
                    p->entities_backend_->move(it->second.app_ref, it->second.last);
            }
            if (skipped != nullptr)
                *skipped = skip;
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL retire_(void* self, msix_rt_entity_handle h) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        return detail::firewall([&]() -> msix_rt_result {
            if (!p->on_thread()) // before CallGuard: a wrong-thread call has no side effect
                return MSIX_RT_E_WRONG_THREAD;
            CallGuard guard(p);
            if (!p->on_thread())
                return MSIX_RT_E_WRONG_THREAD;
            auto it = p->entities_.find(h.slot);
            if (h.world == 0 || it == p->entities_.end() || it->second.world != h.world)
                return MSIX_RT_E_STALE_HANDLE;
            const Entity gone = it->second; // erase first: despawn may re-enter the kit
            if (gone.pending)
                --p->pending_;
            p->by_ref_.erase(gone.app_ref);
            p->entities_.erase(it);
            p->entities_backend_->despawn(gone.app_ref);
            return MSIX_RT_OK;
        });
    }
    static std::uint32_t MSIX_RT_CALL live_count_(void* self) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        return p->on_thread() ? p->live_entities() : 0;
    }

    // ---- ABI: msix.local.observe / msix.input.intent ----
    static msix_rt_result MSIX_RT_CALL observe_local_(void* self, msix_rt_local_observation* out) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        return detail::firewall([&]() -> msix_rt_result {
            if (!p->on_thread()) // before CallGuard: a wrong-thread call has no side effect
                return MSIX_RT_E_WRONG_THREAD;
            CallGuard guard(p);
            if (out == nullptr)
                return MSIX_RT_E_INVALID_ARGUMENT;
            if (const auto r = p->world_call_check(MSIX_RT_CAP_LOCAL_OBSERVE); r != MSIX_RT_OK)
                return r;
            if (out->struct_size < sizeof(msix_rt_local_observation))
                return MSIX_RT_E_STRUCT_SIZE;
            if (p->world_ == 0)
                return MSIX_RT_E_WORLD_UNAVAILABLE;
            auto s = p->observe_backend_->observe();
            if (!s)
                return s.status().code();
            if (!detail::finite_pose(s->pose))
                return MSIX_RT_E_INTERNAL;
            std::memset(out, 0, sizeof(msix_rt_local_observation));
            out->struct_size = sizeof(msix_rt_local_observation);
            out->world = p->world_;
            out->capture_time_us = s->capture_time_us;
            out->pose = s->pose;
            if (s->velocity) {
                out->flags |= MSIX_RT_OBSERVATION_HAS_VELOCITY;
                out->linear_velocity = *s->velocity;
            }
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL sample_intent_(void* self, msix_rt_intent* out) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        return detail::firewall([&]() -> msix_rt_result {
            if (!p->on_thread()) // before CallGuard: a wrong-thread call has no side effect
                return MSIX_RT_E_WRONG_THREAD;
            CallGuard guard(p);
            if (out == nullptr)
                return MSIX_RT_E_INVALID_ARGUMENT;
            if (const auto r = p->world_call_check(MSIX_RT_CAP_INPUT_INTENT); r != MSIX_RT_OK)
                return r;
            if (out->struct_size < sizeof(msix_rt_intent))
                return MSIX_RT_E_STRUCT_SIZE;
            if (p->world_ == 0)
                return MSIX_RT_E_WORLD_UNAVAILABLE;
            const IntentSample s = p->intent_backend_->sample();
            std::memset(out, 0, sizeof(msix_rt_intent));
            out->struct_size = sizeof(msix_rt_intent);
            out->world = p->world_;
            out->sample_time_us = qpc_now_us();
            if (!s.focused) {
                out->flags |= MSIX_RT_INTENT_NO_FOCUS;
            } else {
                out->move = s.move;
                const double len = std::sqrt(double(s.move.x) * s.move.x + double(s.move.y) * s.move.y +
                                             double(s.move.z) * s.move.z);
                if (!std::isfinite(len))
                    out->move = {0, 0, 0};
                else if (len > 1.0)
                    out->move = {float(s.move.x / len), float(s.move.y / len), float(s.move.z / len)};
            }
            if (s.heading_deg && std::isfinite(*s.heading_deg)) {
                out->flags |= MSIX_RT_INTENT_HAS_HEADING;
                float h = std::remainder(*s.heading_deg, 360.f);
                out->heading_deg = h <= -180.f ? h + 360.f : h;
            }
            return MSIX_RT_OK;
        });
    }

    // ---- ABI: msix.input.events ----
    static msix_rt_result MSIX_RT_CALL input_set_sink_(void* self, const msix_rt_input_sink* sink) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        return detail::firewall([&]() -> msix_rt_result {
            if (!p->on_thread())
                return MSIX_RT_E_WRONG_THREAD;
            if (p->in_restricted_callback()) // inside a sink or host-event callback (spec §5.4)
                return MSIX_RT_E_WRONG_STATE;
            if (sink == nullptr) { // OK in every lifecycle state (spec §6.1)
                (void)p->input_slot_.replace(nullptr);
                return MSIX_RT_OK;
            }
            if (!p->on_thread()) // before CallGuard: a wrong-thread call has no side effect
                return MSIX_RT_E_WRONG_THREAD;
            CallGuard guard(p);
            if (const auto r = p->world_call_check(MSIX_RT_CAP_INPUT_EVENTS); r != MSIX_RT_OK && r != MSIX_RT_E_WORLD_UNAVAILABLE)
                return r;
            if (sink->struct_size < sizeof(msix_rt_input_sink) || sink->on_input == nullptr)
                return MSIX_RT_E_INVALID_ARGUMENT;
            (void)p->input_slot_.replace(sink);
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL set_capture_(void* self, std::uint32_t classes) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        return detail::firewall([&]() -> msix_rt_result {
            if (!p->on_thread()) // before CallGuard: a wrong-thread call has no side effect
                return MSIX_RT_E_WRONG_THREAD;
            CallGuard guard(p);
            if (const auto r = p->world_call_check(MSIX_RT_CAP_INPUT_EVENTS); r != MSIX_RT_OK && r != MSIX_RT_E_WORLD_UNAVAILABLE)
                return r;
            if (classes & ~0xFu)
                return MSIX_RT_E_INVALID_ARGUMENT;
            p->capture_ = classes;
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL set_cursor_visible_(void* self, std::uint32_t visible) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        return detail::firewall([&]() -> msix_rt_result {
            if (!p->on_thread()) // before CallGuard: a wrong-thread call has no side effect
                return MSIX_RT_E_WRONG_THREAD;
            CallGuard guard(p);
            if (const auto r = p->world_call_check(MSIX_RT_CAP_INPUT_EVENTS); r != MSIX_RT_OK && r != MSIX_RT_E_WORLD_UNAVAILABLE)
                return r;
            p->cursor_ = visible != 0;
            return MSIX_RT_OK;
        });
    }

    // ---- ABI: msix.render.d3d11 ----
    static msix_rt_result MSIX_RT_CALL render_set_sink_(void* self, const msix_rt_render_d3d11_sink* sink) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(self);
        return detail::firewall([&]() -> msix_rt_result {
            if (!p->on_thread())
                return MSIX_RT_E_WRONG_THREAD;
            if (p->in_restricted_callback()) // inside a sink or host-event callback (spec §5.4)
                return MSIX_RT_E_WRONG_STATE;
            if (sink == nullptr) {
                p->detach_render_sink();
                return MSIX_RT_OK;
            }
            if (!p->on_thread()) // before CallGuard: a wrong-thread call has no side effect
                return MSIX_RT_E_WRONG_THREAD;
            CallGuard guard(p);
            if (const auto r = p->world_call_check(MSIX_RT_CAP_RENDER_D3D11); r != MSIX_RT_OK && r != MSIX_RT_E_WORLD_UNAVAILABLE)
                return r;
            if (sink->struct_size < sizeof(msix_rt_render_d3d11_sink) || sink->on_device_event == nullptr ||
                sink->on_overlay == nullptr)
                return MSIX_RT_E_INVALID_ARGUMENT;
            p->detach_render_sink(sink);
            return MSIX_RT_OK;
        });
    }

    // ---- ABI: msix.test.control ----
    template <typename F>
    static msix_rt_result test_call(void* self, F&& f) noexcept {
        auto* p = static_cast<Provider*>(self);
        return detail::firewall([&]() -> msix_rt_result {
            if (!p->on_thread())
                return MSIX_RT_E_WRONG_THREAD;
            return f(p);
        });
    }
    static msix_rt_result MSIX_RT_CALL t_pump_frames_(void* s, std::uint32_t n) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) { return p->test_pump_frames(n).code(); });
    }
    static msix_rt_result MSIX_RT_CALL t_reload_world_(void* s) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) { return p->test_reload_world().code(); });
    }
    static msix_rt_result MSIX_RT_CALL t_unload_world_(void* s) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) { return p->test_unload_world().code(); });
    }
    static msix_rt_result MSIX_RT_CALL t_load_world_(void* s) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) { return p->test_load_world().code(); });
    }
    static msix_rt_result MSIX_RT_CALL t_destroy_entity_(void* s, msix_rt_entity_handle h, msix_rt_result reason) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) -> msix_rt_result {
            auto it = p->entities_.find(h.slot);
            if (h.world == 0 || it == p->entities_.end() || it->second.world != h.world)
                return MSIX_RT_E_STALE_HANDLE;
            const auto ref = it->second.app_ref;
            p->host_entity_destroyed(ref, reason); // bookkeeping, then on_entity_lost
            p->entities_backend_->despawn(ref);    // the host destroys its own object
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL t_set_async_(void* s, std::uint32_t max_pending) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) {
            p->max_pending_ = max_pending;
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL t_complete_(void* s) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) {
            std::vector<std::uint64_t> refs;
            for (const auto& [slot, e] : p->entities_)
                if (e.pending)
                    refs.push_back(e.app_ref);
            for (auto ref : refs) {
                if (p->fail_next_ != MSIX_RT_OK) {
                    const auto reason = std::exchange(p->fail_next_, MSIX_RT_OK);
                    p->entities_backend_->despawn(ref);
                    p->host_entity_destroyed(ref, reason);
                } else {
                    p->host_materialized(ref);
                }
            }
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL t_fail_next_(void* s, msix_rt_result reason) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) {
            p->fail_next_ = reason < 0 ? reason : MSIX_RT_E_INTERNAL;
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL t_lose_world_next_(void* s) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) {
            p->lose_world_in_next_call_ = true;
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL t_set_paused_(void* s, std::uint32_t paused) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) {
            p->host_event(paused ? MSIX_RT_EVENT_PAUSED : MSIX_RT_EVENT_RESUMED);
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL t_post_input_(void* s, const msix_rt_input_event* ev, std::uint32_t count,
                                                     std::uint32_t stride) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(s);
        return detail::firewall([&]() -> msix_rt_result {
            if (count > 0 && (ev == nullptr || stride < sizeof(msix_rt_input_event)))
                return MSIX_RT_E_INVALID_ARGUMENT;
            for (std::uint32_t i = 0; i < count; ++i)
                p->post_input(*reinterpret_cast<const msix_rt_input_event*>(reinterpret_cast<const char*>(ev) +
                                                                            std::size_t(i) * stride));
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL t_pump_input_(void* s) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) { return p->test_pump_input().code(); });
    }
    static msix_rt_result MSIX_RT_CALL t_render_frames_(void* s, std::uint32_t n) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) {
            return p->render_test_backend_ ? p->render_test_backend_->render_frames(n).code() : MSIX_RT_E_UNSUPPORTED;
        });
    }
    static msix_rt_result MSIX_RT_CALL t_device_loss_(void* s) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) {
            return p->render_test_backend_ ? p->render_test_backend_->simulate_device_loss().code()
                                           : MSIX_RT_E_UNSUPPORTED;
        });
    }
    static msix_rt_result MSIX_RT_CALL t_lose_capability_(void* s, msix_rt_string_view id) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) -> msix_rt_result {
            if (id.size == 0 || id.data == nullptr || id.size > 256)
                return MSIX_RT_E_INVALID_ARGUMENT;
            p->host_capability_lost(std::string_view(id.data, id.size));
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL t_request_exit_(void* s) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) {
            p->host_event(MSIX_RT_EVENT_EXIT_REQUESTED);
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL t_force_stop_(void* s) MSIX_RT_NOEXCEPT {
        return test_call(s, [&](Provider* p) {
            p->host_force_stop();
            return MSIX_RT_OK;
        });
    }
    static msix_rt_result MSIX_RT_CALL t_stats_(void* s, msix_rt_test_stats* out) MSIX_RT_NOEXCEPT {
        auto* p = static_cast<Provider*>(s);
        return detail::firewall([&]() -> msix_rt_result {
            if (out == nullptr)
                return MSIX_RT_E_INVALID_ARGUMENT;
            if (out->struct_size < sizeof(msix_rt_test_stats))
                return MSIX_RT_E_STRUCT_SIZE;
            std::memset(out, 0, sizeof(msix_rt_test_stats));
            out->struct_size = sizeof(msix_rt_test_stats);
            out->callbacks_delivered = p->delivered_.load();
            out->callbacks_after_stop = p->after_stop_.load();
            out->nested_deliveries = p->nested_.load();
            out->live_entities = p->on_thread() ? p->entities_.size() : 0; // any world: orphans count
            out->pending_creations = p->pending_;
            {
                std::lock_guard lock(p->input_m_);
                out->input_dropped = p->input_dropped_total_;
            }
            out->sinks_registered = (p->input_slot_.registered() ? 1u : 0u) + (p->render_slot_.registered() ? 1u : 0u);
            out->provider_threads_running = p->threads_running();
            return MSIX_RT_OK;
        });
    }

protected:
    /// Threads the application runs for this provider (reported to the conformance suite).
    [[nodiscard]] virtual std::uint64_t threads_running() const { return 0; }

private:
    /// Builds the tables; called by open_entry on the opening (presentation) thread.
    void finalize() {
        thread_ = GetCurrentThreadId();
        if (input_thread_ == 0)
            input_thread_ = thread_;
        if (render_thread_ == 0)
            render_thread_ = thread_;
        root_ = {};
        root_.struct_size = sizeof root_;
        root_.abi_version = MSIX_RT_ABI_VERSION;
        root_.self = this;
        root_.describe = &describe_;
        root_.query_capability = &query_;
        root_.start = &start_;
        root_.stop = &stop_;
        root_.close = &close_;
        root_.now_us = &now_us_;
        root_.current_world = &current_world_;
        root_.request_frame = &request_frame_;
        root_.is_presentation_thread = &is_presentation_thread_;
        caps_.clear();
        if (entities_backend_) {
            archetypes_ = entities_backend_->archetypes();
            remote_ = {sizeof remote_, MSIX_RT_CAP_ENTITY_REMOTE_VERSION, this, &enumerate_archetypes_, &create_,
                       &present_, &retire_, &live_count_};
            caps_.push_back({MSIX_RT_CAP_ENTITY_REMOTE, MSIX_RT_CAP_ENTITY_REMOTE_VERSION, &remote_});
        }
        if (observe_backend_) {
            observe_ = {sizeof observe_, MSIX_RT_CAP_LOCAL_OBSERVE_VERSION, this, &observe_local_};
            caps_.push_back({MSIX_RT_CAP_LOCAL_OBSERVE, MSIX_RT_CAP_LOCAL_OBSERVE_VERSION, &observe_});
        }
        if (intent_backend_) {
            intent_ = {sizeof intent_, MSIX_RT_CAP_INPUT_INTENT_VERSION, this, &sample_intent_};
            caps_.push_back({MSIX_RT_CAP_INPUT_INTENT, MSIX_RT_CAP_INPUT_INTENT_VERSION, &intent_});
        }
        if (input_enabled_) {
            input_ = {sizeof input_, MSIX_RT_CAP_INPUT_EVENTS_VERSION, this, input_thread_, 0,
                      &input_set_sink_, &set_capture_, &set_cursor_visible_};
            caps_.push_back({MSIX_RT_CAP_INPUT_EVENTS, MSIX_RT_CAP_INPUT_EVENTS_VERSION, &input_});
        }
        if (render_enabled_) {
            render_ = {sizeof render_, MSIX_RT_CAP_RENDER_D3D11_VERSION, this, render_thread_, 0, &render_set_sink_};
            caps_.push_back({MSIX_RT_CAP_RENDER_D3D11, MSIX_RT_CAP_RENDER_D3D11_VERSION, &render_});
        }
#if defined(MSIX_RT_ENABLE_TEST_CONTROL)
        const bool test_control = cfg_.enable_test_control;
#else
        const bool test_control = false; // compile-time gate: never in builds without the macro
#endif
        if (test_control) {
            test_ = {sizeof test_, MSIX_RT_CAP_TEST_CONTROL_VERSION, this, &t_pump_frames_, &t_reload_world_,
                     &t_unload_world_, &t_load_world_, &t_destroy_entity_, &t_set_async_, &t_complete_,
                     &t_fail_next_, &t_lose_world_next_, &t_set_paused_, &t_post_input_, &t_pump_input_,
                     &t_render_frames_, &t_device_loss_, &t_stats_, &t_lose_capability_, &t_request_exit_, &t_force_stop_};
            caps_.push_back({MSIX_RT_CAP_TEST_CONTROL, MSIX_RT_CAP_TEST_CONTROL_VERSION, &test_});
        }
        for (const auto& c : extra_caps_)
            caps_.push_back({c.id, c.version, c.table});
        on_opened();
    }

    struct Cap {
        std::string id;
        std::uint32_t version;
        const void* table;
    };

    ProviderConfig cfg_;
    EntityBackend* entities_backend_ = nullptr;
    ObservationBackend* observe_backend_ = nullptr;
    IntentBackend* intent_backend_ = nullptr;
    RenderTestBackend* render_test_backend_ = nullptr;
    bool input_enabled_ = false, render_enabled_ = false;
    std::uint32_t input_thread_ = 0, render_thread_ = 0;
    std::vector<ExtraCap> extra_caps_;
    std::vector<Cap> caps_;
    std::vector<std::string> archetypes_;

    msix_rt_provider root_{};
    msix_rt_entity_remote_api remote_{};
    msix_rt_local_observe_api observe_{};
    msix_rt_input_intent_api intent_{};
    msix_rt_input_events_api input_{};
    msix_rt_render_d3d11_api render_{};
    msix_rt_test_control_api test_{};

    std::uint32_t thread_ = 0;
    const msix_rt_consumer* consumer_ = nullptr;
    bool started_ = false, stop_pending_ = false, in_host_event_ = false, paused_ = false;
    int consumer_depth_ = 0, dispatch_depth_ = 0;
    std::uint64_t world_ = 0, last_world_ = 0, frame_index_ = 0;
    std::deque<Event> queue_;
    std::atomic<bool> frame_requested_{false};

    std::unordered_map<std::uint64_t, Entity> entities_; // slot -> entity
    std::unordered_map<std::uint64_t, std::uint64_t> by_ref_; // app_ref -> slot
    std::uint64_t next_slot_ = 0;
    std::uint32_t max_pending_ = 0, pending_ = 0;
    msix_rt_result fail_next_ = MSIX_RT_OK;
    bool lose_world_in_next_call_ = false;

    SinkSlot<msix_rt_consumer> log_slot_;
    SinkSlot<msix_rt_input_sink> input_slot_;
    SinkSlot<msix_rt_render_d3d11_sink> render_slot_;
    std::atomic<std::uint32_t> capture_{0};
    std::atomic<bool> cursor_{true};

    std::mutex input_m_;
    std::deque<QueuedInput> input_queue_;
    std::uint64_t input_dropped_pending_ = 0, input_dropped_total_ = 0;

    std::mutex render_m_;
    std::condition_variable render_cv_;
    void* device_ = nullptr;
    std::uint32_t width_ = 0, height_ = 0, format_ = 0;
    const msix_rt_render_d3d11_sink* pending_detach_ = nullptr;
    bool detach_done_ = false, render_running_ = true;
    std::atomic<const msix_rt_render_d3d11_sink*> created_for_{nullptr}; // sink that has seen CREATED
    int sink_depth_ = 0;                       // sink callbacks running on the presentation thread
    std::atomic<bool> stop_complete_{true};   // false while started; true after every stop fence
    std::vector<std::string> lost_caps_;

    std::atomic<std::uint64_t> delivered_{0}, after_stop_{0}, nested_{0};

    static std::string_view kit_view(msix_rt_string_view s) noexcept {
        return (s.data && s.size) ? std::string_view(s.data, s.size) : std::string_view{};
    }
};

// ---- the exported entry point -----------------------------------------------------------------

/// Implements msix_rt_provider_open with the module's factory (one instance at a time).
inline msix_rt_result open_entry(const msix_rt_open_info* info, msix_rt_open_result* result) noexcept {
    return detail::firewall([&]() -> msix_rt_result {
        if (result == nullptr)
            return MSIX_RT_E_INVALID_ARGUMENT;
        if (result->struct_size < sizeof(msix_rt_open_result))
            return MSIX_RT_E_STRUCT_SIZE;
        result->abi_version = MSIX_RT_ABI_VERSION;
        result->provider = nullptr;
        if (info == nullptr)
            return MSIX_RT_E_INVALID_ARGUMENT;
        if (info->struct_size < sizeof(msix_rt_open_info))
            return MSIX_RT_E_STRUCT_SIZE;
        if (info->abi_version_min > info->abi_version_max)
            return MSIX_RT_E_INVALID_ARGUMENT;
        // 0.x rule (spec §3.2): the provider's exact version must lie in the consumer's range.
        if (MSIX_RT_ABI_VERSION < info->abi_version_min || MSIX_RT_ABI_VERSION > info->abi_version_max)
            return MSIX_RT_E_VERSION_MISMATCH;
        if (detail::instance_slot())
            return MSIX_RT_E_CAPACITY;
        auto& f = detail::factory();
        if (!f)
            return MSIX_RT_E_INTERNAL;
        std::unique_ptr<Provider> p = f();
        if (!p)
            return MSIX_RT_E_INTERNAL;
        p->finalize();
        result->struct_size = sizeof(msix_rt_open_result); // min(caller, callee) (spec §4.2)
        result->provider = p->root();
        detail::instance_slot() = std::move(p);
        return MSIX_RT_OK;
    });
}

} // namespace msix::rt::pk

/// Defines the exported msix_rt_provider_open of a provider module, creating providers with
/// `make` (a callable returning std::unique_ptr<Provider>). The factory is installed on the
/// first open, never from a static initialiser (those run under the loader lock). Use once
/// per DLL.
#define MSIX_RT_PK_EXPORT_ENTRY_WITH(make)                                                     \
    MSIX_RT_PROVIDER_EXPORT msix_rt_result MSIX_RT_CALL msix_rt_provider_open(                \
        const msix_rt_open_info* info, msix_rt_open_result* result) MSIX_RT_NOEXCEPT {         \
        return ::msix::rt::pk::detail::firewall([&] {                                          \
            if (!::msix::rt::pk::detail::factory())                                            \
                ::msix::rt::pk::set_factory(make);                                             \
            return ::msix::rt::pk::open_entry(info, result);                                   \
        });                                                                                    \
    }

/// Same, for modules that call pk::set_factory themselves (e.g. in a host plugin's init).
#define MSIX_RT_PK_EXPORT_ENTRY()                                                              \
    MSIX_RT_PROVIDER_EXPORT msix_rt_result MSIX_RT_CALL msix_rt_provider_open(                \
        const msix_rt_open_info* info, msix_rt_open_result* result) MSIX_RT_NOEXCEPT {         \
        return ::msix::rt::pk::open_entry(info, result);                                       \
    }
