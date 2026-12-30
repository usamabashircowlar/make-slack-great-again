#include "app/huddle/peer.h"

#include "app/huddle/wire.h"

#include <algorithm>
#include <cmath>

namespace huddle {

using namespace wire;

namespace {

// A fraction of the picture: a stroke may leave it a little.
bool fraction(uint64_t bits, float *out) {
    double d;
    std::memcpy(&d, &bits, 8);
    if (!std::isfinite(d) || d < -1 || d > 2)
        return false;
    *out = float(d);
    return true;
}
void real(std::string &o, uint32_t field, float v) {
    const double d = v;
    char         b[8];
    std::memcpy(b, &d, 8);
    varint(o, uint64_t(field) << 3 | 1);
    o.append(b, 8);
}
// x = 1, y = 2; proto3 leaves a zero out.
bool point(std::string_view data, float *xy) {
    return each(data, [&](Reader &p) {
        return p.field != 1 && p.field != 2 ? true : fraction(p.number, xy + (p.field - 1));
    });
}

bool draw(std::string_view data, Draw &out) {
    const bool ok = each(data, [&](Reader &r) {
        switch (r.field) {
        case 1:
            out.kind = r.number <= 5 ? Draw::Kind(r.number) : Draw::Kind::None;
            return true;
        case 2:
            return each(r.data, [&](Reader &s) {
                return s.field < 1 || s.field > 4 || point(s.data, out.at + 2 * (s.field - 1));
            });
        case 3:
            out.hue = int((int64_t(r.number) % 360 + 360) % 360);
            return true;
        case 4:
            out.item = r.data.substr(0, 128);
            return true;
        case 5:
            return fraction(r.number, out.at);
        case 6:
            return fraction(r.number, out.at + 1);
        default:
            return true;
        }
    });
    return ok && out.kind != Draw::Kind::None;
}

std::string message(uint32_t field, std::string_view body, std::string_view from) {
    std::string o;
    bytes(o, field, body);
    bytes(o, 4, from);
    return o;
}

} // namespace

bool decodePeer(std::string_view data, PeerMessage &out) {
    out = {};
    return each(data, [&](Reader &r) {
        switch (r.field) {
        case 1: { // emoji = 1, type = 2 (3 = a GIF's address: not shown)
            std::string_view name;
            uint64_t         type = 2;
            if (!each(r.data, [&](Reader &e) {
                    if (e.field == 1)
                        name = e.data;
                    else if (e.field == 2)
                        type = e.number;
                    return true;
                }))
                return false;
            if (name.starts_with(':') && name.ends_with(':') && name.size() > 2)
                name = name.substr(1, name.size() - 2);
            const bool sound = !name.empty() && name.size() <= 100 &&
                               std::none_of(name.begin(), name.end(), [](char c) {
                                   return uint8_t(c) <= ' ' || c == '/';
                               });
            if (type != 3 && sound)
                out.reaction = name;
            return true;
        }
        case 2:
            return draw(r.data, out.draw);
        case 4:
            out.from = r.data.substr(0, 128);
            return true;
        case 5: // an empty one says "no": proto3 leaves false out
            out.mayDraw = 0;
            return each(r.data, [&](Reader &c) {
                if (c.field == 1)
                    out.mayDraw = c.number != 0;
                return true;
            });
        default:
            return true;
        }
    });
}

std::string encodeDraw(std::string_view from, const Draw &d) {
    std::string body;
    num(body, 1, uint64_t(d.kind));
    if (d.kind == Draw::Kind::New || d.kind == Draw::Kind::Edit) {
        std::string segment;
        for (uint32_t i = 0; i < 4; ++i) {
            std::string p;
            real(p, 1, d.at[2 * i]);
            real(p, 2, d.at[2 * i + 1]);
            bytes(segment, i + 1, p);
        }
        bytes(body, 2, segment);
    }
    if (d.kind == Draw::Kind::Hue)
        num(body, 3, uint64_t(d.hue));
    bytes(body, 4, d.item);
    if (d.kind == Draw::Kind::Position) {
        real(body, 5, d.at[0]);
        real(body, 6, d.at[1]);
    }
    return message(2, body, from);
}

std::string encodeReaction(std::string_view from, std::string_view name, std::string_view url) {
    std::string body;
    bytes(body, 1, name);
    num(body, 2, 2); // Standard
    if (!url.empty())
        bytes(body, 3, url);
    return message(1, body, from);
}

std::string encodeMayDraw(std::string_view from, bool yes) {
    std::string body;
    num(body, 1, yes);
    return message(5, body, from);
}

std::string encodeSharing(std::string_view from, bool wholeScreen) {
    std::string body;
    bytes(body, 1, wholeScreen ? "desktop:screen" : "desktop:window");
    bytes(body, 2, from);
    return message(15, body, from);
}

} // namespace huddle
