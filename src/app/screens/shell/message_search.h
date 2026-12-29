// Ctrl/Cmd+F, Ctrl+G and the header's search button: an overlay over the
// message area (list, typing line, composer) that dims it and puts a card at
// its top. From the top: the field with its icon and close button; "Only in
// this chat" (while a conversation is open) and the sort order; the filter
// chips (From, In, Date, Has), which type their modifier into the field, so
// the text always says everything the search does; the tabs Messages, Files,
// Channels, People once something is typed; then the list.
//
// Editing the field searches live (debounced) and drops the previous query's
// results and pick; Enter searches at once, or opens the pick while the text
// is unchanged. While a from: or in: is being typed the list suggests people
// and conversations instead (Enter or Tab takes one). An empty field lists
// the searches that led somewhere. ↑ / ↓ move through the list, Enter or a
// click opens a row; a message closes the search (onResult). The next page
// loads as the end scrolls into view. Esc and the close button fade it out.
#pragma once

#include "screens/common/context.h"
#include "app/model/search_query.h"
#include "screens/shell/avatars.h"
#include "ui/ui.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include "prim/fn.h"

namespace shell {

class FilesPage;
class TabStrip;

// A result's two lines: "#channel" (a DM's name bare, "Unknown channel"
// without one), and the message text, mentions named, its first 120
// characters on one line.
std::string searchConvLabel(const model::Store &store, model::ConvRef conv);
std::string searchPreview(const model::Store &store, std::string_view mrkdwn);
// A result's text: up to 280 characters on one line, starting near the first
// of `terms` (model::searchTerms) when that comes late, "\xE2\x80\xA6" where cut.
std::string searchSnippet(
    const model::Store &store, std::string_view mrkdwn, const std::vector<std::string> &terms
);
// Where `terms` occur in `text` (byte ranges, in order, not overlapping), any
// case. A short term only counts at a word's start.
std::vector<std::pair<uint32_t, uint32_t>>
searchMatches(std::string_view text, const std::vector<std::string> &terms);

class MessageSearch : public ui::View {
public:
    enum class Tab : uint8_t { Messages, Files, Channels, People };

    MessageSearch(screens::Context &ctx, Avatars &avatars);
    ~MessageSearch() override;

    // Shown → hidden at once, hidden → shown (fading in,
    // the field focused with its text selected).
    void toggle();
    void show();
    void hideNow();
    void close(); // fades out, then hides (Esc, the close button)
    // A workspace switch: the query and results go.
    void reset();
    bool shown() const { return visible() && !_closing; }

    // A result picked: its conversation, message and optional thread. The search closes.
    prim::Fn<void(model::ConvRef, model::Ts ts, model::Ts thread)> onResult;
    // The search hid (closed or toggled off) while its field had the focus.
    prim::Fn<void()>                                               onHidden;

    void           runSearch(const std::string &query);
    // The conversation the scope toggle names — the open one, set by the
    // shell on every open (kNoConv: no conversation, the toggle hides and
    // the search is workspace-wide). Scoped by default in each newly opened
    // one; reopened in the same one, the toggle is as it was left.
    void           setScopeConv(model::ConvRef conv);
    bool           onlyHere() const { return _onlyHere; }
    model::ConvRef scopeConv() const { return _scopeConv; }
    void           setOnlyHere(bool on); // the toggle (and tests)
    void           navigateBy(int delta);
    void           activate(int index);
    void           setTab(Tab t);
    Tab            tab() const { return _tab; }
    void           setSort(model::Backend::SearchSort s);
    void           loadMore(); // the next page of messages, if there is one
    // Tests: the rows shown, a tab's text, a row's lines.
    size_t         rowCount() const { return _rows.size(); }
    std::string    tabText(Tab t) const;
    std::string    rowText(size_t i) const { return i < _rowTexts.size() ? _rowTexts[i] : ""; }
    bool           suggesting() const { return _list && _mode == Mode::Suggest; }

    ui::TextEdit                                 &field() const { return *_field; }
    // The trimmed query _results belongs to (empty: no live results).
    const std::string                            &query() const { return _query; }
    const std::vector<model::Backend::SearchHit> &results() const { return _results; }
    int                                           selected() const { return _sel; }
    // What the list shows: the results' rows, or the one status row
    // ("Searching…", "No results found."); hidden before the first search.
    ui::View                                     *list() const { return _list; }
    std::string                                   statusText() const { return _statusText; }

    void paint(gfx::Painter &p) override;
    bool onEvent(ui::Event &e) override;
    bool tick(double nowMs) override;

private:
    class Card;
    class Tabs;
    // What the list's rows are.
    enum class Mode : uint8_t { None, Status, Messages, Picks, Suggest, Recent };
    // The field's text changed: while it no longer matches _query the
    // results and the pick are stale — drop them and search the new text
    // once typing pauses.
    void                        onFieldChanged();
    void                        scheduleSearch(std::string query);
    void                        cancelDebounce();
    // Results, rows and the pick go; a reply still in flight is ignored.
    void                        clearResults();
    void                        clearRows();
    void                        showTab();  // the current tab's list for _query
    void                        populate(); // the messages found
    void                        addMessageRows(size_t from);
    void                        populateChannels();
    void                        populatePeople();
    void                        populateRecent();
    bool                        populateSuggestions(); // false: no from: / in: being typed
    void                        requestMessages(int page);
    void                        showFiles();
    void                        updateTabs();
    ui::View                   *addRow(std::string text, prim::Fn<void()> pick);
    void                        addPerson(model::UserRef u, prim::Fn<void()> pick);
    void                        addConversation(model::ConvRef c, prim::Fn<void()> pick);
    void                        completeToken(const std::string &value);
    void                        setQuery(std::string text); // into the field, the caret at its end
    void                        addModifier(std::string_view modifier);
    void                        openDateMenu();
    void                        openHasMenu();
    void                        remember(); // the query led somewhere
    std::vector<model::UserRef> peopleMatching(std::string_view words) const;
    std::vector<model::ConvRef> channelsMatching(std::string_view words) const;
    model::Backend::SearchQuery parsed() const; // _query with the scope and the sort
    // The rows again (a user resolved: a name, a mention); the keyboard
    // selection stays. Coalesced: once per burst of changes.
    void                        renameSoon();
    void                        rename();
    void                        refreshScope(); // the row's visibility, check and name
    void                        addStatus(std::string text);
    bool                        key(const ui::Event &e);
    void                        animateTo(bool open);
    void                        finishHide();

    screens::Context                      &_ctx;
    Avatars                               &_avatars;
    Card                                  *_card      = nullptr;
    ui::TextEdit                          *_field     = nullptr;
    ui::View                              *_scopeRow  = nullptr;
    ui::CheckBox                          *_scopeBox  = nullptr;
    ui::Label                             *_scopeName = nullptr;
    ui::Dropdown                          *_sortBox   = nullptr;
    ui::View                              *_filters   = nullptr;
    ui::Button                            *_dateBtn = nullptr, *_hasBtn = nullptr;
    Tabs                                  *_tabs      = nullptr;
    ui::ScrollView                        *_list      = nullptr;
    FilesPage                             *_files     = nullptr;
    model::ConvRef                         _scopeConv = model::kNoConv;
    bool                                   _onlyHere  = false;
    Tab                                    _tab       = Tab::Messages;
    Mode                                   _mode      = Mode::None;
    model::Backend::SearchSort             _sort      = model::Backend::SearchSort::Relevant;
    std::vector<ui::Clickable *>           _rows;
    std::vector<std::string>               _rowTexts;
    std::vector<prim::Fn<void()>>          _picks; // per row, but for messages
    std::vector<model::Backend::SearchHit> _results;
    std::vector<std::string>               _terms;  // what the rows mark
    std::vector<std::string>               _recent; // newest first, this run only
    std::string                            _query;  // trimmed query _results belongs to
    std::string                            _statusText;
    std::string                            _error;
    int                                    _total = 0, _nextPage = 0;
    bool                                   _loaded = false, _loading = false;
    plat::TimerId                          _debounce   = 0; // live search, once typing pauses
    int                                    _sel        = -1;
    uint32_t                               _generation = 0; // the search a reply belongs to
    model::Store::ObserverId               _observer   = 0;
    std::shared_ptr<int>                   _alive      = std::make_shared<int>(0);
    // The fades (350 ms, OutCubic in, InCubic out): the dimming's
    // alpha and the card's opacity, from where they are towards the target.
    float                                  _alpha = 0, _opacity = 0;
    float                                  _alphaFrom = 0, _opacityFrom = 0;
    double                                 _start        = -1;
    bool                                   _closing      = false;
    bool                                   _renameQueued = false;
    uint64_t _namedRev = 0; // Store::namedRevision the rows were named at
};

} // namespace shell
