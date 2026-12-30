// C++20 consumer-side check of msix_rt ABI 0.1: compile-time layout and type properties,
// then a smoke run against the C provider DLL across a real module boundary.
// Usage: msix_rt_abi_check <absolute path to msix_rt_check_provider.dll>
#include "msix/runtime/msix_rt_abi.h"

#include "abi_golden.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <crtdbg.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

// ---- compile-time properties ---------------------------------------------------------

template <typename... T>
constexpr bool all_c_compatible = ((std::is_standard_layout_v<T> && std::is_trivially_copyable_v<T> &&
                                    std::is_trivially_default_constructible_v<T>) && ...);

static_assert(all_c_compatible<msix_rt_string_view, msix_rt_vec3d, msix_rt_vec3f, msix_rt_quatf, msix_rt_pose,
                               msix_rt_entity_handle, msix_rt_value, msix_rt_open_info, msix_rt_open_result,
                               msix_rt_provider_info, msix_rt_provider, msix_rt_host_event, msix_rt_frame_info,
                               msix_rt_consumer, msix_rt_local_observation, msix_rt_local_observe_api,
                               msix_rt_local_query, msix_rt_local_entity, msix_rt_local_entities_api, msix_rt_intent,
                               msix_rt_input_intent_api, msix_rt_archetype_info, msix_rt_entity_create_info,
                               msix_rt_entity_state, msix_rt_entity_remote_api, msix_rt_input_event,
                               msix_rt_input_sink, msix_rt_input_events_api, msix_rt_d3d11_frame,
                               msix_rt_render_d3d11_sink, msix_rt_render_d3d11_api, msix_rt_mechanic_info,
                               msix_rt_app_event, msix_rt_mechanics_sink, msix_rt_mechanics_api,
                               msix_rt_asset_desc, msix_rt_assets_api>);

// Every function pointer in the ABI is noexcept in C++17+ (spec §9).
static_assert(std::is_nothrow_invocable_v<msix_rt_provider_open_fn, const msix_rt_open_info*, msix_rt_open_result*>);
static_assert(std::is_nothrow_invocable_v<decltype(msix_rt_provider::describe), void*, msix_rt_provider_info*>);
static_assert(std::is_nothrow_invocable_v<decltype(msix_rt_provider::now_us), void*>);
static_assert(std::is_nothrow_invocable_v<decltype(msix_rt_consumer::on_host_event), void*, const msix_rt_host_event*>);
static_assert(std::is_nothrow_invocable_v<decltype(msix_rt_entity_remote_api::retire), void*, msix_rt_entity_handle>);
static_assert(
    std::is_nothrow_invocable_v<decltype(msix_rt_render_d3d11_sink::on_overlay), void*, const msix_rt_d3d11_frame*>);

// Header-level constants match the UI framework's values (UI_COORDINATION.md §3).
static_assert(MSIX_RT_MOD_SHIFT == 1u << 0 && MSIX_RT_MOD_CTRL == 1u << 1 && MSIX_RT_MOD_ALT == 1u << 2 &&
              MSIX_RT_MOD_META == 1u << 3 && MSIX_RT_MOD_LEFT_BUTTON == 1u << 4 &&
              MSIX_RT_MOD_RIGHT_BUTTON == 1u << 5 && MSIX_RT_MOD_MIDDLE_BUTTON == 1u << 6);

// ---- smoke run -------------------------------------------------------------------------

int g_failures = 0;

void check(bool ok, const char* what, int line) {
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "FAILED line %d: %s\n", line, what);
    }
}
#define CHECK(expr) check(static_cast<bool>(expr), #expr, __LINE__)

msix_rt_string_view sv(const char* s) noexcept { return {s, std::strlen(s)}; }

struct Recorder {
    std::vector<msix_rt_host_event> events;
    const msix_rt_provider* stop_on_lost = nullptr; // calls stop from inside WORLD_LOST
};

void MSIX_RT_CALL on_host_event(void* self, const msix_rt_host_event* e) noexcept {
    try {
        auto* r = static_cast<Recorder*>(self);
        r->events.push_back(*e);
        if (r->stop_on_lost && e->type == MSIX_RT_EVENT_WORLD_LOST)
            r->stop_on_lost->stop(r->stop_on_lost->self); // deferred by the provider
    } catch (...) {
        // Never let an exception cross the ABI (spec §9).
    }
}

void MSIX_RT_CALL on_frame(void*, const msix_rt_frame_info*) noexcept {}

msix_rt_open_info open_info(uint32_t min, uint32_t max) {
    msix_rt_open_info info{};
    info.struct_size = sizeof info;
    info.abi_version_min = min;
    info.abi_version_max = max;
    info.consumer_name = sv("msix_rt_abi_check");
    return info;
}

msix_rt_entity_create_info marker(double x) {
    msix_rt_entity_create_info info{};
    info.struct_size = sizeof info;
    info.role = MSIX_RT_ROLE_REMOTE;
    info.archetype = sv("sixm.marker");
    info.pose.position = {x, 0.0, 0.0};
    info.pose.orientation = {0.f, 0.f, 0.f, 1.f};
    return info;
}

msix_rt_entity_state state_for(msix_rt_entity_handle h, double x) {
    msix_rt_entity_state s{};
    s.struct_size = sizeof s;
    s.handle = h;
    s.pose.position = {x, 1.0, 0.0};
    s.pose.orientation = {0.f, 0.f, 0.f, 1.f};
    return s;
}

int run(const wchar_t* dll_path) {
    HMODULE module = LoadLibraryExW(dll_path, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    CHECK(module != nullptr);
    if (!module)
        return 1;
    auto open = reinterpret_cast<msix_rt_provider_open_fn>(reinterpret_cast<void*>(GetProcAddress(module, MSIX_RT_PROVIDER_OPEN_SYMBOL)));
    using reload_fn = void(MSIX_RT_CALL*)();
    auto reload = reinterpret_cast<reload_fn>(reinterpret_cast<void*>(GetProcAddress(module, "msix_rt_check_reload_world")));
    CHECK(open != nullptr && reload != nullptr);
    if (!open || !reload)
        return 1;

    // Negotiation: a range that excludes 0.1 is refused, and the provider reports its version.
    {
        auto info = open_info(MSIX_RT_MAKE_VERSION(0, 2), MSIX_RT_MAKE_VERSION(0, 9));
        msix_rt_open_result result{};
        result.struct_size = sizeof result;
        CHECK(open(&info, &result) == MSIX_RT_E_VERSION_MISMATCH);
        CHECK(result.abi_version == MSIX_RT_ABI_VERSION);
        CHECK(result.provider == nullptr);
    }
    // An inverted range is an invalid argument, not a version mismatch.
    {
        auto info = open_info(MSIX_RT_MAKE_VERSION(0, 9), MSIX_RT_MAKE_VERSION(0, 1));
        msix_rt_open_result result{};
        result.struct_size = sizeof result;
        CHECK(open(&info, &result) == MSIX_RT_E_INVALID_ARGUMENT);
        CHECK(result.provider == nullptr);
    }
    // A struct smaller than its 0.1 size is refused.
    {
        auto info = open_info(MSIX_RT_ABI_VERSION, MSIX_RT_ABI_VERSION);
        info.struct_size = 8;
        msix_rt_open_result result{};
        result.struct_size = sizeof result;
        CHECK(open(&info, &result) == MSIX_RT_E_STRUCT_SIZE);
    }

    auto info = open_info(MSIX_RT_ABI_VERSION, MSIX_RT_ABI_VERSION);
    msix_rt_open_result result{};
    result.struct_size = sizeof result;
    CHECK(open(&info, &result) == MSIX_RT_OK);
    const msix_rt_provider* p = result.provider;
    CHECK(p != nullptr);
    if (!p)
        return 1;
    {
        msix_rt_open_result second{};
        second.struct_size = sizeof second;
        CHECK(open(&info, &second) == MSIX_RT_E_CAPACITY); // one instance in this fixture
    }

    CHECK(MSIX_RT_HAS_FUNCTION(p, msix_rt_provider, is_presentation_thread));
    CHECK(p->is_presentation_thread(p->self) != 0);
    CHECK(p->current_world(p->self) == 1);
    uint64_t t0 = p->now_us(p->self);
    CHECK(p->now_us(p->self) >= t0);

    msix_rt_provider_info pinfo{};
    pinfo.struct_size = 16;
    CHECK(p->describe(p->self, &pinfo) == MSIX_RT_E_STRUCT_SIZE);
    {
        // A newer consumer's larger struct: the callee reports the size it filled (spec §4.2).
        struct {
            msix_rt_provider_info info;
            unsigned char newer_fields[16];
        } bigger{};
        bigger.info.struct_size = sizeof bigger;
        CHECK(p->describe(p->self, &bigger.info) == MSIX_RT_OK);
        CHECK(bigger.info.struct_size == sizeof(msix_rt_provider_info));
    }
    pinfo.struct_size = sizeof pinfo;
    CHECK(p->describe(p->self, &pinfo) == MSIX_RT_OK);
    CHECK(std::string(pinfo.name.data, pinfo.name.size) == "msix.check.c-provider");
    CHECK(pinfo.max_entities == 4);

    const void* table = nullptr;
    CHECK(p->query_capability(p->self, sv("vendor.example.unknown"), 1, &table) == MSIX_RT_E_UNSUPPORTED);
    CHECK(table == nullptr);
    CHECK(p->query_capability(p->self, sv(MSIX_RT_CAP_ENTITY_REMOTE), 2, &table) == MSIX_RT_E_UNSUPPORTED);
    CHECK(p->query_capability(p->self, sv(MSIX_RT_CAP_ENTITY_REMOTE), 1, &table) == MSIX_RT_OK);
    auto remote = static_cast<const msix_rt_entity_remote_api*>(table);
    CHECK(remote != nullptr && remote->version >= 1);
    if (!remote)
        return 1;
    CHECK(remote->struct_size >= sizeof(msix_rt_entity_remote_api)); // consumer checks table size too
    CHECK(MSIX_RT_HAS_FUNCTION(remote, msix_rt_entity_remote_api, live_count));

    // Thread affinity: presentation-thread functions refuse other threads.
    {
        msix_rt_result from_other = MSIX_RT_OK;
        uint32_t other_flag = 1;
        uint64_t other_world = 99;
        std::thread([&] {
            const void* t = nullptr;
            from_other = p->query_capability(p->self, sv(MSIX_RT_CAP_ENTITY_REMOTE), 1, &t);
            other_flag = p->is_presentation_thread(p->self);
            other_world = p->current_world(p->self);
        }).join();
        CHECK(from_other == MSIX_RT_E_WRONG_THREAD);
        CHECK(other_flag == 0);
        CHECK(other_world == 0);
    }

    // Two-call enumeration.
    {
        uint32_t count = 0;
        CHECK(remote->enumerate_archetypes(remote->self, nullptr, 0, sizeof(msix_rt_archetype_info), &count) ==
              MSIX_RT_OK);
        CHECK(count == 1);
        msix_rt_archetype_info one{};
        uint32_t written = 99;
        CHECK(remote->enumerate_archetypes(remote->self, &one, 0, sizeof one, &written) == MSIX_RT_INCOMPLETE);
        CHECK(written == 0); // INCOMPLETE reports the number written, not the total (spec §7.6)
        std::vector<msix_rt_archetype_info> items(count);
        CHECK(remote->enumerate_archetypes(remote->self, items.data(), count, sizeof(msix_rt_archetype_info),
                                           &count) == MSIX_RT_OK);
        CHECK(count == 1 && !items.empty());
        if (!items.empty())
            CHECK(std::string(items[0].id.data, items[0].id.size) == "sixm.marker");
    }

    // Lifecycle: no creation before start.
    msix_rt_entity_handle h{};
    {
        auto m = marker(1.0);
        CHECK(remote->create(remote->self, &m, &h) == MSIX_RT_E_WRONG_STATE);
        CHECK(h.world == 0);
    }
    Recorder recorder;
    msix_rt_consumer consumer{};
    consumer.struct_size = sizeof consumer;
    consumer.self = &recorder;
    consumer.on_host_event = on_host_event;
    CHECK(p->start(p->self, &consumer) == MSIX_RT_E_INVALID_ARGUMENT); // on_frame is required
    consumer.on_frame = on_frame; // on_entity_lost and on_log stay NULL (optional)
    CHECK(p->start(p->self, &consumer) == MSIX_RT_OK);
    CHECK(p->start(p->self, &consumer) == MSIX_RT_E_WRONG_STATE);

    msix_rt_entity_handle a{}, b{};
    auto ma = marker(1.0), mb = marker(2.0);
    CHECK(remote->create(remote->self, &ma, &a) == MSIX_RT_OK);
    CHECK(remote->create(remote->self, &mb, &b) == MSIX_RT_OK);
    CHECK(a.world == 1 && b.world == 1 && a.slot != b.slot);
    {
        auto bad = marker(0.0);
        bad.archetype = sv("sixm.vehicle");
        msix_rt_entity_handle x{};
        CHECK(remote->create(remote->self, &bad, &x) == MSIX_RT_E_UNSUPPORTED);
        bad = marker(std::numeric_limits<double>::quiet_NaN());
        CHECK(remote->create(remote->self, &bad, &x) == MSIX_RT_E_INVALID_ARGUMENT);
        CHECK(x.world == 0);
    }

    // Present: a forged handle is skipped, the rest applied.
    {
        msix_rt_entity_state states[3] = {state_for(a, 3.0), state_for(b, 4.0), state_for({1, 999}, 5.0)};
        uint32_t skipped = 0;
        CHECK(remote->present(remote->self, states, 3, sizeof(msix_rt_entity_state), &skipped) == MSIX_RT_OK);
        CHECK(skipped == 1);
    }

    // Retire twice: the second is stale and has no effect.
    CHECK(remote->retire(remote->self, a) == MSIX_RT_OK);
    CHECK(remote->retire(remote->self, a) == MSIX_RT_E_STALE_HANDLE);
    CHECK(remote->live_count(remote->self) == 1);

    // World reload: LOST(1) then READY(2), in order; old handles become stale.
    reload();
    CHECK(recorder.events.size() == 2);
    if (recorder.events.size() == 2) {
        CHECK(recorder.events[0].type == MSIX_RT_EVENT_WORLD_LOST && recorder.events[0].world == 1);
        CHECK(recorder.events[1].type == MSIX_RT_EVENT_WORLD_READY && recorder.events[1].world == 2);
    }
    CHECK(p->current_world(p->self) == 2);
    CHECK(remote->live_count(remote->self) == 0);
    {
        auto s = state_for(b, 9.0);
        uint32_t skipped = 0;
        CHECK(remote->present(remote->self, &s, 1, sizeof s, &skipped) == MSIX_RT_OK);
        CHECK(skipped == 1);
        CHECK(remote->retire(remote->self, b) == MSIX_RT_E_STALE_HANDLE);
    }
    msix_rt_entity_handle c{};
    auto mc = marker(7.0);
    CHECK(remote->create(remote->self, &mc, &c) == MSIX_RT_OK);
    CHECK(c.world == 2);
    CHECK(!(c.world == a.world && c.slot == a.slot) && !(c.world == b.world && c.slot == b.slot));
    {
        // A handle with the old world but the new slot number must not reach the new entity.
        msix_rt_entity_handle forged{1, c.slot};
        CHECK(remote->retire(remote->self, forged) == MSIX_RT_E_STALE_HANDLE);
        CHECK(remote->live_count(remote->self) == 1);
    }

    // Stop releases everything; repeated stop is harmless.
    p->stop(p->self);
    CHECK(remote->live_count(remote->self) == 0);
    p->stop(p->self);

    // Restart: the world generation is unchanged, and handles from before stop stay stale.
    CHECK(p->current_world(p->self) == 2);
    recorder.events.clear();
    CHECK(p->start(p->self, &consumer) == MSIX_RT_OK);
    CHECK(recorder.events.empty()); // no synthetic WORLD_READY at start (spec §6.2)
    CHECK(p->current_world(p->self) == 2);
    CHECK(remote->retire(remote->self, c) == MSIX_RT_E_STALE_HANDLE);
    msix_rt_entity_handle d{};
    auto md = marker(8.0);
    CHECK(remote->create(remote->self, &md, &d) == MSIX_RT_OK);
    CHECK(d.world == 2 && d.slot != c.slot);

    // stop() from inside a callback is deferred and completes before the dispatch returns:
    // WORLD_LOST is delivered, WORLD_READY is not, and the entity is released.
    recorder.stop_on_lost = p;
    reload();
    recorder.stop_on_lost = nullptr;
    CHECK(recorder.events.size() == 1 && recorder.events[0].type == MSIX_RT_EVENT_WORLD_LOST);
    CHECK(remote->live_count(remote->self) == 0);
    CHECK(p->current_world(p->self) == 3); // the host world moved on regardless of the consumer
    {
        msix_rt_entity_handle x{};
        auto mx = marker(1.0);
        CHECK(remote->create(remote->self, &mx, &x) == MSIX_RT_E_WRONG_STATE); // stopped
    }

    p->close(p->self);
    CHECK(FreeLibrary(module) != 0);
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    // Unattended test: report CRT assertions and aborts on stderr, never in a dialog.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
    if (argc != 2) {
        std::fprintf(stderr, "usage: msix_rt_abi_check <absolute path to provider DLL>\n");
        return 2;
    }
    run(argv[1]);
    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("msix_rt ABI 0.1 checks passed\n");
    return 0;
}
