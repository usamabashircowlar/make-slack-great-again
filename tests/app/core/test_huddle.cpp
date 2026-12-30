// Huddles: Chime's frames (app/huddle/chime.h), a call from its seat to its
// end against a fake signaling server and a fake media process
// (../../support/fake_chime.py), and SlackBackend asking for the seat. No
// sound device is opened and nothing talks to Slack or Amazon.
#include "app/huddle/call.h"
#include "app/huddle/frames.h"
#include "app/slack/slack_backend.h"
#include "support/fake_chime.h"
#include "support/fake_slack_server.h"
#include "support/test.h"

#include <memory>
#include <string>

namespace {

using fakeslack::app;
using fakeslack::pumpFor;
using fakeslack::pumpUntil;
using huddle::Call;
using State = huddle::Call::State;

using fakechime::Chime;
using fakechime::chime;

Call::Timing quick() {
    return {.pingMs = 100, .silenceMs = 2000, .giveUpMs = 1500, .retryMs = 50, .connectMs = 1500};
}
huddle::Seat seat(const Chime &c, const char *path) {
    return {c.url + path, "audio.host:3478", "att-U1", "secret-token"};
}
const huddle::Person *person(const Call &c, std::string_view user) {
    for (const auto &p : c.people())
        if (p.user == user)
            return &p;
    return nullptr;
}

} // namespace

TEST("chime: frames survive the trip, broken ones are refused") {
    namespace ch = huddle::chime;
    ch::Frame f;
    CHECK(ch::decode(ch::pingPong(1'798'000'000'000, false, 300), f));
    CHECK(f.type == ch::Type::PingPong && f.ping && f.pingId == 300);
    CHECK(ch::decode(ch::pingPong(1, true, 1), f) && !f.ping);
    const std::string sub =
        ch::subscribe(1, std::string(700, 's'), "host", "me", true, {0, 12, 300}, {1400});
    CHECK(ch::decode(sub, f) && f.type == ch::Type::Subscribe);
    CHECK(ch::decode(ch::leave(1), f) && f.type == ch::Type::Leave);
    CHECK(!ch::decode("", f));
    CHECK(!ch::decode("\x07xx", f));
    for (size_t n = 1; n < sub.size(); ++n) // cut anywhere: no crash, and mostly no frame
        (void)ch::decode(std::string_view(sub).substr(0, n), f);
    CHECK(!ch::decode(std::string_view(sub).substr(0, sub.size() - 1), f));
    CHECK_STR(huddle::attendeeUser("T1-R1-U2"), "U2");
}

TEST("call: joins, hears who is there, mutes and leaves") {
    Chime &c = chime();
    REQUIRE(!c.url.empty());
    Call call(app(), quick());
    call.connect(seat(c, "/ok"), FAKE_CHIME_SCRIPT);
    CHECK(call.state() == State::Connecting);
    REQUIRE(pumpUntil([&] { return call.state() == State::Live; }));
    CHECK(c.has("open /ok?X-Chime-Control-Protocol-Version=3"));
    CHECK(c.has("_aws_wt_session, secret-token"));
    CHECK(c.has("o=mozilla-native 1 2 host=audio.host:3478 muted=0"));
    CHECK(c.has("engine user tu") && c.has("engine uri turn:x:1?transport=udp"));
    CHECK(!c.has("engine secret-token")); // the token stays in this process
    REQUIRE(call.mics().size() == 1 && call.speakers().size() == 1);
    CHECK_STR(call.mics()[0].name, "Headset");
    REQUIRE(pumpUntil([&] { return person(call, "U2") && person(call, "U2")->talking; }));
    CHECK(person(call, "U1"));
    CHECK(pumpUntil([&] { return call.talking(); }));
    REQUIRE(pumpUntil([&] { return person(call, "U2") && !person(call, "U2")->talking; }));
    REQUIRE(pumpUntil([&] { return person(call, "U2") && person(call, "U2")->muted; }));
    REQUIRE(pumpUntil([&] { return !person(call, "U2"); })); // gone
    call.setMuted(true);
    CHECK(!call.talking());
    CHECK(pumpUntil([&] {
        return person(call, "U1") && person(call, "U1")->muted;
    })); // still there
    CHECK(pumpUntil([&] { return c.has("\nmute 1") && c.has("engine mute 1"); }));
    CHECK(pumpUntil([&] { return c.has("pong 7") && c.has("\nping"); }));
    CHECK(c.count("engine go") == 1); // one media connection, whatever the index does
    call.leave();
    CHECK(call.state() == State::Ended && call.error().empty() && call.people().empty());
    CHECK(pumpUntil([&] { return c.has("\nleave") && c.has("engine-end"); }));
}

TEST("call: a dropped line is taken up again, still muted") {
    Chime &c = chime();
    Call   call(app(), quick());
    bool   lost    = false;
    call.onChanged = [&] { lost |= call.state() == State::Reconnecting; };
    call.connect(seat(c, "/drop"), FAKE_CHIME_SCRIPT);
    REQUIRE(pumpUntil([&] { return call.state() == State::Live; }));
    const int64_t since = call.liveSinceMs();
    call.setMuted(true);
    REQUIRE(pumpUntil([&] { return lost; }));
    REQUIRE(pumpUntil([&] { return call.state() == State::Live; }));
    CHECK(call.liveSinceMs() == since); // the same call goes on
    CHECK(c.count("\njoin") + c.has("join") >= 2);
    CHECK(c.has("muted=1"));
}

TEST("call: the media process dying is survived too") {
    Chime &c = chime();
    Call   call(app(), quick());
    call.connect(seat(c, "/quiet"), FAKE_CHIME_SCRIPT);
    REQUIRE(pumpUntil([&] { return call.state() == State::Live; }));
    call.useMic(9); // kills the fake
    REQUIRE(pumpUntil([&] { return call.state() == State::Reconnecting; }));
    call.useMic(1);
    CHECK(pumpUntil([&] { return call.state() == State::Live; }));
}

TEST("call: over, refused, unreachable, no engine") {
    Chime &c = chime();
    struct Row {
        const char *path, *helper, *error;
    };
    for (const Row &r :
         {Row{"/ended", FAKE_CHIME_SCRIPT, ""},
          Row{"/refuse", FAKE_CHIME_SCRIPT, "refused"},
          Row{"/quiet", "/nonexistent/msga-huddle", "engine"}}) {
        Call call(app(), quick());
        call.connect(seat(c, r.path), r.helper);
        REQUIRE(pumpUntil([&] { return call.state() == State::Ended; }));
        CHECK_STR(call.error(), r.error);
    }
    Call call(app(), quick());
    call.connect({"ws://127.0.0.1:1", "h", "a", "t"}, FAKE_CHIME_SCRIPT);
    REQUIRE(pumpUntil([&] { return call.state() == State::Ended; }));
    CHECK_STR(call.error(), "connect"); // it stops trying
}

TEST("call: left before the seat came, destroyed mid-call") {
    Chime &c = chime();
    {
        Call call(app(), quick());
        call.leave();
        call.connect(seat(c, "/ok"), FAKE_CHIME_SCRIPT);
        CHECK(call.state() == State::Ended);
        pumpFor(100);
        CHECK(!c.has("open"));
    }
    {
        Call call(app(), quick());
        call.connect(seat(c, "/quiet"), FAKE_CHIME_SCRIPT);
        REQUIRE(pumpUntil([&] { return call.state() == State::Live; }));
    }
    CHECK(pumpUntil([&] { return c.has("engine-end") && c.has("leave"); }));
}

TEST("call: cameras and a shared screen are watched when asked for") {
    Chime   &c = chime();
    Call     call(app(), quick());
    int      pictures[huddle::frames::kSlots] = {};
    uint32_t colour                           = 0;
    call.onPicture                            = [&](int slot, const uint32_t *px, int w, int h) {
        ++pictures[slot];
        CHECK(w == 320 && h == 180);
        colour = px[w * h - 1];
    };
    call.connect(seat(c, "/video"), FAKE_CHIME_SCRIPT);
    REQUIRE(pumpUntil([&] { return call.videos().size() == 2; })); // not my own
    const huddle::Video cam = call.videos()[0], screen = call.videos()[1];
    CHECK(!cam.screen && cam.stream == 11 && cam.width == 1280); // the larger of its two
    CHECK(screen.screen && screen.stream == 20);
    CHECK_STR(screen.attendee, "att-U2");
    CHECK_STR(screen.user, "U2");
    CHECK(cam.slot > 0 && screen.slot > 0 && cam.slot != screen.slot);
    pumpFor(100);
    CHECK(!c.has("engine watch")); // nobody looks: nothing is fetched
    call.setSize(cam.slot, 640, 360);
    call.setWatching(true);
    REQUIRE(pumpUntil([&] { return pictures[cam.slot] && pictures[screen.slot]; }));
    CHECK(colour == 0xFFCC2200);
    CHECK(pumpUntil([&] { return c.has("engine got " + std::to_string(screen.slot)); }));
    CHECK(c.has("engine size " + std::to_string(cam.slot) + " 640 360"));
    call.setCamera(true, 0);
    REQUIRE(pumpUntil([&] { return pictures[0] > 0; }));
    CHECK(colour == 0xFF2255CC && call.cameraOn());
    call.setMuted(true); // ends the fake's screen
    REQUIRE(pumpUntil([&] { return call.videos().size() == 1; }));
    CHECK(call.videos()[0] == cam); // the camera keeps its slot
    call.setCamera(true, 7);
    REQUIRE(pumpUntil([&] { return !call.cameraOn(); }));
    CHECK_STR(call.cameraError(), "busy");
    CHECK(call.state() == State::Live);
}

TEST("call: a screen is shared beside me, once something was picked") {
    Chime &c = chime();
    {
        Call     share(app(), quick());
        uint32_t colour = 0;
        share.onPicture = [&](int slot, const uint32_t *px, int, int) {
            colour = slot ? 0 : px[0];
        };
        share.share(seat(c, "/quiet"), FAKE_CHIME_SCRIPT);
        CHECK(share.state() == State::Joining);
        CHECK(pumpUntil([&] { return c.has("engine screen"); }));
        CHECK(!c.has("open")); // nothing goes out before the choice
        REQUIRE(pumpUntil([&] { return share.state() == State::Live; }));
        CHECK(c.has("engine-start --silent")); // no second microphone, no echo
        CHECK(c.has("_aws_wt_session, secret-token#content"));
        CHECK(c.has("muted=1"));
        CHECK(colour == 0xFF11AA44);
        CHECK(c.count("engine-start") == 1);
        share.leave();
        CHECK(pumpUntil([&] { return c.has("engine-end") && c.has("\nleave"); }));
    }
    struct Row {
        const char *how, *path, *error;
    };
    for (const Row &r :
         {Row{"cancelled", "/quiet", ""},
          Row{"ended", "/quiet", ""},
          Row{"PipeWire is missing", "/quiet", "screen"},
          Row{"", "/drop", "share"}}) { // no picker out of the blue
        ::setenv("FAKE_SCREEN", r.how, 1);
        Call share(app(), quick());
        share.share(seat(c, r.path), FAKE_CHIME_SCRIPT);
        REQUIRE(pumpUntil([&] { return share.state() == State::Ended; }));
        CHECK_STR(share.error(), r.error);
    }
    ::unsetenv("FAKE_SCREEN");
}

TEST("slack: the seat comes from rooms.join, and goes back") {
    REQUIRE(!fakeslack::server().empty());
    fakeslack::ctl("POST", "/_ctl/reset");
    fakeslack::ctl("POST", "/_ctl/script", R"({"method":"rooms.join","responses":[
        {"ok":true,"call":{"call_id":"R9","free_willy":{
          "meeting":{"MediaPlacement":{"SignalingUrl":"wss://a.m1.ue2.app.chime.aws/control/x",
                                       "AudioHostUrl":"h:3478"}},
          "attendee":{"AttendeeId":"att","ExternalUserId":"T1-R9-U1","JoinToken":"tok"}}}},
        {"ok":true,"call":{"call_id":"R9","free_willy":{
          "meeting":{"MediaPlacement":{"SignalingUrl":"wss://chime.aws.evil.example/x"}},
          "attendee":{"AttendeeId":"att","JoinToken":"tok"}}}},
        {"ok":false,"error":"cannot_huddle_here"}]})");
    model::Store       store;
    net::Client        client(app());
    slack::Credentials cr;
    cr.token  = "xoxc-test";
    cr.cookie = "xoxd-test";
    cr.teamId = "T1";
    slack::SlackBackend be(store, app(), client, cr);
    CHECK(be.capabilities().huddleCalls);
    model::Conversation conv;
    conv.id                = "C1";
    const model::ConvRef c = store.addConversation(std::move(conv));

    model::Backend::HuddleSeat got;
    std::string                err;
    int                        answers = 0;
    const auto                 ask     = [&] {
        be.joinHuddle(c, [&](model::Backend::HuddleSeat s, std::string e) {
            got = std::move(s);
            err = std::move(e);
            ++answers;
        });
        return pumpUntil([&, n = answers] { return answers > n; });
    };
    REQUIRE(ask());
    CHECK_STR(err, "");
    CHECK_STR(got.signalingUrl, "wss://a.m1.ue2.app.chime.aws/control/x");
    CHECK_STR(got.joinToken, "tok");
    be.leaveHuddle(c, got);
    CHECK(pumpUntil([&] {
        const std::string log = fakeslack::ctl("GET", "/_ctl/log").body;
        return log.find("rooms.leave") != std::string::npos &&
               log.find("\"R9\"") != std::string::npos;
    }));
    REQUIRE(ask()); // the token never goes to another host
    CHECK(!err.empty() && got.joinToken.empty());
    REQUIRE(ask());
    CHECK_STR(err, "Slack doesn't allow huddles here.");
}
