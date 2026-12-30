// A simulated application whose objects are created and destroyed asynchronously, the way a
// script-hook host does it (docs/runtime/ENTITY_LIFECYCLE.md §2): creation returns a task that
// completes some frames later, a task must not be released while running, destruction takes
// effect a frame later, a task that outlives its requester still completes, and object
// references are recycled (slots are reused; a generation tells a stale reference from the
// new occupant unless a knob removes it). Deterministic and synthetic: no game, no
// proprietary binary. Shared by the example async provider and the lifecycle tests, which
// drive its knobs.
#pragma once

#include "msix/runtime/sdk/entity_lifecycle.hpp"

#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace msix::rt::example {

namespace lc = msix::rt::lifecycle;

class ScriptedHost final : public lc::HostEntityOps {
public:
    static constexpr std::uint32_t k_never = std::numeric_limits<std::uint32_t>::max();
    static constexpr std::uint64_t k_never64 = std::numeric_limits<std::uint64_t>::max();

    struct Knobs {
        std::uint32_t latency_ticks = 3;        ///< frames from begin_create to completion
        std::uint32_t next_latency = 0;         ///< 0 = use latency_ticks; else for the next request only
        bool fail_next = false;                 ///< the next task fails with fail_reason
        msix_rt_result fail_reason = MSIX_RT_E_INTERNAL;
        std::optional<msix_rt_result> refuse_next; ///< begin_create itself fails with this status
        std::uint32_t destroy_defer_ticks = 1;  ///< frames until a destroyed object is gone; k_never = indestructible
        std::uint32_t destroy_fail_next = 0;    ///< the next n destroy calls return `failed`
        bool vanish_on_completion_next = false; ///< the next completed object is gone in the frame it appears
        /// References carry no generation (b = 0): a stale reference names whatever object now
        /// occupies its slot. Models a host without generation-safe references.
        bool recycle_without_generation = false;
    };
    struct Calls {
        std::uint64_t begin_create = 0, poll = 0, release = 0, release_violations = 0, exists = 0, destroy = 0,
                      move = 0, completed = 0, failed = 0, destroyed = 0;
    };
    struct Object {
        std::string archetype;
        msix_rt_pose pose{};
        std::uint64_t world = 0, generation = 0;
        std::uint64_t gone_at = k_never64; ///< frame at which a destroyed object disappears
    };

    Knobs knobs;

    // ---- application side ----

    /// One application frame: tasks progress and deferred destructions take effect.
    void frame() noexcept {
        ++frame_;
        for (auto it = objects_.begin(); it != objects_.end();) {
            if (it->second.gone_at <= frame_) {
                ++calls_.destroyed;
                it = objects_.erase(it);
            } else {
                ++it;
            }
        }
    }
    /// The world goes away: every object vanishes. Running tasks are NOT cancelled: they
    /// complete into whatever world is current then (the behaviour the lifecycle must absorb).
    void unload_world() noexcept {
        objects_.clear();
        ++world_;
    }
    /// Host-initiated loss of the object in a slot (culling); ignores the generation.
    bool vanish(lc::HostEntity e) noexcept { return objects_.erase(e.a) != 0; }

    [[nodiscard]] std::uint64_t current_frame() const noexcept { return frame_; }
    [[nodiscard]] std::uint64_t objects_alive() const noexcept { return objects_.size(); }
    /// Objects whose destruction was requested and that still occupy their slot.
    [[nodiscard]] std::uint64_t objects_doomed() const noexcept {
        std::uint64_t n = 0;
        for (const auto& [slot, o] : objects_)
            if (o.gone_at != k_never64)
                ++n;
        return n;
    }
    [[nodiscard]] std::uint64_t tasks_running() const noexcept {
        std::uint64_t n = 0;
        for (const auto& [id, t] : tasks_)
            if (!t.settled)
                ++n;
        return n;
    }
    [[nodiscard]] std::uint64_t tasks_held() const noexcept { return tasks_.size(); }
    [[nodiscard]] const Calls& calls() const noexcept { return calls_; }
    [[nodiscard]] const std::map<std::uint64_t, Object>& objects() const noexcept { return objects_; }
    [[nodiscard]] std::uint64_t world() const noexcept { return world_; }
    [[nodiscard]] bool object_position(std::uint64_t slot, msix_rt_vec3d& out) const noexcept {
        auto it = objects_.find(slot);
        if (it == objects_.end())
            return false;
        out = it->second.pose.position;
        return true;
    }

    // ---- lc::HostEntityOps ----

    Result<lc::HostTask> begin_create(std::string_view archetype, const msix_rt_pose& pose,
                                      std::uint64_t) noexcept override {
        ++calls_.begin_create;
        if (knobs.refuse_next) {
            const auto status = *knobs.refuse_next;
            knobs.refuse_next.reset();
            return Status(status, "scripted host refused");
        }
        Task t;
        t.archetype.assign(archetype);
        t.pose = pose;
        const std::uint32_t latency = knobs.next_latency ? knobs.next_latency : knobs.latency_ticks;
        knobs.next_latency = 0;
        t.complete_at = latency == k_never ? k_never64 : frame_ + latency;
        t.fail = knobs.fail_next;
        t.reason = knobs.fail_reason;
        knobs.fail_next = false;
        const std::uint64_t id = ++next_task_;
        tasks_.emplace(id, std::move(t));
        return lc::HostTask{id};
    }
    lc::TaskStatus poll(lc::HostTask task) noexcept override {
        ++calls_.poll;
        lc::TaskStatus st;
        auto it = tasks_.find(task.id);
        if (it == tasks_.end()) {
            st.state = lc::TaskState::failed;
            st.reason = MSIX_RT_E_STALE_HANDLE;
            return st;
        }
        Task& t = it->second;
        if (!t.settled && frame_ >= t.complete_at) {
            t.settled = true;
            if (t.fail) {
                ++calls_.failed;
            } else {
                ++calls_.completed;
                // Slots are recycled: the lowest free one, as a pooled script host would do.
                std::uint64_t slot = 1;
                while (objects_.count(slot) != 0)
                    ++slot;
                Object o;
                o.archetype = t.archetype;
                o.pose = t.pose;
                o.world = world_;
                o.generation = ++next_generation_;
                t.result = lc::HostEntity{slot, knobs.recycle_without_generation ? 0u : o.generation};
                if (knobs.vanish_on_completion_next) {
                    knobs.vanish_on_completion_next = false; // appeared and was removed in the same frame
                } else {
                    objects_.emplace(slot, std::move(o));
                }
            }
        }
        if (!t.settled)
            return st; // running
        if (t.fail) {
            st.state = lc::TaskState::failed;
            st.reason = t.reason;
        } else {
            st.state = lc::TaskState::completed;
            st.entity = t.result;
        }
        return st;
    }
    void release(lc::HostTask task) noexcept override {
        ++calls_.release;
        auto it = tasks_.find(task.id);
        if (it == tasks_.end()) {
            ++calls_.release_violations; // released twice or never issued
            return;
        }
        if (!it->second.settled)
            ++calls_.release_violations; // released while running: undefined in the real host
        tasks_.erase(it);
    }
    bool exists(lc::HostEntity entity) noexcept override {
        ++calls_.exists;
        return find(entity) != objects_.end();
    }
    lc::DestroyOutcome destroy(lc::HostEntity entity) noexcept override {
        ++calls_.destroy;
        auto it = find(entity);
        if (it == objects_.end())
            return lc::DestroyOutcome::absent;
        if (knobs.destroy_fail_next > 0) {
            --knobs.destroy_fail_next;
            return lc::DestroyOutcome::failed;
        }
        if (knobs.destroy_defer_ticks == k_never)
            return lc::DestroyOutcome::deferred; // indestructible: never actually goes away
        if (knobs.destroy_defer_ticks == 0) {
            objects_.erase(it);
            ++calls_.destroyed;
            return lc::DestroyOutcome::destroyed;
        }
        it->second.gone_at = frame_ + knobs.destroy_defer_ticks;
        return lc::DestroyOutcome::deferred;
    }
    void move(lc::HostEntity entity, const msix_rt_entity_state& state) noexcept override {
        ++calls_.move;
        auto it = find(entity);
        if (it != objects_.end())
            it->second.pose = state.pose;
    }

private:
    struct Task {
        std::string archetype;
        msix_rt_pose pose{};
        std::uint64_t complete_at = 0;
        bool fail = false, settled = false;
        msix_rt_result reason = MSIX_RT_E_INTERNAL;
        lc::HostEntity result{};
    };
    /// The object a reference names: by slot, and by generation unless the host has none.
    std::map<std::uint64_t, Object>::iterator find(lc::HostEntity e) noexcept {
        auto it = objects_.find(e.a);
        if (it != objects_.end() && !knobs.recycle_without_generation && it->second.generation != e.b)
            return objects_.end();
        return it;
    }
    std::map<std::uint64_t, Task> tasks_;
    std::map<std::uint64_t, Object> objects_; // slot -> object
    Calls calls_;
    std::uint64_t frame_ = 0, next_task_ = 0, next_generation_ = 0, world_ = 1;
};

} // namespace msix::rt::example
