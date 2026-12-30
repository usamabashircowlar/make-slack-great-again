// A screen or window of the user's choice, as a stream of pictures (Linux):
// the desktop's own picker (xdg-desktop-portal's ScreenCast) and then
// PipeWire. Nothing is seen before the user picked something, and the desktop
// shows that it is being shared.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>

namespace huddle {

class Screen {
public:
    // 32-bit pixels, `stride` bytes apart; only valid during the call.
    // redFirst: the bytes go R G B x, else B G R x.
    using Picture =
        std::function<void(const uint8_t *pixels, int stride, int w, int h, bool redFirst)>;
    // It is over, for good: "cancelled" (nothing was picked), "ended" (stopped
    // from the desktop, or the window closed), else what went wrong.
    using Ended = std::function<void(const char *why)>;

    Screen(Picture picture, Ended ended);
    ~Screen(); // stops it; no callback follows. Not from inside one.
    // Shows the picker and returns at once. Both callbacks come from threads
    // of its own. $MSGA_HUDDLE_SCREEN_NODE: that PipeWire node, unasked, after
    // $MSGA_HUDDLE_THINK seconds (tests).
    void start();

    // What was picked, once pictures come: a whole monitor, and where it is on
    // the desktop (in the desktop's units; w = 0: not told).
    struct Place {
        bool monitor = false;
        int  x = 0, y = 0, w = 0, h = 0;
    };
    Place place() const;

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace huddle
