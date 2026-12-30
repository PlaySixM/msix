// MSix runtime SDK: asynchronous remote-entity lifecycle (header-only, C++20, no OS dependency).
//
// msix.entity.remote is synchronous at the ABI: create returns a handle at once and the
// provider may materialise the application object later (ABI_SPECIFICATION.md §7.3, pending
// creations, bounded by E_QUEUE_FULL). Many applications create objects through asynchronous
// requests on a script thread, with these properties (docs/runtime/ENTITY_LIFECYCLE.md):
//
//   - a request yields a task; the object appears when the task completes, frames later;
//   - a running task is kept alive by its owner and may not be released until it has
//     completed or failed; releasing a running task is undefined behaviour in the host;
//   - a request that outlives its owner (timeout, world change, plugin unload) can still
//     complete and leave an object nobody owns;
//   - destruction is a request as well: the object may linger for a frame, and the only
//     postcondition the host offers is an existence check.
//
// EntityLifecycle owns every request from reservation to settlement so that
//   - each request materialises at most once and is reported to its owner at most once;
//   - a cancelled or timed-out request keeps its task until the task settles, and an object
//     that appears late is destroyed exactly once (no orphan, no duplicate);
//   - every destruction is confirmed by an existence check, retried, and finally reported
//     (retire_failed) rather than assumed;
//   - world loss and shutdown cancel everything, and whatever cannot be settled yet is
//     listed by unsettled() for a successor to adopt(), never dropped.
//
// Threading: single-threaded. Call every function from the one thread that may touch the
// host (for a script-hook host, the script fiber). The host is reached only through
// HostEntityOps; the owner is never called back: events queue up and are taken with
// take_events(). pk::AsyncEntityBackend (async_entity_backend.hpp) connects it to the kit.
#pragma once

#include "msix/runtime/msix_rt_abi.h"
#include "msix/runtime/sdk/errors.hpp"

#include <cstdint>
#include <deque>
#include <map>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace msix::rt::lifecycle {

// ---- host primitive contract -----------------------------------------------------------------

/// An in-flight creation request in the host. Zero is "no task".
struct HostTask {
    std::uint64_t id = 0;
    [[nodiscard]] explicit operator bool() const noexcept { return id != 0; }
};

/// An application object reference as the host represents it (two 64-bit cells cover a
/// 16-byte script reference as well as a plain integer id). All zero is "none".
struct HostEntity {
    std::uint64_t a = 0, b = 0;
    [[nodiscard]] bool valid() const noexcept { return a != 0 || b != 0; }
    friend bool operator==(const HostEntity& x, const HostEntity& y) noexcept { return x.a == y.a && x.b == y.b; }
    friend bool operator!=(const HostEntity& x, const HostEntity& y) noexcept { return !(x == y); }
};

enum class TaskState : std::uint32_t { running = 0, completed = 1, failed = 2 };

struct TaskStatus {
    TaskState state = TaskState::running;
    HostEntity entity{};                        ///< completed: the created object
    msix_rt_result reason = MSIX_RT_E_INTERNAL; ///< failed: the host's reason (negative)
};

enum class DestroyOutcome : std::uint32_t {
    destroyed = 0, ///< the host reports the object gone (still confirmed with exists())
    absent = 1,    ///< there was no such object (already gone)
    deferred = 2,  ///< destruction requested; the object disappears in a later frame
    failed = 3,    ///< the host refused; the object still exists; may be retried
};

/// What a host must provide for owned remote entities: an interruption-safe asynchronous
/// creation (begin / poll / release) and a typed retirement with an observable postcondition
/// (destroy / exists). Every function is called on the lifecycle's thread and must not throw.
///
/// Contract:
///   begin_create  submits a request and returns at once. A failure status means nothing
///                 was created (the host must not create an object after refusing).
///   poll          reports the task's state. A completed task carries a valid entity; a
///                 failed task carries a reason. After completed/failed the state is stable
///                 until release.
///   release       lets the host drop its bookkeeping for a task. Called exactly once per task
///                 and only after poll reported completed or failed, never while running.
///   exists        checked read-back: whether the object is currently present in the world.
///   destroy       requests destruction of an object this lifecycle owns. The lifecycle
///                 confirms with exists() and retries after `deferred` or `failed`.
///   move          applies a presented state to a live object (application units).
///
/// Two more rules: the implementation never calls back into the lifecycle from these
/// functions (the lifecycle holds iterators across them), and a reference the host recycles
/// for a new object must not make exists() report the old one: carry a generation in
/// HostEntity::b or check identity inside the host. A destroy retry on a recycled reference
/// would otherwise destroy the new occupant.
class HostEntityOps {
public:
    virtual ~HostEntityOps() = default;
    [[nodiscard]] virtual Result<HostTask> begin_create(std::string_view archetype, const msix_rt_pose& pose,
                                                        std::uint64_t asset) noexcept = 0;
    [[nodiscard]] virtual TaskStatus poll(HostTask task) noexcept = 0;
    virtual void release(HostTask task) noexcept = 0;
    [[nodiscard]] virtual bool exists(HostEntity entity) noexcept = 0;
    [[nodiscard]] virtual DestroyOutcome destroy(HostEntity entity) noexcept = 0;
    virtual void move(HostEntity entity, const msix_rt_entity_state& state) noexcept = 0;
};

// ---- configuration, phases, events --------------------------------------------------------------

struct Limits {
    std::uint32_t max_live = 256;            ///< owned requests at once (queued + in flight + live)
    std::uint32_t max_in_flight = 4;         ///< host tasks running for owned requests at once
    std::uint32_t max_queued = 64;           ///< reservations waiting for dispatch
    std::uint32_t dispatch_per_tick = 2;     ///< begin_create calls per tick
    std::uint32_t creation_timeout_ticks = 300; ///< 0 = wait forever; else the owner is told the
                                                ///< request is lost and the task keeps settling
    std::uint32_t destroy_retry_ticks = 30;  ///< ticks between destroy attempts while the object exists
    std::uint32_t destroy_attempts = 4;      ///< attempts before the object is reported unretirable
    std::uint32_t liveness_check_ticks = 30; ///< 0 = never; else every n ticks each live object is checked
    /// reserve() refuses a second owned request carrying the same non-zero key
    /// (E_INVALID_ARGUMENT). Off by default: ABI §7.3 keeps consumer_key opaque to the
    /// provider, so enable it only for a consumer known to pass one unique key per object.
    bool refuse_duplicate_keys = false;
};

/// Where a request is. `none`: unknown id (never issued, or already settled and forgotten).
enum class Phase : std::uint32_t {
    none = 0,
    queued = 1,    ///< reserved, not yet submitted to the host
    in_flight = 2, ///< host task running; the owner waits for materialisation
    live = 3,      ///< the object exists and is owned
    settling = 4,  ///< owner gone (cancel, timeout); the task is kept until it completes or fails
    retiring = 5,  ///< destruction requested; waiting for exists() to turn false
};

enum class LossReason : std::uint32_t {
    host_refused = 0, ///< begin_create failed: nothing was created
    host_failed = 1,  ///< the task failed: nothing was created
    timed_out = 2,    ///< no completion within creation_timeout_ticks; the task is still tracked
    vanished = 3,     ///< a live object disappeared on the host's initiative
};

struct Event {
    enum class Kind : std::uint32_t {
        materialized = 0,  ///< the owned request's object exists; `entity` is set
        lost = 1,          ///< the owned request will not materialise (or its object is gone)
        retired = 2,       ///< an object is confirmed gone (owner cancel, late completion, adopt)
        retire_failed = 3, ///< destroy_attempts exhausted; the object still exists (unretirable)
    };
    Kind kind = Kind::materialized;
    std::uint64_t request = 0;
    HostEntity entity{};
    LossReason reason = LossReason::host_refused; ///< lost only
    msix_rt_result host_reason = MSIX_RT_OK;      ///< lost with host_refused / host_failed
};

struct Counters {
    std::uint64_t reserved = 0, dispatched = 0, materialized = 0;
    std::uint64_t lost_host_refused = 0, lost_host_failed = 0, lost_timed_out = 0, lost_vanished = 0;
    std::uint64_t cancelled_before_dispatch = 0, late_completions = 0, destroyed = 0, retire_failed = 0;
    std::uint64_t tasks_released = 0, events_dropped = 0, duplicate_keys_refused = 0;
};

struct Snapshot {
    std::uint32_t queued = 0, in_flight = 0, live = 0, settling = 0, retiring = 0;
};

/// What a lifecycle still holds when its owner goes away: hand it to a successor's adopt().
struct Unsettled {
    std::vector<HostTask> running;        ///< tasks that may still complete (in flight or settling)
    std::vector<HostEntity> existing;     ///< objects believed to exist (live or retiring)
    std::vector<HostEntity> unretirable;  ///< objects whose destruction failed repeatedly
};

// ---- the lifecycle -------------------------------------------------------------------------------

class EntityLifecycle {
public:
    /// May allocate (event storage); construct it before the host runs, not in a noexcept path.
    explicit EntityLifecycle(HostEntityOps& ops, Limits limits = {}) : ops_(ops), limits_(limits) {
        events_.reserve(std::size_t(limits_.max_live) * 2 + 16);
    }
    EntityLifecycle(const EntityLifecycle&) = delete;
    EntityLifecycle& operator=(const EntityLifecycle&) = delete;

    // ---- owner operations ----

    /// Reserves a request and queues it for dispatch. Returns its id (non-zero, never reused).
    /// `key` (0 = none) is the owner's identity for this object; with
    /// Limits::refuse_duplicate_keys a second reservation whose key already has an owned
    /// request is refused (E_INVALID_ARGUMENT). E_CAPACITY at max_live, E_QUEUE_FULL at max_queued.
    [[nodiscard]] Result<std::uint64_t> reserve(std::string_view archetype, const msix_rt_pose& pose,
                                                std::uint64_t asset = 0, std::uint64_t key = 0) noexcept {
        if (archetype.empty())
            return Status(Errc::invalid_argument, "reserve: empty archetype");
        const bool keyed = key != 0 && limits_.refuse_duplicate_keys;
        if (keyed && by_key_.count(key) != 0) {
            ++counters_.duplicate_keys_refused;
            return Status(Errc::invalid_argument, "reserve: key already has an owned request");
        }
        if (owned_ >= limits_.max_live)
            return Status(Errc::capacity, "reserve: max_live");
        if (queue_.size() >= limits_.max_queued)
            return Status(Errc::queue_full, "reserve: max_queued");
        const std::uint64_t id = next_id_ + 1;
        try {
            Entry e;
            e.id = id;
            e.key = key;
            e.asset = asset;
            e.archetype.assign(archetype);
            e.pose = pose;
            e.phase = Phase::queued;
            auto [it, inserted] = entries_.emplace(id, std::move(e));
            (void)inserted;
            try {
                queue_.push_back(id);
                if (keyed)
                    by_key_.emplace(key, id);
            } catch (...) {
                if (!queue_.empty() && queue_.back() == id)
                    queue_.pop_back();
                entries_.erase(it);
                throw;
            }
        } catch (...) {
            return Status(Errc::out_of_memory, "reserve");
        }
        next_id_ = id;
        ++owned_;
        ++counters_.reserved;
        return id;
    }

    /// Records the latest presented state. A queued request is created at this pose; an
    /// in-flight one receives it on materialisation; a live object is moved now.
    void move(std::uint64_t request, const msix_rt_entity_state& state) noexcept {
        auto it = entries_.find(request);
        if (it == entries_.end() || !it->second.owned)
            return;
        Entry& e = it->second;
        e.has_state = true;
        e.last = state;
        e.pose = state.pose;
        if (e.phase == Phase::live)
            ops_.move(e.entity, state);
    }

    /// The owner no longer wants the object. Idempotent; unknown ids are ignored. A queued
    /// request is dropped without a host call; an in-flight one settles in the background
    /// (its late object is destroyed); a live object is destroyed and confirmed over the
    /// following ticks. After this call `request` gets no further materialized or lost
    /// event; the object's fate is still reported as retired or retire_failed.
    void cancel(std::uint64_t request) noexcept {
        auto it = entries_.find(request);
        if (it == entries_.end() || !it->second.owned)
            return;
        disown(it->second);
        switch (it->second.phase) {
        case Phase::queued:
            unqueue(request);
            ++counters_.cancelled_before_dispatch;
            entries_.erase(it);
            return;
        case Phase::in_flight:
            it->second.phase = Phase::settling;
            --in_flight_;
            return;
        case Phase::live:
            start_retire(it);
            return;
        default:
            return;
        }
    }

    /// Cancels every owned request: on world loss (while the old world's objects can still be
    /// destroyed) and on shutdown. Keep ticking afterwards until idle(), or hand unsettled()
    /// to a successor.
    void cancel_all() noexcept {
        std::vector<std::uint64_t> ids;
        if (!collect_ids(ids, [](const Entry& e) { return e.owned; }))
            return; // out of memory: cancel one by one on later calls
        for (auto id : ids)
            cancel(id);
    }

    /// One host frame: dispatches queued requests, polls tasks, confirms destructions and
    /// checks liveness. Queues events for take_events().
    void tick() noexcept {
        ++now_;
        dispatch();
        poll_tasks();
        retire_pass();
        liveness_pass();
    }

    /// Moves the queued events into `out` (cleared first). Never throws; never drops events.
    void take_events(std::vector<Event>& out) noexcept {
        out.clear();
        out.swap(events_);
    }
    /// Convenience: returns the queued events (allocates).
    [[nodiscard]] std::vector<Event> take_events() {
        std::vector<Event> out;
        take_events(out);
        return out;
    }

    // ---- inspection ----

    [[nodiscard]] Phase phase(std::uint64_t request) const noexcept {
        auto it = entries_.find(request);
        return it == entries_.end() ? Phase::none : it->second.phase;
    }
    /// The live object of an owned request, if it has materialised.
    [[nodiscard]] std::optional<HostEntity> entity(std::uint64_t request) const noexcept {
        auto it = entries_.find(request);
        if (it == entries_.end() || !it->second.owned || it->second.phase != Phase::live)
            return std::nullopt;
        return it->second.entity;
    }
    [[nodiscard]] bool idle() const noexcept { return entries_.empty(); }
    [[nodiscard]] std::uint64_t now() const noexcept { return now_; }
    [[nodiscard]] const Limits& limits() const noexcept { return limits_; }
    [[nodiscard]] const Counters& counters() const noexcept { return counters_; }
    [[nodiscard]] Snapshot snapshot() const noexcept {
        Snapshot s;
        for (const auto& [id, e] : entries_) {
            switch (e.phase) {
            case Phase::queued: ++s.queued; break;
            case Phase::in_flight: ++s.in_flight; break;
            case Phase::live: ++s.live; break;
            case Phase::settling: ++s.settling; break;
            case Phase::retiring: ++s.retiring; break;
            default: break;
            }
        }
        return s;
    }
    /// Everything a successor must settle if this instance is abandoned now.
    [[nodiscard]] Unsettled unsettled() const {
        Unsettled u;
        for (const auto& [id, e] : entries_) {
            if (e.phase == Phase::in_flight || e.phase == Phase::settling)
                u.running.push_back(e.task);
            else if (e.phase == Phase::live || e.phase == Phase::retiring)
                u.existing.push_back(e.entity);
        }
        u.unretirable = unretirable_;
        return u;
    }
    /// Takes over tasks and objects from a predecessor (same host, e.g. after a plugin reload
    /// with a resident request table): tasks settle, objects are destroyed and confirmed,
    /// previously unretirable objects get a fresh set of attempts. The predecessor must have
    /// stopped ticking (two owners would release one task twice). Returns how many items were
    /// adopted; on allocation failure it stops early, and the caller retries with the rest.
    std::size_t adopt(const Unsettled& u) noexcept {
        std::size_t adopted = 0;
        for (const auto& t : u.running) {
            if (!t)
                continue;
            if (!adopt_task(t))
                return adopted;
            ++adopted;
        }
        auto adopt_entity = [&](HostEntity h) noexcept {
            if (!h.valid())
                return true;
            try {
                Entry e;
                e.id = next_id_ + 1;
                e.phase = Phase::live; // start_retire moves it to retiring and issues destroy
                e.owned = false;
                e.entity = h;
                auto [it, inserted] = entries_.emplace(e.id, std::move(e));
                (void)inserted;
                ++next_id_;
                start_retire(it);
                return true;
            } catch (...) {
                return false;
            }
        };
        for (const auto& h : u.existing) {
            if (!adopt_entity(h))
                return adopted;
            ++adopted;
        }
        for (const auto& h : u.unretirable) {
            if (!adopt_entity(h))
                return adopted;
            ++adopted;
        }
        return adopted;
    }

private:
    struct Entry {
        std::uint64_t id = 0, key = 0, asset = 0;
        std::string archetype;
        msix_rt_pose pose{};
        Phase phase = Phase::queued;
        bool owned = true;
        HostTask task{};
        HostEntity entity{};
        bool has_state = false;
        msix_rt_entity_state last{};
        std::uint64_t dispatched_at = 0, destroy_at = 0;
        std::uint32_t destroy_attempts = 0;
    };
    using Map = std::map<std::uint64_t, Entry>;

    void emit(Event e) noexcept {
        try {
            events_.push_back(e);
        } catch (...) {
            ++counters_.events_dropped;
        }
    }
    /// A running task nobody owns: settle it in the background (never abandon a task).
    [[nodiscard]] bool adopt_task(HostTask t) noexcept {
        try {
            Entry e;
            e.id = next_id_ + 1;
            e.phase = Phase::settling;
            e.owned = false;
            e.task = t;
            entries_.emplace(e.id, std::move(e));
            ++next_id_;
            return true;
        } catch (...) {
            return false;
        }
    }
    /// A retiring reference that a live owned object now carries was recycled by the host:
    /// the old object is gone, and a destroy retry would hit the new occupant.
    [[nodiscard]] bool reference_reassigned(const Entry& retiring) const noexcept {
        for (const auto& [id, e] : entries_)
            if (e.phase == Phase::live && e.owned && e.entity == retiring.entity)
                return true;
        return false;
    }
    template <typename Pred>
    [[nodiscard]] bool collect_ids(std::vector<std::uint64_t>& ids, Pred pred) const noexcept {
        try {
            ids.clear();
            ids.reserve(entries_.size());
            for (const auto& [id, e] : entries_)
                if (pred(e))
                    ids.push_back(id);
            return true;
        } catch (...) {
            return false;
        }
    }
    void disown(Entry& e) noexcept {
        if (!e.owned)
            return;
        e.owned = false;
        --owned_;
        if (e.key != 0) {
            auto k = by_key_.find(e.key);
            if (k != by_key_.end() && k->second == e.id)
                by_key_.erase(k);
        }
    }
    void unqueue(std::uint64_t id) noexcept {
        for (auto it = queue_.begin(); it != queue_.end(); ++it)
            if (*it == id) {
                queue_.erase(it);
                return;
            }
    }
    /// Phase live -> retiring with the first destroy attempt; may settle at once.
    void start_retire(Map::iterator it) noexcept {
        Entry& e = it->second;
        e.phase = Phase::retiring;
        e.destroy_attempts = 0;
        attempt_destroy(it);
    }
    /// One destroy attempt; erases the entry when the object is confirmed gone.
    void attempt_destroy(Map::iterator it) noexcept {
        Entry& e = it->second;
        const DestroyOutcome outcome = ops_.destroy(e.entity);
        ++e.destroy_attempts;
        e.destroy_at = now_;
        if (outcome == DestroyOutcome::absent || !ops_.exists(e.entity))
            finish_retire(it);
    }
    void finish_retire(Map::iterator it) noexcept {
        ++counters_.destroyed;
        emit(Event{Event::Kind::retired, it->second.id, it->second.entity, LossReason::host_refused, MSIX_RT_OK});
        entries_.erase(it);
    }
    void lose(Map::iterator it, LossReason reason, msix_rt_result host_reason) noexcept {
        Entry& e = it->second;
        switch (reason) {
        case LossReason::host_refused: ++counters_.lost_host_refused; break;
        case LossReason::host_failed: ++counters_.lost_host_failed; break;
        case LossReason::timed_out: ++counters_.lost_timed_out; break;
        case LossReason::vanished: ++counters_.lost_vanished; break;
        }
        emit(Event{Event::Kind::lost, e.id, {}, reason, host_reason});
        disown(e);
    }

    void dispatch() noexcept {
        std::uint32_t budget = limits_.dispatch_per_tick;
        while (budget > 0 && !queue_.empty() && in_flight_ < limits_.max_in_flight) {
            const std::uint64_t id = queue_.front();
            queue_.pop_front();
            auto it = entries_.find(id);
            if (it == entries_.end() || it->second.phase != Phase::queued || !it->second.owned)
                continue; // defensive: cancel() unqueues, so this does not happen
            --budget;
            ++counters_.dispatched;
            // The host must not call back into the lifecycle (HostEntityOps contract); should
            // it still cancel this request from begin_create, the entry is re-found afterwards
            // and a task it returned is settled rather than abandoned.
            const Entry& queued = it->second;
            auto task = ops_.begin_create(queued.archetype, queued.pose, queued.asset);
            it = entries_.find(id);
            if (it == entries_.end() || it->second.phase != Phase::queued) {
                if (task && task->id && !adopt_task(*task))
                    ++counters_.events_dropped; // out of memory: the task is lost to us
                continue;
            }
            Entry& e = it->second;
            if (!task || !task->id) {
                lose(it, LossReason::host_refused, task ? MSIX_RT_E_INTERNAL : task.status().code());
                entries_.erase(it);
                continue;
            }
            e.task = *task;
            e.phase = Phase::in_flight;
            e.dispatched_at = now_;
            ++in_flight_;
        }
    }

    void poll_tasks() noexcept {
        std::vector<std::uint64_t> ids;
        if (!collect_ids(ids, [](const Entry& e) { return e.phase == Phase::in_flight || e.phase == Phase::settling; }))
            return;
        for (auto id : ids) {
            auto it = entries_.find(id);
            if (it == entries_.end())
                continue;
            Entry& e = it->second;
            const TaskStatus st = ops_.poll(e.task);
            if (st.state == TaskState::running) {
                if (e.phase == Phase::in_flight && limits_.creation_timeout_ticks != 0 &&
                    now_ - e.dispatched_at >= limits_.creation_timeout_ticks) {
                    lose(it, LossReason::timed_out, MSIX_RT_OK);
                    e.phase = Phase::settling; // the task is still ours to settle
                    --in_flight_;
                }
                continue;
            }
            // completed or failed: the host's state is stable; release exactly once.
            ops_.release(e.task);
            ++counters_.tasks_released;
            e.task = {};
            const bool was_owned = e.phase == Phase::in_flight;
            if (was_owned)
                --in_flight_;
            if (st.state != TaskState::completed || !st.entity.valid()) {
                if (was_owned)
                    lose(it, LossReason::host_failed, st.reason < 0 ? st.reason : MSIX_RT_E_INTERNAL);
                entries_.erase(it);
                continue;
            }
            e.entity = st.entity;
            if (!ops_.exists(e.entity)) {
                // Completed, but the object is already gone (host removed it at once): nothing
                // to own or destroy. Owned: report it lost now rather than at the next check.
                if (was_owned)
                    lose(it, LossReason::vanished, MSIX_RT_E_NOT_FOUND);
                entries_.erase(it);
                continue;
            }
            if (was_owned) {
                e.phase = Phase::live;
                ++counters_.materialized;
                if (e.has_state)
                    ops_.move(e.entity, e.last);
                emit(Event{Event::Kind::materialized, e.id, e.entity, LossReason::host_refused, MSIX_RT_OK});
            } else {
                ++counters_.late_completions; // nobody wants it any more: destroy it exactly once
                start_retire(it);
            }
        }
    }

    void retire_pass() noexcept {
        std::vector<std::uint64_t> ids;
        if (!collect_ids(ids, [](const Entry& e) { return e.phase == Phase::retiring; }))
            return;
        for (auto id : ids) {
            auto it = entries_.find(id);
            if (it == entries_.end())
                continue;
            Entry& e = it->second;
            if (e.destroy_at == now_)
                continue; // attempted this tick (cancel inside this frame); confirm next tick
            if (!ops_.exists(e.entity) || reference_reassigned(e)) {
                finish_retire(it);
                continue;
            }
            if (now_ - e.destroy_at < limits_.destroy_retry_ticks)
                continue;
            if (e.destroy_attempts >= limits_.destroy_attempts) {
                ++counters_.retire_failed;
                emit(Event{Event::Kind::retire_failed, e.id, e.entity, LossReason::host_refused, MSIX_RT_OK});
                try {
                    unretirable_.push_back(e.entity);
                } catch (...) {
                    ++counters_.events_dropped;
                }
                entries_.erase(it);
                continue;
            }
            attempt_destroy(it);
        }
    }

    void liveness_pass() noexcept {
        if (limits_.liveness_check_ticks == 0 || now_ % limits_.liveness_check_ticks != 0)
            return;
        std::vector<std::uint64_t> ids;
        if (!collect_ids(ids, [](const Entry& e) { return e.phase == Phase::live && e.owned; }))
            return;
        for (auto id : ids) {
            auto it = entries_.find(id);
            if (it == entries_.end())
                continue;
            if (ops_.exists(it->second.entity))
                continue;
            lose(it, LossReason::vanished, MSIX_RT_E_NOT_FOUND);
            entries_.erase(it);
        }
    }

    HostEntityOps& ops_;
    Limits limits_;
    Map entries_;
    std::deque<std::uint64_t> queue_;
    std::unordered_map<std::uint64_t, std::uint64_t> by_key_; // owner key -> owned request
    std::vector<Event> events_;
    std::vector<HostEntity> unretirable_;
    Counters counters_;
    std::uint64_t next_id_ = 0, now_ = 0;
    std::uint32_t owned_ = 0, in_flight_ = 0;
};

} // namespace msix::rt::lifecycle
