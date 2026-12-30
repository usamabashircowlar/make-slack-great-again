// The lines people draw on a shared screen (peer.h), as Slack shows them:
// round, 7 px, in the drawer's own pale colour, fading over three seconds
// once they are done. For the huddle's window and for the overlay on my own
// screen. Pure but for the Painter.
#pragma once

#include "app/huddle/peer.h"
#include "gfx/gfx.h"

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace huddle {

class Strokes {
public:
    void       apply(const std::string &who, const Draw &d, int64_t nowMs);
    void       clear() { _lines.clear(); }
    // Lets go of what has faded; false when nothing is left to show.
    bool       tick(int64_t nowMs);
    bool       empty() const { return _lines.empty(); }
    // Into the picture's rect. What it touched is bounds() (glow included).
    void       paint(gfx::Painter &p, gfx::RectF picture, int64_t nowMs) const;
    gfx::RectF bounds(gfx::RectF picture) const;

private:
    struct Line {
        std::vector<std::array<float, 8>> segments;
        int                               hue    = 0;
        int64_t                           heard  = 0;
        int64_t                           fading = 0;     // since when; 0 = not yet
        float                             x = -1, y = -1; // the pencil; x < 0: none
    };
    static constexpr size_t               kMostLines = 32, kMostSegments = 4000;
    std::unordered_map<std::string, Line> _lines;
};

} // namespace huddle
