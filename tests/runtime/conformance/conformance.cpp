// MSix runtime ABI 0.1 conformance suite. See conformance.hpp and docs/runtime/CONFORMANCE.md.
#include "conformance.hpp"

#include "msix/runtime/msix_rt_abi_character.h"
#include "msix/runtime/msix_rt_abi_testing.h"
#include "msix/runtime/sdk/consumer.hpp" // GenerationTranslator, to_abi, make_state

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <set>
#include <thread>
#include <utility>

namespace msix::rt::conformance {
namespace {

// ---- recording consumer -----------------------------------------------------------------------

struct Recorder {
    std::vector<msix_rt_host_event> events;
    std::vector<std::string> event_caps; // copies: the event's capability view is borrowed for the call
    std::vector<std::pair<msix_rt_entity_handle, msix_rt_result>> lost;
    std::vector<msix_rt_frame_info> frames;
    std::uint32_t presentation_thread = GetCurrentThreadId();
    int in_call = 0;            // > 0 while the suite is inside a consumer -> provider call
    std::uint64_t nested = 0;   // callbacks delivered while in_call > 0 (spec §5.4)
    bool stopped = true;        // set when stop has taken effect
    std::uint64_t after_stop = 0;
    std::function<void(const msix_rt_host_event&)> event_hook;
    std::function<void(const msix_rt_frame_info&)> frame_hook;
    std::function<void(msix_rt_entity_handle)> lost_hook;

    void note() {
        if (in_call > 0)
            ++nested;
        if (stopped)
            ++after_stop;
    }
    void clear() {
        events.clear();
        event_caps.clear();
        lost.clear();
        frames.clear();
    }
};

void MSIX_RT_CALL rec_event(void* self, const msix_rt_host_event* e) noexcept {
    auto* r = static_cast<Recorder*>(self);
    r->note();
    try {
        r->events.push_back(*e);
        r->event_caps.emplace_back(to_view(e->capability));
        r->events.back().capability = {};
        if (r->event_hook)
            r->event_hook(*e);
    } catch (...) {
    }
}
void MSIX_RT_CALL rec_frame(void* self, const msix_rt_frame_info* f) noexcept {
    auto* r = static_cast<Recorder*>(self);
    r->note();
    try {
        r->frames.push_back(*f);
        if (r->frame_hook)
            r->frame_hook(*f);
    } catch (...) {
    }
}
// on_log is observed independently of the provider's own counters: a log line after stop, or
// inside a consumer call on the presentation thread, is a violation like any other callback.
void MSIX_RT_CALL rec_log(void* self, std::uint32_t, msix_rt_string_view) noexcept {
    auto* r = static_cast<Recorder*>(self);
    if (GetCurrentThreadId() == r->presentation_thread)
        r->note();
    else if (r->stopped)
        ++r->after_stop;
}
void MSIX_RT_CALL rec_lost(void* self, msix_rt_entity_handle h, msix_rt_result reason) noexcept {
    auto* r = static_cast<Recorder*>(self);
    r->note();
    try {
        r->lost.emplace_back(h, reason);
        if (r->lost_hook)
            r->lost_hook(h);
    } catch (...) {
    }
}

// ---- one provider instance ------------------------------------------------------------------

struct Instance {
    msix_rt_provider_open_fn entry = nullptr;
    const msix_rt_provider* p = nullptr;
    Recorder rec;
    msix_rt_consumer consumer{};
    const msix_rt_entity_remote_api* remote = nullptr;
    const msix_rt_local_observe_api* observe = nullptr;
    const msix_rt_input_intent_api* intent = nullptr;
    const msix_rt_input_events_api* input = nullptr;
    const msix_rt_render_d3d11_api* render = nullptr;
    const msix_rt_test_control_api* test = nullptr;
    msix_rt_provider_info info{};
    bool started = false;

    explicit Instance(msix_rt_provider_open_fn e) : entry(e) {
        consumer.struct_size = sizeof consumer;
        consumer.self = &rec;
        consumer.on_host_event = rec_event;
        consumer.on_frame = rec_frame;
        consumer.on_entity_lost = rec_lost;
        consumer.on_log = rec_log;
    }
    Instance(const Instance&) = delete;
    Instance& operator=(const Instance&) = delete;
    ~Instance() { close(); }

    template <typename F>
    auto call(F&& f) {
        ++rec.in_call;
        auto r = f();
        --rec.in_call;
        return r;
    }

    template <typename T>
    const T* cap(const char* id, std::uint32_t version) {
        const void* t = nullptr;
        if (p->query_capability(p->self, to_abi(id), version, &t) != MSIX_RT_OK || t == nullptr)
            return nullptr;
        const auto* typed = static_cast<const T*>(t);
        return typed->struct_size >= sizeof(T) ? typed : nullptr;
    }

    msix_rt_result open() {
        msix_rt_open_info oi{};
        oi.struct_size = sizeof oi;
        oi.abi_version_min = oi.abi_version_max = MSIX_RT_ABI_VERSION;
        oi.consumer_name = to_abi("msix.conformance");
        msix_rt_open_result res{};
        res.struct_size = sizeof res;
        const msix_rt_result r = entry(&oi, &res);
        if (r != MSIX_RT_OK)
            return r;
        p = res.provider;
        info.struct_size = sizeof info;
        p->describe(p->self, &info);
        remote = cap<msix_rt_entity_remote_api>(MSIX_RT_CAP_ENTITY_REMOTE, 1);
        observe = cap<msix_rt_local_observe_api>(MSIX_RT_CAP_LOCAL_OBSERVE, 1);
        intent = cap<msix_rt_input_intent_api>(MSIX_RT_CAP_INPUT_INTENT, 1);
        input = cap<msix_rt_input_events_api>(MSIX_RT_CAP_INPUT_EVENTS, 1);
        render = cap<msix_rt_render_d3d11_api>(MSIX_RT_CAP_RENDER_D3D11, 1);
        // Test control grew by appending (lose_capability, request_exit, force_stop): accept the
        // original size and check the appended functions with MSIX_RT_HAS_FUNCTION when used.
        {
            const void* t = nullptr;
            if (p->query_capability(p->self, to_abi(MSIX_RT_CAP_TEST_CONTROL), 1, &t) == MSIX_RT_OK && t != nullptr &&
                static_cast<const msix_rt_test_control_api*>(t)->struct_size >= offsetof(msix_rt_test_control_api, lose_capability))
                test = static_cast<const msix_rt_test_control_api*>(t);
        }
        return MSIX_RT_OK;
    }
    msix_rt_result start() {
        rec.stopped = false;
        const msix_rt_result r = call([&] { return p->start(p->self, &consumer); });
        if (r != MSIX_RT_OK)
            rec.stopped = true;
        started = r == MSIX_RT_OK;
        return r;
    }
    void stop() {
        if (!p)
            return;
        call([&] {
            p->stop(p->self);
            return 0;
        });
        rec.stopped = true;
        started = false;
    }
    void close() {
        if (!p)
            return;
        p->close(p->self);
        rec.stopped = true;
        p = nullptr;
    }
    [[nodiscard]] std::uint64_t world() const { return p->current_world(p->self); }

    msix_rt_result create(msix_rt_entity_handle& h, double x = 0, const char* archetype = nullptr) {
        msix_rt_entity_create_info ci{};
        ci.struct_size = sizeof ci;
        ci.role = MSIX_RT_ROLE_REMOTE;
        ci.archetype = to_abi(archetype ? archetype : first_archetype.c_str());
        ci.pose = make_pose(x, 0, 0);
        return call([&] { return remote->create(remote->self, &ci, &h); });
    }
    msix_rt_result retire(msix_rt_entity_handle h) {
        return call([&] { return remote->retire(remote->self, h); });
    }
    msix_rt_result present1(msix_rt_entity_handle h, std::uint32_t& skipped, double x = 1) {
        const msix_rt_entity_state s = make_state(h, make_pose(x, 1, 0));
        return call([&] { return remote->present(remote->self, &s, 1, sizeof s, &skipped); });
    }
    [[nodiscard]] std::uint32_t live() { return remote->live_count(remote->self); }
    bool stats(msix_rt_test_stats& s) {
        s = {};
        s.struct_size = sizeof s;
        return test && test->stats(test->self, &s) == MSIX_RT_OK;
    }

    std::string first_archetype;
    void load_archetype() {
        std::uint32_t n = 0;
        if (!remote || remote->enumerate_archetypes(remote->self, nullptr, 0, sizeof(msix_rt_archetype_info), &n) != MSIX_RT_OK || n == 0)
            return;
        std::vector<msix_rt_archetype_info> items(n);
        if (MSIX_RT_SUCCEEDED(remote->enumerate_archetypes(remote->self, items.data(), n, sizeof(msix_rt_archetype_info), &n)) && n > 0)
            first_archetype.assign(to_view(items[0].id));
    }
};

// ---- case bookkeeping -----------------------------------------------------------------------

struct Skip {
    std::string reason;
    bool capability_absent = false; // the provider does not claim this optional capability
};

struct Ctx {
    CaseResult& r;
    bool check(bool ok, const char* what, int line) {
        ++r.checks;
        if (!ok && r.outcome != Outcome::fail) {
            r.outcome = Outcome::fail;
            r.detail = std::string(what) + " (conformance.cpp:" + std::to_string(line) + ")";
        }
        return ok;
    }
};
#define CHECK(expr) ctx.check(static_cast<bool>(expr), #expr, __LINE__)
#define REQUIRE(expr)                                                                           \
    do {                                                                                        \
        if (!ctx.check(static_cast<bool>(expr), #expr, __LINE__))                               \
            return;                                                                             \
    } while (0)

/// Skips the scenario when a test-control action is unavailable.
inline void need(Instance& in, const char* what) {
    if (in.test == nullptr)
        throw Skip{std::string("needs msix.test.control (") + what + ")"};
}
inline void need_ok(msix_rt_result r, const char* what) {
    if (r == MSIX_RT_E_UNSUPPORTED)
        throw Skip{std::string("test control action unsupported: ") + what};
}
inline void need_remote(Instance& in) {
    if (in.remote == nullptr)
        throw Skip{"provider does not offer msix.entity.remote", true};
}

bool same(msix_rt_entity_handle a, msix_rt_entity_handle b) { return a.world == b.world && a.slot == b.slot; }

using Scenario = std::function<void(Ctx&, msix_rt_provider_open_fn)>;

struct Entry {
    const char* id;
    const char* title;
    Scenario fn;
};

/// Opens and starts a fresh instance; REQUIREs success.
#define OPEN_STARTED(in)                                                                        \
    Instance in(open);                                                                          \
    REQUIRE(in.open() == MSIX_RT_OK);                                                           \
    in.load_archetype();                                                                        \
    REQUIRE(in.start() == MSIX_RT_OK)

msix_rt_result open_with(msix_rt_provider_open_fn open, std::uint32_t min, std::uint32_t max, msix_rt_open_result& res,
                         std::uint32_t info_size = sizeof(msix_rt_open_info),
                         std::uint32_t result_size = sizeof(msix_rt_open_result)) {
    msix_rt_open_info oi{};
    oi.struct_size = info_size;
    oi.abi_version_min = min;
    oi.abi_version_max = max;
    res = {};
    res.struct_size = result_size;
    res.abi_version = 0xDEADBEEF;
    return open(&oi, &res);
}

std::vector<Entry> scenarios() {
    std::vector<Entry> s;

    // ---- negotiation ----
    s.push_back({"neg.version_mismatch", "A range without the provider's version is refused and reported",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     msix_rt_open_result res;
                     CHECK(open_with(open, MSIX_RT_MAKE_VERSION(0, 2), MSIX_RT_MAKE_VERSION(0, 9), res) ==
                           MSIX_RT_E_VERSION_MISMATCH);
                     CHECK(res.provider == nullptr);
                     CHECK(res.abi_version == MSIX_RT_ABI_VERSION);
                     CHECK(open_with(open, MSIX_RT_MAKE_VERSION(1, 0), MSIX_RT_MAKE_VERSION(1, 5), res) ==
                           MSIX_RT_E_VERSION_MISMATCH);
                 }});
    s.push_back({"neg.inverted_and_null", "Inverted ranges and null arguments are invalid",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     msix_rt_open_result res;
                     CHECK(open_with(open, MSIX_RT_MAKE_VERSION(0, 9), MSIX_RT_MAKE_VERSION(0, 1), res) ==
                           MSIX_RT_E_INVALID_ARGUMENT);
                     CHECK(res.provider == nullptr);
                     CHECK(open(nullptr, &res) == MSIX_RT_E_INVALID_ARGUMENT);
                     msix_rt_open_info oi{};
                     oi.struct_size = sizeof oi;
                     CHECK(open(&oi, nullptr) == MSIX_RT_E_INVALID_ARGUMENT);
                 }});
    s.push_back({"neg.struct_sizes", "Short open structs are refused with E_STRUCT_SIZE",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     msix_rt_open_result res;
                     CHECK(open_with(open, MSIX_RT_ABI_VERSION, MSIX_RT_ABI_VERSION, res, 8) == MSIX_RT_E_STRUCT_SIZE);
                     CHECK(res.provider == nullptr);
                     CHECK(open_with(open, MSIX_RT_ABI_VERSION, MSIX_RT_ABI_VERSION, res, sizeof(msix_rt_open_info), 8) ==
                           MSIX_RT_E_STRUCT_SIZE);
                     // A newer consumer's larger result: the provider reports the size it wrote.
                     struct {
                         msix_rt_open_result r;
                         unsigned char newer[16];
                     } big{};
                     msix_rt_open_info oi{};
                     oi.struct_size = sizeof oi;
                     oi.abi_version_min = oi.abi_version_max = MSIX_RT_ABI_VERSION;
                     big.r.struct_size = sizeof big;
                     REQUIRE(open(&oi, &big.r) == MSIX_RT_OK && big.r.provider != nullptr);
                     CHECK(big.r.struct_size == sizeof(msix_rt_open_result));
                     big.r.provider->close(big.r.provider->self);
                 }});
    s.push_back({"neg.wide_range_and_reopen", "A wide range selects 0.1; close then reopen works; a second "
                                              "instance is either supported or E_CAPACITY",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     msix_rt_open_result a;
                     REQUIRE(open_with(open, MSIX_RT_MAKE_VERSION(0, 0), MSIX_RT_MAKE_VERSION(0, 9), a) == MSIX_RT_OK);
                     REQUIRE(a.provider != nullptr);
                     CHECK(a.abi_version == MSIX_RT_ABI_VERSION && a.provider->abi_version == MSIX_RT_ABI_VERSION);
                     msix_rt_open_result b;
                     const msix_rt_result second = open_with(open, MSIX_RT_ABI_VERSION, MSIX_RT_ABI_VERSION, b);
                     CHECK(second == MSIX_RT_OK || second == MSIX_RT_E_CAPACITY);
                     if (second == MSIX_RT_OK && b.provider)
                         b.provider->close(b.provider->self);
                     a.provider->close(a.provider->self);
                     msix_rt_open_result c;
                     REQUIRE(open_with(open, MSIX_RT_ABI_VERSION, MSIX_RT_ABI_VERSION, c) == MSIX_RT_OK);
                     c.provider->close(c.provider->self);
                 }});

    // ---- layout and tables ----
    s.push_back({"tbl.root", "Root table complete; describe validates and reports sizes",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     Instance in(open);
                     REQUIRE(in.open() == MSIX_RT_OK);
                     const auto* p = in.p;
                     CHECK(p->struct_size >= sizeof(msix_rt_provider));
                     CHECK(p->describe && p->query_capability && p->start && p->stop && p->close && p->now_us &&
                           p->current_world && p->request_frame && p->is_presentation_thread);
                     msix_rt_provider_info d{};
                     d.struct_size = 16;
                     CHECK(p->describe(p->self, &d) == MSIX_RT_E_STRUCT_SIZE);
                     CHECK(p->describe(p->self, nullptr) == MSIX_RT_E_INVALID_ARGUMENT);
                     struct {
                         msix_rt_provider_info info;
                         unsigned char newer[24];
                     } big{};
                     big.info.struct_size = sizeof big;
                     CHECK(p->describe(p->self, &big.info) == MSIX_RT_OK);
                     CHECK(big.info.struct_size == sizeof(msix_rt_provider_info)); // min(caller, callee)
                     CHECK(big.info.abi_version == MSIX_RT_ABI_VERSION);
                     CHECK(big.info.presentation_thread_id == GetCurrentThreadId());
                     CHECK(p->is_presentation_thread(p->self) == 1u);
                     for (auto sv : {big.info.name, big.info.version, big.info.application, big.info.build_evidence})
                         CHECK(sv.size <= 4096 && (sv.size == 0 || sv.data != nullptr));
                     CHECK(big.info.name.size > 0);
                 }});
    s.push_back({"tbl.capabilities", "Capability tables: size, version, functions, identity, unknown ids",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     Instance in(open);
                     REQUIRE(in.open() == MSIX_RT_OK);
                     const auto* p = in.p;
                     struct Known {
                         const char* id;
                         std::size_t size;
                         std::size_t fn_bytes; // bytes of function pointers after the header
                     };
                     const Known known[] = {
                         {MSIX_RT_CAP_ENTITY_REMOTE, sizeof(msix_rt_entity_remote_api), 5 * sizeof(void*)},
                         {MSIX_RT_CAP_LOCAL_OBSERVE, sizeof(msix_rt_local_observe_api), 1 * sizeof(void*)},
                         {MSIX_RT_CAP_INPUT_INTENT, sizeof(msix_rt_input_intent_api), 1 * sizeof(void*)},
                         {MSIX_RT_CAP_INPUT_EVENTS, sizeof(msix_rt_input_events_api), 3 * sizeof(void*)},
                         {MSIX_RT_CAP_RENDER_D3D11, sizeof(msix_rt_render_d3d11_api), 1 * sizeof(void*)},
                         {MSIX_RT_CAP_TEST_CONTROL, sizeof(msix_rt_test_control_api), 18 * sizeof(void*)},
                     };
                     for (const auto& k : known) {
                         const void* t = nullptr;
                         const msix_rt_result r = p->query_capability(p->self, to_abi(k.id), 1, &t);
                         CHECK(r == MSIX_RT_OK || r == MSIX_RT_E_UNSUPPORTED);
                         if (r != MSIX_RT_OK) {
                             CHECK(t == nullptr);
                             continue;
                         }
                         REQUIRE(t != nullptr);
                         struct Header {
                             std::uint32_t struct_size, version;
                         };
                         const auto* h = static_cast<const Header*>(t);
                         CHECK(h->struct_size >= k.size);
                         CHECK(h->version >= 1);
                         // Every 0.1 function pointer is non-null: they are the last fn_bytes of the table.
                         const auto* fns = reinterpret_cast<void* const*>(static_cast<const char*>(t) + k.size - k.fn_bytes);
                         for (std::size_t i = 0; i < k.fn_bytes / sizeof(void*); ++i)
                             CHECK(fns[i] != nullptr);
                         const void* again = nullptr;
                         CHECK(p->query_capability(p->self, to_abi(k.id), 1, &again) == MSIX_RT_OK && again == t);
                         const void* future = reinterpret_cast<const void*>(1);
                         CHECK(p->query_capability(p->self, to_abi(k.id), 1000, &future) == MSIX_RT_E_UNSUPPORTED);
                         CHECK(future == nullptr);
                     }
                     const void* t = reinterpret_cast<const void*>(1);
                     CHECK(p->query_capability(p->self, to_abi("vendor.example.unknown"), 1, &t) == MSIX_RT_E_UNSUPPORTED);
                     CHECK(t == nullptr);
                     CHECK(p->query_capability(p->self, to_abi(""), 1, &t) == MSIX_RT_E_UNSUPPORTED);
                     CHECK(p->query_capability(p->self, to_abi(MSIX_RT_CAP_ENTITY_REMOTE), 1, nullptr) ==
                           MSIX_RT_E_INVALID_ARGUMENT);
                 }});

    // ---- state and arguments ----
    s.push_back({"st.lifecycle_states", "Calls before start, double start, required consumer callbacks",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     Instance in(open);
                     REQUIRE(in.open() == MSIX_RT_OK);
                     need_remote(in);
                     in.load_archetype();
                     msix_rt_entity_handle h{1, 1};
                     CHECK(in.create(h) == MSIX_RT_E_WRONG_STATE);
                     CHECK(h.world == 0 && h.slot == 0);
                     std::uint32_t skipped = 7;
                     CHECK(in.present1({1, 1}, skipped) == MSIX_RT_E_WRONG_STATE);
                     CHECK(in.p->start(in.p->self, nullptr) == MSIX_RT_E_INVALID_ARGUMENT);
                     msix_rt_consumer bad = in.consumer;
                     bad.struct_size = 8;
                     CHECK(in.p->start(in.p->self, &bad) == MSIX_RT_E_STRUCT_SIZE);
                     bad = in.consumer;
                     bad.on_frame = nullptr;
                     CHECK(in.p->start(in.p->self, &bad) == MSIX_RT_E_INVALID_ARGUMENT);
                     bad = in.consumer;
                     bad.on_host_event = nullptr;
                     CHECK(in.p->start(in.p->self, &bad) == MSIX_RT_E_INVALID_ARGUMENT);
                     REQUIRE(in.start() == MSIX_RT_OK);
                     CHECK(in.p->start(in.p->self, &in.consumer) == MSIX_RT_E_WRONG_STATE);
                     CHECK(in.rec.events.empty()); // no synthetic WORLD_READY at start (spec §6.2)
                 }});
    s.push_back({"arg.entities", "Invalid create, present and enumerate arguments",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need_remote(in);
                     REQUIRE(in.world() != 0);
                     const auto* r = in.remote;
                     msix_rt_entity_handle h{9, 9};
                     CHECK(in.call([&] { return r->create(r->self, nullptr, &h); }) == MSIX_RT_E_INVALID_ARGUMENT);
                     msix_rt_entity_create_info ci{};
                     ci.struct_size = sizeof ci;
                     ci.archetype = to_abi(in.first_archetype);
                     ci.pose = make_pose(0, 0, 0);
                     CHECK(in.call([&] { return r->create(r->self, &ci, nullptr); }) == MSIX_RT_E_INVALID_ARGUMENT);
                     auto bad = ci;
                     bad.struct_size = 16;
                     h = {9, 9};
                     CHECK(in.call([&] { return r->create(r->self, &bad, &h); }) == MSIX_RT_E_STRUCT_SIZE);
                     CHECK(h.world == 0);
                     bad = ci;
                     bad.pose.position.x = std::numeric_limits<double>::quiet_NaN();
                     CHECK(in.call([&] { return r->create(r->self, &bad, &h); }) == MSIX_RT_E_INVALID_ARGUMENT);
                     bad = ci;
                     bad.pose.orientation.w = std::numeric_limits<float>::infinity();
                     CHECK(in.call([&] { return r->create(r->self, &bad, &h); }) == MSIX_RT_E_INVALID_ARGUMENT);
                     bad = ci;
                     bad.archetype = to_abi("vendor.example.no-such-archetype");
                     CHECK(in.call([&] { return r->create(r->self, &bad, &h); }) == MSIX_RT_E_UNSUPPORTED);
                     bad = ci;
                     bad.archetype = {nullptr, 5};
                     CHECK(MSIX_RT_FAILED(in.call([&] { return r->create(r->self, &bad, &h); })));
                     bad = ci;
                     bad.role = MSIX_RT_ROLE_LOCAL_ECHO;
                     CHECK(in.call([&] { return r->create(r->self, &bad, &h); }) == MSIX_RT_E_UNSUPPORTED);
                     // Out-of-range positions (network input) and non-unit quaternions are invalid (§7.3).
                     bad = ci;
                     bad.pose.position.x = 1e300;
                     CHECK(in.call([&] { return r->create(r->self, &bad, &h); }) == MSIX_RT_E_INVALID_ARGUMENT);
                     bad = ci;
                     bad.pose.orientation = {0.f, 0.f, 0.f, 2.f};
                     CHECK(in.call([&] { return r->create(r->self, &bad, &h); }) == MSIX_RT_E_INVALID_ARGUMENT);
                     {
                         msix_rt_entity_handle ok{};
                         REQUIRE(in.call([&] { return r->create(r->self, &ci, &ok); }) == MSIX_RT_OK);
                         msix_rt_entity_state distant = make_state(ok, make_pose(1e300, 0, 0));
                         msix_rt_entity_state skew = make_state(ok, make_pose(0, 0, 0, {0.f, 0.f, 0.f, 0.5f}));
                         std::uint32_t sk = 0;
                         CHECK(in.call([&] { return r->present(r->self, &distant, 1, sizeof distant, &sk); }) == MSIX_RT_OK && sk == 1);
                         CHECK(in.call([&] { return r->present(r->self, &skew, 1, sizeof skew, &sk); }) == MSIX_RT_OK && sk == 1);
                         CHECK(in.call([&] { return r->retire(r->self, ok); }) == MSIX_RT_OK);
                     }
                     bad = ci;
                     bad.asset = 0xFFFF'FFFF'0000'0001ull;
                     CHECK(in.call([&] { return r->create(r->self, &bad, &h); }) == MSIX_RT_E_NOT_FOUND);
                     CHECK(h.world == 0 && h.slot == 0);
                     CHECK(in.live() == 0);

                     std::uint32_t skipped = 5;
                     CHECK(in.call([&] { return r->present(r->self, nullptr, 0, 0, &skipped); }) == MSIX_RT_OK);
                     CHECK(skipped == 0);
                     CHECK(in.call([&] { return r->present(r->self, nullptr, 1, sizeof(msix_rt_entity_state), &skipped); }) ==
                           MSIX_RT_E_INVALID_ARGUMENT);
                     const msix_rt_entity_state st = make_state({in.world(), 1}, make_pose(0, 0, 0));
                     CHECK(in.call([&] { return r->present(r->self, &st, 1, 16, &skipped); }) == MSIX_RT_E_STRUCT_SIZE);
                     CHECK(in.call([&] { return r->present(r->self, &st, 1, sizeof st, nullptr); }) == MSIX_RT_OK);

                     std::uint32_t count = 0;
                     CHECK(r->enumerate_archetypes(r->self, nullptr, 0, sizeof(msix_rt_archetype_info), nullptr) ==
                           MSIX_RT_E_INVALID_ARGUMENT);
                     REQUIRE(r->enumerate_archetypes(r->self, nullptr, 0, sizeof(msix_rt_archetype_info), &count) == MSIX_RT_OK);
                     CHECK(count >= 1);
                     msix_rt_archetype_info one{};
                     std::uint32_t scratch = 0;
                     CHECK(r->enumerate_archetypes(r->self, &one, 1, 8, &scratch) == MSIX_RT_E_STRUCT_SIZE);
                     std::uint32_t written = 99;
                     CHECK(r->enumerate_archetypes(r->self, &one, 0, sizeof one, &written) == MSIX_RT_INCOMPLETE);
                     CHECK(written == 0);
                     // A newer consumer's larger element: callee reports what it filled.
                     struct Big {
                         msix_rt_archetype_info a;
                         unsigned char newer[16];
                     };
                     REQUIRE(count >= 1);
                     std::vector<Big> big(count);
                     written = 0;
                     CHECK(r->enumerate_archetypes(r->self, &big[0].a, count, sizeof(Big), &written) == MSIX_RT_OK);
                     CHECK(written == count);
                     if (!big.empty())
                         CHECK(big[0].a.struct_size == sizeof(msix_rt_archetype_info));
                 }});

    // ---- thread affinity ----
    s.push_back({"thr.wrong_thread", "Presentation-thread functions refuse other threads; [any] functions work",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     msix_rt_entity_handle h{};
                     if (in.remote)
                         REQUIRE(in.create(h) == MSIX_RT_OK);
                     msix_rt_result q = MSIX_RT_OK, c = MSIX_RT_OK, pr = MSIX_RT_OK, rt = MSIX_RT_OK, ob = MSIX_RT_OK,
                                    in_r = MSIX_RT_OK;
                     std::uint64_t world = 99, now = 0;
                     std::uint32_t is_pt = 7;
                     msix_rt_result in_set_sink = MSIX_RT_OK, in_capture = MSIX_RT_OK, rd_set_sink = MSIX_RT_OK,
                                    enum_off = MSIX_RT_OK;
                     std::uint32_t live_off = 99;
                     msix_rt_result desc = MSIX_RT_E_INTERNAL;
                     std::thread([&] {
                         const void* t = nullptr;
                         q = in.p->query_capability(in.p->self, to_abi(MSIX_RT_CAP_ENTITY_REMOTE), 1, &t);
                         world = in.p->current_world(in.p->self);
                         is_pt = in.p->is_presentation_thread(in.p->self);
                         now = in.p->now_us(in.p->self);
                         in.p->request_frame(in.p->self);
                         msix_rt_provider_info d{};
                         d.struct_size = sizeof d;
                         desc = in.p->describe(in.p->self, &d);
                         if (in.remote) {
                             msix_rt_entity_create_info ci{};
                             ci.struct_size = sizeof ci;
                             ci.archetype = to_abi(in.first_archetype);
                             ci.pose = make_pose(0, 0, 0);
                             msix_rt_entity_handle x{};
                             c = in.remote->create(in.remote->self, &ci, &x);
                             const msix_rt_entity_state st = make_state(h, make_pose(1, 1, 1));
                             std::uint32_t sk = 0;
                             pr = in.remote->present(in.remote->self, &st, 1, sizeof st, &sk);
                             rt = in.remote->retire(in.remote->self, h);
                         }
                         if (in.observe) {
                             msix_rt_local_observation o{};
                             o.struct_size = sizeof o;
                             ob = in.observe->observe_local(in.observe->self, &o);
                         }
                         if (in.intent) {
                             msix_rt_intent it{};
                             it.struct_size = sizeof it;
                             in_r = in.intent->sample_intent(in.intent->self, &it);
                         }
                         if (in.input) {
                             in_set_sink = in.input->set_sink(in.input->self, nullptr);
                             in_capture = in.input->set_capture(in.input->self, MSIX_RT_CAPTURE_KEYBOARD);
                         }
                         if (in.render)
                             rd_set_sink = in.render->set_sink(in.render->self, nullptr);
                         if (in.remote) {
                             live_off = in.remote->live_count(in.remote->self);
                             std::uint32_t n_off = 0;
                             (void)n_off;
                             enum_off = in.remote->enumerate_archetypes(in.remote->self, nullptr, 0, sizeof(msix_rt_archetype_info), &n_off);
                         }
                         in.p->stop(in.p->self);  // ignored off-thread
                         in.p->close(in.p->self); // ignored off-thread
                     }).join();
                     CHECK(q == MSIX_RT_E_WRONG_THREAD);
                     CHECK(world == 0);
                     CHECK(is_pt == 0);
                     CHECK(now > 0);
                     CHECK(desc == MSIX_RT_OK);
                     if (in.remote) {
                         CHECK(c == MSIX_RT_E_WRONG_THREAD);
                         CHECK(pr == MSIX_RT_E_WRONG_THREAD);
                         CHECK(rt == MSIX_RT_E_WRONG_THREAD);
                         CHECK(in.live() == 1); // nothing happened off-thread
                         CHECK(in.retire(h) == MSIX_RT_OK);
                     }
                     if (in.observe)
                         CHECK(ob == MSIX_RT_E_WRONG_THREAD);
                     if (in.intent)
                         CHECK(in_r == MSIX_RT_E_WRONG_THREAD);
                     CHECK(in.world() != 0); // still open and started
                     if (in.input) {
                         CHECK(in_set_sink == MSIX_RT_E_WRONG_THREAD);
                         CHECK(in_capture == MSIX_RT_E_WRONG_THREAD);
                     }
                     if (in.render)
                         CHECK(rd_set_sink == MSIX_RT_E_WRONG_THREAD);
                     if (in.remote) {
                         CHECK(live_off == 0);
                         CHECK(enum_off == MSIX_RT_E_WRONG_THREAD);
                     }
                     // The wrong-thread calls left no state behind: frames and events still flow.
                     if (in.test) {
                         in.rec.clear();
                         need_ok(in.test->pump_frames(in.test->self, 2), "pump_frames");
                         CHECK(in.rec.frames.size() == 2);
                     }
                 }});

    // ---- entities ----
    s.push_back({"ent.create_move_remove", "Create, present and retire; unique slots; live counts",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need_remote(in);
                     msix_rt_entity_handle a{}, b{};
                     REQUIRE(in.create(a, 1) == MSIX_RT_OK);
                     REQUIRE(in.create(b, 2) == MSIX_RT_OK);
                     CHECK(a.world == in.world() && b.world == in.world() && a.slot != b.slot);
                     CHECK(in.live() == 2);
                     msix_rt_entity_state states[2] = {make_state(a, make_pose(3, 0, 0)),
                                                       make_state(b, make_pose(4, 0, 0, quat_from_heading(90)))};
                     std::uint32_t skipped = 9;
                     CHECK(in.call([&] { return in.remote->present(in.remote->self, states, 2, sizeof(msix_rt_entity_state), &skipped); }) ==
                           MSIX_RT_OK);
                     CHECK(skipped == 0);
                     // Teleport hint and velocity flags are accepted.
                     states[0].flags = MSIX_RT_STATE_TELEPORT | MSIX_RT_STATE_HAS_VELOCITY;
                     states[0].linear_velocity = {1, 0, 0};
                     CHECK(in.call([&] { return in.remote->present(in.remote->self, states, 1, sizeof(msix_rt_entity_state), &skipped); }) ==
                           MSIX_RT_OK);
                     CHECK(in.retire(a) == MSIX_RT_OK);
                     CHECK(in.live() == 1);
                     CHECK(in.retire(b) == MSIX_RT_OK);
                     CHECK(in.live() == 0);
                     CHECK(in.rec.nested == 0);
                 }});
    s.push_back({"ent.forged_and_stale", "Forged, stale, null and doubly retired handles have no effect",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need_remote(in);
                     msix_rt_entity_handle a{};
                     REQUIRE(in.create(a) == MSIX_RT_OK);
                     const msix_rt_entity_handle forged[] = {{0, a.slot}, {a.world, a.slot + 1000003}, {a.world + 1, a.slot},
                                                             {a.world - 1, a.slot}, {0, 0},
                                                             {std::numeric_limits<std::uint64_t>::max(), a.slot}};
                     for (auto f : forged) {
                         CHECK(in.retire(f) == MSIX_RT_E_STALE_HANDLE);
                         std::uint32_t sk = 0;
                         CHECK(in.present1(f, sk) == MSIX_RT_OK);
                         CHECK(sk == 1);
                     }
                     CHECK(in.live() == 1);
                     CHECK(in.retire(a) == MSIX_RT_OK);
                     CHECK(in.retire(a) == MSIX_RT_E_STALE_HANDLE);
                     std::uint32_t sk = 0;
                     CHECK(in.present1(a, sk) == MSIX_RT_OK);
                     CHECK(sk == 1);
                     // Entry with a mismatched struct_size is skipped.
                     msix_rt_entity_handle b{};
                     REQUIRE(in.create(b) == MSIX_RT_OK);
                     msix_rt_entity_state st = make_state(b, make_pose(0, 0, 0));
                     st.struct_size = 8;
                     CHECK(in.call([&] { return in.remote->present(in.remote->self, &st, 1, sizeof st, &sk); }) == MSIX_RT_OK);
                     CHECK(sk == 1);
                     CHECK(in.retire(b) == MSIX_RT_OK);
                 }});
    s.push_back({"ent.no_slot_reuse_and_capacity", "(world, slot) never reused; capacity reported with E_CAPACITY",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need_remote(in);
                     std::set<std::pair<std::uint64_t, std::uint64_t>> seen;
                     for (int i = 0; i < 64; ++i) {
                         msix_rt_entity_handle h{};
                         REQUIRE(in.create(h) == MSIX_RT_OK);
                         CHECK(seen.insert({h.world, h.slot}).second);
                         REQUIRE(in.retire(h) == MSIX_RT_OK);
                     }
                     const std::uint32_t cap = in.info.max_entities;
                     if (cap > 0 && cap <= 4096) {
                         std::vector<msix_rt_entity_handle> hs;
                         msix_rt_result r = MSIX_RT_OK;
                         for (std::uint32_t i = 0; i <= cap && r == MSIX_RT_OK; ++i) {
                             msix_rt_entity_handle h{};
                             r = in.create(h);
                             if (r == MSIX_RT_OK)
                                 hs.push_back(h);
                         }
                         CHECK(r == MSIX_RT_E_CAPACITY);
                         CHECK(hs.size() == cap);
                         for (auto h : hs)
                             CHECK(in.retire(h) == MSIX_RT_OK);
                     }
                     CHECK(in.live() == 0);
                 }});

    // ---- observation and intent ----
    s.push_back({"obs.local_and_intent", "Observation and intent are stamped, finite and bounded",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     if (!in.observe && !in.intent)
                         throw Skip{"provider offers neither msix.local.observe nor msix.input.intent", true};
                     if (in.observe) {
                         msix_rt_local_observation o{};
                         o.struct_size = 8;
                         CHECK(in.call([&] { return in.observe->observe_local(in.observe->self, &o); }) == MSIX_RT_E_STRUCT_SIZE);
                         o.struct_size = sizeof o;
                         const msix_rt_result r = in.call([&] { return in.observe->observe_local(in.observe->self, &o); });
                         CHECK(r == MSIX_RT_OK || r == MSIX_RT_E_NOT_FOUND);
                         if (r == MSIX_RT_OK) {
                             CHECK(o.world == in.world());
                             CHECK(o.capture_time_us <= in.p->now_us(in.p->self));
                             CHECK(pose_valid(o.pose));
                         }
                     }
                     if (in.intent) {
                         msix_rt_intent it{};
                         it.struct_size = sizeof it;
                         REQUIRE(in.call([&] { return in.intent->sample_intent(in.intent->self, &it); }) == MSIX_RT_OK);
                         const double len = std::sqrt(double(it.move.x) * it.move.x + double(it.move.y) * it.move.y +
                                                      double(it.move.z) * it.move.z);
                         CHECK(std::isfinite(len) && len <= 1.0001);
                         CHECK(it.world == in.world());
                         if (it.flags & MSIX_RT_INTENT_NO_FOCUS)
                             CHECK(len == 0);
                         if (it.flags & MSIX_RT_INTENT_HAS_HEADING)
                             CHECK(it.heading_deg > -180.f && it.heading_deg <= 180.f);
                     }
                 }});

    // ---- world reloads ----
    s.push_back({"wld.reload", "Reload: LOST(g) then READY(g' > g); old handles stale; new world usable",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "reload_world");
                     need_remote(in);
                     const auto g = in.world();
                     msix_rt_entity_handle a{};
                     REQUIRE(in.create(a) == MSIX_RT_OK);
                     in.rec.clear();
                     // Inside WORLD_LOST the handles are already stale and no world is current
                     // (spec §6.3: invalidate, then announce). retire is allowed there.
                     msix_rt_result retire_inside = MSIX_RT_OK;
                     std::uint64_t world_inside = 99;
                     in.rec.event_hook = [&](const msix_rt_host_event& e) {
                         if (e.type != MSIX_RT_EVENT_WORLD_LOST)
                             return;
                         world_inside = in.p->current_world(in.p->self);
                         retire_inside = in.remote->retire(in.remote->self, a);
                     };
                     need_ok(in.test->reload_world(in.test->self), "reload_world");
                     in.rec.event_hook = nullptr;
                     CHECK(world_inside == 0);
                     CHECK(retire_inside == MSIX_RT_E_STALE_HANDLE);
                     REQUIRE(in.rec.events.size() == 2);
                     CHECK(in.rec.events[0].type == MSIX_RT_EVENT_WORLD_LOST && in.rec.events[0].world == g);
                     CHECK(in.rec.events[1].type == MSIX_RT_EVENT_WORLD_READY && in.rec.events[1].world > g);
                     CHECK(in.world() == in.rec.events[1].world);
                     CHECK(in.live() == 0);
                     CHECK(in.retire(a) == MSIX_RT_E_STALE_HANDLE);
                     std::uint32_t sk = 0;
                     CHECK(in.present1(a, sk) == MSIX_RT_OK && sk == 1);
                     msix_rt_entity_handle b{};
                     REQUIRE(in.create(b) == MSIX_RT_OK);
                     CHECK(b.world == in.world());
                     CHECK(in.retire({g, b.slot}) == MSIX_RT_E_STALE_HANDLE); // old world, new slot
                     CHECK(in.live() == 1);
                     CHECK(in.rec.nested == 0);
                 }});
    s.push_back({"wld.unloaded_window", "Between LOST and READY world-acting calls fail cleanly",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "unload_world");
                     need_remote(in);
                     msix_rt_entity_handle a{};
                     REQUIRE(in.create(a) == MSIX_RT_OK);
                     need_ok(in.test->unload_world(in.test->self), "unload_world");
                     CHECK(in.world() == 0);
                     msix_rt_entity_handle h{};
                     CHECK(in.create(h) == MSIX_RT_E_WORLD_UNAVAILABLE);
                     std::uint32_t sk = 0;
                     CHECK(in.present1(a, sk) == MSIX_RT_E_WORLD_UNAVAILABLE);
                     CHECK(in.retire(a) == MSIX_RT_E_STALE_HANDLE);
                     if (in.observe) {
                         msix_rt_local_observation o{};
                         o.struct_size = sizeof o;
                         CHECK(in.call([&] { return in.observe->observe_local(in.observe->self, &o); }) ==
                               MSIX_RT_E_WORLD_UNAVAILABLE);
                     }
                     in.rec.clear();
                     need_ok(in.test->load_world(in.test->self), "load_world");
                     REQUIRE(in.rec.events.size() == 1);
                     CHECK(in.rec.events[0].type == MSIX_RT_EVENT_WORLD_READY);
                     CHECK(in.create(h) == MSIX_RT_OK);
                 }});
    s.push_back({"wld.repeated_reloads", "100 reloads: strictly increasing generations, no orphaned entities",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "reload_world");
                     need_remote(in);
                     std::uint64_t last = in.world();
                     for (int i = 0; i < 100; ++i) {
                         msix_rt_entity_handle a{}, b{};
                         REQUIRE(in.create(a) == MSIX_RT_OK);
                         REQUIRE(in.create(b) == MSIX_RT_OK);
                         need_ok(in.test->reload_world(in.test->self), "reload_world");
                         const auto now = in.world();
                         CHECK(now > last);
                         last = now;
                         CHECK(in.live() == 0);
                         msix_rt_test_stats st;
                         if (in.stats(st))
                             CHECK(st.live_entities == 0);
                     }
                 }});

    // ---- host-initiated entity loss ----
    s.push_back({"loss.host_destroyed", "Host destroys an entity: on_entity_lost once, handle stale before it",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "destroy_entity");
                     need_remote(in);
                     msix_rt_entity_handle a{}, b{};
                     REQUIRE(in.create(a) == MSIX_RT_OK);
                     REQUIRE(in.create(b) == MSIX_RT_OK);
                     bool stale_inside = false;
                     in.rec.lost.clear();
                     // The handle must already be stale inside the callback (retire is allowed there).
                     in.rec.lost_hook = [&](msix_rt_entity_handle h) {
                         stale_inside = in.remote->retire(in.remote->self, h) == MSIX_RT_E_STALE_HANDLE;
                     };
                     need_ok(in.test->destroy_entity(in.test->self, a, MSIX_RT_E_DEVICE_LOST), "destroy_entity");
                     in.rec.lost_hook = nullptr;
                     CHECK(stale_inside);
                     REQUIRE(in.rec.lost.size() == 1);
                     CHECK(same(in.rec.lost[0].first, a));
                     CHECK(in.rec.lost[0].second == MSIX_RT_E_DEVICE_LOST);
                     CHECK(in.retire(a) == MSIX_RT_E_STALE_HANDLE);
                     CHECK(in.live() == 1);
                     CHECK(in.test->destroy_entity(in.test->self, a, MSIX_RT_E_INTERNAL) == MSIX_RT_E_STALE_HANDLE);
                     CHECK(in.rec.lost.size() == 1);
                     CHECK(in.rec.nested == 0);
                 }});
    s.push_back({"loss.async_failure", "Asynchronous creation that fails is reported by on_entity_lost",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "set_async_creation");
                     need_remote(in);
                     need_ok(in.test->set_async_creation(in.test->self, 4), "set_async_creation");
                     msix_rt_entity_handle a{}, b{};
                     REQUIRE(in.create(a) == MSIX_RT_OK);
                     REQUIRE(in.create(b) == MSIX_RT_OK);
                     std::uint32_t sk = 0;
                     CHECK(in.present1(a, sk, 5) == MSIX_RT_OK && sk == 0); // pending entities accept states
                     need_ok(in.test->fail_next_creation(in.test->self, MSIX_RT_E_OUT_OF_MEMORY), "fail_next_creation");
                     need_ok(in.test->complete_creations(in.test->self), "complete_creations");
                     REQUIRE(in.rec.lost.size() == 1);
                     CHECK(in.rec.lost[0].second == MSIX_RT_E_OUT_OF_MEMORY);
                     const auto failed_h = in.rec.lost[0].first;
                     CHECK(same(failed_h, a) || same(failed_h, b));
                     CHECK(in.retire(failed_h) == MSIX_RT_E_STALE_HANDLE);
                     CHECK(in.live() == 1);
                     msix_rt_test_stats st;
                     if (in.stats(st))
                         CHECK(st.pending_creations == 0);
                 }});

    // ---- generation translation ----
    s.push_back({"gen.translation", "Provider generations translate to a 1,2,3.. consumer sequence; stale data rejected",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "reload_world");
                     GenerationTranslator tr;
                     REQUIRE(tr.ready(in.world()) == 1);
                     std::uint64_t previous_abi = in.world();
                     in.rec.event_hook = [&](const msix_rt_host_event& e) {
                         if (e.type == MSIX_RT_EVENT_WORLD_LOST)
                             tr.lost(e.world);
                         else if (e.type == MSIX_RT_EVENT_WORLD_READY)
                             tr.ready(e.world);
                     };
                     for (std::uint64_t expected = 2; expected <= 6; ++expected) {
                         need_ok(in.test->reload_world(in.test->self), "reload_world");
                         CHECK(tr.current_local() == expected);
                         CHECK(tr.translate(in.world()) == expected);
                         CHECK(tr.translate(previous_abi) == 0); // data from the old world is stale
                         previous_abi = in.world();
                         if (in.observe) {
                             msix_rt_local_observation o{};
                             o.struct_size = sizeof o;
                             if (in.call([&] { return in.observe->observe_local(in.observe->self, &o); }) == MSIX_RT_OK)
                                 CHECK(tr.translate(o.world) == expected); // restamp
                         }
                     }
                     // Out-of-order events are refused by the translator.
                     CHECK(tr.ready(previous_abi + 1) == 0); // a world is current
                     CHECK(tr.lost(previous_abi + 7) == 0);  // not the current world
                     in.rec.event_hook = nullptr;
                 }});

    // ---- re-entrancy ----
    s.push_back({"re.no_nested_world_loss", "World lost inside a consumer call: the call fails, LOST arrives later",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "lose_world_during_next_call");
                     need_remote(in);
                     need_ok(in.test->lose_world_during_next_call(in.test->self), "lose_world_during_next_call");
                     in.rec.clear();
                     msix_rt_entity_handle h{};
                     CHECK(in.create(h) == MSIX_RT_E_WORLD_UNAVAILABLE);
                     CHECK(in.rec.nested == 0);
                     CHECK(in.rec.events.empty()); // nothing delivered inside the call
                     need_ok(in.test->pump_frames(in.test->self, 1), "pump_frames");
                     REQUIRE(!in.rec.events.empty());
                     CHECK(in.rec.events[0].type == MSIX_RT_EVENT_WORLD_LOST);
                     CHECK(in.rec.nested == 0);
                 }});
    s.push_back({"re.forbidden_in_host_event", "Inside on_host_event world-acting calls return E_WRONG_STATE",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "reload_world");
                     need_remote(in);
                     msix_rt_result inside = MSIX_RT_OK;
                     msix_rt_result present_inside = MSIX_RT_OK, capture_inside = MSIX_RT_E_WRONG_STATE;
                     std::uint64_t world_inside = 1;
                     in.rec.event_hook = [&](const msix_rt_host_event& e) {
                         if (e.type != MSIX_RT_EVENT_WORLD_READY)
                             return;
                         msix_rt_entity_handle h{};
                         msix_rt_entity_create_info ci{};
                         ci.struct_size = sizeof ci;
                         ci.archetype = to_abi(in.first_archetype);
                         ci.pose = make_pose(0, 0, 0);
                         inside = in.remote->create(in.remote->self, &ci, &h);
                         world_inside = in.p->current_world(in.p->self);
                         const msix_rt_entity_state st = make_state({e.world, 1}, make_pose(0, 0, 0));
                         std::uint32_t sk = 0;
                         present_inside = in.remote->present(in.remote->self, &st, 1, sizeof st, &sk);
                         if (in.input)
                             capture_inside = in.input->set_capture(in.input->self, MSIX_RT_CAPTURE_KEYBOARD);
                     };
                     need_ok(in.test->reload_world(in.test->self), "reload_world");
                     CHECK(inside == MSIX_RT_E_WRONG_STATE);
                     CHECK(present_inside == MSIX_RT_E_WRONG_STATE);
                     CHECK(capture_inside == MSIX_RT_E_WRONG_STATE);
                     CHECK(world_inside == in.world());
                     in.rec.event_hook = nullptr;
                     // The same rule inside on_entity_lost.
                     msix_rt_entity_handle a{};
                     REQUIRE(in.create(a) == MSIX_RT_OK);
                     msix_rt_result in_lost = MSIX_RT_OK;
                     in.rec.lost_hook = [&](msix_rt_entity_handle) {
                         msix_rt_entity_handle h{};
                         msix_rt_entity_create_info ci{};
                         ci.struct_size = sizeof ci;
                         ci.archetype = to_abi(in.first_archetype);
                         ci.pose = make_pose(0, 0, 0);
                         in_lost = in.remote->create(in.remote->self, &ci, &h);
                     };
                     if (in.test->destroy_entity(in.test->self, a, MSIX_RT_E_NOT_FOUND) == MSIX_RT_OK)
                         CHECK(in_lost == MSIX_RT_E_WRONG_STATE);
                     in.rec.lost_hook = nullptr;
                 }});
    s.push_back({"re.stop_inside_frame", "stop inside on_frame with entities and sinks: released, nothing afterwards",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "pump_frames");
                     need_remote(in);
                     msix_rt_entity_handle a{};
                     REQUIRE(in.create(a) == MSIX_RT_OK);
                     int inputs = 0;
                     msix_rt_input_sink is{};
                     is.struct_size = sizeof is;
                     is.self = &inputs;
                     is.on_input = [](void* self, const msix_rt_input_event*) noexcept -> std::uint32_t {
                         ++*static_cast<int*>(self);
                         return MSIX_RT_INPUT_PASS;
                     };
                     if (in.input)
                         REQUIRE(in.call([&] { return in.input->set_sink(in.input->self, &is); }) == MSIX_RT_OK);
                     in.rec.frame_hook = [&](const msix_rt_frame_info&) { in.p->stop(in.p->self); };
                     in.rec.clear();
                     need_ok(in.test->pump_frames(in.test->self, 3), "pump_frames");
                     in.rec.frame_hook = nullptr;
                     in.rec.stopped = true;
                     CHECK(in.rec.frames.size() == 1); // deferred stop completed after the first frame
                     CHECK(in.live() == 0);
                     CHECK(in.retire(a) == MSIX_RT_E_STALE_HANDLE);
                     if (in.input) {
                         msix_rt_input_event e{};
                         e.struct_size = sizeof e;
                         e.kind = MSIX_RT_INPUT_KEY_DOWN;
                         if (in.test->post_input(in.test->self, &e, 1, sizeof e) == MSIX_RT_OK)
                             (void)in.test->pump_input(in.test->self);
                         CHECK(inputs == 0);
                     }
                     CHECK(in.rec.after_stop == 0);
                     CHECK(in.start() == MSIX_RT_OK);
                 }});
    s.push_back({"re.stop_inside_callback", "stop inside WORLD_LOST is deferred; READY is not delivered",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "reload_world");
                     in.rec.event_hook = [&](const msix_rt_host_event& e) {
                         if (e.type == MSIX_RT_EVENT_WORLD_LOST)
                             in.p->stop(in.p->self);
                     };
                     in.rec.clear();
                     need_ok(in.test->reload_world(in.test->self), "reload_world");
                     in.rec.event_hook = nullptr;
                     in.rec.stopped = true;
                     CHECK(in.rec.events.size() == 1 && in.rec.events[0].type == MSIX_RT_EVENT_WORLD_LOST);
                     CHECK(in.world() != 0); // the host world moved on regardless
                     (void)in.test->pump_frames(in.test->self, 3);
                     CHECK(in.rec.frames.empty());
                     CHECK(in.rec.after_stop == 0);
                     if (in.remote) {
                         msix_rt_entity_handle h{};
                         CHECK(in.create(h) == MSIX_RT_E_WRONG_STATE);
                     }
                     CHECK(in.start() == MSIX_RT_OK); // restartable
                 }});
    s.push_back({"re.close_inside_callback", "close inside a callback is ignored; the provider stays usable",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "pump_frames");
                     int closes = 0;
                     in.rec.frame_hook = [&](const msix_rt_frame_info&) {
                         if (closes++ == 0)
                             in.p->close(in.p->self);
                     };
                     need_ok(in.test->pump_frames(in.test->self, 2), "pump_frames");
                     in.rec.frame_hook = nullptr;
                     CHECK(in.rec.frames.size() == 2);
                     CHECK(in.p->is_presentation_thread(in.p->self) == 1u);
                     CHECK(in.world() != 0);
                 }});

    // ---- queues ----
    s.push_back({"q.async_creation_full", "Bounded pending creations return E_QUEUE_FULL, then drain",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "set_async_creation");
                     need_remote(in);
                     need_ok(in.test->set_async_creation(in.test->self, 2), "set_async_creation");
                     msix_rt_entity_handle a{}, b{}, c{};
                     REQUIRE(in.create(a) == MSIX_RT_OK);
                     REQUIRE(in.create(b) == MSIX_RT_OK);
                     CHECK(in.create(c) == MSIX_RT_E_QUEUE_FULL);
                     CHECK(c.world == 0);
                     need_ok(in.test->complete_creations(in.test->self), "complete_creations");
                     CHECK(in.create(c) == MSIX_RT_OK);
                     CHECK(in.live() == 3);
                     CHECK(in.rec.lost.empty());
                 }});
    s.push_back({"q.input_flood", "Input queue is bounded, coalesces moves and reports drops",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "post_input");
                     if (!in.input)
                         throw Skip{"provider does not offer msix.input.events", true};
                     struct Sink {
                         std::vector<msix_rt_input_event> got;
                         std::vector<std::string> texts;
                         std::uint64_t dropped = 0;
                     } sink;
                     msix_rt_input_sink s{};
                     s.struct_size = sizeof s;
                     s.self = &sink;
                     s.on_input = [](void* self, const msix_rt_input_event* e) noexcept -> std::uint32_t {
                         auto* k = static_cast<Sink*>(self);
                         try {
                             k->got.push_back(*e);
                             k->texts.emplace_back(to_view(e->text));
                             k->dropped += e->dropped_before;
                         } catch (...) {
                         }
                         return MSIX_RT_INPUT_CONSUMED;
                     };
                     REQUIRE(in.call([&] { return in.input->set_sink(in.input->self, &s); }) == MSIX_RT_OK);
                     // 50 mouse moves coalesce into one.
                     std::vector<msix_rt_input_event> moves(50);
                     for (int i = 0; i < 50; ++i) {
                         moves[i] = {};
                         moves[i].struct_size = sizeof(msix_rt_input_event);
                         moves[i].kind = MSIX_RT_INPUT_MOUSE_MOVE;
                         moves[i].x = i;
                     }
                     need_ok(in.test->post_input(in.test->self, moves.data(), 50, sizeof(msix_rt_input_event)), "post_input");
                     need_ok(in.test->pump_input(in.test->self), "pump_input");
                     REQUIRE(sink.got.size() == 1);
                     CHECK(sink.got[0].x == 49);
                     // Text keeps its bytes (UTF-8).
                     msix_rt_input_event t{};
                     t.struct_size = sizeof t;
                     t.kind = MSIX_RT_INPUT_TEXT;
                     t.text = to_abi("\xC3\xA9");
                     need_ok(in.test->post_input(in.test->self, &t, 1, sizeof t), "post_input");
                     need_ok(in.test->pump_input(in.test->self), "pump_input");
                     REQUIRE(sink.texts.size() == 2);
                     CHECK(sink.texts[1] == "\xC3\xA9");
                     // A flood of distinct keys overflows the bounded queue.
                     std::vector<msix_rt_input_event> keys(5000);
                     for (int i = 0; i < 5000; ++i) {
                         keys[i] = {};
                         keys[i].struct_size = sizeof(msix_rt_input_event);
                         keys[i].kind = (i % 2) ? MSIX_RT_INPUT_KEY_UP : MSIX_RT_INPUT_KEY_DOWN;
                         keys[i].virtual_key = 0x41;
                     }
                     sink.got.clear();
                     need_ok(in.test->post_input(in.test->self, keys.data(), 5000, sizeof(msix_rt_input_event)), "post_input");
                     need_ok(in.test->pump_input(in.test->self), "pump_input");
                     CHECK(!sink.got.empty() && sink.got.size() < 5000);
                     CHECK(sink.dropped + sink.got.size() == 5000);
                     msix_rt_test_stats st;
                     if (in.stats(st))
                         CHECK(st.input_dropped >= 5000 - sink.got.size());
                     CHECK(in.call([&] { return in.input->set_capture(in.input->self, MSIX_RT_CAPTURE_KEYBOARD | MSIX_RT_CAPTURE_TEXT); }) == MSIX_RT_OK);
                     CHECK(in.call([&] { return in.input->set_cursor_visible(in.input->self, 1); }) == MSIX_RT_OK);
                     CHECK(in.call([&] { return in.input->set_sink(in.input->self, nullptr); }) == MSIX_RT_OK);
                 }});

    // ---- frames and pause ----
    s.push_back({"frm.paused_and_requested", "PAUSED/RESUMED events; frames flagged; request_frame honoured",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "set_paused");
                     in.rec.clear();
                     need_ok(in.test->set_paused(in.test->self, 1), "set_paused");
                     REQUIRE(!in.rec.events.empty());
                     CHECK(in.rec.events.back().type == MSIX_RT_EVENT_PAUSED);
                     need_ok(in.test->pump_frames(in.test->self, 2), "pump_frames");
                     if (in.info.flags & MSIX_RT_PROVIDER_FRAMES_WHILE_PAUSED) {
                         REQUIRE(in.rec.frames.size() == 2);
                         CHECK(in.rec.frames[0].flags & MSIX_RT_FRAME_PAUSED);
                     }
                     need_ok(in.test->set_paused(in.test->self, 0), "set_paused");
                     CHECK(in.rec.events.back().type == MSIX_RT_EVENT_RESUMED);
                     std::thread([&] { in.p->request_frame(in.p->self); }).join();
                     in.rec.frames.clear();
                     need_ok(in.test->pump_frames(in.test->self, 1), "pump_frames");
                     REQUIRE(in.rec.frames.size() == 1);
                     CHECK(in.rec.frames[0].flags & MSIX_RT_FRAME_REQUESTED);
                     CHECK(in.rec.frames[0].world == in.world());
                     CHECK(in.rec.frames[0].frame_index > 0);
                 }});

    // ---- rendering ----
    s.push_back({"rnd.sink_lifecycle", "Render sink: CREATED first, overlays, device loss, DETACHED last",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "render_frames");
                     if (!in.render)
                         throw Skip{"provider does not offer msix.render.d3d11", true};
                     struct Log {
                         std::vector<std::uint32_t> calls; // device events; 100 = overlay
                         bool bad_frame = false, wrong_thread = false;
                         std::uint32_t thread = 0;
                     } log;
                     log.thread = in.render->render_thread_id;
                     msix_rt_render_d3d11_sink s{};
                     s.struct_size = sizeof s;
                     s.self = &log;
                     s.on_device_event = [](void* self, std::uint32_t ev, void* dev, std::uint32_t, std::uint32_t,
                                            std::uint32_t) noexcept {
                         auto* l = static_cast<Log*>(self);
                         try {
                             l->calls.push_back(ev);
                         } catch (...) {
                         }
                         if ((ev == MSIX_RT_DEVICE_CREATED && dev == nullptr) || (ev == MSIX_RT_DEVICE_LOST && dev != nullptr))
                             l->bad_frame = true;
                         if (GetCurrentThreadId() != l->thread)
                             l->wrong_thread = true;
                     };
                     s.on_overlay = [](void* self, const msix_rt_d3d11_frame* f) noexcept {
                         auto* l = static_cast<Log*>(self);
                         try {
                             l->calls.push_back(100);
                         } catch (...) {
                         }
                         if (!f || f->struct_size < sizeof(msix_rt_d3d11_frame) || !f->device || !f->context ||
                             !f->render_target || f->width == 0 || f->height == 0)
                             l->bad_frame = true;
                         if (GetCurrentThreadId() != l->thread)
                             l->wrong_thread = true;
                     };
                     REQUIRE(in.call([&] { return in.render->set_sink(in.render->self, &s); }) == MSIX_RT_OK);
                     need_ok(in.test->render_frames(in.test->self, 2), "render_frames");
                     REQUIRE(log.calls.size() >= 3);
                     CHECK(log.calls[0] == MSIX_RT_DEVICE_CREATED);
                     CHECK(log.calls[1] == 100 && log.calls[2] == 100);
                     const auto before = log.calls.size();
                     need_ok(in.test->simulate_device_loss(in.test->self), "simulate_device_loss");
                     REQUIRE(log.calls.size() == before + 2);
                     CHECK(log.calls[before] == MSIX_RT_DEVICE_LOST && log.calls[before + 1] == MSIX_RT_DEVICE_CREATED);
                     need_ok(in.test->render_frames(in.test->self, 1), "render_frames");
                     CHECK(log.calls.back() == 100);
                     CHECK(in.call([&] { return in.render->set_sink(in.render->self, nullptr); }) == MSIX_RT_OK);
                     CHECK(log.calls.back() == MSIX_RT_DEVICE_DETACHED);
                     const auto after = log.calls.size();
                     need_ok(in.test->render_frames(in.test->self, 2), "render_frames");
                     CHECK(log.calls.size() == after); // no call after DETACHED
                     CHECK(!log.bad_frame);
                     CHECK(!log.wrong_thread);
                 }});

    s.push_back({"rnd.sink_replacement", "Replacing a render sink: A gets DETACHED (with its device) last, B gets CREATED first",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "render_frames");
                     if (!in.render)
                         throw Skip{"provider does not offer msix.render.d3d11", true};
                     struct Log {
                         std::vector<std::uint32_t> calls; // device events; 100 = overlay
                         bool detached_without_device = false;
                     } a, b;
                     auto make = [](Log& l) {
                         msix_rt_render_d3d11_sink s{};
                         s.struct_size = sizeof s;
                         s.self = &l;
                         s.on_device_event = [](void* self, std::uint32_t ev, void* dev, std::uint32_t, std::uint32_t,
                                                std::uint32_t) noexcept {
                             auto* x = static_cast<Log*>(self);
                             try {
                                 x->calls.push_back(ev);
                             } catch (...) {
                             }
                             if (ev == MSIX_RT_DEVICE_DETACHED && dev == nullptr)
                                 x->detached_without_device = true;
                         };
                         s.on_overlay = [](void* self, const msix_rt_d3d11_frame*) noexcept {
                             try {
                                 static_cast<Log*>(self)->calls.push_back(100);
                             } catch (...) {
                             }
                         };
                         return s;
                     };
                     const msix_rt_render_d3d11_sink sa = make(a), sb = make(b);
                     REQUIRE(in.call([&] { return in.render->set_sink(in.render->self, &sa); }) == MSIX_RT_OK);
                     need_ok(in.test->render_frames(in.test->self, 1), "render_frames");
                     REQUIRE(in.call([&] { return in.render->set_sink(in.render->self, &sb); }) == MSIX_RT_OK);
                     REQUIRE(!a.calls.empty());
                     CHECK(a.calls.back() == MSIX_RT_DEVICE_DETACHED);
                     CHECK(!a.detached_without_device);
                     const auto a_count = a.calls.size();
                     need_ok(in.test->render_frames(in.test->self, 2), "render_frames");
                     CHECK(a.calls.size() == a_count); // nothing reaches A after its DETACHED
                     REQUIRE(b.calls.size() >= 3);
                     CHECK(b.calls[0] == MSIX_RT_DEVICE_CREATED && b.calls[1] == 100 && b.calls[2] == 100);
                     CHECK(in.call([&] { return in.render->set_sink(in.render->self, nullptr); }) == MSIX_RT_OK);
                     CHECK(b.calls.back() == MSIX_RT_DEVICE_DETACHED);
                 }});
    s.push_back({"host.capability_exit_force_stop", "CAPABILITY_LOST disables a table; EXIT_REQUESTED; host-forced stop",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "lose_capability");
                     if (!MSIX_RT_HAS_FUNCTION(in.test, msix_rt_test_control_api, force_stop))
                         throw Skip{"test control table predates lose_capability/request_exit/force_stop"};
                     need_remote(in);
                     msix_rt_entity_handle a{};
                     REQUIRE(in.create(a) == MSIX_RT_OK);
                     in.rec.clear();
                     need_ok(in.test->lose_capability(in.test->self, to_abi(MSIX_RT_CAP_ENTITY_REMOTE)), "lose_capability");
                     REQUIRE(!in.rec.events.empty());
                     CHECK(in.rec.events.back().type == MSIX_RT_EVENT_CAPABILITY_LOST);
                     CHECK(!in.rec.event_caps.empty() && in.rec.event_caps.back() == MSIX_RT_CAP_ENTITY_REMOTE);
                     msix_rt_entity_handle h{};
                     CHECK(in.create(h) == MSIX_RT_E_WRONG_STATE);
                     std::uint32_t sk = 0;
                     CHECK(in.present1(a, sk) == MSIX_RT_E_WRONG_STATE);
                     in.rec.clear();
                     need_ok(in.test->request_exit(in.test->self), "request_exit");
                     REQUIRE(!in.rec.events.empty());
                     CHECK(in.rec.events.back().type == MSIX_RT_EVENT_EXIT_REQUESTED);
                     // The host tears down on its own: nothing is delivered afterwards.
                     need_ok(in.test->force_stop(in.test->self), "force_stop");
                     in.rec.stopped = true;
                     in.started = false;
                     (void)in.test->pump_frames(in.test->self, 3);
                     (void)in.test->reload_world(in.test->self);
                     CHECK(in.rec.after_stop == 0);
                     CHECK(in.live() == 0);
                     if (in.input)
                         CHECK(in.input->set_sink(in.input->self, nullptr) == MSIX_RT_OK); // OK in every state
                     msix_rt_test_stats st;
                     if (in.stats(st))
                         CHECK(st.callbacks_after_stop == 0 && st.live_entities == 0);
                 }});
    // ---- shutdown, restart, cleanup ----
    s.push_back({"sd.stop_releases_everything", "stop releases entities and sinks; nothing is called afterwards",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need(in, "pump_frames");
                     need_remote(in);
                     msix_rt_entity_handle a{};
                     REQUIRE(in.create(a) == MSIX_RT_OK);
                     struct Counter {
                         int input = 0, render = 0;
                         std::uint32_t last_render = 0;
                     } counter;
                     msix_rt_input_sink is{};
                     is.struct_size = sizeof is;
                     is.self = &counter;
                     is.on_input = [](void* self, const msix_rt_input_event*) noexcept -> std::uint32_t {
                         ++static_cast<Counter*>(self)->input;
                         return MSIX_RT_INPUT_PASS;
                     };
                     msix_rt_render_d3d11_sink rs{};
                     rs.struct_size = sizeof rs;
                     rs.self = &counter;
                     rs.on_device_event = [](void* self, std::uint32_t ev, void*, std::uint32_t, std::uint32_t, std::uint32_t) noexcept {
                         ++static_cast<Counter*>(self)->render;
                         static_cast<Counter*>(self)->last_render = ev;
                     };
                     rs.on_overlay = [](void* self, const msix_rt_d3d11_frame*) noexcept {
                         ++static_cast<Counter*>(self)->render;
                         static_cast<Counter*>(self)->last_render = 100;
                     };
                     if (in.input) {
                         REQUIRE(in.call([&] { return in.input->set_sink(in.input->self, &is); }) == MSIX_RT_OK);
                         CHECK(in.call([&] { return in.input->set_capture(in.input->self, MSIX_RT_CAPTURE_MOUSE); }) == MSIX_RT_OK);
                     }
                     bool rendered = false;
                     if (in.render) {
                         REQUIRE(in.call([&] { return in.render->set_sink(in.render->self, &rs); }) == MSIX_RT_OK);
                         rendered = in.test->render_frames(in.test->self, 1) == MSIX_RT_OK;
                     }
                     in.stop();
                     if (in.render && rendered)
                         CHECK(counter.last_render == MSIX_RT_DEVICE_DETACHED);
                     CHECK(in.live() == 0);
                     const int input_before = counter.input, render_before = counter.render;
                     (void)in.test->pump_frames(in.test->self, 3);
                     if (in.render)
                         (void)in.test->render_frames(in.test->self, 2);
                     if (in.input) {
                         msix_rt_input_event e{};
                         e.struct_size = sizeof e;
                         e.kind = MSIX_RT_INPUT_KEY_DOWN;
                         (void)in.test->post_input(in.test->self, &e, 1, sizeof e);
                         (void)in.test->pump_input(in.test->self);
                         // set_sink(NULL) is OK in every state (spec §6.1)
                         CHECK(in.input->set_sink(in.input->self, nullptr) == MSIX_RT_OK);
                     }
                     if (in.render)
                         CHECK(in.render->set_sink(in.render->self, nullptr) == MSIX_RT_OK);
                     CHECK(counter.input == input_before);
                     CHECK(counter.render == render_before);
                     CHECK(in.rec.after_stop == 0);
                     msix_rt_test_stats st;
                     if (in.stats(st)) {
                         CHECK(st.callbacks_after_stop == 0);
                         CHECK(st.nested_deliveries == 0);
                         CHECK(st.live_entities == 0);
                         CHECK(st.sinks_registered == 0);
                     }
                 }});
    s.push_back({"rs.restart", "Restart keeps the world generation; handles from before stop stay stale",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     need_remote(in);
                     const auto g = in.world();
                     msix_rt_entity_handle a{};
                     REQUIRE(in.create(a) == MSIX_RT_OK);
                     in.stop();
                     CHECK(in.retire(a) == MSIX_RT_E_STALE_HANDLE); // stop released everything
                     in.rec.clear();
                     REQUIRE(in.start() == MSIX_RT_OK);
                     CHECK(in.rec.events.empty());
                     CHECK(in.world() == g);
                     CHECK(in.retire(a) == MSIX_RT_E_STALE_HANDLE);
                     msix_rt_entity_handle b{};
                     REQUIRE(in.create(b) == MSIX_RT_OK);
                     CHECK(b.world == g && b.slot != a.slot);
                     for (int i = 0; i < 5; ++i) { // repeated stop/start cycles
                         in.stop();
                         REQUIRE(in.start() == MSIX_RT_OK);
                     }
                     CHECK(in.live() == 0);
                 }});
    s.push_back({"sd.close_and_reopen_cycles", "20 open/start/stop/close cycles leave nothing behind",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     for (int i = 0; i < 20; ++i) {
                         Instance in(open);
                         REQUIRE(in.open() == MSIX_RT_OK);
                         in.load_archetype();
                         REQUIRE(in.start() == MSIX_RT_OK);
                         if (in.remote) {
                             msix_rt_entity_handle h{};
                             REQUIRE(in.create(h) == MSIX_RT_OK);
                         }
                         msix_rt_test_stats st;
                         if (in.stats(st))
                             CHECK(st.callbacks_after_stop == 0 && st.nested_deliveries == 0);
                         in.stop();
                         in.close();
                         CHECK(in.rec.after_stop == 0);
                     }
                 }});
    // ---- provisional: msix.character ----
    s.push_back({"chr.contract", "Character: description is consistent; validate/apply report issues; read-back",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     const auto* c = in.cap<msix_rt_character_api>(MSIX_RT_CAP_CHARACTER, 1);
                     if (!c)
                         throw Skip{"provider does not offer msix.character", true};
                     need_remote(in);
                     std::uint32_t n = 0;
                     REQUIRE(c->enumerate_archetypes(c->self, nullptr, 0, sizeof(msix_rt_character_archetype_info), &n) == MSIX_RT_OK);
                     REQUIRE(n > 0);
                     std::vector<msix_rt_character_archetype_info> arch(n);
                     REQUIRE(MSIX_RT_SUCCEEDED(c->enumerate_archetypes(c->self, arch.data(), n, sizeof(msix_rt_character_archetype_info), &n)));
                     bool any_local = false;
                     std::string chosen;
                     std::vector<msix_rt_appearance_param_info> chosen_params;
                     for (std::uint32_t a = 0; a < n; ++a) {
                         any_local = any_local || (arch[a].features & MSIX_RT_CHAR_LOCAL_READBACK);
                         std::uint32_t pc = 0;
                         REQUIRE(c->enumerate_parameters(c->self, arch[a].id, nullptr, 0, sizeof(msix_rt_appearance_param_info), &pc) == MSIX_RT_OK);
                         CHECK(pc == arch[a].parameter_count);
                         std::vector<msix_rt_appearance_param_info> params(pc);
                         REQUIRE(MSIX_RT_SUCCEEDED(c->enumerate_parameters(c->self, arch[a].id, params.data(), pc, sizeof(msix_rt_appearance_param_info), &pc)));
                         std::set<std::string> ids;
                         for (const auto& p : params) {
                             CHECK(p.kind >= MSIX_RT_PARAM_SCALAR && p.kind <= MSIX_RT_PARAM_ACCESSORY);
                             CHECK(p.id.size > 0 && ids.insert(std::string(to_view(p.id))).second);
                             CHECK(p.min <= p.max);
                             if (p.kind == MSIX_RT_PARAM_SCALAR || p.kind == MSIX_RT_PARAM_MORPH || p.kind == MSIX_RT_PARAM_INTEGER)
                                 CHECK(p.default_value >= p.min && p.default_value <= p.max);
                             if (p.kind >= MSIX_RT_PARAM_OPTION) {
                                 std::uint32_t oc = 0;
                                 CHECK(c->enumerate_options(c->self, arch[a].id, p.id, nullptr, 0, sizeof(msix_rt_appearance_option_info), &oc) == MSIX_RT_OK);
                                 CHECK(oc == p.option_count);
                             }
                         }
                         if (chosen.empty() && !params.empty()) {
                             chosen.assign(to_view(arch[a].id));
                             chosen_params = params;
                         }
                     }
                     std::uint32_t none = 0;
                     CHECK(c->enumerate_parameters(c->self, to_abi("vendor.example.no-such"), nullptr, 0, sizeof(msix_rt_appearance_param_info), &none) ==
                           MSIX_RT_E_NOT_FOUND);
                     REQUIRE(!chosen.empty());

                     // A valid value for every parameter, from the description alone.
                     std::vector<std::string> option_storage(chosen_params.size());
                     std::vector<msix_rt_appearance_value> valid;
                     for (std::size_t i = 0; i < chosen_params.size(); ++i) {
                         const auto& p = chosen_params[i];
                         msix_rt_appearance_value v{};
                         v.param = p.id;
                         if (p.kind == MSIX_RT_PARAM_SCALAR || p.kind == MSIX_RT_PARAM_MORPH) {
                             v.value.type = MSIX_RT_VALUE_FLOAT64;
                             v.value.as.f = p.max;
                         } else if (p.kind == MSIX_RT_PARAM_INTEGER) {
                             v.value.type = MSIX_RT_VALUE_INT64;
                             v.value.as.i = static_cast<std::int64_t>(p.max);
                         } else if (p.kind == MSIX_RT_PARAM_COLOR) {
                             v.value.type = MSIX_RT_VALUE_VEC3;
                             v.value.as.v = {0.2, 0.4, 0.6};
                         } else {
                             msix_rt_appearance_option_info opts[64]{};
                             std::uint32_t oc = 64;
                             if (p.option_count == 0 ||
                                 MSIX_RT_FAILED(c->enumerate_options(c->self, to_abi(chosen), p.id, opts, 64, sizeof(msix_rt_appearance_option_info), &oc)) || oc == 0)
                                 continue;
                             option_storage[i].assign(to_view(opts[oc - 1].id));
                             v.value.type = MSIX_RT_VALUE_STRING;
                             v.value.as.s = to_abi(option_storage[i]);
                         }
                         valid.push_back(v);
                     }
                     std::uint32_t ic = 99;
                     CHECK(c->validate_appearance(c->self, to_abi(chosen), valid.data(), std::uint32_t(valid.size()), nullptr, 0,
                                                  sizeof(msix_rt_appearance_issue), &ic) == MSIX_RT_OK);
                     CHECK(ic == 0);

                     // Every kind of invalid request is reported, item by item.
                     REQUIRE(!valid.empty());
                     std::vector<msix_rt_appearance_value> bad;
                     msix_rt_appearance_value unknown{};
                     unknown.param = to_abi("vendor.example.no-such-param");
                     unknown.value.type = MSIX_RT_VALUE_FLOAT64;
                     bad.push_back(unknown);
                     msix_rt_appearance_value wrong = valid[0];
                     wrong.value.type = MSIX_RT_VALUE_ENTITY;
                     bad.push_back(wrong);
                     bad.push_back(valid[0]); // duplicate of index 1's parameter
                     msix_rt_appearance_issue issues[8]{};
                     ic = 0;
                     CHECK(c->validate_appearance(c->self, to_abi(chosen), bad.data(), std::uint32_t(bad.size()), issues, 8,
                                                  sizeof(msix_rt_appearance_issue), &ic) == MSIX_RT_E_INVALID_ARGUMENT);
                     CHECK(ic == 3);
                     if (ic == 3) {
                         CHECK(issues[0].index == 0 && issues[0].code == MSIX_RT_ISSUE_UNKNOWN_PARAM);
                         CHECK(issues[1].index == 1 && issues[1].code == MSIX_RT_ISSUE_WRONG_TYPE);
                         CHECK(issues[2].index == 2 && issues[2].code == MSIX_RT_ISSUE_DUPLICATE);
                     }
                     for (std::size_t i = 0; i < chosen_params.size(); ++i) { // out of range / unknown option
                         const auto& p = chosen_params[i];
                         msix_rt_appearance_value v{};
                         v.param = p.id;
                         std::uint32_t expect = 0;
                         if (p.kind == MSIX_RT_PARAM_SCALAR || p.kind == MSIX_RT_PARAM_MORPH) {
                             v.value.type = MSIX_RT_VALUE_FLOAT64;
                             v.value.as.f = p.max + 1.0;
                             expect = MSIX_RT_ISSUE_OUT_OF_RANGE;
                         } else if (p.kind == MSIX_RT_PARAM_COMPONENT || p.kind == MSIX_RT_PARAM_OPTION || p.kind == MSIX_RT_PARAM_ACCESSORY) {
                             v.value.type = MSIX_RT_VALUE_STRING;
                             v.value.as.s = to_abi("vendor.example.no-such-option");
                             expect = MSIX_RT_ISSUE_UNKNOWN_OPTION;
                         } else {
                             continue;
                         }
                         ic = 0;
                         CHECK(c->validate_appearance(c->self, to_abi(chosen), &v, 1, issues, 8, sizeof(msix_rt_appearance_issue), &ic) ==
                               MSIX_RT_E_INVALID_ARGUMENT);
                         CHECK(ic == 1 && issues[0].code == expect);
                     }

                     // Apply to an entity, read back, atomic and partial requests.
                     msix_rt_entity_handle h{};
                     REQUIRE(in.create(h, 0, chosen.c_str()) == MSIX_RT_OK);
                     ic = 99;
                     CHECK(in.call([&] { return c->apply_appearance(c->self, h, 0, valid.data(), std::uint32_t(valid.size()), issues, 8,
                                                                    sizeof(msix_rt_appearance_issue), &ic); }) == MSIX_RT_OK);
                     CHECK(ic == 0);
                     std::vector<msix_rt_appearance_value> back(chosen_params.size());
                     std::uint32_t bc = std::uint32_t(back.size());
                     REQUIRE(c->get_appearance(c->self, h, back.data(), bc, &bc) == MSIX_RT_OK);
                     auto find_back = [&](msix_rt_string_view id) -> const msix_rt_value* {
                         for (std::uint32_t i = 0; i < bc; ++i)
                             if (to_view(back[i].param) == to_view(id))
                                 return &back[i].value;
                         return nullptr;
                     };
                     for (const auto& v : valid) {
                         const msix_rt_value* got = find_back(v.param);
                         CHECK(got != nullptr && got->type == v.value.type);
                         if (got && v.value.type == MSIX_RT_VALUE_STRING)
                             CHECK(to_view(got->as.s) == to_view(v.value.as.s));
                         if (got && v.value.type == MSIX_RT_VALUE_FLOAT64)
                             CHECK(std::fabs(got->as.f - v.value.as.f) < 1e-6);
                     }
                     // Atomic with one invalid value: nothing changes.
                     std::vector<msix_rt_appearance_value> mixed = {unknown};
                     std::string changed_option;
                     for (std::size_t i = 0; i < chosen_params.size(); ++i)
                         if (chosen_params[i].kind == MSIX_RT_PARAM_SCALAR && (chosen_params[i].flags & MSIX_RT_PARAM_RUNTIME_MUTABLE)) {
                             msix_rt_appearance_value v{};
                             v.param = chosen_params[i].id;
                             v.value.type = MSIX_RT_VALUE_FLOAT64;
                             v.value.as.f = chosen_params[i].min;
                             mixed.push_back(v);
                             break;
                         }
                     ic = 0;
                     CHECK(in.call([&] { return c->apply_appearance(c->self, h, MSIX_RT_APPLY_ATOMIC, mixed.data(), std::uint32_t(mixed.size()),
                                                                    issues, 8, sizeof(msix_rt_appearance_issue), &ic); }) == MSIX_RT_E_INVALID_ARGUMENT);
                     CHECK(ic == 1);
                     if (mixed.size() == 2) {
                         bc = std::uint32_t(back.size());
                         REQUIRE(c->get_appearance(c->self, h, back.data(), bc, &bc) == MSIX_RT_OK);
                         const msix_rt_value* got = find_back(mixed[1].param);
                         CHECK(got && std::fabs(got->as.f - mixed[1].value.as.f) > 1e-9); // unchanged
                         // Partial: the valid one is applied, the invalid one reported.
                         ic = 0;
                         CHECK(in.call([&] { return c->apply_appearance(c->self, h, 0, mixed.data(), std::uint32_t(mixed.size()), issues, 8,
                                                                        sizeof(msix_rt_appearance_issue), &ic); }) == MSIX_RT_OK);
                         CHECK(ic == 1 && issues[0].index == 0);
                         bc = std::uint32_t(back.size());
                         REQUIRE(c->get_appearance(c->self, h, back.data(), bc, &bc) == MSIX_RT_OK);
                         got = find_back(mixed[1].param);
                         CHECK(got && std::fabs(got->as.f - mixed[1].value.as.f) < 1e-6);
                     }
                     // Stale handle, non-character entity, local read-back consistency.
                     REQUIRE(in.retire(h) == MSIX_RT_OK);
                     CHECK(in.call([&] { return c->apply_appearance(c->self, h, 0, valid.data(), 1, nullptr, 0, sizeof(msix_rt_appearance_issue), &ic); }) ==
                           MSIX_RT_E_STALE_HANDLE);
                     std::uint32_t ra = 0;
                     in.remote->enumerate_archetypes(in.remote->self, nullptr, 0, sizeof(msix_rt_archetype_info), &ra);
                     std::vector<msix_rt_archetype_info> rarch(ra);
                     in.remote->enumerate_archetypes(in.remote->self, rarch.data(), ra, sizeof(msix_rt_archetype_info), &ra);
                     for (const auto& x : rarch) {
                         bool is_char = false;
                         for (const auto& y : arch)
                             is_char = is_char || to_view(y.id) == to_view(x.id);
                         if (is_char)
                             continue;
                         msix_rt_entity_handle prop{};
                         const std::string id(to_view(x.id));
                         REQUIRE(in.create(prop, 0, id.c_str()) == MSIX_RT_OK);
                         CHECK(in.call([&] { return c->apply_appearance(c->self, prop, 0, valid.data(), 1, nullptr, 0, sizeof(msix_rt_appearance_issue), &ic); }) ==
                               MSIX_RT_E_UNSUPPORTED);
                         break;
                     }
                     msix_rt_string_view la{};
                     std::uint32_t lc = 0;
                     const auto lr = c->get_local_appearance(c->self, &la, nullptr, 0, &lc);
                     CHECK(any_local ? MSIX_RT_SUCCEEDED(lr) : lr == MSIX_RT_E_UNSUPPORTED);
                     CHECK(in.rec.nested == 0);
                 }});

    // ---- provisional: msix.world.places ----
    s.push_back({"plc.contract", "Places: states, streaming, explicit unavailability, transitions, world changes",
                 [](Ctx& ctx, msix_rt_provider_open_fn open) {
                     OPEN_STARTED(in);
                     const auto* pl = in.cap<msix_rt_places_api>(MSIX_RT_CAP_PLACES, 1);
                     if (!pl)
                         throw Skip{"provider does not offer msix.world.places", true};
                     need(in, "pump_frames");
                     std::uint32_t n = 0;
                     REQUIRE(pl->enumerate_places(pl->self, nullptr, 0, sizeof(msix_rt_place_info), &n) == MSIX_RT_OK);
                     std::vector<msix_rt_place_info> places(n);
                     REQUIRE(MSIX_RT_SUCCEEDED(pl->enumerate_places(pl->self, places.data(), n, sizeof(msix_rt_place_info), &n)));
                     std::set<std::string> ids;
                     const msix_rt_place_info *streamed = nullptr, *unavailable = nullptr, *enterable = nullptr, *world_changing = nullptr;
                     for (const auto& p : places) {
                         CHECK(p.kind >= MSIX_RT_PLACE_INTERIOR && p.kind <= MSIX_RT_PLACE_REGION);
                         CHECK(p.id.size > 0 && ids.insert(std::string(to_view(p.id))).second);
                         std::uint32_t st = 99;
                         REQUIRE(pl->place_state(pl->self, p.id, &st) == MSIX_RT_OK);
                         CHECK((st == MSIX_RT_PLACE_STATE_UNAVAILABLE) == !(p.flags & MSIX_RT_PLACE_AVAILABLE));
                         if (!(p.flags & MSIX_RT_PLACE_AVAILABLE)) {
                             CHECK(!(p.flags & MSIX_RT_PLACE_ENTERABLE));
                             unavailable = &p;
                         }
                         if ((p.flags & MSIX_RT_PLACE_AVAILABLE) && (p.flags & MSIX_RT_PLACE_STREAMED) && st != MSIX_RT_PLACE_STATE_LOADED &&
                             !(p.flags & MSIX_RT_PLACE_CHANGES_WORLD))
                             streamed = &p;
                         if ((p.flags & MSIX_RT_PLACE_ENTERABLE) && p.kind != MSIX_RT_PLACE_REGION && !(p.flags & MSIX_RT_PLACE_CHANGES_WORLD))
                             enterable = &p;
                         if ((p.flags & MSIX_RT_PLACE_ENTERABLE) && (p.flags & MSIX_RT_PLACE_CHANGES_WORLD))
                             world_changing = &p;
                     }
                     std::uint32_t st = 0;
                     CHECK(pl->place_state(pl->self, to_abi("vendor.example.no-such-place"), &st) == MSIX_RT_E_NOT_FOUND);

                     struct Events {
                         std::vector<msix_rt_place_event> got;
                         std::vector<std::string> places;
                         Recorder* rec = nullptr;
                         std::uint64_t nested = 0;
                     } ev;
                     ev.rec = &in.rec;
                     msix_rt_places_sink sink{};
                     sink.struct_size = sizeof sink;
                     sink.self = &ev;
                     sink.on_place_event = [](void* self, const msix_rt_place_event* e) noexcept {
                         auto* x = static_cast<Events*>(self);
                         if (x->rec->in_call > 0)
                             ++x->nested;
                         try {
                             x->got.push_back(*e);
                             x->places.emplace_back(to_view(e->place));
                         } catch (...) {
                         }
                     };
                     REQUIRE(in.call([&] { return pl->set_sink(pl->self, &sink); }) == MSIX_RT_OK);
                     auto pump_until = [&](std::uint32_t type, int max_frames) {
                         for (int i = 0; i < max_frames; ++i) {
                             for (const auto& e : ev.got)
                                 if (e.type == type)
                                     return true;
                             if (in.test->pump_frames(in.test->self, 1) != MSIX_RT_OK)
                                 return false;
                         }
                         return false;
                     };
                     std::uint64_t req = 0;
                     if (streamed) {
                         REQUIRE(in.call([&] { return pl->request_load(pl->self, streamed->id, &req); }) == MSIX_RT_OK);
                         CHECK(ev.got.empty()); // never delivered inside the call
                         CHECK(pump_until(MSIX_RT_PLACE_EVENT_LOADED, 240));
                         CHECK(pl->place_state(pl->self, streamed->id, &st) == MSIX_RT_OK && st == MSIX_RT_PLACE_STATE_LOADED);
                     }
                     if (unavailable) {
                         ev.got.clear();
                         REQUIRE(in.call([&] { return pl->request_load(pl->self, unavailable->id, &req); }) == MSIX_RT_OK);
                         CHECK(pump_until(MSIX_RT_PLACE_EVENT_LOAD_FAILED, 10));
                         CHECK(in.call([&] { return pl->transition(pl->self, unavailable->id, 1, nullptr, &req); }) == MSIX_RT_E_UNSUPPORTED);
                     }
                     CHECK(in.call([&] { return pl->transition(pl->self, to_abi("vendor.example.no-such-place"), 1, nullptr, &req); }) ==
                           MSIX_RT_E_NOT_FOUND);
                     if (enterable) {
                         ev.got.clear();
                         const msix_rt_pose arrival = make_pose(1, 1, 0);
                         REQUIRE(in.call([&] { return pl->transition(pl->self, enterable->id, 42, &arrival, &req); }) == MSIX_RT_OK);
                         CHECK(pump_until(MSIX_RT_PLACE_EVENT_TRANSITION_COMPLETED, 240));
                         msix_rt_string_view cur{};
                         std::uint64_t inst = 0;
                         CHECK(pl->current_place(pl->self, &cur, &inst) == MSIX_RT_OK);
                         CHECK(to_view(cur) == to_view(enterable->id) && inst == 42);
                     }
                     if (world_changing && in.remote) {
                         msix_rt_entity_handle h{};
                         REQUIRE(in.create(h) == MSIX_RT_OK);
                         const auto g = in.world();
                         ev.got.clear();
                         in.rec.clear();
                         REQUIRE(in.call([&] { return pl->transition(pl->self, world_changing->id, 7, nullptr, &req); }) == MSIX_RT_OK);
                         CHECK(pump_until(MSIX_RT_PLACE_EVENT_TRANSITION_COMPLETED, 240));
                         bool lost = false, ready = false;
                         for (const auto& e : in.rec.events) {
                             lost = lost || (e.type == MSIX_RT_EVENT_WORLD_LOST && e.world == g);
                             ready = ready || (e.type == MSIX_RT_EVENT_WORLD_READY && e.world > g);
                         }
                         CHECK(lost && ready);
                         CHECK(in.retire(h) == MSIX_RT_E_STALE_HANDLE);
                     }
                     ev.got.clear();
                     REQUIRE(in.call([&] { return pl->transition(pl->self, to_abi(""), 0, nullptr, &req); }) == MSIX_RT_OK);
                     CHECK(pump_until(MSIX_RT_PLACE_EVENT_TRANSITION_COMPLETED, 240));
                     msix_rt_string_view cur{};
                     std::uint64_t inst = 9;
                     CHECK(pl->current_place(pl->self, &cur, &inst) == MSIX_RT_OK && cur.size == 0 && inst == 0);
                     CHECK(ev.nested == 0);
                     // After stop no place event is delivered, and set_sink(NULL) is fine.
                     if (streamed)
                         (void)in.call([&] { return pl->request_load(pl->self, streamed->id, &req); });
                     const auto before = ev.got.size();
                     in.stop();
                     (void)in.test->pump_frames(in.test->self, 5);
                     CHECK(ev.got.size() == before);
                     CHECK(pl->set_sink(pl->self, nullptr) == MSIX_RT_OK);
                 }});

    return s;
}

} // namespace

Report run(msix_rt_provider_open_fn open, const Options& options) {
    Report report;
    {
        Instance probe(open);
        if (probe.open() == MSIX_RT_OK) {
            report.provider_name.assign(to_view(probe.info.name));
            report.provider_version.assign(to_view(probe.info.version));
            report.multiplayer_basic = probe.remote != nullptr && probe.intent != nullptr;
        }
    }
    for (auto& e : scenarios()) {
        if (!options.filter.empty() && std::string_view(e.id).rfind(options.filter, 0) != 0)
            continue;
        CaseResult r;
        r.id = e.id;
        r.title = e.title;
        Ctx ctx{r};
        try {
            e.fn(ctx, open);
        } catch (const Skip& s) {
            if (r.outcome != Outcome::fail) {
                r.outcome = Outcome::skip;
                r.detail = s.reason;
                r.capability_absent = s.capability_absent;
            }
        } catch (const std::exception& ex) {
            r.outcome = Outcome::fail;
            r.detail = std::string("exception: ") + ex.what();
        }
        (r.outcome == Outcome::pass ? report.passed : r.outcome == Outcome::fail ? report.failed : report.skipped)++;
        if (r.outcome == Outcome::skip && r.capability_absent)
            ++report.skipped_capability_absent;
        report.cases.push_back(std::move(r));
    }
    return report;
}

void print(const Report& report, std::FILE* out) {
    std::fprintf(out, "msix_rt ABI 0.1 conformance: %s %s\n", report.provider_name.c_str(), report.provider_version.c_str());
    for (const auto& c : report.cases) {
        const char* tag = c.outcome == Outcome::pass ? "PASS" : c.outcome == Outcome::fail ? "FAIL" : "SKIP";
        std::fprintf(out, "  %s  %-32s %s%s%s\n", tag, c.id.c_str(), c.title.c_str(), c.detail.empty() ? "" : " -- ",
                     c.detail.c_str());
    }
    std::fprintf(out, "  %d passed, %d failed, %d skipped (%d for capabilities not offered); multiplayer-basic profile: %s\n",
                 report.passed, report.failed, report.skipped, report.skipped_capability_absent,
                 report.multiplayer_basic ? "offered" : "not offered");
}

std::string to_json(const Report& report) {
    auto esc = [](const std::string& s) {
        std::string o;
        for (char ch : s) {
            if (ch == '"' || ch == '\\')
                o += '\\';
            if (static_cast<unsigned char>(ch) < 0x20)
                continue;
            o += ch;
        }
        return o;
    };
    std::string j = "{\"provider\":\"" + esc(report.provider_name) + "\",\"version\":\"" + esc(report.provider_version) +
                    "\",\"passed\":" + std::to_string(report.passed) + ",\"failed\":" + std::to_string(report.failed) +
                    ",\"skipped\":" + std::to_string(report.skipped) +
                    ",\"skipped_capability_absent\":" + std::to_string(report.skipped_capability_absent) +
                    ",\"multiplayer_basic\":" + (report.multiplayer_basic ? "true" : "false") + ",\"cases\":[";
    for (std::size_t i = 0; i < report.cases.size(); ++i) {
        const auto& c = report.cases[i];
        j += std::string(i ? "," : "") + "{\"id\":\"" + esc(c.id) + "\",\"outcome\":\"" +
             (c.outcome == Outcome::pass ? "pass" : c.outcome == Outcome::fail ? "fail" : "skip") +
             "\",\"checks\":" + std::to_string(c.checks) + ",\"detail\":\"" + esc(c.detail) + "\"}";
    }
    return j + "]}";
}

} // namespace msix::rt::conformance
