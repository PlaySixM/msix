// UI overlay window (C010). See overlay.hpp.
#include "msix/runtime/ui_bridge/overlay.hpp"

#include "msix/runtime/msix_ui_ipc.h"
#include "msix/runtime/ui_bridge/overlay_present.hpp"

#include <dcomp.h>
#include <dwmapi.h>
#include <dxgi1_6.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "dwmapi.lib")

namespace msix::rt::ui {

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kClassName[] = L"MSixUiOverlayWindow";

std::uint64_t now_us() {
    static const LONGLONG freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<std::uint64_t>(c.QuadPart / freq * 1000000 + (c.QuadPart % freq) * 1000000 / freq);
}

std::uint32_t modifiers(WPARAM mouse_keys = 0) {
    std::uint32_t m = 0;
    if (GetKeyState(VK_SHIFT) & 0x8000)
        m |= MSIX_RT_MOD_SHIFT;
    if (GetKeyState(VK_CONTROL) & 0x8000)
        m |= MSIX_RT_MOD_CTRL;
    if (GetKeyState(VK_MENU) & 0x8000)
        m |= MSIX_RT_MOD_ALT;
    if ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000)
        m |= MSIX_RT_MOD_META;
    if (mouse_keys & MK_LBUTTON)
        m |= MSIX_RT_MOD_LEFT_BUTTON;
    if (mouse_keys & MK_RBUTTON)
        m |= MSIX_RT_MOD_RIGHT_BUTTON;
    if (mouse_keys & MK_MBUTTON)
        m |= MSIX_RT_MOD_MIDDLE_BUTTON;
    return m;
}

LPCWSTR system_cursor(std::uint32_t c) {
    switch (c) {
    case MSIX_UI_IPC_CURSOR_CROSSHAIR: return IDC_CROSS;
    case MSIX_UI_IPC_CURSOR_HAND: return IDC_HAND;
    case MSIX_UI_IPC_CURSOR_IBEAM: return IDC_IBEAM;
    case MSIX_UI_IPC_CURSOR_WAIT: return IDC_WAIT;
    case MSIX_UI_IPC_CURSOR_HELP: return IDC_HELP;
    case MSIX_UI_IPC_CURSOR_RESIZE_EW: return IDC_SIZEWE;
    case MSIX_UI_IPC_CURSOR_RESIZE_NS: return IDC_SIZENS;
    case MSIX_UI_IPC_CURSOR_RESIZE_NESW: return IDC_SIZENESW;
    case MSIX_UI_IPC_CURSOR_RESIZE_NWSE: return IDC_SIZENWSE;
    case MSIX_UI_IPC_CURSOR_MOVE: return IDC_SIZEALL;
    case MSIX_UI_IPC_CURSOR_NOT_ALLOWED: return IDC_NO;
    case MSIX_UI_IPC_CURSOR_PROGRESS: return IDC_APPSTARTING;
    default: return IDC_ARROW; // POINTER, kGameCursor, unknown
    }
}

struct FindMain {
    DWORD pid;
    HWND best;
    long long area;
};

BOOL CALLBACK find_main(HWND w, LPARAM lp) {
    auto* f = reinterpret_cast<FindMain*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid != f->pid || !IsWindowVisible(w) || GetWindow(w, GW_OWNER) != nullptr)
        return TRUE;
    wchar_t cls[64]{};
    GetClassNameW(w, cls, 64);
    // Windows drawn over the game, never the game itself. ViceHook's is as large as the game window and in front of it: with
    // one of its notifications on screen it was taken as the game, and a page that took focus hid and showed the interface
    // about twice a second (PlaySixM/launcher#21).
    if (std::wstring(cls) == kClassName || std::wstring(cls) == L"ViceHookOverlay" || std::wstring(cls) == L"SixMPhonePanel")
        return TRUE;
    // The same for the overlays of other tools inside the game: a game never lets clicks through or refuses activation.
    if (GetWindowLongPtrW(w, GWL_EXSTYLE) & (WS_EX_TRANSPARENT | WS_EX_NOACTIVATE))
        return TRUE;
    RECT r{};
    GetWindowRect(w, &r);
    const long long area = static_cast<long long>(r.right - r.left) * (r.bottom - r.top);
    if (area > f->area) {
        f->area = area;
        f->best = w;
    }
    return TRUE;
}

std::string failed(const char* what, HRESULT hr) {
    char b[96];
    std::snprintf(b, sizeof b, "%s: 0x%08lX", what, static_cast<unsigned long>(hr));
    return b;
}

std::string utf8(const wchar_t* w) {
    char b[256]{};
    WideCharToMultiByte(CP_UTF8, 0, w, -1, b, sizeof b - 1, nullptr, nullptr);
    return b;
}

std::string card_of(IDXGIAdapter1* a) {
    DXGI_ADAPTER_DESC1 d{};
    a->GetDesc1(&d);
    LARGE_INTEGER v{};
    (void)a->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v);
    char ids[96];
    std::snprintf(ids, sizeof ids, " (%04X:%04X, driver %u.%u.%u.%u)", d.VendorId, d.DeviceId, HIWORD(v.HighPart),
                  LOWORD(v.HighPart), HIWORD(v.LowPart), LOWORD(v.LowPart));
    return utf8(d.Description) + ids;
}

bool process_exited(DWORD pid) {
    if (pid == 0)
        return true;
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!p)
        return GetLastError() == ERROR_INVALID_PARAMETER; // no such process
    const bool gone = WaitForSingleObject(p, 0) == WAIT_OBJECT_0;
    CloseHandle(p);
    return gone;
}

} // namespace

HWND main_window_of(DWORD pid) noexcept {
    FindMain f{pid, nullptr, 0};
    EnumWindows(find_main, reinterpret_cast<LPARAM>(&f));
    return f.best;
}

void layered_pixels(std::uint32_t* to, const void* from, std::size_t from_pitch, std::uint32_t width, std::uint32_t height,
                    bool solid) noexcept {
    for (std::uint32_t y = 0; y < height; ++y, to += width) {
        std::memcpy(to, static_cast<const std::uint8_t*>(from) + y * from_pitch, std::size_t{width} * 4);
        if (solid)
            for (std::uint32_t x = 0; x < width; ++x)
                if (!(to[x] >> 24))
                    to[x] = 0x01000000u;
    }
}

std::string describe_display(HMONITOR monitor, LUID ours) {
    ComPtr<IDXGIFactory1> f;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f))))
        return "no DXGI";
    std::string t = "monitor on no graphics card";
    int cards = 0;
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i, a.Reset()) {
        DXGI_ADAPTER_DESC1 ad{};
        a->GetDesc1(&ad);
        cards += !(ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
        ComPtr<IDXGIOutput> o;
        for (UINT j = 0; a->EnumOutputs(j, &o) != DXGI_ERROR_NOT_FOUND; ++j, o.Reset()) {
            DXGI_OUTPUT_DESC d{};
            if (FAILED(o->GetDesc(&d)) || d.Monitor != monitor)
                continue;
            const bool same = ad.AdapterLuid.LowPart == ours.LowPart && ad.AdapterLuid.HighPart == ours.HighPart;
            t = "monitor on " + (same ? std::string("the same card") : "another card, " + card_of(a.Get()));
            DEVMODEW m{};
            m.dmSize = sizeof m;
            if (EnumDisplaySettingsW(d.DeviceName, ENUM_CURRENT_SETTINGS, &m))
                t += ", " + std::to_string(m.dmPelsWidth) + "x" + std::to_string(m.dmPelsHeight) + " at " +
                     std::to_string(m.dmDisplayFrequency) + " Hz";
            ComPtr<IDXGIOutput6> o6;
            DXGI_OUTPUT_DESC1 d1{};
            if (SUCCEEDED(o.As(&o6)) && SUCCEEDED(o6->GetDesc1(&d1)))
                t += ", " + std::to_string(d1.BitsPerColor) + " bit, HDR " +
                     (d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ? "on" : "off");
            ComPtr<IDXGIOutput2> o2;
            if (SUCCEEDED(o.As(&o2)))
                t += o2->SupportsOverlays() ? ", overlay planes" : ", no overlay planes";
        }
    }
    DWORD mode = 0, size = sizeof mode;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\Dwm", L"OverlayTestMode", RRF_RT_REG_DWORD, nullptr, &mode,
                     &size) == ERROR_SUCCESS && mode == 5)
        t += " switched off";
    return t + ", " + std::to_string(cards) + (cards == 1 ? " graphics card" : " graphics cards");
}

struct Overlay::Impl {
    OverlayConfig cfg;
    OverlayHandler& handler;
    HWND wnd = nullptr, target = nullptr;
    DWORD target_pid = 0;
    OverlayInput mode = OverlayInput::none;
    OverlayState state = OverlayState::searching;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGISwapChain1> swap;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<IDCompositionDevice> dcomp;
    ComPtr<IDCompositionTarget> dtarget;
    ComPtr<IDCompositionVisual> visual;
    // The second way (overlay_present.hpp).
    bool layered = false;
    ComPtr<ID3D11Texture2D> canvas, readback;
    HDC paper = nullptr;
    HBITMAP bitmap = nullptr;
    std::uint32_t* pixels = nullptr;
    PresentRule rule;
    std::string why_layered;
    ULONGLONG next_device = 0, next_mode_check = 0;
    unsigned composed_as = 0; // DXGI_FRAME_PRESENTATION_MODEs seen, as bits
    LUID luid{};
    std::uint32_t w = 1, h = 1;
    float scale = 0.f;       // 0 until the first update_scale
    bool force_frame = true; // the next frame draws even if the handler reports no change
    RECT placed{};
    bool shown = false, tracking_mouse = false, lose_device = false;
    wchar_t high_surrogate = 0;
    ULONGLONG lost_since = 0, next_search = 0, next_order_check = 0, contested_until = 0, next_restore = 0;
    std::string adapter_name, last_error; // describe()
    int bad_presents = 0;                 // in a row
    std::uint64_t next_frame_us = 0;
    OverlayStats stats;

    Impl(OverlayConfig c, OverlayHandler& h_) : cfg(c), handler(h_) {}

    // ---- device ----------------------------------------------------------------------------------
    ComPtr<IDXGIAdapter1> adapter_for_target() {
        ComPtr<IDXGIFactory1> f;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f))))
            return nullptr;
        const HMONITOR mon = target ? MonitorFromWindow(target, MONITOR_DEFAULTTOPRIMARY)
                                    : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
        ComPtr<IDXGIAdapter1> first;
        ComPtr<IDXGIAdapter1> a;
        for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i, a.Reset()) {
            DXGI_ADAPTER_DESC1 ad{};
            if (layered) {
                if (SUCCEEDED(a->GetDesc1(&ad)) && (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
                    return a;
                continue;
            }
            if (!first)
                first = a;
            ComPtr<IDXGIOutput> o;
            for (UINT j = 0; a->EnumOutputs(j, &o) != DXGI_ERROR_NOT_FOUND; ++j, o.Reset()) {
                DXGI_OUTPUT_DESC d{};
                if (SUCCEEDED(o->GetDesc(&d)) && d.Monitor == mon)
                    return a;
            }
        }
        return first;
    }

    Status create_device() {
        auto adapter = adapter_for_target();
        if (!adapter)
            return Status(Errc::unsupported, "no DXGI adapter");
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        DXGI_ADAPTER_DESC1 ad{};
        adapter->GetDesc1(&ad);
        luid = ad.AdapterLuid;
        adapter_name = card_of(adapter.Get());
        HRESULT hr = S_OK;
        const auto fail = [&](const char* what) {
            last_error = failed(what, hr);
            release_device();
            static thread_local std::string where; // Status keeps the pointer
            where = last_error + " on " + adapter_name;
            return Status(Errc::unsupported, where.c_str());
        };
        if (FAILED(hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                          &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
            return fail("D3D11CreateDevice");
        bad_presents = 0;
        if (layered) {
            if (FAILED(hr = make_canvas()))
                return fail("layered window picture");
            force_frame = true;
            handler.on_overlay_device(dev.Get());
            return Status();
        }
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIFactory2> f2;
        if (FAILED(hr = dev.As(&dxgi)) || FAILED(hr = adapter->GetParent(IID_PPV_ARGS(&f2))))
            return fail("DXGI 1.2");
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = w;
        sd.Height = h;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.Scaling = DXGI_SCALING_STRETCH;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        sd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        if (FAILED(hr = f2->CreateSwapChainForComposition(dev.Get(), &sd, nullptr, &swap)))
            return fail("CreateSwapChainForComposition");
        if (FAILED(hr = DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&dcomp))) ||
            FAILED(hr = dcomp->CreateTargetForHwnd(wnd, TRUE, &dtarget)) || FAILED(hr = dcomp->CreateVisual(&visual)) ||
            FAILED(hr = visual->SetContent(swap.Get())) || FAILED(hr = dtarget->SetRoot(visual.Get())) ||
            FAILED(hr = dcomp->Commit()))
            return fail("DirectComposition");
        if (!make_rtv()) {
            hr = dev->GetDeviceRemovedReason();
            return fail("render target view");
        }
        force_frame = true;
        handler.on_overlay_device(dev.Get());
        return Status();
    }
    bool make_rtv() {
        ComPtr<ID3D11Texture2D> back;
        return SUCCEEDED(swap->GetBuffer(0, IID_PPV_ARGS(&back))) &&
               SUCCEEDED(dev->CreateRenderTargetView(back.Get(), nullptr, &rtv));
    }
    HRESULT make_canvas() {
        drop_canvas();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        HRESULT hr = dev->CreateTexture2D(&td, nullptr, &canvas);
        if (FAILED(hr) || FAILED(hr = dev->CreateRenderTargetView(canvas.Get(), nullptr, &rtv)))
            return hr;
        td.BindFlags = 0;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(hr = dev->CreateTexture2D(&td, nullptr, &readback)))
            return hr;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = static_cast<LONG>(w);
        bi.bmiHeader.biHeight = -static_cast<LONG>(h); // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        paper = CreateCompatibleDC(nullptr);
        bitmap = paper ? CreateDIBSection(paper, &bi, DIB_RGB_COLORS, reinterpret_cast<void**>(&pixels), nullptr, 0) : nullptr;
        if (!bitmap)
            return E_OUTOFMEMORY;
        SelectObject(paper, bitmap);
        return S_OK;
    }
    void drop_canvas() {
        rtv.Reset();
        canvas.Reset();
        readback.Reset();
        if (paper)
            DeleteDC(paper); // the bitmap can go once no DC holds it
        if (bitmap)
            DeleteObject(bitmap);
        paper = nullptr;
        bitmap = nullptr;
        pixels = nullptr;
    }
    HRESULT present_layered() {
        ctx->CopyResource(readback.Get(), canvas.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (const HRESULT hr = ctx->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &m); FAILED(hr))
            return hr;
        GdiFlush();
        layered_pixels(pixels, m.pData, m.RowPitch, w, h, mode != OverlayInput::none);
        ctx->Unmap(readback.Get(), 0);
        SIZE size{static_cast<LONG>(w), static_cast<LONG>(h)};
        POINT from{0, 0};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        return UpdateLayeredWindow(wnd, nullptr, nullptr, &size, paper, &from, 0, &blend, ULW_ALPHA)
                   ? S_OK
                   : HRESULT_FROM_WIN32(GetLastError());
    }
    /// Which way Windows shows the swap chain: composed with the desktop, or on an overlay plane of its own.
    void look_at_mode(ULONGLONG now) {
        if (layered || now < next_mode_check)
            return;
        next_mode_check = now + 1000;
        ComPtr<IDXGISwapChainMedia> media;
        DXGI_FRAME_STATISTICS_MEDIA st{};
        if (SUCCEEDED(swap.As(&media)) && SUCCEEDED(media->GetFrameStatisticsMedia(&st)) && st.PresentCount &&
            static_cast<unsigned>(st.CompositionMode) < 4)
            composed_as |= 1u << st.CompositionMode;
    }
    void release_device() {
        if (dev)
            handler.on_overlay_device(nullptr);
        if (ctx) {
            ctx->ClearState();
            ctx->Flush();
        }
        drop_canvas();
        visual.Reset();
        dtarget.Reset();
        dcomp.Reset();
        swap.Reset();
        ctx.Reset();
        dev.Reset();
    }
    void device_lost(HRESULT why) {
        ++stats.device_losses;
        last_error = failed("device lost", dev && dev->GetDeviceRemovedReason() != S_OK ? dev->GetDeviceRemovedReason() : why);
        release_device();
        (void)create_device(); // retried on the next frame if it fails
    }
    void resize(std::uint32_t nw, std::uint32_t nh) {
        if (nw == w && nh == h)
            return;
        w = nw;
        h = nh;
        if (canvas) {
            ctx->OMSetRenderTargets(0, nullptr, nullptr);
            if (const HRESULT hr = make_canvas(); FAILED(hr)) {
                device_lost(hr);
                return;
            }
        }
        if (swap) {
            ctx->OMSetRenderTargets(0, nullptr, nullptr);
            rtv.Reset();
            if (const HRESULT hr = swap->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0); FAILED(hr) || !make_rtv()) {
                device_lost(hr);
                return;
            }
        }
        force_frame = true;
        handler.on_overlay_resized(w, h);
    }

    // ---- window ----------------------------------------------------------------------------------
    HWND make_window() {
        // A swap chain needs no bitmap of the window; a layered window is one.
        const HWND made = CreateWindowExW((layered ? 0 : WS_EX_NOREDIRECTIONBITMAP) | WS_EX_TOOLWINDOW | WS_EX_TOPMOST |
                                              WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
                                          kClassName, cfg.title, WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), this);
        if (made && !layered)
            SetLayeredWindowAttributes(made, 0, 255, LWA_ALPHA); // fully opaque layer; alpha comes from the content
        return made;
    }
    /// A window cannot change between the two ways: a new one takes the place, the input and the foreground of the old.
    Status change_way(bool to_layered, std::string why) {
        if (layered == to_layered)
            return Status();
        const HWND old = wnd;
        release_device();
        layered = to_layered;
        const HWND made = make_window();
        if (!made) {
            layered = !to_layered;
            return Status(Errc::internal, "CreateWindowEx");
        }
        wnd = made;
        why_layered = to_layered ? std::move(why) : std::string();
        rule = {};
        next_device = 0;
        composed_as = 0;
        tracking_mouse = false;
        const bool was_shown = std::exchange(shown, false);
        const auto st = create_device();
        if (was_shown)
            track_target();
        if (mode != OverlayInput::none)
            apply_mode();
        DestroyWindow(old);
        return st;
    }

    void apply_mode() {
        if (!wnd)
            return;
        LONG_PTR ex = GetWindowLongPtrW(wnd, GWL_EXSTYLE);
        ex &= ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
        if (mode == OverlayInput::none)
            ex |= WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
        else if (mode == OverlayInput::mouse)
            ex |= WS_EX_NOACTIVATE;
        SetWindowLongPtrW(wnd, GWL_EXSTYLE, ex);
        SetWindowPos(wnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        force_frame = force_frame || layered; // where the mouse goes through depends on the picture
        if (mode == OverlayInput::keyboard_mouse) {
            if (shown && GetForegroundWindow() != wnd && !SetForegroundWindow(wnd))
                ++stats.foreground_refused; // a click on the overlay activates it (WM_MOUSEACTIVATE)
        } else if (GetForegroundWindow() == wnd && target) {
            SetForegroundWindow(target); // give the keyboard back to the game
        }
    }

    // A game window that is top-most itself (a borderless-window tool, some full-screen modes) comes in front of the
    // overlay when it is activated: pages would hold the input and show nothing.
    void keep_in_front(ULONGLONG now) {
        if (now < next_order_check)
            return;
        // A game that keeps putting itself on top is answered every round, or the page would flash four times a second.
        next_order_check = now < contested_until ? now : now + 250;
        int steps = 0;
        for (HWND above = GetWindow(wnd, GW_HWNDPREV); above && steps < 256; above = GetWindow(above, GW_HWNDPREV), ++steps)
            if (above == target) {
                SetWindowPos(wnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                ++stats.raised;
                contested_until = now + 3000;
                return;
            }
    }

    /// Windows in front of the overlay that cover part of it (another tool's overlay), for the log: class and program.
    std::string in_front() const {
        std::string t;
        RECT mine{};
        if (!shown || !GetWindowRect(wnd, &mine))
            return t;
        int steps = 0, named = 0;
        for (HWND a = GetWindow(wnd, GW_HWNDPREV); a && steps < 256 && named < 3; a = GetWindow(a, GW_HWNDPREV), ++steps) {
            RECT r{}, both{};
            DWORD cloaked = 0;
            if (!IsWindowVisible(a) || IsIconic(a) || !GetWindowRect(a, &r) || !IntersectRect(&both, &mine, &r) ||
                (SUCCEEDED(DwmGetWindowAttribute(a, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked))
                continue;
            wchar_t cls[128]{}, path[MAX_PATH]{};
            GetClassNameW(a, cls, 128);
            DWORD pid = 0, len = MAX_PATH;
            GetWindowThreadProcessId(a, &pid);
            if (const HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                (void)QueryFullProcessImageNameW(p, 0, path, &len);
                CloseHandle(p);
            }
            const wchar_t* file = wcsrchr(path, L'\\');
            t += (named++ ? ", " : "") + utf8(cls) + " of " + (file ? utf8(file + 1) : "an unknown program") + " " +
                 std::to_string(both.right - both.left) + "x" + std::to_string(both.bottom - both.top);
        }
        return t;
    }

    void track_target() {
        const ULONGLONG now = GetTickCount64();
        if (target && !IsWindow(target)) {
            target = nullptr;
            lost_since = now;
        }
        if (!target) {
            if (now >= next_search && target_pid) {
                next_search = now + 250;
                if (HWND t = main_window_of(target_pid)) {
                    target = t;
                    ++stats.target_changes;
                    lost_since = 0;
                }
            }
            if (!target) {
                if (process_exited(target_pid) || (lost_since && now - lost_since > cfg.refind_ms))
                    state = OverlayState::target_gone;
                else
                    state = OverlayState::searching;
                hide();
                return;
            }
        }
        // Hidden, not destroyed (a splash screen or a console that was there first): the game may have another window.
        if (!IsWindowVisible(target) && target_pid && now >= next_search) {
            next_search = now + 250;
            if (HWND t = main_window_of(target_pid); t && t != target) {
                target = t;
                ++stats.target_changes;
            }
        }
        RECT cr{};
        GetClientRect(target, &cr);
        POINT tl{cr.left, cr.top};
        ClientToScreen(target, &tl);
        const int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
        bool visible = IsWindowVisible(target) && !IsIconic(target) && cw > 0 && ch > 0;
        if (visible && cfg.follow_foreground) {
            const HWND fg = GetForegroundWindow();
            DWORD fg_pid = 0;
            if (fg)
                GetWindowThreadProcessId(fg, &fg_pid);
            visible = fg == target || fg == wnd || (fg_pid != 0 && fg_pid == target_pid);
        }
        if (!visible) {
            state = OverlayState::hidden;
            hide();
            return;
        }
        // Something else minimised or hid this window (Win+D, a window manager, a capture tool): the page would hold the
        // input and never be seen again.
        if (shown && (IsIconic(wnd) || !IsWindowVisible(wnd)) && now >= next_restore) {
            next_restore = now + 250;
            ShowWindow(wnd, SW_SHOWNOACTIVATE);
            shown = false; // placed again below
            ++stats.restored;
        }
        const RECT want{tl.x, tl.y, tl.x + cw, tl.y + ch};
        if (!shown || !EqualRect(&want, &placed)) {
            SetWindowPos(wnd, HWND_TOPMOST, want.left, want.top, cw, ch, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            placed = want;
            shown = true;
            force_frame = true;
            resize(static_cast<std::uint32_t>(cw), static_cast<std::uint32_t>(ch));
        }
        keep_in_front(now);
        update_scale();
        state = OverlayState::shown;
    }
    void update_scale() {
        const UINT dpi = target ? GetDpiForWindow(target) : 0;
        const float s = dpi ? static_cast<float>(dpi) / 96.f : 1.f;
        if (s != scale) {
            scale = s;
            force_frame = true;
            handler.on_overlay_scale(s);
        }
    }
    void hide() {
        if (shown && wnd) {
            ShowWindow(wnd, SW_HIDE);
            shown = false;
            if (tracking_mouse) {
                tracking_mouse = false;
                send(MSIX_RT_INPUT_MOUSE_LEAVE);
            }
        }
    }

    // ---- input -----------------------------------------------------------------------------------
    bool send(std::uint32_t kind, int x = 0, int y = 0, std::uint32_t button = 0, WPARAM keys = 0) {
        msix_rt_input_event e{};
        e.struct_size = sizeof(e);
        e.kind = kind;
        e.time_us = now_us();
        e.modifiers = modifiers(keys);
        e.button = button;
        e.x = x;
        e.y = y;
        return deliver(e);
    }
    bool deliver(msix_rt_input_event& e) {
        ++stats.input_events;
        return handler.on_overlay_input(e);
    }
    void mouse(UINT msg, WPARAM wp, LPARAM lp) {
        const int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        switch (msg) {
        case WM_MOUSEMOVE:
            // Leave tracking only while the pointer really is over the overlay: armed for a move that did
            // not come from the pointer (sent by automation or another program), Windows reports a leave
            // at once, and the page would lose its hover after every move.
            if (!tracking_mouse) {
                POINT cp{};
                if (GetCursorPos(&cp) && WindowFromPoint(cp) == wnd) {
                    TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, wnd, 0};
                    tracking_mouse = TrackMouseEvent(&t) != FALSE;
                }
            }
            send(MSIX_RT_INPUT_MOUSE_MOVE, x, y, 0, wp);
            break;
        case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN:
            SetCapture(wnd);
            send(MSIX_RT_INPUT_MOUSE_DOWN, x, y, button_of(msg, wp), wp);
            break;
        case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: case WM_XBUTTONUP:
            send(MSIX_RT_INPUT_MOUSE_UP, x, y, button_of(msg, wp), wp);
            if (!(wp & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2)))
                ReleaseCapture();
            break;
        default: break;
        }
    }
    static std::uint32_t button_of(UINT msg, WPARAM wp) {
        switch (msg) {
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: return MSIX_RT_BUTTON_LEFT;
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: return MSIX_RT_BUTTON_RIGHT;
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: return MSIX_RT_BUTTON_MIDDLE;
        default: return GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? MSIX_RT_BUTTON_X1 : MSIX_RT_BUTTON_X2;
        }
    }
    void wheel(UINT msg, WPARAM wp, LPARAM lp) {
        POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}; // screen coordinates
        ScreenToClient(wnd, &p);
        msix_rt_input_event e{};
        e.struct_size = sizeof(e);
        e.kind = msg == WM_MOUSEWHEEL ? MSIX_RT_INPUT_MOUSE_WHEEL : MSIX_RT_INPUT_MOUSE_HWHEEL;
        e.time_us = now_us();
        e.modifiers = modifiers(GET_KEYSTATE_WPARAM(wp));
        e.x = p.x;
        e.y = p.y;
        e.wheel_delta = GET_WHEEL_DELTA_WPARAM(wp);
        deliver(e);
    }
    void key(bool down, WPARAM wp, LPARAM lp) {
        msix_rt_input_event e{};
        e.struct_size = sizeof(e);
        e.kind = down ? MSIX_RT_INPUT_KEY_DOWN : MSIX_RT_INPUT_KEY_UP;
        e.time_us = now_us();
        e.modifiers = modifiers();
        e.virtual_key = static_cast<std::uint32_t>(wp);
        e.scan_code = static_cast<std::uint32_t>((lp >> 16) & 0xFF);
        if (down && (lp & (1 << 30)))
            e.flags = MSIX_RT_INPUT_FLAG_REPEAT;
        deliver(e);
    }
    void character(wchar_t c) {
        if (c >= 0xD800 && c <= 0xDBFF) {
            high_surrogate = c;
            return;
        }
        std::wstring w16;
        if (c >= 0xDC00 && c <= 0xDFFF) {
            if (!high_surrogate)
                return;
            w16 = {high_surrogate, c};
        } else {
            if (c < 0x20 && c != L'\r' && c != L'\t')
                return; // control characters arrive as key events
            w16 = {c};
        }
        high_surrogate = 0;
        char utf8[8]{};
        const int n = WideCharToMultiByte(CP_UTF8, 0, w16.data(), static_cast<int>(w16.size()), utf8, 8, nullptr, nullptr);
        if (n <= 0)
            return;
        msix_rt_input_event e{};
        e.struct_size = sizeof(e);
        e.kind = MSIX_RT_INPUT_TEXT;
        e.time_us = now_us();
        e.modifiers = modifiers();
        e.text = {utf8, static_cast<std::size_t>(n)};
        deliver(e);
    }

    LRESULT proc(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case WM_NCHITTEST:
            return mode == OverlayInput::none ? HTTRANSPARENT : HTCLIENT;
        case WM_MOUSEACTIVATE:
            return mode == OverlayInput::keyboard_mouse ? MA_ACTIVATE : MA_NOACTIVATE;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                const std::uint32_t c = handler.overlay_cursor();
                SetCursor(c == MSIX_UI_IPC_CURSOR_NONE ? nullptr : LoadCursorW(nullptr, system_cursor(c)));
                return TRUE;
            }
            break;
        case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONDOWN: case WM_RBUTTONUP:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_XBUTTONDOWN: case WM_XBUTTONUP:
            mouse(msg, wp, lp);
            return msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP ? TRUE : 0;
        case WM_MOUSELEAVE:
            tracking_mouse = false;
            send(MSIX_RT_INPUT_MOUSE_LEAVE);
            return 0;
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
            wheel(msg, wp, lp);
            return 0;
        case WM_KEYDOWN: case WM_KEYUP:
            key(msg == WM_KEYDOWN, wp, lp);
            return 0;
        case WM_SYSKEYDOWN: case WM_SYSKEYUP:
            key(msg == WM_SYSKEYDOWN, wp, lp);
            if (wp == VK_F4)
                break; // Alt+F4 -> SC_CLOSE, ignored below
            return 0;  // no menu loop on Alt / F10
        case WM_CHAR:
            character(static_cast<wchar_t>(wp));
            return 0;
        case WM_SYSCOMMAND:
            if ((wp & 0xFFF0) == SC_CLOSE || (wp & 0xFFF0) == SC_KEYMENU || (wp & 0xFFF0) == SC_MINIMIZE)
                return 0;
            break;
        case WM_CLOSE:
            return 0; // only destroy() ends the overlay
        default: break;
        }
        return DefWindowProcW(wnd, msg, wp, lp);
    }

    static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self && self->wnd == hwnd)
            return self->proc(msg, wp, lp);
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
};

Overlay::Overlay(OverlayConfig config, OverlayHandler& handler) : d_(std::make_unique<Impl>(config, handler)) {}
Overlay::~Overlay() { destroy(); }

Status Overlay::create() {
    auto& d = *d_;
    if (d.wnd)
        return Status(Errc::wrong_state, "overlay already created");
    if (d.cfg.target) {
        if (!IsWindow(d.cfg.target))
            return Status(Errc::invalid_argument, "target window");
        d.target = d.cfg.target;
        GetWindowThreadProcessId(d.target, &d.target_pid);
    } else if (d.cfg.target_pid) {
        d.target_pid = d.cfg.target_pid;
        d.target = main_window_of(d.target_pid);
    } else {
        return Status(Errc::invalid_argument, "target window or process required");
    }
    // Surface pixels are physical pixels of the game's client area, whatever its DPI awareness.
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &Impl::wndproc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClassName;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return Status(Errc::internal, "RegisterClassEx");
    d.layered = d.cfg.layered;
    if (d.layered)
        d.why_layered = "asked for";
    d.wnd = d.make_window();
    if (!d.wnd)
        return Status(Errc::internal, "CreateWindowEx");
    if (d.target) {
        RECT cr{};
        GetClientRect(d.target, &cr);
        d.w = static_cast<std::uint32_t>(std::max<LONG>(1, cr.right - cr.left));
        d.h = static_cast<std::uint32_t>(std::max<LONG>(1, cr.bottom - cr.top));
    }
    if (auto st = d.create_device(); !st) {
        st = d.change_way(!d.layered, d.last_error);
        if (!st) {
            destroy();
            return st;
        }
    }
    return Status();
}

OverlayState Overlay::pump() {
    auto& d = *d_;
    if (!d.wnd)
        return d.state;
    MSG m;
    while (PeekMessageW(&m, d.wnd, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (d.state == OverlayState::target_gone)
        return d.state;
    d.track_target();
    if (const ULONGLONG now = GetTickCount64(); !d.dev && now >= d.next_device) {
        d.next_device = now + 250;
        if (d.create_device())
            d.lose_device = false;
        else if (!d.layered && d.rule.no_device(now))
            (void)d.change_way(true, d.last_error);
    }
    if (!d.shown || !d.dev || !d.rtv)
        return d.state;
    const std::uint32_t max_fps = !d.layered ? d.cfg.max_fps : d.cfg.max_fps ? (std::min)(d.cfg.max_fps, 30u) : 30u;
    if (max_fps) { // the caller's loop may spin much faster than the display
        const std::uint64_t now = now_us();
        if (now < d.next_frame_us)
            return d.state;
        d.next_frame_us = now + 1000000ull / max_fps;
    }
    if (!d.force_frame && !d.handler.overlay_needs_frame()) { // nothing changed: DWM keeps the last frame
        ++d.stats.frames_skipped;
        return d.state;
    }
    d.force_frame = false;
    const float clear[4] = {0, 0, 0, 0};
    d.ctx->OMSetRenderTargets(1, d.rtv.GetAddressOf(), nullptr);
    D3D11_VIEWPORT vp{0, 0, static_cast<float>(d.w), static_cast<float>(d.h), 0, 1};
    d.ctx->RSSetViewports(1, &vp);
    d.ctx->ClearRenderTargetView(d.rtv.Get(), clear);
    d.handler.on_overlay_render(d.ctx.Get(), d.rtv.Get(), d.w, d.h);
    HRESULT hr = d.layered ? d.present_layered() : d.swap->Present(d.cfg.vsync ? 1 : 0, 0);
    if (d.lose_device) {
        d.lose_device = false;
        hr = DXGI_ERROR_DEVICE_REMOVED;
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG ||
        hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR) {
        d.device_lost(hr);
    } else if (FAILED(hr)) { // the frame did not reach the screen: draw it again, and after a few with a new device
        ++d.stats.present_failures;
        d.last_error = failed("Present", hr);
        d.force_frame = true;
        if (++d.bad_presents >= 30) {
            if (!d.layered && d.rule.all_presents_failed())
                (void)d.change_way(true, d.last_error);
            else
                d.device_lost(hr);
        }
    } else {
        d.bad_presents = 0;
        d.rule.good();
        ++d.stats.frames;
        d.stats.occluded += hr == DXGI_STATUS_OCCLUDED;
        d.look_at_mode(GetTickCount64());
    }
    return d.state;
}

void Overlay::destroy() {
    auto& d = *d_;
    d.release_device();
    if (d.wnd) {
        if (GetForegroundWindow() == d.wnd && d.target && IsWindow(d.target))
            SetForegroundWindow(d.target);
        HWND w = d.wnd;
        d.wnd = nullptr;
        DestroyWindow(w);
    }
    d.shown = false;
}

void Overlay::set_input(OverlayInput mode) {
    if (d_->mode == mode)
        return;
    d_->mode = mode;
    d_->apply_mode();
}
OverlayInput Overlay::input() const { return d_->mode; }
OverlayState Overlay::state() const { return d_->state; }
HWND Overlay::window() const { return d_->wnd; }
HWND Overlay::target() const { return d_->target; }
LUID Overlay::adapter() const { return d_->luid; }
std::uint32_t Overlay::width() const { return d_->w; }
std::uint32_t Overlay::height() const { return d_->h; }
bool Overlay::has_keyboard() const { return d_->wnd && GetForegroundWindow() == d_->wnd; }
float Overlay::scale() const { return d_->scale > 0 ? d_->scale : 1.f; }
bool Overlay::target_covers_monitor() const {
    const HWND t = d_->target;
    if (!t || !IsWindow(t))
        return false;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(MonitorFromWindow(t, MONITOR_DEFAULTTONEAREST), &mi))
        return false;
    RECT cr{};
    GetClientRect(t, &cr);
    POINT tl{0, 0};
    ClientToScreen(t, &tl);
    return tl.x <= mi.rcMonitor.left && tl.y <= mi.rcMonitor.top && tl.x + cr.right >= mi.rcMonitor.right &&
           tl.y + cr.bottom >= mi.rcMonitor.bottom;
}
void Overlay::return_focus() {
    if (d_->wnd && d_->target && IsWindow(d_->target) && GetForegroundWindow() == d_->wnd)
        SetForegroundWindow(d_->target);
}
const OverlayStats& Overlay::stats() const { return d_->stats; }
std::string Overlay::describe() const {
    const auto& s = d_->stats;
    std::string t = d_->adapter_name + ", " + std::to_string(d_->w) + "x" + std::to_string(d_->h) + ", " +
                    std::to_string(s.frames) + " frames";
    if (target_covers_monitor())
        t += ", game covers the monitor";
    if (s.raised)
        t += ", game window came in front " + std::to_string(s.raised) + " times";
    if (s.restored)
        t += ", minimised or hidden by something else " + std::to_string(s.restored) + " times";
    if (s.device_losses)
        t += ", " + std::to_string(s.device_losses) + " device losses";
    if (s.present_failures)
        t += ", " + std::to_string(s.present_failures) + " failed presents";
    if (!d_->last_error.empty())
        t += ", last error " + d_->last_error;
    if (s.occluded)
        t += ", " + std::to_string(s.occluded) + " frames Windows called covered";
    if (d_->layered)
        t += ", second way of showing pages (" + d_->why_layered + ")";
    static constexpr const char* names[] = {"composed with the desktop", "on an overlay plane", "not shown by Windows",
                                            "composition failed"};
    std::string ways;
    for (unsigned i = 0; i < 4; ++i)
        if (d_->composed_as & 1u << i)
            ways += (ways.empty() ? ", " : " and ") + std::string(names[i]);
    t += ways;
    if (const auto front = d_->in_front(); !front.empty())
        t += ", in front of it: " + front;
    return t;
}
std::string Overlay::display() const {
    const HWND t = d_->target;
    return describe_display(t ? MonitorFromWindow(t, MONITOR_DEFAULTTOPRIMARY) : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY),
                            d_->luid);
}
bool Overlay::layered() const { return d_->layered; }
Status Overlay::use_layered(bool on) {
    if (!d_->wnd)
        return Status(Errc::wrong_state, "overlay not created");
    return d_->change_way(on, "asked for");
}
void Overlay::simulate_device_loss() {
    d_->lose_device = true;
    d_->force_frame = true; // noticed at the next Present
}

} // namespace msix::rt::ui
