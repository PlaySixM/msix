// SYNTHETIC UI-host peer (C003). SIMULATED: this is NOT a browser and NOT CEF. It implements the
// UI-host side of UI IPC 1.0 (UI_IPC_PROTOCOL.md) with generated test patterns, so the game-side
// bridge can be validated without the CEF host. The real one is cef_ui_host.
//
//   synthetic_ui_peer --ipc-in <handle> --ipc-out <handle> [--mode <name>] [--arg <n>]
//
// Content of a view (premultiplied BGRA, exact values that tests check):
//   - left three quarters: the view's colour at alpha 128 (alpha 255 while it has focus)
//   - bottom-right quarter: fully transparent
//   - top-left 4x4 pixels: opaque white
// Behaviour: the pointer over the left half shows HAND, over the right half IBEAM; clicks, keys,
// text, focus and game bridge messages are echoed to the game as BRIDGE JSON.
//
// --mode selects a deliberate protocol violation for the failure tests (see kModes below).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "msix/runtime/ui_bridge/page_files.hpp"
#include "msix/runtime/ui_bridge/protocol.hpp"

#include <d3d11_1.h>
#include <dxgi1_6.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "shell32.lib")

using Microsoft::WRL::ComPtr;
using namespace msix::rt::ui;

namespace {

HANDLE g_in = nullptr, g_out = nullptr;
std::mutex g_write;
std::wstring g_mode = L"normal";
unsigned g_arg = 0;
bool g_software = false; // --frames software: the game asked for pages without a GPU
std::atomic<std::uint64_t> g_ui_tick{0};
std::atomic<bool> g_ready{false};
std::atomic<bool> g_stop_reading{false}; // mode no-read: set once the first view is open

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

bool mode(const wchar_t* m) { return g_mode == m; }

void write_raw(const void* p, std::size_t n) {
    std::lock_guard lk(g_write);
    auto* b = static_cast<const std::uint8_t*>(p);
    while (n > 0) {
        DWORD w = 0;
        if (!WriteFile(g_out, b, static_cast<DWORD>(n), &w, nullptr))
            ExitProcess(9); // the game went away
        b += w;
        n -= w;
    }
}
void write(const ipc::Bytes& b) { write_raw(b.data(), b.size()); }

bool read_exact(void* p, std::size_t n) {
    auto* b = static_cast<std::uint8_t*>(p);
    while (n > 0) {
        DWORD got = 0;
        if (!ReadFile(g_in, b, static_cast<DWORD>(n), &got, nullptr) || got == 0)
            return false;
        b += got;
        n -= got;
    }
    return true;
}

std::string json_escape(std::string_view s) {
    std::string r;
    for (char c : s) {
        if (c == '"' || c == '\\')
            r += '\\';
        if (static_cast<unsigned char>(c) >= 0x20)
            r += c;
    }
    return r;
}

struct View {
    std::uint32_t id = 0;
    msix_ui_ipc_rect bounds{};
    std::uint32_t flags = 0;
    std::uint32_t width = 0, height = 0;
    std::uint64_t generation = 0, acked = 0, seq = 0, last_ring_ms = 0;
    bool ring_wanted = true;
    std::uint32_t slots = 2, last_slot = 0xFFFFFFFF;
    ComPtr<ID3D11Texture2D> tex[3];
    ComPtr<IDXGIKeyedMutex> km[3];
    HANDLE shared[3]{};
    bool published[3]{};
    std::uint32_t cursor = 0xFFFFFFFF;
    std::uint64_t frames = 0;
};

struct Peer {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    LUID luid{};
    std::map<std::uint32_t, View> views;
    std::uint32_t next_view = 1, focus = 0;
    std::uint64_t next_gen = 1;
    std::uint64_t frames_total = 0;

    bool make_device(LUID l) {
        ctx.Reset();
        device.Reset();
        ComPtr<IDXGIFactory4> f;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f))))
            return false;
        ComPtr<IDXGIAdapter> a;
        if (FAILED(f->EnumAdapterByLuid(l, IID_PPV_ARGS(&a))))
            return false;
        const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl,
                                     1, D3D11_SDK_VERSION, &device, nullptr, &ctx)))
            return false;
        luid = l;
        return true;
    }

    void release_ring(View& v) {
        for (std::uint32_t i = 0; i < 3; ++i) {
            if (v.shared[i])
                CloseHandle(v.shared[i]);
            v.shared[i] = nullptr;
            v.km[i].Reset();
            v.tex[i].Reset();
            v.published[i] = false;
        }
        v.last_slot = 0xFFFFFFFF;
    }

    void send_ring(View& v) {
        if (now_ms() - v.last_ring_ms < 110 && !mode(L"ring-spam"))
            return; // respect the 100 ms RING limit; retried next tick
        release_ring(v);
        v.width = static_cast<std::uint32_t>(v.bounds.width);
        v.height = static_cast<std::uint32_t>(v.bounds.height);
        v.slots = 3;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = v.width;
        td.Height = v.height;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        std::uint64_t values[3]{};
        for (std::uint32_t i = 0; i < v.slots; ++i) {
            ComPtr<IDXGIResource1> r;
            if (FAILED(device->CreateTexture2D(&td, nullptr, &v.tex[i])) || FAILED(v.tex[i].As(&r)) ||
                FAILED(r->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr,
                                             &v.shared[i])) ||
                FAILED(v.tex[i].As(&v.km[i]))) {
                write(ipc::encode_error(MSIX_UI_IPC_ERR_RING_FAILED, "texture creation failed"));
                return;
            }
            values[i] = reinterpret_cast<std::uintptr_t>(v.shared[i]);
        }
        if (mode(L"bad-handles")) // values that name a non-texture object in this process
            for (std::uint32_t i = 0; i < v.slots; ++i)
                values[i] = reinterpret_cast<std::uintptr_t>(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (mode(L"garbage-handles"))
            for (std::uint32_t i = 0; i < v.slots; ++i)
                values[i] = 0x7FFC + 4 * i;
        if (mode(L"pseudo-handles")) // -1 = "this process", -2 = "this thread"
            for (std::uint32_t i = 0; i < v.slots; ++i)
                values[i] = ~std::uint64_t{0} - i;
        msix_ui_ipc_ring r{};
        r.view = v.id;
        r.slot_count = v.slots;
        r.generation = v.generation = next_gen++;
        r.width = v.width + (mode(L"wrong-size") ? 1u : 0u);
        r.height = v.height;
        r.dxgi_format = 87;
        write(ipc::encode(MSIX_UI_IPC_RING, r,
                          {std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(values),
                                                         v.slots * sizeof(std::uint64_t))}));
        v.last_ring_ms = now_ms();
        v.ring_wanted = false;
        if (mode(L"ring-spam")) {
            r.generation = v.generation = next_gen++;
            write(ipc::encode(MSIX_UI_IPC_RING, r,
                              {std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(values),
                                                             v.slots * sizeof(std::uint64_t))}));
        }
    }

    void bridge(std::uint32_t view, const std::string& json) {
        msix_ui_ipc_bridge b{view, static_cast<std::uint32_t>(json.size())};
        write(ipc::encode(MSIX_UI_IPC_BRIDGE, b, {ipc::bytes_of(json)}));
    }

    void draw(View& v) {
        if (v.acked != v.generation || v.generation == 0 || !v.tex[0])
            return;
        // Pick a slot that is not the most recently published. A published slot the game never
        // took (key 1) is reclaimed: only the newest frame matters.
        std::uint32_t slot = 0xFFFFFFFF;
        for (std::uint32_t k = 1; k <= v.slots && slot == 0xFFFFFFFF; ++k) {
            const std::uint32_t i = (v.last_slot == 0xFFFFFFFF ? k - 1 : (v.last_slot + k) % v.slots);
            if (i == v.last_slot)
                continue;
            HRESULT hr = v.km[i]->AcquireSync(0, 4);
            if (hr != S_OK && v.published[i])
                hr = v.km[i]->AcquireSync(1, 0);
            if (hr == S_OK)
                slot = i;
        }
        if (slot == 0xFFFFFFFF)
            return; // skip this frame
        const std::uint32_t w = v.width, h = v.height;
        std::vector<std::uint32_t> px(static_cast<std::size_t>(w) * h);
        const std::uint32_t a = (focus == v.id) ? 255u : 128u;
        const std::uint32_t r = v.id % 2 ? 200u : 40u, g = v.id % 2 ? 40u : 200u, b = 60u;
        auto pm = [&](std::uint32_t c) { return (c * a + 127) / 255; };
        const std::uint32_t colour = (a << 24) | (pm(r) << 16) | (pm(g) << 8) | pm(b);
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                std::uint32_t c = colour;
                if (x >= w * 3 / 4 && y >= h * 3 / 4)
                    c = 0; // transparent hole
                if (x < 4 && y < 4)
                    c = 0xFFFFFFFFu;
                px[static_cast<std::size_t>(y) * w + x] = c;
            }
        ctx->UpdateSubresource(v.tex[slot].Get(), 0, nullptr, px.data(), w * 4, 0);
        if (mode(L"hold") && v.frames > 2) {
            // Never release: the game's AcquireSync(1, 0) times out; it keeps its last frame.
            v.published[slot] = false;
        } else {
            v.km[slot]->ReleaseSync(1);
            v.published[slot] = true;
        }
        v.last_slot = slot;
        ++v.frames;
        ++frames_total;
        msix_ui_ipc_frame_ready f{};
        f.view = v.id;
        f.slot = mode(L"bad-slot") && v.frames > 3 ? v.slots : slot;
        f.generation = v.generation;
        f.seq = ++v.seq;
        write(ipc::encode(MSIX_UI_IPC_FRAME_READY, f));
        if (mode(L"stale") && v.frames > 3) {
            f.seq = 1; // repeated sequence
            write(ipc::encode(MSIX_UI_IPC_FRAME_READY, f));
            if (v.generation > 1) {
                f.generation = 1;
                f.seq = v.seq + 100;
                write(ipc::encode(MSIX_UI_IPC_FRAME_READY, f)); // stale generation
            }
        }
        if (mode(L"crash") && frames_total >= g_arg) {
            v.km[(slot + 1) % v.slots]->AcquireSync(0, 100); // die holding a slot
            TerminateProcess(GetCurrentProcess(), 3);
        }
    }

    void on_input(View& v, const msix_ui_ipc_input& in, std::string_view text) {
        switch (in.kind) {
        case 1: { // move: cursor by half
            const std::uint32_t shape = in.x < v.bounds.width / 2 ? MSIX_UI_IPC_CURSOR_HAND : MSIX_UI_IPC_CURSOR_IBEAM;
            if (shape != v.cursor) {
                v.cursor = shape;
                write(ipc::encode(MSIX_UI_IPC_CURSOR, msix_ui_ipc_cursor{v.id, shape}));
            }
            break;
        }
        case 2:
            bridge(v.id, "{\"event\":\"click\",\"x\":" + std::to_string(in.x) + ",\"y\":" + std::to_string(in.y) +
                             ",\"button\":" + std::to_string(in.button) + "}");
            if (mode(L"close-on-press")) // the page closes itself while the user holds the button
                write(ipc::encode(MSIX_UI_IPC_VIEW_STATE, msix_ui_ipc_view_state{v.id, 0, MSIX_UI_IPC_VIEW_CLOSED, 0}));
            break;
        case 6: v.cursor = 0xFFFFFFFF; break; // leave
        case 7: bridge(v.id, "{\"event\":\"key\",\"vk\":" + std::to_string(in.virtual_key) + "}"); break;
        case 9: bridge(v.id, "{\"event\":\"text\",\"text\":\"" + json_escape(text) + "\"}"); break;
        default: break;
        }
    }
};

Peer g_peer;
std::mutex g_qm;
std::deque<ipc::Bytes> g_queue;

void io_thread() {
    std::vector<std::uint8_t> buf;
    for (;;) {
        if (g_stop_reading)
            Sleep(INFINITE); // the game's writes back up: backpressure test
        msix_ui_ipc_header h{};
        if (!read_exact(&h, sizeof(h)))
            ExitProcess(0); // the game closed the channel
        if (ipc::check_header(h) != 0) {
            write(ipc::encode_error(MSIX_UI_IPC_ERR_MALFORMED, "bad header from the game"));
            ExitProcess(5);
        }
        buf.resize(sizeof(h) + h.length);
        std::memcpy(buf.data(), &h, sizeof(h));
        if (h.length && !read_exact(buf.data() + sizeof(h), h.length))
            ExitProcess(0);
        const auto d = ipc::decode(buf, ipc::Dir::to_ui);
        if (!d.ok()) {
            write(ipc::encode_error(d.error, d.what));
            ExitProcess(5); // the game must never send this: the tests check the exit code
        }
        if (d.type == MSIX_UI_IPC_PING) {
            if (mode(L"hang"))
                continue;
            msix_ui_ipc_pong p{};
            p.seq = d.as<msix_ui_ipc_ping>().seq;
            p.ui_thread_age_ms = mode(L"stall-ui") ? 40000u
                                                   : static_cast<std::uint32_t>(now_ms() - g_ui_tick.load());
            write(ipc::encode(MSIX_UI_IPC_PONG, p)); // answered here, not on the UI thread
            continue;
        }
        std::lock_guard lk(g_qm);
        g_queue.push_back(buf);
    }
}

void handle(const ipc::Bytes& m) {
    const auto d = ipc::decode(m, ipc::Dir::to_ui);
    Peer& P = g_peer;
    switch (d.type) {
    case MSIX_UI_IPC_HELLO: {
        const auto h = d.as<msix_ui_ipc_hello>();
        if (mode(L"no-ack"))
            return;
        const LUID l{h.adapter_luid_low, h.adapter_luid_high};
        if (!P.make_device(l)) {
            write(ipc::encode_error(MSIX_UI_IPC_ERR_ADAPTER_MISMATCH, "adapter not found"));
            return;
        }
        msix_ui_ipc_hello_ack a{};
        a.version = mode(L"bad-version") ? 0x0200 : MSIX_UI_IPC_VERSION;
        a.ui_pid = GetCurrentProcessId() + (mode(L"bad-pid") ? 4u : 0u);
        std::memcpy(a.nonce, h.nonce, sizeof(a.nonce));
        if (mode(L"bad-nonce"))
            a.nonce[0] ^= 0xFF;
        a.capabilities = MSIX_UI_IPC_CAP_OFFSCREEN_FRAMES | MSIX_UI_IPC_CAP_SHARED_TEXTURE_FRAMES |
                         MSIX_UI_IPC_CAP_TRANSPARENCY | MSIX_UI_IPC_CAP_MOUSE_INJECTION |
                         (mode(L"missing-caps") ? 0u : MSIX_UI_IPC_CAP_KEYBOARD_INJECTION);
        a.max_views = h.max_views;
        const std::string_view name = "synthetic-ui-peer (SIMULATED, not CEF)";
        a.engine_name_size = static_cast<std::uint32_t>(name.size());
        write(ipc::encode(MSIX_UI_IPC_HELLO_ACK, a, {ipc::bytes_of(name)}));
        g_ready = true;
        if (mode(L"crash") && g_arg == 0)
            TerminateProcess(GetCurrentProcess(), 3);
        if (mode(L"unknown-type")) {
            msix_ui_ipc_header x{0, 99, MSIX_UI_IPC_VERSION};
            write_raw(&x, sizeof(x));
        }
        if (mode(L"oversize")) {
            msix_ui_ipc_header x{70000, MSIX_UI_IPC_BRIDGE, MSIX_UI_IPC_VERSION};
            write_raw(&x, sizeof(x));
        }
        if (mode(L"wrong-direction"))
            write(ipc::encode(MSIX_UI_IPC_HELLO, h));
        return;
    }
    case MSIX_UI_IPC_VIEW_OPEN: {
        const auto o = d.as<msix_ui_ipc_view_open>();
        View v;
        v.id = P.next_view++;
        v.bounds = o.bounds;
        v.flags = o.flags;
        write(ipc::encode(MSIX_UI_IPC_VIEW_STATE, msix_ui_ipc_view_state{v.id, o.request, MSIX_UI_IPC_VIEW_LOADING, 0}));
        const std::string_view rid(reinterpret_cast<const char*>(d.tail.data()), o.resource_id_size);
        if (rid == "missing.resource") {
            write(ipc::encode(MSIX_UI_IPC_VIEW_STATE, msix_ui_ipc_view_state{v.id, o.request, MSIX_UI_IPC_VIEW_FAILED, -2}));
            return;
        }
        write(ipc::encode(MSIX_UI_IPC_VIEW_STATE, msix_ui_ipc_view_state{v.id, 0, MSIX_UI_IPC_VIEW_READY, 0}));
        P.views[v.id] = std::move(v);
        if (mode(L"no-gpu") && !g_software) // the GPU path delivers nothing on this machine (--arg: the error code)
            write(ipc::encode_error(g_arg, "no picture from the GPU"));
        if (mode(L"note"))
            write(ipc::encode_error(MSIX_UI_IPC_ERR_NOTE, "pages on a test adapter"));
        if (mode(L"no-read"))
            g_stop_reading = true;
        if (mode(L"malformed")) { // FRAME_READY that declares two dirty rectangles and carries none
            msix_ui_ipc_frame_ready f{};
            f.view = 1;
            f.dirty_count = 2;
            write(ipc::encode(MSIX_UI_IPC_FRAME_READY, f));
        }
        if (mode(L"unknown-view"))
            write(ipc::encode(MSIX_UI_IPC_CURSOR, msix_ui_ipc_cursor{999, 1}));
        if (mode(L"flood"))
            for (int i = 0; i < 300; ++i)
                P.bridge(P.next_view - 1, "{\"event\":\"flood\",\"i\":" + std::to_string(i) + "}");
        if (mode(L"error-flood")) // non-fatal ERRORs as fast as possible: each would be an event
            for (int i = 0; i < 6000; ++i)
                write(ipc::encode_error(MSIX_UI_IPC_ERR_ENGINE_FAILED, "noise"));
        if (mode(L"bad-utf8")) {
            const std::uint8_t bad[] = {'{', '"', 0xFF, 0xFE, '"', '}'};
            msix_ui_ipc_bridge b{P.next_view - 1, sizeof(bad)};
            write(ipc::encode(MSIX_UI_IPC_BRIDGE, b, {std::span<const std::uint8_t>(bad, sizeof(bad))}));
        }
        return;
    }
    case MSIX_UI_IPC_VIEW_SET: {
        const auto s = d.as<msix_ui_ipc_view_set>();
        auto it = P.views.find(s.view);
        if (it == P.views.end())
            return;
        const bool resized = it->second.bounds.width != s.bounds.width || it->second.bounds.height != s.bounds.height;
        it->second.bounds = s.bounds;
        it->second.flags = s.flags;
        if (resized)
            it->second.ring_wanted = true;
        return;
    }
    case MSIX_UI_IPC_VIEW_CLOSE: {
        const auto r = d.as<msix_ui_ipc_view_ref>();
        if (auto it = P.views.find(r.view); it != P.views.end()) {
            P.release_ring(it->second);
            P.views.erase(it);
        }
        write(ipc::encode(MSIX_UI_IPC_VIEW_STATE, msix_ui_ipc_view_state{r.view, 0, MSIX_UI_IPC_VIEW_CLOSED, 0}));
        return;
    }
    case MSIX_UI_IPC_RING_ACK: {
        const auto a = d.as<msix_ui_ipc_ring_ack>();
        if (auto it = P.views.find(a.view); it != P.views.end() && it->second.generation == a.generation)
            it->second.acked = a.generation;
        return;
    }
    case MSIX_UI_IPC_INPUT: {
        const auto in = d.as<msix_ui_ipc_input>();
        if (auto it = P.views.find(in.view); it != P.views.end())
            P.on_input(it->second, in,
                       std::string_view(reinterpret_cast<const char*>(d.tail.data()), d.tail.size()));
        return;
    }
    case MSIX_UI_IPC_FOCUS: {
        const auto f = d.as<msix_ui_ipc_view_ref>();
        if (P.focus != 0 && P.views.count(P.focus))
            P.bridge(P.focus, "{\"event\":\"focus\",\"focused\":false}");
        P.focus = f.view;
        if (P.focus != 0 && P.views.count(P.focus))
            P.bridge(P.focus, "{\"event\":\"focus\",\"focused\":true}");
        return;
    }
    case MSIX_UI_IPC_BRIDGE: {
        const auto b = d.as<msix_ui_ipc_bridge>();
        if (P.views.count(b.view))
            P.bridge(b.view, "{\"event\":\"echo\",\"data\":" +
                                 std::string(reinterpret_cast<const char*>(d.tail.data()), d.tail.size()) + "}");
        return;
    }
    case MSIX_UI_IPC_DEVICE_RESET: {
        const auto r = d.as<msix_ui_ipc_device_reset>();
        for (auto& [id, v] : P.views)
            P.release_ring(v);
        if (!P.make_device(LUID{r.adapter_luid_low, r.adapter_luid_high})) {
            write(ipc::encode_error(MSIX_UI_IPC_ERR_ADAPTER_MISMATCH, "adapter not found"));
            return;
        }
        for (auto& [id, v] : P.views) {
            v.ring_wanted = true;
            v.last_ring_ms = 0;
        }
        return;
    }
    case MSIX_UI_IPC_SHUTDOWN: ExitProcess(0);
    default: return; // SURFACE, REPAINT, ERROR: nothing to do here
    }
}

} // namespace

int wmain() {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::wstring k = argv[i], v = argv[i + 1];
        if (k == L"--ipc-in")
            g_in = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(std::wcstoull(v.c_str(), nullptr, 16)));
        else if (k == L"--ipc-out")
            g_out = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(std::wcstoull(v.c_str(), nullptr, 16)));
        else if (k == L"--frames")
            g_software = v == L"software";
        else if (k == L"--mode")
            g_mode = v;
        else if (k == L"--arg")
            g_arg = static_cast<unsigned>(std::wcstoul(v.c_str(), nullptr, 10));
    }
    std::wstring root;
    for (int i = 1; i + 1 < argc; i += 2)
        if (std::wstring_view(argv[i]) == L"--content-root")
            root = argv[i + 1];
    LocalFree(argv);
    if (!g_in || !g_out)
        return 2;
    if (!root.empty()) { // the CEF host's own check and answer, for a page called "still"
        std::filesystem::path out;
        std::string why, body;
        if (!valid_content_root(root, "page-still", {"still"}, L"C:\\Windows", out, why))
            why = "--content-root refused: " + why;
        else if (read_page_file(out / "still", "index.html", 1u << 20, body) != PageRead::ok)
            why = "index.html cannot be read";
        if (!why.empty()) {
            write(ipc::encode_error(MSIX_UI_IPC_ERR_ENGINE_FAILED, why));
            return 3;
        }
    }
    g_ui_tick = now_ms();
    std::thread(io_thread).detach();

    // UI thread: messages, then a frame for every view at ~60 Hz.
    for (;;) {
        std::deque<ipc::Bytes> work;
        {
            std::lock_guard lk(g_qm);
            work.swap(g_queue);
        }
        for (auto& m : work)
            handle(m);
        if (g_peer.device) {
            for (auto& [id, v] : g_peer.views) {
                if (v.ring_wanted)
                    g_peer.send_ring(v);
                else if (!mode(L"hang") && !(mode(L"no-gpu") && !g_software))
                    g_peer.draw(v);
            }
            if (mode(L"focus-spam"))
                for (auto& [id, v] : g_peer.views)
                    write(ipc::encode(MSIX_UI_IPC_FOCUS_REQUEST, msix_ui_ipc_view_ref{id, 0}));
        }
        g_ui_tick = now_ms();
        Sleep(16);
    }
}
