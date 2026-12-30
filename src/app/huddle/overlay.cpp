#include "app/huddle/overlay.h"

#include "app/huddle/strokes.h"
#include "base/time.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(PLAT_HAS_X11) && defined(__linux__)
#include <poll.h>
#include <unistd.h>
#include <xcb/randr.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>
#endif

namespace huddle {

namespace {
constexpr const char *kWords[] = {"", "new", "edit", "end", "hue", "pos"};
}

std::string overlayLine(std::string_view who, const Draw &d) {
    std::string o = kWords[int(d.kind)];
    o += ' ';
    o += who;
    char      b[24];
    const int n = d.kind == Draw::Kind::New || d.kind == Draw::Kind::Edit ? 8
                  : d.kind == Draw::Kind::Position                        ? 2
                                                                          : 0;
    for (int i = 0; i < n; ++i) {
        std::snprintf(b, sizeof b, " %.5f", double(d.at[i]));
        o += b;
    }
    if (d.kind == Draw::Kind::Hue)
        o += ' ' + std::to_string(d.hue);
    return o;
}

bool parseOverlayLine(std::string_view line, std::string &who, Draw &d) {
    const std::string s(line);
    char              word[8] = {}, name[160] = {};
    int               at = 0;
    if (std::sscanf(s.c_str(), "%7s %159s%n", word, name, &at) != 2)
        return false;
    d   = {};
    who = name;
    for (int k = 1; k <= 5; ++k)
        if (!std::strcmp(word, kWords[k]))
            d.kind = Draw::Kind(k);
    const char *p = s.c_str() + at;
    const int   n = d.kind == Draw::Kind::New || d.kind == Draw::Kind::Edit ? 8
                    : d.kind == Draw::Kind::Position                        ? 2
                                                                            : 0;
    for (int i = 0; i < n; ++i) {
        char *end = nullptr;
        d.at[i]   = std::strtof(p, &end);
        if (end == p || !std::isfinite(d.at[i]))
            return false;
        p = end;
    }
    if (d.kind == Draw::Kind::Hue)
        d.hue = ((std::atoi(p) % 360) + 360) % 360;
    return d.kind != Draw::Kind::None;
}

#if defined(PLAT_HAS_X11) && defined(__linux__)

namespace {

struct Overlay {
    xcb_connection_t *c   = nullptr;
    xcb_window_t      win = 0;
    xcb_gcontext_t    gc  = 0;
    int               x = 0, y = 0, w = 0, h = 0;
    bool              shown = false;
    gfx::RectF        last{}; // what holds ink on the screen
    Strokes           strokes;

    // The desktop speaks of a monitor in its own units; X may count in
    // others (a scaled one): the output whose place and size are the same
    // but for one factor.
    void place(xcb_window_t root) {
        auto *res = xcb_randr_get_screen_resources_current_reply(
            c, xcb_randr_get_screen_resources_current(c, root), nullptr
        );
        if (!res)
            return;
        const auto *crtcs = xcb_randr_get_screen_resources_current_crtcs(res);
        double      best  = 0.02;
        int         bx = x, by = y, bw = w, bh = h;
        for (int i = 0; i < res->num_crtcs; ++i) {
            auto *o = xcb_randr_get_crtc_info_reply(
                c, xcb_randr_get_crtc_info(c, crtcs[i], res->config_timestamp), nullptr
            );
            if (o && o->width && o->height) {
                const double k   = double(o->width) / w;
                const double off = std::fabs(o->height - h * k) / o->height +
                                   std::fabs(o->x - x * k) / o->width +
                                   std::fabs(o->y - y * k) / o->height + std::fabs(k - 1) / 1000;
                if (off < best) {
                    best = off;
                    bx = o->x, by = o->y, bw = o->width, bh = o->height;
                }
            }
            std::free(o);
        }
        std::free(res);
        x = bx, y = by, w = bw, h = bh;
    }
    bool open() {
        c = xcb_connect(nullptr, nullptr);
        if (xcb_connection_has_error(c))
            return false;
        xcb_screen_t  *s      = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
        xcb_visualid_t visual = 0;
        for (auto d = xcb_screen_allowed_depths_iterator(s); d.rem; xcb_depth_next(&d))
            for (auto v = xcb_depth_visuals_iterator(d.data); d.data->depth == 32 && v.rem;
                 xcb_visualtype_next(&v))
                if (v.data->_class == XCB_VISUAL_CLASS_TRUE_COLOR && v.data->red_mask == 0xff0000)
                    visual = v.data->visual_id;
        // Without the fixes there'd be no letting clicks through.
        auto *fix = xcb_xfixes_query_version_reply(c, xcb_xfixes_query_version(c, 5, 0), nullptr);
        const bool ok = visual && fix && fix->major_version >= 2;
        std::free(fix);
        if (!ok)
            return false;
        place(s->root);
        const xcb_colormap_t map = xcb_generate_id(c);
        xcb_create_colormap(c, XCB_COLORMAP_ALLOC_NONE, map, s->root, visual);
        win                   = xcb_generate_id(c);
        const uint32_t with[] = {0, 0, 1, map}; // no background, no border, unmanaged
        xcb_create_window(
            c,
            32,
            win,
            s->root,
            int16_t(x),
            int16_t(y),
            uint16_t(w),
            uint16_t(h),
            0,
            XCB_WINDOW_CLASS_INPUT_OUTPUT,
            visual,
            XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_COLORMAP,
            with
        );
        static constexpr char kName[] = "msga huddle drawing";
        xcb_change_property(
            c,
            XCB_PROP_MODE_REPLACE,
            win,
            XCB_ATOM_WM_NAME,
            XCB_ATOM_STRING,
            8,
            sizeof kName - 1,
            kName
        );
        const xcb_xfixes_region_t none = xcb_generate_id(c);
        xcb_xfixes_create_region(c, none, 0, nullptr);
        xcb_xfixes_set_window_shape_region(c, win, 2 /* input */, 0, 0, none);
        xcb_xfixes_destroy_region(c, none);
        gc = xcb_generate_id(c);
        xcb_create_gc(c, gc, win, 0, nullptr);
        xcb_flush(c);
        return !xcb_connection_has_error(c);
    }
    void put(const gfx::Bitmap &b, int bx, int by) {
        const size_t most = size_t(xcb_get_maximum_request_length(c)) * 4 - 64;
        const int    row = b.width() * 4, rows = std::max(1, int(most / size_t(row)));
        for (int at = 0; at < b.height(); at += rows) {
            const int n = std::min(rows, b.height() - at);
            xcb_put_image(
                c,
                XCB_IMAGE_FORMAT_Z_PIXMAP,
                win,
                gc,
                uint16_t(b.width()),
                uint16_t(n),
                int16_t(bx),
                int16_t(by + at),
                0,
                32,
                uint32_t(row * n),
                reinterpret_cast<const uint8_t *>(b.pixels() + size_t(at) * size_t(b.width()))
            );
        }
    }
    // False: nothing left, asleep until the next line.
    bool frame() {
        const int64_t now  = base::monotonicMs();
        const bool    more = strokes.tick(now);
        if (!more) {
            if (shown)
                xcb_unmap_window(c, win); // forgets its content too
            shown = false;
            last  = {};
            xcb_flush(c);
            return false;
        }
        if (!shown)
            xcb_map_window(c, win);
        shown                = true;
        const gfx::RectF all = {0, 0, float(w), float(h)};
        const gfx::RectF ink = strokes.bounds(all);
        // This frame's ink and what the last one left.
        float            x0 = ink.x, y0 = ink.y, x1 = ink.x + ink.w, y1 = ink.y + ink.h;
        if (last.w > 0)
            x0 = std::min(x0, last.x), y0 = std::min(y0, last.y),
            x1 = std::max(x1, last.x + last.w), y1 = std::max(y1, last.y + last.h);
        const int bx = std::clamp(int(std::floor(x0)), 0, w),
                  by = std::clamp(int(std::floor(y0)), 0, h);
        const int bw = std::clamp(int(std::ceil(x1)), 0, w) - bx,
                  bh = std::clamp(int(std::ceil(y1)), 0, h) - by;
        last         = ink;
        if (bw > 0 && bh > 0) {
            gfx::Bitmap  b(bw, bh);
            gfx::Painter p(b.view(), 1);
            p.translate(float(-bx), float(-by));
            strokes.paint(p, all, now);
            put(b, bx, by);
        }
        xcb_flush(c);
        return true;
    }
};

} // namespace

int runOverlay(int argc, char **argv) {
    if (argc != 6)
        return 2;
    Overlay o;
    o.x = std::atoi(argv[2]), o.y = std::atoi(argv[3]);
    o.w = std::atoi(argv[4]), o.h = std::atoi(argv[5]);
    if (o.w <= 0 || o.h <= 0 || o.w > 16384 || o.h > 16384 || !o.open())
        return 1;
    std::printf("overlay-on\n");
    std::fflush(stdout);
    std::string in;
    bool        busy = false;
    for (;;) {
        pollfd p[2] = {{0, POLLIN, 0}, {xcb_get_file_descriptor(o.c), POLLIN, 0}};
        ::poll(p, 2, busy ? 33 : -1);
        while (xcb_generic_event_t *e = xcb_poll_for_event(o.c))
            std::free(e);
        if (xcb_connection_has_error(o.c))
            return 1;
        if (p[0].revents) {
            char          b[4096];
            const ssize_t n = ::read(0, b, sizeof b);
            if (n <= 0)
                break;
            in.append(b, size_t(n));
            size_t from = 0;
            for (size_t nl; (nl = in.find('\n', from)) != std::string::npos; from = nl + 1) {
                std::string who;
                Draw        d;
                if (parseOverlayLine(std::string_view(in).substr(from, nl - from), who, d))
                    o.strokes.apply(who, d, base::monotonicMs());
            }
            in.erase(0, from);
            if (busy && ::poll(p, 1, 0) > 0)
                continue; // a burst: one picture for all of it
        }
        busy = o.frame();
    }
    xcb_disconnect(o.c);
    return 0;
}

#else

int runOverlay(int, char **) {
    return 1;
}

#endif

} // namespace huddle
