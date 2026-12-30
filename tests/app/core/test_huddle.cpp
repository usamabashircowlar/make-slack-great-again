// Huddles: Chime's frames (app/huddle/chime.h), a call from its seat to its
// end against a fake signaling server and a fake media process
// (../../support/fake_chime.py), and SlackBackend asking for the seat. No
// sound device is opened and nothing talks to Slack or Amazon.
#include "app/huddle/call.h"
#include "app/huddle/frames.h"
#include "app/huddle/overlay.h"
#include "app/huddle/strokes.h"
#include "app/slack/slack_backend.h"
#include "support/fake_chime.h"
#include "support/fake_slack_server.h"
#include "support/test.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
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

namespace {
std::string unhex(std::string_view h) {
    std::string o;
    for (size_t i = 0; i + 1 < h.size(); i += 2)
        o += char(std::strtol(std::string(h.substr(i, 2)).c_str(), nullptr, 16));
    return o;
}
} // namespace

// The bytes are from Slack's own schema (calls/client/peer_message.proto).
TEST("peer: drawing as Slack writes it") {
    using huddle::Draw;
    using K = Draw::Kind;
    huddle::PeerMessage m;
    REQUIRE(
        huddle::decodePeer(
            unhex(
                "1253080112470a0911000000000000d03f121209000000000000e03f11000000000000e03f1a1209"
                "000000000000e83f11000000000000e03f221209000000000000f03f11000000000000c03f220661"
                "74742d553122066174742d5532"
            ),
            m
        )
    );
    CHECK(m.draw.kind == K::New && m.mayDraw == -1);
    CHECK_STR(m.draw.item, "att-U1");
    CHECK_STR(m.from, "att-U2");
    const float want[8] = {0, .25f, .5f, .5f, .75f, .5f, 1, .125f}; // a zero isn't sent
    CHECK(std::equal(want, want + 8, m.draw.at));
    CHECK(huddle::decodePeer(unhex("120d080418d20122066174742d553122066174742d5532"), m));
    CHECK(m.draw.kind == K::Hue && m.draw.hue == 210);
    CHECK(huddle::decodePeer(unhex("120a080322066174742d553122066174742d5532"), m));
    CHECK(m.draw.kind == K::End);
    CHECK(huddle::decodePeer(unhex("0a080a0474616461100222066174742d5532"), m));
    CHECK_STR(m.reaction, "tada");
    CHECK(huddle::decodePeer(huddle::encodeReaction("me", ":+1::skin-tone-3:", "https://e/x"), m));
    CHECK_STR(m.reaction, "+1::skin-tone-3");
    for (const char *bad : {"", "a b", "https://e/x.gif"}) // no names of an emoji
        CHECK(huddle::decodePeer(huddle::encodeReaction("me", bad, ""), m) && m.reaction.empty());
    CHECK(huddle::decodePeer(unhex("22066174742d55322a020801"), m) && m.mayDraw == 1);
    CHECK(huddle::decodePeer(unhex("22066174742d55322a00"), m) && m.mayDraw == 0);
    // Mine come back the same; nonsense is refused.
    Draw d;
    d.kind = K::Edit;
    d.item = "att-U9";
    for (int i = 0; i < 8; ++i)
        d.at[i] = float(i) / 8;
    CHECK(huddle::decodePeer(huddle::encodeDraw("me", d), m));
    CHECK(m.draw.kind == K::Edit && m.draw.item == d.item && std::equal(d.at, d.at + 8, m.draw.at));
    d.at[3] = std::nanf("");
    CHECK(!huddle::decodePeer(huddle::encodeDraw("me", d), m));
    d.at[3] = 1e9f;
    CHECK(!huddle::decodePeer(huddle::encodeDraw("me", d), m));
    CHECK(huddle::encodeMayDraw("att-U2", true).size() == unhex("22066174742d55322a020801").size());
    // The overlay's lines carry the same.
    d.at[3] = .375f;
    std::string who;
    Draw        back;
    CHECK(huddle::parseOverlayLine(huddle::overlayLine("att-U2", d), who, back));
    CHECK(who == "att-U2" && back.kind == K::Edit && std::equal(d.at, d.at + 8, back.at));
    CHECK(!huddle::parseOverlayLine("new x 1 2 3", who, back));
    CHECK(!huddle::parseOverlayLine("new x nan 1 1 1 1 1 1 1", who, back));
}

TEST("peer: a line fades three seconds after its end, and only then") {
    huddle::Strokes s;
    huddle::Draw    d;
    d.kind = huddle::Draw::Kind::New;
    for (int i = 0; i < 8; ++i)
        d.at[i] = .25f + float(i) / 32;
    s.apply("a", d, 1000);
    CHECK(s.tick(5000) && !s.empty());
    gfx::Bitmap  b(200, 100);
    gfx::Painter p(b.view(), 1);
    s.paint(p, {0, 0, 200, 100}, 5000);
    const auto ink = [&] {
        return std::count_if(b.pixels(), b.pixels() + 200 * 100, [](uint32_t v) { return v != 0; });
    };
    CHECK(ink() > 100);
    const gfx::RectF r = s.bounds({0, 0, 200, 100});
    for (int y = 0; y < 100; ++y) // nothing outside what bounds() says
        for (int x = 0; x < 200; ++x)
            if (b.pixels()[y * 200 + x])
                CHECK(float(x) >= r.x - 1 && float(x) <= r.x + r.w + 1 && float(y) >= r.y - 1);
    d.kind = huddle::Draw::Kind::End;
    s.apply("a", d, 6000);
    CHECK(s.tick(8900));
    CHECK(!s.tick(9000) && s.empty());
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
    // Its owner lets us draw on the screen; a line goes out and one comes.
    CHECK(pumpUntil([&] { return call.videos().size() == 2 && call.videos()[1].mayDraw; }));
    CHECK(!call.videos()[0].mayDraw); // a face is no canvas
    std::string by;
    call.onDraw = [&](const std::string &who, const huddle::Draw &d) { by = who + d.item; };
    huddle::Draw line;
    line.kind = huddle::Draw::Kind::Hue;
    line.item = "att-U2";
    line.hue  = 120;
    call.draw(line);
    CHECK(pumpUntil([&] { return by == "att-U2att-U1"; }));
    CHECK(c.has("peer data-channel 12"));
    CHECK(!c.has("peer data-channel 22")); // I share nothing: nothing is said
    call.setSharing(Call::Sharing::Drawing, true);
    CHECK(pumpUntil([&] { return c.has("2a020801") || c.has("2a0208012206"); }));
    CHECK(pumpUntil([&] { return c.has("6465736b746f703a73637265656e"); })); // desktop:screen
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
        CHECK(!c.has("subscribe")); // nobody sees anything before the choice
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

TEST("call: devices are kept by name, whatever their numbers") {
    Chime &c = chime();
    ::setenv("FAKE_DEVICES", "mic 4 Webcam mic;mic 7 Headset;speaker 1 Headset;camera 3 Webcam", 1);
    {
        Call call(app(), quick());
        call.prefer({"Headset", "Gone speakers", "Webcam"});
        call.connect(seat(c, "/quiet"), FAKE_CHIME_SCRIPT);
        REQUIRE(pumpUntil([&] { return call.state() == State::Live && !call.mics().empty(); }));
        CHECK(pumpUntil([&] { return c.has("engine mic 7"); }));
        CHECK(call.mic() == 7);
        CHECK(call.speaker() == -1 && !c.has("engine speaker")); // the system's, meanwhile
        call.setCamera(true);                                    // "on" is the one used last
        CHECK(pumpUntil([&] { return c.has("engine camera 3"); }));
        call.useMic(4);
        CHECK_STR(call.preferred().mic, "Webcam mic");
        CHECK_STR(call.preferred().speaker, "Gone speakers"); // still waited for
        call.useMic(-1);
        CHECK_STR(call.preferred().mic, "");
    }
    ::unsetenv("FAKE_DEVICES");
}

TEST("call: reactions go out and come in") {
    Chime &c = chime();
    Call   call(app(), quick());
    call.connect(seat(c, "/quiet"), FAKE_CHIME_SCRIPT);
    std::string got;
    call.onReaction = [&](const std::string &who, const std::string &name) { got = who + name; };
    call.react("tada"); // too early: dropped, not kept for later
    REQUIRE(pumpUntil([&] { return call.state() == State::Live; }));
    call.react("tada");
    CHECK(pumpUntil([&] { return got == "att-U2tada"; }));
    CHECK(c.count("peer data-channel 0a") == 1);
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
