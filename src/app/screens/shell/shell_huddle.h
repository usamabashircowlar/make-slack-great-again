// The Shell's one huddle (shell_huddle.cpp): the call, whose it is, and one
// somebody has started with me.
#pragma once

#include "app/huddle/call.h"
#include "app/model/backend.h"
#include "screens/shell/huddle_stage.h"
#include "screens/shell/shell.h"

#include <memory>
#include <string>
#include <unordered_map>

namespace shell {

struct Shell::Huddles {
    struct Where { // a conversation of a workspace; its Store may go away
        std::string key, conv;
        bool        operator==(const Where &) const = default;
    };
    std::unique_ptr<huddle::Call>   call; // null: in none
    // The screen I share into it: null while I don't. Its picture is the
    // window's slot kOwnScreen.
    std::unique_ptr<huddle::Call>   share;
    static constexpr int            kOwnScreen = 100;
    std::unique_ptr<huddle::Engine> overlay; // others' lines over my shared screen
    // Who reacted (by attendee), and until when it shows.
    struct Reaction {
        std::string name;
        int64_t     until = 0;
    };
    std::unordered_map<std::string, Reaction> reactions;
    int                                       hue       = 0;     // mine, this call
    bool                                      shareTold = false; // shareLive() ran for this one
    Where                                     at;
    model::Backend::HuddleSeat                seat;
    std::string                               notice; // why the last one ended, for a while
    Where                                     invite; // conv "" = none
    plat::TimerId                             clock = 0, noticeTimer = 0;
    plat::TimerId                             ringTimer = 0;
    int                                       rings     = 0;
    // The huddle's own window, once there is something to see; closed by the
    // user it stays closed until asked for.
    std::unique_ptr<ui::Window>               window;
    HuddleStage                              *stage  = nullptr;
    bool                                      opened = false;
    std::string                               cameraError;
    bool                                      refreshing = false;
    std::shared_ptr<int>                      alive      = std::make_shared<int>(0);
};

} // namespace shell
