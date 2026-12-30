// Host input link (C010): a small shared-memory contract between a game host that can observe its own
// window's input through a supported extension interface, and the process that shows the UI over that
// window (ui_bridge/overlay.hpp). Engine-independent and header-only; it needs no SDK of either side.
//
//   host -> overlay  key transitions seen while the GAME has keyboard focus (the overlay window gets its
//                    own input when it has focus), the host window, and the world state (generation,
//                    ready/lost) so the UI can react to reloads.
//   overlay -> host  which game input classes to withhold this frame, the overlay's process id (so the
//                    host may allow it to take the foreground), and a heartbeat.
//
// Safety rule: the host honours a block request only while the heartbeat is fresh (host_block_flags), so
// an overlay that hangs or dies can never leave the game without input.
//
// Privacy rule: the host forwards only the UI's own hotkeys (is_ui_hotkey), never ordinary typing or
// movement keys. The overlay needs nothing else (it receives its own input while it has focus), and the
// link must not become a channel for everything the player types into the game.
//
// Name: Local\MSix.UiHostLink.v1.<host pid> (one logon session, default DACL: same-user peers only, as
// the host's other local channels). Either side may create it; the first creator stamps the header.
// Single producer per field: the key ring is written only by the host and read only by the overlay.
#pragma once

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <vector>

namespace msix::rt::ui {

inline constexpr std::uint32_t kHostLinkMagic = 0x4B4C4855u; // "UHLK"
inline constexpr std::uint32_t kHostLinkVersion = 1;
inline constexpr std::uint32_t kHostLinkKeys = 64; // ring slots

/// Input classes the overlay may ask the host to withhold (map to the host's own block call).
inline constexpr std::uint32_t kHostBlockKeyboard = 0x1u;
inline constexpr std::uint32_t kHostBlockPadNavigation = 0x2u;
inline constexpr std::uint32_t kHostBlockMouse = 0x4u;

/// A block request older than this is ignored by the host.
inline constexpr std::uint64_t kHostLinkHeartbeatMs = 500;

enum class HostWorld : std::uint32_t { unknown = 0, ready = 1, lost = 2 };

/// The keys a host forwards: the UI's hotkeys (F2-F12). Hosts filter with this before post_key.
[[nodiscard]] constexpr bool is_ui_hotkey(std::uint32_t virtual_key) noexcept {
    // F2-F12, plus the two keys SixM's lobby uses in game: Y opens the chat box and Page Up the player list.
    // Single presses only cross; what is typed into the chat box goes to the overlay itself. (Not Enter: it is the
    // game's confirm key and in-game menus select with it.)
    return (virtual_key >= 0x71 /* VK_F2 */ && virtual_key <= 0x7B /* VK_F12 */) || virtual_key == 0x59 /* Y */ ||
           virtual_key == 0x21 /* VK_PRIOR, Page Up */ ||
           virtual_key == 0x23 /* VK_END */ || virtual_key == 0x2E /* VK_DELETE */;  // a server's sixth and seventh page
}

struct HostKey {
    std::uint32_t virtual_key = 0;
    bool down = false;
    bool repeat = false;
    bool alternate = false; // An alias did not trigger the physical host key.
};

/// Shared layout (fixed; never reorder, add fields only at the end with a new version).
struct HostLinkShared {
    std::uint32_t magic;
    std::uint32_t version;
    std::uint32_t size;
    std::uint32_t reserved0;
    // host -> overlay
    std::atomic<std::uint64_t> key_written; ///< total keys ever written; slot = n % kHostLinkKeys
    std::uint32_t keys[kHostLinkKeys];      ///< vk | down<<16 | repeat<<17
    std::atomic<std::uint64_t> host_window; ///< HWND of the game window (0 = unknown)
    std::atomic<std::uint64_t> world_generation;
    std::atomic<std::uint32_t> world_state; ///< HostWorld
    std::atomic<std::uint32_t> host_alive;  ///< 1 while the host side is attached
    // overlay -> host
    std::atomic<std::uint32_t> block_flags;      ///< kHostBlock*
    std::atomic<std::uint32_t> overlay_pid;
    std::atomic<std::uint64_t> overlay_heartbeat; ///< GetTickCount64 of the last overlay update
};

class HostInputLink {
public:
    enum class Role { host, overlay };

    HostInputLink() = default;
    HostInputLink(const HostInputLink&) = delete;
    HostInputLink& operator=(const HostInputLink&) = delete;
    ~HostInputLink() { close(); }

    /// Opens (or creates) the link of the game process `host_pid`.
    bool open(DWORD host_pid, Role role) noexcept {
        close();
        role_ = role;
        wchar_t name[64];
        std::swprintf(name, 64, L"Local\\MSix.UiHostLink.v1.%lu", static_cast<unsigned long>(host_pid));
        mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      static_cast<DWORD>(sizeof(HostLinkShared)), name);
        if (!mapping_)
            return false;
        const bool created = GetLastError() != ERROR_ALREADY_EXISTS;
        view_ = static_cast<HostLinkShared*>(MapViewOfFile(mapping_, FILE_MAP_WRITE, 0, 0, sizeof(HostLinkShared)));
        if (!view_) {
            close();
            return false;
        }
        if (created) { // zero-filled by the system; stamp the header last
            view_->size = sizeof(HostLinkShared);
            view_->version = kHostLinkVersion;
            std::atomic_thread_fence(std::memory_order_release);
            view_->magic = kHostLinkMagic;
        } else {
            // The other side created it: accept only a matching layout (it may still be stamping).
            for (int i = 0; i < 100 && view_->magic != kHostLinkMagic; ++i)
                Sleep(1);
            if (view_->magic != kHostLinkMagic || view_->version != kHostLinkVersion ||
                view_->size != sizeof(HostLinkShared)) {
                close();
                return false;
            }
        }
        if (role == Role::host) {
            view_->host_alive.store(1);
        } else {
            read_ = view_->key_written.load(); // only keys written from now on
            view_->overlay_pid.store(GetCurrentProcessId());
            view_->overlay_heartbeat.store(GetTickCount64());
        }
        return true;
    }

    void close() noexcept {
        if (view_) {
            if (role_ == Role::host) {
                view_->host_alive.store(0);
                view_->world_state.store(static_cast<std::uint32_t>(HostWorld::lost));
            } else {
                view_->block_flags.store(0); // never leave the game blocked
                view_->overlay_pid.store(0);
            }
            UnmapViewOfFile(view_);
            view_ = nullptr;
        }
        if (mapping_) {
            CloseHandle(mapping_);
            mapping_ = nullptr;
        }
    }
    [[nodiscard]] bool is_open() const noexcept { return view_ != nullptr; }

    // ---- host side (the game process, through its supported extension interface) -----------------
    /// A key transition the game saw while it had focus. On a key press the game (the foreground
    /// process the user is typing into) also lets the overlay take the foreground, so a hotkey that
    /// opens a menu can hand it the keyboard; Windows refuses that to a background process otherwise.
    void post_key(std::uint32_t virtual_key, bool down, bool repeat, bool alternate = false) noexcept {
        if (!view_ || role_ != Role::host || !is_ui_hotkey(virtual_key))
            return; // only the UI's hotkeys cross the link (privacy rule above)
        const std::uint64_t n = view_->key_written.load(std::memory_order_relaxed);
        view_->keys[n % kHostLinkKeys] = (virtual_key & 0xFFFFu) | (down ? 1u << 16 : 0u) |
                                         (repeat ? 1u << 17 : 0u) | (alternate ? 1u << 18 : 0u);
        view_->key_written.store(n + 1, std::memory_order_release);
        if (down && !repeat)
            if (const DWORD pid = view_->overlay_pid.load())
                AllowSetForegroundWindow(pid);
    }
    void set_window(HWND window) noexcept {
        if (view_ && role_ == Role::host)
            view_->host_window.store(reinterpret_cast<std::uint64_t>(window));
    }
    /// World became ready (a new generation) or was lost (loading, reload, quit to menu).
    void set_world(std::uint64_t generation, bool ready) noexcept {
        if (!view_ || role_ != Role::host)
            return;
        view_->world_generation.store(generation);
        view_->world_state.store(static_cast<std::uint32_t>(ready ? HostWorld::ready : HostWorld::lost));
    }
    /// Input classes to withhold this frame: the request, if the overlay is alive. Call every frame.
    [[nodiscard]] std::uint32_t host_block_flags(std::uint64_t now_ms = GetTickCount64()) const noexcept {
        if (!view_ || role_ != Role::host || view_->overlay_pid.load() == 0)
            return 0;
        const std::uint64_t beat = view_->overlay_heartbeat.load();
        if (now_ms < beat || now_ms - beat > kHostLinkHeartbeatMs)
            return 0;
        return view_->block_flags.load();
    }
    /// The overlay process, so the host can AllowSetForegroundWindow it when it asks for the keyboard.
    [[nodiscard]] DWORD overlay_process() const noexcept { return view_ ? view_->overlay_pid.load() : 0; }

    // ---- overlay side ------------------------------------------------------------------------------
    /// Key transitions since the last call. `dropped` counts keys the ring overwrote before they were read.
    void read_keys(std::vector<HostKey>& out, std::uint64_t* dropped = nullptr) noexcept {
        out.clear();
        if (dropped)
            *dropped = 0;
        if (!view_ || role_ != Role::overlay)
            return;
        const std::uint64_t written = view_->key_written.load(std::memory_order_acquire);
        if (written - read_ > kHostLinkKeys) {
            if (dropped)
                *dropped = written - read_ - kHostLinkKeys;
            read_ = written - kHostLinkKeys;
        }
        for (; read_ < written; ++read_) {
            const std::uint32_t v = view_->keys[read_ % kHostLinkKeys];
            out.push_back({v & 0xFFFFu, (v & (1u << 16)) != 0, (v & (1u << 17)) != 0, (v & (1u << 18)) != 0});
        }
        // A slot may have been overwritten while it was read: drop what is no longer in the ring.
        const std::uint64_t now = view_->key_written.load(std::memory_order_acquire);
        if (now - (written - out.size()) > kHostLinkKeys) {
            const std::uint64_t lost = now - (written - out.size()) - kHostLinkKeys;
            out.erase(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(std::min<std::uint64_t>(lost, out.size())));
            if (dropped)
                *dropped += lost;
        }
    }
    /// Asks the host to withhold these classes (0 = none) and refreshes the heartbeat. Call every frame.
    void request_block(std::uint32_t flags) noexcept {
        if (!view_ || role_ != Role::overlay)
            return;
        view_->block_flags.store(flags);
        view_->overlay_heartbeat.store(GetTickCount64());
    }
    [[nodiscard]] HWND host_window() const noexcept {
        return view_ ? reinterpret_cast<HWND>(view_->host_window.load()) : nullptr;
    }
    [[nodiscard]] HostWorld world(std::uint64_t* generation = nullptr) const noexcept {
        if (!view_)
            return HostWorld::unknown;
        if (generation)
            *generation = view_->world_generation.load();
        return static_cast<HostWorld>(view_->world_state.load());
    }
    [[nodiscard]] bool host_attached() const noexcept { return view_ && view_->host_alive.load() != 0; }

private:
    HANDLE mapping_ = nullptr;
    HostLinkShared* view_ = nullptr;
    Role role_ = Role::overlay;
    std::uint64_t read_ = 0;
};

} // namespace msix::rt::ui
