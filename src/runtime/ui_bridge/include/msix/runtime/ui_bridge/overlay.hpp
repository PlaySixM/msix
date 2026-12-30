// UI overlay window (C010): shows UI-bridge views over a game window that offers no rendering
// interface of its own, using only public Windows APIs. No hook, injection or change to the game: the
// overlay is a separate, transparent, top-most window in the overlay's own process that follows the
// game window's client area. DWM composes it over the game, which requires the game to present in a
// window (borderless or windowed), not in exclusive full-screen.
//
// - Rendering: a DirectComposition swap chain with premultiplied alpha. Every frame starts fully
//   transparent; the handler composites (UiBridge::render) into it, so the game shows through.
// - Input: with OverlayInput::none the window is click-through (WS_EX_TRANSPARENT) and never active,
//   so the game keeps all input. With ::mouse it takes the pointer over its area without taking the
//   keyboard; with ::keyboard_mouse it also asks for the foreground, so keys reach the UI. Win32
//   messages become msix_rt_input_event in surface pixels (the game's client pixels).
// - Keys the game sees while IT has focus (hotkeys) can only come from the game host itself; see
//   host_input_link.hpp.
// - Where the swap chain cannot be made or no Present succeeds, a layered window drawn without the graphics card
//   takes over (overlay_present.hpp).
// - Recovery: device loss recreates the device (the handler gets nullptr, then the new device); if the
//   game window disappears (reload, mode change) the overlay looks for the process's new main window
//   for OverlayConfig::refind_ms before reporting OverlayState::target_gone.
//
// Threading: create(), pump() and every handler call run on the thread that created the overlay; call
// pump() once per loop iteration (it does not block, except Present with vsync).
#pragma once

#include "msix/runtime/msix_rt_abi.h"
#include "msix/runtime/sdk/errors.hpp"

#include <d3d11.h>
#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>

namespace msix::rt::ui {

enum class OverlayInput {
    none,          ///< click-through; the game keeps mouse and keyboard
    mouse,         ///< the overlay takes the pointer over its area; the game keeps the keyboard
    keyboard_mouse ///< the overlay also takes the keyboard (asks for the foreground)
};

enum class OverlayState {
    searching,  ///< no target window yet (or looking for the replacement of a lost one)
    shown,      ///< over the target
    hidden,     ///< target minimised or invisible, or another application is in front
    target_gone ///< the target window and its process are gone; stop the UI
};

struct OverlayConfig {
    HWND target = nullptr;    ///< the game window; or 0 with target_pid
    DWORD target_pid = 0;     ///< use this process's main window (largest visible unowned top-level)
    std::uint32_t refind_ms = 15000; ///< after the target window disappears, how long to look for a new one
    bool follow_foreground = true;   ///< hide while neither the game nor the overlay is in front
    bool vsync = false;              ///< Present with sync interval 1 (pump() then blocks for a refresh)
    std::uint32_t max_fps = 60;      ///< pump() renders at most this often (0 = every call); messages always
    const wchar_t* title = L"MSix UI overlay";
    bool layered = false;            ///< start with the second way of showing pictures (overlay_present.hpp)
};

/// Called on the overlay's thread.
class OverlayHandler {
public:
    virtual ~OverlayHandler() = default;
    /// A device was created (first, or after loss), or nullptr: the device is lost, release everything.
    virtual void on_overlay_device(ID3D11Device* device) = 0;
    /// Draw this frame. The target is cleared to transparent; content must be premultiplied alpha.
    virtual void on_overlay_render(ID3D11DeviceContext* context, ID3D11RenderTargetView* target, std::uint32_t width,
                                   std::uint32_t height) = 0;
    /// Input over the overlay. Return true if the UI consumed it.
    virtual bool on_overlay_input(const msix_rt_input_event& event) = 0;
    /// The surface (the target's client area) changed size.
    virtual void on_overlay_resized(std::uint32_t width, std::uint32_t height) { (void)width, (void)height; }
    /// Cursor to show over the overlay: MSIX_UI_IPC_CURSOR_*, or kGameCursor (an arrow).
    virtual std::uint32_t overlay_cursor() { return 0; }
    /// The display scale of the game window changed (DPI / 96; also called once at creation).
    virtual void on_overlay_scale(float scale) { (void)scale; }
    /// Whether this frame must be drawn. When nothing changed, the overlay skips drawing and Present:
    /// DWM keeps showing the last frame, so a static HUD costs no GPU time. A resize, a new device or
    /// becoming visible always draws.
    virtual bool overlay_needs_frame() { return true; }
};

struct OverlayStats {
    std::uint64_t frames = 0, frames_skipped = 0, device_losses = 0, target_changes = 0, input_events = 0,
                  foreground_refused = 0, raised = 0, ///< times the game window had come in front of the overlay
                  present_failures = 0,             ///< Present errors other than a lost device
                  restored = 0,                     ///< times something else had minimised or hidden the overlay
                  occluded = 0;                     ///< presents Windows answered with "covered" (DXGI_STATUS_OCCLUDED)
};

class Overlay {
public:
    Overlay(OverlayConfig config, OverlayHandler& handler);
    ~Overlay();
    Overlay(const Overlay&) = delete;
    Overlay& operator=(const Overlay&) = delete;

    /// Creates the window, device and swap chain on the calling thread.
    Status create();
    /// Messages, target tracking and one frame. Returns the state after the call.
    OverlayState pump();
    /// Destroys everything (the handler gets on_overlay_device(nullptr) first).
    void destroy();

    void set_input(OverlayInput mode);
    [[nodiscard]] OverlayInput input() const;
    [[nodiscard]] OverlayState state() const;
    [[nodiscard]] HWND window() const;
    [[nodiscard]] HWND target() const;
    /// Adapter of the overlay's device: start UI hosts on this LUID (UiBridge::start).
    [[nodiscard]] LUID adapter() const;
    [[nodiscard]] std::uint32_t width() const;
    [[nodiscard]] std::uint32_t height() const;
    /// The overlay window is the foreground window (it receives the keyboard).
    [[nodiscard]] bool has_keyboard() const;
    /// Display scale of the game window (its DPI / 96).
    [[nodiscard]] float scale() const;
    /// The game window covers its whole monitor (borderless full screen, or exclusive full screen, which
    /// DWM does not compose: then the overlay cannot appear; see UI_OVERLAY.md).
    [[nodiscard]] bool target_covers_monitor() const;
    /// Gives the foreground back to the game if the overlay holds it (focus return).
    void return_focus();
    [[nodiscard]] const OverlayStats& stats() const;
    /// One line for a log: the graphics adapter, the size, and what went wrong so far (codes of the last failures).
    [[nodiscard]] std::string describe() const;
    /// One line for a log: the game's monitor (overlay_present.hpp, describe_display).
    [[nodiscard]] std::string display() const;
    /// Changes how pictures are shown (overlay_present.hpp). The window and the device are new ones afterwards; the handler
    /// gets nullptr and the new device, as after a device loss. The overlay does this itself only where the first way fails.
    Status use_layered(bool on);
    [[nodiscard]] bool layered() const;

    /// Test hook: behave as if Present reported device removal.
    void simulate_device_loss();

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

/// The main window of a process: the largest visible, unowned top-level window (0 if none).
[[nodiscard]] HWND main_window_of(DWORD pid) noexcept;

} // namespace msix::rt::ui
