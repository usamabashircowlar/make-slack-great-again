#include "app/huddle/call.h"

#include "app/huddle/frames.h"
#include "base/crypto.h"
#include "base/log.h"
#include "base/str.h"
#include "base/time.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace huddle {

namespace {

// Chime's audio_status: the meeting is over, or this seat was taken elsewhere.
constexpr uint32_t         kJoinedElsewhere = 301, kMeetingEnded = 410, kCallEnded = 411;
constexpr std::string_view kContent      = "#content"; // a shared screen's attendee ends in it
constexpr int              kTalkingLevel = 3;          // of 100, my own microphone
int64_t                    nowMs() {
    return base::nowSecs() * 1000;
}

constexpr int kTalkingVolume = 42; // -dBov: louder is speech, as Chime's own client has it
constexpr int kSilence       = 127;

// A closed socket or process may be the one whose callback runs now.
template <class T>
void retire(plat::App &app, std::unique_ptr<T> &p) {
    if (p)
        app.post([dead = std::shared_ptr<T>(std::move(p))] {});
}

} // namespace

namespace {
std::string nameOf(const std::vector<Device> &all, int number) {
    for (const Device &d : all)
        if (d.number == number)
            return d.name;
    return {};
}
int numberOf(const std::vector<Device> &all, const std::string &name) {
    if (!name.empty())
        for (const Device &d : all)
            if (d.name == name)
                return d.number;
    return -1;
}
} // namespace

std::string attendeeUser(std::string_view externalUser) {
    const size_t dash = externalUser.rfind('-');
    return std::string(
        dash == std::string_view::npos ? externalUser : externalUser.substr(dash + 1)
    );
}

Call::Call(plat::App &app) : Call(app, Timing()) {}
Call::Call(plat::App &app, Timing timing) : _app(app), _t(timing) {}

Call::~Call() {
    onChanged = nullptr;
    if (_ws && _ws->isOpen())
        _ws->sendBinary(chime::leave(nowMs()));
    stop(_tickTimer);
    stop(_retryTimer);
    stop(_leaveTimer);
}

void Call::stop(plat::TimerId &t) {
    if (t)
        _app.cancelTimer(t);
    t = 0;
}

void Call::changed() {
    if (auto f = onChanged)
        f();
}

void Call::setState(State s) {
    if (_state == s)
        return;
    _state = s;
    changed();
}

void Call::send(std::string frame) {
    if (_ws)
        _ws->sendBinary(frame);
}

void Call::connect(Seat seat, std::string helper) {
    if (_state != State::Joining)
        return; // left while the seat was on its way
    _seat   = std::move(seat);
    _helper = std::move(helper);
    begin();
}

void Call::share(Seat seat, std::string helper) {
    if (_state != State::Joining || _engine)
        return;
    _seat = std::move(seat);
    _seat.attendee += kContent;
    _seat.joinToken += kContent;
    _helper = std::move(helper);
    _share = _muted = true;
    _engine         = std::make_unique<Engine>(_app);
    _engine->onLine = [this](std::string line) { onLine(line); };
    _engine->onExit = [this] { retry("the call engine stopped"); };
    if (!_engine->start(_helper, {"--silent"}))
        return end("engine");
    for (const auto &[slot, wh] : _sizes)
        _engine->send(
            str::concat(
                {"size ",
                 std::to_string(slot),
                 " ",
                 std::to_string(wh.first),
                 " ",
                 std::to_string(wh.second)}
            )
        );
    _engine->send("screen");
    // While the user looks at the picker, everything that shows nothing yet:
    // the signaling, the relay, an offer the engine keeps back. The server is
    // an ocean away for many, and each step a trip there.
    begin();
}

void Call::begin() {
    _troubleSince = base::monotonicMs();
    _tickTimer    = _app.addTimer(std::min(_t.pingMs, 1000), true, [this] { tick(); });
    if (!_share)
        setState(State::Connecting);
    attempt();
}

void Call::fail(std::string error) {
    end(std::move(error));
}

void Call::end(std::string error) {
    if (_state == State::Ended)
        return;
    stop(_tickTimer);
    stop(_retryTimer);
    retire(_app, _engine); // the microphone first
    if (_ws && _ws->isOpen()) {
        // A clean goodbye, so others see me go at once; its answer closes.
        send(chime::leave(nowMs()));
        _ws->onBinary = nullptr;
        _ws->onClosed = nullptr;
        _ws->close();
    }
    retire(_app, _ws);
    _people.clear();
    _videos.clear();
    _camera  = false;
    _talking = false;
    _error   = std::move(error);
    setState(State::Ended);
}

void Call::leave() {
    end({});
}

void Call::drop() {
    retire(_app, _engine);
    retire(_app, _ws);
    _turn    = {};
    _talking = false;
    _watched.clear();
    _allocated = {};
    _media     = false;
}

void Call::attempt() {
    _attemptAt = _heardAt = base::monotonicMs();
    _pings                = 0;
    _stale                = true;
    _joined               = false;
    _ws                   = std::make_unique<net::WebSocket>(_app);
    _ws->onOpen           = [this] { send(chime::join(nowMs())); };
    _ws->onBinary         = [this](std::string m) { onFrame(m); };
    _ws->onClosed         = [this](int code, std::string reason) {
        LOG_INFO("huddle", "signaling closed: %d %s", code, reason.c_str());
        onClosed(code);
    };
    const char *sep = _seat.signalingUrl.find('?') == std::string::npos ? "?" : "&";
    _ws->open(
        str::concat(
            {_seat.signalingUrl,
             sep,
             "X-Chime-Control-Protocol-Version=3&X-Amzn-Chime-Send-Close-On-Error=1"}
        ),
        {{"Sec-WebSocket-Protocol", "_aws_wt_session, " + _seat.joinToken}}
    );
}

void Call::retry(const char *why) {
    if (_state == State::Ended || _retryTimer)
        return;
    if (_share && _state == State::Joining && _engine) {
        // Nobody chose yet, and a choice may take minutes: just the line again.
        LOG_INFO("huddle", "signaling again before a screen is picked: %s", why);
        retire(_app, _ws);
        _joined     = false;
        _retryTimer = _app.addTimer(_t.retryMs, false, [this] {
            _retryTimer = 0;
            attempt();
        });
        return;
    }
    if (_share) {
        LOG_INFO("huddle", "the shared screen ends: %s", why);
        return end("share");
    }
    LOG_INFO("huddle", "reconnecting: %s", why);
    const int64_t now = base::monotonicMs();
    if (_state == State::Live) {
        _troubleSince = now;
        _tries        = 0;
    }
    drop();
    if (now - _troubleSince >= _t.giveUpMs)
        return end(_liveSince ? "lost" : "connect");
    if (_liveSince)
        setState(State::Reconnecting);
    const int wait = std::min(_t.retryMs << std::min(_tries++, 3), 8 * _t.retryMs);
    _retryTimer    = _app.addTimer(wait, false, [this] {
        _retryTimer = 0;
        attempt();
    });
}

void Call::onClosed(int code) {
    // 4xxx: Chime's own words (4410: the meeting is over); no use asking again.
    if (code == 4410 || code == 4403 || code == 4401)
        return end(code == 4410 ? "" : "refused");
    retry("signaling closed");
}

void Call::tick() {
    const int64_t now = base::monotonicMs();
    if (_retryTimer || !_ws)
        return;
    if (now - _heardAt > _t.silenceMs)
        return retry("no answer");
    if (_state != State::Live && !(_share && _state == State::Joining) &&
        now - _attemptAt > _t.connectMs)
        return retry("too slow");
    if (_ws->isOpen() && now - _attemptAt >= int64_t(_pings + 1) * _t.pingMs)
        send(chime::pingPong(nowMs(), false, ++_pings));
}

void Call::startMedia(const chime::Turn &turn) {
    _media = true;
    if (!_engine) { // a shared screen's runs already
        _engine         = std::make_unique<Engine>(_app);
        _engine->onLine = [this](std::string line) { onLine(line); };
        _engine->onExit = [this] { retry("the call engine stopped"); };
        if (!_engine->start(_helper))
            return end("engine");
    }
    _engine->send(_muted ? "mute 1" : "mute 0");
    _mic = _speaker = -1; // this process's own numbers come with its list
    _engine->send("user " + turn.user);
    _engine->send("pass " + turn.password);
    for (const std::string &u : turn.uris)
        _engine->send("uri " + u);
    for (const auto &[slot, wh] : _sizes)
        _engine->send(
            str::concat(
                {"size ",
                 std::to_string(slot),
                 " ",
                 std::to_string(wh.first),
                 " ",
                 std::to_string(wh.second)}
            )
        );
    if (_camera)
        _engine->send("camera " + std::to_string(_cameraNumber));
    watch();
    _engine->send("go");
}

// One stream per camera or screen: the largest that isn't more than is ever
// shown. A slot stays with its attendee while they send.
void Call::onIndex(const std::vector<chime::VideoSource> &sources) {

    std::vector<Video>                      now;
    std::vector<const chime::VideoSource *> best;
    for (const chime::VideoSource &s : sources) {
        if (s.attendee == _seat.attendee)
            continue; // my own camera
        if (!ownScreen && s.attendee == _seat.attendee + std::string(kContent))
            continue; // …and screen
        const auto rank = [](const chime::VideoSource &v) {
            const bool fits = v.width <= frames::kMaxW && v.height <= frames::kMaxH;
            return std::pair(
                fits, fits ? int64_t(v.width) * v.height * 100 + v.kbps : -int64_t(v.width)
            );
        };
        const auto it = std::find_if(best.begin(), best.end(), [&](const auto *b) {
            return b->attendee == s.attendee;
        });
        if (it == best.end())
            best.push_back(&s);
        else if (rank(s) > rank(**it))
            *it = &s;
    }
    for (const chime::VideoSource *s : best) {
        Video v;
        v.screen   = s->attendee.ends_with(kContent);
        v.attendee = s->attendee.substr(0, s->attendee.size() - (v.screen ? kContent.size() : 0));
        v.user     = attendeeUser(s->externalUser);
        v.stream   = s->stream;
        v.mayDraw  = v.screen &&
                     std::find(_drawable.begin(), _drawable.end(), v.attendee) != _drawable.end();
        v.width    = s->width;
        v.height   = s->height;
        for (const Video &old : _videos)
            if (old.attendee == v.attendee && old.screen == v.screen)
                v.slot = old.slot;
        now.push_back(std::move(v));
    }
    std::erase_if(now, [&](Video &v) {
        for (int slot = 1; !v.slot && slot < frames::kSlots; ++slot)
            if (std::none_of(now.begin(), now.end(), [&](const Video &o) {
                    return o.slot == slot;
                }))
                v.slot = slot;
        return !v.slot; // more than there is room for
    });
    if (now == _videos)
        return;
    _videos = std::move(now);
    watch();
    changed();
}

void Call::watch() {
    std::string list;
    if (_watching)
        for (const Video &v : _videos)
            list += str::concat(
                {list.empty() ? "" : ",", std::to_string(v.slot), ":", std::to_string(v.stream)}
            );
    if (!_engine || list == _watched)
        return;
    _watched = list;
    _engine->send("watch " + list);
}

void Call::tellSharing() {
    if (_sharing == Sharing::Nothing || _state != State::Live)
        return;
    const auto say = [&](const std::string &m) {
        send(chime::dataMessage(nowMs(), kPeerTopic, m));
    };
    say(encodeMayDraw(_seat.attendee, _sharing == Sharing::Drawing));
    say(encodeSharing(_seat.attendee, _sharesMonitor));
}

void Call::setSharing(Sharing s, bool monitor) {
    if (_sharing == s && _sharesMonitor == monitor)
        return;
    if (s == Sharing::Nothing && _sharing == Sharing::Drawing)
        send(chime::dataMessage(nowMs(), kPeerTopic, encodeMayDraw(_seat.attendee, false)));
    _sharing       = s;
    _sharesMonitor = monitor;
    tellSharing();
}

void Call::draw(const Draw &d) {
    if (_state == State::Live)
        send(chime::dataMessage(nowMs(), kPeerTopic, encodeDraw(_seat.attendee, d)));
}

void Call::onPeer(const chime::DataMessage &m) {
    PeerMessage p;
    if (m.topic != kPeerTopic || m.attendee.empty() || m.attendee == _seat.attendee ||
        !decodePeer(m.data, p))
        return;
    if (p.mayDraw >= 0) {
        std::erase(_drawable, m.attendee);
        if (p.mayDraw && _drawable.size() < 100)
            _drawable.push_back(m.attendee);
        for (Video &v : _videos)
            if (v.screen && v.attendee == m.attendee)
                v.mayDraw = p.mayDraw != 0;
        changed();
    }
    if (!p.reaction.empty() && onReaction)
        onReaction(m.attendee, p.reaction);
    if (p.draw.kind != Draw::Kind::None && onDraw)
        onDraw(m.attendee, p.draw);
}

void Call::setWatching(bool on) {
    _watching = on;
    watch();
}

void Call::setSize(int slot, int w, int h) {
    auto &have = _sizes[slot];
    if (have == std::pair(w, h) || w <= 0 || h <= 0)
        return;
    have = {w, h};
    if (_engine)
        _engine->send(
            str::concat(
                {"size ", std::to_string(slot), " ", std::to_string(w), " ", std::to_string(h)}
            )
        );
}

void Call::setCamera(bool on, int number) {
    if (on && number >= 0)
        _prefer.camera = nameOf(_cameras, number);
    else if (on)
        number = numberOf(_cameras, _prefer.camera);
    if (_state == State::Ended || (on == _camera && (!on || number == _cameraNumber)))
        return;
    _camera       = on;
    _cameraNumber = number;
    _cameraError.clear();
    if (_engine)
        _engine->send(on ? "camera " + std::to_string(number) : "camera off");
    changed();
}

void Call::onFrame(std::string_view message) {
    chime::Frame f;
    if (!chime::decode(message, f)) {
        LOG_WARN("huddle", "a frame of %d bytes makes no sense", int(message.size()));
        return;
    }
    _heardAt = base::monotonicMs();
    if (f.status) {
        LOG_WARN("huddle", "signaling error %u: %s", f.status, f.error.c_str());
        if (f.status == kMeetingEnded)
            return end({});
        return f.status == 403 || f.status == 401 ? end("refused") : retry("signaling error");
    }
    switch (f.type) {
    case chime::Type::JoinAck:
        _turn   = std::move(f.turn);
        _joined = true;
        if (!_heldOffer.empty()) // made while the line was down
            onLine(std::exchange(_heldOffer, {}));
        break;
    case chime::Type::Index: // the first one says the meeting is ready
        if (!_media && !_turn.uris.empty())
            startMedia(_turn);
        if (_state != State::Ended)
            onIndex(f.videos);
        break;
    case chime::Type::SubscribeAck:
        for (const chime::Allocation &a : f.allocations)
            if (a.label == chime::kCameraLabel) {
                _allocated.stream = a.stream;
                _allocated.group  = a.group;
            }
        if (_engine && !f.sdpAnswer.empty())
            _engine->send("answer " + crypto::base64(f.sdpAnswer));
        break;
    case chime::Type::DataMessage:
        for (const chime::DataMessage &m : f.messages)
            onPeer(m);
        break;
    case chime::Type::PingPong:
        if (f.ping)
            send(chime::pingPong(nowMs(), true, f.pingId));
        break;
    case chime::Type::AudioStatus:
        if (f.audioStatus == kMeetingEnded || f.audioStatus == kCallEnded)
            end({});
        else if (f.audioStatus == kJoinedElsewhere)
            end("elsewhere");
        break;
    case chime::Type::AudioStreams: {
        // Taken up again: this frame lists everybody.
        if (std::exchange(_stale, false))
            _people.clear();
        bool joined = false;
        for (chime::AudioStream &s : f.streams) {
            const auto it = std::find_if(_people.begin(), _people.end(), [&](const Person &p) {
                return s.attendee.empty() ? p.stream == s.id : p.attendee == s.attendee;
            });
            if (s.attendee.empty()) {
                if (it != _people.end() && s.muted < 0)
                    _people.erase(it);
                else if (it != _people.end())
                    it->muted = s.muted != 0;
                continue;
            }
            joined |= it == _people.end();
            Person &p  = it != _people.end() ? *it : _people.emplace_back();
            p.stream   = s.id;
            p.muted    = s.muted < 0 ? p.muted : s.muted != 0;
            p.attendee = std::move(s.attendee);
            if (!s.externalUser.empty())
                p.user = attendeeUser(s.externalUser);
        }
        for (Person &p : _people)
            p.talking &= !p.muted;
        if (joined)
            tellSharing(); // they missed it
        changed();
        break;
    }
    case chime::Type::AudioMetadata: {
        // A frame with volumes leaves out whoever is silent.
        bool any     = false;
        bool volumes = false;
        for (const chime::AudioLevel &l : f.levels)
            volumes |= l.volume >= 0;
        for (Person &p : _people) {
            int volume = volumes ? kSilence : -1;
            for (const chime::AudioLevel &l : f.levels)
                if (l.id == p.stream) {
                    volume = l.volume >= 0 ? l.volume : volume;
                    if (l.muted >= 0 && p.muted != (l.muted != 0)) {
                        p.muted = l.muted != 0;
                        any     = true;
                    }
                }
            const bool talking = !p.muted && (volume < 0 ? p.talking : volume < kTalkingVolume);
            any |= talking != p.talking;
            p.talking = talking;
        }
        if (any)
            changed();
        break;
    }
    default:
        break;
    }
}

void Call::onLine(const std::string &line) {
    const size_t           space = line.find(' ');
    const std::string_view word  = std::string_view(line).substr(0, space);
    const std::string      arg   = space == std::string::npos ? "" : line.substr(space + 1);
    if (word == "offer" && !_joined) {
        _heldOffer = line;
    } else if (word == "offer") { // B64 SENDING IDS
        const auto  parts = str::split(arg, ' ');
        std::string sdp;
        if (parts.size() < 3 || !crypto::base64Decode(parts[0], &sdp))
            return retry("a broken offer");
        // How Chime knows a client that speaks Unified Plan.
        if (const size_t at = sdp.find("o=-"); at != std::string::npos)
            sdp.replace(at, 3, "o=mozilla-native");
        std::vector<uint32_t> receive;
        if (parts[2] != "-")
            for (const auto id : str::split(parts[2], ','))
                receive.push_back(uint32_t(std::strtoul(std::string(id).c_str(), nullptr, 10)));
        chime::Camera camera = _allocated;
        camera.kbps = parts[1] == "1" ? (_share ? frames::kScreenKbps : frames::kCameraKbps) : 0;
        send(
            chime::subscribe(nowMs(), sdp, _seat.audioHost, _seat.attendee, _muted, receive, camera)
        );
    } else if (word == "frame") {
        int slot = -1, w = 0, h = 0;
        if (std::sscanf(arg.c_str(), "%d %d %d", &slot, &w, &h) != 3 || w <= 0 || h <= 0 ||
            w > frames::kMaxW || h > frames::kMaxH)
            return;
        if (const uint32_t *p = _engine ? _engine->picture(slot) : nullptr; p && onPicture)
            onPicture(slot, p, w, h);
        if (_engine)
            _engine->send("got " + std::to_string(slot));
    } else if (word == "screen-on") {
        int monitor = 0;
        if (std::sscanf(
                arg.c_str(), "%d %d %d %d %d", &monitor, &_place.x, &_place.y, &_place.w, &_place.h
            ) == 5)
            _place.monitor = monitor != 0;
        _attemptAt = _troubleSince = base::monotonicMs(); // the clock runs from the choice
        setState(State::Connecting);
    } else if (word == "screen-off") {
        LOG_INFO("huddle", "the shared screen: %s", arg.c_str());
        end(arg == "cancelled" || arg == "ended" ? "" : "screen");
    } else if (word == "camera-off") {
        LOG_WARN("huddle", "camera: %s", arg.c_str());
        _camera      = false;
        _cameraError = arg;
        changed();
    } else if (word == "state") {
        if (arg == "connected") {
            _tries = 0;
            if (!_liveSince)
                _liveSince = base::monotonicMs();
            setState(State::Live);
            tellSharing(); // again after a dropped line
        } else if (arg == "failed") {
            retry("the media connection failed");
        }
    } else if (word == "level") {
        const bool talking = std::atoi(arg.c_str()) >= kTalkingLevel;
        if (talking != _talking) {
            _talking = talking;
            changed();
        }
    } else if (word == "mic" || word == "speaker" || word == "camera") {
        const size_t at = arg.find(' ');
        if (at != std::string::npos)
            (word == "mic"       ? _newMics
             : word == "speaker" ? _newSpeakers
                                 : _newCameras)
                .push_back({std::atoi(arg.c_str()), arg.substr(at + 1)});
    } else if (word == "devices-end") {
        _mics     = std::exchange(_newMics, {});
        _speakers = std::exchange(_newSpeakers, {});
        _cameras  = std::exchange(_newCameras, {});
        // By name again: the numbers may have moved since the last process.
        if (const int n = numberOf(_mics, _prefer.mic); n != _mic) {
            _mic = n;
            _engine->send("mic " + std::to_string(n));
        }
        if (const int n = numberOf(_speakers, _prefer.speaker); n != _speaker) {
            _speaker = n;
            _engine->send("speaker " + std::to_string(n));
        }
        changed();
    } else if (word == "error") {
        LOG_WARN("huddle", "engine: %s", arg.c_str());
        retry("the call engine failed");
    } else if (word == "warn") {
        LOG_WARN("huddle", "engine: %s", arg.c_str());
    }
}

void Call::setMuted(bool on) {
    if (_muted == on)
        return;
    _muted = on;
    if (_engine)
        _engine->send(on ? "mute 1" : "mute 0"); // the microphone, whatever the network does
    send(chime::mute(nowMs(), on));
    changed();
}

void Call::prefer(Devices d) {
    _prefer = std::move(d);
}

void Call::useMic(int number) {
    _mic        = number;
    _prefer.mic = nameOf(_mics, number);
    if (_engine)
        _engine->send("mic " + std::to_string(number));
    changed();
}

void Call::useSpeaker(int number) {
    _speaker        = number;
    _prefer.speaker = nameOf(_speakers, number);
    if (_engine)
        _engine->send("speaker " + std::to_string(number));
    changed();
}

void Call::react(std::string_view name, std::string_view url) {
    if (_state == State::Live && !name.empty())
        send(chime::dataMessage(nowMs(), kPeerTopic, encodeReaction(_seat.attendee, name, url)));
}

} // namespace huddle
