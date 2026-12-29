#include "screens/shell/typing_indicator.h"

#include "base/i18n.h"
#include "base/str.h"
#include "base/time.h"
#include "screens/common/loading_indicator.h"

#include <algorithm>

using namespace ui;
using i18n::tr;

namespace shell {

namespace {

// Appends a translated template: "<b>…</b>" runs are bold, "%1" is names().
template <typename Names>
void appendTemplate(
    text::AttributedText &t,
    std::string_view      fmt,
    const text::Style    &plain,
    const text::Style    &bold,
    Names                 names
) {
    const text::Style *cur   = &plain;
    size_t             run   = 0;
    auto               flush = [&](size_t end) {
        if (end > run)
            t.append(fmt.substr(run, end - run), *cur);
    };
    for (size_t i = 0; i < fmt.size();) {
        if (fmt.compare(i, 3, "<b>") == 0 || fmt.compare(i, 4, "</b>") == 0) {
            flush(i);
            const bool open = fmt[i + 1] == 'b';
            cur             = open ? &bold : &plain;
            i += open ? 3 : 4;
            run = i;
        } else if (fmt.compare(i, 2, "%1") == 0) {
            flush(i);
            names();
            i += 2;
            run = i;
        } else {
            ++i;
        }
    }
    flush(fmt.size());
}

} // namespace

class TypingIndicator::AppCard final : public View {
public:
    AppCard(Avatars *avatars, model::UserRef app, std::string name, const std::string &picture)
        : app(app) {
        style().row().height(36).padding(8, 0, 12, 0).margins(0, 4, 0, 0).spacing(8);
        style().items(Align::Center).alignSelf(Align::Start).noShrink();
        setBackground(C::FormHighlight, 8);
        auto *av = add<Avatar>();
        av->style().size(22, 22).noShrink();
        av->setRadius(5);
        av->setPlaceholder(C::PresenceAway);
        av->setInitial(name);
        if (avatars && !picture.empty())
            av->setBitmap(avatars->get(picture, 44));
        label = add<Label>("", Font::Control, C::Text);
        label->setMaxLines(1);
        label->style().shrink = 1;
        add<Ring>();
    }
    const model::UserRef app;
    Label               *label = nullptr;

private:
    class Ring final : public View {
    public:
        Ring() {
            style().size(14, 14).noShrink();
            _ring.start();
        }
        void paint(gfx::Painter &p) override { _ring.paint(p, bounds(), 14); }

    private:
        screens::LoadingIndicator _ring{[this] { update(); }};
    };
};

std::vector<model::Typing>
appStatusesOf(const model::Store &store, model::ConvRef conv, model::Ts thread) {
    std::vector<model::Typing> out;
    if (conv == model::kNoConv)
        return out;
    for (const model::Typing &t : store.typing(conv)) {
        const bool listed = std::any_of(out.begin(), out.end(), [&](const model::Typing &o) {
            return o.user == t.user;
        });
        if (!t.status.empty() && (!thread || t.thread == thread) && !listed)
            out.push_back(t);
    }
    return out;
}

std::string appStatusText(std::string_view name, std::string_view status) {
    // The ring says it goes on: no dots.
    for (const std::string_view dots : {"...", "\xE2\x80\xA6"})
        if (str::endsWith(status, dots))
            status.remove_suffix(dots.size());
    // Slack puts the name in front ("is working"); some apps write a
    // sentence of their own ("Thinking").
    const bool verb = str::startsWith(status, "is ") || str::startsWith(status, "are ");
    return str::concat({name, verb ? " " : ": ", status});
}

TypingIndicator::TypingIndicator(screens::Context &ctx, Avatars *avatars)
    : _ctx(ctx), _avatars(avatars) {
    style().padding(12, 1, 12, 1);
    _label = add<Label>("", Font::Caption, C::TextMuted);
    _label->setMaxLines(1);
    _cards = add<View>();
    setVisible(false);
    _observer = ctx.store.observe(model::Store::kAnyConv, [this](const model::Change &ch) {
        // An app's name or picture may arrive after its status.
        if ((ch.kind == model::ChangeKind::Typing && ch.conv == _conv) ||
            (ch.kind == model::ChangeKind::Users && !_shown.empty()))
            refresh();
    });
}

TypingIndicator::~TypingIndicator() {
    _ctx.store.unobserve(_observer);
    _ctx.app.cancelTimer(_tick);
}

std::string TypingIndicator::formatElapsed(int64_t ms) {
    const int64_t s = std::max<int64_t>(0, ms / 1000);
    if (s < 60)
        return i18n::arg(tr("%1s"), str::number(s));
    if (s < 3600)
        return i18n::arg(tr("%1m %2s"), str::number(s / 60), str::number(s % 60));
    return i18n::arg(tr("%1h %2m"), str::number(s / 3600), str::number(s / 60 % 60));
}

void TypingIndicator::setTarget(model::ConvRef conv, model::Ts thread) {
    _conv   = conv;
    _thread = thread;
    refresh();
}

TypingState typingStateOf(const model::Store &store, model::ConvRef conv, model::Ts thread) {
    TypingState out;
    out.thinking = true;
    if (conv != model::kNoConv)
        for (const model::Typing &t : store.typing(conv))
            if (t.thread == thread && t.status.empty()) {
                out.who.push_back(t.user);
                out.since = t.sinceMs;
                out.thinking &= t.sinceMs > 0;
            }
    out.thinking = out.thinking && !out.who.empty();
    return out;
}

std::string TypingIndicator::cardText(size_t i) const {
    return i < _shown.size() ? _shown[i]->label->text() : std::string();
}

void TypingIndicator::refreshCards() {
    constexpr size_t           kMax = 3;
    const model::Store        &st   = _ctx.store();
    std::vector<model::Typing> now  = appStatusesOf(st, _conv, _thread);
    if (now.size() > kMax)
        now.resize(kMax);
    bool same = now.size() == _shown.size();
    for (size_t i = 0; same && i < now.size(); ++i)
        same = _shown[i]->app == now[i].user;
    // The same apps keep their cards, so a new word doesn't restart the ring.
    const uint64_t names = st.namedRevision();
    if (!same || names != _namedRev) {
        _cards->clearChildren();
        _shown.clear();
        for (const model::Typing &t : now) {
            const model::User &u = st.user(t.user);
            _shown.push_back(
                _cards->add<AppCard>(_avatars, t.user, std::string(u.label()), u.avatar)
            );
        }
        _namedRev = names;
    }
    for (size_t i = 0; i < now.size(); ++i)
        _shown[i]->label->setText(appStatusText(st.user(now[i].user).label(), now[i].status));
    _cards->setVisible(!now.empty());
}

void TypingIndicator::refresh() {
    refreshCards();
    const TypingState state    = typingStateOf(_ctx.store(), _conv, _thread);
    const auto       &who      = state.who;
    const int64_t     since    = state.since;
    const bool        thinking = state.thinking;
    // A timer ticks the "thinking" clocks every second.
    if (thinking && !_tick)
        _tick = _ctx.app.addTimer(1000, true, [this] { refresh(); });
    else if (!thinking && _tick) {
        _ctx.app.cancelTimer(_tick);
        _tick = 0;
    }
    setVisible(!who.empty() || !_shown.empty());
    _label->setVisible(!who.empty());
    if (who.empty()) {
        _label->setText({});
        return;
    }
    text::Style bold = font(Font::Caption), plain = bold;
    bold.weight = text::Weight::Bold;
    bold.color = plain.color = themed(C::TextMuted);
    text::AttributedText t;
    const auto           me = _ctx.store().me;
    // A lone self typer: only ever one of my other clients (we never echo ours).
    if (who.size() == 1 && who[0] == me) {
        appendTemplate(
            t, tr("<b>You</b> are typing on another device\xE2\x80\xA6"), plain, bold, [] {}
        );
    } else {
        appendTemplate(
            t,
            thinking && who.size() == 1
                // %1 kept for the names (a single pass: "%1" isn't re-read)
                ? i18n::arg(
                      tr("%1 is thinking (%2)\xE2\x80\xA6"),
                      "%1",
                      formatElapsed(base::nowMicros() / 1000 - since)
                  )
                : thinking          ? std::string(tr("%1 are thinking\xE2\x80\xA6"))
                  : who.size() == 1 ? std::string(tr("%1 is typing\xE2\x80\xA6"))
                                    : std::string(tr("%1 are typing\xE2\x80\xA6")),
            plain,
            bold,
            [&] {
                for (size_t i = 0; i < who.size(); ++i) {
                    if (i)
                        t.append(", ", plain);
                    t.append(
                        who[i] == me ? std::string_view(tr("You"))
                                     : _ctx.store().user(who[i]).label(),
                        bold
                    );
                }
            }
        );
    }
    // The tick with nothing new to say (several thinking, the clock not
    // shown) keeps the line as laid out.
    if (t.text == _label->text() && plain == _shownStyle)
        return;
    _shownStyle = plain;
    _label->setRichText(std::move(t));
}

} // namespace shell
