// MSix UI bridge, application side (C003 phase 3): runs one UI-host process inside an
// isolation boundary and shows its views in the game, over UI IPC 1.0 (UI_IPC_PROTOCOL.md).
//
// The game owns layout, z-order, visibility and keyboard focus; the UI host owns rendering.
// Engine-independent: the game (or an msix_rt consumer, see abi_adapter.hpp) calls in from its
// own threads, matching the runtime ABI's thread roles:
//   [presentation] start, stop, pump, views, focus, bridge messages, surface
//   [render]       on_device_created, on_device_lost, render (copies frames, composites)
//   [input]        route_input (game-side hit test; returns whether the UI consumed it)
// No call blocks on the UI host: pipe I/O runs on two bridge threads with deadlines, and the
// render thread only ever does AcquireSync(key 1, 0 ms).
//
// Everything the UI host sends is untrusted and validated; any violation ends the session, the
// host is killed through its job and, by default, restarted with back-off (views reopened).
#pragma once

#include "msix/runtime/msix_rt_abi.h"
#include "msix/runtime/msix_ui_ipc.h"
#include "msix/runtime/sdk/errors.hpp"
#include "msix/runtime/ui_bridge/quad_map.hpp"
#include "msix/runtime/ui_bridge/sandbox.hpp"

#include <d3d11.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace msix::rt::ui {

using ViewId = std::uint32_t; ///< game-side view id: non-zero, stable across UI-host restarts

/// Cursor value meaning "no UI view under the pointer: the game's own cursor applies".
inline constexpr std::uint32_t kGameCursor = 0xFFFFFFFFu;

struct ViewLayout {
    msix_ui_ipc_rect bounds{0, 0, 1, 1}; ///< surface pixels; the texture is exactly this size
    std::int32_t z = 0;                   ///< higher is in front
    std::uint32_t flags = MSIX_UI_IPC_VIEW_VISIBLE | MSIX_UI_IPC_VIEW_INPUT; ///< MSIX_UI_IPC_VIEW_*
};

struct ViewSpec {
    std::string resource_id; ///< installed UI resource (1..64 bytes); never a URL or path
    std::string view_name;   ///< view within the resource (1..64 bytes)
    std::string partition;   ///< storage partition (0..64 bytes)
    std::string query;       ///< opaque to the UI host (0..2048 bytes)
    ViewLayout layout;
};

enum class ViewState { opening, loading, ready, failed, closed, crashed };

struct Event {
    enum class Kind {
        host_ready,     ///< session established (text = engine name, code = capabilities)
        host_lost,      ///< session ended (text = reason, code = MSIX_UI_IPC_ERR_* or 0); restart may follow
        host_gave_up,   ///< restart limit reached: every open view is closed (view_state). No UI until start(), or an
                        ///< open_view 10 s or more later, which tries again; one before that is refused
        view_state,     ///< view, state
        bridge_message, ///< view, text = JSON from the page (untrusted, size-limited)
        focus_request,  ///< view: a page asked for keyboard focus; grant with set_focus or ignore
        focus_changed,  ///< view (0 = none)
        cursor_changed, ///< code = MSIX_UI_IPC_CURSOR_* or kGameCursor
        error,          ///< code = MSIX_UI_IPC_ERR_*, text = UI-host message (control characters removed). 100
                        ///< (MSIX_UI_IPC_ERR_NOTE) is no error: a line for the log
    };
    Event() = default;
    explicit Event(Kind k) : kind(k) {}
    Kind kind = Kind::error;
    ViewId view = 0;
    ViewState state = ViewState::opening;
    std::uint32_t code = 0;
    std::string text;
};

struct BridgeConfig {
    std::filesystem::path host_executable; ///< absolute; installer-owned folder in production
    std::wstring host_arguments;           ///< appended after the bridge's own arguments
    Isolation isolation = Isolation::appcontainer;
    std::wstring container_name; ///< required: per product and trust domain (sandbox.hpp)
    bool job_ui_limits = true;
    std::size_t job_memory_limit = 2ull << 30;
    std::size_t job_total_memory_limit = 4ull << 30; ///< whole UI-host process tree
    unsigned long job_cpu_rate_percent = 0;          ///< hard CPU cap for the UI host (1..100); 0 = none
    std::vector<std::wstring> host_environment;      ///< extra "NAME=value"; the host never gets the game's environment

    std::uint32_t required_caps = MSIX_UI_IPC_CAP_OFFSCREEN_FRAMES | MSIX_UI_IPC_CAP_SHARED_TEXTURE_FRAMES |
                                  MSIX_UI_IPC_CAP_KEYBOARD_INJECTION | MSIX_UI_IPC_CAP_MOUSE_INJECTION;
    std::uint32_t max_views = MSIX_UI_IPC_MAX_VIEWS;

    std::uint32_t handshake_timeout_ms = 5000;
    std::uint32_t ping_interval_ms = 1000;
    std::uint32_t pong_timeout_ms = 3000;
    std::uint32_t ui_thread_stall_ms = 30000;
    std::uint32_t write_stall_ms = 2000;
    std::uint32_t shutdown_wait_ms = 2000;

    bool auto_restart = true;
    std::uint32_t restart_backoff_ms = 1000; ///< doubles per consecutive failure
    std::uint32_t max_starts_per_minute = 3;

    std::uint32_t bridge_in_messages_per_s = 100; ///< per view, UI -> game
    std::uint32_t bridge_in_bytes_per_s = 1u << 20;
    std::size_t max_queued_input = 256;           ///< game -> UI input messages
    std::size_t max_queued_bridge_per_view = 64;  ///< game -> UI bridge messages

    bool focus_on_click = true;   ///< a click inside an input view gives it keyboard focus
    std::uint32_t escape_key = 0x1B; ///< VK_ESCAPE: never forwarded; clears focus
};

struct BridgeStats {
    std::atomic<std::uint64_t> sessions{0}, frames_shown{0}, frames_stale{0}, acquire_timeouts{0},
        rings_accepted{0}, input_sent{0}, input_dropped{0}, bridge_in{0}, bridge_in_dropped{0}, bridge_out{0},
        protocol_errors{0}, sessions_abandoned{0},
        software_sessions{0}; ///< started with --frames software (the GPU path delivered nothing on this machine)
};

struct ViewInfo {
    ViewId id = 0;
    ViewState state = ViewState::opening;
    std::uint32_t ui_view = 0;
    ViewLayout layout;
    std::uint64_t ring_generation = 0; ///< last generation the render thread opened
    std::uint32_t texture_width = 0, texture_height = 0;
    std::uint64_t shown_seq = 0;
    std::uint32_t cursor = MSIX_UI_IPC_CURSOR_POINTER;
};

/// Adapter LUID of a device, for start().
[[nodiscard]] LUID adapter_luid(ID3D11Device* device) noexcept;

class UiBridge {
public:
    explicit UiBridge(BridgeConfig config);
    ~UiBridge();
    UiBridge(const UiBridge&) = delete;
    UiBridge& operator=(const UiBridge&) = delete;

    // ---- [presentation] -----------------------------------------------------------------
    /// Launches the UI host and sends HELLO; host_ready (or host_lost) follows through pump().
    Status start(LUID adapter, std::uint32_t surface_width, std::uint32_t surface_height, float scale);
    /// SHUTDOWN, waits up to shutdown_wait_ms, then kills the job. Views are kept (closed on
    /// the UI side) and reopened by the next start(). Also waits for earlier stop_async() teardowns, so
    /// no UI host of this bridge outlives the call.
    void stop();
    /// Like stop(), but returns at once (C012): the bridge is idle immediately, so start() may follow
    /// right away; the UI host's grace period and the teardown (up to shutdown_wait_ms plus a bounded
    /// reap) finish on a background thread, which the next stop() or the destructor joins. For callers whose loop must not
    /// stall, such as a client that keeps a network session alive.
    void stop_async();
    /// Once per frame: timeouts, heartbeat, restart, and the events since the last call.
    void pump(std::vector<Event>& events);

    [[nodiscard]] Result<ViewId> open_view(const ViewSpec& spec);
    Status set_layout(ViewId view, const ViewLayout& layout);
    /// C012: draws the view on a quadrilateral of the surface (corners in surface pixels, TL TR BL BR),
    /// perspective-correct, instead of on its bounds; nullopt returns to the bounds. Presentation only: the
    /// UI host keeps rendering at the bounds' size, and input still uses the bounds (map pointer positions
    /// with quad_to_unit first). A quad that is not convex is not drawn.
    Status set_view_quad(ViewId view, const std::optional<Quad>& quad);
    Status close_view(ViewId view);
    /// Grants keyboard focus (0 = none). The game decides; pages only request it.
    Status set_focus(ViewId view);
    /// JSON to a view's page; E_CAPACITY above 65520 bytes, E_QUEUE_FULL when its queue is full.
    Status send_bridge(ViewId view, std::string_view json);
    Status set_surface(std::uint32_t width, std::uint32_t height, float scale);
    Status repaint(ViewId view);

    [[nodiscard]] bool host_ready() const;
    [[nodiscard]] std::uint32_t host_pid() const;
    [[nodiscard]] ViewId focused() const;
    /// MSIX_RT_CAPTURE_* the game should withhold from gameplay now (apply on presentation).
    [[nodiscard]] std::uint32_t desired_capture() const;
    /// MSIX_UI_IPC_CURSOR_* of the view under the pointer, or kGameCursor.
    [[nodiscard]] std::uint32_t cursor() const;
    /// A view has a frame from the UI host that render() has not shown yet (C010: lets a caller skip
    /// composition and Present while nothing changed).
    [[nodiscard]] bool frames_pending() const;
    [[nodiscard]] std::vector<ViewInfo> views() const;
    [[nodiscard]] const BridgeStats& stats() const noexcept;

    // ---- [render] -------------------------------------------------------------------------
    void on_device_created(ID3D11Device* device);
    /// Releases every texture opened on the device (call before the device goes away).
    void on_device_lost();
    /// Takes the newest frame of each view (never waits), then draws the views in z order
    /// with premultiplied alpha over `target`. Leaves the context's state as it found it.
    void render(ID3D11DeviceContext* context, ID3D11RenderTargetView* target, std::uint32_t width,
                std::uint32_t height);

    // ---- [input] ----------------------------------------------------------------------------
    /// Routes one input event; true when the UI consumed it (gameplay should not see it).
    bool route_input(const msix_rt_input_event& event);

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace msix::rt::ui
