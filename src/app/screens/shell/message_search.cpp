#include "screens/shell/message_search.h"

#include "app/screens/common/message_text.h"
#include "base/i18n.h"
#include "base/str.h"
#include "base/time.h"
#include "base/utf8.h"
#include "gfx/icons_generated.h"
#include "prim/sort.h"
#include "screens/shell/files_page.h"
#include "screens/shell/header.h"
#include "screens/shell/nav_chrome.h"
#include "screens/shell/overview_page.h"

#include <algorithm>
#include <cmath>

using namespace ui;
using gfx::Icon;
using i18n::tr;
using model::ConvRef;
using model::Ts;

namespace shell {

namespace {

constexpr double kFadeMs       = 350; // the dimming's and the card's fades
constexpr float  kOverlayAlpha = 70;  // surface.overlay
constexpr size_t kPreviewChars = 120;
constexpr int    kDebounceMs   = 450; // live search, once typing pauses
constexpr size_t kSnippetChars = 280; // a result's text…
constexpr size_t kSnippetLead  = 60;  // …and what it shows before a late match
constexpr size_t kMaxPicks     = 50;  // channels, people
constexpr size_t kMaxSuggest   = 8;
constexpr size_t kMaxRecent    = 6;

using Sort = model::Backend::SearchSort;

// The search icon: the 16 px glyph in a 20 px box, a hover tooltip.
class SearchIcon final : public View {
public:
    SearchIcon() { style().size(20, 20).noShrink(); }
    std::string tooltip() const override { return tr("Search messages"); }
    void        paint(gfx::Painter &p) override {
        gfx::drawIcon(p, Icon::Search, {snapPx(2), snapPx(2), 16, 16}, color(C::FormIcon));
    }
};

// The search header: surface.raised under a divider.def bottom rule.
class SearchHeader final : public View {
public:
    void paint(gfx::Painter &p) override {
        p.fillRect(bounds(), color(C::FormBg));
        p.fillRect({0, height() - 1, width(), 1}, color(C::FormDivider));
    }
};

// A result row: 8/12 padding, a divider.subtle
// rule under it, surface.highlight on hover, surface.highlightStrong when
// selected from the keyboard.
class ResultRow final : public Clickable {
public:
    ResultRow() {
        setLook({C::None, C::FormHighlight, C::FormHighlight, C::FormHighlightStrong, 0});
        style().padding(12, 8);
    }
    void paint(gfx::Painter &p) override {
        Clickable::paint(p);
        p.fillRect({0, height() - 1, width(), 1}, color(C::FormHighlight));
    }
};

class StatusRow final : public View {
public:
    explicit StatusRow(std::string text) {
        style().padding(12, 8);
        add<Label>(std::move(text), Font::Body, C::FormTextFaint)->setMaxLines(1);
    }
    void paint(gfx::Painter &p) override {
        p.fillRect({0, height() - 1, width(), 1}, color(C::FormHighlight));
    }
};

} // namespace

// The tabs, each with how many it found once that is known.
class MessageSearch::Tabs final : public TabStrip {
public:
    Tabs() {
        setAccentLook();
        for (const auto &[icon, name] : names())
            addTab(icon, name);
    }
    void setCount(Tab t, int n) {
        const auto [icon, name] = names()[size_t(t)];
        const std::string text  = n < 0 ? name : str::concat({name, " ", str::number(n)});
        if (tabText(int(t)) != text)
            setTab(int(t), icon, text);
    }

private:
    static std::vector<std::pair<Icon, std::string>> names() {
        return {
            {Icon::MessageCircle, tr("Messages")},
            {Icon::Paperclip, tr("Files")},
            {Icon::Hash, tr("Channels")},
            {Icon::AtSign, tr("People")},
        };
    }
};

// The panel: header and results fade in as a unit,
// over the dimming that MessageSearch paints.
class MessageSearch::Card final : public View {
public:
    float opacity = 0;
    void  paint(gfx::Painter &p) override { p.setOpacity(opacity); } // the children too
};

std::string searchConvLabel(const model::Store &store, ConvRef conv) {
    const std::string name = conv < store.conversationCount() ? store.displayName(conv) : "";
    if (name.empty())
        return tr("Unknown channel");
    return store.conversation(conv).isDirect() ? name : str::concat({"#", name});
}

std::string searchPreview(const model::Store &store, std::string_view text) {
    // The rendered text with mentions resolved (the
    // parser's label is kept for anyone unknown).
    std::string out = screens::plainText(store, text);
    // The first 120 characters, newlines as spaces.
    out.resize(utf8::prefixBytes(out, kPreviewChars));
    std::replace(out.begin(), out.end(), '\n', ' ');
    return out;
}

std::vector<std::pair<uint32_t, uint32_t>>
searchMatches(std::string_view text, const std::vector<std::string> &terms) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    if (terms.empty())
        return out;
    // Folding is one code point to one, but not byte to byte: compare code
    // points and keep where each starts.
    const std::vector<uint32_t>        hay = utf8::codePoints(text, true);
    std::vector<std::vector<uint32_t>> needles;
    for (const std::string &t : terms)
        needles.push_back(utf8::codePoints(t));
    size_t at = 0;
    for (size_t i = 0; i < hay.size();) {
        size_t     best      = 0;
        const bool wordStart = i == 0 || !utf8::isWordChar(hay[i - 1]);
        for (const std::vector<uint32_t> &n : needles)
            if (n.size() > best && i + n.size() <= hay.size() &&
                (wordStart || n.size() >= 3 || n[0] >= 0x80) &&
                std::equal(n.begin(), n.end(), hay.begin() + ptrdiff_t(i)))
                best = n.size();
        const size_t from = at;
        for (size_t k = 0; k < std::max<size_t>(best, 1); ++k, ++i)
            at = utf8::nextBoundary(text, at);
        if (best)
            out.emplace_back(uint32_t(from), uint32_t(at));
    }
    return out;
}

std::string searchSnippet(
    const model::Store &store, std::string_view mrkdwn, const std::vector<std::string> &terms
) {
    std::string text = str::simplified(screens::plainText(store, mrkdwn));
    if (utf8::countCodePoints(text) <= kSnippetChars)
        return text;
    const auto matches = searchMatches(text, terms);
    bool       cut     = false;
    if (!matches.empty() &&
        utf8::countCodePoints(std::string_view(text).substr(0, matches[0].first)) >
            kSnippetChars / 2) {
        size_t from = matches[0].first;
        for (size_t i = 0; i < kSnippetLead; ++i)
            from = utf8::prevBoundary(text, from);
        // From a word's start, when one is near.
        if (const size_t space = text.find(' ', from); space < matches[0].first)
            from = space + 1;
        text.erase(0, from);
        cut = true;
    }
    return str::concat({cut ? "\xE2\x80\xA6" : "", utf8::ellipsize(text, kSnippetChars)});
}

MessageSearch::MessageSearch(screens::Context &ctx, Avatars &avatars)
    : _ctx(ctx), _avatars(avatars) {
    setVisible(false);
    _card        = add<Card>();
    // Header row: search icon + input + close button (sp.lg, sp.md margins).
    auto *header = _card->add<SearchHeader>();
    header->style().row().padding(12, 8, 8, 8).spacing(8).items(Align::Center).noShrink();
    header->add<SearchIcon>();
    _field = header->add<TextEdit>();
    _field->style().flex(1).padding(0, 4);
    _field->setMaxLines(1);
    _field->setFont(Font::Field);
    _field->setPlaceholder(tr("Search messages\xE2\x80\xA6"));
    _field->onKey     = [this](const Event &e) { return e.type == EventType::KeyDown && key(e); };
    _field->onChange  = [this] { onFieldChanged(); };
    auto *closeBtn    = header->add<GlyphButton>(Icon::X, 24, 14, C::FormIcon, tr("Close search"));
    closeBtn->onClick = [this] { close(); };
    // Scope row: "Only in this chat" and the conversation's name, shown only
    // while one is open (setScopeConv); unticked searches the workspace.
    _scopeRow         = _card->add<View>();
    _scopeRow->setBackground(C::FormBg);
    _scopeRow->style().row().padding(12, 2, 8, 8).spacing(8).items(Align::Center);
    _scopeBox = _scopeRow->add<CheckBox>(tr("Only in this chat"));
    _scopeBox->setFocusable(false);
    _scopeBox->onChange = [this](bool on) { setOnlyHere(on); };
    _scopeName          = _scopeRow->add<Label>("", Font::Body, C::FormTextFaint);
    _scopeName->setMaxLines(1);
    _scopeRow->add<View>()->style().flex(1);
    _sortBox = _scopeRow->add<Dropdown>(
        std::vector<std::string>{tr("Most relevant"), tr("Newest"), tr("Oldest")}
    );
    _sortBox->setFocusable(false);
    _sortBox->style().noShrink();
    _sortBox->onChange = [this](int i) { setSort(Sort(i)); };
    _scopeRow->setVisible(false);
    // The filter chips: each types its modifier.
    _filters = _card->add<View>();
    _filters->setBackground(C::FormBg);
    _filters->style().row().padding(12, 0, 8, 8).spacing(6).items(Align::Center).noShrink();
    const auto chip = [this](std::string label, prim::Fn<void()> click) {
        auto *b =
            _filters->add<Button>(std::move(label), Button::Kind::Secondary, Button::Form::Small);
        b->setFocusable(false);
        b->onClick = std::move(click);
        return b;
    };
    chip(tr("From"), [this] { addModifier("from:"); });
    chip(tr("In"), [this] { addModifier("in:"); });
    _dateBtn = chip(tr("Date"), [this] { openDateMenu(); });
    _hasBtn  = chip(tr("Has"), [this] { openHasMenu(); });
    _filters->setVisible(false);
    _tabs           = _card->add<Tabs>();
    _tabs->onSelect = [this](int i) { setTab(Tab(i)); };
    _tabs->setVisible(false);
    _list = _card->add<ScrollView>();
    _list->setBackground(C::FormBg);
    _list->setVisible(false); // shown only once a search is run
    _list->onScroll = [this] {
        if (_mode == Mode::Messages &&
            _list->scrollOffset() + _list->height() >= _list->contentExtent() - 400)
            loadMore();
    };
    _files                 = _card->add<FilesPage>(_ctx);
    _files->style().shrink = 1;
    _files->onRowsChanged  = [this] { _card->invalidateLayout(); };
    _files->setVisible(false);
    // The dimmed area below the results card.
    add<View>()->style().flex(1);
    // A late-resolved user can now be named in a result's preview (and in
    // the scope row's conversation name).
    _observer = _ctx.store.observe(model::Store::kAnyConv, [this](const model::Change &ch) {
        if (ch.kind != model::ChangeKind::Users || _ctx.store().namedRevision() == _namedRev)
            return;
        refreshScope();
        if (!_rows.empty() && visible())
            renameSoon();
    });
}

MessageSearch::~MessageSearch() {
    cancelDebounce();
    _ctx.store.unobserve(_observer);
}

void MessageSearch::toggle() {
    if (visible())
        hideNow();
    else
        show();
}

void MessageSearch::show() {
    refreshScope(); // the name may have resolved while hidden
    setVisible(true);
    animateTo(true);
    _field->focus();
    _field->selectAll();
    onFieldChanged(); // text a hide cut off mid-debounce is searched now
}

void MessageSearch::hideNow() {
    if (!visible())
        return;
    _start   = -1;
    _closing = false;
    _alpha = _opacity = _card->opacity = 0;
    finishHide();
}

void MessageSearch::close() {
    if (shown())
        animateTo(false);
}

void MessageSearch::finishHide() {
    cancelDebounce(); // a hidden search does not go looking on its own
    const bool hadFocus = window() && isAncestorOf(window()->focusView());
    setVisible(false);
    if (hadFocus && onHidden)
        onHidden();
}

void MessageSearch::animateTo(bool open) {
    _closing     = !open;
    _alphaFrom   = _alpha;
    _opacityFrom = _opacity;
    _start       = -1;
    startTicking();
}

bool MessageSearch::tick(double nowMs) {
    if (!visible())
        return false;
    if (_start < 0)
        _start = nowMs;
    const double t       = std::min(1.0, (nowMs - _start) / kFadeMs);
    const float  e       = _closing ? float(t * t * t)                        // InCubic
                                    : float(1 - (1 - t) * (1 - t) * (1 - t)); // OutCubic
    const float  alphaTo = _closing ? 0 : kOverlayAlpha, opacityTo = _closing ? 0 : 1;
    _alpha         = _alphaFrom + (alphaTo - _alphaFrom) * e;
    _opacity       = _opacityFrom + (opacityTo - _opacityFrom) * e;
    _card->opacity = _opacity;
    update();
    if (t < 1)
        return true;
    if (_closing) {
        _closing = false;
        finishHide();
    }
    return false;
}

void MessageSearch::reset() {
    hideNow();
    cancelDebounce();
    _field->clear(); // fires onChange: clears the results too (idempotent here)
    clearResults();
    _list->setVisible(false);
    _recent.clear();
    _tab = Tab::Messages;
    _tabs->setActive(0);
    ++_generation; // a search still running belongs to the old workspace
    _scopeConv = model::kNoConv;
    _onlyHere  = false;
    refreshScope();
}

void MessageSearch::paint(gfx::Painter &p) {
    p.fillRect(bounds(), gfx::Color(uint32_t(std::lround(_alpha)) << 24));
}

bool MessageSearch::onEvent(Event &e) {
    // The overlay covers the message area: nothing under it is reachable.
    return e.type == EventType::PointerDown || e.type == EventType::Scroll;
}

bool MessageSearch::key(const Event &e) {
    switch (e.key) {
    case plat::Key::Escape:
        close();
        return true;
    case plat::Key::Up:
        navigateBy(-1);
        return true;
    case plat::Key::Down:
        navigateBy(1);
        return true;
    case plat::Key::Tab:
        if (_mode != Mode::Suggest)
            return false;
        activate(std::max(_sel, 0));
        return true;
    case plat::Key::PageUp:
    case plat::Key::PageDown: {
        if (!_list->visible() || !_list->canScroll())
            return false;
        Event page = e;
        return _list->onEvent(page);
    }
    case plat::Key::Enter:
    case plat::Key::KpEnter: {
        const std::string q(str::trim(_field->text()));
        if (_mode == Mode::Suggest || _mode == Mode::Recent) {
            if (_mode == Mode::Suggest || _sel >= 0)
                activate(std::max(_sel, 0));
            return true;
        }
        // The pick opens only while it still belongs to the field's text;
        // edited text searches now instead of opening a stale result.
        if (_sel >= 0 && q == _query)
            activate(_sel);
        else
            runSearch(q);
        return true;
    }
    default:
        return false;
    }
}

void MessageSearch::clearRows() {
    _rows.clear();
    _rowTexts.clear();
    _picks.clear();
    _list->content()->clearChildren();
    _statusText.clear();
    _sel  = -1;
    _mode = Mode::None;
}

void MessageSearch::clearResults() {
    clearRows();
    _results.clear();
    _files->clear();
    _files->setVisible(false);
    _query.clear();
    _error.clear();
    _total = _nextPage = 0;
    _loaded = _loading = false;
    ++_generation; // a reply still in flight belongs to the cleared results
}

void MessageSearch::cancelDebounce() {
    if (!_debounce)
        return;
    _ctx.app.platform().cancelTimer(_debounce);
    _debounce = 0;
}

void MessageSearch::scheduleSearch(std::string query) {
    cancelDebounce();
    std::weak_ptr<int> alive = _alive;
    _debounce =
        _ctx.app.platform().addTimer(kDebounceMs, false, [this, alive, query = std::move(query)] {
            if (alive.expired())
                return;
            _debounce = 0;
            // A newer edit owns the search (its own debounce is pending).
            if (std::string(str::trim(_field->text())) != query)
                return;
            runSearch(query);
        });
}

void MessageSearch::onFieldChanged() {
    const std::string q(str::trim(_field->text()));
    if (q == _query && !q.empty())
        return; // the results and the pick still belong to this text
    cancelDebounce();
    clearResults();
    updateTabs();
    if (q.empty()) {
        populateRecent();
        return;
    }
    if (populateSuggestions())
        return;
    _list->setVisible(true);
    addStatus(tr("Searching\xE2\x80\xA6"));
    scheduleSearch(q);
}

void MessageSearch::runSearch(const std::string &query) {
    cancelDebounce();
    const std::string q(str::trim(query));
    clearResults();
    updateTabs();
    if (q.empty()) {
        populateRecent();
        return;
    }
    _query = q;
    _terms = model::searchTerms(q);
    updateTabs();
    showTab();
}

model::Backend::SearchQuery MessageSearch::parsed() const {
    model::Backend::SearchQuery q;
    // Without the filters the text is the service's own business.
    if (_ctx.backend().capabilities().searchFilters)
        q = model::parseSearch(_ctx.store, _query, base::localDay(_ctx.backend().nowSecs()));
    else
        q.text = _query;
    if (q.in == model::kNoConv && _onlyHere)
        q.in = _scopeConv; // a typed in: outranks the toggle
    q.sort = _sort;
    return q;
}

void MessageSearch::showTab() {
    clearRows();
    _files->setVisible(_tab == Tab::Files);
    _list->setVisible(_tab != Tab::Files);
    switch (_tab) {
    case Tab::Messages:
        if (_loaded) {
            populate();
            break;
        }
        addStatus(tr("Searching\xE2\x80\xA6"));
        if (!_loading)
            requestMessages(1);
        break;
    case Tab::Files:
        showFiles();
        break;
    case Tab::Channels:
        populateChannels();
        break;
    case Tab::People:
        populatePeople();
        break;
    }
    _card->invalidateLayout();
}

void MessageSearch::requestMessages(int page) {
    model::Backend::SearchQuery q = parsed();
    if (!q.any()) { // "in:#design" and nothing to look for yet
        clearRows();
        addStatus(tr("Type something to search for."));
        return;
    }
    q.page                   = page;
    _loading                 = true;
    const uint32_t     gen   = ++_generation;
    std::weak_ptr<int> alive = _alive;
    _ctx.backend().searchMessages(
        std::move(q), [this, alive, gen, page](model::Backend::SearchPage answer) {
            if (alive.expired() || gen != _generation)
                return;
            _loading  = false;
            _loaded   = true;
            _nextPage = answer.nextPage;
            if (page <= 1) {
                _error = std::move(answer.error);
                _total = answer.total;
            } else if (!answer.error.empty()) {
                return; // what is shown stays; the end of the list
            }
            const size_t from = _results.size();
            for (model::Backend::SearchHit &h : answer.hits) {
                // Something newly posted moves the pages along: shown once.
                bool seen = false;
                for (size_t i = 0; i < from && !seen; ++i)
                    seen = _results[i].conv == h.conv && _results[i].ts == h.ts;
                if (!seen)
                    _results.push_back(std::move(h));
            }
            updateTabs();
            if (_tab != Tab::Messages)
                return;
            if (page <= 1) {
                populate();
            } else {
                addMessageRows(from);
                _card->invalidateLayout();
            }
        }
    );
}

void MessageSearch::loadMore() {
    if (_nextPage > 0 && !_loading)
        requestMessages(_nextPage);
}

void MessageSearch::showFiles() {
    model::Backend::SearchQuery q = parsed();
    if (!q.any()) {
        _files->setVisible(false);
        _list->setVisible(true);
        addStatus(tr("Type something to search for."));
        return;
    }
    _files->show(
        [this, q = std::move(q)](int page, prim::Fn<void(model::Backend::FilesPage)> done) {
            model::Backend::SearchQuery ask = q;
            ask.page                        = page;
            _ctx.backend().searchFiles(std::move(ask), std::move(done));
        },
        tr("No files found.")
    );
}

void MessageSearch::setTab(Tab t) {
    if (_tab == t)
        return;
    _tab = t;
    _tabs->setActive(int(t));
    const std::string q(str::trim(_field->text()));
    if (!q.empty() && q == _query)
        showTab();
    else
        runSearch(q);
    _field->focus();
}

void MessageSearch::setSort(Sort s) {
    if (_sort == s)
        return;
    _sort = s;
    _sortBox->setSelected(int(s));
    if (const std::string q(str::trim(_field->text())); !q.empty())
        runSearch(q);
    _field->focus();
}

std::string MessageSearch::tabText(Tab t) const {
    return _tabs->tabText(int(t));
}

// The counts for the field's text; no strip while there is nothing typed.
void MessageSearch::updateTabs() {
    const std::string q(str::trim(_field->text()));
    const bool        on = !q.empty() || !_query.empty();
    if (_tabs->visible() != on) {
        _tabs->setVisible(on);
        _card->invalidateLayout();
    }
    if (!on)
        return;
    std::string words;
    for (const std::string &t : model::searchTerms(_query.empty() ? q : _query))
        words += (words.empty() ? "" : " ") + t;
    _tabs->setCount(
        Tab::Messages, _loaded && _error.empty() ? std::max(_total, int(_results.size())) : -1
    );
    _tabs->setCount(Tab::Channels, words.empty() ? -1 : int(channelsMatching(words).size()));
    _tabs->setCount(Tab::People, words.empty() ? -1 : int(peopleMatching(words).size()));
}

void MessageSearch::setScopeConv(ConvRef conv) {
    if (conv == _scopeConv)
        return; // the same chat: the toggle, the results and the pick stay
    _scopeConv = conv;
    _onlyHere  = conv != model::kNoConv; // scoped while a conversation is open
    refreshScope();
    // The results shown were searched in another scope: drop them, so the
    // reopen (show) searches the field's text again.
    clearResults();
}

void MessageSearch::refreshScope() {
    _scopeBox->setChecked(_onlyHere);
    _scopeName->setText(
        _scopeConv != model::kNoConv ? searchConvLabel(_ctx.store, _scopeConv) : ""
    );
    const bool here    = _scopeConv != model::kNoConv;
    const bool filters = _ctx.backend().capabilities().searchFilters;
    if (_scopeRow->visible() == (here || filters) && _scopeBox->visible() == here &&
        _filters->visible() == filters)
        return; // the store's Users changes land here often: no relayout
    _scopeRow->setVisible(here || filters);
    _scopeBox->setVisible(here);
    _scopeName->setVisible(here);
    _sortBox->setVisible(filters);
    _filters->setVisible(filters);
    _card->invalidateLayout();
}

void MessageSearch::setOnlyHere(bool on) {
    if (_onlyHere == on)
        return;
    _onlyHere = on;
    _scopeBox->setChecked(on);
    if (!visible()) {
        clearResults(); // show() searches the text again
        return;
    }
    // The results shown belong to the other scope: search again at once,
    // and keep typing in the field.
    const std::string q(str::trim(_field->text()));
    if (!q.empty())
        runSearch(q);
    _field->focus();
}

void MessageSearch::addStatus(std::string text) {
    _statusText = text;
    _mode       = Mode::Status;
    _list->content()->add<StatusRow>(std::move(text));
    _card->invalidateLayout(); // the list is a layout boundary: the card follows it
}

// A row of the list; the caller fills it. `text`: what it says (tests, names).
View *MessageSearch::addRow(std::string text, prim::Fn<void()> pick) {
    const size_t i   = _rows.size();
    auto        *row = _list->content()->add<ResultRow>();
    row->setFocusable(false);
    row->onClick = [this, i] { activate(int(i)); };
    _rows.push_back(row);
    _rowTexts.push_back(std::move(text));
    _picks.push_back(std::move(pick));
    return row;
}

void MessageSearch::populate() {
    clearRows();
    if (_results.empty()) {
        if (!_error.empty()) {
            addStatus(
                _error == "ratelimited"
                    ? std::string(tr("Too many searches. Try again in a minute."))
                    : str::concat({tr("Search failed. Try again later."), " (", _error, ")"})
            );
            return;
        }
        addStatus(tr("No results found."));
        // The likeliest reason: it was said somewhere else.
        if (_onlyHere && _scopeConv != model::kNoConv) {
            auto *box = _list->content()->add<View>();
            box->style().row().padding(12, 8);
            auto *all = box->add<Button>(
                tr("Search everywhere"), Button::Kind::Secondary, Button::Form::Small
            );
            all->setFocusable(false);
            // Later: the click's own button goes with the list.
            all->onClick = [this] {
                _ctx.app.platform().post([this, alive = std::weak_ptr<int>(_alive)] {
                    if (!alive.expired())
                        setOnlyHere(false);
                });
            };
        }
        return;
    }
    addMessageRows(0);
    _card->invalidateLayout();
}

void MessageSearch::addMessageRows(size_t from) {
    _mode                     = Mode::Messages;
    const model::Store &store = _ctx.store;
    _namedRev                 = store.namedRevision();
    const int64_t now         = _ctx.backend().nowSecs();
    for (size_t i = from; i < _results.size(); ++i) {
        const model::Backend::SearchHit &r   = _results[i];
        std::string                      who = r.author, picture;
        if (r.user != model::kNoUser) {
            const model::User &u = store.user(r.user);
            if (u.placeholder)
                _ctx.backend().resolveUser(r.user);
            // An app posting under a name of its own keeps it.
            if (who.empty() || !(u.bot || u.placeholder))
                who = std::string(u.label());
            picture = u.avatar;
        }
        const std::string where = searchConvLabel(store, r.conv);
        if (who.empty())
            who = where;
        const std::string place = r.thread ? i18n::arg(tr("Thread in %1"), where) : where;
        const std::string text  = searchSnippet(store, r.text, _terms);
        const std::string when  = base::dateTimeLabel(model::tsSecs(r.ts), now);
        View             *row   = addRow(str::concat({who, "\n", place, "\n", text}), {});
        View             *col   = fillMessageRow(row, _avatars, who, picture, when);
        row->style().padding(12, 10);
        auto *line = col->add<Label>(place, Font::Small, C::FormTextMuted);
        line->setMaxLines(1);
        auto *body = col->add<Label>(text, Font::Body, C::FormText);
        body->setMaxLines(3);
        if (const auto marks = searchMatches(text, _terms); !marks.empty()) {
            text::Style plain  = font(Font::Body, C::FormText);
            plain.color        = themed(C::FormText);
            text::Style marked = font(Font::BodySemibold, C::FormText);
            marked.color       = plain.color;
            marked.background  = themed(C::MentionSelfBg);
            text::AttributedText   t;
            const std::string_view sv = text;
            uint32_t               at = 0;
            for (const auto &[a, b] : marks) {
                if (a > at)
                    t.append(sv.substr(at, a - at), plain);
                t.append(sv.substr(a, b - a), marked);
                at = b;
            }
            if (at < sv.size())
                t.append(sv.substr(at), plain);
            body->setRichText(std::move(t));
        }
    }
}

std::vector<ConvRef> MessageSearch::channelsMatching(std::string_view words) const {
    const model::Store  &st = _ctx.store;
    const std::string    q  = utf8::foldCase(words);
    std::vector<ConvRef> out;
    // Names starting with it first, then mine, then the shorter name.
    struct Rank {
        int     group;
        size_t  length;
        ConvRef conv;
    };
    std::vector<Rank> found;
    for (ConvRef c = 0; c < st.conversationCount(); ++c) {
        const model::Conversation &cv = st.conversation(c);
        if (cv.isDirect() || cv.name.empty())
            continue;
        const std::string name = utf8::foldCase(cv.name);
        const size_t      at   = name.find(q);
        if (at != std::string::npos)
            found.push_back({(at ? 2 : 0) + (cv.member ? 0 : 1), name.size(), c});
    }
    prim::sort(found.begin(), found.end(), [](const Rank &a, const Rank &b) {
        return a.group != b.group ? a.group < b.group : a.length < b.length;
    });
    for (const Rank &r : found)
        out.push_back(r.conv);
    return out;
}

std::vector<model::UserRef> MessageSearch::peopleMatching(std::string_view words) const {
    const model::Store         &st = _ctx.store;
    const std::string           q  = utf8::foldCase(words);
    std::vector<model::UserRef> first, rest;
    for (model::UserRef u = 0; u < st.userCount(); ++u) {
        const model::User &user = st.user(u);
        if (user.placeholder || user.deleted)
            continue;
        const screens::FoldedUser &f = _ctx.people.folded(st, u);
        if (!utf8::containsPrefolded(f.folded, q))
            continue;
        (str::startsWith(f.label(), q) || str::startsWith(f.name(), q) ? first : rest).push_back(u);
    }
    first.insert(first.end(), rest.begin(), rest.end());
    return first;
}

void MessageSearch::addPerson(model::UserRef u, prim::Fn<void()> pick) {
    const model::User &user = _ctx.store().user(u);
    const std::string  who(user.label());
    std::string        sub = user.name.empty() ? "" : "@" + user.name;
    if (!user.title.empty())
        sub += (sub.empty() ? "" : " \xC2\xB7 ") + user.title;
    View *row = addRow(who + "\n" + sub, std::move(pick));
    View *col = fillMessageRow(row, _avatars, who, user.avatar, {});
    row->style().padding(12, 8);
    if (!sub.empty())
        col->add<Label>(sub, Font::Small, C::FormTextMuted)->setMaxLines(1);
}

void MessageSearch::addConversation(ConvRef c, prim::Fn<void()> pick) {
    const model::Conversation &cv   = _ctx.store().conversation(c);
    const std::string          name = searchConvLabel(_ctx.store, c);
    std::string                sub  = cv.member ? "" : std::string(tr("Not joined"));
    if (const std::string topic = searchPreview(_ctx.store, cv.topic); !topic.empty())
        sub += (sub.empty() ? "" : " \xC2\xB7 ") + topic;
    View *row = addRow(name + "\n" + sub, std::move(pick));
    row->add<Label>(name, Font::BodySemibold, C::FormText)->setMaxLines(1);
    if (!sub.empty())
        row->add<Label>(sub, Font::Small, C::FormTextMuted)->setMaxLines(1);
}

void MessageSearch::populateChannels() {
    std::string words;
    for (const std::string &t : _terms)
        words += (words.empty() ? "" : " ") + t;
    std::vector<ConvRef> found = channelsMatching(words);
    if (words.empty() || found.empty()) {
        addStatus(words.empty() ? tr("Type something to search for.") : tr("No channels found."));
        return;
    }
    found.resize(std::min(found.size(), kMaxPicks));
    _mode     = Mode::Picks;
    _namedRev = _ctx.store().namedRevision();
    for (const ConvRef c : found)
        addConversation(c, [this, c] {
            if (_ctx.openConversation)
                _ctx.openConversation(c);
        });
}

void MessageSearch::populatePeople() {
    std::string words;
    for (const std::string &t : _terms)
        words += (words.empty() ? "" : " ") + t;
    std::vector<model::UserRef> found = peopleMatching(words);
    if (words.empty() || found.empty()) {
        addStatus(words.empty() ? tr("Type something to search for.") : tr("No people found."));
        return;
    }
    found.resize(std::min(found.size(), kMaxPicks));
    _mode     = Mode::Picks;
    _namedRev = _ctx.store().namedRevision();
    for (const model::UserRef u : found)
        addPerson(u, [this, u] {
            if (_ctx.messageUser)
                _ctx.messageUser(u);
        });
}

bool MessageSearch::populateSuggestions() {
    if (!_ctx.backend().capabilities().searchFilters)
        return false;
    const model::SearchToken tok = model::openToken(_field->text());
    if (tok.kind == model::SearchToken::Kind::None)
        return false;
    const model::Store &st = _ctx.store;
    clearRows();
    const auto person = [&](model::UserRef u) {
        const model::User &user = st.user(u);
        addPerson(u, [this, v = "@" + (user.name.empty() ? user.id : user.name)] {
            completeToken(v);
        });
    };
    if (tok.kind == model::SearchToken::Kind::In)
        for (const ConvRef c : channelsMatching(tok.value)) {
            if (_rows.size() >= kMaxSuggest / (tok.value.empty() ? 1 : 2))
                break;
            addConversation(c, [this, v = "#" + st.conversation(c).name] { completeToken(v); });
        }
    else if (tok.value.empty() && st.me != model::kNoUser)
        person(st.me); // my own messages: the commonest from:
    for (const model::UserRef u : peopleMatching(tok.value)) {
        if (_rows.size() >= kMaxSuggest)
            break;
        if (tok.value.empty() && u == st.me)
            continue;
        person(u);
    }
    if (_rows.empty())
        return false; // nobody known by that: the service may know them
    _mode     = Mode::Suggest;
    _namedRev = _ctx.store().namedRevision();
    _sel      = 0;
    _rows[0]->setChecked(true);
    _list->setVisible(true);
    _card->invalidateLayout();
    return true;
}

void MessageSearch::populateRecent() {
    clearRows();
    _list->setVisible(!_recent.empty());
    if (_recent.empty())
        return;
    _mode = Mode::Recent;
    for (const std::string &r : _recent) {
        View *row = addRow(r, [this, r] {
            setQuery(r);
            runSearch(r);
        });
        row->style().row().spacing(8).items(Align::Center);
        row->add<IconView>(Icon::Clock, 14, C::FormTextFaint);
        auto *l = row->add<Label>(r, Font::Body, C::FormText);
        l->setMaxLines(1);
        l->style().shrink = 1;
    }
    _card->invalidateLayout();
}

void MessageSearch::remember() {
    if (_query.empty())
        return;
    std::erase(_recent, _query);
    _recent.insert(_recent.begin(), _query);
    if (_recent.size() > kMaxRecent)
        _recent.pop_back();
}

void MessageSearch::setQuery(std::string text) {
    _field->setText(text);
    _field->setSelection(uint32_t(text.size()), uint32_t(text.size()));
    _field->focus();
}

// The value in place of what was typed of it; the space ends the token.
void MessageSearch::completeToken(const std::string &value) {
    const std::string        text = _field->text();
    const model::SearchToken tok  = model::openToken(text);
    if (tok.kind != model::SearchToken::Kind::None)
        setQuery(str::concat({text.substr(0, tok.start), tok.prefix, value, " "}));
}

void MessageSearch::addModifier(std::string_view modifier) {
    const std::string text(str::trim(_field->text()));
    setQuery(str::concat({text, text.empty() ? "" : " ", modifier}));
}

void MessageSearch::openDateMenu() {
    if (!window())
        return;
    static constexpr int  kDays[] = {0, 1, 7, 30, 365};
    std::vector<MenuItem> items;
    for (const char *label :
         {tr("Today"),
          tr("Yesterday"),
          tr("Last 7 days"),
          tr("Last 30 days"),
          tr("Last 12 months"),
          tr("Any time")}) {
        MenuItem it;
        it.id    = int(items.size());
        it.label = label;
        items.push_back(std::move(it));
    }
    Menu::show(*window(), _dateBtn->windowRect(), std::move(items), [this](int id) {
        std::string text =
            model::withoutModifiers(_field->text(), {"after:", "before:", "on:", "during:"});
        const auto add = [&text](std::string_view m) {
            text = str::concat({text, text.empty() ? "" : " ", m});
        };
        if (id == 0)
            add("on:today");
        else if (id == 1)
            add("on:yesterday");
        else if (id < int(std::size(kDays))) {
            int y = 0, m = 0, d = 0;
            base::civilFromDays(base::localDay(_ctx.backend().nowSecs()) - kDays[id], &y, &m, &d);
            const auto two = [](int n) { return (n < 10 ? "0" : "") + str::number(n); };
            add(str::concat({"after:", str::number(y), "-", two(m), "-", two(d)}));
        }
        setQuery(text.empty() ? text : text + " ");
    });
}

void MessageSearch::openHasMenu() {
    if (!window())
        return;
    static constexpr const char *kMods[] = {
        "has:link", "has:file", "has:reaction", "has:pin", "is:thread", "is:saved"
    };
    std::vector<MenuItem> items;
    for (const char *label :
         {tr("Link"),
          tr("File"),
          tr("Reaction"),
          tr("Pin"),
          tr("In a thread"),
          tr("Saved for later")}) {
        MenuItem it;
        it.id    = int(items.size());
        it.label = label;
        items.push_back(std::move(it));
    }
    Menu::show(*window(), _hasBtn->windowRect(), std::move(items), [this](int id) {
        addModifier(str::concat({kMods[id], " "}));
    });
}

void MessageSearch::renameSoon() {
    if (_renameQueued)
        return;
    _renameQueued            = true;
    std::weak_ptr<int> alive = _alive;
    _ctx.app.platform().post([this, alive] {
        if (alive.expired())
            return;
        _renameQueued = false;
        rename();
    });
}

void MessageSearch::rename() {
    const int   sel = _sel;
    const float y   = _list->scrollOffset();
    switch (_mode) {
    case Mode::Messages:
        populate();
        break;
    case Mode::Picks: // the names decide who matches, too
        updateTabs();
        showTab();
        break;
    case Mode::Suggest:
        populateSuggestions();
        break;
    default:
        return;
    }
    if (_sel >= 0 && size_t(_sel) < _rows.size())
        _rows[size_t(_sel)]->setChecked(false);
    _sel = sel < int(_rows.size()) ? sel : -1;
    if (_sel >= 0)
        _rows[size_t(_sel)]->setChecked(true);
    _list->scrollTo(y);
}

void MessageSearch::navigateBy(int delta) {
    if (_rows.empty())
        return;
    const int n = int(_rows.size());
    _sel        = _sel < 0 ? (delta > 0 ? 0 : n - 1) : std::clamp(_sel + delta, 0, n - 1);
    for (int i = 0; i < n; ++i)
        _rows[size_t(i)]->setChecked(i == _sel);
    _list->ensureVisible(_rows[size_t(_sel)]);
    if (_mode == Mode::Messages && _sel >= n - 5)
        loadMore();
}

void MessageSearch::activate(int index) {
    cancelDebounce();
    if (index < 0 || size_t(index) >= _rows.size())
        return;
    if (_mode != Mode::Messages) {
        // A click's own row may go with the list: act once it is done.
        const bool closes = _mode == Mode::Picks;
        if (closes)
            remember();
        _ctx.app.platform().post(
            [this, alive = std::weak_ptr<int>(_alive), pick = _picks[size_t(index)], closes] {
                if (alive.expired())
                    return;
                if (closes)
                    hideNow();
                pick();
            }
        );
        return;
    }
    if (size_t(index) >= _results.size())
        return;
    const model::Backend::SearchHit hit = _results[size_t(index)];
    remember();
    if (onResult)
        onResult(hit.conv, hit.ts, hit.thread);
    close();
}

} // namespace shell
