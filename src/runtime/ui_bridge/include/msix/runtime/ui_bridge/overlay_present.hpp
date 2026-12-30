// How the UI overlay puts its pictures on the screen (overlay.hpp), and what a log can say about the display.
//
// First way: a DirectComposition swap chain on the graphics card the game's monitor hangs on.
// Second way: drawn by Windows' software adapter and handed over as a plain layered window (UpdateLayeredWindow). Nothing
// of the graphics driver, no swap chain and no overlay plane is involved. Costs CPU time, so only where the first one fails.
//
// The rules here have no window and no clock.
#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

namespace msix::rt::ui {

/// When the first way has to give way. A lost device or a driver update is over within a few seconds and must not count.
class PresentRule {
public:
    static constexpr std::uint64_t kNoDeviceMs = 10000;
    static constexpr int kRounds = 3;
    /// A frame was presented.
    void good() { since_ = 0, rounds_ = 0; }
    /// No device could be made (again). True: use the second way.
    bool no_device(std::uint64_t now) {
        if (!since_)
            since_ = now ? now : 1;
        return now - since_ >= kNoDeviceMs;
    }
    /// A device was made whose every Present failed. True: use the second way.
    bool all_presents_failed() { return ++rounds_ >= kRounds; }

private:
    std::uint64_t since_ = 0;
    int rounds_ = 0;
};

/// Copies premultiplied BGRA rows for a layered window. Windows lets the mouse through where alpha is 0; `solid` makes
/// those pixels 1/255 black instead, so that a page that has the mouse gets all of it.
void layered_pixels(std::uint32_t* to, const void* from, std::size_t from_pitch, std::uint32_t width, std::uint32_t height,
                    bool solid) noexcept;

/// For the log: the adapter that drives this monitor (and whether it is `ours`), the monitor's mode, bits per colour, HDR,
/// overlay planes, and how many graphics cards there are. No window is needed.
[[nodiscard]] std::string describe_display(HMONITOR monitor, LUID ours);

} // namespace msix::rt::ui
