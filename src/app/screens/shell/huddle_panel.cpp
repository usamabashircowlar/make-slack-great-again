#include "screens/shell/huddle_panel.h"

#include "base/i18n.h"
#include "gfx/icons_generated.h"
#include "screens/shell/avatars.h"
#include "screens/shell/nav_chrome.h"

#include <algorithm>

using namespace ui;
using gfx::Icon;
using i18n::tr;

namespace shell {

namespace {
constexpr int   kFacePx = 28;
constexpr float kRing   = 2;
} // namespace

// Someone in the huddle: a green ring while they talk, a small crossed
// microphone while they are muted.
class HuddlePanel::Face final : public View {
public:
    Face() {
        style().size(kFacePx + 2 * kRing + 2, kFacePx + 2 * kRing + 2).noShrink();
        style().dir = Dir::None;
        _avatar     = add<Avatar>();
        _avatar->setRadius(6);
        _avatar->setPlaceholder(C::PresenceAway);
        _avatar->setHitTransparent(true);
        setVisible(false);
    }
    void set(const Person &p, Avatars &avatars) {
        _name = p.name;
        _avatar->setBitmap(avatars.get(p.picture, kFacePx));
        _avatar->setInitial(p.name);
        if (_talking != p.talking || _muted != p.muted) {
            _talking = p.talking;
            _muted   = p.muted;
            update();
        }
        setVisible(true);
    }
    std::string tooltip() const override { return _name; }
    void        layout() override { _avatar->setFrame({kRing + 1, kRing + 1, kFacePx, kFacePx}); }
    void        paint(gfx::Painter &p) override {
        const RectF b = bounds();
        if (_talking)
            p.strokeRoundRect(
                {kRing / 2, kRing / 2, b.w - kRing, b.h - kRing}, 9, kRing, color(C::Online)
            );
    }
    void paintOver(gfx::Painter &p) override {
        if (!_muted)
            return;
        const RectF b = bounds();
        p.fillRoundRect({b.w - 15, b.h - 15, 14, 14}, 7, color(C::DangerFill));
        gfx::drawIcon(p, Icon::MicOff, {b.w - 13, b.h - 13, 10, 10}, color(C::AccentText));
    }

private:
    Avatar     *_avatar;
    std::string _name;
    bool        _talking = false, _muted = false;
};

class HuddlePanel::Pill final : public Clickable {
public:
    Pill(Icon icon, std::string text, C fill, C hover, C ink) {
        setLook({fill, hover, hover, C::None, 6});
        setRole(Role::Button);
        style().row().height(28).padding(8, 0).spacing(6).flex(1);
        style().items(Align::Center).justify = Justify::Center;
        _icon                                = add<IconView>(icon, 14, ink);
        _icon->setHitTransparent(true);
        _text = add<Label>(std::move(text), Font::SmallSemibold, ink);
        _text->setMaxLines(1);
        _text->setHitTransparent(true);
        _text->style().shrink = 1;
    }
    void set(Icon icon, std::string text) {
        _icon->setIcon(icon);
        _text->setText(std::move(text));
    }
    std::string accessibleName() const override { return _text->text(); }

private:
    IconView *_icon;
    Label    *_text;
};

HuddlePanel::HuddlePanel(Avatars &avatars) : _avatars(avatars) {
    style().margins(8, 4, 8, 4).padding(10, 8).spacing(8).noShrink();
    setBackground(C::SidebarHover, 8);

    auto *head = add<View>();
    head->style().row().spacing(8).items(Align::Center);
    _icon       = head->add<IconView>(Icon::Headphones, 16, C::Online);
    auto *names = head->add<Clickable>();
    names->style().flex(1);
    names->setRole(Role::Button);
    names->onClick = [this] {
        if (onTitle)
            onTitle();
    };
    _title = names->add<Label>("", Font::SmallSemibold, C::SidebarText);
    _title->setMaxLines(1);
    _title->setHitTransparent(true);
    _status = names->add<Label>("", Font::Small, C::SidebarTextMuted);
    _status->setMaxLines(2);
    _status->setHitTransparent(true);
    _camera =
        head->add<GlyphButton>(Icon::VideoOff, 24, 14, C::SidebarTextMuted, tr("Turn camera on"));
    _camera->onClick = [this] {
        if (onCamera)
            onCamera();
    };
    _window = head->add<GlyphButton>(
        Icon::Maximize2, 24, 14, C::SidebarTextMuted, tr("Open the huddle window")
    );
    _window->onClick = [this] {
        if (onWindow)
            onWindow();
    };
    _devices = head->add<GlyphButton>(
        Icon::Settings2, 24, 14, C::SidebarTextMuted, tr("Microphone, speakers and camera")
    );
    _devices->onClick = [this] {
        if (onDevices)
            onDevices(_devices->windowRect());
    };

    _faces = add<View>();
    _faces->style().row().spacing(2).items(Align::Center);
    for (Face *&f : _face)
        f = _faces->add<Face>();
    _more = _faces->add<Label>("", Font::Small, C::SidebarTextMuted);

    auto *row = add<View>();
    row->style().row().spacing(8);
    const auto pill = [&](Icon i, std::string text, C fill, C hover, C ink, prim::Fn<void()> &fn) {
        Pill *p    = row->add<Pill>(i, std::move(text), fill, hover, ink);
        p->onClick = [&fn] {
            if (fn)
                fn();
        };
        return p;
    };
    _mute = pill(Icon::Mic, tr("Mute"), C::FormBg, C::FormSunken, C::FormText, onMute);
    _leave =
        pill(Icon::LogOut, tr("Leave"), C::DangerFill, C::DangerFillHover, C::AccentText, onLeave);
    _dismiss = pill(Icon::X, tr("Dismiss"), C::FormBg, C::FormSunken, C::FormText, onDismiss);
    _join    = pill(Icon::Headphones, tr("Join"), C::Online, C::Online, C::AccentText, onJoin);
    setVisible(false);
}

HuddlePanel::~HuddlePanel() = default;

void HuddlePanel::showFaces() {
    const size_t n = _look.people.size();
    for (size_t i = 0; i < kFaces; ++i)
        if (i < n)
            _face[i]->set(_look.people[i], _avatars);
        else
            _face[i]->setVisible(false);
    _more->setText(n > kFaces ? "+" + std::to_string(n - kFaces) : std::string());
    _more->setVisible(n > kFaces);
    _faces->setVisible(n > 0);
}

void HuddlePanel::show(Look look) {
    if (_look == look)
        return;
    const bool people = _look.people != look.people;
    _look             = std::move(look);
    const bool call   = _look.kind == Look::Kind::Call;
    _title->setText(_look.title);
    _status->setText(_look.status);
    _status->setVisible(!_look.status.empty());
    _status->setColor(_look.trouble ? C::FormWarning : C::SidebarTextMuted);
    _mute->set(_look.muted ? Icon::MicOff : Icon::Mic, _look.muted ? tr("Unmute") : tr("Mute"));
    _devices->setVisible(call);
    _camera->setVisible(call);
    _camera->setIcon(_look.camera ? Icon::Video : Icon::VideoOff);
    _camera->setTint(_look.camera ? C::Online : C::SidebarTextMuted);
    _camera->setTooltip(_look.camera ? tr("Turn camera off") : tr("Turn camera on"));
    _window->setVisible(call);
    _mute->setVisible(call);
    _leave->setVisible(call);
    _join->setVisible(!call);
    _dismiss->setVisible(!call);
    if (people)
        showFaces();
    _faces->setVisible(!_look.people.empty());
    setVisible(_look.kind != Look::Kind::None);
}

} // namespace shell
