// MSix UI bridge, application side (see bridge.hpp, UI_IPC_PROTOCOL.md).
#include <cstdio>
#include "msix/runtime/ui_bridge/bridge.hpp"

#include "msix/runtime/ui_bridge/protocol.hpp"

#include <bcrypt.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <utility>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxgi.lib")

namespace msix::rt::ui {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

namespace {

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
}

std::wstring hex_handle(HANDLE h) {
    wchar_t b[32];
    swprintf_s(b, L"%llx", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(h)));
    return b;
}

std::string sanitize(std::span<const std::uint8_t> t) {
    std::string s;
    for (auto c : t)
        s += (c < 0x20 || c == 0x7F) ? '?' : static_cast<char>(c);
    return s;
}

bool valid_utf8(std::span<const std::uint8_t> s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        const std::uint8_t c = s[i];
        std::size_t n = 0;
        if (c < 0x80)
            n = 0;
        else if (c >= 0xC2 && c <= 0xDF)
            n = 1;
        else if ((c & 0xF0) == 0xE0)
            n = 2;
        else if (c >= 0xF0 && c <= 0xF4)
            n = 3;
        else
            return false;
        if (n > s.size() - i - 1)
            return false;
        for (std::size_t k = 1; k <= n; ++k)
            if ((s[i + k] & 0xC0) != 0x80)
                return false;
        if (n >= 2) { // overlong forms, surrogates, above U+10FFFF
            const std::uint8_t c1 = s[i + 1];
            if ((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 >= 0xA0) || (c == 0xF0 && c1 < 0x90) ||
                (c == 0xF4 && c1 >= 0x90))
                return false;
        }
        i += n + 1;
    }
    return true;
}

// The same rule the UI host applies (protocol.cpp rect_ok): position and size within the extent,
// so sums like x + width cannot overflow and the host never has to refuse the game's layout.
bool layout_ok(const ViewLayout& l) noexcept {
    const auto lim = static_cast<std::int32_t>(MSIX_UI_IPC_MAX_EXTENT);
    const auto& r = l.bounds;
    return r.width >= 1 && r.height >= 1 && r.width <= lim && r.height <= lim && r.x >= -lim && r.x <= lim &&
           r.y >= -lim && r.y <= lim &&
           (l.flags & ~(MSIX_UI_IPC_VIEW_VISIBLE | MSIX_UI_IPC_VIEW_INPUT | MSIX_UI_IPC_VIEW_TRANSPARENT)) == 0;
}

// A view is drawn on its rectangle, or (C012, mode.x = 1) on a quad given by its four corners in clip space
// with projective weights: the texture coordinates are interpolated as (u*q, v*q, q) and divided per pixel,
// which is perspective-correct for any convex quad (a phone screen held at an angle).
constexpr const char* kShader = R"(
cbuffer C : register(b0) { float4 rect; float4 p01; float4 p23; float4 qw; float4 mode; };
struct V { float4 pos : SV_Position; float3 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    float2 t = float2(id & 1, id >> 1);
    V o;
    if (mode.x > 0.5) {
        float2 p = id == 0 ? p01.xy : (id == 1 ? p01.zw : (id == 2 ? p23.xy : p23.zw));
        float q = id == 0 ? qw.x : (id == 1 ? qw.y : (id == 2 ? qw.z : qw.w));
        o.pos = float4(p, 0, 1);
        o.uv = float3(t * q, q);
    } else {
        o.pos = float4(lerp(rect.x, rect.z, t.x), lerp(rect.y, rect.w, t.y), 0, 1);
        o.uv = float3(t, 1);
    }
    return o;
}
Texture2D tex : register(t0);
SamplerState smp : register(s0);
float4 ps(V i) : SV_Target { return tex.Sample(smp, i.uv.xy / i.uv.z); }
)";

} // namespace

LUID adapter_luid(ID3D11Device* device) noexcept {
    LUID l{};
    ComPtr<IDXGIDevice> dx;
    ComPtr<IDXGIAdapter> ad;
    DXGI_ADAPTER_DESC d{};
    if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dx))) && SUCCEEDED(dx->GetAdapter(&ad)) &&
        SUCCEEDED(ad->GetDesc(&d)))
        l = d.AdapterLuid;
    return l;
}

// ---- session: one UI-host process and its two pipes ----------------------------------------

struct Out {
    ipc::Bytes bytes;
    std::uint16_t type = 0;
    std::uint32_t view = 0;
    bool mouse_move = false;
};

struct Session {
    std::uint64_t serial = 0;
    bool software = false; ///< started with --frames software
    LUID luid{};           ///< the adapter HELLO named
    Launched process;
    HANDLE read = nullptr, write = nullptr; // game ends
    std::uint8_t nonce[16]{};
    std::thread reader, writer;

    std::mutex qm;
    std::condition_variable qcv;
    std::deque<Out> queue;
    std::size_t queued_bytes = 0;
    bool closing = false;
    std::atomic<std::uint64_t> write_started{0}; // ms; 0 when no write is in progress
    std::atomic<bool> reader_done{false}, writer_done{false};

    std::atomic<bool> dead{false};
    std::mutex dm;
    std::string death_reason;
    std::uint32_t death_code = 0;

    void die(std::string reason, std::uint32_t code) {
        {
            std::lock_guard lk(dm);
            if (dead.exchange(true))
                return;
            death_reason = std::move(reason);
            death_code = code;
        }
        process.kill_async(); // breaks both pipes: the bridge threads return
        {
            std::lock_guard lk(qm);
            closing = true;
        }
        qcv.notify_all();
    }
};

// Why a UI host's channel closed, for the game's log (0.2.43, a server owner's report: a page's host "closed the
// channel" five times with no Windows error entry): the host's exit code when it has exited within 300 ms, else that it
// is still running (the pipe broke first).
inline std::string exit_note(const Session& s) {
    if (!s.process.wait(300)) return " (the UI host is still running)";
    char buf[64];
    std::snprintf(buf, sizeof buf, " (exit code %lu, 0x%08lX)", static_cast<unsigned long>(s.process.exit_code()),
                  static_cast<unsigned long>(s.process.exit_code()));
    return buf;
}
// Set once a page of this process could not come from the browser's GPU process: every UI host started afterwards
// paints without a GPU, so the player waits for that discovery once and not on every page.
std::atomic<bool> g_software_frames{false};

inline std::string closed_reason(const Session& s) { return "UI host closed the channel" + exit_note(s); }


// ---- implementation ---------------------------------------------------------------------------

struct UiBridge::Impl {
    explicit Impl(BridgeConfig c) : cfg(std::move(c)) {}

    BridgeConfig cfg;
    std::vector<std::thread> teardowns; ///< stop_async(): sessions still shutting down (under m)
    BridgeStats stats;

    mutable std::mutex m;
    enum class S { idle, handshake, ready, lost, given_up } state = S::idle;
    std::unique_ptr<Session> session;
    std::uint64_t serial = 0;
    LUID luid{};
    std::optional<LUID> device_luid; ///< the adapter of the device that draws now
    std::uint32_t surface_w = 1, surface_h = 1;
    float scale = 1.f;
    std::uint64_t hello_deadline = 0, last_ping = 0, last_pong = 0, ping_seq = 0, pong_wanted = 0;
    std::deque<std::uint64_t> starts;
    std::uint64_t restart_at = 0;
    std::uint32_t backoff = 0;
    bool software_next = false;     ///< this bridge's next hosts paint without a GPU
    bool restart_at_once = false;   ///< the session ended to change how it paints: no back-off, not counted as a crash
    std::uint64_t gave_up_at = 0;

    struct PendingRing {
        std::uint64_t generation = 0;
        std::uint32_t width = 0, height = 0;
        std::vector<HANDLE> handles; // duplicated into this process; owned (closed on every path)
        PendingRing() = default;
        PendingRing(const PendingRing&) = delete;
        PendingRing& operator=(const PendingRing&) = delete;
        PendingRing(PendingRing&& o) noexcept
            : generation(o.generation), width(o.width), height(o.height), handles(std::move(o.handles)) {
            o.handles.clear();
        }
        PendingRing& operator=(PendingRing&& o) noexcept {
            if (this != &o) {
                close();
                generation = o.generation;
                width = o.width;
                height = o.height;
                handles = std::move(o.handles);
                o.handles.clear();
            }
            return *this;
        }
        ~PendingRing() { close(); }
        void close() {
            for (HANDLE h : handles)
                if (h)
                    CloseHandle(h);
            handles.clear();
        }
    };
    struct View {
        ViewId id = 0;
        ViewSpec spec;
        ViewState state = ViewState::opening;
        std::uint32_t ui = 0, request = 0;
        std::deque<std::pair<std::uint32_t, std::uint32_t>> sizes; // sizes sent, newest last
        std::uint64_t last_ring_gen = 0, last_ring_ms = 0;
        bool ring_credit = false; // the game asked for a new ring (open, resize, device reset)
        std::uint64_t acked_gen = 0;
        std::uint32_t acked_slots = 0;
        PendingRing pending;
        bool has_pending = false;
        std::uint64_t frame_gen = 0, frame_seq = 0;
        std::uint32_t frame_slot = 0;
        std::optional<Quad> quad; ///< C012: drawn on this quad instead of its bounds (game side only)
        std::uint32_t cursor = MSIX_UI_IPC_CURSOR_POINTER;
        std::uint64_t rate_window = 0;
        std::uint32_t rate_msgs = 0, rate_bytes = 0;
    };
    std::map<ViewId, View> views;
    std::map<std::uint32_t, ViewId> by_ui, by_request;
    std::set<std::uint32_t> closing_ui; // UI ids the game closed; late messages are ignored
    ViewId next_id = 1;
    std::uint32_t next_request = 1;

    std::vector<Event> events;
    ViewId focus = 0, hovered = 0, pressed = 0;
    std::uint32_t cursor_shape = kGameCursor;
    bool escape_down = false;

    // Render thread only.
    struct RenderView {
        std::uint64_t session = 0, generation = 0;
        std::uint32_t width = 0, height = 0, slots = 0;
        ComPtr<ID3D11Texture2D> slot[MSIX_UI_IPC_MAX_RING];
        ComPtr<IDXGIKeyedMutex> mutex[MSIX_UI_IPC_MAX_RING];
        ComPtr<ID3D11Texture2D> copy;
        ComPtr<ID3D11ShaderResourceView> srv;
        std::uint64_t shown_seq = 0;
        bool has_frame = false;
        int missed = 0; ///< tries for the first picture
    };
    std::map<ViewId, RenderView> rviews;
    ComPtr<ID3D11Device1> device;
    ComPtr<ID3DDeviceContextState> ctx_state;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11Buffer> cbuffer;
    std::map<ViewId, ViewInfo> rinfo; // render-side facts for views(); guarded by m

    // Inbound flood control (m held): every message the UI host sends costs the reader a lock.
    static constexpr std::uint32_t kMaxInboundPerSecond = 4000; // 16 views x 120 frames + control
    static constexpr std::size_t kMaxEvents = 4096;              // undelivered events (pump not called)
    static constexpr std::size_t kMaxQueuedBytes = 8u << 20;     // game -> UI bytes not yet written
    std::uint64_t in_window = 0;
    std::uint32_t in_count = 0;
    std::set<ViewId> pending_focus_requests; // coalesced until the next pump

    // ---- helpers (m held) ----
    void emit(Event e) {
        if (events.size() >= kMaxEvents) {
            if (session && !session->dead) {
                ++stats.protocol_errors;
                session->die("UI host produced more events than the game consumes", MSIX_UI_IPC_ERR_LIMIT);
            }
            if (e.kind != Event::Kind::host_lost && e.kind != Event::Kind::host_gave_up)
                return;
        }
        events.push_back(std::move(e));
    }

    void view_event(View& v, ViewState s) {
        v.state = s;
        Event e{Event::Kind::view_state};
        e.view = v.id;
        e.state = s;
        emit(std::move(e));
    }

    /// Queues a message on the current session. Control messages are never dropped (a hard cap
    /// ends the session); input and bridge messages follow the configured bounds.
    bool send(Out o) {
        if (!session || session->dead)
            return false;
        Session& s = *session;
        {
            std::lock_guard lk(s.qm);
            if (o.mouse_move && !s.queue.empty() && s.queue.back().mouse_move && s.queue.back().view == o.view) {
                s.queued_bytes = s.queued_bytes - s.queue.back().bytes.size() + o.bytes.size();
                s.queue.back() = std::move(o); // coalesce consecutive moves
                return true;
            }
            if (o.type == MSIX_UI_IPC_INPUT) {
                std::size_t n = 0;
                for (auto& q : s.queue)
                    n += q.type == MSIX_UI_IPC_INPUT;
                if (n >= cfg.max_queued_input) {
                    ++stats.input_dropped;
                    return false;
                }
            } else if (o.type == MSIX_UI_IPC_BRIDGE) {
                std::size_t n = 0;
                for (auto& q : s.queue)
                    n += q.type == MSIX_UI_IPC_BRIDGE && q.view == o.view;
                if (n >= cfg.max_queued_bridge_per_view)
                    return false;
            }
            if (s.queued_bytes + o.bytes.size() > kMaxQueuedBytes) {
                // A host that reads just enough to avoid the write-stall deadline: end it.
                s.closing = true;
                s.dead.store(true);
                {
                    std::lock_guard dl(s.dm);
                    s.death_reason = "UI host is not reading (outbound queue full)";
                    s.death_code = MSIX_UI_IPC_ERR_LIMIT;
                }
                s.process.kill_async();
                s.qcv.notify_all();
                return false;
            }
            s.queued_bytes += o.bytes.size();
            s.queue.push_back(std::move(o));
        }
        s.qcv.notify_one();
        return true;
    }

    template <typename T>
    bool send_msg(std::uint16_t type, const T& p, std::uint32_t view = 0,
                  std::initializer_list<std::span<const std::uint8_t>> tails = {}) {
        return send(Out{ipc::encode(type, p, tails), type, view, false});
    }

    void remember_size(View& v) {
        v.ring_credit = true;
        v.sizes.emplace_back(static_cast<std::uint32_t>(v.spec.layout.bounds.width),
                             static_cast<std::uint32_t>(v.spec.layout.bounds.height));
        while (v.sizes.size() > 8)
            v.sizes.pop_front();
    }

    void send_open(View& v) {
        v.request = next_request++;
        by_request[v.request] = v.id;
        msix_ui_ipc_view_open o{};
        o.request = v.request;
        o.flags = v.spec.layout.flags;
        o.bounds = v.spec.layout.bounds;
        o.z = v.spec.layout.z;
        o.resource_id_size = static_cast<std::uint16_t>(v.spec.resource_id.size());
        o.view_name_size = static_cast<std::uint16_t>(v.spec.view_name.size());
        o.partition_size = static_cast<std::uint16_t>(v.spec.partition.size());
        o.query_size = static_cast<std::uint32_t>(v.spec.query.size());
        remember_size(v);
        send_msg(MSIX_UI_IPC_VIEW_OPEN, o, 0,
                 {ipc::bytes_of(v.spec.resource_id), ipc::bytes_of(v.spec.view_name), ipc::bytes_of(v.spec.partition),
                  ipc::bytes_of(v.spec.query)});
    }

    void set_focus_locked(ViewId id) {
        if (focus == id)
            return;
        focus = id;
        std::uint32_t ui = 0;
        if (id != 0)
            if (auto it = views.find(id); it != views.end())
                ui = it->second.ui;
        if (state == S::ready)
            send_msg(MSIX_UI_IPC_FOCUS, msix_ui_ipc_view_ref{ui, 0});
        Event e{Event::Kind::focus_changed};
        e.view = id;
        emit(std::move(e));
    }

    void update_cursor() {
        std::uint32_t c = kGameCursor;
        if (hovered != 0)
            if (auto it = views.find(hovered); it != views.end())
                c = it->second.cursor;
        if (c != cursor_shape) {
            cursor_shape = c;
            Event e{Event::Kind::cursor_changed};
            e.code = c;
            emit(std::move(e));
        }
    }

    void protocol_error(Session& s, const char* what, std::uint32_t code = MSIX_UI_IPC_ERR_MALFORMED) {
        ++stats.protocol_errors;
        // Best effort: tell the UI host why, then end the session (die kills it).
        {
            std::lock_guard lk(s.qm);
            s.queue.push_back(Out{ipc::encode_error(code, what), MSIX_UI_IPC_ERROR, 0, false});
        }
        s.die(std::string("protocol error: ") + what, code);
    }

    // ---- session lifecycle (m held) ----

    /// Creates the pipes and launches the UI host. Runs WITHOUT m: process creation can take tens
    /// of milliseconds and the render and input threads must not wait for it.
    static Result<std::unique_ptr<Session>> spawn(const BridgeConfig& cfg, bool software) {
        auto s = std::make_unique<Session>();
        s->software = software || g_software_frames;
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
        HANDLE ui_in = nullptr, ui_out = nullptr;
        if (!CreatePipe(&ui_in, &s->write, &sa, MSIX_UI_IPC_MAX_MESSAGE * 2) ||
            !CreatePipe(&s->read, &ui_out, &sa, MSIX_UI_IPC_MAX_MESSAGE * 2)) {
            for (HANDLE h : {ui_in, ui_out, s->read, s->write})
                if (h)
                    CloseHandle(h);
            return Status(Errc::internal, "UiBridge: CreatePipe");
        }
        if (BCryptGenRandom(nullptr, s->nonce, sizeof(s->nonce), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
            for (HANDLE h : {ui_in, ui_out, s->read, s->write})
                CloseHandle(h);
            return Status(Errc::internal, "UiBridge: no session nonce");
        }

        LaunchSpec spec;
        spec.executable = cfg.host_executable;
        spec.arguments = L"--ipc-in " + hex_handle(ui_in) + L" --ipc-out " + hex_handle(ui_out);
        if (!cfg.host_arguments.empty())
            spec.arguments += L" " + cfg.host_arguments;
        if (s->software)
            spec.arguments += L" --frames software";
        spec.inherit = {ui_in, ui_out};
        spec.isolation = cfg.isolation;
        spec.container_name = cfg.container_name;
        spec.job_ui_limits = cfg.job_ui_limits;
        spec.job_memory_limit = cfg.job_memory_limit;
        spec.job_total_memory_limit = cfg.job_total_memory_limit;
        spec.job_cpu_rate_percent = cfg.job_cpu_rate_percent;
        spec.environment = cfg.host_environment;
        auto launched = launch(spec);
        CloseHandle(ui_in); // the child has its own copies now
        CloseHandle(ui_out);
        if (!launched) {
            CloseHandle(s->read);
            CloseHandle(s->write);
            return launched.status();
        }
        s->process = std::move(*launched);
        return s;
    }

    /// m held: makes a spawned session current, starts its threads and sends HELLO.
    void install(std::unique_ptr<Session> s) {
        s->serial = ++serial;
        s->luid = luid;
        ++stats.sessions;
        if (s->software)
            ++stats.software_sessions;
        Session* raw = s.get();
        raw->reader = std::thread([this, raw] { reader_loop(*raw); });
        raw->writer = std::thread([this, raw] { writer_loop(*raw); });
        session = std::move(s);
        state = S::handshake;
        hello_deadline = now_ms() + cfg.handshake_timeout_ms;

        msix_ui_ipc_hello h{};
        h.version_min = MSIX_UI_IPC_VERSION_1_0;
        h.version_max = MSIX_UI_IPC_VERSION;
        h.game_pid = GetCurrentProcessId();
        std::memcpy(h.nonce, raw->nonce, sizeof(h.nonce));
        h.adapter_luid_low = luid.LowPart;
        h.adapter_luid_high = luid.HighPart;
        h.surface_width = surface_w;
        h.surface_height = surface_h;
        h.scale = scale;
        h.max_views = cfg.max_views;
        h.requested_caps = cfg.required_caps;
        send_msg(MSIX_UI_IPC_HELLO, h);
    }

    /// Ends the session's threads and releases it. Called without m held (the threads take m).
    /// Never waits unboundedly: blocked pipe I/O is cancelled (CancelSynchronousIo), and if a
    /// thread still does not return within 2 s (for example because a copy of the UI host's pipe
    /// end lives on elsewhere), the session is abandoned: its threads are detached and it is
    /// leaked on purpose. Abandoned threads never touch the bridge again (they check `dead`).
    static void reap(std::unique_ptr<Session> s, BridgeStats* stats = nullptr) {
        if (!s)
            return;
        s->die("closed", 0);
        const auto deadline = Clock::now() + std::chrono::seconds(2);
        while (!(s->reader_done && s->writer_done) && Clock::now() < deadline) {
            if (!s->reader_done && s->reader.joinable())
                CancelSynchronousIo(s->reader.native_handle());
            if (!s->writer_done && s->writer.joinable())
                CancelSynchronousIo(s->writer.native_handle());
            s->qcv.notify_all();
            Sleep(2);
        }
        if (s->reader_done && s->writer_done) {
            if (s->reader.joinable())
                s->reader.join();
            if (s->writer.joinable())
                s->writer.join();
            CloseHandle(s->read);
            CloseHandle(s->write);
            return;
        }
        if (s->reader.joinable())
            s->reader.detach();
        if (s->writer.joinable())
            s->writer.detach();
        if (stats)
            ++stats->sessions_abandoned;
        (void)s.release(); // leaked deliberately: detached threads still reference it
    }

    /// m held: no more restarts. A page that will never come must not stay open: it holds the player's input. (Without
    /// auto_restart the caller decides, as before.)
    void give_up(std::uint64_t t) {
        state = S::given_up;
        gave_up_at = t;
        emit(Event{Event::Kind::host_gave_up});
        if (!cfg.auto_restart)
            return;
        for (auto& [id, v] : views)
            view_event(v, ViewState::closed);
        views.clear();
    }

    /// m held: forget everything tied to the session; views go back to `opening`.
    void reset_session_state() {
        for (auto& [id, v] : views) {
            v.ui = 0;
            v.request = 0;
            if (v.has_pending)
                v.pending.close();
            v.has_pending = false;
            v.acked_gen = v.last_ring_gen = v.frame_gen = v.frame_seq = 0;
            v.sizes.clear();
            v.cursor = MSIX_UI_IPC_CURSOR_POINTER;
            if (v.state != ViewState::opening)
                view_event(v, ViewState::opening);
        }
        by_ui.clear();
        by_request.clear();
        closing_ui.clear();
        if (focus != 0)
            set_focus_locked(0);
        hovered = pressed = 0;
        update_cursor();
    }

    // ---- bridge threads ----

    // Rule for both bridge threads: once `s.dead` is set they never touch `this` again (the bridge
    // may be gone if reap abandoned them); they only use their Session.
    void reader_loop(Session& s) {
        struct Done {
            std::atomic<bool>& f;
            ~Done() { f = true; }
        } done{s.reader_done};
        std::vector<std::uint8_t> buf;
        for (;;) {
            msix_ui_ipc_header h{};
            if (!read_exact(s.read, &h, sizeof(h))) {
                s.die(closed_reason(s), 0);
                return;
            }
            if (s.dead)
                return;
            if (const auto e = ipc::check_header(h); e != 0) {
                std::lock_guard lk(m);
                if (session.get() == &s && !s.dead)
                    protocol_error(s, e == MSIX_UI_IPC_ERR_TOO_LARGE ? "message above 64 KiB" : "bad header", e);
                return;
            }
            buf.resize(sizeof(h) + h.length);
            std::memcpy(buf.data(), &h, sizeof(h));
            if (h.length != 0 && !read_exact(s.read, buf.data() + sizeof(h), h.length)) {
                s.die(closed_reason(s), 0);
                return;
            }
            if (s.dead)
                return;
            const ipc::Decoded d = ipc::decode(buf, ipc::Dir::to_game);
            std::lock_guard lk(m);
            if (!session || session.get() != &s || s.dead)
                return;
            if (!d.ok()) {
                protocol_error(s, d.what, d.error);
                return;
            }
            const std::uint64_t window = now_ms() / 1000;
            if (window != in_window) {
                in_window = window;
                in_count = 0;
            }
            if (++in_count > kMaxInboundPerSecond) {
                protocol_error(s, "more than 4000 messages per second", MSIX_UI_IPC_ERR_LIMIT);
                return;
            }
            on_message(s, d);
            if (s.dead)
                return;
        }
    }

    static bool read_exact(HANDLE h, void* p, std::size_t n) {
        auto* b = static_cast<std::uint8_t*>(p);
        while (n > 0) {
            DWORD got = 0;
            if (!ReadFile(h, b, static_cast<DWORD>(n), &got, nullptr) || got == 0)
                return false;
            b += got;
            n -= got;
        }
        return true;
    }

    void writer_loop(Session& s) {
        struct Done {
            std::atomic<bool>& f;
            ~Done() { f = true; }
        } done{s.writer_done};
        for (;;) {
            Out o;
            {
                std::unique_lock lk(s.qm);
                s.qcv.wait(lk, [&] { return s.closing || !s.queue.empty(); });
                if (s.queue.empty() || s.dead)
                    return; // closing (a dead host gets nothing more)
                o = std::move(s.queue.front());
                s.queue.pop_front();
                s.queued_bytes -= std::min(s.queued_bytes, o.bytes.size());
            }
            s.write_started = now_ms();
            const std::uint8_t* p = o.bytes.data();
            std::size_t n = o.bytes.size();
            while (n > 0) {
                DWORD w = 0;
                if (!WriteFile(s.write, p, static_cast<DWORD>(n), &w, nullptr)) {
                    s.write_started = 0;
                    s.die("UI host stopped reading", 0);
                    return;
                }
                p += w;
                n -= w;
            }
            s.write_started = 0;
            if (s.dead)
                return;
            if (o.type == MSIX_UI_IPC_INPUT)
                ++stats.input_sent;
            if (o.type == MSIX_UI_IPC_BRIDGE)
                ++stats.bridge_out;
        }
    }

    // ---- inbound messages (reader thread, m held) ----

    View* view_by_ui(std::uint32_t ui) {
        auto it = by_ui.find(ui);
        if (it == by_ui.end())
            return nullptr;
        auto v = views.find(it->second);
        return v == views.end() ? nullptr : &v->second;
    }

    void on_message(Session& s, const ipc::Decoded& d) {
        if (state == S::handshake && d.type == MSIX_UI_IPC_ERROR) { // why it cannot start: the browser engine, the adapter
            const auto e = d.as<msix_ui_ipc_error>();
            return s.die("UI host could not start: " + sanitize(d.tail), e.code);
        }
        if (state == S::handshake && d.type != MSIX_UI_IPC_HELLO_ACK)
            return protocol_error(s, "message before HELLO_ACK");
        switch (d.type) {
        case MSIX_UI_IPC_HELLO_ACK: return on_hello_ack(s, d);
        case MSIX_UI_IPC_VIEW_STATE: return on_view_state(s, d.as<msix_ui_ipc_view_state>());
        case MSIX_UI_IPC_RING: return on_ring(s, d);
        case MSIX_UI_IPC_FRAME_READY: return on_frame(s, d.as<msix_ui_ipc_frame_ready>());
        case MSIX_UI_IPC_FOCUS_REQUEST: {
            const auto r = d.as<msix_ui_ipc_view_ref>();
            if (View* v = view_by_ui(r.view)) {
                if (!pending_focus_requests.insert(v->id).second)
                    return; // one pending request per view until the next pump
                Event e{Event::Kind::focus_request};
                e.view = v->id;
                emit(std::move(e));
            } else if (!closing_ui.count(r.view)) {
                return protocol_error(s, "FOCUS_REQUEST for an unknown view");
            }
            return;
        }
        case MSIX_UI_IPC_CURSOR: {
            const auto c = d.as<msix_ui_ipc_cursor>();
            if (View* v = view_by_ui(c.view)) {
                v->cursor = c.shape <= MSIX_UI_IPC_CURSOR_NONE ? c.shape : MSIX_UI_IPC_CURSOR_POINTER;
                update_cursor();
            } else if (!closing_ui.count(c.view)) {
                return protocol_error(s, "CURSOR for an unknown view");
            }
            return;
        }
        case MSIX_UI_IPC_BRIDGE: return on_bridge(s, d);
        case MSIX_UI_IPC_PONG: {
            const auto p = d.as<msix_ui_ipc_pong>();
            if (p.seq != pong_wanted)
                return protocol_error(s, "PONG with an unexpected sequence");
            last_pong = now_ms();
            pong_wanted = 0;
            if (p.ui_thread_age_ms > cfg.ui_thread_stall_ms)
                s.die("UI thread stalled", 0);
            return;
        }
        case MSIX_UI_IPC_ERROR: {
            const auto e = d.as<msix_ui_ipc_error>();
            Event ev{Event::Kind::error};
            ev.code = e.code;
            ev.text = sanitize(d.tail);
            emit(std::move(ev));
            if (e.code == MSIX_UI_IPC_ERR_ADAPTER_MISMATCH || e.code == MSIX_UI_IPC_ERR_NO_FRAMES)
                return no_gpu_frames(s, e.code);
            if (e.code == MSIX_UI_IPC_ERR_VERSION || e.code == MSIX_UI_IPC_ERR_AUTH)
                s.die("UI host refused the session", e.code);
            return;
        }
        default: return protocol_error(s, "unexpected message");
        }
    }

    /// The browser's GPU process delivers nothing this device can show. The next host paints without a GPU; a host that
    /// already does, or one whose adapter the game has left since, only restarts.
    void no_gpu_frames(Session& s, std::uint32_t code) {
        const bool moved = s.luid.LowPart != luid.LowPart || s.luid.HighPart != luid.HighPart;
        if (s.software || !cfg.auto_restart)
            return s.die("UI host refused the session", code);
        if (moved && code == MSIX_UI_IPC_ERR_ADAPTER_MISMATCH && !moved_restart) {
            moved_restart = restart_at_once = true;
            return s.die("the game moved to another graphics adapter: restarting the UI host there", code);
        }
        software_next = restart_at_once = true;
        s.die("pages do not come from the graphics card: restarting the UI host to paint them without it", code);
    }
    bool moved_restart = false;

    void on_hello_ack(Session& s, const ipc::Decoded& d) {
        if (state != S::handshake)
            return protocol_error(s, "second HELLO_ACK");
        const auto a = d.as<msix_ui_ipc_hello_ack>();
        if ((a.version >> 8) != 1 || a.version > MSIX_UI_IPC_VERSION || a.version < MSIX_UI_IPC_VERSION_1_0)
            return protocol_error(s, "unsupported version", MSIX_UI_IPC_ERR_VERSION);
        if (std::memcmp(a.nonce, s.nonce, sizeof(a.nonce)) != 0 || a.ui_pid != s.process.pid())
            return protocol_error(s, "session nonce or process id mismatch", MSIX_UI_IPC_ERR_AUTH);
        if ((a.capabilities & cfg.required_caps) != cfg.required_caps)
            return protocol_error(s, "UI host lacks required capabilities", MSIX_UI_IPC_ERR_VERSION);
        state = S::ready;
        backoff = 0;
        last_pong = last_ping = now_ms();
        Event e{Event::Kind::host_ready};
        e.code = a.capabilities;
        e.text = sanitize(d.tail);
        emit(std::move(e));
        for (auto& [id, v] : views)
            send_open(v);
    }

    void on_view_state(Session& s, const msix_ui_ipc_view_state& st) {
        if (st.request != 0) {
            auto r = by_request.find(st.request);
            if (r == by_request.end())
                return protocol_error(s, "VIEW_STATE for an unknown request");
            const ViewId id = r->second;
            auto vit = views.find(id);
            if (vit == views.end()) { // closed by the game before the UI host answered
                by_request.erase(r);
                if (st.view != 0 && st.state != MSIX_UI_IPC_VIEW_CLOSED && st.state != MSIX_UI_IPC_VIEW_FAILED) {
                    closing_ui.insert(st.view);
                    send_msg(MSIX_UI_IPC_VIEW_CLOSE, msix_ui_ipc_view_ref{st.view, 0});
                }
                return;
            }
            View& v = vit->second;
            if (st.view != 0 && v.ui == 0) {
                if (by_ui.count(st.view) || closing_ui.count(st.view))
                    return protocol_error(s, "VIEW_STATE reuses a view id");
                v.ui = st.view;
                by_ui[st.view] = id;
                if (focus == id)
                    send_msg(MSIX_UI_IPC_FOCUS, msix_ui_ipc_view_ref{v.ui, 0});
            } else if (st.view != v.ui) {
                return protocol_error(s, "VIEW_STATE view id does not match its request");
            }
            if (st.state == MSIX_UI_IPC_VIEW_FAILED || st.state == MSIX_UI_IPC_VIEW_CLOSED)
                by_request.erase(r);
            apply_view_state(v, st.state);
            if (st.state == MSIX_UI_IPC_VIEW_CLOSED)
                views.erase(id); // closed by the page: not reopened after a restart
            return;
        }
        if (closing_ui.count(st.view)) {
            if (st.state == MSIX_UI_IPC_VIEW_CLOSED || st.state == MSIX_UI_IPC_VIEW_FAILED)
                closing_ui.erase(st.view);
            return;
        }
        View* v = view_by_ui(st.view);
        if (!v)
            return protocol_error(s, "VIEW_STATE for an unknown view");
        const ViewId vid = v->id;
        apply_view_state(*v, st.state);
        if (st.state == MSIX_UI_IPC_VIEW_CLOSED)
            views.erase(vid); // closed by the page (or the UI host): forgotten, never reopened
    }

    void apply_view_state(View& v, std::uint32_t st) {
        ViewState n = v.state;
        switch (st) {
        case MSIX_UI_IPC_VIEW_LOADING: n = ViewState::loading; break;
        case MSIX_UI_IPC_VIEW_READY: n = ViewState::ready; break;
        case MSIX_UI_IPC_VIEW_FAILED: n = ViewState::failed; break;
        case MSIX_UI_IPC_VIEW_CLOSED: n = ViewState::closed; break;
        case MSIX_UI_IPC_VIEW_CRASHED: n = ViewState::crashed; break;
        }
        if (n == ViewState::failed || n == ViewState::closed || n == ViewState::crashed) {
            if (n != ViewState::crashed) {
                if (v.ui != 0)
                    by_ui.erase(v.ui);
                v.ui = 0;
            }
            // A dead or reloading page keeps neither keyboard focus nor a mouse press (capture).
            if (focus == v.id)
                set_focus_locked(0);
            if (hovered == v.id)
                hovered = 0;
            if (pressed == v.id)
                pressed = 0;
            update_cursor();
        }
        if (n != v.state)
            view_event(v, n);
    }

    void on_ring(Session& s, const ipc::Decoded& d) {
        const auto r = d.as<msix_ui_ipc_ring>();
        if (closing_ui.count(r.view))
            return; // values in the UI host's table are never touched for a closed view
        View* v = view_by_ui(r.view);
        if (!v)
            return protocol_error(s, "RING for an unknown view");
        const std::uint64_t t = now_ms();
        if (!v->ring_credit && v->last_ring_ms != 0 && t - v->last_ring_ms < 100)
            return protocol_error(s, "unsolicited RING more often than every 100 ms", MSIX_UI_IPC_ERR_LIMIT);
        v->ring_credit = false;
        if (r.generation <= v->last_ring_gen)
            return protocol_error(s, "RING generation did not increase");
        if (std::find(v->sizes.begin(), v->sizes.end(), std::make_pair(r.width, r.height)) == v->sizes.end())
            return protocol_error(s, "RING size is not a size the game asked for");
        PendingRing p;
        p.generation = r.generation;
        p.width = r.width;
        p.height = r.height;
        for (std::uint32_t i = 0; i < r.slot_count; ++i) {
            std::uint64_t value = 0;
            std::memcpy(&value, d.tail.data() + i * sizeof(value), sizeof(value));
            HANDLE dup = nullptr;
            // Real handle values are small multiples of 4; pseudo-handles (-1 = the host process,
            // -2 = a thread, ...) and anything else are refused before DuplicateHandle sees them.
            if (value == 0 || value > 0xFFFFFFull || (value & 3) != 0 || !DuplicateHandle(s.process.process(), reinterpret_cast<HANDLE>(value), GetCurrentProcess(),
                                               &dup, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                p.close();
                return protocol_error(s, "RING handle could not be duplicated");
            }
            p.handles.push_back(dup);
        }
        if (v->has_pending)
            v->pending.close();
        v->pending = std::move(p);
        v->has_pending = true;
        v->last_ring_gen = r.generation;
        v->last_ring_ms = t;
    }

    void on_frame(Session& s, const msix_ui_ipc_frame_ready& f) {
        if (closing_ui.count(f.view))
            return;
        View* v = view_by_ui(f.view);
        if (!v)
            return protocol_error(s, "FRAME_READY for an unknown view");
        if (f.generation > v->acked_gen)
            return protocol_error(s, "FRAME_READY for a ring that was not acknowledged");
        if (f.generation < v->acked_gen || f.seq <= v->frame_seq) {
            ++stats.frames_stale;
            return;
        }
        if (f.slot >= v->acked_slots)
            return protocol_error(s, "FRAME_READY slot out of range");
        v->frame_gen = f.generation;
        v->frame_slot = f.slot;
        v->frame_seq = f.seq;
    }

    void on_bridge(Session& s, const ipc::Decoded& d) {
        const auto b = d.as<msix_ui_ipc_bridge>();
        if (closing_ui.count(b.view))
            return;
        View* v = view_by_ui(b.view);
        if (!v)
            return protocol_error(s, "BRIDGE for an unknown view");
        const std::uint64_t window = now_ms() / 1000;
        if (window != v->rate_window) {
            v->rate_window = window;
            v->rate_msgs = v->rate_bytes = 0;
        }
        if ((v->state != ViewState::ready && v->state != ViewState::loading) || v->rate_msgs + 1 > cfg.bridge_in_messages_per_s ||
            v->rate_bytes + b.size > cfg.bridge_in_bytes_per_s || !valid_utf8(d.tail)) {
            ++stats.bridge_in_dropped;
            return;
        }
        ++v->rate_msgs;
        v->rate_bytes += b.size;
        ++stats.bridge_in;
        Event e{Event::Kind::bridge_message};
        e.view = v->id;
        e.text.assign(reinterpret_cast<const char*>(d.tail.data()), d.tail.size());
        emit(std::move(e));
    }

    // ---- render helpers ----

    bool init_compositor() {
        if (vs)
            return true;
        ComPtr<ID3DBlob> vb, pb, err;
        if (FAILED(D3DCompile(kShader, std::strlen(kShader), "msix_ui_compose", nullptr, nullptr, "vs", "vs_4_0", 0, 0,
                              &vb, &err)) ||
            FAILED(D3DCompile(kShader, std::strlen(kShader), "msix_ui_compose", nullptr, nullptr, "ps", "ps_4_0", 0, 0,
                              &pb, &err)))
            return false;
        if (FAILED(device->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs)) ||
            FAILED(device->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps)))
            return false;
        D3D11_BLEND_DESC bd{};
        auto& rt = bd.RenderTarget[0];
        rt.BlendEnable = TRUE;
        rt.SrcBlend = rt.SrcBlendAlpha = D3D11_BLEND_ONE; // premultiplied alpha
        rt.DestBlend = rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        rt.BlendOp = rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        rd.ScissorEnable = FALSE;
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = 80; // rect, quad corners (2), weights, mode
        cb.Usage = D3D11_USAGE_DYNAMIC;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        const D3D_FEATURE_LEVEL fl = device->GetFeatureLevel();
        return SUCCEEDED(device->CreateBlendState(&bd, &blend)) && SUCCEEDED(device->CreateSamplerState(&sd, &sampler)) &&
               SUCCEEDED(device->CreateRasterizerState(&rd, &raster)) &&
               SUCCEEDED(device->CreateBuffer(&cb, nullptr, &cbuffer)) &&
               SUCCEEDED(device->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr,
                                                          &ctx_state));
    }

    void release_render() {
        rviews.clear();
        vs.Reset();
        ps.Reset();
        blend.Reset();
        sampler.Reset();
        raster.Reset();
        cbuffer.Reset();
        ctx_state.Reset();
        std::lock_guard lk(m);
        rinfo.clear();
    }

    /// Render thread: opens a duplicated ring on the game's device and validates it.
    /// m held: a line for the log, each text once. What the render thread cannot draw is otherwise only a blank page.
    void note(std::string text) {
        if (noted.size() >= 16 || !noted.insert(text).second)
            return;
        Event e{Event::Kind::error};
        e.code = MSIX_UI_IPC_ERR_NOTE;
        e.text = std::move(text);
        emit(std::move(e));
    }
    std::set<std::string> noted;
    static std::string code(const char* what, HRESULT hr) {
        char b[96];
        std::snprintf(b, sizeof b, "%s 0x%08lX", what, static_cast<unsigned long>(hr));
        return b;
    }

    bool open_ring(PendingRing& p, RenderView& rv, HRESULT& hr) {
        RenderView n;
        n.width = p.width;
        n.height = p.height;
        n.slots = static_cast<std::uint32_t>(p.handles.size());
        n.generation = p.generation;
        bool ok = true;
        for (std::uint32_t i = 0; i < n.slots && ok; ++i) {
            ok = SUCCEEDED(hr = device->OpenSharedResource1(p.handles[i], IID_PPV_ARGS(&n.slot[i])));
            if (ok) {
                D3D11_TEXTURE2D_DESC td{};
                n.slot[i]->GetDesc(&td);
                const UINT need = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
                ok = td.Width == p.width && td.Height == p.height && td.Format == DXGI_FORMAT_B8G8R8A8_UNORM &&
                     td.MipLevels == 1 && td.ArraySize == 1 && td.SampleDesc.Count == 1 &&
                     (td.MiscFlags & need) == need && (td.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 &&
                     SUCCEEDED(n.slot[i].As(&n.mutex[i]));
            }
        }
        p.close(); // the opened resources hold their own references
        if (!ok)
            return false;
        D3D11_TEXTURE2D_DESC cd{};
        cd.Width = p.width;
        cd.Height = p.height;
        cd.MipLevels = cd.ArraySize = 1;
        cd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        cd.SampleDesc.Count = 1;
        cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&cd, nullptr, &n.copy)) ||
            FAILED(device->CreateShaderResourceView(n.copy.Get(), nullptr, &n.srv)))
            return false;
        n.session = rv.session;
        rv = std::move(n);
        return true;
    }
};

UiBridge::UiBridge(BridgeConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}

UiBridge::~UiBridge() { stop(); } // stop() also joins stop_async teardowns

Status UiBridge::start(LUID adapter, std::uint32_t w, std::uint32_t h, float scale) {
    std::lock_guard lk(impl_->m);
    auto& I = *impl_;
    if (I.session)
        return Status(Errc::wrong_state, "UiBridge::start: already running");
    if (w < 1 || h < 1 || w > MSIX_UI_IPC_MAX_EXTENT || h > MSIX_UI_IPC_MAX_EXTENT || !(scale > 0.f && scale <= 8.f))
        return Status(Errc::invalid_argument, "UiBridge::start: surface");
    I.luid = I.device_luid.value_or(adapter); // the caller's may be from before a device loss
    I.surface_w = w;
    I.surface_h = h;
    I.scale = scale;
    I.starts.clear();
    I.backoff = 0;
    I.restart_at_once = I.moved_restart = false;
    I.starts.push_back(now_ms());
    I.state = Impl::S::lost; // "starting": pump() will not restart while spawn runs
    I.restart_at = ~0ull;
    // Launch outside m (the render and input threads keep running), then install.
    const bool software = I.software_next;
    impl_->m.unlock();
    auto s = Impl::spawn(I.cfg, software);
    impl_->m.lock();
    if (!s) {
        I.state = Impl::S::idle;
        return s.status();
    }
    I.install(std::move(*s));
    return Status();
}

void UiBridge::stop() {
    std::unique_ptr<Session> s;
    {
        std::lock_guard lk(impl_->m);
        auto& I = *impl_;
        if (I.session && !I.session->dead)
            I.send(Out{ipc::encode_empty(MSIX_UI_IPC_SHUTDOWN), MSIX_UI_IPC_SHUTDOWN, 0, false});
        s = std::move(I.session);
        I.state = Impl::S::idle;
        I.reset_session_state();
    }
    if (s) {
        // Let the writer deliver SHUTDOWN, give the host its grace period, then kill the job.
        s->process.wait(impl_->cfg.shutdown_wait_ms);
        Impl::reap(std::move(s), &impl_->stats);
    }
    // A blocking stop means stopped: earlier stop_async teardowns finish too, so no UI host of this
    // bridge outlives the call (a client that exits right after an idle stop leaves nothing behind).
    std::vector<std::thread> pending;
    {
        std::lock_guard lk(impl_->m);
        pending.swap(impl_->teardowns);
    }
    for (auto& t : pending)
        if (t.joinable())
            t.join();
}

void UiBridge::stop_async() {
    std::unique_ptr<Session> s;
    {
        std::lock_guard lk(impl_->m);
        auto& I = *impl_;
        if (I.session && !I.session->dead)
            I.send(Out{ipc::encode_empty(MSIX_UI_IPC_SHUTDOWN), MSIX_UI_IPC_SHUTDOWN, 0, false});
        s = std::move(I.session);
        I.state = Impl::S::idle;
        I.reset_session_state();
        // Finished teardowns are joined here, so the list stays short.
        for (auto it = I.teardowns.begin(); it != I.teardowns.end();) {
            if (it->joinable() && WaitForSingleObject(it->native_handle(), 0) == WAIT_OBJECT_0) {
                it->join();
                it = I.teardowns.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (!s)
        return;
    Impl* impl = impl_.get();
    std::thread t([impl, sp = s.release()] {
        std::unique_ptr<Session> owned(sp);
        owned->process.wait(impl->cfg.shutdown_wait_ms);
        Impl::reap(std::move(owned), &impl->stats);
    });
    std::lock_guard lk(impl_->m);
    impl_->teardowns.push_back(std::move(t));
}

void UiBridge::pump(std::vector<Event>& out) {
    std::unique_ptr<Session> dead;
    bool restart = false, software = false;
    {
        std::lock_guard lk(impl_->m);
        auto& I = *impl_;
        const std::uint64_t t = now_ms();
        if (I.session && !I.session->dead) {
            Session& s = *I.session;
            if (I.state == Impl::S::handshake && t > I.hello_deadline)
                s.die("no HELLO_ACK within the handshake timeout", 0);
            else if (!s.process.running())
                s.die("UI host exited" + exit_note(s), 0);
            else if (const auto w = s.write_started.load(); w != 0 && t - w > I.cfg.write_stall_ms)
                s.die("UI host stopped reading (write stalled)", 0);
            else if (I.state == Impl::S::ready) {
                if (I.pong_wanted != 0 && t - I.last_ping > I.cfg.pong_timeout_ms)
                    s.die("no PONG within the heartbeat timeout", 0);
                else if (I.pong_wanted == 0 && t - I.last_ping >= I.cfg.ping_interval_ms) {
                    // A random sequence: a host cannot answer PING without reading it.
                    std::uint64_t seq = 0;
                    BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&seq), sizeof(seq),
                                    BCRYPT_USE_SYSTEM_PREFERRED_RNG);
                    I.last_ping = t;
                    I.pong_wanted = seq == 0 ? ++I.ping_seq : seq;
                    I.send_msg(MSIX_UI_IPC_PING, msix_ui_ipc_ping{I.pong_wanted});
                }
            }
        }
        if (I.session && I.session->dead) {
            Event e{Event::Kind::host_lost};
            {
                std::lock_guard dl(I.session->dm);
                e.text = I.session->death_reason;
                e.code = I.session->death_code;
            }
            dead = std::move(I.session);
            I.state = Impl::S::lost;
            I.pong_wanted = 0;
            I.reset_session_state();
            I.emit(std::move(e));
            while (!I.starts.empty() && t - I.starts.front() > 60000)
                I.starts.pop_front();
            if (std::exchange(I.restart_at_once, false)) {
                if (!I.starts.empty())
                    I.starts.pop_back();
                I.restart_at = t;
            } else if (!I.cfg.auto_restart || I.starts.size() >= I.cfg.max_starts_per_minute) {
                I.give_up(t);
            } else {
                I.backoff = I.backoff == 0 ? I.cfg.restart_backoff_ms : std::min(I.backoff * 2, 60000u);
                I.restart_at = t + I.backoff;
            }
        } else if (I.state == Impl::S::lost && !I.session && t >= I.restart_at) {
            restart = true;
            software = I.software_next;
            I.starts.push_back(t);
            I.restart_at = ~0ull; // not again while this restart runs
        }
        I.pending_focus_requests.clear();
        for (auto& e : I.events)
            out.push_back(std::move(e));
        I.events.clear();
    }
    Impl::reap(std::move(dead), &impl_->stats); // outside m: the bridge threads may be waiting for it
    if (restart) {
        auto s = Impl::spawn(impl_->cfg, software); // outside m, like start()
        std::lock_guard lk(impl_->m);
        auto& I = *impl_;
        if (I.state != Impl::S::lost || I.session) {
            // stop() ran meanwhile (same thread, so only via a callback): discard.
            if (s)
                Impl::reap(std::move(*s), &I.stats);
        } else if (!s) {
            Event e{Event::Kind::host_lost};
            e.text = "restart failed: " + s.status().message();
            I.emit(std::move(e));
            I.give_up(now_ms());
        } else {
            I.install(std::move(*s));
        }
        for (auto& e : I.events)
            out.push_back(std::move(e));
        I.events.clear();
    }
}

Result<ViewId> UiBridge::open_view(const ViewSpec& spec) {
    if (spec.resource_id.empty() || spec.resource_id.size() > MSIX_UI_IPC_MAX_ID || spec.view_name.empty() ||
        spec.view_name.size() > MSIX_UI_IPC_MAX_ID || spec.partition.size() > MSIX_UI_IPC_MAX_ID ||
        spec.query.size() > MSIX_UI_IPC_MAX_QUERY)
        return Status(Errc::invalid_argument, "open_view: identifier sizes");
    if (!layout_ok(spec.layout))
        return Status(Errc::invalid_argument, "open_view: bounds or flags");
    std::lock_guard lk(impl_->m);
    auto& I = *impl_;
    if (I.views.size() >= I.cfg.max_views)
        return Status(Errc::capacity, "open_view: view limit");
    if (I.state == Impl::S::given_up && I.cfg.auto_restart) { // opened again later: worth one more round of starts
        if (now_ms() - I.gave_up_at < 10000)
            return Status(Errc::wrong_state, "open_view: the UI host does not start");
        I.state = Impl::S::lost;
        I.starts.clear();
        I.backoff = 0;
        I.restart_at = 0;
    }
    const ViewId id = I.next_id++;
    auto& v = I.views[id];
    v.id = id;
    v.spec = spec;
    if (I.state == Impl::S::ready)
        I.send_open(v);
    return id;
}

Status UiBridge::set_view_quad(ViewId id, const std::optional<Quad>& quad) {
    if (quad) {
        for (int k = 0; k < 4; ++k)
            if (!std::isfinite(quad->x[static_cast<std::size_t>(k)]) || !std::isfinite(quad->y[static_cast<std::size_t>(k)]) ||
                std::fabs(quad->x[static_cast<std::size_t>(k)]) > 65536.f || std::fabs(quad->y[static_cast<std::size_t>(k)]) > 65536.f)
                return Status(Errc::invalid_argument, "set_view_quad: corner out of range");
    }
    std::lock_guard lk(impl_->m);
    auto it = impl_->views.find(id);
    if (it == impl_->views.end())
        return Status(Errc::not_found, "set_view_quad");
    it->second.quad = quad;
    return Status();
}

Status UiBridge::set_layout(ViewId id, const ViewLayout& layout) {
    if (!layout_ok(layout))
        return Status(Errc::invalid_argument, "set_layout: bounds or flags");
    std::lock_guard lk(impl_->m);
    auto& I = *impl_;
    auto it = I.views.find(id);
    if (it == I.views.end())
        return Status(Errc::not_found, "set_layout");
    auto& v = it->second;
    const bool resized = v.spec.layout.bounds.width != layout.bounds.width ||
                         v.spec.layout.bounds.height != layout.bounds.height;
    v.spec.layout = layout;
    if (resized)
        I.remember_size(v);
    if (v.ui != 0 && I.state == Impl::S::ready)
        I.send_msg(MSIX_UI_IPC_VIEW_SET, msix_ui_ipc_view_set{v.ui, layout.flags, layout.bounds, layout.z, 0});
    if ((layout.flags & MSIX_UI_IPC_VIEW_VISIBLE) == 0 && I.focus == id)
        I.set_focus_locked(0);
    return Status();
}

Status UiBridge::close_view(ViewId id) {
    std::lock_guard lk(impl_->m);
    auto& I = *impl_;
    auto it = I.views.find(id);
    if (it == I.views.end())
        return Status(Errc::not_found, "close_view");
    auto& v = it->second;
    if (v.ui != 0) {
        I.closing_ui.insert(v.ui);
        I.by_ui.erase(v.ui);
        I.send_msg(MSIX_UI_IPC_VIEW_CLOSE, msix_ui_ipc_view_ref{v.ui, 0});
    }
    if (v.has_pending)
        v.pending.close();
    if (I.focus == id)
        I.set_focus_locked(0);
    if (I.hovered == id)
        I.hovered = 0;
    if (I.pressed == id)
        I.pressed = 0;
    I.views.erase(it); // a request still in flight is closed when its VIEW_STATE arrives
    I.update_cursor();
    Event e{Event::Kind::view_state};
    e.view = id;
    e.state = ViewState::closed;
    I.emit(std::move(e));
    return Status();
}

Status UiBridge::set_focus(ViewId id) {
    std::lock_guard lk(impl_->m);
    auto& I = *impl_;
    if (id != 0) {
        auto it = I.views.find(id);
        if (it == I.views.end())
            return Status(Errc::not_found, "set_focus");
        if (it->second.state != ViewState::ready || !(it->second.spec.layout.flags & MSIX_UI_IPC_VIEW_VISIBLE) ||
            !(it->second.spec.layout.flags & MSIX_UI_IPC_VIEW_INPUT))
            return Status(Errc::wrong_state, "set_focus: view not ready, visible and input-enabled");
    }
    I.set_focus_locked(id);
    return Status();
}

Status UiBridge::send_bridge(ViewId id, std::string_view json) {
    if (json.size() > MSIX_UI_IPC_MAX_BRIDGE)
        return Status(Errc::capacity, "send_bridge: above 65520 bytes");
    std::lock_guard lk(impl_->m);
    auto& I = *impl_;
    auto it = I.views.find(id);
    if (it == I.views.end())
        return Status(Errc::not_found, "send_bridge");
    if (it->second.ui == 0 || I.state != Impl::S::ready)
        return Status(Errc::wrong_state, "send_bridge: view not open");
    msix_ui_ipc_bridge b{it->second.ui, static_cast<std::uint32_t>(json.size())};
    if (!I.send(Out{ipc::encode(MSIX_UI_IPC_BRIDGE, b, {ipc::bytes_of(json)}), MSIX_UI_IPC_BRIDGE, it->second.ui, false}))
        return Status(Errc::queue_full, "send_bridge: queue full");
    return Status();
}

Status UiBridge::set_surface(std::uint32_t w, std::uint32_t h, float scale) {
    if (w < 1 || h < 1 || w > MSIX_UI_IPC_MAX_EXTENT || h > MSIX_UI_IPC_MAX_EXTENT || !(scale > 0.f && scale <= 8.f))
        return Status(Errc::invalid_argument, "set_surface");
    std::lock_guard lk(impl_->m);
    auto& I = *impl_;
    I.surface_w = w;
    I.surface_h = h;
    I.scale = scale;
    if (I.state == Impl::S::ready)
        I.send_msg(MSIX_UI_IPC_SURFACE, msix_ui_ipc_surface{w, h, scale, 0});
    return Status();
}

Status UiBridge::repaint(ViewId id) {
    std::lock_guard lk(impl_->m);
    auto& I = *impl_;
    auto it = I.views.find(id);
    if (it == I.views.end() || it->second.ui == 0)
        return Status(Errc::not_found, "repaint");
    I.send_msg(MSIX_UI_IPC_REPAINT, msix_ui_ipc_view_ref{it->second.ui, 0});
    return Status();
}

bool UiBridge::host_ready() const {
    std::lock_guard lk(impl_->m);
    return impl_->state == Impl::S::ready;
}

std::uint32_t UiBridge::host_pid() const {
    std::lock_guard lk(impl_->m);
    return impl_->session ? impl_->session->process.pid() : 0;
}

ViewId UiBridge::focused() const {
    std::lock_guard lk(impl_->m);
    return impl_->focus;
}

std::uint32_t UiBridge::desired_capture() const {
    std::lock_guard lk(impl_->m);
    std::uint32_t c = 0;
    if (impl_->focus != 0)
        c |= MSIX_RT_CAPTURE_KEYBOARD | MSIX_RT_CAPTURE_TEXT;
    if (impl_->hovered != 0 || impl_->pressed != 0)
        c |= MSIX_RT_CAPTURE_MOUSE;
    return c;
}

std::uint32_t UiBridge::cursor() const {
    std::lock_guard lk(impl_->m);
    return impl_->cursor_shape;
}

bool UiBridge::frames_pending() const {
    std::lock_guard lk(impl_->m);
    for (auto& [id, v] : impl_->views) {
        if (v.frame_seq == 0)
            continue; // nothing published on this view's current ring yet
        auto it = impl_->rinfo.find(id);
        if (it == impl_->rinfo.end() || v.frame_gen != it->second.ring_generation || v.frame_seq > it->second.shown_seq)
            return true;
    }
    return false;
}

std::vector<ViewInfo> UiBridge::views() const {
    std::lock_guard lk(impl_->m);
    std::vector<ViewInfo> r;
    for (auto& [id, v] : impl_->views) {
        ViewInfo i;
        if (auto it = impl_->rinfo.find(id); it != impl_->rinfo.end())
            i = it->second;
        i.id = id;
        i.state = v.state;
        i.ui_view = v.ui;
        i.layout = v.spec.layout;
        i.cursor = v.cursor;
        r.push_back(i);
    }
    return r;
}

const BridgeStats& UiBridge::stats() const noexcept { return impl_->stats; }

// ---- render thread ---------------------------------------------------------------------------

void UiBridge::on_device_created(ID3D11Device* dev) {
    auto& I = *impl_;
    I.release_render();
    I.device.Reset();
    if (dev == nullptr || FAILED(dev->QueryInterface(IID_PPV_ARGS(&I.device))))
        return;
    const LUID l = adapter_luid(dev);
    std::lock_guard lk(I.m);
    I.luid = l;
    I.device_luid = l;
    if (I.state == Impl::S::ready) {
        // Every ring must be recreated on this device: allow the current sizes again.
        for (auto& [id, v] : I.views)
            I.remember_size(v); // frames for the old ring are skipped until the new one is acknowledged
        I.send_msg(MSIX_UI_IPC_DEVICE_RESET, msix_ui_ipc_device_reset{l.LowPart, l.HighPart});
    }
}

void UiBridge::on_device_lost() {
    impl_->release_render();
    impl_->device.Reset();
    std::lock_guard lk(impl_->m);
    impl_->device_luid.reset();
}

void UiBridge::render(ID3D11DeviceContext* ctx, ID3D11RenderTargetView* target, std::uint32_t width,
                      std::uint32_t height) {
    auto& I = *impl_;
    if (!I.device || ctx == nullptr || target == nullptr || width == 0 || height == 0)
        return;

    // 1. Snapshot what the presentation and reader threads decided, taking pending rings.
    struct Work {
        ViewId id;
        ViewLayout layout;
        std::optional<Quad> quad;
        bool visible;
        bool has_ring;
        Impl::PendingRing ring;
        std::uint64_t frame_gen, frame_seq;
        std::uint32_t frame_slot;
    };
    std::vector<Work> work;
    std::uint64_t session_serial = 0;
    bool session_software = false;
    {
        std::lock_guard lk(I.m);
        session_serial = (I.session && !I.session->dead) ? I.session->serial : 0;
        session_software = session_serial != 0 && I.session->software;
        for (auto& [id, v] : I.views) {
            Work w{id, v.spec.layout, v.quad, (v.spec.layout.flags & MSIX_UI_IPC_VIEW_VISIBLE) != 0 &&
                                          (v.state == ViewState::ready || v.state == ViewState::loading),
                   v.has_pending, {}, v.frame_gen, v.frame_seq, v.frame_slot};
            if (v.has_pending) {
                w.ring = std::move(v.pending);
                v.pending = {};
                v.has_pending = false;
            }
            work.push_back(std::move(w));
        }
    }
    // Views that are gone, or belong to an ended session, release their textures now.
    for (auto it = I.rviews.begin(); it != I.rviews.end();) {
        const bool alive = std::any_of(work.begin(), work.end(), [&](const Work& w) { return w.id == it->first; });
        it = (!alive || it->second.session != session_serial) ? I.rviews.erase(it) : std::next(it);
    }
    if (session_serial == 0) {
        for (auto& w : work)
            w.ring.close();
        return;
    }

    // 2. Open new rings (validated) and copy the newest frames.
    for (auto& w : work) {
        auto& rv = I.rviews[w.id];
        rv.session = session_serial;
        if (w.has_ring) {
            const std::uint32_t slots = static_cast<std::uint32_t>(w.ring.handles.size());
            const std::uint64_t gen = w.ring.generation;
            HRESULT hr = S_OK;
            const bool ok = I.open_ring(w.ring, rv, hr);
            std::lock_guard lk(I.m);
            if (!I.session || I.session->serial != session_serial)
                continue;
            if (!ok) {
                I.note(Impl::code("the pages' shared pictures do not open on the overlay's device:", hr) +
                       Impl::code(", device", I.device->GetDeviceRemovedReason()));
                I.protocol_error(*I.session, "RING handles are not the promised shared textures");
                continue;
            }
            ++I.stats.rings_accepted;
            if (auto vit = I.views.find(w.id); vit != I.views.end() && vit->second.ui != 0) {
                vit->second.acked_gen = gen;
                vit->second.acked_slots = slots;
                I.send_msg(MSIX_UI_IPC_RING_ACK, msix_ui_ipc_ring_ack{vit->second.ui, 0, gen});
            }
        }
        if (rv.slots != 0 && w.frame_gen == rv.generation && w.frame_seq > rv.shown_seq && w.frame_slot < rv.slots) {
            const HRESULT hr = rv.mutex[w.frame_slot]->AcquireSync(1, 0);
            if (hr == S_OK) {
                ctx->CopyResource(rv.copy.Get(), rv.slot[w.frame_slot].Get());
                rv.mutex[w.frame_slot]->ReleaseSync(0);
                rv.shown_seq = w.frame_seq;
                rv.has_frame = true;
                ++I.stats.frames_shown;
                if (session_software)
                    g_software_frames = true; // it works: the other UI hosts need not find out on their own
            } else if (hr == static_cast<HRESULT>(WAIT_TIMEOUT)) {
                ++I.stats.acquire_timeouts; // keep showing the previous frame
                if (!rv.has_frame && ++rv.missed == 120) {
                    std::lock_guard lk(I.m);
                    I.note("a page's first picture stays locked by its UI host");
                }
            } else {
                if (hr == static_cast<HRESULT>(WAIT_ABANDONED))
                    rv.mutex[w.frame_slot]->ReleaseSync(0);
                std::lock_guard lk(I.m);
                if (I.session && I.session->serial == session_serial)
                    I.session->die("shared texture abandoned (UI host died holding it)", 0);
                return;
            }
        }
    }
    {
        std::lock_guard lk(I.m);
        for (auto& [id, rv] : I.rviews) {
            auto& info = I.rinfo[id];
            info.ring_generation = rv.generation;
            info.texture_width = rv.width;
            info.texture_height = rv.height;
            info.shown_seq = rv.shown_seq;
        }
    }

    // 3. Composite in z order, in our own context state (the game's state is restored after).
    if (!I.init_compositor()) {
        std::lock_guard lk(I.m);
        I.note(Impl::code("the overlay's shaders or states could not be made: no page can show, device", I.device->GetDeviceRemovedReason()));
        return;
    }
    std::stable_sort(work.begin(), work.end(), [](const Work& a, const Work& b) { return a.layout.z < b.layout.z; });
    ComPtr<ID3D11DeviceContext1> c1;
    if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&c1))))
        return;
    ComPtr<ID3DDeviceContextState> previous;
    c1->SwapDeviceContextState(I.ctx_state.Get(), &previous);
    D3D11_VIEWPORT vp{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
    c1->OMSetRenderTargets(1, &target, nullptr);
    c1->OMSetBlendState(I.blend.Get(), nullptr, 0xFFFFFFFF);
    c1->RSSetViewports(1, &vp);
    c1->RSSetState(I.raster.Get());
    c1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    c1->VSSetShader(I.vs.Get(), nullptr, 0);
    c1->PSSetShader(I.ps.Get(), nullptr, 0);
    c1->VSSetConstantBuffers(0, 1, I.cbuffer.GetAddressOf());
    c1->PSSetSamplers(0, 1, I.sampler.GetAddressOf());
    for (auto& w : work) {
        auto it = I.rviews.find(w.id);
        if (!w.visible || it == I.rviews.end() || !it->second.has_frame)
            continue;
        const auto& b = w.layout.bounds;
        float cb[20] = {static_cast<float>(b.x) / width * 2.f - 1.f, 1.f - static_cast<float>(b.y) / height * 2.f,
                        static_cast<float>(b.x + b.width) / width * 2.f - 1.f,
                        1.f - static_cast<float>(b.y + b.height) / height * 2.f};
        if (w.quad) { // corners in clip space, weights from the surface-pixel quad
            const auto q = projective_weights(*w.quad);
            if (!q)
                continue; // degenerate or not convex: nothing sensible to draw
            for (int k = 0; k < 4; ++k) {
                cb[4 + 2 * k] = w.quad->x[static_cast<std::size_t>(k)] / width * 2.f - 1.f;
                cb[5 + 2 * k] = 1.f - w.quad->y[static_cast<std::size_t>(k)] / height * 2.f;
                cb[12 + k] = (*q)[static_cast<std::size_t>(k)];
            }
            cb[16] = 1.f;
        }
        D3D11_MAPPED_SUBRESOURCE map{};
        if (FAILED(c1->Map(I.cbuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map)))
            continue;
        std::memcpy(map.pData, cb, sizeof(cb));
        c1->Unmap(I.cbuffer.Get(), 0);
        ID3D11ShaderResourceView* srv = it->second.srv.Get();
        c1->PSSetShaderResources(0, 1, &srv);
        c1->Draw(4, 0);
    }
    ID3D11ShaderResourceView* none = nullptr;
    c1->PSSetShaderResources(0, 1, &none);
    c1->SwapDeviceContextState(previous.Get(), nullptr);
}

// ---- input thread ----------------------------------------------------------------------------

bool UiBridge::route_input(const msix_rt_input_event& e) {
    std::lock_guard lk(impl_->m);
    auto& I = *impl_;
    if (I.state != Impl::S::ready)
        return false;

    auto send_input = [&](Impl::View& v, std::int32_t x, std::int32_t y) {
        msix_ui_ipc_input in{};
        in.view = v.ui;
        in.kind = e.kind;
        in.time_us = e.time_us;
        in.modifiers = e.modifiers;
        in.button = e.button;
        in.x = x;
        in.y = y;
        in.wheel_delta = e.wheel_delta;
        in.virtual_key = e.virtual_key;
        in.scan_code = e.scan_code;
        in.flags = e.flags;
        std::string_view text;
        if (e.kind == MSIX_RT_INPUT_TEXT && e.text.data != nullptr)
            text = std::string_view(e.text.data, std::min<std::size_t>(e.text.size, MSIX_UI_IPC_MAX_TEXT));
        in.text_size = static_cast<std::uint32_t>(text.size());
        I.send(Out{ipc::encode(MSIX_UI_IPC_INPUT, in, {ipc::bytes_of(text)}), MSIX_UI_IPC_INPUT, v.ui,
                   e.kind == MSIX_RT_INPUT_MOUSE_MOVE});
    };

    const bool mouse = e.kind >= MSIX_RT_INPUT_MOUSE_MOVE && e.kind <= MSIX_RT_INPUT_MOUSE_LEAVE;
    if (mouse) {
        // Game-side hit test: front-most ready, visible, input-enabled view containing the point.
        Impl::View* hit = nullptr;
        for (auto& [id, v] : I.views) {
            const auto& L = v.spec.layout;
            if (v.state != ViewState::ready || v.ui == 0 || !(L.flags & MSIX_UI_IPC_VIEW_VISIBLE) ||
                !(L.flags & MSIX_UI_IPC_VIEW_INPUT))
                continue;
            if (e.x >= L.bounds.x && e.y >= L.bounds.y && e.x < L.bounds.x + L.bounds.width &&
                e.y < L.bounds.y + L.bounds.height && (!hit || L.z >= hit->spec.layout.z))
                hit = &v;
        }
        // A press that started in a view keeps going to it until release (drag).
        Impl::View* target = hit;
        if (I.pressed != 0 && e.kind != MSIX_RT_INPUT_MOUSE_DOWN)
            if (auto it = I.views.find(I.pressed); it != I.views.end() && it->second.ui != 0)
                target = &it->second;
        const ViewId now_hover = hit ? hit->id : 0;
        if (now_hover != I.hovered) {
            if (auto it = I.views.find(I.hovered); it != I.views.end() && it->second.ui != 0) {
                const auto& L = it->second.spec.layout;
                msix_ui_ipc_input in{};
                in.view = it->second.ui;
                in.kind = MSIX_RT_INPUT_MOUSE_LEAVE;
                in.time_us = e.time_us;
                in.x = static_cast<std::int32_t>(std::clamp<std::int64_t>(std::int64_t{e.x} - L.bounds.x, -(1 << 20), 1 << 20));
                in.y = static_cast<std::int32_t>(std::clamp<std::int64_t>(std::int64_t{e.y} - L.bounds.y, -(1 << 20), 1 << 20));
                I.send(Out{ipc::encode(MSIX_UI_IPC_INPUT, in), MSIX_UI_IPC_INPUT, in.view, false});
            }
            I.hovered = now_hover;
            I.update_cursor();
        }
        if (e.kind == MSIX_RT_INPUT_MOUSE_DOWN) {
            if (!hit) {
                I.pressed = 0;
                if (I.focus != 0)
                    I.set_focus_locked(0); // clicking the game takes focus back
                return false;
            }
            if (I.cfg.focus_on_click && I.focus != hit->id)
                I.set_focus_locked(hit->id);
            I.pressed = hit->id;
        }
        if (e.kind == MSIX_RT_INPUT_MOUSE_UP)
            I.pressed = 0; // every release ends the press, wherever it lands
        if (!target)
            return false;
        const auto& L = target->spec.layout;
        auto local = [](std::int32_t p, std::int32_t origin) {
            const std::int64_t v = static_cast<std::int64_t>(p) - origin;
            return static_cast<std::int32_t>(std::clamp<std::int64_t>(v, -(1 << 20), 1 << 20));
        };
        send_input(*target, local(e.x, L.bounds.x), local(e.y, L.bounds.y));
        return true;
    }

    // Keyboard and text: only to the focused view; the escape key always belongs to the game.
    if (e.kind == MSIX_RT_INPUT_KEY_DOWN || e.kind == MSIX_RT_INPUT_KEY_UP || e.kind == MSIX_RT_INPUT_TEXT) {
        if (e.virtual_key == I.cfg.escape_key && e.kind != MSIX_RT_INPUT_TEXT) {
            if (e.kind == MSIX_RT_INPUT_KEY_DOWN && I.focus != 0) {
                I.set_focus_locked(0);
                I.escape_down = true;
                return true;
            }
            if (e.kind == MSIX_RT_INPUT_KEY_UP && I.escape_down) {
                I.escape_down = false;
                return true;
            }
            return false;
        }
        if (I.focus == 0)
            return false;
        auto it = I.views.find(I.focus);
        if (it == I.views.end() || it->second.ui == 0)
            return false;
        send_input(it->second, 0, 0);
        return true;
    }
    return false;
}

} // namespace msix::rt::ui
