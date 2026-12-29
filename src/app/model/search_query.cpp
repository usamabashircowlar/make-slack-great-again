#include "app/model/search_query.h"

#include "base/str.h"
#include "base/time.h"
#include "base/utf8.h"

namespace model {

namespace {

// The next token: up to a space outside quotes. False at the end.
bool nextToken(std::string_view text, size_t &pos, size_t &start, std::string_view &token) {
    while (pos < text.size() && text[pos] == ' ')
        ++pos;
    if (pos >= text.size())
        return false;
    start       = pos;
    bool quoted = false;
    for (; pos < text.size() && (quoted || text[pos] != ' '); ++pos)
        if (text[pos] == '"')
            quoted = !quoted;
    token = text.substr(start, pos - start);
    return true;
}

bool takePrefix(std::string_view token, std::string_view name, std::string_view &value) {
    if (token.size() < name.size() || str::asciiLower(token.substr(0, name.size())) != name)
        return false;
    value = token.substr(name.size());
    return true;
}

// A service modifier ("has:link", "-in:#x"), as opposed to a word with a
// colon in it ("http://…", "12:30").
bool isModifier(std::string_view token) {
    if (!token.empty() && token.front() == '-')
        token.remove_prefix(1);
    for (const std::string_view name :
         {"from:",
          "in:",
          "before:",
          "after:",
          "on:",
          "during:",
          "has:",
          "hasmy:",
          "is:",
          "to:",
          "with:",
          "creator:"})
        if (std::string_view v; takePrefix(token, name, v))
            return true;
    return false;
}

UserRef userNamed(const Store &st, std::string_view v) {
    if (!v.empty() && v.front() == '@')
        v.remove_prefix(1);
    if (v.empty())
        return kNoUser;
    const std::string q = utf8::foldCase(v);
    if (q == "me")
        return st.me;
    if (const UserRef u = st.findUser(v); u != kNoUser)
        return u;
    for (UserRef u = 0; u < st.userCount(); ++u)
        if (!st.user(u).name.empty() && utf8::foldCase(st.user(u).name) == q)
            return u;
    return kNoUser;
}

ConvRef convNamed(const Store &st, std::string_view v) {
    if (v.empty())
        return kNoConv;
    if (v.front() == '@') {
        const UserRef u = userNamed(st, v);
        for (ConvRef c = 0; u != kNoUser && c < st.conversationCount(); ++c)
            if (st.conversation(c).kind == ConvKind::Dm && st.conversation(c).dmUser == u)
                return c;
        return kNoConv;
    }
    if (v.front() == '#')
        v.remove_prefix(1);
    const std::string q = utf8::foldCase(v);
    for (ConvRef c = 0; !q.empty() && c < st.conversationCount(); ++c)
        if (!st.conversation(c).isDirect() && utf8::foldCase(st.conversation(c).name) == q)
            return c;
    return kNoConv;
}

// "today", "yesterday" or "2026-03-15"; 0 for anything else.
int64_t dayOf(std::string_view v, int64_t today) {
    const std::string s = str::asciiLower(v);
    if (s == "today")
        return today;
    if (s == "yesterday")
        return today - 1;
    if (s.size() != 10 || s[4] != '-' || s[7] != '-')
        return 0;
    int n[3] = {};
    for (size_t i = 0, part = 0; i < s.size(); ++i) {
        if (i == 4 || i == 7) {
            ++part;
            continue;
        }
        if (s[i] < '0' || s[i] > '9')
            return 0;
        n[part] = n[part] * 10 + (s[i] - '0');
    }
    if (n[1] < 1 || n[1] > 12 || n[2] < 1 || n[2] > 31)
        return 0;
    return base::daysFromCivil(n[0], n[1], n[2]);
}

void addWord(std::string &out, std::string_view word) {
    if (!out.empty())
        out += ' ';
    out += word;
}

} // namespace

Backend::SearchQuery parseSearch(const Store &store, std::string_view text, int64_t today) {
    Backend::SearchQuery q;
    size_t               pos = 0, start = 0;
    for (std::string_view t, v; nextToken(text, pos, start, t);) {
        // A second from: or in: means "or" to Slack: only one is resolved
        // here, further ones go as typed.
        if (q.from == kNoUser && takePrefix(t, "from:", v))
            if (const UserRef u = userNamed(store, v); u != kNoUser) {
                q.from = u;
                continue;
            }
        if (q.in == kNoConv && takePrefix(t, "in:", v))
            if (const ConvRef c = convNamed(store, v); c != kNoConv) {
                q.in = c;
                continue;
            }
        if (takePrefix(t, "after:", v))
            if (const int64_t d = dayOf(v, today)) {
                q.after = d;
                continue;
            }
        if (takePrefix(t, "before:", v))
            if (const int64_t d = dayOf(v, today)) {
                q.before = d;
                continue;
            }
        if (takePrefix(t, "on:", v))
            if (const int64_t d = dayOf(v, today)) {
                q.after  = d - 1;
                q.before = d + 1;
                continue;
            }
        addWord(q.text, t);
    }
    return q;
}

std::vector<std::string> searchTerms(std::string_view text) {
    std::vector<std::string> out;
    size_t                   pos = 0, start = 0;
    for (std::string_view t; nextToken(text, pos, start, t);) {
        if (t.front() == '-' || isModifier(t))
            continue;
        std::string word;
        for (const char c : t)
            if (c != '"' && c != '*')
                word += c;
        if (const std::string_view w = str::trim(word); !w.empty())
            out.push_back(utf8::foldCase(w));
    }
    return out;
}

SearchToken openToken(std::string_view text) {
    SearchToken      out;
    size_t           pos = 0, start = 0;
    std::string_view last;
    for (std::string_view t; nextToken(text, pos, start, t);) {
        last      = t;
        out.start = start;
    }
    if (last.empty() || out.start + last.size() != text.size())
        return {}; // a space follows it: finished
    std::string_view t = last, v;
    if (t.front() == '-')
        t.remove_prefix(1);
    if (takePrefix(t, "from:", v))
        out.kind = SearchToken::Kind::From;
    else if (takePrefix(t, "in:", v))
        out.kind = SearchToken::Kind::In;
    else
        return {};
    out.prefix = std::string(last.substr(0, last.size() - v.size()));
    if (!v.empty() && (v.front() == '@' || v.front() == '#'))
        v.remove_prefix(1);
    out.value = std::string(v);
    return out;
}

std::string withoutModifiers(std::string_view text, std::vector<std::string_view> names) {
    std::string out;
    size_t      pos = 0, start = 0;
    for (std::string_view t, v; nextToken(text, pos, start, t);) {
        bool drop = false;
        for (const std::string_view n : names)
            drop = drop || takePrefix(t, n, v);
        if (!drop)
            addWord(out, t);
    }
    return out;
}

} // namespace model
