// What a typed search means (app/model/search_query.h): the modifiers taken
// out and resolved, the rest left alone.
#include "app/model/search_query.h"
#include "base/time.h"
#include "support/test.h"

using namespace model;

namespace {

struct World {
    Store   st;
    UserRef mira, me;
    ConvRef design, dm;
    int64_t today = base::daysFromCivil(2026, 12, 29);

    World() {
        User u;
        u.id          = "U1";
        u.name        = "mira";
        u.displayName = "Mira Okafor";
        mira          = st.addUser(std::move(u));
        User self;
        self.id   = "U2";
        self.name = "sam";
        me = st.me = st.addUser(std::move(self));
        Conversation c;
        c.id   = "C1";
        c.name = "design";
        c.kind = ConvKind::Channel;
        design = st.addConversation(std::move(c));
        Conversation d;
        d.id     = "D1";
        d.kind   = ConvKind::Dm;
        d.dmUser = mira;
        dm       = st.addConversation(std::move(d));
    }
    Backend::SearchQuery parse(std::string_view t) const { return parseSearch(st, t, today); }
};

} // namespace

TEST("search query: people, places and dates are resolved, words stay") {
    World      w;
    const auto q = w.parse("logo from:@Mira  in:#design \"new brand\" after:2026-12-01 has:link");
    CHECK_STR(q.text, "logo \"new brand\" has:link");
    CHECK(q.from == w.mira && q.in == w.design);
    CHECK(q.after == base::daysFromCivil(2026, 12, 1) && q.before == 0);
    CHECK(w.parse("from:me x").from == w.me);
    CHECK(w.parse("from:U1").from == w.mira);
    CHECK(w.parse("in:@mira").in == w.dm);
    CHECK(w.parse("in:design").in == w.design);
    CHECK(w.parse("from:mira").any());
    CHECK_FALSE(w.parse("in:design").any()); // a place alone is no search
    CHECK_FALSE(w.parse("   ").any());
}

TEST("search query: a day is the days around it, both ends exclusive") {
    World      w;
    const auto on = w.parse("on:today");
    CHECK(on.after == w.today - 1 && on.before == w.today + 1);
    CHECK(w.parse("before:yesterday").before == w.today - 1);
    for (const char *odd : {"after:march", "after:2026-13-01", "on:12:30", "after:"})
        CHECK_STR(w.parse(odd).text, odd); // Slack may read it
}

TEST("search query: what isn't known, excluded or repeated goes as typed") {
    World      w;
    const auto q = w.parse("-from:mira from:@nobody in:#gone -word https://x.y/z");
    CHECK_STR(q.text, "-from:mira from:@nobody in:#gone -word https://x.y/z");
    CHECK(q.from == kNoUser && q.in == kNoConv);
    const auto two = w.parse("from:mira from:sam");
    CHECK(two.from == w.mira);
    CHECK_STR(two.text, "from:sam");
}

TEST("search query: the terms to mark") {
    const auto t = searchTerms("Logo \"New Brand\" -old has:link from:mira deploy* 12:30");
    REQUIRE(t.size() == 4);
    CHECK_STR(t[0], "logo");
    CHECK_STR(t[1], "new brand");
    CHECK_STR(t[2], "deploy");
    CHECK_STR(t[3], "12:30");
}

TEST("search query: the from: or in: being typed") {
    using Kind = SearchToken::Kind;
    auto t     = openToken("logo from:@mi");
    CHECK(t.kind == Kind::From && t.start == 5);
    CHECK_STR(t.prefix, "from:");
    CHECK_STR(t.value, "mi");
    t = openToken("-in:#des");
    CHECK(t.kind == Kind::In);
    CHECK_STR(t.prefix, "-in:");
    CHECK_STR(t.value, "des");
    CHECK(openToken("from:").kind == Kind::From);
    CHECK(openToken("from:@mira ").kind == Kind::None); // done with
    CHECK(openToken("from:@mira logo").kind == Kind::None);
    CHECK(openToken("").kind == Kind::None);
}

TEST("search query: modifiers taken out by name") {
    CHECK_STR(withoutModifiers("a after:2026-01-01  b on:today", {"after:", "on:"}), "a b");
    CHECK_STR(withoutModifiers("\"after: x\" b", {"after:"}), "\"after: x\" b");
}
