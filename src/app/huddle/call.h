// One huddle I am in: Chime's signaling over a WebSocket (chime.h), the media
// in its own process (engine.h), who is here, who is muted and who talks.
//
//   Joining     the service is asked for a seat (the owner does that)
//   Connecting  signaling, then the media
//   Live        I hear and am heard
//   Reconnecting  the network went: the same seat is taken again, for a minute
//   Ended       for good; `error` says why ("" = I left or it was over)
//
// UI thread only. Callbacks never come from inside the call that caused them,
// save onChanged; the owner may destroy the Call from onChanged only later.
#pragma once

#include "app/huddle/chime.h"
#include "app/huddle/engine.h"
#include "app/huddle/peer.h"
#include "net/net.h"
#include "plat/plat.h"

#include "prim/fn.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace huddle {

// A seat in a meeting, as the service gives it. The token is a secret.
struct Seat {
    std::string signalingUrl, audioHost, attendee, joinToken;
};

struct Person {
    std::string user;     // the service's user id ("" = not told)
    std::string attendee; // one per device
    uint32_t    stream = 0;
    bool        muted = false, talking = false;
};

// A picture in the huddle: someone's camera, or a screen they share.
struct Video {
    int         slot   = 0; // 0 = mine
    uint32_t    stream = 0;
    std::string user, attendee; // without "#content"
    bool        screen = false;
    int         width = 0, height = 0;                   // as sent; 0 = not told
    bool        mayDraw                         = false; // a screen its owner lets us draw on
    bool        operator==(const Video &) const = default;
};

// The screen I share, as the desktop told: whole, and where it is there.
struct SharedPlace {
    bool monitor = false;
    int  x = 0, y = 0, w = 0, h = 0;
};

struct Device {
    int         number = -1; // msga-huddle's
    std::string name;
};

class Call {
public:
    enum class State : uint8_t { Joining, Connecting, Live, Reconnecting, Ended };

    struct Timing { // tests shorten these
        int pingMs = 10'000, silenceMs = 35'000, giveUpMs = 60'000, retryMs = 1'000;
        int connectMs = 20'000; // one attempt
    };

    explicit Call(plat::App &app);
    Call(plat::App &app, Timing timing);
    ~Call();
    Call(const Call &)            = delete;
    Call &operator=(const Call &) = delete;

    void connect(Seat seat, std::string helper);
    // Instead of connect(): shares a screen into the meeting I have `seat` in,
    // as a second participant beside me (that is how Chime does it). The
    // desktop's picker comes first (Joining); nobody sees anything of it before
    // a choice, though the connection is prepared meanwhile.
    // Ends without an error when it is cancelled or stopped from the desktop,
    // and rather than connecting again when the line drops: the picker would
    // come back unasked.
    void share(Seat seat, std::string helper);
    void fail(std::string error); // no seat to be had
    void leave();

    void setMuted(bool on);
    // The devices used last, by name: a number changes with what is plugged
    // in. One that isn't there is waited for ("" = the system's choice).
    struct Devices {
        std::string mic, speaker, camera;
        bool        operator==(const Devices &) const = default;
    };
    void           prefer(Devices d);
    const Devices &preferred() const { return _prefer; }
    void           useMic(int number);
    void           useSpeaker(int number);

    State                      state() const { return _state; }
    const std::string         &error() const { return _error; }
    bool                       muted() const { return _muted; }
    bool                       talking() const { return _talking && !_muted; } // me
    const std::vector<Person> &people() const { return _people; }              // me included
    const std::vector<Device> &mics() const { return _mics; }
    const std::vector<Device> &speakers() const { return _speakers; }
    int                        mic() const { return _mic; }
    int                        speaker() const { return _speaker; }
    int64_t     liveSinceMs() const { return _liveSince; } // monotonic; 0 = never yet
    const Seat &seat() const { return _seat; }

    // My camera: number as in cameras(), -1 = the first.
    void                       setCamera(bool on, int number = -1); // slot 0's picture
    bool                       cameraOn() const { return _camera; }
    int                        cameraNumber() const { return _cameraNumber; }
    const std::string         &cameraError() const { return _cameraError; } // why it went off
    const std::vector<Device> &cameras() const { return _cameras; }
    // The others' pictures: which there are (known even while nobody
    // watches), and whether they are fetched at all.
    const std::vector<Video>  &videos() const { return _videos; }
    void                       setWatching(bool on);
    // The most a slot's picture will be shown at, in pixels.
    void                       setSize(int slot, int w, int h);

    // Of a call that share()s, once Live.
    const SharedPlace &sharedPlace() const { return _place; }

    // Drawing on shared screens (peer.h), on the call I sit in. Sharing: what
    // the others are told, now and as they join.
    enum class Sharing : uint8_t { Nothing, NoDrawing, Drawing };
    void setSharing(Sharing s, bool monitor);
    void draw(const Draw &d);                                          // d.item: whose screen
    prim::Fn<void(const std::string &attendee, const Draw &d)> onDraw; // someone's, mine excluded

    // An emoji for everybody to see over my picture, and theirs over theirs.
    void react(std::string_view name, std::string_view url = {});
    prim::Fn<void(const std::string &attendee, const std::string &name)> onReaction;

    bool             ownScreen = false; // list the screen I share too (tests)
    prim::Fn<void()> onChanged;
    // A new picture of w x h pixels, rows packed; only valid during the call.
    prim::Fn<void(int slot, const uint32_t *pixels, int w, int h)> onPicture;

private:
    void changed();
    void setState(State s);
    void end(std::string error);
    void begin();
    void attempt();
    void drop(); // signaling and media, for another attempt
    void retry(const char *why);
    void onFrame(std::string_view message);
    void onClosed(int code);
    void onLine(const std::string &line);
    void startMedia(const chime::Turn &turn);
    void tick();
    void stop(plat::TimerId &t);
    void onIndex(const std::vector<chime::VideoSource> &sources);
    void watch();
    void tellSharing();
    void onPeer(const chime::DataMessage &m);
    void send(std::string frame);

    plat::App                                   &_app;
    Timing                                       _t;
    Seat                                         _seat;
    std::string                                  _helper, _error;
    State                                        _state = State::Joining;
    std::unique_ptr<net::WebSocket>              _ws;
    std::unique_ptr<Engine>                      _engine;
    chime::Turn                                  _turn;
    std::vector<Person>                          _people;
    std::vector<Device>                          _mics, _speakers, _newMics, _newSpeakers;
    std::vector<Device>                          _cameras, _newCameras;
    std::vector<Video>                           _videos;
    std::string                                  _cameraError, _watched;
    chime::Camera                                _allocated;
    std::unordered_map<int, std::pair<int, int>> _sizes;
    bool                     _camera = false, _watching = false, _share = false, _media = false;
    int                      _cameraNumber = -1;
    SharedPlace              _place;
    Devices                  _prefer;
    Sharing                  _sharing       = Sharing::Nothing;
    bool                     _sharesMonitor = false;
    bool                     _joined        = false; // the server knows us: it takes an offer
    std::string              _heldOffer;
    std::vector<std::string> _drawable; // attendees whose screens we may draw on
    int                      _mic = -1, _speaker = -1;
    bool                     _muted = false, _talking = false, _stale = false;
    int64_t                  _heardAt = 0, _troubleSince = 0, _attemptAt = 0, _liveSince = 0;
    uint32_t                 _pings     = 0;
    int                      _tries     = 0;
    plat::TimerId            _tickTimer = 0, _retryTimer = 0, _leaveTimer = 0;
};

// "TEAM-HUDDLE-USER" (how Slack names an attendee) → USER.
std::string attendeeUser(std::string_view externalUser);

} // namespace huddle
