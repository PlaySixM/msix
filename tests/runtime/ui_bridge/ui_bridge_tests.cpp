// UI bridge tests (C003 phases 3 and 6). SIMULATED UI HOST: every end-to-end test runs the game-
// side bridge against synthetic_ui_peer (not CEF), launched in an AppContainer exactly as a
// shipped UI host would be. Covers the codec, session authentication, versions, frames and
// shared-texture sync, transparency and composition, input/focus/cursor, several views,
// resolution changes, bridge messages and limits, backpressure, failure recovery and races.
//
//   msix_rt_ui_bridge_tests [--warp] [filter]
#include "msix/runtime/ui_bridge/bridge.hpp"
#include "msix/runtime/ui_bridge/protocol.hpp"

#include <aclapi.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <sddl.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;
using namespace msix::rt;
using namespace msix::rt::ui;

namespace {

int g_failures = 0, g_checks = 0;
#define CHECK(c)                                                                                                      \
    do {                                                                                                              \
        ++g_checks;                                                                                                   \
        if (!(c)) {                                                                                                   \
            ++g_failures;                                                                                             \
            std::printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #c);                                              \
        }                                                                                                             \
    } while (0)

std::filesystem::path g_peer;      // staged copy readable by the test container
std::wstring g_container;
bool g_warp = false;

constexpr std::uint32_t W = 320, H = 180;
constexpr float kBg = 51.f / 255.f; // clear colour, all channels

struct Gpu {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11Texture2D> rt, staging;
    ComPtr<ID3D11RenderTargetView> rtv;
    bool create(IDXGIAdapter* on = nullptr) {
        const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(D3D11CreateDevice(on, on ? D3D_DRIVER_TYPE_UNKNOWN : g_warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1, D3D11_SDK_VERSION, &device, nullptr,
                                     &ctx)))
            return false;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = W;
        td.Height = H;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &rt)) ||
            FAILED(device->CreateRenderTargetView(rt.Get(), nullptr, &rtv)))
            return false;
        td.BindFlags = 0;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &staging));
    }
    void frame(UiBridge& b) {
        const float c[4] = {kBg, kBg, kBg, 1.f};
        ctx->ClearRenderTargetView(rtv.Get(), c);
        b.render(ctx.Get(), rtv.Get(), W, H);
    }
    std::uint32_t pixel(int x, int y) {
        ctx->CopyResource(staging.Get(), rt.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
            return 0;
        const auto v = *reinterpret_cast<const std::uint32_t*>(static_cast<const std::uint8_t*>(m.pData) +
                                                                 static_cast<std::size_t>(y) * m.RowPitch + x * 4);
        ctx->Unmap(staging.Get(), 0);
        return v;
    }
};

BridgeConfig config(const wchar_t* mode = L"normal", unsigned arg = 0) {
    BridgeConfig c;
    c.host_executable = g_peer;
    c.host_arguments = std::wstring(L"--mode ") + mode + L" --arg " + std::to_wstring(arg);
    c.isolation = Isolation::appcontainer;
    c.container_name = g_container;
    c.handshake_timeout_ms = 3000;
    c.ping_interval_ms = 200;
    c.pong_timeout_ms = 1000;
    c.write_stall_ms = 1000;
    c.restart_backoff_ms = 100;
    c.shutdown_wait_ms = 1500;
    c.auto_restart = false;
    return c;
}

struct Harness {
    Gpu& gpu;
    UiBridge bridge;
    std::vector<Event> events;
    Harness(Gpu& g, BridgeConfig c) : gpu(g), bridge(std::move(c)) { bridge.on_device_created(g.device.Get()); }
    ~Harness() {
        bridge.stop();
        bridge.on_device_lost();
    }
    Status start() { return bridge.start(adapter_luid(gpu.device.Get()), W, H, 1.f); }
    void tick() {
        bridge.pump(events);
        gpu.frame(bridge);
        Sleep(5);
    }
    bool run_until(const std::function<bool()>& pred, int ms = 5000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            tick();
            if (pred())
                return true;
        }
        return false;
    }
    const Event* find(Event::Kind k, const std::string& text = {}, std::size_t from = 0) const {
        for (std::size_t i = from; i < events.size(); ++i)
            if (events[i].kind == k && (text.empty() || events[i].text.find(text) != std::string::npos))
                return &events[i];
        return nullptr;
    }
    bool has(Event::Kind k, const std::string& text = {}) const { return find(k, text) != nullptr; }
    ViewInfo info(ViewId id) const {
        for (auto& v : bridge.views())
            if (v.id == id)
                return v;
        return {};
    }
    bool ready_and_ready_views(std::initializer_list<ViewId> ids) {
        return run_until([&] {
            for (ViewId id : ids) {
                const auto i = info(id);
                if (i.state != ViewState::ready || i.shown_seq == 0)
                    return false;
            }
            return true;
        });
    }
    bool lost(const std::string& why = {}) {
        return run_until([&] { return has(Event::Kind::host_lost, why); });
    }
};

ViewSpec spec(int x, int y, int w, int h, int z = 0) {
    ViewSpec s;
    s.resource_id = "demo.hud";
    s.view_name = "main";
    s.layout.bounds = {x, y, w, h};
    s.layout.z = z;
    s.layout.flags = MSIX_UI_IPC_VIEW_VISIBLE | MSIX_UI_IPC_VIEW_INPUT | MSIX_UI_IPC_VIEW_TRANSPARENT;
    return s;
}

msix_rt_input_event input(std::uint32_t kind, int x = 0, int y = 0, std::uint32_t vk = 0) {
    msix_rt_input_event e{};
    e.struct_size = sizeof(e);
    e.kind = kind;
    e.x = x;
    e.y = y;
    e.virtual_key = vk;
    if (kind == MSIX_RT_INPUT_MOUSE_DOWN || kind == MSIX_RT_INPUT_MOUSE_UP)
        e.button = MSIX_RT_BUTTON_LEFT;
    return e;
}

// Premultiplied colour of the synthetic peer's view with UI id `ui` (see the peer's header).
std::uint32_t channel(std::uint32_t c, std::uint32_t a) { return (c * a + 127) / 255; }
bool close_to(std::uint32_t px, int shift, float expect) {
    const int v = static_cast<int>((px >> shift) & 0xFF);
    return std::abs(v - static_cast<int>(std::lround(expect * 255.f))) <= 3;
}
void expect_over_bg(std::uint32_t px, std::uint32_t ui, std::uint32_t a) {
    const std::uint32_t r = ui % 2 ? 200 : 40, g = ui % 2 ? 40 : 200, b = 60;
    const float k = 1.f - a / 255.f;
    CHECK(close_to(px, 16, channel(r, a) / 255.f + kBg * k));
    CHECK(close_to(px, 8, channel(g, a) / 255.f + kBg * k));
    CHECK(close_to(px, 0, channel(b, a) / 255.f + kBg * k));
}

// ==== codec ========================================================================================

void test_codec() {
    using namespace ipc;
    auto ok = [](const Bytes& b, Dir d) { return decode(b, d).ok(); };
    auto err = [](const Bytes& b, Dir d) { return decode(b, d).error; };

    msix_ui_ipc_hello h{};
    h.version_min = h.version_max = MSIX_UI_IPC_VERSION;
    h.surface_width = h.surface_height = 100;
    h.scale = 1.f;
    h.max_views = 4;
    CHECK(ok(encode(MSIX_UI_IPC_HELLO, h), Dir::to_ui));
    CHECK(err(encode(MSIX_UI_IPC_HELLO, h), Dir::to_game) == MSIX_UI_IPC_ERR_MALFORMED); // direction
    auto hb = h;
    hb.version_min = 0x0101;
    hb.version_max = 0x0100;
    CHECK(!ok(encode(MSIX_UI_IPC_HELLO, hb), Dir::to_ui));
    hb = h;
    hb.scale = std::nanf("");
    CHECK(!ok(encode(MSIX_UI_IPC_HELLO, hb), Dir::to_ui));
    hb = h;
    hb.reserved0 = 1;
    CHECK(!ok(encode(MSIX_UI_IPC_HELLO, hb), Dir::to_ui));

    // Length mismatches: one byte short, one byte extra.
    auto m = encode(MSIX_UI_IPC_HELLO, h);
    m.pop_back();
    CHECK(err(m, Dir::to_ui) == MSIX_UI_IPC_ERR_MALFORMED);
    m = encode(MSIX_UI_IPC_HELLO, h);
    m.push_back(0);
    CHECK(err(m, Dir::to_ui) == MSIX_UI_IPC_ERR_MALFORMED);
    // Header says more than arrived / more than 64 KiB / unknown type / major version 2.
    msix_ui_ipc_header hdr{70000, MSIX_UI_IPC_BRIDGE, MSIX_UI_IPC_VERSION};
    CHECK(check_header(hdr) == MSIX_UI_IPC_ERR_TOO_LARGE);
    hdr = {0, 99, MSIX_UI_IPC_VERSION};
    CHECK(check_header(hdr) == MSIX_UI_IPC_ERR_MALFORMED);
    hdr = {sizeof(msix_ui_ipc_ping), MSIX_UI_IPC_PING, 0x0200};
    CHECK(check_header(hdr) == MSIX_UI_IPC_ERR_VERSION);
    CHECK(err(Bytes(4), Dir::to_ui) == MSIX_UI_IPC_ERR_MALFORMED);

    // Counts above their maxima.
    msix_ui_ipc_ring r{1, 4, 1, 16, 16, 87, 0};
    std::uint64_t hv[4]{};
    CHECK(!ok(encode(MSIX_UI_IPC_RING, r, {std::span<const std::uint8_t>(reinterpret_cast<std::uint8_t*>(hv), 32)}),
              Dir::to_game));
    r.slot_count = 2;
    CHECK(ok(encode(MSIX_UI_IPC_RING, r, {std::span<const std::uint8_t>(reinterpret_cast<std::uint8_t*>(hv), 16)}),
             Dir::to_game));
    r.dxgi_format = 28; // RGBA: not the agreed format
    CHECK(!ok(encode(MSIX_UI_IPC_RING, r, {std::span<const std::uint8_t>(reinterpret_cast<std::uint8_t*>(hv), 16)}),
              Dir::to_game));
    msix_ui_ipc_frame_ready f{1, 0, 1, 1, 33, 0};
    CHECK(!ok(encode(MSIX_UI_IPC_FRAME_READY, f), Dir::to_game));
    f.dirty_count = 1;
    msix_ui_ipc_rect bad{-1, 0, 4, 4};
    CHECK(!ok(encode(MSIX_UI_IPC_FRAME_READY, f, {std::span<const std::uint8_t>(reinterpret_cast<std::uint8_t*>(&bad), 16)}),
              Dir::to_game));
    msix_ui_ipc_input in{};
    in.view = 1;
    in.kind = 9;
    in.text_size = 65;
    std::string t(65, 'a');
    CHECK(!ok(encode(MSIX_UI_IPC_INPUT, in, {bytes_of(t)}), Dir::to_ui));
    in.kind = 10; // IME composition: reserved
    in.text_size = 0;
    CHECK(!ok(encode(MSIX_UI_IPC_INPUT, in), Dir::to_ui));
    std::string big(MSIX_UI_IPC_MAX_BRIDGE + 1, 'x');
    msix_ui_ipc_bridge br{1, static_cast<std::uint32_t>(big.size())};
    CHECK(err(encode(MSIX_UI_IPC_BRIDGE, br, {bytes_of(big)}), Dir::to_game) != 0);
    big.resize(MSIX_UI_IPC_MAX_BRIDGE);
    br.size = MSIX_UI_IPC_MAX_BRIDGE;
    CHECK(ok(encode(MSIX_UI_IPC_BRIDGE, br, {bytes_of(big)}), Dir::to_game)); // exactly 64 KiB in total
    msix_ui_ipc_view_open vo{};
    vo.bounds = {0, 0, 10, 10};
    vo.resource_id_size = 0; // empty resource id
    vo.view_name_size = 1;
    CHECK(!ok(encode(MSIX_UI_IPC_VIEW_OPEN, vo, {bytes_of("m")}), Dir::to_ui));
    vo.resource_id_size = 65;
    std::string rid(65, 'r');
    CHECK(!ok(encode(MSIX_UI_IPC_VIEW_OPEN, vo, {bytes_of(rid), bytes_of("m")}), Dir::to_ui));
    msix_ui_ipc_view_state vs{1, 0, 9, 0};
    CHECK(!ok(encode(MSIX_UI_IPC_VIEW_STATE, vs), Dir::to_game));
    msix_ui_ipc_surface s{0, 10, 1.f, 0};
    CHECK(!ok(encode(MSIX_UI_IPC_SURFACE, s), Dir::to_ui));
    msix_ui_ipc_error e{1, 300};
    std::string et(300, 'e');
    CHECK(!ok(encode(MSIX_UI_IPC_ERROR, e, {bytes_of(et)}), Dir::to_game));
    CHECK(ok(encode_empty(MSIX_UI_IPC_SHUTDOWN), Dir::to_ui));
    CHECK(!ok(encode_empty(MSIX_UI_IPC_SHUTDOWN), Dir::to_game));
}

// ==== session ==========================================================================================

void test_handshake_and_isolation(Gpu& gpu) {
    Harness t(gpu, config());
    CHECK(t.start().ok());
    CHECK(t.run_until([&] { return t.has(Event::Kind::host_ready); }));
    const Event* r = t.find(Event::Kind::host_ready);
    CHECK(r && r->text.find("SIMULATED") != std::string::npos);
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, t.bridge.host_pid());
    CHECK(p != nullptr);
    if (p) {
        auto f = token_facts(p);
        CHECK(f && f->appcontainer && f->integrity_rid == SECURITY_MANDATORY_LOW_RID);
        CloseHandle(p);
    }
    CHECK(!t.has(Event::Kind::error));
}

void expect_refused(Gpu& gpu, const wchar_t* mode, std::uint32_t code, const char* why) {
    Harness t(gpu, config(mode));
    CHECK(t.start().ok());
    CHECK(t.lost(why));
    const Event* e = t.find(Event::Kind::host_lost);
    CHECK(e && (code == 0 || e->code == code));
    CHECK(!t.bridge.host_ready());
    CHECK(t.run_until([&] { return t.has(Event::Kind::host_gave_up); }, 2000)); // auto_restart off
}

void test_auth_and_versions(Gpu& gpu) {
    expect_refused(gpu, L"bad-nonce", MSIX_UI_IPC_ERR_AUTH, "nonce");
    expect_refused(gpu, L"bad-pid", MSIX_UI_IPC_ERR_AUTH, "nonce");
    expect_refused(gpu, L"bad-version", MSIX_UI_IPC_ERR_VERSION, "version");
    expect_refused(gpu, L"missing-caps", MSIX_UI_IPC_ERR_VERSION, "capabilities");
    expect_refused(gpu, L"no-ack", 0, "HELLO_ACK");
}

void test_malformed(Gpu& gpu) {
    expect_refused(gpu, L"unknown-type", MSIX_UI_IPC_ERR_MALFORMED, "protocol error");
    expect_refused(gpu, L"oversize", MSIX_UI_IPC_ERR_TOO_LARGE, "64 KiB");
    expect_refused(gpu, L"wrong-direction", MSIX_UI_IPC_ERR_MALFORMED, "direction");
    for (const wchar_t* mode : {L"malformed", L"unknown-view"}) {
        Harness t(gpu, config(mode));
        CHECK(t.start().ok());
        CHECK(t.bridge.open_view(spec(10, 10, 64, 48)).ok());
        CHECK(t.lost("protocol error"));
        CHECK(t.bridge.stats().protocol_errors >= 1);
    }
}

// ==== frames, composition, views ======================================================================

void test_frames_and_composition(Gpu& gpu) {
    Harness t(gpu, config());
    CHECK(t.start().ok());
    auto a = t.bridge.open_view(spec(20, 20, 120, 80, 1));
    auto b = t.bridge.open_view(spec(100, 60, 120, 80, 2));
    CHECK(a && b);
    if (!a || !b)
        return;
    CHECK(t.ready_and_ready_views({*a, *b}));
    const auto ia = t.info(*a), ib = t.info(*b);
    CHECK(ia.texture_width == 120 && ia.texture_height == 80 && ia.ring_generation != 0);
    t.tick();
    expect_over_bg(gpu.pixel(60, 40), ia.ui_view, 128); // A only, alpha 128
    const std::uint32_t hole = gpu.pixel(200, 130);     // B's transparent quarter
    CHECK(close_to(hole, 16, kBg) && close_to(hole, 8, kBg) && close_to(hole, 0, kBg));
    CHECK(gpu.pixel(101, 61) == 0xFFFFFFFFu);           // B's opaque white corner, on top of A
    // Overlap: B (z 2) over A (z 1) over the background.
    const std::uint32_t o = gpu.pixel(110, 70);
    const float k = 1.f - 128.f / 255.f;
    const std::uint32_t ra = ia.ui_view % 2 ? 200 : 40, rb = ib.ui_view % 2 ? 200 : 40;
    CHECK(close_to(o, 16, channel(rb, 128) / 255.f + (channel(ra, 128) / 255.f + kBg * k) * k));
    // Frames keep arriving.
    const auto seq = t.info(*a).shown_seq;
    CHECK(t.run_until([&] { return t.info(*a).shown_seq > seq + 5; }));
    CHECK(t.bridge.stats().frames_shown > 10);
    CHECK(!t.has(Event::Kind::error));
}

void test_resize_and_surface(Gpu& gpu) {
    Harness t(gpu, config());
    CHECK(t.start().ok());
    auto a = t.bridge.open_view(spec(20, 20, 64, 48));
    CHECK(a && t.ready_and_ready_views({*a}));
    if (!a)
        return;
    const auto gen = t.info(*a).ring_generation;
    ViewLayout l = spec(10, 10, 160, 100).layout;
    CHECK(t.bridge.set_layout(*a, l).ok());
    CHECK(t.bridge.set_surface(W, H, 1.25f).ok());
    CHECK(t.run_until([&] {
        const auto i = t.info(*a);
        return i.ring_generation > gen && i.texture_width == 160 && i.texture_height == 100 && i.shown_seq > 0;
    }));
    // Several resizes in a row (rings for older sizes may still be in flight: accepted).
    for (int k = 0; k < 4; ++k) {
        l.bounds.width = 100 + 10 * k;
        CHECK(t.bridge.set_layout(*a, l).ok());
        t.tick();
    }
    CHECK(t.run_until([&] { return t.info(*a).texture_width == 130; }));
    CHECK(t.bridge.host_ready());
    // Hidden views are not drawn and lose focus.
    CHECK(t.bridge.set_focus(*a).ok());
    l.flags = MSIX_UI_IPC_VIEW_INPUT;
    CHECK(t.bridge.set_layout(*a, l).ok());
    CHECK(t.bridge.focused() == 0);
    t.tick();
    const std::uint32_t px = gpu.pixel(15, 15);
    CHECK(close_to(px, 16, kBg));
}

void test_view_limits_and_failure(Gpu& gpu) {
    auto c = config();
    c.max_views = 2;
    Harness t(gpu, c);
    CHECK(t.start().ok());
    CHECK(t.run_until([&] { return t.bridge.host_ready(); }));
    auto a = t.bridge.open_view(spec(0, 0, 32, 32));
    auto missing = spec(40, 0, 32, 32);
    missing.resource_id = "missing.resource";
    auto m = t.bridge.open_view(missing);
    CHECK(a && m);
    CHECK(t.bridge.open_view(spec(80, 0, 32, 32)).status() == Errc::capacity);
    CHECK(t.run_until([&] { return m && t.info(*m).state == ViewState::failed; }));
    ViewSpec bad = spec(0, 0, 32, 32);
    bad.resource_id = std::string(65, 'r');
    CHECK(t.bridge.open_view(bad).status() == Errc::invalid_argument);
    bad = spec(0, 0, 0, 32);
    CHECK(t.bridge.open_view(bad).status() == Errc::invalid_argument);
}

// ==== input, focus, cursor =============================================================================

void test_input_focus_cursor(Gpu& gpu) {
    Harness t(gpu, config());
    CHECK(t.start().ok());
    auto a = t.bridge.open_view(spec(20, 20, 120, 80));
    CHECK(a && t.ready_and_ready_views({*a}));
    if (!a)
        return;
    auto& B = t.bridge;
    // Keyboard before any focus goes to the game.
    CHECK(!B.route_input(input(MSIX_RT_INPUT_KEY_DOWN, 0, 0, 'K')));
    // Pointer: left half HAND, right half IBEAM, outside -> the game's cursor.
    CHECK(B.route_input(input(MSIX_RT_INPUT_MOUSE_MOVE, 30, 30)));
    CHECK(t.run_until([&] { return B.cursor() == MSIX_UI_IPC_CURSOR_HAND; }));
    CHECK((B.desired_capture() & MSIX_RT_CAPTURE_MOUSE) != 0);
    CHECK(B.route_input(input(MSIX_RT_INPUT_MOUSE_MOVE, 130, 30)));
    CHECK(t.run_until([&] { return B.cursor() == MSIX_UI_IPC_CURSOR_IBEAM; }));
    CHECK(!B.route_input(input(MSIX_RT_INPUT_MOUSE_MOVE, 300, 170)));
    CHECK(t.run_until([&] { return B.cursor() == kGameCursor; }));
    CHECK((B.desired_capture() & MSIX_RT_CAPTURE_MOUSE) == 0);
    // Click inside: focus (game decision), click delivered in view coordinates.
    CHECK(B.route_input(input(MSIX_RT_INPUT_MOUSE_DOWN, 50, 45)));
    CHECK(B.route_input(input(MSIX_RT_INPUT_MOUSE_UP, 50, 45)));
    CHECK(B.focused() == *a);
    CHECK(t.run_until([&] { return t.has(Event::Kind::bridge_message, "\"x\":30,\"y\":25"); }));
    CHECK(t.has(Event::Kind::focus_changed));
    CHECK((B.desired_capture() & (MSIX_RT_CAPTURE_KEYBOARD | MSIX_RT_CAPTURE_TEXT)) ==
          (MSIX_RT_CAPTURE_KEYBOARD | MSIX_RT_CAPTURE_TEXT));
    // Keys and text go to the focused view.
    CHECK(B.route_input(input(MSIX_RT_INPUT_KEY_DOWN, 0, 0, 'K')));
    auto text = input(MSIX_RT_INPUT_TEXT);
    text.text = {"\xC3\xA9", 2};
    CHECK(B.route_input(text));
    CHECK(t.run_until([&] { return t.has(Event::Kind::bridge_message, "\"vk\":75"); }));
    CHECK(t.run_until([&] { return t.has(Event::Kind::bridge_message, "\xC3\xA9"); }));
    // Escape is the game's: clears focus, never forwarded.
    CHECK(B.route_input(input(MSIX_RT_INPUT_KEY_DOWN, 0, 0, 0x1B)));
    CHECK(B.route_input(input(MSIX_RT_INPUT_KEY_UP, 0, 0, 0x1B)));
    CHECK(B.focused() == 0);
    t.run_until([] { return false; }, 300);
    CHECK(!t.has(Event::Kind::bridge_message, "\"vk\":27"));
    CHECK(!B.route_input(input(MSIX_RT_INPUT_KEY_DOWN, 0, 0, 'K')));
    // Clicking the game takes focus back.
    CHECK(B.set_focus(*a).ok());
    CHECK(!B.route_input(input(MSIX_RT_INPUT_MOUSE_DOWN, 300, 170)));
    CHECK(B.focused() == 0);
    // Drag: a press inside keeps routing to the view until release.
    CHECK(B.route_input(input(MSIX_RT_INPUT_MOUSE_DOWN, 30, 30)));
    CHECK(B.route_input(input(MSIX_RT_INPUT_MOUSE_MOVE, 300, 170)));
    CHECK(B.route_input(input(MSIX_RT_INPUT_MOUSE_UP, 300, 170)));
    CHECK(!B.route_input(input(MSIX_RT_INPUT_MOUSE_MOVE, 300, 170)));
}

void test_focus_requests_are_not_granted(Gpu& gpu) {
    Harness t(gpu, config(L"focus-spam"));
    CHECK(t.start().ok());
    auto a = t.bridge.open_view(spec(20, 20, 64, 48));
    CHECK(a && t.run_until([&] { return t.has(Event::Kind::focus_request); }));
    t.run_until([] { return false; }, 300);
    CHECK(t.bridge.focused() == 0);
    CHECK(t.bridge.host_ready());
}

// ==== bridge messages and limits ======================================================================

void test_bridge_messages(Gpu& gpu) {
    Harness t(gpu, config());
    CHECK(t.start().ok());
    auto a = t.bridge.open_view(spec(20, 20, 64, 48));
    CHECK(a && t.ready_and_ready_views({*a}));
    if (!a)
        return;
    CHECK(t.bridge.send_bridge(*a, R"({"hello":"page"})").ok());
    CHECK(t.run_until([&] { return t.has(Event::Kind::bridge_message, "\"hello\":\"page\""); }));
    CHECK(t.bridge.send_bridge(*a, std::string(MSIX_UI_IPC_MAX_BRIDGE + 1, ' ')).errc() == Errc::capacity);
    CHECK(t.bridge.send_bridge(9999, "{}").errc() == Errc::not_found);
}

void test_flood_and_utf8(Gpu& gpu) {
    {
        Harness t(gpu, config(L"flood"));
        CHECK(t.start().ok());
        auto a = t.bridge.open_view(spec(20, 20, 64, 48));
        CHECK(a && t.run_until([&] { return t.bridge.stats().bridge_in_dropped >= 150; }));
        CHECK(t.bridge.stats().bridge_in <= 100);
        CHECK(t.bridge.host_ready());
    }
    {
        Harness t(gpu, config(L"bad-utf8"));
        CHECK(t.start().ok());
        auto a = t.bridge.open_view(spec(20, 20, 64, 48));
        CHECK(a && t.run_until([&] { return t.bridge.stats().bridge_in_dropped >= 1; }));
        CHECK(t.bridge.host_ready());
    }
}

void test_backpressure(Gpu& gpu) {
    Harness t(gpu, config(L"no-read"));
    CHECK(t.start().ok());
    auto a = t.bridge.open_view(spec(20, 20, 64, 48));
    CHECK(a && t.run_until([&] { return a && t.info(*a).state == ViewState::ready; }));
    if (!a)
        return;
    CHECK(t.bridge.set_focus(*a).ok());
    const auto before = std::chrono::steady_clock::now();
    for (int i = 0; i < 6000; ++i)
        t.bridge.route_input(input(MSIX_RT_INPUT_KEY_DOWN, 0, 0, 'A'));
    // The input thread never blocked on the pipe.
    CHECK(std::chrono::steady_clock::now() - before < std::chrono::milliseconds(1000));
    CHECK(t.bridge.stats().input_dropped > 0);
    CHECK(t.lost());
}

// ==== textures and handles ============================================================================

void test_stale_and_hold(Gpu& gpu) {
    {
        Harness t(gpu, config(L"stale"));
        CHECK(t.start().ok());
        auto a = t.bridge.open_view(spec(20, 20, 64, 48));
        CHECK(a && t.run_until([&] { return t.bridge.stats().frames_stale >= 3; }));
        CHECK(t.bridge.host_ready());
        CHECK(a && t.info(*a).shown_seq > 3);
    }
    {
        Harness t(gpu, config(L"hold"));
        CHECK(t.start().ok());
        auto a = t.bridge.open_view(spec(20, 20, 64, 48));
        CHECK(a && t.run_until([&] { return t.bridge.stats().acquire_timeouts >= 3; }));
        CHECK(t.bridge.host_ready());
        CHECK(a && t.info(*a).shown_seq > 0); // the last good frame is still shown
    }
}

void test_unauthorised_handles(Gpu& gpu) {
    DWORD before = 0, after = 0;
    GetProcessHandleCount(GetCurrentProcess(), &before);
    for (const wchar_t* mode : {L"bad-handles", L"garbage-handles", L"pseudo-handles", L"wrong-size", L"ring-spam", L"bad-slot"}) {
        Harness t(gpu, config(mode));
        CHECK(t.start().ok());
        CHECK(t.bridge.open_view(spec(20, 20, 64, 48)).ok());
        CHECK(t.lost("protocol error"));
        CHECK(t.bridge.stats().rings_accepted <= 1);
        if (std::wstring(mode) == L"ring-spam")
            CHECK(t.find(Event::Kind::host_lost)->code == MSIX_UI_IPC_ERR_LIMIT);
    }
    GetProcessHandleCount(GetCurrentProcess(), &after);
    CHECK(after <= before + 8); // duplicated handles were closed on refusal
}

// ==== failure and recovery ============================================================================

void test_crash_recovery(Gpu& gpu) {
    auto c = config(L"crash", 30);
    c.auto_restart = true;
    Harness t(gpu, c);
    CHECK(t.start().ok());
    auto a = t.bridge.open_view(spec(20, 20, 64, 48));
    CHECK(a && t.ready_and_ready_views({*a}));
    CHECK(t.lost());
    CHECK(a && t.info(*a).state == ViewState::opening); // waiting for the restarted host
    // Restarted: host ready again, the view reopened and frames shown again.
    std::size_t first_lost = 0;
    for (std::size_t i = 0; i < t.events.size(); ++i)
        if (t.events[i].kind == Event::Kind::host_lost) {
            first_lost = i;
            break;
        }
    CHECK(t.run_until([&] { return t.find(Event::Kind::host_ready, {}, first_lost) != nullptr; }));
    CHECK(t.run_until([&] { return a && t.info(*a).shown_seq > 0 && t.info(*a).state == ViewState::ready; }));
    CHECK(t.bridge.focused() == 0);
    // It keeps crashing: three starts within a minute, then the bridge gives up.
    CHECK(t.run_until([&] { return t.has(Event::Kind::host_gave_up); }, 15000));
    CHECK(t.bridge.stats().sessions == 3);
    CHECK(!t.bridge.host_ready());
    gpu.frame(t.bridge); // textures already released: draws nothing
    CHECK(close_to(gpu.pixel(30, 30), 16, kBg));
}

// The browser's GPU process renders on another adapter (2) or not at all (9): the page must still reach the player.
void test_no_gpu_frames(Gpu& gpu) {
    for (const unsigned code : {MSIX_UI_IPC_ERR_ADAPTER_MISMATCH, MSIX_UI_IPC_ERR_NO_FRAMES}) {
        auto c = config(L"no-gpu", code);
        c.auto_restart = true;
        c.restart_backoff_ms = 60000; // a back-off here would show as a time-out
        c.max_starts_per_minute = 1;  // and so would counting the change as a crash
        Harness t(gpu, c);
        CHECK(t.start().ok());
        auto a = t.bridge.open_view(spec(20, 20, 64, 48));
        CHECK(a && t.ready_and_ready_views({*a}));
        CHECK(!t.has(Event::Kind::host_gave_up));
        CHECK(t.bridge.stats().software_sessions == 1);
        gpu.frame(t.bridge);
        CHECK(!close_to(gpu.pixel(30, 40), 4, kBg));
    }
    // Known by now: the next page of this process does not find it out again.
    auto c = config(L"no-gpu", MSIX_UI_IPC_ERR_NO_FRAMES);
    c.auto_restart = true;
    Harness t(gpu, c);
    CHECK(t.start().ok());
    auto a = t.bridge.open_view(spec(20, 20, 64, 48));
    CHECK(a && t.ready_and_ready_views({*a}));
    CHECK(t.bridge.stats().sessions == 1 && t.bridge.stats().software_sessions == 1);
}

// A line for the log is not an error: the session goes on.
void test_note(Gpu& gpu) {
    Harness t(gpu, config(L"note"));
    CHECK(t.start().ok());
    auto a = t.bridge.open_view(spec(20, 20, 64, 48));
    CHECK(a && t.ready_and_ready_views({*a}));
    CHECK(t.run_until([&] { return t.has(Event::Kind::error, "pages on a test adapter"); }));
    CHECK(!t.has(Event::Kind::host_lost));
}

// A UI host that never works: its pages close (an open one holds the player's input), new ones are refused.
void test_give_up_closes_views(Gpu& gpu) {
    auto c = config(L"crash", 0);
    c.auto_restart = true;
    Harness t(gpu, c);
    CHECK(t.start().ok());
    auto a = t.bridge.open_view(spec(20, 20, 64, 48));
    CHECK(a.ok());
    CHECK(t.run_until([&] { return t.has(Event::Kind::host_gave_up); }, 15000));
    CHECK(t.run_until([&] {
        for (const auto& e : t.events)
            if (e.kind == Event::Kind::view_state && a && e.view == *a && e.state == ViewState::closed)
                return true;
        return false;
    }, 1000));
    CHECK(t.bridge.views().empty());
    CHECK(!t.bridge.open_view(spec(20, 20, 64, 48)).ok());
}

void test_audit_regressions(Gpu& gpu) {
    {
        Harness t(gpu, config(L"error-flood")); // every message would be an event: rate limit
        CHECK(t.start().ok());
        CHECK(t.bridge.open_view(spec(20, 20, 64, 48)).ok());
        CHECK(t.lost("4000 messages"));
    }
    {
        Harness t(gpu, config(L"close-on-press")); // the page closes while the button is held
        CHECK(t.start().ok());
        auto a = t.bridge.open_view(spec(20, 20, 64, 48));
        CHECK(a && t.ready_and_ready_views({*a}));
        CHECK(t.bridge.route_input(input(MSIX_RT_INPUT_MOUSE_DOWN, 30, 30)));
        CHECK(t.run_until([&] {
            for (auto& e : t.events)
                if (e.kind == Event::Kind::view_state && e.view == *a && e.state == ViewState::closed)
                    return true;
            return false;
        }));
        t.bridge.route_input(input(MSIX_RT_INPUT_MOUSE_UP, 300, 170));
        CHECK((t.bridge.desired_capture() & MSIX_RT_CAPTURE_MOUSE) == 0); // no stuck capture
        CHECK(t.bridge.focused() == 0);
        CHECK(t.bridge.views().empty()); // closed by the page: forgotten (C004)
    }
    {
        // A view the page closed is NOT reopened when the UI host is restarted (C004 finding).
        auto c = config(L"close-on-press");
        c.auto_restart = true;
        Harness t(gpu, c);
        CHECK(t.start().ok());
        auto a = t.bridge.open_view(spec(20, 20, 64, 48));
        auto b = t.bridge.open_view(spec(120, 20, 64, 48));
        CHECK(a && b && t.ready_and_ready_views({*a, *b}));
        CHECK(t.bridge.route_input(input(MSIX_RT_INPUT_MOUSE_DOWN, 30, 30))); // view a closes itself
        t.bridge.route_input(input(MSIX_RT_INPUT_MOUSE_UP, 30, 30));
        CHECK(t.run_until([&] { return t.bridge.views().size() == 1; }));
        if (HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, t.bridge.host_pid())) {
            TerminateProcess(h, 7);
            CloseHandle(h);
        }
        CHECK(t.lost());
        CHECK(t.run_until([&] { return b && t.info(*b).state == ViewState::ready && t.info(*b).shown_seq > 0; }, 8000));
        CHECK(t.bridge.views().size() == 1); // only b came back
    }
}

void test_hang_and_stall(Gpu& gpu) {
    {
        Harness t(gpu, config(L"hang"));
        CHECK(t.start().ok());
        CHECK(t.bridge.open_view(spec(20, 20, 64, 48)).ok());
        CHECK(t.lost("PONG"));
    }
    {
        Harness t(gpu, config(L"stall-ui"));
        CHECK(t.start().ok());
        CHECK(t.lost("UI thread stalled"));
    }
}

void test_device_reset(Gpu& gpu) {
    Harness t(gpu, config());
    CHECK(t.start().ok());
    auto a = t.bridge.open_view(spec(20, 20, 64, 48));
    CHECK(a && t.ready_and_ready_views({*a}));
    if (!a)
        return;
    const auto gen = t.info(*a).ring_generation;
    t.bridge.on_device_lost();
    t.bridge.on_device_created(gpu.device.Get());
    CHECK(t.run_until([&] { return t.info(*a).ring_generation > gen && t.info(*a).shown_seq > 0; }));
    CHECK(t.bridge.host_ready());
    for (auto& e : t.events)
        if (e.kind == Event::Kind::host_lost || e.kind == Event::Kind::error)
            std::printf("  event: %s (code %u)\n", e.text.c_str(), e.code);
}

// The overlay's device comes back on another adapter (each of this machine, Windows' software one included): open pages move
// there, and pages opened later show too, although the caller still names the adapter from before. By LUID: two adapters of
// one vendor (a Radeon card beside a Ryzen's own graphics) differ in nothing else that is safe to compare.
void test_adapter_change(Gpu& gpu) {
    ComPtr<IDXGIFactory1> f;
    ComPtr<IDXGIAdapter1> a;
    CHECK(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))));
    int software = 0;
    for (UINT i = 0; f && f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i, a.Reset()) {
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        if (adapter_luid(gpu.device.Get()).LowPart == d.AdapterLuid.LowPart)
            continue;
        software += (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
        std::printf("  to %ls\n", d.Description);
        Gpu other;
        CHECK(other.create(a.Get()));
        if (!other.staging)
            continue;
        {
            Harness t(gpu, config());
            CHECK(t.start().ok());
            auto v = t.bridge.open_view(spec(20, 20, 64, 48));
            CHECK(v && t.ready_and_ready_views({*v}));
            const auto gen = t.info(*v).ring_generation;
            t.bridge.on_device_lost();
            t.bridge.on_device_created(other.device.Get());
            const auto end = GetTickCount64() + 5000;
            while (GetTickCount64() < end && !(t.info(*v).ring_generation > gen && t.info(*v).shown_seq > 0)) {
                t.bridge.pump(t.events);
                other.frame(t.bridge);
                Sleep(5);
            }
            CHECK(!close_to(other.pixel(30, 40), 4, kBg));
            CHECK(!t.has(Event::Kind::host_lost));
        }
        Harness t(other, config());
        CHECK(t.bridge.start(adapter_luid(gpu.device.Get()), W, H, 1.f).ok());
        auto v = t.bridge.open_view(spec(20, 20, 64, 48));
        CHECK(v && t.ready_and_ready_views({*v}));
        other.frame(t.bridge);
        CHECK(!close_to(other.pixel(30, 40), 4, kBg));
        CHECK(!t.has(Event::Kind::host_lost));
    }
    CHECK(software == 1 || g_warp);
}

// A page's folder in a real AppContainer: refused with the reason in the game's log, and shown once the container may read it.
void test_content_root(Gpu& gpu) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path root = fs::temp_directory_path() / (L"msix-content-root-" + std::to_wstring(GetCurrentProcessId()));
    fs::create_directories(root / "still", ec);
    std::ofstream(root / "still" / "manifest.json") << "{}";
    std::ofstream(root / "still" / "index.html") << "<p>still</p>";
    auto c = config();
    c.host_arguments += L" --content-root \"" + root.wstring() + L"\"";
    {
        Harness t(gpu, c);
        CHECK(t.start().ok());
        CHECK(t.run_until([&] { return t.has(Event::Kind::host_lost, "--content-root refused: not a folder: Windows error 5"); }));
    }
    CHECK(grant_appcontainer_read_execute(root, g_container).ok());
    {
        Harness t(gpu, c);
        CHECK(t.start().ok());
        CHECK(t.run_until([&] { return t.has(Event::Kind::host_ready); }));
        auto v = t.bridge.open_view(spec(20, 20, 64, 48));
        CHECK(v && t.ready_and_ready_views({*v}));
    }
    fs::remove_all(root, ec);
}

// ==== lifecycle races ===================================================================================

void test_lifecycle(Gpu& gpu) {
    // Stop during the handshake, repeatedly; start twice is refused.
    for (int i = 0; i < 4; ++i) {
        Harness t(gpu, config());
        CHECK(t.start().ok());
        CHECK(t.start().errc() == Errc::wrong_state);
        t.bridge.stop();
        CHECK(!t.bridge.host_ready());
    }
    // Close a view before the UI host answered, and again while frames flow.
    {
        Harness t(gpu, config());
        CHECK(t.start().ok());
        CHECK(t.run_until([&] { return t.bridge.host_ready(); }));
        auto a = t.bridge.open_view(spec(20, 20, 64, 48));
        CHECK(a && t.bridge.close_view(*a).ok());
        auto b = t.bridge.open_view(spec(20, 20, 64, 48));
        CHECK(b && t.ready_and_ready_views({*b}));
        CHECK(b && t.bridge.close_view(*b).ok());
        t.run_until([] { return false; }, 400);
        CHECK(t.bridge.host_ready());
        CHECK(t.bridge.views().empty());
        CHECK(t.bridge.stats().protocol_errors == 0);
    }
    // Render and input threads running while the presentation thread opens, closes and stops.
    {
        Harness t(gpu, config());
        std::atomic<bool> run{true};
        std::thread render([&] {
            while (run) {
                t.gpu.frame(t.bridge);
                Sleep(1);
            }
        });
        std::thread in([&] {
            int k = 0;
            while (run) {
                t.bridge.route_input(input(MSIX_RT_INPUT_MOUSE_MOVE, k % 300, k % 170));
                t.bridge.route_input(input(k % 2 ? MSIX_RT_INPUT_MOUSE_DOWN : MSIX_RT_INPUT_MOUSE_UP, 30, 30));
                ++k;
                Sleep(1);
            }
        });
        for (int round = 0; round < 3; ++round) {
            CHECK(t.start().ok());
            std::vector<ViewId> ids;
            const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(700);
            int n = 0;
            while (std::chrono::steady_clock::now() < end) {
                t.bridge.pump(t.events);
                if (n++ % 10 == 0) {
                    if (auto v = t.bridge.open_view(spec(n % 200, 10, 40 + n % 30, 30)))
                        ids.push_back(*v);
                    if (ids.size() > 3) {
                        (void)t.bridge.close_view(ids.front());
                        ids.erase(ids.begin());
                    }
                }
                Sleep(3);
            }
            t.bridge.stop();
        }
        run = false;
        render.join();
        in.join();
        CHECK(t.bridge.stats().protocol_errors == 0);
    }
}

// C005 regression: two SynthApp clients started together granted their containers on the same UI host
// folder at once, and one grant was lost (the DACL is read, extended and written back), so that client's
// UI host could not load. Every concurrent grant must persist.
void test_concurrent_grants() {
    const auto dir = std::filesystem::temp_directory_path() / (L"msix-grant-race-" + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::create_directories(dir / L"sub");
    for (int i = 0; i < 20; ++i) { // files to propagate the entries to, which widens the race window
        FILE* f = nullptr;
        if (_wfopen_s(&f, (dir / L"sub" / (std::to_wstring(i) + L".bin")).c_str(), L"wb") == 0 && f)
            std::fclose(f);
    }
    constexpr int n = 6;
    std::vector<std::wstring> names;
    for (int i = 0; i < n; ++i)
        names.push_back(L"msix.ui.granttest." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(i));
    std::atomic<int> go{0}, ok{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < n; ++i)
        threads.emplace_back([&, i] {
            go.fetch_add(1);
            while (go.load() < n)
                std::this_thread::yield();
            ok += grant_appcontainer_read_execute(dir, names[i]).ok();
        });
    for (auto& t : threads)
        t.join();
    CHECK(ok.load() == n);
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    std::wstring sddl;
    if (GetNamedSecurityInfoW(dir.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &sd) ==
        ERROR_SUCCESS) {
        LPWSTR s = nullptr;
        if (ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &s, nullptr)) {
            sddl = s;
            LocalFree(s);
        }
        LocalFree(sd);
    }
    int present = 0;
    for (auto& name : names) {
        auto sid = appcontainer_sid(name, name);
        present += sid && sddl.find(*sid) != std::wstring::npos;
        (void)delete_appcontainer(name);
    }
    if (present != n)
        std::printf("  concurrent grants: %d of %d containers in the folder's DACL\n", present, n);
    CHECK(present == n);
    // A repeated grant is a no-op that still succeeds.
    CHECK(grant_appcontainer_read_execute(dir, names[0]).ok());
    (void)delete_appcontainer(names[0]);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void test_shutdown(Gpu& gpu) {
    Harness t(gpu, config());
    CHECK(t.start().ok());
    CHECK(t.run_until([&] { return t.bridge.host_ready(); }));
    HANDLE p = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, t.bridge.host_pid());
    const auto before = std::chrono::steady_clock::now();
    t.bridge.stop();
    CHECK(std::chrono::steady_clock::now() - before < std::chrono::milliseconds(1500));
    CHECK(p && WaitForSingleObject(p, 2000) == WAIT_OBJECT_0);
    DWORD code = 99;
    if (p) {
        GetExitCodeProcess(p, &code);
        CloseHandle(p);
    }
    if (code != 0)
        std::printf("  peer exit code %lu\n", code);
    CHECK(code == 0); // exited on SHUTDOWN by itself: no malformed message from the game
}

// C012: a view drawn on a perspective quad (a phone screen held at an angle), checked against the simulated
// page's pattern: white 4x4 top-left texels, the left three quarters in the view's colour at alpha 128,
// a transparent bottom-right quarter. Nothing is drawn at the view's own bounds meanwhile.
void test_view_quad(Gpu& gpu) {
    // The mapping itself: a trapezoid, a round trip, the outside, degenerate and non-convex quads.
    Quad q;
    q.x = {170.f, 300.f, 170.f, 300.f};
    q.y = {30.f, 45.f, 160.f, 140.f};
    auto h = unit_to_quad(q);
    CHECK(h.has_value());
    double px = 0, py = 0;
    CHECK(h && h->apply(0.3, 0.6, px, py));
    auto back = quad_to_unit(q, px, py);
    CHECK(back && std::fabs((*back)[0] - 0.3) < 1e-6 && std::fabs((*back)[1] - 0.6) < 1e-6);
    CHECK(!quad_to_unit(q, 169, 100));    // left of the quad
    CHECK(!quad_to_unit(q, 300, 35));     // above its slanted top edge
    CHECK(projective_weights(q).has_value());
    Quad flat;
    flat.x = {0.f, 10.f, 20.f, 30.f};
    flat.y = {0.f, 0.f, 0.f, 0.f};
    CHECK(!unit_to_quad(flat) && !projective_weights(flat));
    Quad bow; // TL and TR swapped: a bow tie, not convex
    bow.x = {300.f, 170.f, 170.f, 300.f};
    bow.y = {30.f, 30.f, 160.f, 160.f};
    CHECK(!projective_weights(bow));
    auto sub = sub_quad(q, 0, 0, 1, 1);
    CHECK(sub && std::fabs(sub->x[3] - 300.f) < 0.01f && std::fabs(sub->y[3] - 140.f) < 0.01f);

    Harness t(gpu, config());
    CHECK(t.start().ok());
    auto v = t.bridge.open_view(spec(20, 20, 120, 80, 1));
    CHECK(static_cast<bool>(v));
    if (!v)
        return;
    CHECK(t.ready_and_ready_views({*v}));
    const auto info = t.info(*v);
    CHECK(t.bridge.set_view_quad(*v, q).ok());
    t.tick();
    auto at = [&](double u, double vv) {
        double x = 0, y = 0;
        (void)h->apply(u, vv, x, y);
        return gpu.pixel(static_cast<int>(x), static_cast<int>(y));
    };
    CHECK(at(0.25, 0.5) != 0); // drawn
    expect_over_bg(at(0.25, 0.5), info.ui_view, 128);       // left part: the view's colour
    expect_over_bg(at(0.6, 0.25), info.ui_view, 128);       // top right is still colour (only the BR quarter is clear)
    const std::uint32_t clear = at(0.85, 0.85);             // bottom-right quarter: transparent
    CHECK(close_to(clear, 16, kBg) && close_to(clear, 0, kBg));
    CHECK(at(0.005, 0.01) == 0xFFFFFFFFu);                  // the white top-left texels follow the quad's corner
    const std::uint32_t old = gpu.pixel(60, 40);            // the view's own bounds: nothing there now
    CHECK(close_to(old, 16, kBg) && close_to(old, 8, kBg));
    const std::uint32_t outside = gpu.pixel(296, 34);       // inside the bounding box, outside the slanted edge
    CHECK(close_to(outside, 16, kBg) && close_to(outside, 8, kBg));
    // Back to the bounds.
    CHECK(t.bridge.set_view_quad(*v, std::nullopt).ok());
    t.tick();
    expect_over_bg(gpu.pixel(60, 40), info.ui_view, 128);
    // Out-of-range corners are refused.
    Quad wild = q;
    wild.x[0] = 1e9f;
    CHECK(t.bridge.set_view_quad(*v, wild).errc() == Errc::invalid_argument);
}

// C012: stop_async returns at once and leaves the bridge idle, so a start follows immediately (a client
// that idle-stops a UI host must not stall its loop); the old host still exits, and a new one comes up.
void test_stop_async(Gpu& gpu) {
    Harness t(gpu, config());
    CHECK(t.start().ok());
    CHECK(t.run_until([&] { return t.bridge.host_ready(); }));
    HANDLE old = OpenProcess(SYNCHRONIZE, FALSE, t.bridge.host_pid());
    const auto before = std::chrono::steady_clock::now();
    t.bridge.stop_async();
    CHECK(std::chrono::steady_clock::now() - before < std::chrono::milliseconds(100));
    CHECK(!t.bridge.host_ready());
    CHECK(t.start().ok()); // not "already running"
    CHECK(t.run_until([&] { return t.bridge.host_ready(); }));
    CHECK(old && WaitForSingleObject(old, 5000) == WAIT_OBJECT_0);
    if (old)
        CloseHandle(old);
    // A blocking stop() afterwards also waits for an earlier stop_async teardown: when it returns, no UI
    // host of this bridge is left (a client exiting right after an idle stop leaves nothing behind).
    HANDLE second = OpenProcess(SYNCHRONIZE, FALSE, t.bridge.host_pid());
    t.bridge.stop_async();
    t.bridge.stop();
    CHECK(second && WaitForSingleObject(second, 500) == WAIT_OBJECT_0); // the job was killed by then
    if (second)
        CloseHandle(second);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    std::wstring filter;
    for (int i = 1; i < argc; ++i) {
        if (std::wstring(argv[i]) == L"--warp")
            g_warp = true;
        else
            filter = argv[i];
    }
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    g_container = L"msix.ui.bridgetest." + std::to_wstring(GetCurrentProcessId());
    auto staged = stage_for_appcontainer(std::filesystem::path(self).parent_path() / L"synthetic_ui_peer.exe", g_container);
    if (!staged) {
        std::printf("cannot stage the synthetic peer: %s\n", staged.status().message().c_str());
        return 2;
    }
    g_peer = *staged;
    Gpu gpu;
    if (!gpu.create()) {
        std::printf("no D3D11 device (%s)\n", g_warp ? "WARP" : "hardware");
        remove_staged(g_peer);
        (void)delete_appcontainer(g_container);
        return 2;
    }
    std::printf("synthetic UI peer (SIMULATED, not CEF), %s adapter, AppContainer\n", g_warp ? "WARP" : "hardware");

    struct T {
        const char* name;
        std::function<void()> fn;
    };
    const std::vector<T> tests = {
        {"codec", [] { test_codec(); }},
        {"handshake_and_isolation", [&] { test_handshake_and_isolation(gpu); }},
        {"auth_and_versions", [&] { test_auth_and_versions(gpu); }},
        {"malformed", [&] { test_malformed(gpu); }},
        {"frames_and_composition", [&] { test_frames_and_composition(gpu); }},
        {"resize_and_surface", [&] { test_resize_and_surface(gpu); }},
        {"view_limits_and_failure", [&] { test_view_limits_and_failure(gpu); }},
        {"input_focus_cursor", [&] { test_input_focus_cursor(gpu); }},
        {"focus_requests_are_not_granted", [&] { test_focus_requests_are_not_granted(gpu); }},
        {"bridge_messages", [&] { test_bridge_messages(gpu); }},
        {"flood_and_utf8", [&] { test_flood_and_utf8(gpu); }},
        {"backpressure", [&] { test_backpressure(gpu); }},
        {"stale_and_hold", [&] { test_stale_and_hold(gpu); }},
        {"unauthorised_handles", [&] { test_unauthorised_handles(gpu); }},
        {"crash_recovery", [&] { test_crash_recovery(gpu); }},
        {"hang_and_stall", [&] { test_hang_and_stall(gpu); }},
        {"audit_regressions", [&] { test_audit_regressions(gpu); }},
        {"device_reset", [&] { test_device_reset(gpu); }},
        {"adapter_change", [&] { test_adapter_change(gpu); }},
        {"content_root", [&] { test_content_root(gpu); }},
        {"lifecycle", [&] { test_lifecycle(gpu); }},
        {"shutdown", [&] { test_shutdown(gpu); }},
        {"stop_async", [&] { test_stop_async(gpu); }},
        {"view_quad", [&] { test_view_quad(gpu); }},
        {"concurrent_grants", [] { test_concurrent_grants(); }},
        {"note", [&] { test_note(gpu); }},
        {"give_up_closes_views", [&] { test_give_up_closes_views(gpu); }},
        {"no_gpu_frames", [&] { test_no_gpu_frames(gpu); }}, // last: this process paints without a GPU afterwards
    };
    int failed_tests = 0;
    for (auto& t : tests) {
        std::string n(t.name);
        if (!filter.empty() && std::wstring(n.begin(), n.end()).find(filter) == std::wstring::npos)
            continue;
        const int before = g_failures;
        const auto t0 = std::chrono::steady_clock::now();
        t.fn();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
        std::printf("%s %s (%lld ms)\n", g_failures == before ? "PASS" : "FAIL", t.name,
                    static_cast<long long>(ms.count()));
        failed_tests += g_failures != before;
    }
    remove_staged(g_peer);
    (void)delete_appcontainer(g_container);
    std::printf("%d checks, %d failed, %d test(s) failed\n", g_checks, g_failures, failed_tests);
    return g_failures == 0 ? 0 : 1;
}
