// The sidebar's Direct messages view (Slack's DMs tab): every open DM and
// group DM, most recent first, each with its picture, name, the time of its
// last message and what that said ("You: …" for mine). Over the list the
// title, "Unreads" (only those with unread messages), a new-message button
// and "Find a DM…".
//
// A preview is the Store's newest message. A conversation whose newest one
// isn't loaded gets its first page asked for (Backend::loadHistory, as
// opening it would), one conversation at a time and only for rows in sight.
#pragma once

#include "screens/common/context.h"
#include "screens/shell/avatars.h"
#include "ui/ui.h"

#include "prim/fn.h"
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace shell {

// "now", "6 min", "3:54 PM", "Yesterday", "March 15".
std::string                 dmTime(int64_t secs, int64_t now);
// The open DMs and group DMs with something in them, most recent first.
std::vector<model::ConvRef> dmOrder(const model::Store &store);

class DmList : public ui::View {
public:
    DmList(screens::Context &ctx, Avatars &avatars);
    ~DmList() override;

    void select(model::ConvRef conv);
    void refresh(); // from the Store, if anything it shows changed
    void clear();   // another workspace: the filters go

    prim::Fn<void()>                           onCompose;
    prim::Fn<void(model::ConvRef, ui::PointF)> onMenu; // a row's context menu

    // The conversation whose first page is being loaded for its preview.
    model::ConvRef                     fetching() const { return _fetching; }
    void                               setUnreadsOnly(bool on);
    ui::TextEdit                      &field() const { return *_field; }
    ui::ScrollView                    &scroll() const { return *_scroll; }
    const std::vector<model::ConvRef> &shown() const { return _shown; }
    std::string                        rowText(size_t i) const; // tests: "name\ntime\npreview"
    int rowUnread(size_t i) const { return i < _entries.size() ? int(_entries[i].unread) : 0; }

private:
    class Row;
    struct Entry {
        model::ConvRef conv = model::kNoConv;
        std::string    name, picture, time, preview;
        uint32_t       unread   = 0;
        bool           selected = false, muted = false;
        bool           operator==(const Entry &) const = default;
    };
    void  refreshSoon();
    void  rebuild();
    Entry entryOf(model::ConvRef c) const;
    void  fetchNext(); // the next row in sight without its preview
    void  visibilityChanged(bool on) override;

    screens::Context                          &_ctx;
    Avatars                                   &_avatars;
    ui::TextEdit                              *_field   = nullptr;
    ui::Clickable                             *_unreads = nullptr;
    ui::ScrollView                            *_scroll  = nullptr;
    ui::Label                                 *_empty   = nullptr;
    std::vector<model::ConvRef>                _shown;
    std::vector<Entry>                         _entries;
    std::vector<Row *>                         _rows;
    // Newest message each conversation's page was asked for at, by id: one
    // that stays unknown (deleted, refused) isn't asked for over and over.
    std::unordered_map<std::string, model::Ts> _asked;
    model::ConvRef                             _selected    = model::kNoConv;
    bool                                       _unreadsOnly = false;
    model::ConvRef                             _fetching    = model::kNoConv;
    uint32_t                                   _generation  = 0;
    plat::TimerId                              _timer = 0, _clock = 0;
    model::Store::ObserverId                   _observer = 0;
    std::shared_ptr<int>                       _alive    = std::make_shared<int>(0);
};

} // namespace shell
