// The emoji over someone who just reacted, in the huddle's card and window.
#pragma once

#include "screens/common/context.h"
#ifdef MSGA_HAVE_MESSAGES
#include "screens/messages/emoji_picker.h"
#endif
#include "ui/ui.h"

#include <memory>

#include <string>

namespace shell {

// A character as large as asked for (a Label only comes in the fonts' sizes).
class BigEmoji final : public ui::View {
public:
    BigEmoji(std::string glyph, float px) : _glyph(std::move(glyph)), _px(px) {}
    void paint(gfx::Painter &p) override {
        if (!_layout) {
            text::Style s;
            s.size  = _px * .8f; // colour emoji are taller than their font size
            _layout = text::layoutPlain(_glyph, s, windowScale());
        }
        const gfx::RectF ink = _layout->inkBounds();
        _layout->paint(p, snapPx({(width() - ink.w) / 2 - ink.x, (height() - ink.h) / 2 - ink.y}));
    }
    void styleChanged() override { _layout.reset(); }

private:
    std::string                   _glyph;
    float                         _px;
    std::unique_ptr<text::Layout> _layout;
};

class HuddleReaction {
public:
    // `name` "" = none. Made anew only when it changes.
    void set(ui::View &on, screens::Context &ctx, const std::string &name, float px) {
        if (name == _name)
            return;
        _name = name;
        if (_view)
            on.remove(_view);
        _view = nullptr;
#ifdef MSGA_HAVE_MESSAGES
        if (!name.empty()) {
            if (const std::string c = ctx.store().emojiFor(name).unicode; !c.empty())
                _view = on.add<BigEmoji>(c, px);
            else
                _view = screens::EmojiPicker::addGlyph(&on, ctx, name, px);
            _view->setHitTransparent(true);
        }
#else
        (void)ctx, (void)px;
#endif
        on.invalidateLayout();
        on.update();
    }
    void place(ui::RectF r) {
        if (_view)
            _view->setFrame(r);
    }
    const std::string &name() const { return _name; }

private:
    ui::View   *_view = nullptr;
    std::string _name;
};

} // namespace shell
