// The fake signaling server and media process of a huddle (fake_chime.py) for
// the suites that sit in one. POSIX only.
#pragma once

#include "base/file.h"
#include "base/str.h"

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <unistd.h>

namespace fakechime {

// The signaling server, one per process; what it and the engine heard.
struct Chime {
    std::string log, url;
    FILE       *pipe = nullptr;
    Chime() {
        char dir[] = "/tmp/msga-huddle-XXXXXX";
        log        = std::string(mkdtemp(dir)) + "/log";
        ::setenv("FAKE_HUDDLE_LOG", log.c_str(), 1);
        // Its stdin stays ours to close: it ends with this process.
        int in[2];
        if (::pipe(in))
            return;
        ::fcntl(in[1], F_SETFD, FD_CLOEXEC); // or the server would hold its own stdin open
        const std::string cmd = str::concat(
            {"exec python3 " FAKE_CHIME_SCRIPT " serve ", log, " <&", std::to_string(in[0])}
        );
        pipe = ::popen(cmd.c_str(), "r");
        ::close(in[0]);
        char line[64] = {};
        int  port     = 0;
        if (pipe && std::fgets(line, sizeof line, pipe) && std::sscanf(line, "PORT %d", &port) == 1)
            url = "ws://127.0.0.1:" + std::to_string(port);
    }
    std::string heard() const {
        std::string s;
        file::readAll(log, &s);
        return s;
    }
    bool   has(std::string_view what) const { return heard().find(what) != std::string::npos; }
    size_t count(std::string_view what) const {
        const std::string s = heard();
        size_t            n = 0;
        for (size_t at = 0; (at = s.find(what, at)) != std::string::npos; at += what.size())
            ++n;
        return n;
    }
};
inline Chime &chime() {
    static Chime c;
    std::remove(c.log.c_str());
    return c;
}

} // namespace fakechime
