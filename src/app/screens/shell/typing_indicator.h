// The typing indicator, between the message list and the composer:
// "<b>Mira</b> is typing…", "<b>Mira</b>, <b>Jonas</b> are typing…", or
// "<b>You</b> are typing on another device…" — hidden (no height) while
// nobody types. Follows Store typing for one conversation (and thread).
// An agent at work (Typing::sinceMs) is "<b>Claude</b> is thinking (1m 5s)…"
// with the clock ticking every second ("… are thinking…" for several).
#pragma once

#include "screens/common/context.h"
#include "screens/shell/avatars.h"
#include "ui/ui.h"

namespace shell {

// Who's typing in `conv`'s `thread` right now, and whether every one of
// them is an agent at work rather than a person mid-sentence (Typing::
// sinceMs > 0 for all of them) -- "thinking" only if there's anyone to
// think; `since` is whichever row's, for the single-agent "(1m 5s)" clock.
struct TypingState {
    std::vector<model::UserRef> who;
    int64_t                     since    = 0;
    bool                        thinking = false;
};
TypingState typingStateOf(const model::Store &store, model::ConvRef conv, model::Ts thread);

// The apps at work there (Typing::status): a thread's own, or, for the
// conversation (thread 0), those of any of its threads, each app once.
std::vector<model::Typing>
appStatusesOf(const model::Store &store, model::ConvRef conv, model::Ts thread);
// "MR Reviewer is working", "Atlas: Thinking": the name and what it says.
std::string appStatusText(std::string_view name, std::string_view status);

// Under the typing line, one card per app at work: its picture, what it is
// doing and a turning ring.
class TypingIndicator : public ui::View {
public:
    explicit TypingIndicator(screens::Context &ctx, Avatars *avatars = nullptr);
    ~TypingIndicator() override;

    void               setTarget(model::ConvRef conv, model::Ts thread);
    const std::string &text() const { return _label->text(); }
    std::string        cardText(size_t i) const; // tests; "" past the last

private:
    class AppCard;
    void refresh();
    void refreshCards();
    // Elapsed time: "42s", "1m 5s", "2h 3m".
public:
    static std::string formatElapsed(int64_t ms);

private:
    screens::Context        &_ctx;
    Avatars                 *_avatars;
    ui::Label               *_label;
    ui::View                *_cards;
    std::vector<AppCard *>   _shown;
    uint64_t                 _namedRev = 0; // Store::namedRevision the cards were made at
    model::ConvRef           _conv     = model::kNoConv;
    model::Ts                _thread   = 0;
    model::Store::ObserverId _observer = 0;
    plat::TimerId            _tick     = 0; // while someone is thinking
    text::Style              _shownStyle;   // the plain style of the text shown
};

} // namespace shell
