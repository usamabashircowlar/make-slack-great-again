// Shell's huddles: starting, joining and leaving one from wherever that is
// offered (the header, the green banner, a sidebar pill, a notification), and
// the card at the foot of the sidebar (huddle_panel.h). The talking is
// huddle::Call's. Without the helper program, or on a service or sign-in that
// can't, a huddle opens in the browser as before.
#include "screens/shell/shell_huddle.h"

#include "app/media/sounds.h"
#include "app/huddle/overlay.h"
#include "base/i18n.h"
#include "base/process.h"
#include "base/str.h"
#include "base/time.h"
#include "screens/shell/header.h"
#include "screens/shell/huddle_panel.h"
#include "screens/shell/sidebar.h"
#ifdef MSGA_HAVE_MESSAGES
#include "screens/messages/emoji_picker.h"
#endif
#include "ui/widgets.h"

#include <algorithm>
#include <cstdio>
#include <utility>

using i18n::tr;
using model::ConvRef;
using model::kNoConv;

namespace shell {

namespace {

constexpr int kReactionMs = 6000;
constexpr int kSpeaker = 1000, kCamera = 2000; // the devices menu: 2 + N is microphone N
constexpr int kRingMs = 3000;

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
    if (error == "share")
        return tr("Your screen is no longer shared: the connection was lost.");
    if (error == "screen")
        return tr("Your screen couldn't be shared: the desktop's screen picker didn't answer.");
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
    _huddlePanel->onLeave  = [this] { leaveHuddle(); };
    _huddlePanel->onCamera = [this] {
        if (_huddles->call)
            setHuddleCamera(!_huddles->call->cameraOn());
    };
    _huddlePanel->onShare   = [this] { shareScreen(!_huddles->share); };
    _huddlePanel->onWindow  = [this] { openHuddleWindow(true); };
    _huddlePanel->onDevices = [this](ui::RectF at) { showHuddleDevices(at); };
    _huddlePanel->onReact   = [this](ui::RectF at) { pickHuddleReaction(_win, at); };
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
    ringHuddle(false);
    closeHuddleWindow();
    _huddles.reset();
}

bool Shell::huddlesHere(const std::string &key) {
    model::Store *st = storeFor(key);
    return st && backendFor(*st).capabilities().huddleCalls && !huddle::Engine::find().empty();
}

HuddleStage *Shell::huddleStage() const {
    return _huddles->stage;
}

ui::Window *Shell::huddleWindow() const {
    return _huddles->window.get();
}

int Shell::huddleRings() const {
    return _huddles->rings;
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
    ringHuddle(false);
    h.opened = false;
    h.cameraError.clear();
    h.at     = where;
    h.notice = {};
    if (h.invite == where)
        h.invite = {};
    h.call            = std::make_unique<huddle::Call>(_ctx.app.platform());
    // Never from inside the Call: it may be done for.
    h.call->onChanged = [this] { huddleSoon(); };
    h.call->onPicture = [this](int slot, const uint32_t *px, int w, int ht) {
        if (_huddles->stage)
            _huddles->stage->picture(slot, px, w, ht);
    };
    h.call->prefer({_settings.huddleMic, _settings.huddleSpeaker, _settings.huddleCamera});
    h.reactions.clear();
    h.call->onReaction = [this](const std::string &who, const std::string &name) {
        showHuddleReaction(who, name);
    };
    h.hue          = int(base::monotonicMs() % 360);
    h.call->onDraw = [this](const std::string &who, const huddle::Draw &d) {
        Huddles &h = *_huddles;
        if (!h.call)
            return;
        if (d.item == h.call->seat().attendee) { // on mine
            if (h.overlay)
                h.overlay->send(huddle::overlayLine(who, d));
        } else if (h.stage) {
            h.stage->draw(who, d);
        }
    };
    h.clock = _ctx.app.addTimer(1000, true, [this] { refreshHuddle(); });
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
    shareScreen(false);
    closeHuddleWindow();
    h.call->onChanged = nullptr;
    h.call->onPicture = nullptr;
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
        if (_huddles->share && _huddles->share->state() == huddle::Call::State::Live &&
            !std::exchange(_huddles->shareTold, true))
            shareLive();
        if (_huddles->share && _huddles->share->state() == huddle::Call::State::Ended) {
            const std::string why = endedText(_huddles->share->error());
            shareScreen(false);
            if (!why.empty())
                showError(why);
        }
        if (_huddles->call && _huddles->call->state() == huddle::Call::State::Ended)
            leaveHuddle();
        else
            refreshHuddle();
    });
}

void Shell::refreshHuddle() {
    using State = huddle::Call::State;
    using Look  = HuddlePanel::Look;
    if (_huddles->invite.conv.empty() || _huddles->call)
        ringHuddle(false);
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
        look.kind = Look::Kind::Invite;
        look.status =
            cv.isDirect() || cv.huddleCaller == model::kNoUser
                ? std::string(tr("Started a huddle"))
                : i18n::arg(
                      tr("%1 is inviting you to a huddle"), st->user(cv.huddleCaller).label()
                  );
        for (const model::UserRef u : cv.huddleParticipants)
            look.people.push_back({std::string(st->user(u).label()), st->user(u).avatar});
        return _huddlePanel->show(std::move(look));
    }
    const huddle::Call &call = *h.call;
    look.kind                = Look::Kind::Call;
    look.muted               = call.muted();
    look.camera              = call.cameraOn();
    look.sharing             = h.share != nullptr;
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
    std::erase_if(h.reactions, [now = base::monotonicMs()](const auto &r) {
        return now >= r.second.until;
    });
    const auto reactionOf = [&](const std::string &attendee) {
        const auto it = h.reactions.find(attendee);
        return it == h.reactions.end() ? std::string() : it->second.name;
    };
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
             mine ? call.muted() : p.muted,
             reactionOf(p.attendee)}
        );
    };
    for (const bool mine : {true, false})
        for (const huddle::Person &p : call.people())
            if (!p.attendee.ends_with("#content") && // a shared screen
                (p.attendee == call.seat().attendee) == mine)
                add(p, mine);
    if (call.state() == State::Live && look.people.size() == 1)
        look.status = str::concat({look.status, " · ", tr("Waiting for others to join")});
    if (h.share && h.share->state() == State::Live)
        look.status += " · " + std::string(tr("Sharing your screen"));
    _huddlePanel->show(std::move(look));
    // Somebody shows something: the window comes up by itself, once.
    if (!call.videos().empty() && !h.opened)
        openHuddleWindow(false);
    refreshHuddleWindow();
    if (h.cameraError != call.cameraError()) {
        h.cameraError = call.cameraError();
        if (!h.cameraError.empty())
            showError(tr("The camera couldn't be used. Another program may have it open."));
    }
}

void Shell::setHuddleCamera(bool on, int number) {
    if (!_huddles->call)
        return;
    _huddles->call->setCamera(on, number);
    keepHuddleDevices();
    if (on)
        openHuddleWindow(true); // to see oneself
}

void Shell::shareScreen(bool on) {
    Huddles &h = *_huddles;
    if (!on) {
        if (!h.share)
            return;
        h.overlay.reset();
        if (h.call)
            h.call->setSharing(huddle::Call::Sharing::Nothing, false);
        h.share->onChanged = nullptr;
        h.share->onPicture = nullptr;
        h.share->leave();
        h.share.reset();
        return refreshHuddle();
    }
    if (h.share || !h.call || h.call->state() != huddle::Call::State::Live)
        return;
    h.share            = std::make_unique<huddle::Call>(_ctx.app.platform());
    h.shareTold        = false;
    h.share->onChanged = [this] { huddleSoon(); };
    h.share->onPicture = [this](int slot, const uint32_t *px, int w, int ht) {
        if (_huddles->stage && slot == 0)
            _huddles->stage->picture(Huddles::kOwnScreen, px, w, ht);
    };
    h.share->setSize(0, 480, 270);
    const huddle::Seat &seat = h.call->seat();
    h.share->share(seat, huddle::Engine::find());
    refreshHuddle();
}

// The choice is for the next huddle too. A device that is away keeps its
// place: only a choice made changes it.
void Shell::keepHuddleDevices() {
    const huddle::Call::Devices &d = _huddles->call->preferred();
    if (d ==
        huddle::Call::Devices{_settings.huddleMic, _settings.huddleSpeaker, _settings.huddleCamera})
        return;
    _settings.huddleMic     = d.mic;
    _settings.huddleSpeaker = d.speaker;
    _settings.huddleCamera  = d.camera;
    saveSettingsSoon();
}

void Shell::pickHuddleReaction(ui::Window &w, ui::RectF at) {
#ifdef MSGA_HAVE_MESSAGES
    if (_huddles->call)
        screens::EmojiPicker::show(w, at, _ctx, [this](const std::string &name) {
            reactInHuddle(name);
        });
#else
    (void)w, (void)at;
#endif
}

void Shell::reactInHuddle(const std::string &name) {
    Huddles &h = *_huddles;
    if (!h.call || h.call->state() != huddle::Call::State::Live)
        return;
    std::string url;
    if (const model::Store *st = storeFor(h.at.key))
        if (std::string image = st->emojiFor(name).image; image.starts_with("https://"))
            url = std::move(image);
    h.call->react(name, url);
    showHuddleReaction(h.call->seat().attendee, name);
}

void Shell::showHuddleReaction(const std::string &attendee, const std::string &name) {
    _huddles->reactions[attendee] = {name, base::monotonicMs() + kReactionMs};
    huddleSoon(); // the clock takes it away
}

void Shell::shareLive() {
    using Sharing                 = huddle::Call::Sharing;
    Huddles                   &h  = *_huddles;
    const huddle::SharedPlace &at = h.share->sharedPlace();
    h.call->setSharing(Sharing::NoDrawing, at.monitor);
    // On a window's picture lines would have to follow the window: only on a
    // whole screen, and only if the overlay can be there.
    if (!at.monitor || at.w <= 0 || at.h <= 0)
        return;
    h.overlay         = std::make_unique<huddle::Engine>(_ctx.app.platform());
    h.overlay->onLine = [this](std::string line) {
        if (line == "overlay-on" && _huddles->call && _huddles->share)
            _huddles->call->setSharing(Sharing::Drawing, true);
    };
    h.overlay->onExit = [this] {
        if (_huddles->call && _huddles->share)
            _huddles->call->setSharing(Sharing::NoDrawing, true);
    };
    std::string exe = base::env("MSGA_HUDDLE_OVERLAY"); // tests
    h.overlay->start(
        exe.empty() ? base::executablePath() : exe,
        {std::string(huddle::kOverlayFlag),
         std::to_string(at.x),
         std::to_string(at.y),
         std::to_string(at.w),
         std::to_string(at.h)}
    );
}

void Shell::openHuddleWindow(bool front) {
    Huddles &h = *_huddles;
    if (!h.call)
        return;
    h.opened = true;
    if (h.window) {
        if (front)
            h.window->native().activate();
        return;
    }
    plat::WindowDesc d;
    d.title   = str::concat({tr("Huddle"), " · ", _huddlePanel->look().title});
    d.size    = {900, 600};
    d.minSize = {420, 320};
#ifndef __APPLE__
    d.decorations = plat::Decorations::Custom;
#endif
    h.window           = std::make_unique<ui::Window>(d);
    ui::Window &w      = *h.window;
    w.onCloseRequested = [this] {
        // Not from inside its own event. The call goes on.
        _ctx.app.platform().post([this, alive = std::weak_ptr<int>(_huddles->alive)] {
            if (!alive.expired())
                closeHuddleWindow();
        });
    };
    w.root().style().row();
    h.stage = w.root().add<HuddleStage>(_ctx, _avatars);
    h.stage->style().flex(1);
    h.stage->setTitle(d.title);
    h.stage->onClose    = [this] { _huddles->window->onCloseRequested(); };
    h.stage->onMaximize = [this] {
        plat::Window &n = _huddles->window->native();
        n.setMaximized(!n.isMaximized());
    };
    w.native().setHitTest([this](plat::Point p) {
        return _huddles->stage ? _huddles->stage->hitArea(p) : plat::HitArea::Client;
    });
    h.stage->onMute   = _huddlePanel->onMute;
    h.stage->onCamera = [this] {
        if (_huddles->call)
            setHuddleCamera(!_huddles->call->cameraOn());
    };
    h.stage->onShare = _huddlePanel->onShare;
    h.stage->onReact = [this](ui::RectF at) {
        if (_huddles->window)
            pickHuddleReaction(*_huddles->window, at);
    };
    h.stage->hue    = h.hue;
    h.stage->onDraw = [this](const huddle::Draw &d) {
        if (_huddles->call)
            _huddles->call->draw(d);
    };
    h.stage->onLeave = [this] {
        _ctx.app.platform().post([this, alive = std::weak_ptr<int>(_huddles->alive)] {
            if (!alive.expired())
                leaveHuddle();
        });
    };
    h.stage->onSize = [this](int slot, int pw, int ph) {
        if (slot == Huddles::kOwnScreen) {
            if (_huddles->share)
                _huddles->share->setSize(0, pw, ph);
        } else if (_huddles->call) {
            _huddles->call->setSize(slot, pw, ph);
        }
    };
    w.native().setDarkChrome(true);
    h.call->setWatching(true);
    refreshHuddleWindow();
}

void Shell::closeHuddleWindow() {
    Huddles &h = *_huddles;
    h.stage    = nullptr;
    if (h.window)
        h.window->native().setHitTest(nullptr);
    h.window.reset();
    if (h.call)
        h.call->setWatching(false); // nobody looks: nothing is fetched
}

void Shell::refreshHuddleWindow() {
    Huddles &h = *_huddles;
    if (!h.stage || !h.call)
        return;
    const huddle::Call &call = *h.call;
    const model::Store *st   = storeFor(h.at.key);
    HuddleStage::Look   look;
    look.muted        = call.muted();
    look.camera       = call.cameraOn();
    look.sharing      = h.share != nullptr;
    look.status       = _huddlePanel->look().status;
    const auto person = [&](const std::string &user) {
        HuddleStage::Person  p;
        const model::UserRef u = st ? st->findUser(user) : model::kNoUser;
        p.name = u == model::kNoUser ? tr("Someone") : std::string(st->user(u).label());
        if (u != model::kNoUser)
            p.avatar = st->user(u).avatar;
        return p;
    };
    for (const huddle::Video &v : call.videos())
        if (v.screen) {
            HuddleStage::Person p = person(v.user);
            p.slot                = v.slot;
            p.screen              = true;
            p.attendee            = v.attendee;
            p.mayDraw             = v.mayDraw;
            look.people.push_back(std::move(p));
        }
    for (const bool mine : {false, true}) // the others first, me last
        for (const huddle::Person &who : call.people()) {
            if ((who.attendee == call.seat().attendee) != mine ||
                who.attendee.ends_with("#content"))
                continue;
            HuddleStage::Person p = person(who.user);
            p.muted               = mine ? call.muted() : who.muted;
            p.talking             = mine ? call.talking() : who.talking;
            if (const auto it = h.reactions.find(who.attendee); it != h.reactions.end())
                p.reaction = it->second.name;
            if (mine && call.cameraOn())
                p.slot = 0;
            for (const huddle::Video &v : call.videos())
                if (!mine && !v.screen && v.attendee == who.attendee)
                    p.slot = v.slot;
            look.people.push_back(std::move(p));
        }
    if (h.share && h.share->state() == huddle::Call::State::Live) {
        HuddleStage::Person p;
        p.slot   = Huddles::kOwnScreen;
        p.screen = p.own = true;
        look.people.push_back(std::move(p));
    }
    h.stage->show(std::move(look));
}

void Shell::ringHuddle(bool on) {
    Huddles &h = *_huddles;
    _ctx.app.cancelTimer(h.ringTimer);
    h.ringTimer = 0;
    if (!on)
        return;
    h.rings         = 0;
    const auto ring = [this] {
        ++_huddles->rings;
        sounds::play(_ctx.app.platform(), sounds::kRingId);
    };
    ring();
    h.ringTimer = _ctx.app.addTimer(kRingMs, true, [this, ring] {
        if (_huddles->rings >= kHuddleRingMs / kRingMs)
            return ringHuddle(false);
        ring();
    });
}

// A huddle began or ended somewhere (huddleChanged's gates passed).
void Shell::huddleInvite(const std::string &key, const model::Conversation &c) {
    const Huddles::Where w{key, c.id};
    if (c.huddleActive && (c.isDirect() || c.huddleAsk) && !(_huddles->call && _huddles->at == w)) {
        _huddles->invite = w;
        if (_settings.notifySound && !_huddles->call)
            ringHuddle(true);
    } else if (!c.huddleActive && _huddles->invite == w)
        _huddles->invite = {};
    else
        return;
    refreshHuddle();
}

// The call is over while the huddle goes on.
void Shell::huddleTaken(const std::string &key, const model::Conversation &c) {
    if (_huddles->invite != Huddles::Where{key, c.id})
        return;
    _huddles->invite = {};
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

void Shell::chooseHuddleDevice(int id) {
    if (!_huddles->call)
        return;
    if (id >= kCamera)
        setHuddleCamera(true, id - kCamera);
    else if (id >= kSpeaker)
        _huddles->call->useSpeaker(id - kSpeaker - 1);
    else
        _huddles->call->useMic(id - 2);
    keepHuddleDevices();
}

void Shell::showHuddleDevices(ui::RectF at) {
    const huddle::Call *call = huddleCall();
    if (!call)
        return;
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
    if (!call->cameras().empty()) {
        items.push_back(ui::MenuItem::separatorItem());
        items.push_back(ui::MenuItem::headerItem(tr("Camera")));
        for (const huddle::Device &dev : call->cameras()) {
            ui::MenuItem i;
            i.id      = kCamera + dev.number;
            i.label   = dev.name;
            i.checked = call->cameraOn() && call->cameraNumber() == dev.number;
            items.push_back(std::move(i));
        }
    }
    ui::Menu::show(
        _win,
        at,
        std::move(items),
        [this](int id) { chooseHuddleDevice(id); },
        ui::Popup::Place::Above
    );
}

} // namespace shell
