// Shell's huddles: starting, joining and leaving one from wherever that is
// offered (the header, the green banner, a sidebar pill, a notification), and
// the card at the foot of the sidebar (huddle_panel.h). The talking is
// huddle::Call's. Without the helper program, or on a service or sign-in that
// can't, a huddle opens in the browser as before.
#include "screens/shell/shell_huddle.h"

#include "base/i18n.h"
#include "base/str.h"
#include "base/time.h"
#include "screens/shell/header.h"
#include "screens/shell/huddle_panel.h"
#include "screens/shell/sidebar.h"
#include "ui/widgets.h"

#include <algorithm>
#include <cstdio>
#include <utility>

using i18n::tr;
using model::ConvRef;
using model::kNoConv;

namespace shell {

namespace {

constexpr int kNoticeMs = 8000;

std::string clockText(int64_t ms) {
    const int64_t s = std::max<int64_t>(0, ms / 1000);
    char          b[32];
    if (s >= 3600)
        std::snprintf(b, sizeof b, "%d:%02d:%02d", int(s / 3600), int(s / 60 % 60), int(s % 60));
    else
        std::snprintf(b, sizeof b, "%d:%02d", int(s / 60), int(s % 60));
    return b;
}

std::string endedText(const std::string &error) {
    if (error.empty())
        return {};
    if (error == "engine")
        return tr("The huddle couldn't start: its helper program didn't run.");
    if (error == "refused")
        return tr("Slack closed the huddle.");
    if (error == "elsewhere")
        return tr("You joined this huddle on another device.");
    if (error == "lost")
        return tr("The connection to the huddle was lost.");
    if (error == "connect")
        return tr("Couldn't connect to the huddle.");
    return error; // the service's words
}

} // namespace

void Shell::buildHuddles() {
    _huddles             = std::make_unique<Huddles>();
    _huddlePanel         = _sidebar->huddlePanel();
    _huddlePanel->onMute = [this] {
        if (_huddles->call)
            _huddles->call->setMuted(!_huddles->call->muted());
    };
    _huddlePanel->onLeave   = [this] { leaveHuddle(); };
    _huddlePanel->onDevices = [this](ui::RectF at) { showHuddleDevices(at); };
    _huddlePanel->onTitle   = [this] {
        const Huddles::Where w = _huddles->call ? _huddles->at : _huddles->invite;
        if (w.conv.empty())
            return;
        if (w.key != _activeKey && onSwitchWorkspace)
            onSwitchWorkspace(w.key);
        const model::Store *st = storeFor(w.key);
        const ConvRef       c  = st ? st->findConversation(w.conv) : kNoConv;
        if (w.key == _activeKey && c != kNoConv)
            open(c);
    };
    _huddlePanel->onJoin = [this] {
        const Huddles::Where w = std::exchange(_huddles->invite, {});
        startHuddle(w.key, w.conv);
        refreshHuddle();
    };
    _huddlePanel->onDismiss = [this] {
        _huddles->invite = {};
        refreshHuddle();
    };
    _ctx.startHuddle = [this](ConvRef c) {
        if (c < _ctx.store().conversationCount())
            startHuddle(_activeKey, _ctx.store().conversation(c).id);
    };
}

void Shell::destroyHuddles() {
    if (!_huddles)
        return;
    _ctx.startHuddle = nullptr;
    leaveHuddle();
    _ctx.app.cancelTimer(_huddles->clock);
    _ctx.app.cancelTimer(_huddles->noticeTimer);
    _huddles.reset();
}

bool Shell::huddlesHere(const std::string &key) {
    model::Store *st = storeFor(key);
    return st && backendFor(*st).capabilities().huddleCalls && !huddle::Engine::find().empty();
}

const huddle::Call *Shell::huddleCall() const {
    return _huddles->call.get();
}

void Shell::startHuddle(const std::string &key, const std::string &convId) {
    model::Store *r = storeFor(key);
    const ConvRef c = r ? r->findConversation(convId) : kNoConv;
    if (c == kNoConv)
        return;
    if (!huddlesHere(key)) {
        if (_ctx.openUrl)
            _ctx.openUrl(huddleJoinUrl(*r, c));
        return;
    }
    Huddles             &h = *_huddles;
    const Huddles::Where where{key, convId};
    if (h.call && h.at == where)
        return;
    leaveHuddle(); // one at a time
    h.at     = where;
    h.notice = {};
    if (h.invite == where)
        h.invite = {};
    h.call            = std::make_unique<huddle::Call>(_ctx.app.platform());
    // Never from inside the Call: it may be done for.
    h.call->onChanged = [this] { huddleSoon(); };
    h.clock           = _ctx.app.addTimer(1000, true, [this] { refreshHuddle(); });
    backendFor(*r).joinHuddle(
        c,
        [this, alive = std::weak_ptr<int>(h.alive), call = h.call.get(), key, convId](
            model::Backend::HuddleSeat seat, std::string error
        ) {
            if (alive.expired())
                return;
            Huddles &h = *_huddles;
            if (h.call.get() != call || h.at != Huddles::Where{key, convId}) {
                // Left while asking: the seat goes straight back.
                model::Store *r = storeFor(key);
                const ConvRef c = r ? r->findConversation(convId) : kNoConv;
                if (c != kNoConv && error.empty())
                    backendFor(*r).leaveHuddle(c, seat);
                return;
            }
            if (!error.empty())
                return h.call->fail(std::move(error));
            h.seat = seat;
            h.call->connect(
                {seat.signalingUrl, seat.audioHost, seat.attendee, seat.joinToken},
                huddle::Engine::find()
            );
        }
    );
    refreshHuddle();
}

void Shell::leaveHuddle() {
    Huddles &h = *_huddles;
    if (!h.call)
        return;
    h.call->onChanged = nullptr;
    h.call->leave();
    if (model::Store *r = storeFor(h.at.key)) {
        const ConvRef c = r->findConversation(h.at.conv);
        if (c != kNoConv && !h.seat.callId.empty())
            backendFor(*r).leaveHuddle(c, h.seat);
    }
    h.notice = endedText(h.call->error());
    h.call.reset();
    h.seat = {};
    _ctx.app.cancelTimer(h.clock);
    h.clock = 0;
    if (!h.notice.empty()) {
        showError(h.notice);
        h.notice.clear();
    }
    refreshHuddle();
}

void Shell::huddleSoon() {
    if (std::exchange(_huddles->refreshing, true))
        return;
    _ctx.app.platform().post([this, alive = std::weak_ptr<int>(_huddles->alive)] {
        if (alive.expired())
            return;
        _huddles->refreshing = false;
        if (_huddles->call && _huddles->call->state() == huddle::Call::State::Ended)
            leaveHuddle();
        else
            refreshHuddle();
    });
}

void Shell::refreshHuddle() {
    using State             = huddle::Call::State;
    using Look              = HuddlePanel::Look;
    Huddles             &h  = *_huddles;
    const Huddles::Where at = h.call ? h.at : h.invite;
    const model::Store  *st = at.conv.empty() ? nullptr : storeFor(at.key);
    const ConvRef        c  = st ? st->findConversation(at.conv) : kNoConv;
    Look                 look;
    if (c == kNoConv)
        return _huddlePanel->show({}); // (a call whose workspace went is ended by detach)
    const model::Conversation &cv = st->conversation(c);
    look.title                    = cv.isDirect() ? st->displayName(c) : "#" + cv.name;
    if (!h.call) {
        look.kind   = Look::Kind::Invite;
        look.status = tr("Started a huddle");
        for (const model::UserRef u : cv.huddleParticipants)
            look.people.push_back({std::string(st->user(u).label()), st->user(u).avatar});
        return _huddlePanel->show(std::move(look));
    }
    const huddle::Call &call = *h.call;
    look.kind                = Look::Kind::Call;
    look.muted               = call.muted();
    switch (call.state()) {
    case State::Joining:
    case State::Connecting:
        look.status = tr("Connecting…");
        break;
    case State::Reconnecting:
        look.status  = tr("Reconnecting…");
        look.trouble = true;
        break;
    case State::Live:
        look.status = clockText(base::monotonicMs() - call.liveSinceMs());
        break;
    case State::Ended:
        break;
    }
    // Me first; someone on two devices once.
    std::vector<std::string> seen;
    const auto               add = [&](const huddle::Person &p, bool mine) {
        if (std::find(seen.begin(), seen.end(), p.user) != seen.end())
            return;
        seen.push_back(p.user);
        const model::UserRef u = st->findUser(p.user);
        look.people.push_back(
            {u == model::kNoUser ? tr("Someone") : std::string(st->user(u).label()),
             u == model::kNoUser ? std::string() : st->user(u).avatar,
             mine ? call.talking() : p.talking,
             mine ? call.muted() : p.muted}
        );
    };
    for (const bool mine : {true, false})
        for (const huddle::Person &p : call.people())
            if ((p.attendee == call.seat().attendee) == mine)
                add(p, mine);
    if (call.state() == State::Live && call.people().size() == 1)
        look.status = str::concat({look.status, " · ", tr("Waiting for others to join")});
    _huddlePanel->show(std::move(look));
}

// A huddle began or ended somewhere (huddleChanged's gates passed).
void Shell::huddleInvite(const std::string &key, const model::Conversation &c) {
    const Huddles::Where w{key, c.id};
    if (c.huddleActive && c.isDirect() && !(_huddles->call && _huddles->at == w))
        _huddles->invite = w;
    else if (!c.huddleActive && _huddles->invite == w)
        _huddles->invite = {};
    else
        return;
    refreshHuddle();
}

void Shell::huddleWorkspaceGone(const std::string &key) {
    if (!_huddles)
        return;
    if (_huddles->call && _huddles->at.key == key)
        leaveHuddle();
    if (_huddles->invite.key == key) {
        _huddles->invite = {};
        refreshHuddle();
    }
}

void Shell::showHuddleDevices(ui::RectF at) {
    const huddle::Call *call = huddleCall();
    if (!call)
        return;
    constexpr int             kSpeaker = 1000;
    std::vector<ui::MenuItem> items;
    const auto                list =
        [&](std::string head, const std::vector<huddle::Device> &all, int now, int base) {
            items.push_back(ui::MenuItem::headerItem(std::move(head)));
            ui::MenuItem d;
            d.id      = base;
            d.label   = tr("System default");
            d.checked = now < 0;
            items.push_back(std::move(d));
            for (const huddle::Device &dev : all) {
                ui::MenuItem i;
                i.id      = base + 1 + dev.number;
                i.label   = dev.name;
                i.checked = now == dev.number;
                items.push_back(std::move(i));
            }
        };
    list(tr("Microphone"), call->mics(), call->mic(), 1);
    items.push_back(ui::MenuItem::separatorItem());
    list(tr("Speakers"), call->speakers(), call->speaker(), kSpeaker);
    ui::Menu::show(
        _win,
        at,
        std::move(items),
        [this](int id) {
            if (!_huddles->call)
                return;
            if (id >= kSpeaker)
                _huddles->call->useSpeaker(id - kSpeaker - 1);
            else
                _huddles->call->useMic(id - 2);
        },
        ui::Popup::Place::Above
    );
}

} // namespace shell
