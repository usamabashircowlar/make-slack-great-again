#include "app/huddle/strokes.h"

#include <algorithm>
#include <cmath>

namespace huddle {

namespace {

constexpr float   kWidth = 7, kThinner = 3, kGlow = 5;
constexpr int64_t kFadeMs = 3000, kForgottenMs = 8000; // an End that never came

gfx::Color hsl(int hue, float s, float l, float alpha) {
    const float c = (1 - std::fabs(2 * l - 1)) * s, h = float(hue) / 60;
    const float x = c * (1 - std::fabs(std::fmod(h, 2.f) - 1)), m = l - c / 2;
    const float rgb[6][3] = {{c, x, 0}, {x, c, 0}, {0, c, x}, {0, x, c}, {x, 0, c}, {c, 0, x}};
    const auto &k         = rgb[std::clamp(int(h), 0, 5)];
    const auto  byte = [](float v) { return uint32_t(std::lround(std::clamp(v, 0.f, 1.f) * 255)); };
    return byte(alpha) << 24 | byte(k[0] + m) << 16 | byte(k[1] + m) << 8 | byte(k[2] + m);
}

} // namespace

void Strokes::apply(const std::string &who, const Draw &d, int64_t nowMs) {
    using K = Draw::Kind;
    if (d.kind == K::None || (_lines.size() >= kMostLines && !_lines.count(who)))
        return;
    Line &l = _lines[who];
    l.heard = nowMs;
    switch (d.kind) {
    case K::New:
    case K::Edit: {
        if (l.fading) { // the last one still fades: this is another
            l.segments.clear();
            l.fading = 0;
        }
        std::array<float, 8> s;
        std::copy(std::begin(d.at), std::end(d.at), s.begin());
        if (d.kind == K::Edit && !l.segments.empty())
            l.segments.back() = s;
        else if (l.segments.size() < kMostSegments)
            l.segments.push_back(s);
        l.x = -1;
        break;
    }
    case K::End:
        l.x = -1;
        if (!l.fading)
            l.fading = std::max<int64_t>(nowMs, 1);
        break;
    case K::Hue:
        l.hue = d.hue;
        break;
    case K::Position:
        l.x = d.at[0];
        l.y = d.at[1];
        break;
    case K::None:
        break;
    }
}

bool Strokes::tick(int64_t nowMs) {
    for (auto it = _lines.begin(); it != _lines.end();) {
        Line &l = it->second;
        if (!l.fading && nowMs - l.heard > kForgottenMs) {
            l.fading = nowMs;
            l.x      = -1;
        }
        const bool gone = l.fading && (nowMs - l.fading >= kFadeMs || l.segments.empty());
        it              = gone ? _lines.erase(it) : std::next(it);
    }
    return !_lines.empty();
}

gfx::RectF Strokes::bounds(gfx::RectF r) const {
    float      x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    const auto add = [&](float x, float y) {
        x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x), y1 = std::max(y1, y);
    };
    for (const auto &[_, l] : _lines) {
        for (const auto &s : l.segments) // a curve stays inside its points' hull
            for (int i = 0; i < 8; i += 2)
                add(s[size_t(i)], s[size_t(i) + 1]);
        if (l.x >= 0)
            add(l.x, l.y);
    }
    if (x1 < x0)
        return {};
    const float pad = kWidth + kGlow;
    return {
        r.x + x0 * r.w - pad,
        r.y + y0 * r.h - pad,
        (x1 - x0) * r.w + 2 * pad,
        (y1 - y0) * r.h + 2 * pad
    };
}

void Strokes::paint(gfx::Painter &p, gfx::RectF r, int64_t nowMs) const {
    p.save();
    p.clipRect(r);
    for (const auto &[_, l] : _lines) {
        const float t =
            l.fading ? std::clamp(float(nowMs - l.fading) / float(kFadeMs), 0.f, 1.f) : 0;
        gfx::Path    path;
        const float *at = nullptr; // where the path stands
        for (const auto &s : l.segments) {
            const auto X = [&](int i) { return r.x + s[size_t(i)] * r.w; };
            const auto Y = [&](int i) { return r.y + s[size_t(i)] * r.h; };
            if (!at || at[0] != s[0] || at[1] != s[1])
                path.moveTo(X(0), Y(1));
            path.cubicTo(X(2), Y(3), X(4), Y(5), X(6), Y(7));
            at = &s[6];
        }
        if (!path.empty()) {
            const float w = kWidth - kThinner * t;
            p.strokePath(path, w + kGlow, hsl(l.hue, .8f, .5f, .3f * (1 - t)));
            p.strokePath(path, w, hsl(l.hue, 1, .75f, 1 - t));
        }
        if (l.x >= 0) {
            const gfx::PointF c{r.x + l.x * r.w, r.y + l.y * r.h};
            p.fillCircle(c, 7, hsl(l.hue, .8f, .5f, .35f));
            p.fillCircle(c, 5, hsl(l.hue, 1, .75f, 1));
        }
    }
    p.restore();
}

} // namespace huddle
