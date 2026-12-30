// C010 overlay tests: the UI overlay window (ui_bridge/overlay.hpp) over a game window, and the host
// input link (ui_bridge/host_input_link.hpp). The "game window" is a plain fixture window this test
// creates (solid green). Needs an interactive desktop with DWM (screen read-back checks what the user
// sees); the windows appear briefly, top-most, at the top-left of the primary monitor.
//
//   msix_rt_overlay_tests [filter]
//   msix_rt_overlay_tests --private-desktop [filter]   only the window logic, on a desktop of its own that nobody sees
#include "msix/runtime/ui_bridge/host_input_link.hpp"
#include "msix/runtime/ui_bridge/overlay.hpp"
#include "msix/runtime/msix_ui_ipc.h"

#include <d3d11_1.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "gdi32.lib")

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

// ---- the fixture "game" window --------------------------------------------------------------------
LRESULT CALLBACK target_proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps);
        HBRUSH b = CreateSolidBrush(RGB(0, 255, 0));
        FillRect(dc, &ps.rcPaint, b);
        DeleteObject(b);
        EndPaint(w, &ps);
        return 0;
    }
    if (m == WM_ERASEBKGND)
        return 1;
    return DefWindowProcW(w, m, wp, lp);
}

HWND make_target(int x = 60, int y = 60, int cw = 480, int ch = 270) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = target_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"MSixOverlayTestGame";
        RegisterClassExW(&wc);
        registered = true;
    }
    RECT r{0, 0, cw, ch};
    AdjustWindowRectEx(&r, WS_POPUP, FALSE, WS_EX_TOPMOST);
    HWND w = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"MSixOverlayTestGame", L"overlay test game", WS_POPUP,
                             x, y, r.right - r.left, r.bottom - r.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    ShowWindow(w, SW_SHOWNOACTIVATE);
    UpdateWindow(w);
    return w;
}

void pump_thread() {
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

bool run_until(Overlay& o, const std::function<bool()>& done, int ms = 3000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        pump_thread();
        o.pump();
        if (done())
            return true;
        Sleep(5);
    }
    return done();
}

void settle(Overlay& o, int frames = 6) {
    for (int i = 0; i < frames; ++i) {
        pump_thread();
        o.pump();
        DwmFlush();
    }
}

// What the user sees at a screen point (the DWM-composed desktop).
COLORREF screen_at(int x, int y) {
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, 1, 1);
    HGDIOBJ old = SelectObject(mem, bmp);
    BitBlt(mem, 0, 0, 1, 1, screen, x, y, SRCCOPY | CAPTUREBLT);
    const COLORREF c = GetPixel(mem, 0, 0);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    return c;
}
bool near_rgb(COLORREF c, int r, int g, int b, int tol = 12) {
    return std::abs(GetRValue(c) - r) <= tol && std::abs(GetGValue(c) - g) <= tol && std::abs(GetBValue(c) - b) <= tol;
}
POINT client_origin(HWND w) {
    POINT p{0, 0};
    ClientToScreen(w, &p);
    return p;
}

// ---- a recording handler ---------------------------------------------------------------------------
struct Recorder final : OverlayHandler {
    ID3D11Device* device = nullptr;
    int devices = 0, losses = 0, resizes = 0, frames = 0, cursor_queries = 0;
    std::uint32_t cursor = MSIX_UI_IPC_CURSOR_POINTER;
    std::vector<msix_rt_input_event> events;
    std::vector<std::string> texts;
    struct Box {
        D3D11_RECT rect;
        float rgba[4]; // premultiplied
    };
    std::vector<Box> boxes;

    void on_overlay_device(ID3D11Device* d) override {
        device = d;
        (d ? devices : losses) += 1;
    }
    void on_overlay_render(ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv, std::uint32_t, std::uint32_t) override {
        ++frames;
        ComPtr<ID3D11DeviceContext1> c1;
        if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&c1))))
            return;
        for (auto& b : boxes)
            c1->ClearView(rtv, b.rgba, &b.rect, 1);
    }
    bool on_overlay_input(const msix_rt_input_event& e) override {
        events.push_back(e);
        if (e.kind == MSIX_RT_INPUT_TEXT)
            texts.emplace_back(static_cast<const char*>(e.text.data), e.text.size);
        else
            events.back().text = {};
        return true;
    }
    void on_overlay_resized(std::uint32_t, std::uint32_t) override { ++resizes; }
    bool needs_frame = true;
    float scale = 0;
    int scale_calls = 0;
    bool overlay_needs_frame() override { return needs_frame; }
    void on_overlay_scale(float s) override {
        scale = s;
        ++scale_calls;
    }
    std::uint32_t overlay_cursor() override {
        ++cursor_queries;
        return cursor;
    }
    const msix_rt_input_event* last(std::uint32_t kind) const {
        for (auto it = events.rbegin(); it != events.rend(); ++it)
            if (it->kind == kind)
                return &*it;
        return nullptr;
    }
};

OverlayConfig config_for(HWND target) {
    OverlayConfig c;
    c.target = target;
    c.follow_foreground = false; // tests run in the background: never require the foreground
    return c;
}

// ---- tests -----------------------------------------------------------------------------------------
void test_host_link() {
    const DWORD pid = 0x7FFF0000u | (GetCurrentProcessId() & 0xFFFF); // a name no real host uses
    HostInputLink host, overlay;
    CHECK(host.open(pid, HostInputLink::Role::host));
    CHECK(overlay.open(pid, HostInputLink::Role::overlay));
    CHECK(overlay.host_attached());

    host.set_window(reinterpret_cast<HWND>(0x1234));
    host.set_world(7, true);
    std::uint64_t gen = 0;
    CHECK(overlay.world(&gen) == HostWorld::ready && gen == 7);
    CHECK(overlay.host_window() == reinterpret_cast<HWND>(0x1234));

    std::vector<HostKey> keys;
    std::uint64_t dropped = 99;
    host.post_key(VK_F2, true, false);
    host.post_key(VK_F2, true, true);
    host.post_key(VK_F2, false, false);
    overlay.read_keys(keys, &dropped);
    CHECK(keys.size() == 3 && dropped == 0);
    CHECK(keys.size() == 3 && keys[0].virtual_key == VK_F2 && keys[0].down && !keys[0].repeat && keys[1].repeat &&
          !keys[2].down && !keys[0].alternate);
    host.post_key(VK_F5, true, false, true);
    host.post_key('5', true, false, true);
    overlay.read_keys(keys, &dropped);
    CHECK(keys.size() == 1 && keys[0].virtual_key == VK_F5 && keys[0].alternate && keys[0].down && !keys[0].repeat);
    overlay.read_keys(keys, &dropped);
    CHECK(keys.empty());

    // Privacy: only the UI's hotkeys cross the link, never typing or movement keys.
    for (std::uint32_t vk : {static_cast<std::uint32_t>('W'), static_cast<std::uint32_t>('A'), 0x0Du, 0x20u, 0x70u /*F1*/})
        host.post_key(vk, true, false);
    overlay.read_keys(keys, &dropped);
    CHECK(keys.empty() && dropped == 0);
    CHECK(is_ui_hotkey(VK_F2) && is_ui_hotkey(VK_F12) && is_ui_hotkey(VK_END) && is_ui_hotkey(VK_DELETE) && !is_ui_hotkey('W') && !is_ui_hotkey(VK_RETURN));

    for (std::uint32_t i = 0; i < kHostLinkKeys + 10; ++i) // overflow: the oldest 10 are lost and counted
        host.post_key(VK_F2 + (i % 11), true, false);
    overlay.read_keys(keys, &dropped);
    CHECK(keys.size() == kHostLinkKeys && dropped == 10);
    CHECK(!keys.empty() && keys.front().virtual_key == VK_F2 + (10 % 11));

    // Block requests: honoured only while the overlay's heartbeat is fresh.
    overlay.request_block(kHostBlockKeyboard | kHostBlockPadNavigation);
    CHECK(host.host_block_flags() == (kHostBlockKeyboard | kHostBlockPadNavigation));
    CHECK(host.host_block_flags(GetTickCount64() + kHostLinkHeartbeatMs + 100) == 0);
    CHECK(host.overlay_process() == GetCurrentProcessId());
    overlay.close(); // an overlay that goes away releases the game
    CHECK(host.host_block_flags() == 0);

    host.set_world(8, false);
    HostInputLink late; // an overlay that attaches later sees only new keys
    host.post_key(VK_F3, true, false);
    CHECK(late.open(pid, HostInputLink::Role::overlay));
    late.read_keys(keys);
    CHECK(keys.empty());
    CHECK(late.world(&gen) == HostWorld::lost && gen == 8);
    host.close();
    CHECK(!late.host_attached() && late.world() == HostWorld::lost);
}

void test_follow_and_visibility() {
    HWND game = make_target(60, 60, 480, 270);
    Recorder rec;
    Overlay o(config_for(game), rec);
    CHECK(o.create().ok());
    CHECK(rec.devices == 1 && rec.device != nullptr);
    CHECK(run_until(o, [&] { return o.state() == OverlayState::shown; }));
    auto placed = [&] {
        RECT r{};
        GetWindowRect(o.window(), &r);
        const POINT p = client_origin(game);
        RECT cr{};
        GetClientRect(game, &cr);
        return r.left == p.x && r.top == p.y && r.right - r.left == cr.right && r.bottom - r.top == cr.bottom;
    };
    CHECK(placed() && o.width() == 480 && o.height() == 270);
    CHECK((GetWindowLongPtrW(o.window(), GWL_EXSTYLE) & WS_EX_TOPMOST) != 0);

    SetWindowPos(game, nullptr, 140, 90, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE); // moved
    CHECK(run_until(o, placed));
    SetWindowPos(game, nullptr, 0, 0, 640, 360, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE); // resized
    CHECK(run_until(o, [&] { return placed() && o.width() == 640 && o.height() == 360; }));
    CHECK(rec.resizes >= 1);

    ShowWindow(game, SW_MINIMIZE); // minimised: the overlay hides
    CHECK(run_until(o, [&] { return o.state() == OverlayState::hidden && !IsWindowVisible(o.window()); }));
    ShowWindow(game, SW_SHOWNOACTIVATE);
    CHECK(run_until(o, [&] { return o.state() == OverlayState::shown && IsWindowVisible(o.window()) && placed(); }));
    const int frames_before = rec.frames;
    settle(o);
    CHECK(rec.frames > frames_before);

    o.destroy();
    CHECK(rec.losses == 1 && !IsWindow(o.window()));
    DestroyWindow(game);
}

void test_transparency_on_screen() {
    HWND game = make_target(60, 60, 400, 240);
    Recorder rec;
    rec.boxes.push_back({{20, 20, 120, 70}, {1, 0, 0, 1}});         // opaque red
    rec.boxes.push_back({{200, 20, 300, 70}, {0.5f, 0, 0, 0.5f}}); // half-transparent red (premultiplied)
    Overlay o(config_for(game), rec);
    CHECK(o.create().ok());
    CHECK(run_until(o, [&] { return o.state() == OverlayState::shown; }));
    settle(o, 12);
    Sleep(100);
    settle(o, 4);
    const POINT p = client_origin(game);
    const COLORREF opaque = screen_at(p.x + 60, p.y + 40), half = screen_at(p.x + 250, p.y + 40),
                   clear = screen_at(p.x + 60, p.y + 180);
    std::printf("  screen: opaque %06lx, half %06lx, clear %06lx\n", static_cast<unsigned long>(opaque),
                static_cast<unsigned long>(half), static_cast<unsigned long>(clear));
    CHECK(near_rgb(opaque, 255, 0, 0));     // the overlay's pixels
    CHECK(near_rgb(half, 128, 128, 0, 20)); // blended over the game's green
    CHECK(near_rgb(clear, 0, 255, 0));      // the game shows through everywhere else
    o.destroy();
    DestroyWindow(game);
}

void test_click_through_and_activation() {
    HWND game = make_target(60, 60, 400, 240);
    Recorder rec;
    Overlay o(config_for(game), rec);
    CHECK(o.create().ok());
    CHECK(run_until(o, [&] { return o.state() == OverlayState::shown; }));
    settle(o);
    const POINT p = client_origin(game);
    const POINT centre{p.x + 200, p.y + 120};
    auto ex = [&] { return GetWindowLongPtrW(o.window(), GWL_EXSTYLE); };

    CHECK(o.input() == OverlayInput::none);
    CHECK((ex() & WS_EX_TRANSPARENT) && (ex() & WS_EX_NOACTIVATE));
    CHECK(WindowFromPoint(centre) == game); // the game gets the clicks

    o.set_input(OverlayInput::mouse);
    settle(o, 2);
    CHECK(!(ex() & WS_EX_TRANSPARENT) && (ex() & WS_EX_NOACTIVATE));
    CHECK(WindowFromPoint(centre) == o.window()); // the UI gets the pointer
    CHECK(SendMessageW(o.window(), WM_MOUSEACTIVATE, reinterpret_cast<WPARAM>(game), MAKELPARAM(HTCLIENT, WM_LBUTTONDOWN)) ==
          MA_NOACTIVATE); // ...but not the keyboard

    o.set_input(OverlayInput::keyboard_mouse);
    settle(o, 2);
    CHECK(!(ex() & (WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)));
    CHECK(SendMessageW(o.window(), WM_MOUSEACTIVATE, reinterpret_cast<WPARAM>(game), MAKELPARAM(HTCLIENT, WM_LBUTTONDOWN)) ==
          MA_ACTIVATE);
    // Foreground is granted only to the process the user is interacting with: in a background test run
    // it is refused and counted (a click on the overlay then activates it).
    CHECK(o.has_keyboard() || o.stats().foreground_refused >= 1);

    o.set_input(OverlayInput::none);
    settle(o, 2);
    CHECK((ex() & WS_EX_TRANSPARENT) && WindowFromPoint(centre) == game);

    // Closing requests never end the overlay; only destroy() does.
    SendMessageW(o.window(), WM_SYSCOMMAND, SC_CLOSE, 0);
    SendMessageW(o.window(), WM_CLOSE, 0, 0);
    CHECK(IsWindow(o.window()));
    o.destroy();
    DestroyWindow(game);
}

void test_input_translation_and_cursor() {
    HWND game = make_target(60, 60, 400, 240);
    Recorder rec;
    Overlay o(config_for(game), rec);
    CHECK(o.create().ok());
    CHECK(run_until(o, [&] { return o.state() == OverlayState::shown; }));
    o.set_input(OverlayInput::keyboard_mouse);
    HWND w = o.window();
    const POINT p = client_origin(game);

    PostMessageW(w, WM_MOUSEMOVE, 0, MAKELPARAM(30, 40));
    PostMessageW(w, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(31, 41));
    PostMessageW(w, WM_LBUTTONUP, 0, MAKELPARAM(31, 41));
    PostMessageW(w, WM_RBUTTONDOWN, MK_RBUTTON, MAKELPARAM(5, 6));
    PostMessageW(w, WM_RBUTTONUP, 0, MAKELPARAM(5, 6));
    PostMessageW(w, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(-WHEEL_DELTA)), MAKELPARAM(p.x + 50, p.y + 60));
    PostMessageW(w, WM_KEYDOWN, VK_F2, 0x003C0001);              // scan 0x3C
    PostMessageW(w, WM_KEYDOWN, VK_F2, 0x403C0001);              // auto-repeat
    PostMessageW(w, WM_KEYUP, VK_F2, static_cast<LPARAM>(0xC03C0001));
    PostMessageW(w, WM_CHAR, L'a', 0);
    PostMessageW(w, WM_CHAR, 0x00E9, 0);  // é
    PostMessageW(w, WM_CHAR, 0xD83D, 0);  // 😀, as a surrogate pair
    PostMessageW(w, WM_CHAR, 0xDE00, 0);
    PostMessageW(w, WM_CHAR, 0x0008, 0);  // backspace: a key event, never text
    PostMessageW(w, WM_CHAR, L'\r', 0);
    settle(o, 3);

    // Moves that did not come from the pointer (the real pointer is elsewhere) never produce a leave.
    POINT real{};
    GetCursorPos(&real);
    if (WindowFromPoint(real) != w)
        CHECK(rec.last(MSIX_RT_INPUT_MOUSE_LEAVE) == nullptr);
    const auto* mv = rec.last(MSIX_RT_INPUT_MOUSE_MOVE);
    CHECK(mv && mv->x == 30 && mv->y == 40 && mv->struct_size == sizeof(msix_rt_input_event) && mv->time_us != 0);
    int downs = 0, ups = 0;
    for (auto& e : rec.events) {
        downs += e.kind == MSIX_RT_INPUT_MOUSE_DOWN;
        ups += e.kind == MSIX_RT_INPUT_MOUSE_UP;
    }
    CHECK(downs == 2 && ups == 2);
    const msix_rt_input_event* ld = nullptr;
    for (auto& e : rec.events)
        if (e.kind == MSIX_RT_INPUT_MOUSE_DOWN && !ld)
            ld = &e;
    CHECK(ld && ld->button == MSIX_RT_BUTTON_LEFT && ld->x == 31 && ld->y == 41 && (ld->modifiers & MSIX_RT_MOD_LEFT_BUTTON));
    const auto* rd = rec.last(MSIX_RT_INPUT_MOUSE_DOWN);
    CHECK(rd && rd->button == MSIX_RT_BUTTON_RIGHT);
    const auto* wh = rec.last(MSIX_RT_INPUT_MOUSE_WHEEL);
    CHECK(wh && wh->wheel_delta == -WHEEL_DELTA && wh->x == 50 && wh->y == 60); // screen -> surface pixels
    int key_downs = 0, repeats = 0;
    for (auto& e : rec.events)
        if (e.kind == MSIX_RT_INPUT_KEY_DOWN) {
            ++key_downs;
            repeats += (e.flags & MSIX_RT_INPUT_FLAG_REPEAT) != 0;
            CHECK(e.virtual_key == VK_F2 && e.scan_code == 0x3C);
        }
    CHECK(key_downs == 2 && repeats == 1);
    const auto* ku = rec.last(MSIX_RT_INPUT_KEY_UP);
    CHECK(ku && ku->virtual_key == VK_F2);
    CHECK(rec.texts.size() == 4);
    if (rec.texts.size() == 4) {
        CHECK(rec.texts[0] == "a");
        CHECK(rec.texts[1] == "\xC3\xA9");
        CHECK(rec.texts[2] == "\xF0\x9F\x98\x80");
        CHECK(rec.texts[3] == "\r");
    }

    // Cursor: the handler's shape is asked for over the client area.
    const int asked = rec.cursor_queries;
    rec.cursor = MSIX_UI_IPC_CURSOR_HAND;
    CHECK(SendMessageW(w, WM_SETCURSOR, reinterpret_cast<WPARAM>(w), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE)) == TRUE);
    CHECK(rec.cursor_queries == asked + 1);
    CHECK(GetCursor() == LoadCursorW(nullptr, IDC_HAND));
    rec.cursor = MSIX_UI_IPC_CURSOR_NONE;
    SendMessageW(w, WM_SETCURSOR, reinterpret_cast<WPARAM>(w), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
    CHECK(GetCursor() == nullptr);
    o.destroy();
    DestroyWindow(game);
}

void test_device_loss() {
    HWND game = make_target(60, 60, 320, 200);
    Recorder rec;
    Overlay o(config_for(game), rec);
    CHECK(o.create().ok());
    CHECK(run_until(o, [&] { return o.state() == OverlayState::shown; }));
    settle(o);
    const LUID before = o.adapter();
    o.simulate_device_loss(); // noticed at the next frame's Present, as a real loss
    CHECK(run_until(o, [&] { return rec.losses == 1; }, 2000));
    CHECK(rec.losses == 1 && rec.devices == 2 && rec.device != nullptr);
    CHECK(o.stats().device_losses == 1);
    const int frames = rec.frames;
    settle(o, 4);
    CHECK(rec.frames > frames); // rendering continues on the new device
    CHECK(o.adapter().LowPart == before.LowPart && o.adapter().HighPart == before.HighPart);
    o.destroy();
    DestroyWindow(game);
}

// The second way (overlay_present.hpp): the same picture and input without a swap chain, and back again.
void test_layered_way() {
    HWND game = make_target(60, 60, 400, 240);
    Recorder rec;
    rec.boxes.push_back({{20, 20, 120, 70}, {1, 0, 0, 1}});
    rec.boxes.push_back({{140, 20, 240, 70}, {0, 0, 0.5f, 0.5f}});
    Overlay o(config_for(game), rec);
    CHECK(o.create().ok() && !o.layered());
    CHECK(run_until(o, [&] { return o.state() == OverlayState::shown; }));
    settle(o);
    const POINT at = client_origin(game);
    const auto shows = [&] {
        return near_rgb(screen_at(at.x + 60, at.y + 40), 255, 0, 0) && near_rgb(screen_at(at.x + 180, at.y + 40), 0, 127, 127) &&
               near_rgb(screen_at(at.x + 300, at.y + 150), 0, 255, 0);
    };
    CHECK(shows());
    const HWND before = o.window();
    CHECK(o.use_layered(true).ok() && o.layered() && o.window() != before && !IsWindow(before));
    CHECK(rec.losses == 1 && rec.devices == 2);
    CHECK(run_until(o, [&] { return shows(); }, 3000));
    std::printf("  %s\n", o.describe().c_str());
    // Click-through without a page; with one the empty parts take the mouse as well.
    CHECK(WindowFromPoint({at.x + 300, at.y + 150}) == game);
    o.set_input(OverlayInput::mouse);
    CHECK(run_until(o, [&] { return WindowFromPoint({at.x + 300, at.y + 150}) == o.window(); }, 3000));
    CHECK(o.use_layered(false).ok() && !o.layered());
    CHECK(run_until(o, [&] { return shows(); }, 3000));
    std::printf("  %s\n  %s\n", o.describe().c_str(), o.display().c_str());
    o.destroy();
    DestroyWindow(game);
}

void test_redraw_scale_and_focus() {
    HWND game = make_target(60, 60, 320, 200);
    Recorder rec;
    Overlay o(config_for(game), rec);
    CHECK(o.create().ok());
    CHECK(run_until(o, [&] { return o.state() == OverlayState::shown; }));
    settle(o, 4);
    // The display scale is reported once, and matches the game window's DPI.
    CHECK(rec.scale_calls == 1 && rec.scale > 0 && o.scale() == rec.scale);
    CHECK(rec.scale == static_cast<float>(GetDpiForWindow(game)) / 96.f);
    // Nothing changed: no drawing and no Present (DWM keeps the last frame).
    rec.needs_frame = false;
    const int frames = rec.frames;
    const auto skipped = o.stats().frames_skipped;
    settle(o, 8);
    CHECK(rec.frames == frames && o.stats().frames_skipped > skipped);
    // A resize always draws, even when the handler reports no change.
    SetWindowPos(game, nullptr, 0, 0, 360, 220, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    CHECK(run_until(o, [&] { return rec.frames > frames; }));
    const int after_resize = rec.frames;
    settle(o, 4);
    CHECK(rec.frames == after_resize);
    rec.needs_frame = true; // changed content draws again
    CHECK(run_until(o, [&] { return rec.frames > after_resize; }));
    // A small window does not cover its monitor; focus return is harmless when the overlay is not in front.
    CHECK(!o.target_covers_monitor());
    o.return_focus();
    CHECK(GetForegroundWindow() != o.window() || o.has_keyboard());
    o.destroy();
    DestroyWindow(game);
}

// ---- window logic (also with --private-desktop) ----------------------------------------------------
bool in_front_of(HWND a, HWND b) {
    for (HWND w = GetWindow(b, GW_HWNDPREV); w; w = GetWindow(w, GW_HWNDPREV))
        if (w == a)
            return true;
    return false;
}

// A top-most game window that is activated goes in front of the overlay; the overlay comes back.
void test_stays_in_front() {
    HWND game = make_target();
    Recorder rec;
    OverlayConfig c;
    c.target = game;
    c.follow_foreground = false;
    Overlay o(c, rec);
    CHECK(o.create().ok());
    CHECK(run_until(o, [&] { return o.state() == OverlayState::shown && in_front_of(o.window(), game); }));
    SetWindowPos(game, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    CHECK(in_front_of(game, o.window()));
    CHECK(run_until(o, [&] { return in_front_of(o.window(), game); }, 1500));
    CHECK(o.stats().raised == 1);
    CHECK(o.describe().find("came in front 1 times") != std::string::npos);
    o.destroy();
    DestroyWindow(game);
}

// A game that puts itself on top again and again is answered at once, not four times a second (pages flashed).
void test_answers_a_contest() {
    HWND game = make_target();
    Recorder rec;
    OverlayConfig c;
    c.target = game;
    c.follow_foreground = false;
    Overlay o(c, rec);
    CHECK(o.create().ok());
    CHECK(run_until(o, [&] { return o.state() == OverlayState::shown && in_front_of(o.window(), game); }));
    const auto raise = [&] { SetWindowPos(game, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); };
    raise();
    CHECK(run_until(o, [&] { return in_front_of(o.window(), game); }, 1500));
    const ULONGLONG start = GetTickCount64();
    for (int i = 0; i < 5; ++i) {
        raise();
        CHECK(run_until(o, [&] { return in_front_of(o.window(), game); }, 1000));
    }
    CHECK(GetTickCount64() - start < 1000); // five waits of up to 250 ms before
    CHECK(o.stats().raised == 6);
    o.destroy();
    DestroyWindow(game);
}

// Something else minimises or hides the overlay (Win+D, a window manager): it comes back over the game.
void test_restores_itself() {
    HWND game = make_target();
    Recorder rec;
    OverlayConfig c;
    c.target = game;
    c.follow_foreground = false;
    Overlay o(c, rec);
    CHECK(o.create().ok());
    CHECK(run_until(o, [&] { return o.state() == OverlayState::shown; }));
    RECT before{}, after{};
    GetWindowRect(o.window(), &before);
    for (const int how : {SW_MINIMIZE, SW_HIDE}) {
        ShowWindow(o.window(), how);
        CHECK(IsIconic(o.window()) || !IsWindowVisible(o.window()));
        CHECK(run_until(o, [&] { return !IsIconic(o.window()) && IsWindowVisible(o.window()); }, 1500));
        GetWindowRect(o.window(), &after);
        CHECK(EqualRect(&before, &after));
        CHECK(in_front_of(o.window(), game));
    }
    CHECK(o.stats().restored == 2);
    CHECK(o.describe().find("by something else 2 times") != std::string::npos);
    o.destroy();
    DestroyWindow(game);
}

// The first window of the game is hidden, not destroyed, when the real one opens.
void test_hidden_window_replaced() {
    HWND splash = make_target(60, 60, 640, 360);
    Recorder rec;
    OverlayConfig c;
    c.target_pid = GetCurrentProcessId();
    c.follow_foreground = false;
    Overlay o(c, rec);
    CHECK(o.create().ok());
    CHECK(o.target() == splash);
    HWND game = make_target(80, 80, 480, 270);
    CHECK(run_until(o, [&] { return o.state() == OverlayState::shown; }) && o.target() == splash);
    ShowWindow(splash, SW_HIDE);
    CHECK(run_until(o, [&] { return o.state() == OverlayState::shown && o.target() == game; }, 1500));
    CHECK(o.width() == 480);
    o.destroy();
    DestroyWindow(splash);
    DestroyWindow(game);
}

// Overlays of other tools inside the game are never taken for the game, however large.
void test_other_overlays_ignored() {
    HWND game = make_target();
    HWND through = make_target(0, 0, 900, 700), passive = make_target(0, 0, 900, 700);
    SetWindowLongPtrW(through, GWL_EXSTYLE, GetWindowLongPtrW(through, GWL_EXSTYLE) | WS_EX_LAYERED | WS_EX_TRANSPARENT);
    CHECK(main_window_of(GetCurrentProcessId()) == passive); // a plain larger window is taken, as before
    SetWindowLongPtrW(passive, GWL_EXSTYLE, GetWindowLongPtrW(passive, GWL_EXSTYLE) | WS_EX_NOACTIVATE);
    CHECK(main_window_of(GetCurrentProcessId()) == game);
    DestroyWindow(passive);
    DestroyWindow(through);
    DestroyWindow(game);
}

void test_target_replaced_and_gone() {
    // By process: the overlay finds the process's main window, follows a replacement window (as after a
    // reload or display-mode change), and reports target_gone when none appears in time.
    HWND first = make_target(60, 60, 320, 200);
    Recorder rec;
    OverlayConfig c;
    c.target_pid = GetCurrentProcessId();
    c.follow_foreground = false;
    c.refind_ms = 600;
    Overlay o(c, rec);
    CHECK(o.create().ok());
    CHECK(o.target() == first);
    CHECK(run_until(o, [&] { return o.state() == OverlayState::shown; }));

    DestroyWindow(first);
    CHECK(run_until(o, [&] { return o.state() == OverlayState::searching; }, 1000));
    HWND second = make_target(100, 80, 360, 220);
    CHECK(run_until(o, [&] { return o.state() == OverlayState::shown && o.target() == second; }));
    CHECK(o.stats().target_changes >= 1 && o.width() == 360 && o.height() == 220);

    DestroyWindow(second);
    CHECK(run_until(o, [&] { return o.state() == OverlayState::target_gone; }, 3000));
    CHECK(!IsWindowVisible(o.window()));
    o.destroy();
}

} // namespace

int main(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    const bool hidden = argc > 1 && std::string(argv[1]) == "--private-desktop";
    const std::string filter = argc > (hidden ? 2 : 1) ? argv[hidden ? 2 : 1] : hidden ? "logic_" : "";
    if (hidden) {
        const HDESK desk = CreateDesktopW(L"msix-overlay-tests", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        if (!desk || !SetThreadDesktop(desk)) {
            std::printf("no private desktop: %lu\n", GetLastError());
            return 2;
        }
    }
    BOOL composed = FALSE;
    if (FAILED(DwmIsCompositionEnabled(&composed)) || !composed) {
        std::printf("no desktop composition: the overlay needs DWM\n");
        return 2;
    }
    struct T {
        const char* name;
        void (*fn)();
    };
    const T tests[] = {
        {"host_link", test_host_link},
        {"follow_and_visibility", test_follow_and_visibility},
        {"transparency_on_screen", test_transparency_on_screen},
        {"click_through_and_activation", test_click_through_and_activation},
        {"input_translation_and_cursor", test_input_translation_and_cursor},
        {"device_loss", test_device_loss},
        {"layered_way", test_layered_way},
        {"redraw_scale_and_focus", test_redraw_scale_and_focus},
        {"target_replaced_and_gone", test_target_replaced_and_gone},
        {"logic_stays_in_front", test_stays_in_front},
        {"logic_answers_a_contest", test_answers_a_contest},
        {"logic_restores_itself", test_restores_itself},
        {"logic_hidden_window_replaced", test_hidden_window_replaced},
        {"logic_other_overlays_ignored", test_other_overlays_ignored},
    };
    int failed = 0;
    for (auto& t : tests) {
        if (!filter.empty() && std::string(t.name).find(filter) == std::string::npos)
            continue;
        const int before = g_failures;
        const auto t0 = std::chrono::steady_clock::now();
        t.fn();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
        std::printf("%s %s (%lld ms)\n", g_failures == before ? "PASS" : "FAIL", t.name, static_cast<long long>(ms.count()));
        failed += g_failures != before;
    }
    std::printf("%d checks, %d failed, %d test(s) failed\n", g_checks, g_failures, failed);
    return g_failures == 0 ? 0 : 1;
}
