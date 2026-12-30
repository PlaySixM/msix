// Controller navigation for UI pages (C010). msix_ui has no gamepad or spatial navigation, so while a menu
// has the input, a game controller is turned into the keys every page understands, sent the way a real
// key arrives (key down, the text a key makes for Enter " \r", Tab "\t" and Space " ", key up):
//
//   D-pad / left stick   arrows (repeat: 400 ms, then every 90 ms)    A   Enter      B   Escape
//   LB / RB              Shift+Tab / Tab                              X   Space (checkboxes)
//   LT / RT              Page Up / Page Down                          Y   -
//
// Tab/Shift+Tab is the only navigation every page gets; arrows move focus only on pages that handle them
// (inside lists, selects, sliders and radio groups they always work). View and Menu are reported as pad
// hotkeys for the game to use (opening or closing a menu), never sent to a page.
//
// The source is XInput (the first connected pad), loaded at run time; tests inject their own states.
// Header-only; engine-independent.
#pragma once

#include "msix/runtime/msix_rt_abi.h"

#include <windows.h>
#include <xinput.h>

#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace msix::rt::ui {

struct PadState {
    bool connected = false;
    std::uint16_t buttons = 0;          ///< XINPUT_GAMEPAD_* bits
    std::uint8_t left_trigger = 0, right_trigger = 0;
    std::int16_t thumb_lx = 0, thumb_ly = 0;
};

/// The first connected XInput controller. The library is loaded at the first use.
class XInputPad {
public:
    bool read(PadState& s) {
        if (!get_state_) {
            if (tried_)
                return false;
            tried_ = true;
            for (const wchar_t* dll : {L"xinput1_4.dll", L"xinput9_1_0.dll"})
                if (HMODULE m = LoadLibraryW(dll)) {
                    get_state_ = reinterpret_cast<DWORD(WINAPI*)(DWORD, XINPUT_STATE*)>(
                        reinterpret_cast<void*>(GetProcAddress(m, "XInputGetState")));
                    if (get_state_)
                        break;
                }
            if (!get_state_)
                return false;
        }
        for (DWORD user = 0; user < 4; ++user) {
            XINPUT_STATE x{};
            if (get_state_(user, &x) == ERROR_SUCCESS) {
                s.connected = true;
                s.buttons = x.Gamepad.wButtons;
                s.left_trigger = x.Gamepad.bLeftTrigger;
                s.right_trigger = x.Gamepad.bRightTrigger;
                s.thumb_lx = x.Gamepad.sThumbLX;
                s.thumb_ly = x.Gamepad.sThumbLY;
                return true;
            }
        }
        return false;
    }

private:
    DWORD(WINAPI* get_state_)(DWORD, XINPUT_STATE*) = nullptr;
    bool tried_ = false;
};

class GamepadNavigator {
public:
    using Source = std::function<bool(PadState&)>; ///< fills the current state; false = no pad
    struct Event {
        msix_rt_input_event event{};
        std::string text; ///< the text a TEXT event carries
        /// The event, its text pointing into this Event: deliver it before the Event is moved or destroyed.
        const msix_rt_input_event& get() {
            event.text = {text.data(), text.size()};
            return event;
        }
    };

    explicit GamepadNavigator(Source source = {}) : source_(std::move(source)) {
        if (!source_)
            source_ = [this](PadState& s) { return xinput_.read(s); };
    }

    /// Key events since the last poll (append to `out`), and pad hotkeys pressed (VK_GAMEPAD_VIEW/MENU).
    void poll(std::uint64_t now_ms, std::vector<Event>& out, std::vector<std::uint32_t>* hotkeys = nullptr) {
        PadState s;
        if (!source_(s) || !s.connected) {
            release_all(now_ms, out);
            return;
        }
        std::uint32_t down = s.buttons;
        // The left stick and triggers act as digital buttons (half deflection / half pull).
        constexpr int stick = 16384;
        if (s.thumb_ly > stick) down |= kStickUp;
        if (s.thumb_ly < -stick) down |= kStickDown;
        if (s.thumb_lx < -stick) down |= kStickLeft;
        if (s.thumb_lx > stick) down |= kStickRight;
        if (s.left_trigger > 128) down |= kLeftTrigger;
        if (s.right_trigger > 128) down |= kRightTrigger;
        for (const auto& m : kMap) {
            const bool now = (down & m.bit) != 0, was = (held_ & m.bit) != 0;
            if (now && !was) {
                if (m.hotkey) {
                    if (hotkeys)
                        hotkeys->push_back(m.vk);
                } else {
                    press(m, now_ms, out, false);
                    repeat_at_[slot(m.bit)] = now_ms + kRepeatDelayMs;
                }
            } else if (now && was && m.repeats && now_ms >= repeat_at_[slot(m.bit)]) {
                press(m, now_ms, out, true);
                repeat_at_[slot(m.bit)] = now_ms + kRepeatRateMs;
            } else if (!now && was && !m.hotkey) {
                out.push_back(key(MSIX_RT_INPUT_KEY_UP, m.vk, m.shift, now_ms));
            }
        }
        held_ = down;
    }
    /// Releases every held key (call when the menu loses the input).
    void reset(std::uint64_t now_ms, std::vector<Event>& out) { release_all(now_ms, out); }

private:
    // Synthetic bits beyond XInput's 16 button bits.
    static constexpr std::uint32_t kStickUp = 1u << 16, kStickDown = 1u << 17, kStickLeft = 1u << 18,
                                   kStickRight = 1u << 19, kLeftTrigger = 1u << 20, kRightTrigger = 1u << 21;
    static constexpr std::uint64_t kRepeatDelayMs = 400, kRepeatRateMs = 90;
    struct Map {
        std::uint32_t bit, vk;
        const char* text; ///< text a real key press makes, or nullptr
        bool shift, repeats, hotkey;
    };
    static constexpr Map kMap[] = {
        {XINPUT_GAMEPAD_DPAD_UP, VK_UP, nullptr, false, true, false},
        {XINPUT_GAMEPAD_DPAD_DOWN, VK_DOWN, nullptr, false, true, false},
        {XINPUT_GAMEPAD_DPAD_LEFT, VK_LEFT, nullptr, false, true, false},
        {XINPUT_GAMEPAD_DPAD_RIGHT, VK_RIGHT, nullptr, false, true, false},
        {kStickUp, VK_UP, nullptr, false, true, false},
        {kStickDown, VK_DOWN, nullptr, false, true, false},
        {kStickLeft, VK_LEFT, nullptr, false, true, false},
        {kStickRight, VK_RIGHT, nullptr, false, true, false},
        {XINPUT_GAMEPAD_A, VK_RETURN, "\r", false, false, false},
        {XINPUT_GAMEPAD_B, VK_ESCAPE, nullptr, false, false, false},
        {XINPUT_GAMEPAD_X, VK_SPACE, " ", false, false, false},
        {XINPUT_GAMEPAD_LEFT_SHOULDER, VK_TAB, "\t", true, true, false},
        {XINPUT_GAMEPAD_RIGHT_SHOULDER, VK_TAB, "\t", false, true, false},
        {kLeftTrigger, VK_PRIOR, nullptr, false, true, false},
        {kRightTrigger, VK_NEXT, nullptr, false, true, false},
        {XINPUT_GAMEPAD_BACK, 0xD0 /* VK_GAMEPAD_VIEW */, nullptr, false, false, true},
        {XINPUT_GAMEPAD_START, 0xCF /* VK_GAMEPAD_MENU */, nullptr, false, false, true},
    };
    static int slot(std::uint32_t bit) {
        int i = 0;
        while (bit > 1) {
            bit >>= 1;
            ++i;
        }
        return i;
    }
    static Event key(std::uint32_t kind, std::uint32_t vk, bool shift, std::uint64_t now_ms, bool repeat = false) {
        Event e;
        e.event.struct_size = sizeof(msix_rt_input_event);
        e.event.kind = kind;
        e.event.time_us = now_ms * 1000;
        e.event.virtual_key = vk;
        e.event.scan_code = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
        e.event.modifiers = shift ? MSIX_RT_MOD_SHIFT : 0;
        e.event.flags = repeat ? MSIX_RT_INPUT_FLAG_REPEAT : 0;
        return e;
    }
    void press(const Map& m, std::uint64_t now_ms, std::vector<Event>& out, bool repeat) {
        out.push_back(key(MSIX_RT_INPUT_KEY_DOWN, m.vk, m.shift, now_ms, repeat));
        if (m.text) {
            Event t = key(MSIX_RT_INPUT_TEXT, 0, m.shift, now_ms);
            t.text = m.text;
            out.push_back(std::move(t));
        }
    }
    void release_all(std::uint64_t now_ms, std::vector<Event>& out) {
        for (const auto& m : kMap)
            if ((held_ & m.bit) && !m.hotkey)
                out.push_back(key(MSIX_RT_INPUT_KEY_UP, m.vk, m.shift, now_ms));
        held_ = 0;
    }

    Source source_;
    std::uint32_t held_ = 0;
    std::uint64_t repeat_at_[32]{};
    XInputPad xinput_;
};

} // namespace msix::rt::ui
