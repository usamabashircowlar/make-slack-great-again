// The huddle card at the foot of the sidebar, over my own row, as Slack has
// it: the huddle I am in (where, how long, who is there and who talks; mute,
// devices, leave), else one somebody started with me (join or dismiss). It
// only shows what it is given: shell_huddle.cpp runs the call.
#pragma once

#include "screens/common/context.h"
#include "ui/ui.h"

#include "prim/fn.h"

#include <memory>
#include <string>
#include <vector>

namespace shell {

class Avatars;
class GlyphButton;

class HuddlePanel final : public ui::View {
public:
    struct Person {
        std::string name, picture;
        bool        talking = false, muted = false;
        std::string reaction{}; // an emoji over them for a while
        bool        operator==(const Person &) const = default;
    };
    struct Look {
        enum class Kind : uint8_t { None, Call, Invite } kind = Kind::None;
        std::string         title, status;
        bool                trouble = false; // the status is a warning
        bool                muted = false, camera = false, sharing = false;
        std::vector<Person> people;
        bool                operator==(const Look &) const = default;
    };
    HuddlePanel(screens::Context &ctx, Avatars &avatars);
    ~HuddlePanel() override;

    void        show(Look look); // None hides it
    const Look &look() const { return _look; }

    prim::Fn<void()> onTitle, onMute, onLeave, onJoin, onDismiss, onCamera, onShare, onWindow;
    prim::Fn<void(ui::RectF anchor)> onDevices, onReact;

private:
    class Face;
    class Pill;
    static constexpr size_t kFaces = 5; // the rest are "+3"
    void                    showFaces();

    screens::Context &_ctx;
    Avatars          &_avatars;
    Look              _look;
    ui::IconView     *_icon;
    ui::Label        *_title, *_status, *_more;
    GlyphButton      *_camera, *_share, *_window, *_react, *_devices;
    ui::View         *_tools;
    ui::View         *_faces;
    Pill             *_mute, *_leave, *_join, *_dismiss;
    Face             *_face[kFaces];
};

} // namespace shell
