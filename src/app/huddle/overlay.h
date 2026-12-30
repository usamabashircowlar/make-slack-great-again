// "msga --huddle-overlay X Y W H": the lines others draw on the screen I
// share, over that screen itself. A process of its own, on X (GNOME gives no
// Wayland client a window above the others that lets the pointer through;
// XWayland's do): transparent, never in the way of a click, and not there at
// all while nobody draws.
//
// One line per message on stdin, numbers in fractions of the screen:
//   new|edit WHO x y x y x y x y | end WHO | hue WHO N | pos WHO x y
// It answers "overlay-on" once it can draw, and leaves with its stdin.
#pragma once

#include "app/huddle/peer.h"

#include <string>
#include <string_view>

namespace huddle {

inline constexpr std::string_view kOverlayFlag = "--huddle-overlay";

int         runOverlay(int argc, char **argv);
// `who` without spaces.
std::string overlayLine(std::string_view who, const Draw &d);
bool        parseOverlayLine(std::string_view line, std::string &who, Draw &d);

} // namespace huddle
