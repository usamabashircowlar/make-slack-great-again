#include "app/huddle/engine.h"

#include "app/huddle/frames.h"
#include "base/log.h"
#include "base/process.h"
#include "base/thread.h"
#include "plat/plat.h"

#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
#endif

namespace huddle {

struct Engine::Impl : std::enable_shared_from_this<Engine::Impl> {
    explicit Impl(plat::App &a) : app(a) {}
    plat::App   &app;
    Engine      *owner = nullptr; // null once the Engine is gone
    int          fd = -1, pid = -1;
    base::Thread reader;
    void        *memory = nullptr;

    void post(std::string line, bool end) {
        app.post([weak = weak_from_this(), line = std::move(line), end]() mutable {
            auto self = weak.lock();
            if (!self || !self->owner)
                return;
            if (end) {
                if (auto f = self->owner->onExit)
                    f();
            } else if (auto f = self->owner->onLine) {
                f(std::move(line));
            }
        });
    }
};

Engine::Engine(plat::App &app) : _impl(std::make_shared<Impl>(app)) {
    _impl->owner = this;
}

std::string Engine::find() {
#ifdef __linux__
    if (std::string e = base::env("MSGA_HUDDLE_HELPER"); !e.empty())
        return base::isExecutable(e) ? e : std::string();
    std::string  exe   = base::executablePath();
    const size_t slash = exe.rfind('/');
    if (slash == std::string::npos)
        return {};
    exe.resize(slash + 1);
    exe += "msga-huddle";
    return base::isExecutable(exe) ? exe : std::string();
#else
    return {};
#endif
}

#ifndef _WIN32

Engine::~Engine() {
    Impl &d = *_impl;
    d.owner = nullptr;
    if (d.memory)
        ::munmap(d.memory, frames::kBytes);
    d.memory = nullptr;
    if (d.fd < 0)
        return;
    ::shutdown(d.fd, SHUT_RDWR); // the end of its stdin, and of our reader
    d.reader.join();
    ::close(d.fd);
    // It leaves by itself; one that hangs must not keep the microphone.
    for (int i = 0; i < 20; ++i) {
        if (::waitpid(d.pid, nullptr, WNOHANG) != 0)
            return;
        ::usleep(10'000);
    }
    ::kill(d.pid, SIGKILL);
    ::waitpid(d.pid, nullptr, 0);
}

const uint32_t *Engine::picture(int slot) const {
    const auto *base = static_cast<const uint32_t *>(_impl->memory);
    return base && slot >= 0 && slot < frames::kSlots ? base + size_t(slot) * frames::kSlotPixels
                                                      : nullptr;
}

bool Engine::start(const std::string &exe, const std::vector<std::string> &args) {
    Impl &d = *_impl;
    int   sv[2];
    if (d.fd >= 0 || ::socketpair(AF_UNIX, SOCK_STREAM, 0, sv))
        return false;
    ::fcntl(sv[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(sv[1], F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t fa;
    ::posix_spawn_file_actions_init(&fa);
    ::posix_spawn_file_actions_adddup2(&fa, sv[1], 0);
    ::posix_spawn_file_actions_adddup2(&fa, sv[1], 1);
    // The pictures' memory, its descriptor 3. Without it the call goes on,
    // unseen.
    int mem = -1;
#ifdef __linux__
    mem = ::memfd_create("msga-huddle", MFD_CLOEXEC);
    if (mem >= 0 && ::ftruncate(mem, off_t(frames::kBytes)) == 0) {
        void *m = ::mmap(nullptr, frames::kBytes, PROT_READ, MAP_SHARED, mem, 0);
        if (m != MAP_FAILED) {
            d.memory = m;
            ::posix_spawn_file_actions_adddup2(&fa, mem, 3);
        }
    }
#endif
    std::vector<char *> argv{const_cast<char *>(exe.c_str())};
    for (const std::string &a : args)
        argv.push_back(const_cast<char *>(a.c_str()));
    argv.push_back(nullptr);
    pid_t     pid = -1;
    const int err = ::posix_spawn(&pid, exe.c_str(), &fa, nullptr, argv.data(), environ);
    ::posix_spawn_file_actions_destroy(&fa);
    ::close(sv[1]);
    if (mem >= 0)
        ::close(mem);
    if (err) {
        ::close(sv[0]);
        LOG_WARN("huddle", "%s could not be started: %d", exe.c_str(), err);
        return false;
    }
    d.fd  = sv[0];
    d.pid = pid;
    d.reader.start([raw = &d, fd = d.fd] { // the destructor joins it
        std::string buf;
        char        chunk[4096];
        for (;;) {
            const ssize_t n = ::read(fd, chunk, sizeof chunk);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            buf.append(chunk, size_t(n));
            size_t from = 0;
            for (size_t nl; (nl = buf.find('\n', from)) != std::string::npos; from = nl + 1)
                raw->post(buf.substr(from, nl - from), false);
            buf.erase(0, from);
        }
        raw->post({}, true);
    });
    return true;
}

void Engine::send(std::string_view line) {
    if (_impl->fd < 0)
        return;
    std::string out(line);
    out += '\n';
    for (size_t at = 0; at < out.size();) {
        const ssize_t n = ::send(_impl->fd, out.data() + at, out.size() - at, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return; // gone: the reader says so
        at += size_t(n);
    }
}

#else

Engine::~Engine() {
    _impl->owner = nullptr;
}
bool Engine::start(const std::string &, const std::vector<std::string> &) {
    return false;
}
void            Engine::send(std::string_view) {}
const uint32_t *Engine::picture(int) const {
    return nullptr;
}

#endif

} // namespace huddle
