#include "screens/shell/dm_list.h"

#include "base/i18n.h"
#include "base/str.h"
#include "base/time.h"
#include "base/utf8.h"
#include "gfx/icons_generated.h"
#include "prim/sort.h"
#include "screens/shell/message_search.h"
#include "screens/shell/nav_chrome.h"
#include "screens/shell/sidebar_model.h"

#include <algorithm>

using namespace ui;
using gfx::Icon;
using i18n::tr;
using model::ConvKind;
using model::ConvRef;
using model::Ts;

namespace shell {

namespace {

constexpr size_t kMaxRows   = 80; // the rest is found by name
constexpr int    kRefreshMs = 80;
constexpr float  kPic       = 36;

const model::Message *newestOf(const model::Conversation &c) {
    return c.messages.empty() ? nullptr : &c.messages.back();
}
// Its newest message is loaded (or it has none that is known of).
bool previewKnown(const model::Conversation &c) {
    const model::Message *m = newestOf(c);
    return m ? m->ts >= c.latest : !c.latest && !c.hasMoreBefore;
}
Ts lastTs(const model::Conversation &c) {
    const model::Message *m = newestOf(c);
    return m ? std::max(m->ts, c.latest) : c.latest;
}

} // namespace

std::string dmTime(int64_t secs, int64_t now) {
    const int64_t ago = now - secs;
    if (ago < 60)
        return tr("now");
    if (ago < 3600)
        return i18n::arg(tr("%1 min"), str::number(ago / 60));
    if (base::localDay(secs) == base::localDay(now))
        return base::formatTime(secs);
    return base::dayLabel(secs, now);
}

std::vector<ConvRef> dmOrder(const model::Store &store) {
    std::vector<ConvRef> out;
    for (ConvRef c = 0; c < store.conversationCount(); ++c) {
        const model::Conversation &cv = store.conversation(c);
        if (cv.isDirect() && cv.member && !deadDm(store, cv) && (lastTs(cv) || cv.unread))
            out.push_back(c);
    }
    prim::sort(out.begin(), out.end(), [&](ConvRef a, ConvRef b) {
        return lastTs(store.conversation(a)) > lastTs(store.conversation(b));
    });
    return out;
}

class DmList::Row final : public Clickable {
public:
    Row(DmList &list, const Entry &e) : _list(list), conv(e.conv) {
        const bool unread = e.unread > 0;
        setRole(Role::Button);
        setLook({C::None, C::SidebarHover, C::SidebarHover, C::SidebarSelected, 8, C::SidebarText});
        setChecked(e.selected);
        setCursor(plat::Cursor::Hand);
        style().row().padding(8, 8).margins(8, 1, 8, 1).spacing(10).items(Align::Start).noShrink();
        const model::Store        &st = list._ctx.store();
        const model::Conversation &cv = st.conversation(conv);
        auto                      *av = add<Avatar>();
        av->style().size(kPic, kPic).noShrink();
        av->setRadius(6);
        av->setPlaceholder(C::PresenceAway);
        av->setInitial(e.name);
        av->setHitTransparent(true);
        if (!e.picture.empty())
            av->setBitmap(list._avatars.get(e.picture, int(kPic * 2)));
        if (cv.kind == ConvKind::Dm && cv.dmUser != model::kNoUser)
            av->setPresence(
                Avatar::presenceOf(
                    &st.user(cv.dmUser), list._ctx.backend().capabilities().presence
                ),
                C::Sidebar,
                e.selected
            );
        auto *col = add<View>();
        col->style().flex(1).spacing(2);
        col->style().shrink = 1;
        col->setHitTransparent(true);
        const C strong = e.selected ? C::SidebarSelectedText : C::SidebarText;
        const C soft   = e.selected ? C::SidebarSelectedText
                         : unread   ? C::SidebarText
                                    : C::SidebarTextMuted;
        auto   *top    = col->add<View>();
        top->style().row().spacing(8).items(Align::Center);
        top->setHitTransparent(true);
        const auto label = [](View *to, const std::string &s, Font f, C c, int lines) {
            auto *l = to->add<Label>(s, f, c);
            l->setMaxLines(lines);
            l->setHitTransparent(true);
            return l;
        };
        auto *name = label(
            top,
            e.name,
            unread ? Font::BodyBold : Font::Body,
            unread       ? strong
            : e.selected ? strong
                         : C::SidebarTextMuted,
            1
        );
        name->style().flex(1);
        name->style().shrink = 1;
        if (e.muted) {
            auto *off = top->add<IconView>(Icon::BellOff, 12, C::SidebarTextMuted);
            off->style().noShrink();
        }
        label(top, e.time, Font::Small, soft, 1)->style().noShrink();
        auto *bottom = col->add<View>();
        bottom->style().row().spacing(8).items(Align::Start);
        bottom->setHitTransparent(true);
        auto *text = label(bottom, e.preview, Font::Small, soft, 2);
        text->style().flex(1);
        text->style().shrink = 1;
        if (unread && !e.muted)
            bottom->add<Badge>(int(e.unread))->style().noShrink();
        onClick = [this] {
            if (_list._ctx.openConversation)
                _list._ctx.openConversation(conv);
        };
    }
    bool onEvent(Event &e) override {
        if (e.type == EventType::ContextMenu && _list.onMenu) {
            _list.onMenu(conv, e.windowPos);
            return true;
        }
        return Clickable::onEvent(e);
    }
    std::string accessibleName() const override { return _list._ctx.store().displayName(conv); }

private:
    DmList &_list;

public:
    const ConvRef conv;
};

DmList::DmList(screens::Context &ctx, Avatars &avatars) : _ctx(ctx), _avatars(avatars) {
    auto *head = add<View>();
    head->style().row().height(44).padding(16, 4, 10, 0).spacing(6).items(Align::Center);
    head->style().noShrink();
    auto *title = head->add<Label>(tr("Direct messages"), Font::HeaderTitle, C::SidebarText);
    title->setMaxLines(1);
    title->style().flex(1);
    title->style().shrink = 1;
    _unreads              = head->add<Clickable>();
    _unreads->style().row().height(26).padding(8, 0).items(Align::Center).noShrink();
    _unreads->setLook(
        {C::None, C::SidebarHover, C::SidebarHover, C::SidebarSelected, 6, C::SidebarText}
    );
    _unreads->setRole(Role::Button);
    _unreads->setTooltip(tr("Unread only"));
    _unreads->add<Label>(tr("Unreads"), Font::SmallSemibold, C::SidebarText)
        ->setHitTransparent(true);
    _unreads->onClick = [this] { setUnreadsOnly(!_unreadsOnly); };
    auto *compose = head->add<GlyphButton>(Icon::Edit3, 28, 15, C::SidebarText, tr("New message"));
    compose->onClick = [this] {
        if (onCompose)
            onCompose();
    };
    auto *box =
        add<TextField>(tr("Find a DM\xE2\x80\xA6"), TextField::Size::Small, uint16_t(Icon::Search));
    box->style().margins(12, 4, 12, 8).noShrink();
    _field           = &box->edit();
    _field->onChange = [this] { rebuild(); };
    _field->onKey    = [this](const Event &e) {
        if (e.type != EventType::KeyDown)
            return false;
        if (e.key == plat::Key::Escape && !_field->text().empty()) {
            _field->clear();
            return true;
        }
        if ((e.key == plat::Key::Enter || e.key == plat::Key::KpEnter) && !_shown.empty()) {
            const ConvRef c = _shown.front();
            _field->clear();
            if (_ctx.openConversation)
                _ctx.openConversation(c);
            return true;
        }
        return false;
    };
    _scroll = add<ScrollView>();
    _scroll->style().flex(1);
    _scroll->setClickFocus(true);
    _scroll->setThinThumb(C::SidebarScrollbar);
    _scroll->content()->style().padding(0, 0, 0, 8);
    _scroll->onScroll = [this] { fetchNext(); };
    _empty            = add<Label>("", Font::Body, C::SidebarTextMuted);
    _empty->style().padding(16, 8);
    _empty->setVisible(false);
    _observer = _ctx.store.observe(model::Store::kAnyConv, [this](const model::Change &ch) {
        if (ch.thread == 0 && ch.kind != model::ChangeKind::Typing &&
            ch.kind != model::ChangeKind::Jobs)
            refreshSoon();
    });
}

DmList::~DmList() {
    _ctx.app.cancelTimer(_timer);
    _ctx.app.cancelTimer(_clock);
    _ctx.store.unobserve(_observer);
}

void DmList::visibilityChanged(bool on) {
    View::visibilityChanged(on);
    _ctx.app.cancelTimer(_clock);
    _clock = 0;
    if (!on)
        return;
    refreshSoon();
    // "6 min" ages.
    _clock = _ctx.app.addTimer(30'000, true, [this] { refresh(); });
}

void DmList::refreshSoon() {
    if (_timer || !visible())
        return;
    _timer = _ctx.app.addTimer(kRefreshMs, false, [this] {
        _timer = 0;
        refresh();
    });
}

void DmList::clear() {
    ++_generation;
    _fetching = model::kNoConv;
    _asked.clear();
    _entries.clear();
    _unreadsOnly = false;
    _unreads->setChecked(false);
    _selected = model::kNoConv;
    _field->clear();
    rebuild();
}

void DmList::select(ConvRef conv) {
    if (_selected == conv)
        return;
    _selected = conv;
    // The rows stay (this may be one's own click); the list follows.
    for (Row *r : _rows)
        r->setChecked(r->conv == conv);
    refreshSoon();
}

void DmList::setUnreadsOnly(bool on) {
    _unreadsOnly = on;
    _unreads->setChecked(on);
    refresh();
}

DmList::Entry DmList::entryOf(ConvRef c) const {
    const model::Store        &st = _ctx.store();
    const model::Conversation &cv = st.conversation(c);
    Entry                      e;
    e.conv     = c;
    e.name     = st.displayName(c);
    e.unread   = cv.unread;
    e.selected = c == _selected;
    e.muted    = cv.muted;
    if (cv.kind == ConvKind::Dm && cv.dmUser != model::kNoUser)
        e.picture = st.user(cv.dmUser).avatar;
    else
        for (const model::UserRef u : cv.members) // a group: the first of the others
            if (u != st.me && e.picture.empty())
                e.picture = st.user(u).avatar;
    if (const Ts ts = lastTs(cv))
        e.time = dmTime(model::tsSecs(ts), _ctx.backend().nowSecs());
    const model::Message *m = newestOf(cv);
    if (!m || !previewKnown(cv))
        return e;
    std::string text = searchPreview(st, m->text);
    for (const model::File &f : m->files())
        if (text.empty())
            text = f.name;
    for (const model::Attachment &a : m->attachments())
        if (text.empty())
            text = searchPreview(st, !a.text.empty() ? a.text : a.title);
    if (m->user == st.me && st.me != model::kNoUser)
        text = i18n::arg(tr("You: %1"), text);
    e.preview = std::move(text);
    return e;
}

void DmList::refresh() {
    if (visible())
        rebuild();
}

void DmList::rebuild() {
    const model::Store  &st = _ctx.store();
    const std::string    q  = utf8::foldCase(str::trim(_field->text()));
    std::vector<ConvRef> shown;
    for (const ConvRef c : dmOrder(st)) {
        if (shown.size() >= kMaxRows)
            break;
        const model::Conversation &cv = st.conversation(c);
        if (_unreadsOnly && !cv.unread && c != _selected)
            continue;
        if (!q.empty() && !utf8::containsFoldedNeedle(st.displayName(c), q) &&
            !(cv.kind == ConvKind::Dm && cv.dmUser != model::kNoUser &&
              utf8::containsPrefolded(_ctx.people.folded(st, cv.dmUser).folded, q)))
            continue;
        shown.push_back(c);
    }
    std::vector<Entry> entries;
    for (const ConvRef c : shown)
        entries.push_back(entryOf(c));
    // Only what differs is worth new rows: a press on one would be lost.
    if (entries != _entries || shown.size() != _rows.size()) {
        const float y = _scroll->scrollOffset();
        _shown        = std::move(shown);
        _entries      = std::move(entries);
        _rows.clear();
        _scroll->content()->clearChildren();
        for (const Entry &e : _entries)
            _rows.push_back(_scroll->content()->add<Row>(*this, e));
        _scroll->scrollTo(y);
    }
    _empty->setVisible(_shown.empty());
    _empty->setText(
        !q.empty()     ? tr("No direct messages found.")
        : _unreadsOnly ? tr("You're all caught up.")
                       : tr("No direct messages yet.")
    );
    fetchNext();
}

std::string DmList::rowText(size_t i) const {
    if (i >= _entries.size())
        return {};
    const Entry &e = _entries[i];
    return str::concat({e.name, "\n", e.time, "\n", e.preview});
}

void DmList::fetchNext() {
    if (_fetching != model::kNoConv || !visible())
        return;
    const model::Store &st     = _ctx.store();
    const float         top    = _scroll->scrollOffset() - 100;
    const float         bottom = _scroll->scrollOffset() + std::max(_scroll->height(), 600.f) + 100;
    for (size_t i = 0; i < _rows.size(); ++i) {
        // Not laid out yet: about where it will be.
        const float y = _rows[i]->height() > 0 ? _rows[i]->frame().y : float(i) * 58;
        if (y < top || y > bottom)
            continue;
        const ConvRef c = _rows[i]->conv;
        if (c >= st.conversationCount()) // the roster is another: a rebuild is due
            return;
        const model::Conversation &cv = st.conversation(c);
        if (previewKnown(cv))
            continue;
        const auto it = _asked.find(cv.id);
        if (it != _asked.end() && it->second >= cv.latest)
            continue;
        _asked[cv.id]            = cv.latest;
        _fetching                = c;
        std::weak_ptr<int> alive = _alive;
        _ctx.backend().loadHistory(
            c, 0, [this, alive, gen = _generation](bool, const std::string &) {
                if (alive.expired() || gen != _generation)
                    return;
                _fetching = model::kNoConv;
                refreshSoon(); // which goes on with the next one
            }
        );
        return;
    }
}

} // namespace shell
