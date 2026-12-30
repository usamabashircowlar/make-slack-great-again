#include "screens/shell/huddle_stage.h"

#include "base/i18n.h"
#include "base/time.h"
#include "gfx/icons_generated.h"
#include "screens/shell/avatars.h"
#include "screens/shell/huddle_reaction.h"

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace ui;
using gfx::Icon;
using i18n::tr;

namespace shell {

namespace {
// Dark in every theme, as video is watched.
constexpr gfx::Color kBack = 0xFF1A1D21, kTile = 0xFF2C2F34, kChip = 0xB0000000;
constexpr float      kEdge = 6, kTopH = 36;
constexpr float      kGap = 8, kBarH = 68, kStripW = 200;
} // namespace

class HuddleStage::Tile final : public View {
public:
    Tile() {
        style().dir = Dir::None;
        _avatar     = add<Avatar>();
        _avatar->setRadius(10);
        _avatar->setPlaceholder(C::PresenceAway);
        _name = add<Label>("", Font::SmallSemibold, C::AccentText);
        _name->setMaxLines(1);
    }
    void set(const Person &p, Avatars &avatars, screens::Context &ctx) {
        _reaction.set(*this, ctx, p.reaction, 48);
        if (p.slot != who.slot)
            _bmp = {}; // someone else's last picture
        who = p;
        _name->setText(
            p.own      ? tr("You're sharing your screen")
            : p.screen ? i18n::arg(tr("%1's screen"), p.name)
                       : p.name
        );
        _avatar->setBitmap(avatars.get(p.avatar, 72));
        _avatar->setInitial(p.name);
        _avatar->setVisible(_bmp.empty());
        invalidateLayout();
        update();
    }
    void picture(const uint32_t *px, int w, int h) {
        if (_bmp.width() != w || _bmp.height() != h)
            _bmp = gfx::Bitmap(w, h);
        std::memcpy(_bmp.pixels(), px, size_t(w) * size_t(h) * 4);
        if (_avatar->visible())
            _avatar->setVisible(false);
        update();
    }
    bool  has() const { return !_bmp.empty(); }
    // Where the picture lies in the tile.
    RectF pictureRect() const {
        if (_bmp.empty())
            return bounds();
        const float sx = width() / float(_bmp.width()), sy = height() / float(_bmp.height());
        const float k = who.screen ? std::min(sx, sy) : std::max(sx, sy);
        const float w = float(_bmp.width()) * k, h = float(_bmp.height()) * k;
        return {(width() - w) / 2, (height() - h) / 2, w, h};
    }
    void draw(const std::string &by, const huddle::Draw &d) {
        _strokes.apply(by, d, base::monotonicMs());
        animate();
    }
    ~Tile() override {
        if (_timer)
            app()->cancelTimer(_timer);
    }
    uint8_t cursorAt(PointF at) const override {
        return drawable() && pictureRect().contains(at) ? uint8_t(plat::Cursor::Crosshair)
                                                        : View::cursorAt(at);
    }
    bool onEvent(Event &e) override {
        using K = huddle::Draw::Kind;
        if (e.type == EventType::PointerDown && drawable() && e.button == plat::Button::Left &&
            pictureRect().contains(e.pos)) {
            _pen = true;
            say(K::Hue);
            _prev = _mid = at(e.pos);
            _sentAt      = 0;
            return true;
        }
        if (e.type == EventType::PointerMove && _pen) {
            // Thirty a second: Chime takes a hundred messages from one client.
            if (const int64_t now = base::monotonicMs(); now - _sentAt >= 33) {
                _sentAt        = now;
                // From middle to middle of what the hand did, bent at the
                // corner between: a smooth line however it moved.
                const PointF p = at(e.pos), mid{(_prev.x + p.x) / 2, (_prev.y + p.y) / 2};
                curve(_mid, _prev, mid);
                _prev = p;
                _mid  = mid;
            }
            return true;
        }
        if ((e.type == EventType::PointerUp || e.type == EventType::PointerCancel) && _pen) {
            _pen = false;
            curve(_mid, _prev, at(e.pos));
            say(K::End);
            return true;
        }
        return View::onEvent(e);
    }
    void layout() override {
        const float a = std::clamp(std::min(width(), height()) * .4f, 32.f, 72.f);
        _avatar->setFrame({std::round((width() - a) / 2), std::round((height() - a) / 2), a, a});
        _reaction.place({width() - 58, 10, 48, 48});
        const SizeF s = _name->measure(kInf, kInf);
        const float x = who.muted && !who.screen ? 30 : 14;
        _name->setFrame({x, height() - 28, std::min(s.w, width() - x - 14), 20});
    }
    void paint(gfx::Painter &p) override {
        p.save();
        p.clipRoundRect(bounds(), 10);
        p.fillRect(bounds(), kTile);
        if (!_bmp.empty()) {
            // Faces fill their tile; a screen is shown whole.
            const RectF r = pictureRect();
            p.drawBitmap(_bmp.view(), r, gfx::Sampling::Bilinear);
        }
        if (!_strokes.empty())
            _strokes.paint(p, pictureRect(), base::monotonicMs());
        const RectF n = _name->frame();
        p.fillRoundRect({8, height() - 30, n.x + n.w, 24}, 6, kChip);
        if (who.muted && !who.screen)
            gfx::drawIcon(p, Icon::MicOff, {13, height() - 25, 14, 14}, color(C::AccentText));
        p.restore();
        if (who.talking)
            p.strokeRoundRect({1.5f, 1.5f, width() - 3, height() - 3}, 9, 3, color(C::Online));
    }
    Person                                who;
    prim::Fn<void(const huddle::Draw &d)> onDraw;
    int                                   hue = 0;

private:
    bool   drawable() const { return who.screen && !who.own && who.mayDraw && !_bmp.empty(); }
    PointF at(PointF p) const { // as a fraction of the picture
        const RectF r = pictureRect();
        return {std::clamp((p.x - r.x) / r.w, 0.f, 1.f), std::clamp((p.y - r.y) / r.h, 0.f, 1.f)};
    }
    void say(huddle::Draw::Kind kind, const float *points = nullptr) {
        huddle::Draw d;
        d.kind = kind;
        d.item = who.attendee;
        d.hue  = hue;
        if (points)
            std::copy(points, points + 8, d.at);
        draw("me", d);
        if (onDraw)
            onDraw(d);
    }
    void curve(PointF a, PointF bend, PointF b) { // a quadratic, as the cubic it is
        const float p[8] = {
            a.x,
            a.y,
            a.x + (bend.x - a.x) * 2 / 3,
            a.y + (bend.y - a.y) * 2 / 3,
            b.x + (bend.x - b.x) * 2 / 3,
            b.y + (bend.y - b.y) * 2 / 3,
            b.x,
            b.y
        };
        say(huddle::Draw::Kind::New, p);
    }
    void animate() {
        update();
        if (_timer || _strokes.empty())
            return;
        _timer = app()->addTimer(33, true, [this] {
            if (!_strokes.tick(base::monotonicMs())) {
                app()->cancelTimer(_timer);
                _timer = 0;
            }
            update();
        });
    }
    huddle::Strokes _strokes;
    plat::TimerId   _timer = 0;
    bool            _pen   = false;
    PointF          _prev{}, _mid{};
    int64_t         _sentAt = 0;
    Avatar         *_avatar;
    Label          *_name;
    HuddleReaction  _reaction;
    gfx::Bitmap     _bmp;
};

// A round button of the bar below, red while its device is off.
class HuddleStage::Round final : public Clickable {
public:
    Round(Icon icon, std::string name) : _icon(icon) {
        style().size(44, 44).noShrink();
        setRole(Role::Button);
        setTooltip(std::move(name));
    }
    void set(Icon icon, std::string name, bool red) {
        if (_icon == icon && _red == red && _tooltip == name)
            return;
        _icon = icon;
        _red  = red;
        setTooltip(std::move(name));
        update();
    }
    std::string accessibleName() const override { return _tooltip; }
    void        paint(gfx::Painter &p) override {
        const bool on = hovered() || pressed();
        p.fillRoundRect(
            bounds(),
            width() / 2,
            _red ? color(on ? C::DangerFillHover : C::DangerFill)
            : on ? 0xFF4A4E55
                 : 0xFF3A3D43
        );
        gfx::drawIcon(p, _icon, {12, 12, 20, 20}, color(C::AccentText));
    }

private:
    Icon _icon;
    bool _red = false;
};

// A button of the title strip.
class HuddleStage::Chrome final : public Clickable {
public:
    Chrome(Icon icon, std::string name, bool danger) : _icon(icon), _danger(danger) {
        setRole(Role::Button);
        setFocusable(false);
        setTooltip(std::move(name));
    }
    std::string accessibleName() const override { return _tooltip; }
    void        paint(gfx::Painter &p) override {
        if (hovered() || pressed())
            p.fillRect(bounds(), _danger ? color(C::Danger) : 0xFF3A3D43);
        gfx::drawIcon(
            p, _icon, {(width() - 12) / 2, (height() - 12) / 2, 12, 12}, color(C::AccentText)
        );
    }

private:
    Icon _icon;
    bool _danger;
};

HuddleStage::HuddleStage(screens::Context &ctx, Avatars &avatars) : _ctx(ctx), _avatars(avatars) {
    style().dir = Dir::None;
#ifndef __APPLE__
    _top = kTopH;
#endif
    _title = add<Label>("", Font::SmallSemibold, C::AccentText);
    _title->setMaxLines(1);
    _title->setHitTransparent(true);
    _max          = add<Chrome>(Icon::WcMaximize, tr("Maximize"), false);
    _max->onClick = [this] {
        if (onMaximize)
            onMaximize();
    };
    _close          = add<Chrome>(Icon::WcClose, tr("Close"), true);
    _close->onClick = [this] {
        if (onClose)
            onClose();
    };
    for (View *v :
         {static_cast<View *>(_title), static_cast<View *>(_max), static_cast<View *>(_close)})
        v->setVisible(_top > 0);
    _status = add<Label>("", Font::Small, C::AccentText);
    _status->setMaxLines(1);
    _bar = add<View>();
    _bar->style().row().spacing(14).items(Align::Center).justifyContent(Justify::Center);
    const auto round = [&](Icon i, std::string name, prim::Fn<void()> &fn) {
        Round *b   = _bar->add<Round>(i, std::move(name));
        b->onClick = [&fn] {
            if (fn)
                fn();
        };
        return b;
    };
    _mute           = round(Icon::Mic, tr("Mute"), onMute);
    _camera         = round(Icon::VideoOff, tr("Turn camera on"), onCamera);
    _share          = round(Icon::MonitorUp, tr("Share your screen"), onShare);
    _react          = _bar->add<Round>(Icon::Smile, tr("React"));
    _react->onClick = [this] {
        if (onReact)
            onReact(_react->windowRect());
    };
    _leave = round(Icon::LogOut, tr("Leave"), onLeave);
    _leave->set(Icon::LogOut, tr("Leave"), true);
}

HuddleStage::~HuddleStage() = default;

void HuddleStage::show(Look look) {
    if (_look == look)
        return;
    const bool people = _look.people != look.people;
    _look             = std::move(look);
    _status->setText(_look.status);
    _mute->set(
        _look.muted ? Icon::MicOff : Icon::Mic, _look.muted ? tr("Unmute") : tr("Mute"), _look.muted
    );
    _camera->set(
        _look.camera ? Icon::Video : Icon::VideoOff,
        _look.camera ? tr("Turn camera off") : tr("Turn camera on"),
        false
    );
    _share->set(
        _look.sharing ? Icon::MonitorX : Icon::MonitorUp,
        _look.sharing ? tr("Stop sharing") : tr("Share your screen"),
        _look.sharing
    );
    if (people) {
        while (_tiles.size() > _look.people.size()) {
            remove(_tiles.back());
            _tiles.pop_back();
        }
        while (_tiles.size() < _look.people.size())
            _tiles.push_back(add<Tile>());
        for (size_t i = 0; i < _tiles.size(); ++i) {
            _tiles[i]->hue    = hue;
            _tiles[i]->onDraw = [this](const huddle::Draw &d) {
                if (onDraw)
                    onDraw(d);
            };
            _tiles[i]->set(_look.people[i], _avatars, _ctx);
        }
    }
    invalidateLayout();
    update();
}

void HuddleStage::draw(const std::string &who, const huddle::Draw &d) {
    for (Tile *t : _tiles)
        if (t->who.screen && !t->who.own && t->who.attendee == d.item)
            t->draw(who, d);
}

void HuddleStage::picture(int slot, const uint32_t *pixels, int w, int h) {
    for (Tile *t : _tiles)
        if (t->who.slot == slot)
            t->picture(pixels, w, h);
}

bool HuddleStage::hasPicture(int slot) const {
    return std::any_of(_tiles.begin(), _tiles.end(), [&](const Tile *t) {
        return t->who.slot == slot && t->has();
    });
}

RectF HuddleStage::tileRect(size_t i) const {
    return i < _tiles.size() ? _tiles[i]->frame() : RectF{};
}

void HuddleStage::setTitle(std::string title) {
    _title->setText(std::move(title));
    invalidateLayout();
}

plat::HitArea HuddleStage::hitArea(plat::Point p) const {
    using H = plat::HitArea;
    if (_top <= 0 || !window())
        return H::Client;
    const PointF at{float(p.x), float(p.y)};
    if (_close->windowRect().contains(at) || _max->windowRect().contains(at))
        return H::Client;
    if (!window()->native().isMaximized() && !window()->native().isFullscreen()) {
        const bool l = at.x < kEdge, r = at.x >= width() - kEdge;
        const bool t = at.y < kEdge, b = at.y >= height() - kEdge;
        if (t || b) {
            if (l)
                return t ? H::ResizeTopLeft : H::ResizeBottomLeft;
            if (r)
                return t ? H::ResizeTopRight : H::ResizeBottomRight;
            return t ? H::ResizeTop : H::ResizeBottom;
        }
        if (l || r)
            return l ? H::ResizeLeft : H::ResizeRight;
    }
    return at.y < _top ? H::Caption : H::Client;
}

void HuddleStage::layout() {
    _close->setFrame({width() - 44, 0, 44, _top});
    _max->setFrame({width() - 88, 0, 44, _top});
    const SizeF ts = _title->measure(kInf, kInf);
    _title->setFrame({16, (_top - ts.h) / 2, std::min(ts.w, std::max(width() - 120, 1.f)), ts.h});
    // The tiles' box, under the strip.
    const float top = _top > 0 ? _top - kGap : 0;
    const float w = width() - 2 * kGap, h = height() - kBarH - kGap - top;
    _bar->setFrame({0, height() - kBarH, width(), kBarH});
    const SizeF s = _status->measure(kInf, kInf);
    _status->setFrame({16, height() - kBarH + (kBarH - s.h) / 2, std::min(s.w, width() / 3), s.h});
    // `list` in the best grid of 16:9 tiles for the box.
    const auto grid = [](const std::vector<Tile *> &list, RectF box) {
        const int n    = int(list.size());
        int       cols = 1;
        float     best = 0;
        for (int c = 1; c <= n; ++c) {
            const int   rows = (n + c - 1) / c;
            const float tw   = (box.w - kGap * float(c - 1)) / float(c);
            const float th   = (box.h - kGap * float(rows - 1)) / float(rows);
            const float used = std::min(tw, th * 16 / 9);
            if (used > best) {
                best = used;
                cols = c;
            }
        }
        const int   rows = (n + cols - 1) / cols;
        const float tw = std::floor(best), th = std::floor(best * 9 / 16);
        const float y0 = box.y + (box.h - th * float(rows) - kGap * float(rows - 1)) / 2;
        for (int i = 0; i < n; ++i) {
            const int   row = i / cols, in = std::min(cols, n - row * cols);
            const float x0 = box.x + (box.w - tw * float(in) - kGap * float(in - 1)) / 2;
            list[size_t(i)]->setFrame(
                {std::round(x0 + float(i % cols) * (tw + kGap)),
                 std::round(y0 + float(row) * (th + kGap)),
                 std::max(tw, 1.f),
                 std::max(th, 1.f)}
            );
        }
    };
    std::vector<Tile *> faces, screens;
    for (Tile *t : _tiles)
        (t->who.screen && !t->who.own ? screens : faces).push_back(t);
    if (screens.empty()) {
        grid(faces, {kGap, top + kGap, w, h - kGap});
    } else {
        const float each = (h - kGap - kGap * float(screens.size() - 1)) / float(screens.size());
        for (size_t i = 0; i < screens.size(); ++i)
            screens[i]->setFrame(
                {kGap,
                 top + kGap + float(i) * (each + kGap),
                 std::max(w - kStripW - kGap, 1.f),
                 std::max(each, 1.f)}
            );
        grid(faces, {kGap + w - kStripW, top + kGap, kStripW, h - kGap});
    }
    const float scale = window() ? window()->scale() : 1;
    if (onSize)
        for (const Tile *t : _tiles)
            if (t->who.slot >= 0) {
                // A face is cropped to its tile: ask for enough to cover it.
                const float k = t->who.screen ? 1 : 4.f / 3;
                onSize(t->who.slot, int(t->width() * scale * k), int(t->height() * scale * k));
            }
}

void HuddleStage::paint(gfx::Painter &p) {
    p.fillRect(bounds(), kBack);
}

} // namespace shell
