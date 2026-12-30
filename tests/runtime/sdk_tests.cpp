// Unit tests for the consumer-side SDK (msix/runtime/sdk/{errors,loader,consumer}.hpp).
// Usage: msix_rt_sdk_tests <absolute path to msix_rt_example_cpp_provider.dll>
#include "msix/runtime/msix_rt_abi_testing.h"
#include "msix/runtime/sdk/consumer.hpp"

#include <crtdbg.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace msix::rt;

namespace {

int g_failures = 0;
void check(bool ok, const char* what, int line) {
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "FAILED sdk_tests.cpp:%d: %s\n", line, what);
    }
}
#define CHECK(e) check(static_cast<bool>(e), #e, __LINE__)

// ---- fake providers for open-time rejection -----------------------------------------------

struct Fake {
    msix_rt_provider root{};
    std::uint32_t selected = MSIX_RT_ABI_VERSION;
    std::uint32_t thread = 0;
    bool closed = false;
    std::uint32_t remote_size = sizeof(msix_rt_entity_remote_api);
    bool remote_null_fn = false;
    std::uint32_t remote_version = 1;
    msix_rt_entity_remote_api remote{};
};
Fake g_fake;

msix_rt_result MSIX_RT_CALL fake_describe(void*, msix_rt_provider_info* out) noexcept {
    std::memset(out, 0, sizeof *out);
    out->struct_size = sizeof *out;
    out->abi_version = MSIX_RT_ABI_VERSION;
    out->name = to_abi("fake");
    out->presentation_thread_id = g_fake.thread;
    return MSIX_RT_OK;
}
msix_rt_result MSIX_RT_CALL fake_query(void*, msix_rt_string_view id, std::uint32_t, const void** out) noexcept {
    *out = nullptr;
    if (to_view(id) != MSIX_RT_CAP_ENTITY_REMOTE)
        return MSIX_RT_E_UNSUPPORTED;
    g_fake.remote = {};
    g_fake.remote.struct_size = g_fake.remote_size;
    g_fake.remote.version = g_fake.remote_version;
    g_fake.remote.enumerate_archetypes = [](void*, msix_rt_archetype_info*, std::uint32_t, std::uint32_t,
                                            std::uint32_t* c) noexcept -> msix_rt_result {
        *c = 0;
        return MSIX_RT_OK;
    };
    g_fake.remote.create = [](void*, const msix_rt_entity_create_info*, msix_rt_entity_handle* h) noexcept -> msix_rt_result {
        *h = {};
        return MSIX_RT_E_UNSUPPORTED;
    };
    g_fake.remote.present = [](void*, const msix_rt_entity_state*, std::uint32_t, std::uint32_t,
                               std::uint32_t*) noexcept -> msix_rt_result { return MSIX_RT_OK; };
    g_fake.remote.retire = g_fake.remote_null_fn
                               ? nullptr
                               : [](void*, msix_rt_entity_handle) noexcept -> msix_rt_result { return MSIX_RT_OK; };
    g_fake.remote.live_count = [](void*) noexcept -> std::uint32_t { return 0; };
    *out = &g_fake.remote;
    return MSIX_RT_OK;
}
msix_rt_result MSIX_RT_CALL fake_start(void*, const msix_rt_consumer*) noexcept { return MSIX_RT_OK; }
void MSIX_RT_CALL fake_stop(void*) noexcept {}
void MSIX_RT_CALL fake_close(void*) noexcept { g_fake.closed = true; }
std::uint64_t MSIX_RT_CALL fake_now(void*) noexcept { return 1; }
std::uint64_t MSIX_RT_CALL fake_world(void*) noexcept { return 1; }
void MSIX_RT_CALL fake_request(void*) noexcept {}
std::uint32_t MSIX_RT_CALL fake_is_pt(void*) noexcept { return GetCurrentThreadId() == g_fake.thread ? 1u : 0u; }

void reset_fake() {
    g_fake = Fake{};
    g_fake.thread = GetCurrentThreadId();
    auto& r = g_fake.root;
    r.struct_size = sizeof r;
    r.abi_version = MSIX_RT_ABI_VERSION;
    r.describe = fake_describe;
    r.query_capability = fake_query;
    r.start = fake_start;
    r.stop = fake_stop;
    r.close = fake_close;
    r.now_us = fake_now;
    r.current_world = fake_world;
    r.request_frame = fake_request;
    r.is_presentation_thread = fake_is_pt;
}

msix_rt_result MSIX_RT_CALL fake_open(const msix_rt_open_info*, msix_rt_open_result* res) noexcept {
    res->abi_version = g_fake.selected;
    res->provider = &g_fake.root;
    return MSIX_RT_OK;
}
msix_rt_result MSIX_RT_CALL fake_open_mismatch(const msix_rt_open_info*, msix_rt_open_result* res) noexcept {
    res->abi_version = MSIX_RT_MAKE_VERSION(0, 7);
    res->provider = nullptr;
    return MSIX_RT_E_VERSION_MISMATCH;
}

void test_open_rejection() {
    reset_fake();
    g_fake.selected = MSIX_RT_MAKE_VERSION(0, 2); // outside the consumer's range
    g_fake.root.abi_version = g_fake.selected;
    auto r = Provider::open(fake_open);
    CHECK(!r && r.status() == Errc::version_mismatch);
    CHECK(g_fake.closed); // the rejected instance was closed

    reset_fake();
    g_fake.root.struct_size = 24;
    r = Provider::open(fake_open);
    CHECK(!r && r.status() == Errc::struct_size);

    reset_fake();
    g_fake.root.request_frame = nullptr;
    r = Provider::open(fake_open);
    CHECK(!r && r.status() == Errc::unsupported);
    CHECK(g_fake.closed);

    reset_fake();
    g_fake.thread = GetCurrentThreadId() + 1; // describe names another presentation thread
    r = Provider::open(fake_open);
    CHECK(!r && r.status() == Errc::wrong_thread);

    reset_fake();
    r = Provider::open(fake_open_mismatch);
    CHECK(!r && r.status() == Errc::version_mismatch);

    OpenOptions inverted;
    inverted.abi_version_min = MSIX_RT_MAKE_VERSION(0, 5);
    inverted.abi_version_max = MSIX_RT_MAKE_VERSION(0, 1);
    r = Provider::open(fake_open, inverted);
    CHECK(!r && r.status() == Errc::invalid_argument);
    CHECK(!Provider::open(nullptr));

    // Capability validation: too small, too old, null function.
    reset_fake();
    {
        auto p = Provider::open(fake_open);
        CHECK(p.ok());
        if (p) {
            CHECK(p->remote_entities().ok());
            g_fake.remote_size = 16;
            auto t = p->remote_entities();
            CHECK(!t && t.status() == Errc::unsupported);
            g_fake.remote_size = sizeof(msix_rt_entity_remote_api);
            g_fake.remote_null_fn = true;
            t = p->remote_entities();
            CHECK(!t && t.status() == Errc::unsupported);
            g_fake.remote_null_fn = false;
            g_fake.remote_version = 0;
            t = p->remote_entities();
            CHECK(!t && t.status() == Errc::unsupported);
            CHECK(p->stats().provider_violations >= 3);
            auto missing = p->local_observer();
            CHECK(!missing && missing.status() == Errc::unsupported);
        }
    }
    CHECK(g_fake.closed); // ~Provider closed it
}

// ---- loader policy ------------------------------------------------------------------------

void test_loader(const fs::path& dll) {
    LoadPolicy trusted;
    trusted.trusted_directories = {dll.parent_path()};

    CHECK(Library::load(fs::path("relative.dll"), trusted).status() == Errc::invalid_argument);
    CHECK(Library::load(dll.parent_path() / ".." / dll.parent_path().filename() / dll.filename(), trusted).status() ==
          Errc::invalid_argument); // not normalised
    CHECK(Library::load(fs::path(dll).replace_extension(".pdb"), trusted).status() == Errc::invalid_argument);
    CHECK(Library::load(dll, LoadPolicy{}).status() == Errc::invalid_argument); // no trusted directory
    CHECK(Library::load(dll.parent_path() / "no_such_provider.dll", trusted).status() == Errc::not_found);

    LoadPolicy elsewhere;
    elsewhere.trusted_directories = {fs::temp_directory_path()};
    CHECK(Library::load(dll, elsewhere).status() == Errc::unsupported);

    LoadPolicy pinned = trusted;
    pinned.sha256 = Sha256{};
    CHECK(Library::load(dll, pinned).status() == Errc::unsupported); // wrong pin
    {
        detail::UniqueHandle f(CreateFileW(dll.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        Sha256 digest{};
        CHECK(f.valid() && detail::sha256_of(f.h, digest));
        pinned.sha256 = digest;
    }
    {
        auto ok = Library::load(dll, pinned);
        CHECK(ok.ok());
        if (ok)
            CHECK(ok->provider_entry() != nullptr);
    }

    // A junction inside a trusted directory that points outside it is refused: the final
    // path is what is checked.
    const fs::path trusted_dir = fs::temp_directory_path() / ("msix_rt_sdk_trusted_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(trusted_dir, ec);
    fs::create_directories(trusted_dir);
    const fs::path junction = trusted_dir / "escape";
    const std::wstring cmd = L"cmd /c mklink /J \"" + junction.wstring() + L"\" \"" + dll.parent_path().wstring() + L"\" >nul";
    if (_wsystem(cmd.c_str()) == 0) {
        LoadPolicy jp;
        jp.trusted_directories = {trusted_dir};
        CHECK(Library::load(junction / dll.filename(), jp).status() == Errc::unsupported);
        RemoveDirectoryW(junction.c_str()); // removes the junction, not its target
    } else {
        std::fputs("note: mklink /J unavailable; junction case not run\n", stderr);
    }
    fs::remove_all(trusted_dir, ec);
}

// ---- wrappers against the C++ example provider --------------------------------------------

struct Events : ConsumerCallbacks {
    std::vector<msix_rt_host_event> events;
    bool throw_on_frame = false;
    void on_host_event(const msix_rt_host_event& e) override { events.push_back(e); }
    void on_frame(const msix_rt_frame_info&) override {
        if (throw_on_frame)
            throw std::runtime_error("handler bug");
    }
};

struct Keys : InputHandler {
    int count = 0;
    std::uint32_t on_input(const msix_rt_input_event&) override {
        ++count;
        return MSIX_RT_INPUT_CONSUMED;
    }
};

struct Overlay : RenderHandler {
    std::vector<std::uint32_t> events;
    int overlays = 0;
    void on_device_event(std::uint32_t ev, void*, std::uint32_t, std::uint32_t, std::uint32_t) override {
        events.push_back(ev);
    }
    void on_overlay(const msix_rt_d3d11_frame&) override { ++overlays; }
};

void test_wrappers(const fs::path& dll) {
    LoadPolicy policy;
    policy.trusted_directories = {dll.parent_path()};
    auto opened = Provider::load(dll, policy);
    CHECK(opened.ok());
    if (!opened) {
        std::fprintf(stderr, "load: %s\n", opened.status().message().c_str());
        return;
    }
    Provider p = std::move(*opened);
    CHECK(p.info().name == "msix.example.cpp-provider");
    CHECK(p.on_presentation_thread());

    auto remote = p.remote_entities();
    CHECK(remote.ok());
    auto test = p.query(MSIX_RT_CAP_TEST_CONTROL, 1, sizeof(msix_rt_test_control_api));
    CHECK(test.ok());
    const auto* tc = test ? static_cast<const msix_rt_test_control_api*>(*test) : nullptr;

    // Calls before start fail locally.
    CHECK(remote->create("sixm.marker", make_pose(0, 0, 0)).status() == Errc::wrong_state);

    Events events;
    CHECK(p.start(events).ok());
    CHECK(p.start(events) == Errc::wrong_state);
    auto arch = remote->archetypes();
    CHECK(arch.ok() && !arch->empty());

    auto a = remote->create("sixm.marker", make_pose(1, 2, 3));
    CHECK(a.ok());
    CHECK(remote->create("sixm.marker", make_pose(std::nan(""), 0, 0)).status() == Errc::invalid_argument);
    CHECK(remote->create("sixm.marker", make_pose(0, 0, 0, {0, 0, 0, 2})).status() == Errc::invalid_argument); // not unit

    // Forged handles never reach the provider.
    const msix_rt_entity_handle forged{a->world, a->slot + 1};
    CHECK(remote->retire(forged) == Errc::stale_handle);
    msix_rt_entity_state states[2] = {make_state(*a, make_pose(5, 5, 5)), make_state(forged, make_pose(6, 6, 6))};
    std::uint32_t skipped = 0;
    CHECK(remote->present(states, &skipped).ok());
    CHECK(skipped == 1);
    CHECK(remote->provider_live_count() == 1);

    // Wrong thread fails locally.
    Status off_thread;
    std::thread([&] { off_thread = remote->retire(*a); }).join();
    CHECK(off_thread == Errc::wrong_thread);
    CHECK(remote->holds(*a));

    auto obs = p.local_observer();
    CHECK(obs.ok());
    if (obs) {
        auto o = obs->observe();
        CHECK(o.ok() && o->world == p.current_world());
    }
    auto in = p.intent();
    CHECK(in.ok() && in->sample().ok());

    // World reload through test control: the SDK untracks old handles.
    if (tc) {
        CHECK(tc->reload_world(tc->self) == MSIX_RT_OK);
        CHECK(!remote->holds(*a));
        CHECK(remote->tracked() == 0);
        CHECK(remote->retire(*a) == Errc::stale_handle);
        CHECK(events.events.size() == 2);

        // Host-initiated loss untracks the handle too.
        auto b = remote->create("sixm.marker", make_pose(0, 0, 0));
        CHECK(b.ok());
        if (b) {
            CHECK(tc->destroy_entity(tc->self, *b, MSIX_RT_E_DEVICE_LOST) == MSIX_RT_OK);
            CHECK(!remote->holds(*b));
            CHECK(p.stats().entities_lost == 1);
        }
    }

    // Sinks: RAII registration and removal.
    auto input = p.input_events();
    auto render = p.render_d3d11();
    CHECK(input.ok() && render.ok());
    Keys keys;
    Overlay overlay;
    {
        auto reg = input->register_handler(keys);
        auto rreg = render->register_handler(overlay);
        CHECK(reg.ok() && reg->active() && rreg.ok());
        msix_rt_test_stats st{};
        st.struct_size = sizeof st;
        if (tc) {
            CHECK(tc->stats(tc->self, &st) == MSIX_RT_OK && st.sinks_registered == 2);
            msix_rt_input_event e{};
            e.struct_size = sizeof e;
            e.kind = MSIX_RT_INPUT_KEY_DOWN;
            CHECK(tc->post_input(tc->self, &e, 1, sizeof e) == MSIX_RT_OK);
            CHECK(tc->pump_input(tc->self) == MSIX_RT_OK);
            CHECK(tc->render_frames(tc->self, 1) == MSIX_RT_OK);
        }
        CHECK(keys.count == 1);
        CHECK(overlay.overlays == 1 && !overlay.events.empty() && overlay.events[0] == MSIX_RT_DEVICE_CREATED);
    } // registrations destroyed here: set_sink(NULL), render sink gets DETACHED
    CHECK(!overlay.events.empty() && overlay.events.back() == MSIX_RT_DEVICE_DETACHED);
    if (tc) {
        msix_rt_test_stats st{};
        st.struct_size = sizeof st;
        CHECK(tc->stats(tc->self, &st) == MSIX_RT_OK && st.sinks_registered == 0);
    }

    // A handler exception is swallowed at the ABI boundary and counted.
    events.throw_on_frame = true;
    if (tc)
        CHECK(tc->pump_frames(tc->self, 2) == MSIX_RT_OK);
    CHECK(p.stats().callbacks_exceptions == 2);
    events.throw_on_frame = false;

    // A registration that outlives stop is harmless.
    auto late = input->register_handler(keys);
    CHECK(late.ok());
    p.stop();
    CHECK(remote->create("sixm.marker", make_pose(0, 0, 0)).status() == Errc::wrong_state);
    late->reset(); // provider already removed the sink; set_sink(NULL) is OK in every state
    CHECK(p.stats().callbacks_while_stopped == 0);
    CHECK(p.stats().provider_violations == 0);

    // Deterministic shutdown: close, then the library is released once no wrapper holds it.
    p.shutdown();
    CHECK(!p.valid());
    CHECK(remote->create("sixm.marker", make_pose(0, 0, 0)).status() == Errc::wrong_state);
    *remote = RemoteEntities{};
    *obs = LocalObserver{};
    *in = IntentSampler{};
    *input = InputEvents{};
    *render = RenderD3D11{};
    test = Result<const void*>(Status(Errc::not_found));
    p = Provider{};
    CHECK(GetModuleHandleW(dll.c_str()) == nullptr); // FreeLibrary happened
}

void test_helpers() {
    for (double h : {0.0, 45.0, 90.0, -90.0, 180.0, -179.5, 12.25}) {
        const double back = heading_from_quat(quat_from_heading(h));
        const double expect = h <= -180.0 ? h + 360.0 : h;
        CHECK(std::fabs(back - expect) < 1e-4);
    }
    // h = 90 rotates +Y onto +X (spec §8.3).
    const auto q = quat_from_heading(90);
    const double x = 2.0 * (double(q.x) * q.y - double(q.w) * q.z); // first column of R applied to +Y: (2(xy - wz), ..)
    CHECK(std::fabs(x - 1.0) < 1e-6);

    GenerationTranslator t;
    CHECK(t.ready(5) == 1);
    CHECK(t.ready(6) == 0);      // already current
    CHECK(t.lost(4) == 0);       // not current
    CHECK(t.lost(5) == 1);
    CHECK(t.ready(5) == 0);      // not newer than every earlier generation
    CHECK(t.ready(9) == 2);
    CHECK(t.translate(9) == 2 && t.translate(5) == 0 && t.translate(0) == 0);

    Status s(Errc::stale_handle, "here");
    CHECK(!s.ok() && s.name() == "E_STALE_HANDLE" && s.message() == "E_STALE_HANDLE (here)");
    CHECK(result_name(-999) == "UNKNOWN_ERROR" && result_name(42) == "UNKNOWN_SUCCESS");
    Result<int> bad(Status(MSIX_RT_OK)); // success without value is reported as internal
    CHECK(!bad && bad.status() == Errc::internal);
    bool threw = false;
    try {
        (void)Result<int>(Errc::capacity).value();
    } catch (const Error& e) {
        threw = e.status() == Errc::capacity;
    }
    CHECK(threw);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
    if (argc != 2) {
        std::fputs("usage: msix_rt_sdk_tests <absolute path to msix_rt_example_cpp_provider.dll>\n", stderr);
        return 2;
    }
    const fs::path dll = fs::path(argv[1]).lexically_normal();
    test_helpers();
    test_open_rejection();
    test_loader(dll);
    test_wrappers(dll);
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::puts("msix_rt SDK tests passed");
    return 0;
}
