/*
 * clawt-point-capture.c - Point and Chat: the driver and the picture
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.  See clawt-point-capture.h.
 *
 * The driver runs a backend's two halves on a worker thread with the
 * privacy gate between them; the picture helpers crop and encode on
 * that same thread through GStreamer, which libclawt already links (no
 * image library of its own: the daemon links this too).
 */

#include "clawtilla.h"
#include "point/clawt-point-capture.h"

#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsink.h>
#include <gio/gunixsocketaddress.h>
#include <string.h>

/* ── The picture ─────────────────────────────────────────────────────── */

void
clawt_point_crop_rect(gint  image_width,
                      gint  image_height,
                      gint  center_x,
                      gint  center_y,
                      gint  want_width,
                      gint  want_height,
                      gint *out_x,
                      gint *out_y,
                      gint *out_width,
                      gint *out_height)
{
    gint w = CLAMP(want_width, 1, MAX(image_width, 1));
    gint h = CLAMP(want_height, 1, MAX(image_height, 1));
    gint x = center_x - w / 2;
    gint y = center_y - h / 2;

    /* Moved to lie inside, never shrunk: a point near an edge keeps a
       full-sized crop, and no crop reaches past the picture. */
    x = CLAMP(x, 0, MAX(image_width - w, 0));
    y = CLAMP(y, 0, MAX(image_height - h, 0));
    *out_x = x;
    *out_y = y;
    *out_width = w;
    *out_height = h;
}

void
clawt_point_mark_pointer(ClawtPointContext *context,
                         gint               width,
                         gint               height,
                         gdouble            x,
                         gdouble            y)
{
    g_autoptr(ClawtPointMarkup) markup = NULL;

    g_return_if_fail(context != NULL);

    if (!(x >= 0.0 && y >= 0.0 && x <= (gdouble)width &&
          y <= (gdouble)height))
        return;
    markup = clawt_point_markup_new();
    clawt_point_markup_add(markup, CLAWT_POINT_MARK_POINTER,
                           clawt_point_markup_color_nth(0, NULL), x, y);
    clawt_point_context_set_markup(context, markup);
}

GBytes *
clawt_point_image_crop(GBytes *rgba,
                       gint    width,
                       gint    height,
                       gint    x,
                       gint    y,
                       gint    crop_width,
                       gint    crop_height)
{
    gsize size = 0;
    const guint8 *src = g_bytes_get_data(rgba, &size);
    guint8 *dst;
    gint row;

    g_return_val_if_fail(x >= 0 && y >= 0 && crop_width > 0 &&
                         crop_height > 0 && x + crop_width <= width &&
                         y + crop_height <= height &&
                         size >= (gsize)width * (gsize)height * 4, NULL);

    dst = g_malloc((gsize)crop_width * (gsize)crop_height * 4);
    for (row = 0; row < crop_height; row++)
        memcpy(dst + (gsize)row * (gsize)crop_width * 4,
               src + ((gsize)(y + row) * (gsize)width + (gsize)x) * 4,
               (gsize)crop_width * 4);
    return g_bytes_new_take(dst, (gsize)crop_width * (gsize)crop_height * 4);
}

static gboolean
point_gst_init(GError **error)
{
    static gsize once = 0;
    static gboolean ok = FALSE;
    static gchar *message = NULL;

    if (g_once_init_enter(&once)) {
        GError *e = NULL;

        ok = gst_init_check(NULL, NULL, &e);
        if (!ok) {
            message = g_strdup(e != NULL ? e->message : "unknown error");
            g_clear_error(&e);
        }
        g_once_init_leave(&once, 1);
    }
    if (!ok)
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "GStreamer could not start: %s", message);
    return ok;
}

/*
 * Runs a one-buffer appsrc → ... → appsink pipeline on this thread and
 * returns the one sample out.  @description names the source `src` and
 * the sink `sink`.  The bus is read for an error as well as the sink for
 * a sample, so a missing element or a bad picture is reported in
 * GStreamer's words rather than as a timeout.
 */
static GstSample *
run_one_buffer(const gchar *description, GBytes *input, GError **error)
{
    g_autoptr(GstElement) pipeline = NULL;
    g_autoptr(GstElement) src = NULL;
    g_autoptr(GstElement) sink = NULL;
    g_autoptr(GstBus) bus = NULL;
    GError *parse_error = NULL;
    GstSample *sample = NULL;
    GstBuffer *buffer;
    gsize size = 0;
    gconstpointer data;

    if (!point_gst_init(error))
        return NULL;

    pipeline = gst_parse_launch(description, &parse_error);
    if (pipeline == NULL || parse_error != NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "could not build the picture pipeline (is "
                    "gstreamer1-plugins-good installed?): %s",
                    parse_error != NULL ? parse_error->message : "unknown");
        g_clear_error(&parse_error);
        return NULL;
    }
    src = gst_bin_get_by_name(GST_BIN(pipeline), "src");
    sink = gst_bin_get_by_name(GST_BIN(pipeline), "sink");
    bus = gst_element_get_bus(pipeline);

    data = g_bytes_get_data(input, &size);
    buffer = gst_buffer_new_memdup(data, size);

    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) ==
        GST_STATE_CHANGE_FAILURE) {
        gst_buffer_unref(buffer);
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "the picture pipeline would not start");
        gst_element_set_state(pipeline, GST_STATE_NULL);
        return NULL;
    }
    gst_app_src_push_buffer(GST_APP_SRC(src), buffer);
    gst_app_src_end_of_stream(GST_APP_SRC(src));

    sample = gst_app_sink_try_pull_sample(
        GST_APP_SINK(sink), (GstClockTime)CLAWT_POINT_CAPTURE_TIMEOUT_MS *
                            GST_MSECOND);
    if (sample == NULL) {
        g_autoptr(GstMessage) msg = gst_bus_pop_filtered(bus,
                                                         GST_MESSAGE_ERROR);

        if (msg != NULL) {
            g_autoptr(GError) gst_error = NULL;

            gst_message_parse_error(msg, &gst_error, NULL);
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "the picture could not be converted: %s",
                        gst_error != NULL ? gst_error->message : "unknown");
        } else {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
                                "the picture was not converted in time");
        }
    }
    gst_element_set_state(pipeline, GST_STATE_NULL);
    return sample;
}

/* The sample's one buffer as bytes. */
static GBytes *
sample_bytes(GstSample *sample)
{
    GstBuffer *buffer = gst_sample_get_buffer(sample);
    GstMapInfo map;
    GBytes *out;

    if (buffer == NULL || !gst_buffer_map(buffer, &map, GST_MAP_READ))
        return NULL;
    out = g_bytes_new(map.data, map.size);
    gst_buffer_unmap(buffer, &map);
    return out;
}

GBytes *
clawt_point_image_encode_png(GBytes   *rgba,
                             gint      width,
                             gint      height,
                             GError  **error)
{
    g_autofree gchar *description = NULL;
    g_autoptr(GstSample) sample = NULL;
    GBytes *png;

    g_return_val_if_fail(rgba != NULL && width > 0 && height > 0, NULL);

    if (g_bytes_get_size(rgba) != (gsize)width * (gsize)height * 4) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "%dx%d RGBA needs %" G_GSIZE_FORMAT " bytes, not %"
                    G_GSIZE_FORMAT, width, height,
                    (gsize)width * (gsize)height * 4, g_bytes_get_size(rgba));
        return NULL;
    }
    description = g_strdup_printf(
        "appsrc name=src caps=video/x-raw,format=RGBA,width=%d,height=%d,"
        "framerate=0/1 ! videoconvert ! pngenc snapshot=true "
        "! appsink name=sink sync=false", width, height);
    sample = run_one_buffer(description, rgba, error);
    if (sample == NULL)
        return NULL;
    png = sample_bytes(sample);
    if (png == NULL)
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "the encoder gave no picture");
    return png;
}

GBytes *
clawt_point_image_encode_png_fit(GBytes   *rgba,
                                 gint      width,
                                 gint      height,
                                 gint      longest,
                                 gint     *out_width,
                                 gint     *out_height,
                                 GError  **error)
{
    g_autofree gchar *description = NULL;
    g_autoptr(GstSample) sample = NULL;
    gint fit_w = width;
    gint fit_h = height;
    GBytes *png;

    g_return_val_if_fail(rgba != NULL && width > 0 && height > 0, NULL);
    g_return_val_if_fail(longest > 0, NULL);

    /*
     * A whole 4K monitor is tens of megabytes of base64 -- past the IPC
     * frame cap, and more than a model can use.  Scaled so the longer
     * side is @longest, the shorter in proportion, and never up.
     */
    if (width > longest || height > longest) {
        if (width >= height) {
            fit_w = longest;
            fit_h = MAX(1, (gint)((gint64)height * longest / width));
        } else {
            fit_h = longest;
            fit_w = MAX(1, (gint)((gint64)width * longest / height));
        }
    }

    if (fit_w == width && fit_h == height) {
        if (out_width != NULL)
            *out_width = width;
        if (out_height != NULL)
            *out_height = height;
        return clawt_point_image_encode_png(rgba, width, height, error);
    }

    if (g_bytes_get_size(rgba) != (gsize)width * (gsize)height * 4) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "%dx%d RGBA needs %" G_GSIZE_FORMAT " bytes",
                    width, height, (gsize)width * (gsize)height * 4);
        return NULL;
    }
    description = g_strdup_printf(
        "appsrc name=src caps=video/x-raw,format=RGBA,width=%d,height=%d,"
        "framerate=0/1 ! videoconvert ! videoscale "
        "! video/x-raw,width=%d,height=%d ! pngenc snapshot=true "
        "! appsink name=sink sync=false", width, height, fit_w, fit_h);
    sample = run_one_buffer(description, rgba, error);
    if (sample == NULL)
        return NULL;
    png = sample_bytes(sample);
    if (png == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "the encoder gave no picture");
        return NULL;
    }
    if (out_width != NULL)
        *out_width = fit_w;
    if (out_height != NULL)
        *out_height = fit_h;
    return png;
}

GBytes *
clawt_point_image_decode_png(GBytes   *png,
                             gint     *out_width,
                             gint     *out_height,
                             GError  **error)
{
    g_autoptr(GstSample) sample = NULL;
    GstCaps *caps;
    GstStructure *s;
    gint width = 0;
    gint height = 0;
    GBytes *rgba;

    g_return_val_if_fail(png != NULL, NULL);

    *out_width = 0;
    *out_height = 0;
    sample = run_one_buffer(
        "appsrc name=src caps=image/png ! pngdec ! videoconvert "
        "! video/x-raw,format=RGBA ! appsink name=sink sync=false",
        png, error);
    if (sample == NULL)
        return NULL;
    caps = gst_sample_get_caps(sample);
    s = caps != NULL ? gst_caps_get_structure(caps, 0) : NULL;
    if (s == NULL || !gst_structure_get_int(s, "width", &width) ||
        !gst_structure_get_int(s, "height", &height) ||
        width <= 0 || height <= 0) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "the decoded picture has no size");
        return NULL;
    }
    rgba = sample_bytes(sample);
    /* RGBA rows are a multiple of four bytes already, so GStreamer adds
       no padding; anything else is a layout this code does not read. */
    if (rgba == NULL ||
        g_bytes_get_size(rgba) != (gsize)width * (gsize)height * 4) {
        g_clear_pointer(&rgba, g_bytes_unref);
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "the decoded picture is not tightly packed RGBA");
        return NULL;
    }
    *out_width = width;
    *out_height = height;
    return rgba;
}

/* ── Which backend ───────────────────────────────────────────────────── */

gchar *
clawt_point_gowl_socket_path(void)
{
    const gchar *named = g_getenv("GOWL_SOCKET");

    if (named != NULL && *named != '\0')
        return g_strdup(named);
    return g_build_filename(g_get_user_runtime_dir(), "gowl.sock", NULL);
}

/* Whether something answers on gowl's socket: a connect, one line out,
   one line back, within a short timeout. */
static gboolean
gowl_answers(void)
{
    g_autofree gchar *path = clawt_point_gowl_socket_path();
    g_autoptr(GSocketClient) client = NULL;
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(GSocketConnection) connection = NULL;
    static const gchar request[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"gowl.version\"}\n";
    gchar reply[256];
    gssize n;

    if (!g_file_test(path, G_FILE_TEST_EXISTS))
        return FALSE;
    client = g_socket_client_new();
    g_socket_client_set_timeout(client, 1);
    address = g_unix_socket_address_new(path);
    connection = g_socket_client_connect(client,
                                         G_SOCKET_CONNECTABLE(address),
                                         NULL, NULL);
    if (connection == NULL)
        return FALSE;
    g_socket_set_timeout(g_socket_connection_get_socket(connection), 1);
    if (!g_output_stream_write_all(
            g_io_stream_get_output_stream(G_IO_STREAM(connection)),
            request, strlen(request), NULL, NULL, NULL))
        return FALSE;
    n = g_input_stream_read(
        g_io_stream_get_input_stream(G_IO_STREAM(connection)),
        reply, sizeof reply - 1, NULL, NULL);
    if (n <= 0)
        return FALSE;
    reply[n] = '\0';
    return strstr(reply, "\"result\"") != NULL;
}

ClawtPointBackend
clawt_point_choose_backend(ClawtPointSettings *settings)
{
    ClawtPointBackend chosen = clawt_point_settings_get_backend(settings);

    /*
     * Every value named, no default: a new backend must say how it is
     * chosen (-Wswitch).
     */
    switch (chosen) {
    case CLAWT_POINT_BACKEND_GOWL:
    case CLAWT_POINT_BACKEND_PORTAL:
    case CLAWT_POINT_BACKEND_PICK:
        return chosen;
    case CLAWT_POINT_BACKEND_NONE:
        /* gowl, when it answers, skips the portals entirely */
        return gowl_answers() ? CLAWT_POINT_BACKEND_GOWL
                              : CLAWT_POINT_BACKEND_PORTAL;
    }
    return CLAWT_POINT_BACKEND_PORTAL;
}

static const ClawtPointBackendVTable *
vtable_for(ClawtPointBackend kind)
{
    switch (kind) {
    case CLAWT_POINT_BACKEND_GOWL:
        return clawt_point_gowl_backend();
    case CLAWT_POINT_BACKEND_PICK:
        return clawt_point_pick_backend();
    case CLAWT_POINT_BACKEND_PORTAL:
    case CLAWT_POINT_BACKEND_NONE:
        return clawt_point_portal_backend();
    }
    return clawt_point_portal_backend();
}

/* ── The driver ──────────────────────────────────────────────────────── */

typedef struct {
    const ClawtPointBackendVTable *vtable;   /* NULL: choose on the worker */
    gpointer                       data;
    ClawtPointSettings            *settings;
} CaptureJob;

static void
capture_job_free(gpointer p)
{
    CaptureJob *job = p;

    if (job->vtable != NULL && job->vtable->free != NULL && job->data != NULL)
        job->vtable->free(job->data);
    clawt_point_settings_free(job->settings);
    g_free(job);
}

/*
 * The gate and the second half, with the backend's per-capture state.
 * Returns the context, or NULL with @error set.
 */
static ClawtPointContext *
capture_gated(CaptureJob         *job,
              gpointer            state,
              ClawtPointContext  *context,
              GCancellable       *cancellable,
              GError            **error)
{
    g_autofree gchar *denied = NULL;
    gboolean want_image;

    /*
     * A backend that could not say which window it is (the accessibility
     * bus did not answer) cannot be gated, so it is refused -- except a
     * pick, where the person chose the region themselves.
     */
    if (clawt_point_context_get_app_id(context) == NULL &&
        clawt_point_context_get_window_title(context) == NULL &&
        job->vtable->kind != CLAWT_POINT_BACKEND_PICK) {
        g_set_error_literal(error, CLAWT_ERROR,
            CLAWT_ERROR_PERMISSION_DENIED,
            "could not tell which window is pointed at, so the deny list "
            "cannot be checked and nothing was captured; pick a region "
            "instead");
        return NULL;
    }
    denied = clawt_point_settings_denies(
        job->settings, clawt_point_context_get_app_id(context),
        clawt_point_context_get_window_title(context));
    if (denied != NULL) {
        /*
         * The refusal names neither the window nor the pattern.  It goes
         * wherever the capture was asked from, and for remote view that
         * is an agent and its provider: the deny list exists so that a
         * private window's name does not leave the machine, and a
         * title-matched rule would have sent the whole title -- "Reset
         * password for alice@..." -- in the refusal (VENTURE #866).  The
         * person at this machine reads the detail in its own log.
         */
        g_message("point: refused %s, which is on the deny list ('%s')",
                  clawt_point_context_get_app_id(context) != NULL
                      ? clawt_point_context_get_app_id(context)
                      : clawt_point_context_get_window_title(context),
                  denied);
        g_set_error_literal(error, CLAWT_ERROR,
            CLAWT_ERROR_PERMISSION_DENIED,
            "that window is on the Point and Chat deny list; nothing was "
            "captured");
        return NULL;
    }

    /*
     * Remote view's per-message context: the window is named and the deny
     * list has been asked, and nothing of the window is read.
     */
    if (clawt_point_settings_get_identify_only(job->settings))
        return clawt_point_context_ref(context);

    want_image = clawt_point_settings_get_send_image(job->settings);
    if (!job->vtable->capture(job->data, state, context, job->settings,
                              want_image, cancellable, error))
        return NULL;
    /* Image sending off means no picture leaves this thread, whatever a
       backend did. */
    if (!want_image)
        clawt_point_context_set_image(context, NULL);
    return clawt_point_context_ref(context);
}

/*
 * The worker: choose, identify, the gate, capture.  Nothing here touches
 * the caller's main context; the GTask returns to it.
 */
static void
capture_thread(GTask        *task,
               gpointer      source,
               gpointer      task_data,
               GCancellable *cancellable)
{
    CaptureJob *job = task_data;
    g_autoptr(ClawtPointContext) context = NULL;
    ClawtPointContext *result = NULL;
    GError *error = NULL;
    gpointer state = NULL;

    (void)source;
    if (job->vtable == NULL)
        job->vtable = vtable_for(clawt_point_choose_backend(job->settings));

    context = clawt_point_context_new(job->vtable->kind);
    if (job->vtable->identify(job->data, &state, context, job->settings,
                              cancellable, &error))
        result = capture_gated(job, state, context, cancellable, &error);
    if (state != NULL && job->vtable->free_state != NULL)
        job->vtable->free_state(state);

    if (result == NULL)
        g_task_return_error(task, error);
    else
        g_task_return_pointer(task, result,
                              (GDestroyNotify)clawt_point_context_unref);
}

static void
capture_start(const ClawtPointBackendVTable *vtable,
              gpointer                       data,
              ClawtPointSettings            *settings,
              GCancellable                  *cancellable,
              GAsyncReadyCallback            callback,
              gpointer                       user_data)
{
    g_autoptr(GTask) task = NULL;
    CaptureJob *job = g_new0(CaptureJob, 1);

    job->vtable = vtable;
    job->data = data;
    job->settings = settings != NULL ? clawt_point_settings_copy(settings)
                                     : clawt_point_settings_new();

    /* The GTask returns to the caller's thread-default context, taken
       here, where the source is made (AGENTS.md, "Main contexts"). */
    task = g_task_new(NULL, cancellable, callback, user_data);
    g_task_set_source_tag(task, clawt_point_capture_async);
    g_task_set_task_data(task, job, capture_job_free);
    g_task_run_in_thread(task, capture_thread);
}

void
clawt_point_capture_async(ClawtPointSettings  *settings,
                          GCancellable        *cancellable,
                          GAsyncReadyCallback  callback,
                          gpointer             user_data)
{
    capture_start(NULL, NULL, settings, cancellable, callback, user_data);
}

void
clawt_point_capture_with_async(const ClawtPointBackendVTable *vtable,
                               gpointer                       data,
                               ClawtPointSettings            *settings,
                               GCancellable                  *cancellable,
                               GAsyncReadyCallback            callback,
                               gpointer                       user_data)
{
    g_return_if_fail(vtable != NULL && vtable->identify != NULL &&
                     vtable->capture != NULL);

    capture_start(vtable, data, settings, cancellable, callback, user_data);
}

ClawtPointContext *
clawt_point_capture_finish(GAsyncResult *result, GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);

    return g_task_propagate_pointer(G_TASK(result), error);
}


/* ── The window list ─────────────────────────────────────────────────── */

static void
list_windows_thread(GTask        *task,
                    gpointer      source,
                    gpointer      task_data,
                    GCancellable *cancellable)
{
    ClawtPointSettings *settings = task_data;
    GError *error = NULL;
    JsonNode *result = NULL;

    (void)source;
    switch (clawt_point_choose_backend(settings)) {
    case CLAWT_POINT_BACKEND_GOWL:
        result = clawt_point_gowl_list_windows(NULL, settings, &error);
        break;
    case CLAWT_POINT_BACKEND_NONE:
    case CLAWT_POINT_BACKEND_PORTAL:
    case CLAWT_POINT_BACKEND_PICK: {
        /*
         * The portals have no window list.  The focused window, named
         * through the accessibility bus and checked against the deny
         * list, is the most there is -- and the answer says so.
         */
        g_autoptr(ClawtPointSettings) copy = clawt_point_settings_copy(settings);
        g_autoptr(ClawtPointContext) context = NULL;
        g_autoptr(JsonBuilder) builder = json_builder_new();
        gpointer state = NULL;
        const ClawtPointBackendVTable *portal = clawt_point_portal_backend();
        gboolean known;

        clawt_point_settings_set_scope(copy, CLAWT_POINT_SCOPE_FOCUSED, NULL,
                                       NULL);
        context = clawt_point_context_new(CLAWT_POINT_BACKEND_PORTAL);
        known = portal->identify(NULL, &state, context, copy, cancellable,
                                 &error);
        g_clear_error(&error);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "backend");
        json_builder_add_string_value(builder, "portal");
        json_builder_set_member_name(builder, "windows");
        json_builder_begin_array(builder);
        if (known) {
            g_autofree gchar *denied = clawt_point_settings_denies(
                copy, clawt_point_context_get_app_id(context),
                clawt_point_context_get_window_title(context));

            json_builder_begin_object(builder);
            if (denied != NULL) {
                json_builder_set_member_name(builder, "private");
                json_builder_add_boolean_value(builder, TRUE);
            } else {
                json_builder_set_member_name(builder, "app_id");
                json_builder_add_string_value(builder,
                    clawt_point_context_get_app_id(context) != NULL
                        ? clawt_point_context_get_app_id(context) : "");
                json_builder_set_member_name(builder, "title");
                json_builder_add_string_value(builder,
                    clawt_point_context_get_window_title(context) != NULL
                        ? clawt_point_context_get_window_title(context) : "");
            }
            json_builder_set_member_name(builder, "focused");
            json_builder_add_boolean_value(builder, TRUE);
            json_builder_end_object(builder);
        }
        json_builder_end_array(builder);
        json_builder_set_member_name(builder, "note");
        json_builder_add_string_value(builder,
            "This desktop's portals list no windows: only the focused one "
            "is known, and windows cannot be pictured one by one.");
        json_builder_end_object(builder);
        result = json_builder_get_root(builder);
        break;
    }
    }

    if (result == NULL)
        g_task_return_error(task, error);
    else
        g_task_return_pointer(task, result, (GDestroyNotify)json_node_unref);
}

void
clawt_point_list_windows_async(ClawtPointSettings  *settings,
                               GCancellable        *cancellable,
                               GAsyncReadyCallback  callback,
                               gpointer             user_data)
{
    g_autoptr(GTask) task = NULL;

    /* The caller's context, taken here where the task is made. */
    task = g_task_new(NULL, cancellable, callback, user_data);
    g_task_set_source_tag(task, clawt_point_list_windows_async);
    g_task_set_task_data(task,
                         settings != NULL ? clawt_point_settings_copy(settings)
                                          : clawt_point_settings_new(),
                         (GDestroyNotify)clawt_point_settings_free);
    g_task_run_in_thread(task, list_windows_thread);
}

JsonNode *
clawt_point_list_windows_finish(GAsyncResult *result, GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
    return g_task_propagate_pointer(G_TASK(result), error);
}
