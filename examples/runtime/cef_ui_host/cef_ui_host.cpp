// CEF UI host (C004): the UI-host side of UI IPC 1.0 (docs/runtime/UI_IPC_PROTOCOL.md) around
// msix_ui's real browser runtime, msix::ui::Host with its CEF off-screen backend (pinned
// commit, built by src/runtime/cmake/PinnedMsixUi.cmake). msix_ui keeps ownership of the
// production UI host; this is the integration host agreed for C004.
//
//   msix_cef_ui_host --ipc-in <handle> --ipc-out <handle> [--domain <name>] [--resources a,b,c]
//                    [--content-root <dir>]
//
// Started by the game through msix::rt::ui::launch: AppContainer, private desktop, job. CEF's own
// sandbox cannot start inside an AppContainer, so it runs unsandboxed and every CEF process
// inherits the container and the job (one UI host = one trust domain; UI_ISOLATION_REPORT.md).
// Content: the resources in <exe dir>\ui (copied from the pinned resources), or, with
// --content-root, the resources in that folder instead (a page a game server sent, downloaded and
// verified by the game: SixM CLIENT_CONTENT.md). The page files, each resource's manifest.json and its
// api.json then come only from the content root; the first-party method tables (demo_api.json,
// game_api.json) still come from <exe dir>\ui. No URL navigation, no network (msix_ui's closed proxy).
//
// Page calls: msix_ui checks permissions and parameter schemas (from demo_api.json), then the host
// forwards the call to the GAME as a BRIDGE message {"t":"call",...}; the game answers
// {"t":"reply",...}. Game events arrive as {"t":"event",...}. The game owns all gameplay state.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "msix/runtime/ui_bridge/page_files.hpp"
#include "msix/runtime/ui_bridge/protocol.hpp"
#include "msix/ui/msix_ui.hpp"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "shell32.lib")

using Microsoft::WRL::ComPtr;
namespace ipc = msix::rt::ui::ipc;
namespace mui = msix::ui;
namespace json = msix::ui::json;

namespace {

// ---- pipe ------------------------------------------------------------------------------------

HANDLE g_in = nullptr, g_out = nullptr;
std::mutex g_write;
std::atomic<std::uint64_t> g_ui_tick{0};
std::atomic<bool> g_quit{false};
HANDLE g_wake = nullptr; // set when the I/O thread queued a message
std::mutex g_qm;
std::deque<ipc::Bytes> g_queue;
FILE* g_log = nullptr;

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

std::mutex g_log_m; // CEF's threads log too (engine_log)
void logf(const char* fmt, ...) {
    if (!g_log)
        return;
    std::lock_guard lk(g_log_m);
    va_list a;
    va_start(a, fmt);
    std::vfprintf(g_log, fmt, a);
    va_end(a);
    std::fputc('\n', g_log);
    std::fflush(g_log);
}

bool write(const ipc::Bytes& b) {
    std::lock_guard lk(g_write);
    const auto* p = b.data();
    std::size_t n = b.size();
    while (n > 0) {
        DWORD w = 0;
        if (!WriteFile(g_out, p, static_cast<DWORD>(n), &w, nullptr))
            return false;
        p += w;
        n -= w;
    }
    return true;
}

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

// I/O thread: validates every message; answers PING here (the UI thread may stall), queues the rest.
void io_thread() {
    std::vector<std::uint8_t> buf;
    for (;;) {
        msix_ui_ipc_header h{};
        if (!read_exact(&h, sizeof(h)))
            break;
        if (ipc::check_header(h) != 0)
            break;
        buf.resize(sizeof(h) + h.length);
        std::memcpy(buf.data(), &h, sizeof(h));
        if (h.length && !read_exact(buf.data() + sizeof(h), h.length))
            break;
        const auto d = ipc::decode(buf, ipc::Dir::to_ui);
        if (!d.ok()) {
            write(ipc::encode_error(d.error, d.what));
            break;
        }
        if (d.type == MSIX_UI_IPC_PING) {
            msix_ui_ipc_pong p{};
            p.seq = d.as<msix_ui_ipc_ping>().seq;
            p.ui_thread_age_ms = static_cast<std::uint32_t>(std::min<std::uint64_t>(now_ms() - g_ui_tick.load(), 0xFFFFFFFFu));
            write(ipc::encode(MSIX_UI_IPC_PONG, p));
            continue;
        }
        {
            std::lock_guard lk(g_qm);
            g_queue.push_back(buf);
        }
        SetEvent(g_wake);
    }
    g_quit = true; // the game closed the channel or broke the protocol
    SetEvent(g_wake);
}

// Command-line names (domains, resource ids) are ASCII; anything else becomes '?' (and fails lookup).
std::string ascii(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w)
        s += (c > 0x20 && c < 0x7F) ? static_cast<char>(c) : '?';
    return s;
}

std::filesystem::path exe_dir() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return std::filesystem::path(p).parent_path();
}

// The resources' files. msix_ui's own DirectoryContentProvider resolves paths with std::filesystem::weakly_canonical, which fails
// in an AppContainer on some Windows installations (page_files.hpp): every page would be blank there.
class PageFiles final : public mui::ContentProvider {
  public:
    explicit PageFiles(std::filesystem::path root) : root_(std::move(root)) {}
    mui::Result<mui::Content> load(std::string_view resource, std::string_view path) override try {
        mui::Content c;
        const auto r = msix::rt::ui::read_page_file(root_ / std::filesystem::path(resource), path, 32u << 20, c.body);
        if (r != msix::rt::ui::PageRead::ok) {
            const DWORD e = GetLastError();
            logf("page file %.*s/%.*s: %s (Windows error %lu)", static_cast<int>(resource.size()), resource.data(), static_cast<int>(path.size()),
                 path.data(), r == msix::rt::ui::PageRead::not_found ? "not found" : r == msix::rt::ui::PageRead::outside ? "outside its folder" :
                 r == msix::rt::ui::PageRead::too_large ? "too large" : "cannot be read", e);
            using E = mui::Errc;
            return mui::make_error(r == msix::rt::ui::PageRead::not_found ? E::not_found : r == msix::rt::ui::PageRead::outside ? E::permission_denied :
                                   r == msix::rt::ui::PageRead::too_large ? E::limit_exceeded : E::io_error);
        }
        c.mime_type = mui::mime_type_for(path);
        return c;
    } catch (const std::exception&) {
        return mui::make_error(mui::Errc::io_error);
    }

  private:
    std::filesystem::path root_;
};

std::string read_text(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

// ---- D3D: composing a view (and its popup) into a ring slot ----------------------------------

constexpr const char* kShader = R"(
cbuffer C : register(b0) { float4 rect; };
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    float2 t = float2(id & 1, id >> 1);
    V o; o.pos = float4(lerp(rect.x, rect.z, t.x), lerp(rect.y, rect.w, t.y), 0, 1); o.uv = t; return o;
}
Texture2D tex : register(t0);
SamplerState smp : register(s0);
float4 ps(V i) : SV_Target { return tex.Sample(smp, i.uv); }
)";

std::string hex(HRESULT hr) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08lX", static_cast<unsigned long>(hr));
    return b;
}
/// "AMD Radeon RX 7600 (1002:7480, driver 32.0)"
std::string describe(IDXGIAdapter* a) {
    DXGI_ADAPTER_DESC d{};
    if (!a || FAILED(a->GetDesc(&d)))
        return "unknown adapter";
    char name[128]{}, ids[96]{};
    WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof name - 1, nullptr, nullptr);
    LARGE_INTEGER v{};
    (void)a->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v);
    std::snprintf(ids, sizeof ids, " (%04X:%04X, driver %u.%u.%u.%u)", d.VendorId, d.DeviceId, HIWORD(v.HighPart),
                  LOWORD(v.HighPart), HIWORD(v.LowPart), LOWORD(v.LowPart));
    return name + std::string(ids);
}
constexpr UINT kNvidia = 0x10DE;
/// The adapter CEF's GPU process must be told to use, or 0 to leave it to Chromium (the system's first adapter). Pages
/// reach the game as textures, which open only on the adapter that made them. An NVIDIA card that is the first adapter
/// and a machine with one adapter are left as they are: Chromium already uses that one.
std::uint64_t adapter_for_cef(IDXGIFactory1* f, LUID game) {
    ComPtr<IDXGIAdapter1> a;
    std::uint32_t hardware = 0;
    bool first = false, nvidia = false;
    for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i, a.Reset()) {
        DXGI_ADAPTER_DESC1 d{};
        if (FAILED(a->GetDesc1(&d)))
            continue;
        if (d.AdapterLuid.LowPart == game.LowPart && d.AdapterLuid.HighPart == game.HighPart) {
            first = i == 0;
            nvidia = d.VendorId == kNvidia;
        }
        hardware += !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
    }
    if (first && (nvidia || hardware <= 1))
        return 0;
    return static_cast<std::uint64_t>(static_cast<std::uint32_t>(game.HighPart)) << 32 | game.LowPart;
}
/// Which adapter a shared texture opens on: the one CEF really rendered on.
std::string owner_of(IDXGIFactory1* f, HANDLE texture) {
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i, a.Reset()) {
        ComPtr<ID3D11Device> d;
        ComPtr<ID3D11Device1> d1;
        ComPtr<ID3D11Texture2D> t;
        const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        if (SUCCEEDED(D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl,
                                        1, D3D11_SDK_VERSION, &d, nullptr, nullptr)) &&
            SUCCEEDED(d.As(&d1)) && SUCCEEDED(d1->OpenSharedResource1(texture, IID_PPV_ARGS(&t))))
            return describe(a.Get());
    }
    return "no adapter of this machine";
}

struct Tex {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    int width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

struct View {
    mui::ViewId id = mui::invalid_view;
    std::uint32_t request = 0;
    msix_ui_ipc_rect bounds{};
    std::uint64_t generation = 0, acked = 0, seq = 0, last_ring_ms = 0, ring_retry_ms = 0;
    bool ring_wanted = true, solicited = true;
    std::uint32_t slots = 0, last_slot = 0xFFFFFFFF;
    ComPtr<ID3D11Texture2D> slot[3];
    ComPtr<ID3D11RenderTargetView> rtv[3];
    ComPtr<IDXGIKeyedMutex> km[3];
    HANDLE shared[3]{};
    bool published[3]{};
    Tex page, popup;
    bool popup_visible = false;
    mui::Rect popup_rect;
    bool has_page = false, dirty = false;
    mui::ViewState state = mui::ViewState::creating;
    std::string resource;
    bool visible = false, input = false;
    // A page that loaded but has no picture (HostWatch): since when it is ready and visible, and what was done about it.
    std::uint64_t waiting_since = 0, first_frame_ms = 0, opened_ms = 0;
    bool nudged = false, reported = false, measured = false;
    ComPtr<ID3D11Texture2D> probe;
};
constexpr std::uint64_t kRepaintAfterMs = 1000; // ready, visible, no frame: ask CEF once more
constexpr std::uint64_t kNoFramesAfterMs = 3000; // then give up on the GPU path (SixM closes a blank page after 4 s)
constexpr std::uint64_t kNoFramesNvidiaMs = 10000; // no such failure is known there: a slow start must not end the GPU path
constexpr std::uint64_t kMeasureAfterMs = 1000;  // after the first frame: how much of the page is drawn

class UiHost final : public mui::FrameSink, public mui::HostEvents, public mui::ScriptBridge {
public:
    std::string domain = "default";
    std::set<std::string> allowed_resources;
    bool software = false; ///< --frames software: pages painted without a GPU
    bool lose_frames = false;   ///< --frames lost (tests): as if the browser's GPU process delivered nothing
    bool first_adapter = false; ///< --adapter first (tests): leave the adapter to Chromium, like before
    /// --content-root: where the served resources' files, manifests and api.json come from (empty:
    /// <exe dir>\ui). Validated by valid_content_root before the host starts.
    std::filesystem::path content_root;
    [[nodiscard]] std::filesystem::path content_dir() const {
        return content_root.empty() ? exe_dir() / "ui" : content_root;
    }

    // ---- messages from the game (UI thread) ----
    void handle(const ipc::Bytes& m) {
        const auto d = ipc::decode(m, ipc::Dir::to_ui);
        switch (d.type) {
        case MSIX_UI_IPC_HELLO: return on_hello(d.as<msix_ui_ipc_hello>());
        case MSIX_UI_IPC_VIEW_OPEN: return on_open(d);
        case MSIX_UI_IPC_VIEW_SET: return on_set(d.as<msix_ui_ipc_view_set>());
        case MSIX_UI_IPC_VIEW_CLOSE: {
            const auto r = d.as<msix_ui_ipc_view_ref>();
            if (host_ && views_.count(r.view))
                (void)host_->close_view(r.view);
            return;
        }
        case MSIX_UI_IPC_RING_ACK: {
            const auto a = d.as<msix_ui_ipc_ring_ack>();
            if (auto it = views_.find(a.view); it != views_.end() && it->second.generation == a.generation) {
                it->second.acked = a.generation;
                if (it->second.seq == 0)
                    logf("view %u ring %llu accepted by the game", a.view, static_cast<unsigned long long>(a.generation));
                it->second.dirty = it->second.has_page;
                compose(it->second);
            }
            return;
        }
        case MSIX_UI_IPC_INPUT: return on_input(d);
        case MSIX_UI_IPC_FOCUS: {
            const auto f = d.as<msix_ui_ipc_view_ref>();
            if (!host_)
                return;
            if (f.view == 0)
                host_->clear_focus();
            else if (views_.count(f.view))
                (void)host_->focus(f.view);
            return;
        }
        case MSIX_UI_IPC_SURFACE: {
            const auto s = d.as<msix_ui_ipc_surface>();
            scale_ = s.scale;
            if (host_)
                for (auto& [id, v] : views_)
                    (void)host_->set_scale(id, scale_);
            return;
        }
        case MSIX_UI_IPC_REPAINT: {
            const auto r = d.as<msix_ui_ipc_view_ref>();
            if (host_)
                for (auto& [id, v] : views_)
                    if (r.view == 0 || r.view == id)
                        (void)host_->request_repaint(id);
            return;
        }
        case MSIX_UI_IPC_BRIDGE: return on_game_bridge(d);
        case MSIX_UI_IPC_DEVICE_RESET: {
            const auto r = d.as<msix_ui_ipc_device_reset>();
            for (auto& [id, v] : views_)
                release_ring(v);
            if (!make_device(LUID{r.adapter_luid_low, r.adapter_luid_high})) {
                write(ipc::encode_error(MSIX_UI_IPC_ERR_ADAPTER_MISMATCH, device_error_));
                return;
            }
            for (auto& [id, v] : views_) {
                v.ring_wanted = true;
                v.solicited = true;
                v.page = {};
                v.popup = {};
                v.probe.Reset();
                v.has_page = false;
                (void)host_->request_repaint(id);
            }
            return;
        }
        case MSIX_UI_IPC_SHUTDOWN: g_quit = true; return;
        default: return; // ERROR: nothing to do
        }
    }

    // Called from the main loop every tick: rings that are due.
    void tick() {
        for (auto& [id, v] : views_) {
            if (v.ring_wanted && device_)
                send_ring(v);
            watch(v);
            measure(v);
        }
    }

    /// A line for the game's log (the player's diagnostics bundle carries it; this process's own log is deleted with
    /// its container). Any thread. Held until HELLO_ACK: the game accepts nothing before it.
    void note(std::string text) {
        logf("%s", text.c_str());
        std::lock_guard lk(notes_m_);
        if (notes_sent_ >= 40)
            return;
        ++notes_sent_;
        if (acknowledged_)
            write(ipc::encode_error(MSIX_UI_IPC_ERR_NOTE, text));
        else
            held_notes_.push_back(std::move(text));
    }

    void shutdown() {
        if (host_) {
            host_->shutdown(std::chrono::milliseconds(3000));
            host_.reset();
        }
        for (auto& [id, v] : views_)
            release_ring(v);
    }

    // ---- msix::ui::FrameSink (UI thread) ----
    void on_frame(const mui::Frame& f) override {
        auto it = views_.find(f.view);
        if (it == views_.end() || !device_)
            return;
        View& v = it->second;
        if (lose_frames && !software)
            return;
        if (v.first_frame_ms == 0)
            v.first_frame_ms = now_ms();
        if (f.layer == mui::FrameLayer::popup) {
            if (f.width <= 0) {
                v.popup_visible = false;
            } else if (copy_frame(f, v, v.popup)) {
                v.popup_visible = true;
                v.popup_rect = f.popup_rect;
            }
        } else if (copy_frame(f, v, v.page)) {
            v.has_page = true;
        }
        v.dirty = true;
        compose(v);
        if (++frames_ <= 3 || frames_ % 600 == 0)
            logf("frame %llu: view %u %dx%d %s%s, ring %llu acked %llu, published seq %llu",
                 static_cast<unsigned long long>(frames_), f.view, f.width, f.height,
                 f.shared_texture ? "shared texture" : "pixels", f.layer == mui::FrameLayer::popup ? " (popup)" : "",
                 static_cast<unsigned long long>(v.generation), static_cast<unsigned long long>(v.acked),
                 static_cast<unsigned long long>(v.seq));
    }

    // ---- msix::ui::HostEvents (UI thread) ----
    void on_view_state(mui::ViewId id, mui::ViewState s) override {
        auto it = views_.find(id);
        if (it == views_.end())
            return;
        View& v = it->second;
        const mui::ViewState before = v.state;
        v.state = s;
        std::uint32_t wire = 0;
        switch (s) {
        case mui::ViewState::loading: wire = before == mui::ViewState::recovering ? MSIX_UI_IPC_VIEW_LOADING : 0; break;
        case mui::ViewState::ready: wire = MSIX_UI_IPC_VIEW_READY; break;
        case mui::ViewState::recovering: wire = MSIX_UI_IPC_VIEW_CRASHED; break;
        case mui::ViewState::failed: wire = MSIX_UI_IPC_VIEW_FAILED; break;
        case mui::ViewState::closed: wire = MSIX_UI_IPC_VIEW_CLOSED; break;
        default: break;
        }
        logf("view %u %s", id, mui::to_string(s));
        if (s != mui::ViewState::ready)
            v.waiting_since = 0;
        if (wire != 0)
            write(ipc::encode(MSIX_UI_IPC_VIEW_STATE, msix_ui_ipc_view_state{id, 0, wire, 0}));
        if (s == mui::ViewState::closed || s == mui::ViewState::failed) {
            release_ring(v);
            views_.erase(it);
        }
    }
    void on_view_failure(mui::ViewId id, mui::FailureKind k, bool recovering) override {
        const auto it = views_.find(id);
        note("page " + (it == views_.end() ? std::to_string(id) : it->second.resource) + ": " + mui::to_string(k) +
             (recovering ? ", loading it again" : ""));
    }
    void on_security_event(const mui::SecurityEvent& e) override {
        logf("security %u %s: %s", e.view, e.kind.c_str(), e.detail.c_str());
    }
    void on_cursor_shape(mui::ViewId id, mui::CursorShape shape) override {
        write(ipc::encode(MSIX_UI_IPC_CURSOR, msix_ui_ipc_cursor{id, static_cast<std::uint32_t>(shape)}));
    }
    // The game decides focus: forward the page's request and grant nothing here.
    bool on_focus_request(mui::ViewId id) override {
        write(ipc::encode(MSIX_UI_IPC_FOCUS_REQUEST, msix_ui_ipc_view_ref{id, 0}));
        return false;
    }

    // ---- msix::ui::ScriptBridge (UI thread): script.call -> the game ----
    void call(const mui::RequestInfo& r, std::string_view function, const json::Value& args,
              mui::Responder responder) override {
        forward(r, "script", function, "args", args, std::move(responder));
    }

private:
    std::unique_ptr<mui::Host> host_;
    ComPtr<ID3D11Device1> device_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11SamplerState> sampler_;
    ComPtr<ID3D11RasterizerState> raster_;
    ComPtr<ID3D11Buffer> cbuffer_;
    std::uint64_t cef_adapter_ = 0; ///< adapter_for_cef of the game's adapter
    std::map<mui::ViewId, View> views_;
    std::map<std::uint64_t, mui::Responder> pending_;
    std::uint64_t next_call_ = 1, next_gen_ = 1, frames_ = 0;
    float scale_ = 1.f;
    bool adapter_reported_ = false;
    std::string adapter_, device_error_ = "adapter not found"; ///< the game's adapter; why make_device failed
    std::mutex notes_m_;
    std::vector<std::string> held_notes_;
    int notes_sent_ = 0;
    bool nvidia_ = false;
    bool acknowledged_ = false;

    // A page that loaded and is visible always gets a first frame, even an empty one. None means the browser's GPU
    // process does not deliver (it crashed, or its driver does not work inside this container): the game restarts this
    // host with --frames software.
    /// The start of every line about a page's first picture: which page, the overlay's adapter, the browser's.
    std::string where(const View& v, const std::string& browser) const {
        return "page " + v.resource + ": overlay on " + adapter_ + ", browser on " + browser + ", ";
    }

    void watch(View& v) {
        if (v.first_frame_ms || v.state != mui::ViewState::ready || !v.visible) {
            v.waiting_since = 0;
            return;
        }
        const std::uint64_t t = now_ms();
        if (!v.waiting_since) {
            v.waiting_since = t;
            v.nudged = false;
        } else if (!v.nudged && t - v.waiting_since >= kRepaintAfterMs) {
            v.nudged = true;
            (void)host_->request_repaint(v.id);
        } else if (!v.reported && t - v.waiting_since >= (nvidia_ ? kNoFramesNvidiaMs : kNoFramesAfterMs)) {
            v.reported = true;
            const std::string text = where(v, software ? "the CPU" : cef_adapter_ ? "that adapter, as told" : "the first adapter, its own choice") +
                                     "no picture " + std::to_string((t - v.waiting_since) / 1000) + " s after loading";
            if (software)
                note(text);
            else
                write(ipc::encode_error(MSIX_UI_IPC_ERR_NO_FRAMES, text));
        }
    }

    // Once per page: how much of its picture is not transparent. A page the player calls blank although this says it is
    // drawn was lost after this process (the overlay window, the desktop's composition).
    void measure(View& v) {
        if (v.measured || v.seq == 0 || !device_ || !v.page.tex || now_ms() - v.first_frame_ms < kMeasureAfterMs)
            return;
        if (!v.probe) {
            D3D11_TEXTURE2D_DESC td{};
            v.page.tex->GetDesc(&td);
            td.Usage = D3D11_USAGE_STAGING;
            td.BindFlags = 0;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(device_->CreateTexture2D(&td, nullptr, &v.probe))) {
                v.measured = true;
                return;
            }
            ctx_->CopyResource(v.probe.Get(), v.page.tex.Get());
            ctx_->Flush();
            return;
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = ctx_->Map(v.probe.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
            return;
        if (SUCCEEDED(hr)) {
            D3D11_TEXTURE2D_DESC td{};
            v.probe->GetDesc(&td);
            std::uint64_t drawn = 0, all = 0;
            for (UINT y = 4; y < td.Height; y += 8)
                for (UINT x = 4; x < td.Width; x += 8, ++all)
                    drawn += static_cast<const std::uint8_t*>(m.pData)[static_cast<std::size_t>(y) * m.RowPitch + x * 4 + 3] != 0;
            ctx_->Unmap(v.probe.Get(), 0);
            // Not the CPU: its texture opened on the overlay's adapter, so the browser is there too.
            note(where(v, software ? "the CPU" : "the same") + "first picture after " +
                 std::to_string(v.first_frame_ms - v.opened_ms) + " ms, " + std::to_string(td.Width) + "x" +
                 std::to_string(td.Height) + ", " + std::to_string(all ? drawn * 100 / all : 0) + "% drawn");
        }
        v.measured = true;
        v.probe.Reset();
    }

    bool make_device(LUID l) {
        ctx_.Reset();
        device_.Reset();
        vs_.Reset();
        ps_.Reset();
        ComPtr<IDXGIFactory4> f;
        ComPtr<IDXGIAdapter> a;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) || FAILED(f->EnumAdapterByLuid(l, IID_PPV_ARGS(&a)))) {
            device_error_ = "adapter not found";
            return false;
        }
        adapter_ = describe(a.Get());
        DXGI_ADAPTER_DESC ad{};
        nvidia_ = SUCCEEDED(a->GetDesc(&ad)) && ad.VendorId == kNvidia;
        device_error_ = "no graphics device on " + adapter_;
        adapter_reported_ = false;
        cef_adapter_ = first_adapter ? 0 : adapter_for_cef(f.Get(), l);
        const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        ComPtr<ID3D11Device> dev;
        if (FAILED(D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1,
                                     D3D11_SDK_VERSION, &dev, nullptr, &ctx_)) ||
            FAILED(dev.As(&device_)))
            return false;
        ComPtr<ID3DBlob> vb, pb;
        if (FAILED(D3DCompile(kShader, std::strlen(kShader), "compose", nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vb, nullptr)) ||
            FAILED(D3DCompile(kShader, std::strlen(kShader), "compose", nullptr, nullptr, "ps", "ps_4_0", 0, 0, &pb, nullptr)) ||
            FAILED(device_->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs_)) ||
            FAILED(device_->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps_)))
            return false;
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = 16;
        cb.Usage = D3D11_USAGE_DYNAMIC;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        return SUCCEEDED(device_->CreateSamplerState(&sd, &sampler_)) &&
               SUCCEEDED(device_->CreateRasterizerState(&rd, &raster_)) &&
               SUCCEEDED(device_->CreateBuffer(&cb, nullptr, &cbuffer_));
    }

    void on_hello(const msix_ui_ipc_hello& h) {
        if (host_)
            return;
        if (!make_device(LUID{h.adapter_luid_low, h.adapter_luid_high})) {
            write(ipc::encode_error(MSIX_UI_IPC_ERR_ADAPTER_MISMATCH, device_error_));
            g_quit = true;
            return;
        }
        scale_ = h.scale;
        mui::HostConfig cfg;
        cfg.render_mode = mui::RenderMode::offscreen_frames;
        cfg.frame_sink = this;
        cfg.content = std::make_shared<PageFiles>(content_dir());
        cfg.allow_unsandboxed_engine = true; // CEF's sandbox cannot start in an AppContainer (B, 6b41e1c)
        cfg.persistent_storage = false;      // nothing a page stores survives the session
        cfg.max_views = h.max_views;
        cfg.software_frames = software;
        cfg.adapter_luid = software ? 0 : cef_adapter_;
        cfg.engine_log = [this](std::string_view line) {
            // The first start is expected; another one means the GPU process died.
            if (line.starts_with("GPU process start 1 ") || line == "GPU process start 1")
                logf("%.*s", static_cast<int>(line.size()), line.data());
            else
                note(std::string(line));
        };
        note("pages on " + adapter_ + ", " +
             (software ? "painted without a GPU" : cef_adapter_ ? "browser told to use that adapter" : "browser on the first adapter"));
        auto host = mui::Host::create(std::move(cfg), this);
        if (!host) {
            logf("Host::create: %s", host.error().message.c_str());
            write(ipc::encode_error(MSIX_UI_IPC_ERR_ENGINE_FAILED, host.error().message));
            g_quit = true;
            return;
        }
        host_ = std::move(host).value();
        register_resources();
        register_methods();
        host_->set_script_bridge(std::shared_ptr<mui::ScriptBridge>(this, [](mui::ScriptBridge*) {}));
        const auto caps = host_->capabilities();
        msix_ui_ipc_hello_ack a{};
        a.version = MSIX_UI_IPC_VERSION;
        a.ui_pid = GetCurrentProcessId();
        std::memcpy(a.nonce, h.nonce, sizeof(a.nonce));
        a.capabilities = mui::capability_bits(caps);
        a.max_views = h.max_views;
        std::string name = caps.engine + " " + caps.engine_version + " [" + domain + "]";
        if (name.size() > MSIX_UI_IPC_MAX_ENGINE_NAME)
            name.resize(MSIX_UI_IPC_MAX_ENGINE_NAME);
        a.engine_name_size = static_cast<std::uint32_t>(name.size());
        write(ipc::encode(MSIX_UI_IPC_HELLO_ACK, a, {ipc::bytes_of(name)}));
        {
            std::lock_guard lk(notes_m_);
            acknowledged_ = true;
            for (const auto& n : held_notes_)
                write(ipc::encode_error(MSIX_UI_IPC_ERR_NOTE, n));
            held_notes_.clear();
        }
        logf("session: %s, capabilities 0x%x", name.c_str(), a.capabilities);
    }

    void register_resources() {
        for (const auto& id : allowed_resources) {
            auto m = mui::parse_manifest_text(read_text(content_dir() / id / "manifest.json"));
            if (!m || m.value().id != id) {
                logf("resource %s: bad manifest", id.c_str());
                continue;
            }
            if (auto r = host_->register_resource(m.value()); !r)
                logf("resource %s: %s", id.c_str(), r.error().message.c_str());
        }
    }

    // App methods and their parameter schemas: demo_api.json, then the game's own
    // game_api.json (C012: the phone), then the api.json of each resource this host serves (community
    // methods, e.g. a taxi app's taxi.*). The first declaration of a name wins; a resource's api.json may
    // only add methods guarded by a permission (the game checks the resource's grants again, and refuses a
    // name declared earlier with another permission). msix_ui validates permissions and parameters before
    // the call is forwarded to the game. With --content-root a resource's api.json comes from there (a
    // server's page lists its resource's methods in it); the first-party tables never do.
    void register_methods() {
        register_method_file(exe_dir() / "ui" / "demo_api.json", false);
        register_method_file(exe_dir() / "ui" / "game_api.json", false);
        for (const auto& id : allowed_resources)
            register_method_file(content_dir() / id / "api.json", true);
        logf("%d app methods registered", methods_);
    }
    void register_method_file(const std::filesystem::path& file, bool resource_file) {
        std::error_code ec;
        if (!std::filesystem::exists(file, ec))
            return;
        auto api = json::parse(read_text(file), json::ParseLimits{64, 1u << 20, 4096});
        if (!api) {
            logf("%s: %s", file.filename().string().c_str(), api.error().message.c_str());
            return;
        }
        const json::Value* methods = api.value().find("methods");
        if (!methods || !methods->is_object())
            return;
        for (const auto& [name, def] : methods->as_object()) {
            if (registered_.count(name))
                continue; // first declaration wins
            mui::MethodOptions o;
            if (const json::Value* p = def.find("params"); p && !(p->is_object() && p->find("type") &&
                                                                  p->find("type")->is_string() &&
                                                                  p->find("type")->as_string() == "null")) {
                auto sc = mui::Schema::compile(*p);
                if (!sc) {
                    logf("method %s: bad params schema", name.c_str());
                    continue;
                }
                o.params = sc.value();
            }
            o.permission = def.get_string("permission", "");
            if (resource_file && o.permission.rfind("app.call:", 0) != 0) {
                logf("method %s (%s): a resource's method needs an app.call permission", name.c_str(),
                     file.parent_path().filename().string().c_str());
                continue;
            }
            // The game's own methods may wait for the player (a phone permission prompt, up to 50 s); msix_ui allows 60 s at most.
            const bool game_file = file.filename() == "game_api.json";
            o.timeout = std::chrono::milliseconds(game_file ? 60000 : resource_file ? 10000 : 5000);
            const std::string method = name;
            auto reg = host_->register_method(name, o, [this, method](const mui::RequestInfo& r, const json::Value& params,
                                                                      mui::Responder resp) {
                forward(r, "app", method, "params", params, std::move(resp));
            });
            if (!reg) {
                logf("method %s: %s", name.c_str(), reg.error().message.c_str());
            } else {
                registered_.insert(name);
                ++methods_;
            }
        }
    }
    std::set<std::string> registered_;
    int methods_ = 0;

    void forward(const mui::RequestInfo& r, const char* kind, std::string_view name, const char* field,
                 const json::Value& value, mui::Responder resp) {
        const std::uint64_t id = next_call_++;
        json::Value msg = json::Value::object({{"t", "call"}, {"id", static_cast<std::int64_t>(id)}, {"kind", kind},
                                               {"method", std::string(name)}, {"resource", r.resource_id}});
        msg.set(field, value);
        const std::string text = json::serialize(msg);
        if (text.size() > MSIX_UI_IPC_MAX_BRIDGE) {
            resp.reject("too_large", "request too large for the game channel");
            return;
        }
        logf("call %llu %s %.*s from view %u", static_cast<unsigned long long>(id), kind, static_cast<int>(name.size()),
             name.data(), r.view);
        pending_[id] = std::move(resp);
        if (pending_.size() > 256) // answered or timed out ones are swept here
            for (auto it = pending_.begin(); it != pending_.end();)
                it = it->second.pending() ? std::next(it) : pending_.erase(it);
        msix_ui_ipc_bridge b{r.view, static_cast<std::uint32_t>(text.size())};
        write(ipc::encode(MSIX_UI_IPC_BRIDGE, b, {ipc::bytes_of(text)}));
    }

    // Replies and events from the game. Shapes are checked; anything else is ignored.
    void on_game_bridge(const ipc::Decoded& d) {
        const auto b = d.as<msix_ui_ipc_bridge>();
        auto v = json::parse(std::string_view(reinterpret_cast<const char*>(d.tail.data()), d.tail.size()));
        if (!v || !v.value().is_object() || !host_)
            return;
        const json::Value& m = v.value();
        const std::string t = m.get_string("t", "");
        if (t == "reply") {
            const auto it = pending_.find(static_cast<std::uint64_t>(m.get_int("id", 0)));
            if (it == pending_.end())
                return;
            if (m.get_bool("ok", false)) {
                const json::Value* r = m.find("result");
                it->second.resolve(r ? *r : json::Value());
            } else {
                it->second.reject(m.get_string("code", "handler_failed"), m.get_string("message", ""));
            }
            pending_.erase(it);
        } else if (t == "event") {
            const json::Value* data = m.find("data");
            mui::EventTarget target;
            target.view = b.view;
            if (m.get_bool("script", false))
                (void)host_->emit_script_event(m.get_string("name", ""), data ? *data : json::Value(), target);
            else
                (void)host_->emit(m.get_string("name", ""), data ? *data : json::Value(), target);
        }
    }

    void on_open(const ipc::Decoded& d) {
        const auto o = d.as<msix_ui_ipc_view_open>();
        const char* t = reinterpret_cast<const char*>(d.tail.data());
        const std::string rid(t, o.resource_id_size);
        const std::string vname(t + o.resource_id_size, o.view_name_size);
        const std::string part(t + o.resource_id_size + o.view_name_size, o.partition_size);
        const std::string query(t + o.resource_id_size + o.view_name_size + o.partition_size, o.query_size);
        if (!host_ || !allowed_resources.count(rid)) {
            write(ipc::encode(MSIX_UI_IPC_VIEW_STATE, msix_ui_ipc_view_state{0, o.request, MSIX_UI_IPC_VIEW_FAILED, -1}));
            return;
        }
        mui::ViewConfig c;
        c.resource_id = rid;
        c.view_name = vname;
        c.partition = part.empty() ? "default" : part;
        c.query = query;
        c.bounds = {o.bounds.x, o.bounds.y, o.bounds.width, o.bounds.height};
        c.scale = scale_;
        c.visible = (o.flags & MSIX_UI_IPC_VIEW_VISIBLE) != 0;
        c.input_enabled = (o.flags & MSIX_UI_IPC_VIEW_INPUT) != 0;
        c.transparent = (o.flags & MSIX_UI_IPC_VIEW_TRANSPARENT) != 0;
        c.z_order = o.z;
        auto id = host_->create_view(c);
        if (!id) {
            logf("create_view %s: %s", rid.c_str(), id.error().message.c_str());
            write(ipc::encode(MSIX_UI_IPC_VIEW_STATE, msix_ui_ipc_view_state{0, o.request, MSIX_UI_IPC_VIEW_FAILED, -2}));
            return;
        }
        View& v = views_[id.value()];
        v.id = id.value();
        v.request = o.request;
        v.bounds = o.bounds;
        v.resource = rid;
        v.opened_ms = now_ms();
        v.visible = c.visible;
        v.input = c.input_enabled;
        write(ipc::encode(MSIX_UI_IPC_VIEW_STATE, msix_ui_ipc_view_state{v.id, o.request, MSIX_UI_IPC_VIEW_LOADING, 0}));
        logf("view %u opened: %s/%s", v.id, rid.c_str(), vname.c_str());
    }

    void on_set(const msix_ui_ipc_view_set& s) {
        auto it = views_.find(s.view);
        if (it == views_.end() || !host_)
            return;
        View& v = it->second;
        const bool resized = v.bounds.width != s.bounds.width || v.bounds.height != s.bounds.height;
        v.bounds = s.bounds;
        v.visible = (s.flags & MSIX_UI_IPC_VIEW_VISIBLE) != 0;
        v.input = (s.flags & MSIX_UI_IPC_VIEW_INPUT) != 0;
        (void)host_->set_bounds(s.view, {s.bounds.x, s.bounds.y, s.bounds.width, s.bounds.height});
        (void)host_->set_visible(s.view, (s.flags & MSIX_UI_IPC_VIEW_VISIBLE) != 0);
        (void)host_->set_input_enabled(s.view, (s.flags & MSIX_UI_IPC_VIEW_INPUT) != 0);
        (void)host_->set_z_order(s.view, s.z);
        if (resized) {
            v.ring_wanted = true;
            v.solicited = true;
        }
    }

    void on_input(const ipc::Decoded& d) {
        const auto in = d.as<msix_ui_ipc_input>();
        if (!host_ || !views_.count(in.view))
            return;
        if (in.kind >= 1 && in.kind <= 6) {
            mui::MouseEvent e;
            static const mui::MouseEventKind kinds[] = {mui::MouseEventKind::move, mui::MouseEventKind::down,
                                                        mui::MouseEventKind::up,   mui::MouseEventKind::wheel,
                                                        mui::MouseEventKind::hwheel, mui::MouseEventKind::leave};
            e.kind = kinds[in.kind - 1];
            e.button = in.button <= 5 ? static_cast<mui::MouseButton>(in.button) : mui::MouseButton::none;
            e.x = in.x;
            e.y = in.y;
            e.wheel_delta = in.wheel_delta;
            e.modifiers = in.modifiers;
            (void)host_->send_mouse(in.view, e);
        } else {
            mui::KeyEvent k;
            k.kind = in.kind == 7 ? mui::KeyEventKind::down : in.kind == 8 ? mui::KeyEventKind::up : mui::KeyEventKind::text;
            k.virtual_key = in.virtual_key;
            k.scan_code = in.scan_code;
            k.modifiers = in.modifiers;
            k.repeat = (in.flags & 1u) != 0;
            k.text.assign(reinterpret_cast<const char*>(d.tail.data()), d.tail.size());
            (void)host_->send_key(k);
        }
    }

    void release_ring(View& v) {
        for (int i = 0; i < 3; ++i) {
            if (v.shared[i])
                CloseHandle(v.shared[i]);
            v.shared[i] = nullptr;
            v.rtv[i].Reset();
            v.km[i].Reset();
            v.slot[i].Reset();
            v.published[i] = false;
        }
        v.slots = 0;
        v.last_slot = 0xFFFFFFFF;
    }

    void send_ring(View& v) {
        if (now_ms() < v.ring_retry_ms || (!v.solicited && now_ms() - v.last_ring_ms < 110))
            return;
        release_ring(v);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(v.bounds.width);
        td.Height = static_cast<UINT>(v.bounds.height);
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        std::uint64_t values[3]{};
        v.slots = 3;
        for (std::uint32_t i = 0; i < v.slots; ++i) {
            ComPtr<IDXGIResource1> r;
            HRESULT hr = S_OK;
            if (FAILED(hr = device_->CreateTexture2D(&td, nullptr, &v.slot[i])) || FAILED(hr = v.slot[i].As(&r)) ||
                FAILED(hr = r->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr,
                                                  &v.shared[i])) ||
                FAILED(hr = v.slot[i].As(&v.km[i])) ||
                FAILED(hr = device_->CreateRenderTargetView(v.slot[i].Get(), nullptr, &v.rtv[i]))) {
                write(ipc::encode_error(MSIX_UI_IPC_ERR_RING_FAILED,
                                        "no shared picture for page " + v.resource + ": " + hex(hr) + ", device " +
                                            hex(device_->GetDeviceRemovedReason()) + ", " + adapter_));
                release_ring(v);
                v.ring_retry_ms = now_ms() + 1000; // tick() runs about 60 times a second
                return;
            }
            values[i] = reinterpret_cast<std::uintptr_t>(v.shared[i]);
        }
        msix_ui_ipc_ring r{};
        r.view = v.id;
        r.slot_count = v.slots;
        r.generation = v.generation = next_gen_++;
        r.width = td.Width;
        r.height = td.Height;
        r.dxgi_format = 87;
        write(ipc::encode(MSIX_UI_IPC_RING, r,
                          {std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(values),
                                                         v.slots * sizeof(std::uint64_t))}));
        v.last_ring_ms = now_ms();
        v.ring_wanted = v.solicited = false;
    }

    // Copies a CEF frame into a private texture of the producer's format (BGRA or RGBA).
    bool copy_frame(const mui::Frame& f, const View& v, Tex& t) {
        const DXGI_FORMAT fmt = f.format == mui::FrameFormat::rgba8_premultiplied ? DXGI_FORMAT_R8G8B8A8_UNORM
                                                                                  : DXGI_FORMAT_B8G8R8A8_UNORM;
        ComPtr<ID3D11Texture2D> src;
        int w = f.width, h = f.height;
        DXGI_FORMAT want = fmt;
        if (f.shared_texture) {
            if (const HRESULT hr = device_->OpenSharedResource1(static_cast<HANDLE>(f.shared_texture), IID_PPV_ARGS(&src));
                FAILED(hr)) {
                // CEF's GPU process rendered on another adapter than the game's: no shared texture crosses adapters.
                // Reported once; the game restarts this host with --frames software (UI_IPC_PROTOCOL §5).
                if (!adapter_reported_) {
                    adapter_reported_ = true;
                    ComPtr<IDXGIFactory1> factory;
                    const std::string owner = SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))
                                                  ? owner_of(factory.Get(), static_cast<HANDLE>(f.shared_texture))
                                                  : "unknown";
                    const std::string text = where(v, owner) + "no picture (" + hex(hr) + ")";
                    logf("%s", text.c_str());
                    write(ipc::encode_error(MSIX_UI_IPC_ERR_ADAPTER_MISMATCH, text));
                }
                return false;
            }
            D3D11_TEXTURE2D_DESC sd{};
            src->GetDesc(&sd);
            w = static_cast<int>(sd.Width); // the texture's own size (B: may differ during a resize)
            h = static_cast<int>(sd.Height);
            want = sd.Format;
        }
        if (w <= 0 || h <= 0)
            return false;
        if (!t.tex || t.width != w || t.height != h || t.format != want) {
            t = {};
            D3D11_TEXTURE2D_DESC td{};
            td.Width = static_cast<UINT>(w);
            td.Height = static_cast<UINT>(h);
            td.MipLevels = td.ArraySize = 1;
            td.Format = want;
            td.SampleDesc.Count = 1;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(device_->CreateTexture2D(&td, nullptr, &t.tex)) ||
                FAILED(device_->CreateShaderResourceView(t.tex.Get(), nullptr, &t.srv)))
                return false;
            t.width = w;
            t.height = h;
            t.format = want;
        }
        if (src) {
            ctx_->CopyResource(t.tex.Get(), src.Get());
            // CEF reuses its texture once this returns. Unflushed, the copy of a page's first frame waits for the ring's
            // acknowledgement and may read the texture after that.
            ctx_->Flush();
        } else if (f.pixels)
            ctx_->UpdateSubresource(t.tex.Get(), 0, nullptr, f.pixels, static_cast<UINT>(f.stride), 0);
        else
            return false;
        return true;
    }

    void draw(const Tex& t, int x, int y, UINT rw, UINT rh) {
        const float r[4] = {static_cast<float>(x) / rw * 2.f - 1.f, 1.f - static_cast<float>(y) / rh * 2.f,
                            static_cast<float>(x + t.width) / rw * 2.f - 1.f, 1.f - static_cast<float>(y + t.height) / rh * 2.f};
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx_->Map(cbuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return;
        std::memcpy(m.pData, r, sizeof(r));
        ctx_->Unmap(cbuffer_.Get(), 0);
        ID3D11ShaderResourceView* srv = t.srv.Get();
        ctx_->PSSetShaderResources(0, 1, &srv);
        ctx_->Draw(4, 0);
    }

    // Writes the page (and an open popup) into a ring slot: never the most recently published
    // one; a published slot the game never took is reclaimed (UI_IPC_PROTOCOL §5).
    void compose(View& v) {
        if (!v.dirty || !v.has_page || v.slots == 0 || v.acked != v.generation || v.generation == 0)
            return;
        std::uint32_t slot = 0xFFFFFFFF;
        for (std::uint32_t k = 1; k <= v.slots && slot == 0xFFFFFFFF; ++k) {
            const std::uint32_t i = v.last_slot == 0xFFFFFFFF ? k - 1 : (v.last_slot + k) % v.slots;
            if (i == v.last_slot)
                continue;
            HRESULT hr = v.km[i]->AcquireSync(0, 4);
            if (hr != S_OK && v.published[i])
                hr = v.km[i]->AcquireSync(1, 0);
            if (hr == S_OK)
                slot = i;
        }
        if (slot == 0xFFFFFFFF)
            return; // next frame
        const UINT rw = static_cast<UINT>(v.bounds.width), rh = static_cast<UINT>(v.bounds.height);
        const float clear[4] = {0, 0, 0, 0};
        ctx_->ClearRenderTargetView(v.rtv[slot].Get(), clear);
        ctx_->OMSetRenderTargets(1, v.rtv[slot].GetAddressOf(), nullptr);
        ctx_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF); // premultiplied pixels copied as they are
        D3D11_VIEWPORT vp{0, 0, static_cast<float>(rw), static_cast<float>(rh), 0, 1};
        ctx_->RSSetViewports(1, &vp);
        ctx_->RSSetState(raster_.Get());
        ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx_->IASetInputLayout(nullptr);
        ctx_->VSSetShader(vs_.Get(), nullptr, 0);
        ctx_->PSSetShader(ps_.Get(), nullptr, 0);
        ctx_->VSSetConstantBuffers(0, 1, cbuffer_.GetAddressOf());
        ctx_->PSSetSamplers(0, 1, sampler_.GetAddressOf());
        draw(v.page, 0, 0, rw, rh);
        if (v.popup_visible && v.popup.tex)
            draw(v.popup, v.popup_rect.x, v.popup_rect.y, rw, rh);
        ID3D11ShaderResourceView* none = nullptr;
        ctx_->PSSetShaderResources(0, 1, &none);
        ctx_->OMSetRenderTargets(0, nullptr, nullptr);
        v.km[slot]->ReleaseSync(1);
        v.published[slot] = true;
        v.last_slot = slot;
        v.dirty = false;
        msix_ui_ipc_frame_ready fr{};
        fr.view = v.id;
        fr.slot = slot;
        fr.generation = v.generation;
        fr.seq = ++v.seq;
        write(ipc::encode(MSIX_UI_IPC_FRAME_READY, fr));
    }
};

} // namespace

int run() {
    // CEF starts its renderer, GPU and utility processes from this executable: they run here.
    // CEF's own sandbox is off (it cannot start inside an AppContainer); every child inherits the
    // AppContainer, the private desktop and the job.
    if (const int sub = mui::run_engine_subprocess(nullptr); sub >= 0)
        return sub;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);

    UiHost host;
    std::wstring content_root_arg;
    bool content_root_given = false;
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::wstring k = argv[i], v = argv[i + 1];
        if (k == L"--ipc-in")
            g_in = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(std::wcstoull(v.c_str(), nullptr, 16)));
        else if (k == L"--ipc-out")
            g_out = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(std::wcstoull(v.c_str(), nullptr, 16)));
        else if (k == L"--frames")
            host.software = v == L"software" || host.software, host.lose_frames = v == L"lost" || host.lose_frames;
        else if (k == L"--adapter")
            host.first_adapter = v == L"first";
        else if (k == L"--domain")
            host.domain = ascii(v);
        else if (k == L"--content-root") {
            content_root_arg = v;
            content_root_given = true;
        }
        else if (k == L"--resources") {
            const std::string s = ascii(v);
            for (std::size_t p = 0; p <= s.size();) {
                const std::size_t e = std::min(s.find(',', p), s.size());
                if (e > p)
                    host.allowed_resources.insert(s.substr(p, e - p));
                p = e + 1;
            }
        }
    }
    // A trailing --content-root without a folder is refused, never ignored.
    if (argc >= 2 && argc % 2 == 0 && std::wstring(argv[argc - 1]) == L"--content-root")
        content_root_given = true;
    LocalFree(argv);
    // Diagnostics go to the container's own temp folder (the AppContainer can write nowhere else).
    wchar_t tmp[MAX_PATH];
    if (g_in && g_out)
        if (GetTempPathW(MAX_PATH, tmp)) {
            const auto p = std::filesystem::path(tmp) / (L"msix_cef_ui_host_" + std::to_wstring(GetCurrentProcessId()) + L".log");
            _wfopen_s(&g_log, p.c_str(), L"w");
        }
    // Exit codes before the session: 3 = --content-root refused, 2 = no IPC handles (the
    // runtime.ui.content_root test runs the host without a game and reads them).
    if (content_root_given) {
        std::string why;
        if (!msix::rt::ui::valid_content_root(content_root_arg, host.domain, host.allowed_resources, exe_dir(), host.content_root, why)) {
            logf("--content-root refused: %s", why.c_str());
            if (g_out) // the game's log says why (bridge.cpp: an error instead of HELLO_ACK)
                write(ipc::encode_error(MSIX_UI_IPC_ERR_ENGINE_FAILED, "--content-root refused: " + why));
            if (g_log)
                std::fclose(g_log);
            return 3;
        }
        logf("content root: %s", ascii(host.content_root.wstring()).c_str());
    }
    if (!g_in || !g_out) {
        if (g_log)
            std::fclose(g_log);
        return 2;
    }
    logf("msix_cef_ui_host: domain %s, %zu resources", host.domain.c_str(), host.allowed_resources.size());

    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_ui_tick = now_ms();
    std::thread(io_thread).detach();

    // UI thread: CEF needs a message-pumping thread; game messages are handled between messages.
    while (!g_quit) {
        MsgWaitForMultipleObjects(1, &g_wake, FALSE, 16, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        std::deque<ipc::Bytes> work;
        {
            std::lock_guard lk(g_qm);
            work.swap(g_queue);
        }
        for (auto& m : work)
            host.handle(m);
        host.tick();
        g_ui_tick = now_ms();
    }
    logf("shutting down");
    host.shutdown();
    mui::shutdown_engine_process();
    if (g_log)
        std::fclose(g_log);
    return 0;
}

// Windows subsystem: neither this process nor the CEF processes it starts ever owns a console.
int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) { return run(); }
