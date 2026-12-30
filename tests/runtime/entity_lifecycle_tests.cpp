// Tests for the asynchronous remote-entity lifecycle (sdk/entity_lifecycle.hpp) and its kit
// backend (sdk/async_entity_backend.hpp), against the simulated asynchronous host of the
// async example provider. Part A drives the lifecycle directly; part B loads the example
// provider DLL through the consumer SDK and checks the whole chain, including what the
// consumer observes (pending handles, on_entity_lost) against the host's ground truth.
//
// Usage: msix_rt_entity_lifecycle_tests [<absolute path to msix_rt_example_async_provider.dll>]
//
// Frame convention used by every count below: run(n) performs n host frames, each one
// host.frame() then lifecycle.tick(). A request reserved between runs is dispatched in the
// next tick, and ScriptedHost completes a task at (host frame of begin_create + latency),
// i.e. a default-latency request dispatched in frame 1 completes in frame 4.
#include "../../examples/runtime/async_provider/scripted_host.hpp"
#include "../../examples/runtime/async_provider/scripted_host_api.h"
#include "msix/runtime/msix_rt_abi_testing.h"
#include "msix/runtime/sdk/consumer.hpp"
#include "msix/runtime/sdk/entity_lifecycle.hpp"

#include <crtdbg.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace lc = msix::rt::lifecycle;
using msix::rt::example::ScriptedHost;

namespace {

bool same_handle(msix_rt_entity_handle a, msix_rt_entity_handle b) { return a.world == b.world && a.slot == b.slot; }

int g_failures = 0;
int g_checks = 0;
void check(bool ok, const char* what, int line) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "FAILED entity_lifecycle_tests.cpp:%d: %s\n", line, what);
    }
}
#define CHECK(e) check(static_cast<bool>(e), #e, __LINE__)

msix_rt_pose pose_at(double x) { return msix::rt::make_pose(x, 0.0, 0.0); }
msix_rt_entity_state state_at(double x) { return msix::rt::make_state({}, pose_at(x)); }

/// Drains events and counts them per kind for one request.
struct Tally {
    int materialized = 0, lost = 0, retired = 0, retire_failed = 0;
    lc::LossReason last_loss = lc::LossReason::host_refused;
    msix_rt_result last_host_reason = MSIX_RT_OK;
    lc::HostEntity entity{};
};
struct Collector {
    std::vector<lc::Event> all;
    void drain(lc::EntityLifecycle& l) {
        auto ev = l.take_events();
        all.insert(all.end(), ev.begin(), ev.end());
    }
    Tally of(std::uint64_t request) const {
        Tally t;
        for (const auto& e : all) {
            if (e.request != request)
                continue;
            switch (e.kind) {
            case lc::Event::Kind::materialized: ++t.materialized; t.entity = e.entity; break;
            case lc::Event::Kind::lost: ++t.lost; t.last_loss = e.reason; t.last_host_reason = e.host_reason; break;
            case lc::Event::Kind::retired: ++t.retired; break;
            case lc::Event::Kind::retire_failed: ++t.retire_failed; break;
            }
        }
        return t;
    }
};

void run(ScriptedHost& host, lc::EntityLifecycle& l, Collector& c, int ticks) {
    for (int i = 0; i < ticks; ++i) {
        host.frame();
        l.tick();
        c.drain(l);
    }
}

// ---- part A: the lifecycle against the scripted host -----------------------------------------------

void test_create_and_track() {
    ScriptedHost host;
    lc::Limits lim;
    lc::EntityLifecycle l(host, lim);
    Collector c;
    auto r = l.reserve("msix.example.ped", pose_at(1.0), 0, 42);
    CHECK(r && *r == 1);
    CHECK(l.phase(*r) == lc::Phase::queued);
    CHECK(host.calls().begin_create == 0); // nothing reaches the host before a tick
    l.move(*r, state_at(2.0));            // a queued request is created at the latest pose
    run(host, l, c, 1);
    CHECK(l.phase(*r) == lc::Phase::in_flight);
    CHECK(host.calls().begin_create == 1);
    CHECK(l.snapshot().in_flight == 1 && l.snapshot().queued == 0);
    l.move(*r, state_at(3.0)); // buffered: applied on materialisation
    CHECK(host.calls().move == 0);
    run(host, l, c, 3);
    auto t = c.of(*r);
    CHECK(t.materialized == 1 && t.lost == 0);
    CHECK(l.phase(*r) == lc::Phase::live);
    CHECK(l.entity(*r).has_value() && l.entity(*r)->valid());
    CHECK(host.objects_alive() == 1);
    CHECK(host.calls().move == 1 && host.objects().begin()->second.pose.position.x == 3.0);
    CHECK(host.calls().release == 1 && host.calls().release_violations == 0 && host.tasks_held() == 0);
    l.move(*r, state_at(4.0));
    CHECK(host.calls().move == 2 && host.objects().begin()->second.pose.position.x == 4.0);
    run(host, l, c, 50);
    CHECK(c.of(*r).materialized == 1); // reported once
    CHECK(l.counters().materialized == 1 && l.counters().reserved == 1 && l.counters().dispatched == 1);
    l.cancel(*r);
    CHECK(host.calls().destroy == 1);
    CHECK(l.phase(*r) == lc::Phase::retiring); // deferred by the host: confirmed next tick
    run(host, l, c, 2);
    CHECK(l.idle() && host.objects_alive() == 0 && c.of(*r).retired == 1);
    CHECK(l.counters().destroyed == 1);
}

void test_ids_unique_and_monotonic() {
    ScriptedHost host;
    lc::EntityLifecycle l(host);
    Collector c;
    std::vector<std::uint64_t> ids;
    for (int i = 0; i < 10; ++i) {
        auto r = l.reserve("sixm.marker", pose_at(i));
        CHECK(r);
        ids.push_back(*r);
    }
    for (std::size_t i = 0; i < ids.size(); ++i)
        CHECK(ids[i] == i + 1);
    l.cancel_all();
    CHECK(l.idle() && l.counters().cancelled_before_dispatch == 10);
    auto r = l.reserve("sixm.marker", pose_at(0));
    CHECK(r && *r == 11); // never reused
}

void test_dispatch_limits() {
    ScriptedHost host;
    host.knobs.latency_ticks = 100;
    lc::Limits lim;
    lim.max_in_flight = 2;
    lim.dispatch_per_tick = 1;
    lim.max_queued = 3;
    lim.max_live = 5;
    lc::EntityLifecycle l(host, lim);
    Collector c;
    std::vector<std::uint64_t> ids;
    for (int i = 0; i < 3; ++i) {
        auto r = l.reserve("sixm.marker", pose_at(i));
        CHECK(r);
        ids.push_back(*r);
    }
    auto full = l.reserve("sixm.marker", pose_at(9));
    CHECK(!full && full.status() == msix::rt::Errc::queue_full);
    run(host, l, c, 1);
    CHECK(l.snapshot().in_flight == 1 && l.snapshot().queued == 2); // one per tick
    run(host, l, c, 1);
    CHECK(l.snapshot().in_flight == 2 && l.snapshot().queued == 1);
    run(host, l, c, 5);
    CHECK(l.snapshot().in_flight == 2 && l.snapshot().queued == 1); // max_in_flight holds
    // max_live counts queued + in flight + live
    auto r4 = l.reserve("sixm.marker", pose_at(4));
    auto r5 = l.reserve("sixm.marker", pose_at(5));
    CHECK(r4 && r5);
    auto over = l.reserve("sixm.marker", pose_at(6));
    CHECK(!over && over.status() == msix::rt::Errc::capacity);
    l.cancel_all();
    CHECK(l.snapshot().settling == 2 && l.snapshot().queued == 0);
    run(host, l, c, 200);
    CHECK(l.idle() && host.objects_alive() == 0 && host.calls().release_violations == 0);
    CHECK(l.counters().late_completions == 2 && l.counters().destroyed == 2);
}

void test_cancel_before_dispatch() {
    ScriptedHost host;
    lc::EntityLifecycle l(host);
    Collector c;
    auto r = l.reserve("sixm.marker", pose_at(0), 0, 7);
    CHECK(r);
    l.cancel(*r);
    l.cancel(*r); // idempotent
    CHECK(l.idle() && host.calls().begin_create == 0 && l.counters().cancelled_before_dispatch == 1);
    run(host, l, c, 3);
    CHECK(c.all.empty());
    auto again = l.reserve("sixm.marker", pose_at(0), 0, 7); // the key is free again
    CHECK(again);
}

void test_cancel_in_flight_destroys_late_completion() {
    ScriptedHost host;
    host.knobs.latency_ticks = 5;
    lc::EntityLifecycle l(host);
    Collector c;
    auto r = l.reserve("msix.example.ped", pose_at(0));
    run(host, l, c, 1);
    CHECK(l.phase(*r) == lc::Phase::in_flight);
    l.cancel(*r);
    CHECK(l.phase(*r) == lc::Phase::settling);
    CHECK(host.calls().release == 0); // a running task is never released
    run(host, l, c, 4);                // host frames 2..5: the task (due at frame 6) is still running
    CHECK(host.objects_alive() == 0 && host.calls().release == 0);
    run(host, l, c, 1); // frame 6 completes: the object appears and is destroyed in the same tick
    CHECK(host.calls().release == 1 && host.calls().release_violations == 0);
    CHECK(host.calls().destroy == 1);
    CHECK(l.phase(*r) == lc::Phase::retiring);
    run(host, l, c, 2);
    CHECK(l.idle() && host.objects_alive() == 0);
    auto t = c.of(*r);
    CHECK(t.materialized == 0 && t.lost == 0 && t.retired == 1); // the owner hears nothing after cancel
    CHECK(l.counters().late_completions == 1 && l.counters().destroyed == 1);
}

void test_timeout_reports_once_and_keeps_task() {
    ScriptedHost host;
    host.knobs.latency_ticks = 20;
    lc::Limits lim;
    lim.creation_timeout_ticks = 5;
    lc::EntityLifecycle l(host, lim);
    Collector c;
    auto r = l.reserve("msix.example.ped", pose_at(0), 0, 11);
    run(host, l, c, 6); // dispatched at tick 1, times out at tick 6
    auto t = c.of(*r);
    CHECK(t.lost == 1 && t.last_loss == lc::LossReason::timed_out);
    CHECK(l.phase(*r) == lc::Phase::settling);
    CHECK(host.calls().release == 0 && host.calls().release_violations == 0);
    // The owner may retry under the same key: the lost request no longer owns the key.
    host.knobs.next_latency = 2; // the retry completes within the timeout
    auto retry = l.reserve("msix.example.ped", pose_at(0), 0, 11);
    CHECK(retry && *retry != *r);
    run(host, l, c, 30);
    CHECK(c.of(*r).lost == 1 && c.of(*r).materialized == 0); // still reported once
    CHECK(c.of(*retry).materialized == 1);
    CHECK(host.calls().release == 2 && host.calls().release_violations == 0);
    CHECK(host.objects_alive() == 1); // only the retry's object survives; the late one was destroyed
    CHECK(l.counters().late_completions == 1 && l.counters().lost_timed_out == 1);
    l.cancel_all();
    run(host, l, c, 3);
    CHECK(l.idle() && host.objects_alive() == 0);
}

void test_timeout_zero_waits() {
    ScriptedHost host;
    host.knobs.latency_ticks = 50;
    lc::Limits lim;
    lim.creation_timeout_ticks = 0;
    lc::EntityLifecycle l(host, lim);
    Collector c;
    auto r = l.reserve("sixm.marker", pose_at(0));
    run(host, l, c, 49);
    CHECK(c.all.empty() && l.phase(*r) == lc::Phase::in_flight);
    run(host, l, c, 2);
    CHECK(c.of(*r).materialized == 1 && c.of(*r).lost == 0);
}

void test_host_failure_and_refusal() {
    ScriptedHost host;
    lc::EntityLifecycle l(host);
    Collector c;
    host.knobs.fail_next = true;
    host.knobs.fail_reason = MSIX_RT_E_OUT_OF_MEMORY;
    auto a = l.reserve("sixm.marker", pose_at(0));
    run(host, l, c, 5);
    auto ta = c.of(*a);
    CHECK(ta.lost == 1 && ta.last_loss == lc::LossReason::host_failed && ta.last_host_reason == MSIX_RT_E_OUT_OF_MEMORY);
    CHECK(host.calls().release == 1 && host.calls().release_violations == 0);
    CHECK(l.idle() && host.objects_alive() == 0);

    host.knobs.refuse_next = MSIX_RT_E_CAPACITY;
    auto b = l.reserve("sixm.marker", pose_at(0));
    run(host, l, c, 1);
    auto tb = c.of(*b);
    CHECK(tb.lost == 1 && tb.last_loss == lc::LossReason::host_refused && tb.last_host_reason == MSIX_RT_E_CAPACITY);
    CHECK(host.tasks_held() == 0 && l.idle());
    CHECK(l.counters().lost_host_failed == 1 && l.counters().lost_host_refused == 1);
}

void test_duplicate_key_refused() {
    ScriptedHost host;
    lc::Limits lim;
    lim.refuse_duplicate_keys = true; // opt-in: the consumer is known to pass one unique key per object
    lc::EntityLifecycle l(host, lim);
    Collector c;
    auto a = l.reserve("sixm.marker", pose_at(0), 0, 5);
    auto dup = l.reserve("sixm.marker", pose_at(0), 0, 5);
    CHECK(a && !dup && dup.status() == msix::rt::Errc::invalid_argument);
    CHECK(l.counters().duplicate_keys_refused == 1);
    auto other = l.reserve("sixm.marker", pose_at(0), 0, 6);
    CHECK(other);
    auto unkeyed1 = l.reserve("sixm.marker", pose_at(0));
    auto unkeyed2 = l.reserve("sixm.marker", pose_at(0));
    CHECK(unkeyed1 && unkeyed2); // key 0 never collides
    run(host, l, c, 10);
    CHECK(c.of(*a).materialized == 1);
    auto dup2 = l.reserve("sixm.marker", pose_at(0), 0, 5); // still live: still refused
    CHECK(!dup2);
    l.cancel(*a);
    auto after = l.reserve("sixm.marker", pose_at(0), 0, 5); // retiring is not owned: allowed
    CHECK(after);
    l.cancel_all();
    run(host, l, c, 5);
    CHECK(l.idle() && host.objects_alive() == 0);
    // Default: consumer_key stays opaque (ABI §7.3); two creations with one key are two objects.
    ScriptedHost plain;
    lc::EntityLifecycle open(plain);
    Collector c2;
    auto x = open.reserve("sixm.marker", pose_at(0), 0, 5);
    auto y = open.reserve("sixm.marker", pose_at(0), 0, 5);
    CHECK(x && y && open.counters().duplicate_keys_refused == 0);
    run(plain, open, c2, 5);
    CHECK(plain.objects_alive() == 2 && c2.of(*x).materialized == 1 && c2.of(*y).materialized == 1);
}

void test_completed_but_absent() {
    ScriptedHost host;
    lc::EntityLifecycle l(host);
    Collector c;
    host.knobs.vanish_on_completion_next = true; // the object is gone in the frame it appears
    auto r = l.reserve("sixm.marker", pose_at(0));
    run(host, l, c, 5);
    auto t = c.of(*r);
    CHECK(t.lost == 1 && t.last_loss == lc::LossReason::vanished && t.last_host_reason == MSIX_RT_E_NOT_FOUND);
    CHECK(t.materialized == 0 && l.idle());
    CHECK(host.calls().release == 1 && host.calls().destroy == 0 && host.objects_alive() == 0);
    CHECK(l.counters().lost_vanished == 1 && l.counters().materialized == 0);
    // The same for a request nobody owns any more: nothing to destroy, nothing to report.
    auto s = l.reserve("sixm.marker", pose_at(0));
    run(host, l, c, 1);
    l.cancel(*s);
    host.knobs.vanish_on_completion_next = true;
    run(host, l, c, 5);
    CHECK(l.idle() && host.calls().destroy == 0 && host.calls().release == 2);
    CHECK(c.of(*s).lost == 0 && c.of(*s).retired == 0 && c.of(*s).materialized == 0);
}

/// The host frees a slot and gives it to the lifecycle's own next object while the old
/// reference is still retiring (destroy was refused). With generation-bearing references
/// the old one simply no longer exists; without them the lifecycle must notice that a live
/// owned object carries the same reference, and must not destroy it.
void test_retire_with_recycled_reference() {
    for (bool generations : {true, false}) {
        ScriptedHost host;
        host.knobs.recycle_without_generation = !generations;
        lc::Limits lim;
        lim.destroy_retry_ticks = 100;
        lc::EntityLifecycle l(host, lim);
        Collector c;
        auto a = l.reserve("sixm.marker", pose_at(0));
        run(host, l, c, 4); // a is live in slot 1
        CHECK(l.phase(*a) == lc::Phase::live && l.entity(*a) && l.entity(*a)->a == 1);
        const lc::HostEntity ea = *l.entity(*a);
        auto b = l.reserve("sixm.marker", pose_at(1));
        run(host, l, c, 3); // b dispatched in frame 5, due in frame 8; now at frame 7
        CHECK(l.phase(*b) == lc::Phase::in_flight);
        host.knobs.destroy_fail_next = 1;
        l.cancel(*a); // the host refuses: a stays retiring with its reference
        CHECK(l.phase(*a) == lc::Phase::retiring && host.calls().destroy == 1);
        CHECK(host.vanish(ea)); // the host drops the object on its own: slot 1 is free again
        run(host, l, c, 1);     // frame 8: b completes into slot 1; a's retirement is checked after
        CHECK(l.phase(*b) == lc::Phase::live && l.entity(*b) && l.entity(*b)->a == 1);
        CHECK(l.phase(*a) == lc::Phase::none && c.of(*a).retired == 1);
        CHECK(host.objects_alive() == 1 && host.calls().destroy == 1);
        run(host, l, c, 150); // well past destroy_retry_ticks: no retry ever reached b's object
        CHECK(host.objects_alive() == 1 && host.calls().destroy == 1 && l.phase(*b) == lc::Phase::live);
        l.cancel_all();
        run(host, l, c, 3);
        CHECK(l.idle() && host.objects_alive() == 0);
    }
}

void test_retire_confirms_absence() {
    ScriptedHost host;
    host.knobs.destroy_defer_ticks = 3;
    lc::Limits lim;
    lim.destroy_retry_ticks = 10;
    lc::EntityLifecycle l(host, lim);
    Collector c;
    auto r = l.reserve("sixm.marker", pose_at(0));
    run(host, l, c, 5);
    CHECK(l.phase(*r) == lc::Phase::live);
    l.cancel(*r);
    CHECK(host.calls().destroy == 1 && l.phase(*r) == lc::Phase::retiring);
    run(host, l, c, 2);
    CHECK(l.phase(*r) == lc::Phase::retiring && host.objects_alive() == 1); // not yet gone
    CHECK(host.calls().destroy == 1);                                         // no retry before destroy_retry_ticks
    run(host, l, c, 2);
    CHECK(l.idle() && host.objects_alive() == 0 && c.of(*r).retired == 1);
    CHECK(host.calls().destroy == 1 && l.counters().destroyed == 1);
}

void test_retire_retries_then_reports_unretirable() {
    ScriptedHost host;
    host.knobs.destroy_defer_ticks = ScriptedHost::k_never;
    lc::Limits lim;
    lim.destroy_retry_ticks = 2;
    lim.destroy_attempts = 3;
    lc::EntityLifecycle l(host, lim);
    Collector c;
    auto r = l.reserve("sixm.marker", pose_at(0));
    run(host, l, c, 5);
    l.cancel(*r);
    run(host, l, c, 10);
    CHECK(host.calls().destroy == 3);
    auto t = c.of(*r);
    CHECK(t.retire_failed == 1 && t.retired == 0);
    CHECK(l.idle()); // the entry is gone, the object is listed instead of forgotten
    auto u = l.unsettled();
    CHECK(u.unretirable.size() == 1 && u.running.empty() && u.existing.empty());
    CHECK(l.counters().retire_failed == 1 && host.objects_alive() == 1);
    // A later attempt (new host state) can still settle it.
    host.knobs.destroy_defer_ticks = 1;
    lc::EntityLifecycle successor(host, lim);
    successor.adopt(u);
    Collector c2;
    run(host, successor, c2, 3);
    CHECK(successor.idle() && host.objects_alive() == 0 && successor.unsettled().unretirable.empty());
}

void test_destroy_failure_retries() {
    ScriptedHost host;
    host.knobs.destroy_fail_next = 2;
    lc::Limits lim;
    lim.destroy_retry_ticks = 1;
    lim.destroy_attempts = 5;
    lc::EntityLifecycle l(host, lim);
    Collector c;
    auto r = l.reserve("sixm.marker", pose_at(0));
    run(host, l, c, 5);
    l.cancel(*r);
    run(host, l, c, 6);
    CHECK(host.calls().destroy == 3); // two refusals, then the one that works
    CHECK(l.idle() && host.objects_alive() == 0 && c.of(*r).retired == 1);
}

void test_vanished_object_detected() {
    ScriptedHost host;
    lc::Limits lim;
    lim.liveness_check_ticks = 4;
    lc::EntityLifecycle l(host, lim);
    Collector c;
    auto r = l.reserve("sixm.marker", pose_at(0));
    run(host, l, c, 5);
    CHECK(l.phase(*r) == lc::Phase::live);
    auto e = l.entity(*r);
    CHECK(e && host.vanish(*e));
    run(host, l, c, 4);
    auto t = c.of(*r);
    CHECK(t.lost == 1 && t.last_loss == lc::LossReason::vanished && t.last_host_reason == MSIX_RT_E_NOT_FOUND);
    CHECK(l.idle() && host.calls().destroy == 0);
    CHECK(l.counters().lost_vanished == 1);
}

void test_world_lost_cancels_everything() {
    ScriptedHost host;
    host.knobs.latency_ticks = 4;
    lc::Limits lim;
    lim.dispatch_per_tick = 1;
    lim.max_in_flight = 1;
    lc::EntityLifecycle l(host, lim);
    Collector c;
    auto live = l.reserve("sixm.marker", pose_at(0));
    run(host, l, c, 6);
    CHECK(l.phase(*live) == lc::Phase::live);
    auto flying = l.reserve("sixm.marker", pose_at(1));
    auto queued = l.reserve("sixm.marker", pose_at(2));
    run(host, l, c, 1);
    CHECK(l.phase(*flying) == lc::Phase::in_flight && l.phase(*queued) == lc::Phase::queued);
    // The world goes: cancel everything while the old world's objects can still be destroyed,
    // then the application drops the world. The running task completes into the next world.
    l.cancel_all();
    CHECK(l.phase(*queued) == lc::Phase::none && l.phase(*flying) == lc::Phase::settling &&
          l.phase(*live) == lc::Phase::retiring);
    host.unload_world();
    CHECK(host.objects_alive() == 0);
    run(host, l, c, 1);
    CHECK(c.of(*live).retired == 1); // absent in the new world: confirmed without a second destroy
    run(host, l, c, 10);
    CHECK(l.idle());
    CHECK(host.objects_alive() == 0); // the late completion was destroyed in the new world
    CHECK(l.counters().late_completions == 1 && host.calls().release_violations == 0);
    CHECK(c.of(*flying).materialized == 0 && c.of(*flying).lost == 0);
    // The new world works normally.
    auto fresh = l.reserve("sixm.marker", pose_at(3));
    run(host, l, c, 6);
    CHECK(c.of(*fresh).materialized == 1 && host.objects_alive() == 1);
}

void test_unsettled_and_adopt() {
    ScriptedHost host;
    host.knobs.latency_ticks = 30;
    lc::Limits lim;
    lc::EntityLifecycle l(host, lim);
    Collector c;
    auto slow = l.reserve("sixm.marker", pose_at(0));
    run(host, l, c, 1);          // slow is dispatched with the 30-tick latency
    host.knobs.next_latency = 1; // the next request (quick) completes at once
    auto quick = l.reserve("sixm.marker", pose_at(1));
    run(host, l, c, 3);
    CHECK(l.phase(*slow) == lc::Phase::in_flight && l.phase(*quick) == lc::Phase::live);
    // The owner disappears (plugin unload) before the slow task completes.
    l.cancel_all();
    auto u = l.unsettled();
    CHECK(u.running.size() == 1 && u.existing.size() == 1 && u.unretirable.empty());
    CHECK(host.calls().release == 1); // only the completed task was released
    // A successor with a resident table adopts the leftovers and settles them.
    lc::EntityLifecycle successor(host, lim);
    successor.adopt(u);
    Collector c2;
    run(host, successor, c2, 40);
    CHECK(successor.idle() && host.objects_alive() == 0 && host.tasks_held() == 0);
    CHECK(host.calls().release == 2 && host.calls().release_violations == 0);
    CHECK(successor.counters().late_completions == 1 && successor.counters().destroyed == 2);
}

/// Deterministic pseudo-random operations; invariants hold at every tick and everything
/// settles with nothing left on the host.
void test_randomised_invariants() {
    ScriptedHost host;
    lc::Limits lim;
    lim.max_in_flight = 3;
    lim.dispatch_per_tick = 2;
    lim.max_queued = 8;
    lim.max_live = 12;
    lim.creation_timeout_ticks = 7;
    lim.destroy_retry_ticks = 2;
    lim.destroy_attempts = 3;
    lim.liveness_check_ticks = 3;
    lc::EntityLifecycle l(host, lim);
    Collector c;
    std::uint64_t seed = 0x9E3779B97F4A7C15ull;
    auto rnd = [&](std::uint32_t n) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<std::uint32_t>((seed >> 33) % n);
    };
    std::vector<std::uint64_t> owned;
    for (int step = 0; step < 2000; ++step) {
        switch (rnd(10)) {
        case 0: case 1: case 2: {
            host.knobs.next_latency = 1 + rnd(12); // some exceed the timeout
            host.knobs.fail_next = rnd(8) == 0;
            auto r = l.reserve("sixm.marker", pose_at(step), 0, 100 + rnd(16));
            if (r)
                owned.push_back(*r);
            break;
        }
        case 3: case 4:
            if (!owned.empty()) {
                const auto i = rnd(static_cast<std::uint32_t>(owned.size()));
                l.cancel(owned[i]);
                owned.erase(owned.begin() + i);
            }
            break;
        case 5:
            if (!owned.empty())
                l.move(owned[rnd(static_cast<std::uint32_t>(owned.size()))], state_at(step));
            break;
        case 6:
            if (rnd(4) == 0 && !host.objects().empty())
                (void)host.vanish(lc::HostEntity{host.objects().begin()->first, 0});
            break;
        default: break;
        }
        host.knobs.destroy_defer_ticks = rnd(3);
        run(host, l, c, 1);
        // owners forget requests the lifecycle reported lost
        for (const auto& e : c.all)
            if (e.kind == lc::Event::Kind::lost)
                owned.erase(std::remove(owned.begin(), owned.end(), e.request), owned.end());
        const auto s = l.snapshot();
        CHECK(s.in_flight <= lim.max_in_flight);
        CHECK(s.queued <= lim.max_queued);
        CHECK(s.queued + s.in_flight + s.live <= lim.max_live);
        // Every host object that is not already doomed belongs to a live or retiring entry.
        CHECK(host.objects_alive() - host.objects_doomed() <= s.live + s.retiring);
        CHECK(host.calls().release_violations == 0);
    }
    // Every request was reported at most once per kind, and materialized and lost are exclusive.
    std::map<std::uint64_t, Tally> tallies;
    for (const auto& e : c.all)
        tallies[e.request] = c.of(e.request);
    for (const auto& [id, t] : tallies) {
        CHECK(t.materialized <= 1 && t.lost <= 1 && t.retired <= 1 && t.retire_failed <= 1);
        CHECK(!(t.materialized == 1 && t.lost == 1 && t.last_loss != lc::LossReason::vanished));
        CHECK(!(t.retired == 1 && t.retire_failed == 1));
    }
    host.knobs.destroy_defer_ticks = 1;
    l.cancel_all();
    run(host, l, c, 60);
    CHECK(l.idle());
    CHECK(host.objects_alive() == 0 && host.tasks_held() == 0);
    CHECK(l.unsettled().unretirable.empty());
    std::printf("randomised: reserved=%llu materialized=%llu timed_out=%llu failed=%llu vanished=%llu late=%llu destroyed=%llu\n",
                static_cast<unsigned long long>(l.counters().reserved),
                static_cast<unsigned long long>(l.counters().materialized),
                static_cast<unsigned long long>(l.counters().lost_timed_out),
                static_cast<unsigned long long>(l.counters().lost_host_failed),
                static_cast<unsigned long long>(l.counters().lost_vanished),
                static_cast<unsigned long long>(l.counters().late_completions),
                static_cast<unsigned long long>(l.counters().destroyed));
    CHECK(l.counters().reserved > 100 && l.counters().materialized > 10 && l.counters().lost_timed_out > 0 &&
          l.counters().late_completions > 0);
}

// ---- part B: the example provider through the consumer SDK -------------------------------------------

using namespace msix::rt;

struct Recorder final : ConsumerCallbacks {
    std::vector<std::pair<msix_rt_entity_handle, msix_rt_result>> lost;
    int world_lost = 0, world_ready = 0;
    std::function<void(msix_rt_entity_handle, msix_rt_result)> on_lost; ///< test hook, runs inside the callback
    void on_host_event(const msix_rt_host_event& e) override {
        if (e.type == MSIX_RT_EVENT_WORLD_LOST)
            ++world_lost;
        if (e.type == MSIX_RT_EVENT_WORLD_READY)
            ++world_ready;
    }
    void on_entity_lost(msix_rt_entity_handle h, msix_rt_result reason) override {
        lost.emplace_back(h, reason);
        if (on_lost)
            on_lost(h, reason);
    }
};

struct Rig {
    Provider provider;
    Recorder rec;
    RemoteEntities remote;
    const msix_rt_test_control_api* test = nullptr;
    const msix_rt_example_scripted_host_api* host = nullptr;

    explicit Rig(const std::filesystem::path& dll) {
        LoadPolicy policy;
        policy.trusted_directories.push_back(dll.parent_path());
        provider = Provider::load(dll, policy).value();
        throw_if_failed(provider.start(rec));
        remote = provider.remote_entities().value();
        test = static_cast<const msix_rt_test_control_api*>(
            provider.query(MSIX_RT_CAP_TEST_CONTROL, 1, sizeof(msix_rt_test_control_api)).value());
        host = static_cast<const msix_rt_example_scripted_host_api*>(
            provider.query(MSIX_RT_EXAMPLE_CAP_SCRIPTED_HOST, 1, sizeof(msix_rt_example_scripted_host_api)).value());
    }
    void frames(std::uint32_t n) { CHECK(MSIX_RT_SUCCEEDED(test->pump_frames(test->self, n))); }
    msix_rt_test_stats stats() {
        msix_rt_test_stats s{};
        s.struct_size = sizeof s;
        CHECK(MSIX_RT_SUCCEEDED(test->stats(test->self, &s)));
        return s;
    }
    msix_rt_example_host_counters counters() {
        msix_rt_example_host_counters c{};
        c.struct_size = sizeof c;
        CHECK(MSIX_RT_SUCCEEDED(host->counters(host->self, &c)));
        return c;
    }
    Result<msix_rt_entity_handle> create(double x, std::uint64_t key = 0) {
        return remote.create("msix.example.ped", pose_at(x), key);
    }
    Status present(msix_rt_entity_handle h, double x) {
        auto s = make_state(h, pose_at(x));
        std::uint32_t skipped = 99;
        auto st = remote.present(std::span<const msix_rt_entity_state>(&s, 1), &skipped);
        CHECK(skipped == 0);
        return st;
    }
};

void test_provider_create_present_retire(const std::filesystem::path& dll) {
    Rig rig(dll);
    CHECK(rig.provider.info().name == "msix.example.async-provider");
    auto h = rig.create(1.0, 77);
    CHECK(h);
    CHECK(rig.stats().pending_creations == 1 && rig.stats().live_entities == 1);
    CHECK(rig.remote.provider_live_count() == 1);
    CHECK(rig.present(*h, 2.0)); // accepted and buffered while pending
    auto c = rig.counters();
    CHECK(c.lc_queued == 1 && c.objects_alive == 0 && c.begin_create_calls == 0);
    rig.frames(1);
    CHECK(rig.counters().lc_in_flight == 1 && rig.counters().begin_create_calls == 1);
    rig.frames(4);
    c = rig.counters();
    CHECK(rig.stats().pending_creations == 0);
    CHECK(c.lc_live == 1 && c.objects_alive == 1 && c.lc_materialized == 1);
    CHECK(rig.rec.lost.empty());
    std::uint64_t ref = 0;
    msix_rt_vec3d pos{};
    CHECK(MSIX_RT_SUCCEEDED(rig.host->first_object(rig.host->self, &ref)));
    // The state presented while pending was buffered by the kit and applied on materialisation.
    CHECK(MSIX_RT_SUCCEEDED(rig.host->object_position(rig.host->self, ref, &pos)) && pos.x == 2.0);
    CHECK(rig.present(*h, 3.0));
    CHECK(MSIX_RT_SUCCEEDED(rig.host->object_position(rig.host->self, ref, &pos)) && pos.x == 3.0);
    // consumer_key stays opaque by default (ABI §7.3): a second creation with the same key is
    // a second object; refusing it is the opt-in Limits::refuse_duplicate_keys.
    auto dup = rig.create(5.0, 77);
    CHECK(dup);
    rig.frames(5);
    CHECK(rig.counters().objects_alive == 2 && rig.counters().lc_duplicate_keys_refused == 0);
    CHECK(rig.remote.retire(*dup));
    rig.frames(2);
    CHECK(rig.counters().objects_alive == 1);
    CHECK(rig.remote.retire(*h));
    CHECK(rig.remote.provider_live_count() == 0 && rig.stats().live_entities == 0);
    CHECK(rig.counters().objects_alive == 1 && rig.counters().lc_retiring == 1); // host destruction is deferred
    rig.frames(2);
    c = rig.counters();
    CHECK(c.objects_alive == 0 && c.lc_retiring == 0 && c.lc_destroyed == 2 && c.release_violations == 0);
    auto again = rig.create(6.0, 77);
    CHECK(again);
    rig.provider.stop();
    rig.frames(3); // settlement continues after stop
    c = rig.counters();
    CHECK(c.objects_alive == 0 && c.tasks_held == 0 && c.lc_live + c.lc_in_flight + c.lc_queued == 0);
    rig.provider.shutdown();
}

void test_provider_world_lost_mid_flight(const std::filesystem::path& dll) {
    Rig rig(dll);
    CHECK(MSIX_RT_SUCCEEDED(rig.host->set_next_latency(rig.host->self, 6)));
    auto a = rig.create(1.0, 1);
    auto b = rig.create(2.0, 2);
    CHECK(a && b);
    rig.frames(2); // both dispatched; a completes at frame 6+, b at 3+
    CHECK(rig.counters().lc_in_flight == 2);
    CHECK(MSIX_RT_SUCCEEDED(rig.test->unload_world(rig.test->self)));
    CHECK(rig.rec.world_lost == 1);
    CHECK(rig.stats().live_entities == 0 && rig.stats().pending_creations == 0);
    auto c = rig.counters();
    CHECK(c.lc_settling == 2 && c.tasks_running == 2 && c.objects_alive == 0);
    CHECK(!rig.remote.holds(*a) && !rig.remote.holds(*b)); // SDK cleared them on LOST
    CHECK(MSIX_RT_SUCCEEDED(rig.test->load_world(rig.test->self)));
    CHECK(rig.rec.world_ready == 1); // the first world existed before start; this is the first READY seen
    auto fresh = rig.create(3.0, 1); // key 1 is free: the old request is not owned any more
    CHECK(fresh);
    rig.frames(12);
    c = rig.counters();
    CHECK(c.lc_late_completions == 2 && c.objects_alive == 1 && c.lc_live == 1 && c.tasks_held == 0);
    CHECK(c.release_violations == 0 && rig.rec.lost.empty());
    CHECK(rig.remote.retire(*fresh));
    rig.frames(3);
    CHECK(rig.counters().objects_alive == 0);
    rig.provider.shutdown();
}

void test_provider_timeout_and_failure(const std::filesystem::path& dll) {
    Rig rig(dll);
    CHECK(MSIX_RT_SUCCEEDED(rig.host->set_next_latency(rig.host->self, 500)));
    auto slow = rig.create(1.0, 9);
    CHECK(slow);
    rig.frames(62); // dispatched at frame 1; timeout at 60 ticks after dispatch
    CHECK(rig.rec.lost.size() == 1 && same_handle(rig.rec.lost[0].first, *slow) && rig.rec.lost[0].second == MSIX_RT_E_INTERNAL);
    CHECK(rig.stats().live_entities == 0 && rig.stats().pending_creations == 0);
    auto c = rig.counters();
    CHECK(c.lc_lost_timed_out == 1 && c.lc_settling == 1 && c.tasks_running == 1 && c.release_violations == 0);
    CHECK(rig.remote.retire(*slow) == Errc::stale_handle); // already stale for the consumer
    auto retry = rig.create(1.0, 9); // the consumer re-creates under the same key
    CHECK(retry);
    rig.frames(450);
    c = rig.counters();
    CHECK(c.lc_late_completions == 1 && c.objects_alive == 1 && c.lc_live == 1 && c.tasks_held == 0);
    CHECK(rig.rec.lost.size() == 1); // the late object was never the consumer's

    CHECK(MSIX_RT_SUCCEEDED(rig.host->fail_next_create(rig.host->self, MSIX_RT_E_OUT_OF_MEMORY)));
    auto failing = rig.create(2.0, 10);
    CHECK(failing);
    rig.frames(6);
    CHECK(rig.rec.lost.size() == 2 && same_handle(rig.rec.lost[1].first, *failing) &&
          rig.rec.lost[1].second == MSIX_RT_E_OUT_OF_MEMORY);
    CHECK(rig.counters().lc_lost_host_failed == 1 && rig.counters().objects_alive == 1);
    CHECK(rig.remote.retire(*retry));
    rig.frames(3);
    CHECK(rig.counters().objects_alive == 0);
    rig.provider.shutdown();
}

void test_provider_vanish_and_unretirable(const std::filesystem::path& dll) {
    Rig rig(dll);
    auto a = rig.create(1.0, 3);
    rig.frames(5);
    CHECK(rig.counters().lc_live == 1);
    std::uint64_t ref = 0;
    CHECK(MSIX_RT_SUCCEEDED(rig.host->first_object(rig.host->self, &ref)));
    CHECK(MSIX_RT_SUCCEEDED(rig.host->vanish(rig.host->self, ref)));
    rig.frames(10); // liveness check every 10 ticks
    CHECK(rig.rec.lost.size() == 1 && same_handle(rig.rec.lost[0].first, *a) && rig.rec.lost[0].second == MSIX_RT_E_NOT_FOUND);
    CHECK(rig.stats().live_entities == 0 && rig.counters().lc_lost_vanished == 1);

    CHECK(MSIX_RT_SUCCEEDED(rig.host->set_destroy_defer(rig.host->self, UINT32_MAX)));
    auto b = rig.create(2.0, 4);
    rig.frames(5);
    CHECK(rig.remote.retire(*b));
    rig.frames(20); // 3 attempts, 5 ticks apart
    auto c = rig.counters();
    CHECK(c.lc_retire_failed == 1 && c.lc_unretirable == 1 && c.objects_alive == 1 && c.destroy_calls == 3);
    CHECK(rig.stats().live_entities == 0); // the consumer's view is clean; the host-side leak is reported, not hidden
    rig.provider.shutdown();
}

/// msix.test.control's set_async_creation / complete_creations / fail_next_creation are written
/// for providers whose spawn is synchronous (SynthApp). Against this backend they mark a kit
/// entity live before the host has been asked, and fail a request the host never saw; both
/// must leave kit, lifecycle and host consistent.
void test_provider_test_control_async_path(const std::filesystem::path& dll) {
    Rig rig(dll);
    CHECK(MSIX_RT_SUCCEEDED(rig.test->set_async_creation(rig.test->self, 4)));
    auto a = rig.create(1.0, 1);
    CHECK(a && rig.stats().pending_creations == 1);
    CHECK(MSIX_RT_SUCCEEDED(rig.test->complete_creations(rig.test->self)));
    CHECK(rig.stats().pending_creations == 0 && rig.counters().begin_create_calls == 0);
    CHECK(rig.present(*a, 5.0)); // the kit forwards move(); the lifecycle buffers it until live
    rig.frames(5);
    auto c = rig.counters();
    CHECK(c.lc_live == 1 && c.objects_alive == 1 && c.lc_materialized == 1);
    std::uint64_t ref = 0;
    msix_rt_vec3d pos{};
    CHECK(MSIX_RT_SUCCEEDED(rig.host->first_object(rig.host->self, &ref)));
    CHECK(MSIX_RT_SUCCEEDED(rig.host->object_position(rig.host->self, ref, &pos)) && pos.x == 5.0);
    CHECK(rig.rec.lost.empty());
    auto b = rig.create(2.0, 2);
    CHECK(b);
    CHECK(MSIX_RT_SUCCEEDED(rig.test->fail_next_creation(rig.test->self, MSIX_RT_E_CAPACITY)));
    CHECK(MSIX_RT_SUCCEEDED(rig.test->complete_creations(rig.test->self)));
    CHECK(rig.rec.lost.size() == 1 && same_handle(rig.rec.lost[0].first, *b) && rig.rec.lost[0].second == MSIX_RT_E_CAPACITY);
    c = rig.counters();
    CHECK(c.lc_cancelled_before_dispatch == 1 && c.begin_create_calls == 1); // b never reached the host
    CHECK(MSIX_RT_SUCCEEDED(rig.test->set_async_creation(rig.test->self, 0))); // back to the configured bound
    CHECK(rig.remote.retire(*a));
    rig.frames(3);
    CHECK(rig.counters().objects_alive == 0 && rig.stats().live_entities == 0);
    rig.provider.shutdown();
}

/// Consumer re-entrancy from on_entity_lost delivered by pump(): a world-acting call is refused
/// (spec §5.4) and stop() is deferred until the dispatch returns; settlement then continues
/// without the consumer and nothing is delivered after stop.
void test_provider_stop_from_loss_callback(const std::filesystem::path& dll) {
    Rig rig(dll);
    CHECK(MSIX_RT_SUCCEEDED(rig.host->fail_next_create(rig.host->self, MSIX_RT_E_INTERNAL)));
    auto failing = rig.create(1.0, 1);
    auto live = rig.create(2.0, 2);
    CHECK(failing && live);
    rig.frames(2); // both dispatched in frame 1; both settle in frame 4
    bool create_refused_inside = false;
    rig.rec.on_lost = [&](msix_rt_entity_handle h, msix_rt_result) {
        CHECK(same_handle(h, *failing));
        auto r = rig.remote.create("msix.example.ped", pose_at(9.0));
        create_refused_inside = !r && r.status() == Errc::wrong_state;
        rig.provider.stop(); // deferred by the kit
    };
    rig.frames(4);
    CHECK(create_refused_inside);
    CHECK(!rig.provider.started());
    CHECK(rig.stats().live_entities == 0 && rig.stats().pending_creations == 0);
    CHECK(rig.provider.stats().callbacks_while_stopped == 0);
    rig.frames(6); // the application keeps settling after the consumer left
    auto c = rig.counters();
    CHECK(c.objects_alive == 0 && c.tasks_held == 0 && c.release_violations == 0);
    CHECK(c.lc_live + c.lc_in_flight + c.lc_queued + c.lc_settling + c.lc_retiring == 0);
    rig.provider.shutdown();
}

void test_provider_stop_with_everything_in_flight(const std::filesystem::path& dll) {
    Rig rig(dll);
    CHECK(MSIX_RT_SUCCEEDED(rig.host->set_next_latency(rig.host->self, 9)));
    auto slow = rig.create(1.0, 1);
    auto live = rig.create(2.0, 2);
    rig.frames(5);
    auto queued = rig.create(3.0, 3);
    CHECK(slow && live && queued);
    auto c = rig.counters();
    CHECK(c.lc_in_flight == 1 && c.lc_live == 1 && c.lc_queued == 1);
    rig.provider.stop(); // the kit despawns everything: queued dropped, in flight settling, live destroyed
    CHECK(rig.stats().live_entities == 0);
    c = rig.counters();
    CHECK(c.lc_cancelled_before_dispatch == 1 && c.lc_settling == 1 && c.lc_retiring == 1 && c.lc_live == 0);
    rig.frames(12); // the application keeps running after the consumer left
    c = rig.counters();
    CHECK(c.objects_alive == 0 && c.tasks_held == 0 && c.lc_late_completions == 1 && c.release_violations == 0);
    CHECK(c.lc_settling + c.lc_retiring + c.lc_in_flight + c.lc_queued + c.lc_live == 0);
    rig.provider.shutdown();
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);

    test_create_and_track();
    test_ids_unique_and_monotonic();
    test_dispatch_limits();
    test_cancel_before_dispatch();
    test_cancel_in_flight_destroys_late_completion();
    test_timeout_reports_once_and_keeps_task();
    test_timeout_zero_waits();
    test_host_failure_and_refusal();
    test_duplicate_key_refused();
    test_completed_but_absent();
    test_retire_with_recycled_reference();
    test_retire_confirms_absence();
    test_retire_retries_then_reports_unretirable();
    test_destroy_failure_retries();
    test_vanished_object_detected();
    test_world_lost_cancels_everything();
    test_unsettled_and_adopt();
    test_randomised_invariants();

    if (argc >= 2) {
        const std::filesystem::path dll = std::filesystem::path(argv[1]).lexically_normal();
        try {
            test_provider_create_present_retire(dll);
            test_provider_world_lost_mid_flight(dll);
            test_provider_timeout_and_failure(dll);
            test_provider_vanish_and_unretirable(dll);
            test_provider_test_control_async_path(dll);
            test_provider_stop_from_loss_callback(dll);
            test_provider_stop_with_everything_in_flight(dll);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "FAILED: provider tests threw: %s\n", e.what());
            ++g_failures;
        }
    } else {
        std::puts("no provider DLL given: part B skipped");
    }

    std::printf("entity lifecycle tests: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
