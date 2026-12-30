// The huddle's own window: everyone's camera (or their avatar), a shared
// screen large with the others beside it, and mute, camera and leave below.
// It shows what it is given (shell_huddle.cpp); pictures arrive by slot.
#pragma once

#include "app/huddle/strokes.h"
#include "screens/common/context.h"
#include "ui/ui.h"

#include "prim/fn.h"

#include <memory>
#include <string>
#include <vector>

namespace shell {

class Avatars;

class HuddleStage final : public ui::View {
public:
    struct Person {
        std::string name, avatar;
        int         slot    = -1; // their pictures'; -1 = no camera on
        bool        talking = false, muted = false;
        bool        screen = false;  // a shared screen, not a face
        std::string reaction;        // an emoji over them for a while
        std::string attendee;        // whose
        bool        mayDraw = false; // on the shared screen, with the mouse
        bool        own     = false; // …mine: shown small, for me to check
        bool        operator==(const Person &) const = default;
    };
    struct Look {
        std::vector<Person> people;
        bool                muted = false, camera = false, sharing = false;
        std::string         status;
        bool                operator==(const Look &) const = default;
    };
    HuddleStage(screens::Context &ctx, Avatars &avatars);
    ~HuddleStage() override;

    void                                  show(Look look);
    const Look                           &look() const { return _look; }
    // A new picture for a slot (huddle::Call::onPicture); copied.
    void                                  picture(int slot, const uint32_t *pixels, int w, int h);
    // Someone's line on the screen `d.item` shares.
    void                                  draw(const std::string &who, const huddle::Draw &d);
    // Mine: for the others (it is drawn here already).
    prim::Fn<void(const huddle::Draw &d)> onDraw;
    int                                   hue = 0; // my colour
    // Whether that slot has one on screen (tests).
    bool                                  hasPicture(int slot) const;
    ui::RectF                             tileRect(size_t i) const;

    prim::Fn<void()>                       onMute, onCamera, onShare, onLeave, onClose, onMaximize;
    // The strip on top with the title, maximize and close: ours to draw, as
    // GNOME gives a window none.
    void                                   setTitle(std::string title);
    plat::HitArea                          hitArea(plat::Point p) const; // the window's
    // The most a slot can show, in device pixels, whenever that changes.
    prim::Fn<void(int slot, int w, int h)> onSize;
    prim::Fn<void(ui::RectF anchor)>       onReact; // the emoji button

    void layout() override;
    void paint(gfx::Painter &p) override;

private:
    class Tile;
    class Round;
    class Chrome;
    screens::Context   &_ctx;
    Avatars            &_avatars;
    Look                _look;
    std::vector<Tile *> _tiles;
    ui::Label          *_status, *_title;
    Chrome             *_max, *_close;
    float               _top = 0; // the strip's height; 0 = the OS has a title bar
    ui::View           *_bar;
    Round              *_mute, *_camera, *_share, *_react, *_leave;
};

} // namespace shell
