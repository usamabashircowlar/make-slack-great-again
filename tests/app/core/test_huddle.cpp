// Huddles: Chime's frames (app/huddle/chime.h), a call from its seat to its
// end against a fake signaling server and a fake media process
// (../../support/fake_chime.py), and SlackBackend asking for the seat. No
// sound device is opened and nothing talks to Slack or Amazon.
#include "app/huddle/call.h"
#include "app/slack/slack_backend.h"
#include "base/file.h"
#include "base/str.h"
#include "support/fake_slack_server.h"
#include "support/test.h"

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <string>
#include <unistd.h>

namespace {

using fakeslack::app;
using fakeslack::pumpFor;
using fakeslack::pumpUntil;
using huddle::Call;
using State = huddle::Call::State;

// The signaling server, one per process; what it and the engine heard.
struct Chime {
    std::string log, url;
    FILE       *pipe = nullptr;
    Chime() {
        char dir[] = "/tmp/msga-huddle-XXXXXX";
        log        = std::string(mkdtemp(dir)) + "/log";
        ::setenv("FAKE_HUDDLE_LOG", log.c_str(), 1);
        // Its stdin stays ours to close: it ends with this process.
        int in[2];
        if (::pipe(in))
            return;
        ::fcntl(in[1], F_SETFD, FD_CLOEXEC); // or the server would hold its own stdin open
        const std::string cmd = str::concat(
            {"exec python3 " FAKE_CHIME_SCRIPT " serve ", log, " <&", std::to_string(in[0])}
        );
        pipe = ::popen(cmd.c_str(), "r");
        ::close(in[0]);
        char line[64] = {};
        int  port     = 0;
        if (pipe && std::fgets(line, sizeof line, pipe) && std::sscanf(line, "PORT %d", &port) == 1)
            url = "ws://127.0.0.1:" + std::to_string(port);
    }
    std::string heard() const {
        std::string s;
        file::readAll(log, &s);
        return s;
    }
    bool   has(std::string_view what) const { return heard().find(what) != std::string::npos; }
    size_t count(std::string_view what) const {
        const std::string s = heard();
        size_t            n = 0;
        for (size_t at = 0; (at = s.find(what, at)) != std::string::npos; at += what.size())
            ++n;
        return n;
    }
};
Chime &chime() {
    static Chime c;
    std::remove(c.log.c_str());
    return c;
}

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
    const std::string sub = ch::subscribe(1, std::string(700, 's'), "host", "me", true);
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
    REQUIRE(pumpUntil([&] { return person(call, "U2") && person(call, "U2")->muted; }));
    CHECK(!person(call, "U2")->talking);
    REQUIRE(pumpUntil([&] { return !person(call, "U2"); })); // gone
    call.setMuted(true);
    CHECK(!call.talking());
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
