/*
 * clawt-point-pipewire.c - Point and Chat: one ScreenCast frame
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.  See clawt-point-private.h.
 *
 * The ScreenCast portal hands over a PipeWire node; this takes one
 * frame of it and, from the stream's cursor metadata, where the pointer
 * is.  GStreamer's pipewiresrc would give the frame and drop the
 * metadata, and the pointer's position is the whole point: "a frame
 * plus the exact pointer position, cropped around the pointer".
 *
 * Shared-memory buffers only (MemPtr, MemFd): no DMA-BUF is offered, so
 * the compositor copies the frame for us and nothing here touches a
 * GPU.  Runs a pw_main_loop on the calling (worker) thread until a
 * frame and, if it comes within a few frames, the cursor are in.
 *
 * Built only with libpipewire (PIPEWIRE=1, detected); without it the
 * grab says so and the portal backend leaves the picture out.
 */

#include "clawtilla.h"
#include "point/clawt-point-capture.h"
#include "point/clawt-point-private.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

#ifdef CLAWT_HAVE_PIPEWIRE

#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/props.h>
#include <spa/buffer/meta.h>
#include <spa/pod/builder.h>

/* How many frames to wait for cursor metadata before taking a frame
   without it: a compositor sends the cursor with the first frames or
   when the pointer moves, and a still pointer may never send one. */
#define GRAB_FRAMES_FOR_CURSOR (8)

/* How long to wait for the cursor once a frame is in.  A compositor
   sends frames on damage only, so a still screen sends one and then
   nothing: without this the grab waited for frames that never come,
   the whole timeout (five seconds measured on a headless mutter). */
#define GRAB_CURSOR_SETTLE_MS (500)

/* The cursor bitmap's room in the metadata we ask for.  Only the
   position is read, but a compositor refuses metadata too small for its
   bitmap. */
#define CURSOR_META_SIZE(w, h) \
    (sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) + \
     (gsize)(w) * (gsize)(h) * 4)

typedef struct {
    struct pw_main_loop      *loop;
    struct pw_stream         *stream;
    struct spa_hook           listener;
    struct spa_source        *timer;
    struct spa_source        *settle;
    gboolean                  settle_armed;
    guint                     settle_ms;      /* 0: done at the first usable frame */
    struct spa_video_info_raw format;
    gboolean                  have_format;
    GBytes                   *rgba;
    gint                      width;
    gint                      height;
    guint                     frames;
    gboolean                  has_cursor;
    gint                      cursor_x;
    gint                      cursor_y;
    GError                   *error;
} Grab;

gboolean
clawt_point_pipewire_available(void)
{
    return TRUE;
}

static void
grab_done(Grab *g)
{
    pw_main_loop_quit(g->loop);
}

static void
on_state_changed(void                *data,
                 enum pw_stream_state old,
                 enum pw_stream_state state,
                 const char          *message)
{
    Grab *g = data;

    (void)old;
    if (state == PW_STREAM_STATE_ERROR) {
        if (g->error == NULL)
            g_set_error(&g->error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "the screen stream failed: %s",
                        message != NULL ? message : "no reason given");
        grab_done(g);
    }
}

/* The format is fixed: ask for buffers we can map, with cursor
   metadata. */
static void
on_param_changed(void *data, uint32_t id, const struct spa_pod *param)
{
    Grab *g = data;
    uint8_t buffer[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
    const struct spa_pod *params[2];
    uint32_t media_type = 0;
    uint32_t media_subtype = 0;

    if (param == NULL || id != SPA_PARAM_Format)
        return;
    if (spa_format_parse(param, &media_type, &media_subtype) < 0 ||
        media_type != SPA_MEDIA_TYPE_video ||
        media_subtype != SPA_MEDIA_SUBTYPE_raw)
        return;
    if (spa_format_video_raw_parse(param, &g->format) < 0)
        return;
    g->have_format = TRUE;

    params[0] = spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_dataType,
        SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemPtr) |
                                 (1 << SPA_DATA_MemFd)));
    params[1] = spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor),
        SPA_PARAM_META_size,
        SPA_POD_CHOICE_RANGE_Int((int)CURSOR_META_SIZE(64, 64),
                                 (int)CURSOR_META_SIZE(1, 1),
                                 (int)CURSOR_META_SIZE(512, 512)));
    pw_stream_update_params(g->stream, params, 2);
}

/* One frame, converted to RGBA.  The x formats' padding byte becomes
   an opaque alpha. */
static GBytes *
frame_to_rgba(const Grab *g, const guint8 *src, gint stride)
{
    gint w = (gint)g->format.size.width;
    gint h = (gint)g->format.size.height;
    guint8 *dst = g_malloc((gsize)w * (gsize)h * 4);
    gboolean bgr = g->format.format == SPA_VIDEO_FORMAT_BGRx ||
                   g->format.format == SPA_VIDEO_FORMAT_BGRA;
    gboolean opaque = g->format.format == SPA_VIDEO_FORMAT_BGRx ||
                      g->format.format == SPA_VIDEO_FORMAT_RGBx;
    gint x;
    gint y;

    for (y = 0; y < h; y++) {
        const guint8 *s = src + (gsize)y * (gsize)stride;
        guint8 *d = dst + (gsize)y * (gsize)w * 4;

        for (x = 0; x < w; x++, s += 4, d += 4) {
            d[0] = bgr ? s[2] : s[0];
            d[1] = s[1];
            d[2] = bgr ? s[0] : s[2];
            d[3] = opaque ? 0xff : s[3];
        }
    }
    return g_bytes_new_take(dst, (gsize)w * (gsize)h * 4);
}

static void
on_process(void *data)
{
    Grab *g = data;
    struct pw_buffer *b;

    while ((b = pw_stream_dequeue_buffer(g->stream)) != NULL) {
        struct spa_buffer *buf = b->buffer;
        struct spa_meta_cursor *mc;

        /* The cursor can come in a buffer of its own, with no frame. */
        mc = spa_buffer_find_meta_data(buf, SPA_META_Cursor, sizeof *mc);
        if (mc != NULL && spa_meta_cursor_is_valid(mc)) {
            g->has_cursor = TRUE;
            g->cursor_x = mc->position.x;
            g->cursor_y = mc->position.y;
        }

        if (g->have_format && buf->n_datas > 0 &&
            buf->datas[0].data != NULL && buf->datas[0].chunk != NULL &&
            buf->datas[0].chunk->size > 0) {
            struct spa_data *d = &buf->datas[0];
            gint stride = d->chunk->stride > 0
                ? d->chunk->stride : (gint)g->format.size.width * 4;
            gsize need = (gsize)stride * g->format.size.height;

            if ((gsize)d->chunk->offset + need <= d->maxsize) {
                g_clear_pointer(&g->rgba, g_bytes_unref);
                g->rgba = frame_to_rgba(
                    g, (const guint8 *)d->data + d->chunk->offset, stride);
                g->width = (gint)g->format.size.width;
                g->height = (gint)g->format.size.height;
                g->frames++;
            }
        }
        pw_stream_queue_buffer(g->stream, b);
    }

    /* With a settle window the newest frame inside it wins, so only the
       timer ends the grab; without one the first frame that has its
       cursor (or has waited long enough for one) does. */
    if (g->rgba != NULL && g->settle_ms == 0 &&
        (g->has_cursor || g->frames >= GRAB_FRAMES_FOR_CURSOR)) {
        grab_done(g);
    } else if (g->rgba != NULL && !g->settle_armed) {
        guint ms = g->settle_ms > 0 ? g->settle_ms : GRAB_CURSOR_SETTLE_MS;
        struct timespec settle = { ms / 1000, (long)(ms % 1000) * 1000000L };

        g->settle_armed = TRUE;
        pw_loop_update_timer(pw_main_loop_get_loop(g->loop), g->settle,
                             &settle, NULL, false);
    }
}

static void
on_settle(void *data, uint64_t expirations)
{
    Grab *g = data;

    (void)expirations;
    grab_done(g);
}

static void
on_timeout(void *data, uint64_t expirations)
{
    Grab *g = data;

    (void)expirations;
    /* A frame without the cursor is still a frame; no frame at all is
       the failure. */
    if (g->rgba == NULL && g->error == NULL)
        g_set_error_literal(&g->error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
                            "the screen stream sent no frame in time");
    grab_done(g);
}

/*
 * The node's object.serial, which is what target.object means.
 *
 * A node id written into target.object is read as a serial, matches
 * nothing, and the session manager then links the default video source
 * instead -- on a desktop with a webcam, the camera.  The portal's
 * remote shows only the granted screen node, which hid it; a direct
 * connection (the integration test against GNOME Shell 51) linked the
 * camera and failed negotiating its formats.  So: look the serial up,
 * and refuse a fallback as well (below).
 */
typedef struct {
    struct pw_main_loop *loop;
    guint32              node;
    gchar               *serial;
    gint                 seq;
    gboolean             failed;
} SerialLookup;

static void
on_registry_global(void                  *data,
                   uint32_t               id,
                   uint32_t               permissions,
                   const char            *type,
                   uint32_t               version,
                   const struct spa_dict *props)
{
    SerialLookup *s = data;
    const char *serial;

    (void)permissions; (void)version;
    if (id != s->node || props == NULL ||
        g_strcmp0(type, PW_TYPE_INTERFACE_Node) != 0)
        return;
    serial = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL);
    if (serial != NULL) {
        g_free(s->serial);
        s->serial = g_strdup(serial);
    }
}

static const struct pw_registry_events serial_registry_events = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = on_registry_global,
};

static void
on_serial_done(void *data, uint32_t id, int seq)
{
    SerialLookup *s = data;

    if (id == PW_ID_CORE && seq == s->seq)
        pw_main_loop_quit(s->loop);
}

static void
on_serial_error(void *data, uint32_t id, int seq, int res,
                const char *message)
{
    SerialLookup *s = data;

    (void)id; (void)seq; (void)res; (void)message;
    s->failed = TRUE;
    pw_main_loop_quit(s->loop);
}

static const struct pw_core_events serial_core_events = {
    PW_VERSION_CORE_EVENTS,
    .done = on_serial_done,
    .error = on_serial_error,
};

/* One registry round trip: every global is announced before the sync's
   done, so the node is either seen by then or not visible to us. */
static gchar *
node_serial(struct pw_main_loop *loop, struct pw_core *core, guint32 node)
{
    SerialLookup s;
    struct pw_registry *registry;
    struct spa_hook registry_listener;
    struct spa_hook core_listener;

    memset(&s, 0, sizeof s);
    s.loop = loop;
    s.node = node;
    registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    if (registry == NULL)
        return NULL;
    spa_zero(registry_listener);
    spa_zero(core_listener);
    pw_registry_add_listener(registry, &registry_listener,
                             &serial_registry_events, &s);
    pw_core_add_listener(core, &core_listener, &serial_core_events, &s);
    s.seq = pw_core_sync(core, PW_ID_CORE, 0);
    pw_main_loop_run(loop);
    spa_hook_remove(&core_listener);
    spa_hook_remove(&registry_listener);
    pw_proxy_destroy((struct pw_proxy *)registry);
    if (s.failed)
        g_clear_pointer(&s.serial, g_free);
    return s.serial;
}

static const struct pw_stream_events grab_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_state_changed,
    .param_changed = on_param_changed,
    .process = on_process,
};

gboolean
clawt_point_pipewire_grab(gint          fd,
                          guint32       node,
                          guint         settle_ms,
                          GBytes      **out_rgba,
                          gint         *out_width,
                          gint         *out_height,
                          gboolean     *out_has_cursor,
                          gint         *out_cursor_x,
                          gint         *out_cursor_y,
                          GError      **error)
{
    Grab g;
    struct pw_context *context = NULL;
    struct pw_core *core = NULL;
    uint8_t buffer[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
    const struct spa_pod *params[1];
    struct timespec timeout = { CLAWT_POINT_CAPTURE_TIMEOUT_MS / 1000, 0 };
    g_autofree gchar *target = NULL;
    gboolean ok = FALSE;

    memset(&g, 0, sizeof g);
    *out_rgba = NULL;
    g.settle_ms = MIN(settle_ms, 2000u);
    pw_init(NULL, NULL);

    g.loop = pw_main_loop_new(NULL);
    if (g.loop == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "could not start a PipeWire loop");
        if (fd >= 0)
            close(fd);
        goto out;
    }
    context = pw_context_new(pw_main_loop_get_loop(g.loop), NULL, 0);
    if (context == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "could not make a PipeWire context");
        if (fd >= 0)
            close(fd);
        goto out;
    }
    /* The portal's remote is taken by the core, closed with it. */
    core = fd >= 0 ? pw_context_connect_fd(context, fd, NULL, 0)
                   : pw_context_connect(context, NULL, 0);
    if (core == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
                    "could not reach PipeWire: %s", g_strerror(errno));
        goto out;
    }

    target = node_serial(g.loop, core, node);
    if (target == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "the screen stream (node %u) is not visible to this "
                    "PipeWire connection", node);
        goto out;
    }
    /* That node and no other: never the session manager's idea of a
       default video source when it cannot be linked. */
    g.stream = pw_stream_new(core, "clawtilla-point",
        pw_properties_new(PW_KEY_MEDIA_TYPE, "Video",
                          PW_KEY_MEDIA_CATEGORY, "Capture",
                          PW_KEY_MEDIA_ROLE, "Screen",
                          PW_KEY_TARGET_OBJECT, target,
                          PW_KEY_NODE_DONT_RECONNECT, "true",
                          "node.dont-fallback", "true",
                          NULL));
    if (g.stream == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "could not make a PipeWire stream");
        goto out;
    }
    pw_stream_add_listener(g.stream, &g.listener, &grab_events, &g);

    params[0] = spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format,
        SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx,
                               SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA,
                               SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
        SPA_FORMAT_VIDEO_size,
        SPA_POD_CHOICE_RANGE_Rectangle(&SPA_RECTANGLE(1920, 1080),
                                       &SPA_RECTANGLE(1, 1),
                                       &SPA_RECTANGLE(16384, 16384)),
        SPA_FORMAT_VIDEO_framerate,
        SPA_POD_CHOICE_RANGE_Fraction(&SPA_FRACTION(30, 1),
                                      &SPA_FRACTION(0, 1),
                                      &SPA_FRACTION(1000, 1)));

    if (pw_stream_connect(g.stream, PW_DIRECTION_INPUT, PW_ID_ANY,
                          PW_STREAM_FLAG_AUTOCONNECT |
                          PW_STREAM_FLAG_MAP_BUFFERS,
                          params, 1) < 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not connect to the screen stream (node %u)",
                    node);
        goto out;
    }

    g.timer = pw_loop_add_timer(pw_main_loop_get_loop(g.loop), on_timeout,
                                &g);
    pw_loop_update_timer(pw_main_loop_get_loop(g.loop), g.timer, &timeout,
                         NULL, false);
    g.settle = pw_loop_add_timer(pw_main_loop_get_loop(g.loop), on_settle,
                                 &g);
    pw_main_loop_run(g.loop);

    if (g.rgba == NULL) {
        if (g.error != NULL)
            g_propagate_error(error, g_steal_pointer(&g.error));
        else
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                                "the screen stream ended without a frame");
        goto out;
    }
    *out_rgba = g_steal_pointer(&g.rgba);
    *out_width = g.width;
    *out_height = g.height;
    *out_has_cursor = g.has_cursor;
    *out_cursor_x = g.cursor_x;
    *out_cursor_y = g.cursor_y;
    ok = TRUE;

out:
    g_clear_error(&g.error);
    g_clear_pointer(&g.rgba, g_bytes_unref);
    if (g.stream != NULL)
        pw_stream_destroy(g.stream);
    if (core != NULL)
        pw_core_disconnect(core);
    if (context != NULL)
        pw_context_destroy(context);
    if (g.loop != NULL)
        pw_main_loop_destroy(g.loop);
    pw_deinit();
    return ok;
}

#else /* !CLAWT_HAVE_PIPEWIRE */

gboolean
clawt_point_pipewire_available(void)
{
    return FALSE;
}

gboolean
clawt_point_pipewire_grab(gint          fd,
                          guint32       node,
                          guint         settle_ms,
                          GBytes      **out_rgba,
                          gint         *out_width,
                          gint         *out_height,
                          gboolean     *out_has_cursor,
                          gint         *out_cursor_x,
                          gint         *out_cursor_y,
                          GError      **error)
{
    (void)node; (void)settle_ms; (void)out_width; (void)out_height; (void)out_has_cursor;
    (void)out_cursor_x; (void)out_cursor_y;
    if (fd >= 0)
        close(fd);
    *out_rgba = NULL;
    g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                        "this build has no libpipewire (PIPEWIRE=0), so "
                        "the screen cannot be read through the portal");
    return FALSE;
}

#endif /* CLAWT_HAVE_PIPEWIRE */
