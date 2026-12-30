/* A screen for check_screen_share.py: a PipeWire node that gives out pictures
 * the way a desktop does (it drives, the memory is shared, BGRx). Prints
 * "NODE id". White top half, black bottom half, 2560x1440, with a line that
 * moves. A window's crop when an argument is given: only 800x600 of it counts,
 * from (100, 700) on; "busy": all small print instead.
 *   cc fake_screen.c $(pkg-config --cflags --libs libpipewire-0.3) */
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <stdio.h>
#include <string.h>

#define W 2560
#define H 1440
static struct pw_main_loop *loop;
static struct pw_stream    *stream;
static int                  tick, crop, busy;

static void state(void *d, enum pw_stream_state o, enum pw_stream_state now, const char *e) {
    (void)d, (void)o, (void)e;
    if (now == PW_STREAM_STATE_PAUSED && !tick) {
        printf("NODE %u\n", pw_stream_get_node_id(stream));
        fflush(stdout);
    }
}
static void param(void *d, uint32_t id, const struct spa_pod *p) {
    (void)d;
    if (!p || id != SPA_PARAM_Format)
        return;
    uint8_t                mem[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(mem, sizeof mem);
    const struct spa_pod  *w[2];
    w[0] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8), SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
        SPA_PARAM_BUFFERS_size, SPA_POD_Int(W * H * 4), SPA_PARAM_BUFFERS_stride, SPA_POD_Int(W * 4),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_MemFd));
    w[1] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
        SPA_POD_Id(SPA_META_VideoCrop), SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_region)));
    pw_stream_update_params(stream, w, 2);
}
static void process(void *d) {
    (void)d;
    struct pw_buffer *b = pw_stream_dequeue_buffer(stream);
    if (!b)
        return;
    struct spa_data *s = &b->buffer->datas[0];
    if (s->data && busy) { /* like small text: every picture costs the encoder */
        static uint32_t page[W * H];
        if (!page[0])
            for (int i = 0; i < W * H; ++i)
                page[i] = (((unsigned)(i % W / 3) * 2654435761u ^ (unsigned)(i / W / 4) * 40503u) >> 13 & 3) ? 0xFFFFFFFFu : 0xFF202020u;
        memcpy(s->data, page, sizeof page);
        memset((char *)s->data + (size_t)(tick * 8 % H) * W * 4, 128, W * 4);
    } else if (s->data) {
        memset(s->data, 255, W * H / 2 * 4);
        memset((char *)s->data + W * H / 2 * 4, 0, W * H / 2 * 4);
        memset((char *)s->data + (size_t)(tick * 8 % H) * W * 4, 128, W * 4);
    }
    if (s->data) {
        s->chunk->offset = 0;
        s->chunk->stride = W * 4;
        s->chunk->size   = W * H * 4;
        s->chunk->flags  = 0;
    }
    struct spa_meta_region *r = spa_buffer_find_meta_data(b->buffer, SPA_META_VideoCrop, sizeof *r);
    if (r)
        r->region = crop ? SPA_REGION(100, 700, 800, 600) : SPA_REGION(0, 0, W, H);
    pw_stream_queue_buffer(stream, b);
}
static void beat(void *d, uint64_t n) {
    (void)d, (void)n;
    ++tick;
    if (pw_stream_is_driving(stream))
        pw_stream_trigger_process(stream);
}
int main(int argc, char **argv) {
    static const struct pw_stream_events ev = {
        PW_VERSION_STREAM_EVENTS, .state_changed = state, .param_changed = param, .process = process};
    pw_init(&argc, &argv);
    busy   = argc > 1 && !strcmp(argv[1], "busy");
    crop   = argc > 1 && !busy;
    loop   = pw_main_loop_new(NULL);
    stream = pw_stream_new_simple(pw_main_loop_get_loop(loop), "fake-screen",
        pw_properties_new(PW_KEY_MEDIA_CLASS, "Video/Source", PW_KEY_NODE_NAME, "fake-screen", NULL), &ev, NULL);
    uint8_t                mem[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(mem, sizeof mem);
    const struct spa_pod  *f[1];
    f[0] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
        SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_BGRx), SPA_FORMAT_VIDEO_size,
        SPA_POD_Rectangle(&SPA_RECTANGLE(W, H)), SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&SPA_FRACTION(0, 1)),
        SPA_FORMAT_VIDEO_maxFramerate,
        SPA_POD_CHOICE_RANGE_Fraction(&SPA_FRACTION(60, 1), &SPA_FRACTION(1, 1), &SPA_FRACTION(60, 1)));
    pw_stream_connect(stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
        PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_MAP_BUFFERS, f, 1);
    struct spa_source *t = pw_loop_add_timer(pw_main_loop_get_loop(loop), beat, NULL);
    struct timespec    every = {0, 16 * SPA_NSEC_PER_MSEC};
    pw_loop_update_timer(pw_main_loop_get_loop(loop), t, &every, &every, false);
    pw_main_loop_run(loop);
    return 0;
}
