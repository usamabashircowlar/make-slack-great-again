// What people in a huddle send each other beside sound and pictures: Slack's
// PeerMessage (calls/client/peer_message.proto), over Chime's data messages
// on the topic "data-channel". Drawing on a
// shared screen and emoji reactions so far.
//
// Whoever shares says whether the others may draw (Capabilities), again for
// everyone who joins. A line is Bézier segments in fractions of the picture:
// New adds one, Edit replaces the last, End lets the line fade. ChangeHue
// comes before a line; Position is the pencil, moving without drawing.
// Everything here comes from others: numbers are checked, sizes bounded.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace huddle {

inline constexpr std::string_view kPeerTopic = "data-channel";

struct Draw {
    enum class Kind : uint8_t { None, New, Edit, End, Hue, Position } kind = Kind::None;
    std::string item;       // the attendee whose screen it is on
    float       at[8] = {}; // New, Edit: a, b, c, d as x, y; Position: x, y
    int         hue   = 0;  // Hue: 0..359
};

struct PeerMessage {
    std::string from;         // the attendee, as they say; Chime's own word is better
    int         mayDraw = -1; // Capabilities: 0, 1; -1 = not in this message
    Draw        draw;
    std::string reaction; // an emoji's name, no colons ("tada", "+1::skin-tone-3"); "" = none
};

// False when it isn't one, or a line's numbers make no sense.
bool decodePeer(std::string_view data, PeerMessage &out);

std::string encodeDraw(std::string_view from, const Draw &d);
// `url`: a workspace emoji's picture, for who doesn't have it; else "".
std::string encodeReaction(std::string_view from, std::string_view name, std::string_view url);
std::string encodeMayDraw(std::string_view from, bool yes);
// What is shared: a whole screen, or a window.
std::string encodeSharing(std::string_view from, bool wholeScreen);

} // namespace huddle
