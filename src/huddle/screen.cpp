#include "screen.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <dbus/dbus.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>

namespace huddle {

namespace {

// PipeWire's library, opened when a screen is shared: a machine without it
// can still talk.
struct Pw {
    void *lib = nullptr;
#define PW(name) decltype(&::name) name = nullptr
    PW(pw_init);
    PW(pw_thread_loop_new);
    PW(pw_thread_loop_destroy);
    PW(pw_thread_loop_get_loop);
    PW(pw_thread_loop_start);
    PW(pw_thread_loop_stop);
    PW(pw_thread_loop_lock);
    PW(pw_thread_loop_unlock);
    PW(pw_context_new);
    PW(pw_context_destroy);
    PW(pw_context_connect);
    PW(pw_context_connect_fd);
    PW(pw_core_disconnect);
    PW(pw_properties_new);
    PW(pw_stream_new);
    PW(pw_stream_destroy);
    PW(pw_stream_add_listener);
    PW(pw_stream_connect);
    PW(pw_stream_update_params);
    PW(pw_stream_dequeue_buffer);
    PW(pw_stream_queue_buffer);
#undef PW
    bool load() {
        lib = ::dlopen("libpipewire-0.3.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!lib)
            return false;
        bool ok = true;
#define PW(name) ok &= (name = reinterpret_cast<decltype(name)>(::dlsym(lib, #name))) != nullptr
        PW(pw_init);
        PW(pw_thread_loop_new);
        PW(pw_thread_loop_destroy);
        PW(pw_thread_loop_get_loop);
        PW(pw_thread_loop_start);
        PW(pw_thread_loop_stop);
        PW(pw_thread_loop_lock);
        PW(pw_thread_loop_unlock);
        PW(pw_context_new);
        PW(pw_context_destroy);
        PW(pw_context_connect);
        PW(pw_context_connect_fd);
        PW(pw_core_disconnect);
        PW(pw_properties_new);
        PW(pw_stream_new);
        PW(pw_stream_destroy);
        PW(pw_stream_add_listener);
        PW(pw_stream_connect);
        PW(pw_stream_update_params);
        PW(pw_stream_dequeue_buffer);
        PW(pw_stream_queue_buffer);
#undef PW
        if (ok)
            pw_init(nullptr, nullptr);
        return ok;
    }
};

constexpr char kDest[] = "org.freedesktop.portal.Desktop";
constexpr char kPath[] = "/org/freedesktop/portal/desktop";
constexpr char kCast[] = "org.freedesktop.portal.ScreenCast";

// a{sv}, one entry at a time.
class Options {
public:
    explicit Options(DBusMessageIter *to) : _to(to) {
        dbus_message_iter_open_container(to, DBUS_TYPE_ARRAY, "{sv}", &_dict);
    }
    ~Options() { dbus_message_iter_close_container(_to, &_dict); }
    void add(const char *key, const char *v) { put(key, "s", DBUS_TYPE_STRING, &v); }
    void add(const char *key, uint32_t v) {
        dbus_uint32_t u = v;
        put(key, "u", DBUS_TYPE_UINT32, &u);
    }

private:
    void put(const char *key, const char *sig, int type, const void *v) {
        DBusMessageIter e, var;
        dbus_message_iter_open_container(&_dict, DBUS_TYPE_DICT_ENTRY, nullptr, &e);
        dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &key);
        dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, sig, &var);
        dbus_message_iter_append_basic(&var, type, v);
        dbus_message_iter_close_container(&e, &var);
        dbus_message_iter_close_container(&_dict, &e);
    }
    DBusMessageIter *_to, _dict;
};

struct Message { // owned
    DBusMessage *m = nullptr;
    explicit Message(DBusMessage *x = nullptr) : m(x) {}
    Message(Message &&o) noexcept : m(std::exchange(o.m, nullptr)) {}
    ~Message() {
        if (m)
            dbus_message_unref(m);
    }
    explicit operator bool() const { return m; }
};

// The value of `key` in the a{sv} at `it`, as a variant's inside.
bool lookup(DBusMessageIter it, const char *key, DBusMessageIter *value) {
    if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY)
        return false;
    DBusMessageIter dict;
    for (dbus_message_iter_recurse(&it, &dict);
         dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY;
         dbus_message_iter_next(&dict)) {
        DBusMessageIter e;
        const char     *k = nullptr;
        dbus_message_iter_recurse(&dict, &e);
        dbus_message_iter_get_basic(&e, &k);
        dbus_message_iter_next(&e);
        if (std::strcmp(k, key))
            continue;
        dbus_message_iter_recurse(&e, value);
        return true;
    }
    return false;
}

} // namespace

struct Screen::Impl {
    Picture           picture;
    Ended             ended;
    std::atomic<bool> stop{false};
    std::thread       worker;

    // ── The picker ──────────────────────────────────────────────────────────
    DBusConnection *bus = nullptr;
    std::string     session; // its object path
    int             tokens = 0;
    Place           place; // set before the first picture

    // A portal call that answers later, with a Response signal. Empty: it
    // failed, was cancelled, or we are stopping; `why` says which.
    template <class Fill>
    Message request(const char *method, const char **why, Fill &&fill) {
        std::string sender = dbus_bus_get_unique_name(bus) + 1;
        for (char &c : sender)
            if (c == '.')
                c = '_';
        const std::string token =
            "msga" + std::to_string(::getpid()) + "_" + std::to_string(++tokens);
        const std::string handle = std::string(kPath) + "/request/" + sender + "/" + token;
        const std::string match  = "type='signal',interface='org.freedesktop.portal.Request',"
                                   "member='Response',path='" +
                                   handle + "'";
        dbus_bus_add_match(bus, match.c_str(), nullptr);
        Message         call(dbus_message_new_method_call(kDest, kPath, kCast, method));
        DBusMessageIter it;
        dbus_message_iter_init_append(call.m, &it);
        fill(it, token.c_str());
        *why = "no screen picker answered";
        DBusError e;
        dbus_error_init(&e);
        Message reply(dbus_connection_send_with_reply_and_block(bus, call.m, 10'000, &e));
        if (!reply) {
            dbus_error_free(&e);
            return Message();
        }
        // However long the user takes to choose.
        while (!stop) {
            if (!dbus_connection_read_write(bus, 200)) {
                *why = "the desktop's bus went away";
                return Message();
            }
            while (DBusMessage *raw = dbus_connection_pop_message(bus)) {
                Message m(raw);
                if (!dbus_message_is_signal(raw, "org.freedesktop.portal.Request", "Response") ||
                    !dbus_message_has_path(raw, handle.c_str()))
                    continue;
                dbus_bus_remove_match(bus, match.c_str(), nullptr);
                dbus_uint32_t code = 2;
                dbus_message_get_args(raw, nullptr, DBUS_TYPE_UINT32, &code, DBUS_TYPE_INVALID);
                *why = code == 1 ? "cancelled" : "the screen picker failed";
                return code == 0 ? std::move(m) : Message();
            }
        }
        return Message();
    }
    static DBusMessageIter results(const Message &m) {
        DBusMessageIter it;
        dbus_message_iter_init(m.m, &it);
        dbus_message_iter_next(&it);
        return it;
    }

    // The stream's node, and PipeWire's socket in *fd. 0: nothing to show.
    uint32_t pick(int *fd, const char **why) {
        *why = "no desktop bus";
        bus  = dbus_bus_get_private(DBUS_BUS_SESSION, nullptr);
        if (!bus)
            return 0;
        dbus_connection_set_exit_on_disconnect(bus, FALSE);
        Message made = request("CreateSession", why, [](DBusMessageIter &it, const char *token) {
            Options o(&it);
            o.add("handle_token", token);
            o.add("session_handle_token", token);
        });
        DBusMessageIter v;
        const char     *path = nullptr;
        if (!made || !lookup(results(made), "session_handle", &v))
            return 0;
        dbus_message_iter_get_basic(&v, &path); // "s", by the portal's own mistake
        session                = path;
        const char       *obj  = session.c_str();
        const std::string gone = "type='signal',interface='org.freedesktop.portal.Session',"
                                 "member='Closed',path='" +
                                 session + "'";
        dbus_bus_add_match(bus, gone.c_str(), nullptr);
        if (!request("SelectSources", why, [&](DBusMessageIter &it, const char *token) {
                dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &obj);
                Options o(&it);
                o.add("handle_token", token);
                o.add("types", uint32_t(1 | 2));   // a monitor or a window
                o.add("cursor_mode", uint32_t(2)); // in the picture
            }))
            return 0;
        Message started = request("Start", why, [&](DBusMessageIter &it, const char *token) {
            const char *parent = "";
            dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &obj);
            dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &parent);
            Options o(&it);
            o.add("handle_token", token);
        });
        DBusMessageIter streams, one;
        if (!started || !lookup(results(started), "streams", &v)) // a(ua{sv})
            return 0;
        *why = "the screen picker gave nothing";
        dbus_message_iter_recurse(&v, &streams);
        if (dbus_message_iter_get_arg_type(&streams) != DBUS_TYPE_STRUCT)
            return 0;
        dbus_uint32_t node = 0;
        dbus_message_iter_recurse(&streams, &one);
        dbus_message_iter_get_basic(&one, &node);
        dbus_message_iter_next(&one);
        DBusMessageIter about, pair;
        if (lookup(one, "source_type", &about)) {
            dbus_uint32_t kind = 0;
            dbus_message_iter_get_basic(&about, &kind);
            place.monitor = kind == 1;
        }
        const auto two = [&](const char *key, int *a, int *b) { // (ii)
            dbus_int32_t v = 0;
            if (!lookup(one, key, &about) ||
                dbus_message_iter_get_arg_type(&about) != DBUS_TYPE_STRUCT)
                return false;
            dbus_message_iter_recurse(&about, &pair);
            dbus_message_iter_get_basic(&pair, &v);
            *a = v;
            dbus_message_iter_next(&pair);
            dbus_message_iter_get_basic(&pair, &v);
            *b = v;
            return true;
        };
        if (two("position", &place.x, &place.y))
            two("size", &place.w, &place.h);

        Message open(dbus_message_new_method_call(kDest, kPath, kCast, "OpenPipeWireRemote"));
        DBusMessageIter it;
        dbus_message_iter_init_append(open.m, &it);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &obj);
        {
            Options none(&it);
        }
        Message r(dbus_connection_send_with_reply_and_block(bus, open.m, 10'000, nullptr));
        if (!r || !dbus_message_get_args(r.m, nullptr, DBUS_TYPE_UNIX_FD, fd, DBUS_TYPE_INVALID))
            return 0;
        return node;
    }

    // ── The pictures ────────────────────────────────────────────────────────
    Pw                 pw;
    pw_thread_loop    *loop    = nullptr;
    pw_context        *context = nullptr;
    pw_core           *core    = nullptr;
    pw_stream         *stream  = nullptr;
    spa_hook           hook{};
    spa_video_info_raw format{};
    std::atomic<bool>  over{false}; // the stream ended by itself

    static void onState(void *self, pw_stream_state, pw_stream_state now, const char *) {
        if (now == PW_STREAM_STATE_ERROR || now == PW_STREAM_STATE_UNCONNECTED)
            static_cast<Impl *>(self)->over = true;
    }
    static void onFormat(void *self, uint32_t id, const spa_pod *param) {
        Impl &d = *static_cast<Impl *>(self);
        if (!param || id != SPA_PARAM_Format || spa_format_video_raw_parse(param, &d.format) < 0)
            return;
        uint8_t         space[512];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(space, sizeof space);
        const spa_pod  *want[2];
        // Memory we can read, whatever way it comes.
        want[0] = static_cast<spa_pod *>(spa_pod_builder_add_object(
            &b,
            SPA_TYPE_OBJECT_ParamBuffers,
            SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_dataType,
            SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemPtr) | (1 << SPA_DATA_MemFd))
        ));
        want[1] = static_cast<spa_pod *>(spa_pod_builder_add_object(
            &b,
            SPA_TYPE_OBJECT_ParamMeta,
            SPA_PARAM_Meta,
            SPA_PARAM_META_type,
            SPA_POD_Id(SPA_META_VideoCrop),
            SPA_PARAM_META_size,
            SPA_POD_Int(sizeof(spa_meta_region))
        ));
        d.pw.pw_stream_update_params(d.stream, want, 2);
    }
    static void onProcess(void *self) {
        Impl      &d    = *static_cast<Impl *>(self);
        pw_buffer *last = nullptr;
        while (pw_buffer *b = d.pw.pw_stream_dequeue_buffer(d.stream)) {
            if (last)
                d.pw.pw_stream_queue_buffer(d.stream, last);
            last = b;
        }
        if (!last)
            return;
        const spa_buffer &b = *last->buffer;
        const spa_data   &p = b.datas[0];
        int               x = 0, y = 0, w = int(d.format.size.width), h = int(d.format.size.height);
        // A window's picture sits in a larger one.
        if (auto *crop = static_cast<spa_meta_region *>(
                spa_buffer_find_meta_data(&b, SPA_META_VideoCrop, sizeof(spa_meta_region))
            );
            crop && spa_meta_region_is_valid(crop)) {
            x = std::max(0, crop->region.position.x);
            y = std::max(0, crop->region.position.y);
            w = std::min(w - x, int(crop->region.size.width));
            h = std::min(h - y, int(crop->region.size.height));
        }
        const int    stride = p.chunk->stride ? p.chunk->stride : int(d.format.size.width) * 4;
        const size_t end    = size_t(p.chunk->offset) + size_t(stride) * size_t(y + std::max(h, 0));
        // Size 0: only the pointer moved.
        if (p.data && p.chunk->size > 0 && !(p.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) && w > 1 &&
            h > 1 && stride >= (x + w) * 4 && end <= p.maxsize && !d.stop) {
            const auto *px       = static_cast<const uint8_t *>(p.data) + p.chunk->offset;
            const bool  redFirst = d.format.format == SPA_VIDEO_FORMAT_RGBx ||
                                   d.format.format == SPA_VIDEO_FORMAT_RGBA;
            d.picture(px + size_t(y) * size_t(stride) + size_t(x) * 4, stride, w, h, redFirst);
        }
        d.pw.pw_stream_queue_buffer(d.stream, last);
    }

    bool play(uint32_t node, int fd) { // fd -1: the user's own PipeWire
        loop = pw.pw_thread_loop_new("msga-screen", nullptr);
        if (!loop)
            return false;
        context = pw.pw_context_new(pw.pw_thread_loop_get_loop(loop), nullptr, 0);
        if (!context || pw.pw_thread_loop_start(loop) < 0)
            return false;
        pw.pw_thread_loop_lock(loop);
        core = fd >= 0 ? pw.pw_context_connect_fd(context, fd, nullptr, 0)
                       : pw.pw_context_connect(context, nullptr, 0);
        if (core)
            stream = pw.pw_stream_new(
                core,
                "msga huddle",
                pw.pw_properties_new(
                    PW_KEY_MEDIA_TYPE,
                    "Video",
                    PW_KEY_MEDIA_CATEGORY,
                    "Capture",
                    PW_KEY_MEDIA_ROLE,
                    "Screen",
                    nullptr
                )
            );
        bool ok = false;
        if (stream) {
            static const pw_stream_events events = [] {
                pw_stream_events e{};
                e.version       = PW_VERSION_STREAM_EVENTS;
                e.state_changed = onState;
                e.param_changed = onFormat;
                e.process       = onProcess;
                return e;
            }();
            pw.pw_stream_add_listener(stream, &hook, &events, this);
            uint8_t         space[1024];
            spa_pod_builder b = SPA_POD_BUILDER_INIT(space, sizeof space);
            spa_rectangle   size{1920, 1080}, least{1, 1}, most{16384, 16384};
            spa_fraction    rate{15, 1}, slow{0, 1}, fast{20, 1};
            const spa_pod  *want[1] = {static_cast<spa_pod *>(spa_pod_builder_add_object(
                &b,
                SPA_TYPE_OBJECT_Format,
                SPA_PARAM_EnumFormat,
                SPA_FORMAT_mediaType,
                SPA_POD_Id(SPA_MEDIA_TYPE_video),
                SPA_FORMAT_mediaSubtype,
                SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                SPA_FORMAT_VIDEO_format,
                SPA_POD_CHOICE_ENUM_Id(
                    5,
                    SPA_VIDEO_FORMAT_BGRx,
                    SPA_VIDEO_FORMAT_BGRx,
                    SPA_VIDEO_FORMAT_BGRA,
                    SPA_VIDEO_FORMAT_RGBx,
                    SPA_VIDEO_FORMAT_RGBA
                ),
                SPA_FORMAT_VIDEO_size,
                SPA_POD_CHOICE_RANGE_Rectangle(&size, &least, &most),
                SPA_FORMAT_VIDEO_framerate,
                SPA_POD_CHOICE_RANGE_Fraction(&rate, &slow, &fast)
            ))};
            ok                      = pw.pw_stream_connect(
                                          stream,
                                          PW_DIRECTION_INPUT,
                                          node,
                                          pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
                                          want,
                                          1
                                      ) >= 0;
        }
        pw.pw_thread_loop_unlock(loop);
        return ok;
    }
    void unplay() {
        if (!loop)
            return;
        pw.pw_thread_loop_lock(loop);
        if (stream) {
            spa_hook_remove(&hook);
            pw.pw_stream_destroy(stream);
        }
        if (core)
            pw.pw_core_disconnect(core);
        pw.pw_thread_loop_unlock(loop);
        pw.pw_thread_loop_stop(loop);
        if (context)
            pw.pw_context_destroy(context);
        pw.pw_thread_loop_destroy(loop);
        loop = nullptr;
    }

    void run() {
        const char *why = "PipeWire is missing";
        if (pw.load()) {
            int         fd   = -1;
            const char *test = std::getenv("MSGA_HUDDLE_SCREEN_NODE");
            if (const char *think = std::getenv("MSGA_HUDDLE_THINK"); test && think)
                ::sleep(uint32_t(std::atoi(think)));
            uint32_t node = test ? uint32_t(std::atoi(test)) : pick(&fd, &why);
            if (node && !stop) {
                why = "the screen could not be opened";
                if (play(node, fd)) {
                    why = "ended";
                    while (!stop && !over && !closed())
                        ;
                }
            }
        }
        unplay();
        if (bus) {
            if (!session.empty()) { // the desktop's "being shared" sign goes
                Message bye(dbus_message_new_method_call(
                    kDest, session.c_str(), "org.freedesktop.portal.Session", "Close"
                ));
                dbus_message_set_no_reply(bye.m, TRUE);
                dbus_connection_send(bus, bye.m, nullptr);
                dbus_connection_flush(bus);
            }
            dbus_connection_close(bus);
            dbus_connection_unref(bus);
            bus = nullptr;
        }
        if (!stop)
            ended(why);
    }
    // Waits a little: whether the desktop ended the session meanwhile.
    bool closed() {
        if (!bus) {
            ::usleep(100'000);
            return false;
        }
        if (!dbus_connection_read_write(bus, 200))
            return true;
        while (DBusMessage *raw = dbus_connection_pop_message(bus)) {
            Message m(raw);
            if (dbus_message_is_signal(raw, "org.freedesktop.portal.Session", "Closed") &&
                dbus_message_has_path(raw, session.c_str()))
                return true;
        }
        return false;
    }
};

Screen::Screen(Picture picture, Ended ended) : _impl(new Impl) {
    _impl->picture = std::move(picture);
    _impl->ended   = std::move(ended);
}

Screen::Place Screen::place() const {
    return _impl->place;
}

Screen::~Screen() {
    _impl->stop = true;
    if (_impl->worker.joinable())
        _impl->worker.join();
}

void Screen::start() {
    _impl->worker = std::thread([d = _impl.get()] { d->run(); });
}

} // namespace huddle
