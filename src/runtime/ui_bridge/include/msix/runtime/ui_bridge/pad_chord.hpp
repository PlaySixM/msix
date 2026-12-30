// A controller chord that opens a page while none is open: hold one button, press another (RB + D-pad Down). Until a
// page is open the game owns the controller, so this only looks, and the game sees both buttons too: choose a chord the
// game does not use.
//
// Cheap enough for a loop that runs a thousand times a second: 30 looks a second with a controller, one a second
// without (XInput is slow for empty slots). Header-only; the source is XInput or, in tests, the caller's.
#pragma once

#include "msix/runtime/ui_bridge/gamepad.hpp"

#include <cstdint>
#include <functional>
#include <utility>

namespace msix::rt::ui {

class PadChord {
public:
    using Source = std::function<bool(PadState&)>;
    PadChord(std::uint16_t hold, std::uint16_t press, Source source = {})
        : hold_(hold), press_(press), source_(std::move(source)) {
        if (!source_)
            source_ = [this](PadState& s) { return xinput_.read(s); };
    }
    PadChord(const PadChord&) = delete;
    PadChord& operator=(const PadChord&) = delete;

    /// True once for each press of the chord. Only the two buttons count: with any other one held it is another chord.
    bool poll(std::uint64_t now_ms) {
        if (now_ms < next_)
            return false;
        PadState s;
        if (!source_(s) || !s.connected) {
            next_ = now_ms + 1000;
            armed_ = false;
            return false;
        }
        next_ = now_ms + 33;
        const bool down = s.buttons == static_cast<std::uint16_t>(hold_ | press_);
        const bool fire = down && armed_;
        armed_ = (s.buttons & press_) == 0; // the second button goes down while the first is held, not the other way round
        return fire;
    }
    /// Call when a page opens or the game goes to the background: buttons held now do not count afterwards.
    void reset() { armed_ = false; }

private:
    std::uint16_t hold_, press_;
    XInputPad xinput_;
    Source source_;
    std::uint64_t next_ = 0;
    bool armed_ = false;
};

} // namespace msix::rt::ui
