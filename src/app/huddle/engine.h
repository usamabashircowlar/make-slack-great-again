// The media process of a call (src/huddle/main.cpp): msga-huddle, started
// with a socket as its stdin and stdout, one line per message. UI thread
// only; callbacks come later through App::post, none after the destructor.
#pragma once

#include "prim/fn.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace plat {
class App;
}

namespace huddle {

class Engine {
public:
    explicit Engine(plat::App &app);
    ~Engine(); // ends the process
    Engine(const Engine &)            = delete;
    Engine &operator=(const Engine &) = delete;

    // The helper: $MSGA_HUDDLE_HELPER, else beside our own executable; "" =
    // not installed (huddles open in the browser then).
    static std::string find();

    // Also runs the drawing overlay (overlay.h), which talks the same way.
    bool            start(const std::string &exe, const std::vector<std::string> &args = {});
    void            send(std::string_view line);
    // The slot's shared picture (frames.h), null when there is no memory for
    // them. Its writer waits for "got".
    const uint32_t *picture(int slot) const;

    prim::Fn<void(std::string line)> onLine;
    prim::Fn<void()>                 onExit; // it ended without being asked to

private:
    struct Impl;
    std::shared_ptr<Impl> _impl;
};

} // namespace huddle
