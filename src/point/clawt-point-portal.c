/*
 * clawt-point-portal.c - Point and Chat's portal and pick backends
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.  See clawt-point-capture.h.
 *
 * For GNOME, KDE and the rest, with no shell extension:
 *
 *  - portal: the accessibility bus names the focused application and
 *    window (identify) and reads its selection (capture); the ScreenCast
 *    portal gives one frame of the monitor and, as cursor metadata, the
 *    pointer's position in it -- approved once, then remembered through
 *    the portal's restore token;
 *  - pick: the Screenshot portal's interactive mode, a region the user
 *    selects, for when the ScreenCast portal is refused or missing.
 *
 * Every D-Bus conversation here happens on the capture's worker thread,
 * on a session-bus connection of its own bound to a main context of its
 * own (AGENTS.md: a blocking API taken onto a worker brings its own
 * context), so a portal dialog the user takes a minute over holds no
 * loop but this one.
 */

#include "clawtilla.h"
#include "point/clawt-point-capture.h"
#include "point/clawt-point-private.h"

#include <gio/gunixfdlist.h>
#include <glib/gstdio.h>
#include <string.h>

#define PORTAL_BUS          "org.freedesktop.portal.Desktop"
#define PORTAL_PATH         "/org/freedesktop/portal/desktop"
#define PORTAL_SCREENCAST   "org.freedesktop.portal.ScreenCast"
#define PORTAL_SCREENSHOT   "org.freedesktop.portal.Screenshot"

/* How long the user may take over a portal's own dialog (the first
   ScreenCast approval, picking a region) before it is given up on. */
#define PORTAL_DIALOG_MS    (120 * 1000)

/* How long the frame grab settles after the ScreenCast dialog, which
   GNOME Shell 51 animates closed over a few hundred milliseconds. */
#define PORTAL_DIALOG_SETTLE_MS (900)

/* ScreenCast's source types and cursor modes (the portal's bits). */
#define SCREENCAST_MONITOR         (1u)
#define SCREENCAST_CURSOR_EMBEDDED (2u)
#define SCREENCAST_CURSOR_METADATA (4u)
#define SCREENCAST_PERSIST_ALWAYS  (2u)

/* ── A bus and a context of the worker's own ─────────────────────────── */

typedef struct {
    GMainContext    *context;
    GDBusConnection *bus;
} PortalLink;

static gboolean
portal_link_open(PortalLink *link, GCancellable *cancellable, GError **error)
{
    g_autofree gchar *address = NULL;

    memset(link, 0, sizeof *link);
    link->context = g_main_context_new();
    /* Pushed for the life of the link: the connection and every signal
       subscription bind to the thread-default context in force when
       they are made. */
    g_main_context_push_thread_default(link->context);
    address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, cancellable,
                                              error);
    if (address == NULL)
        return FALSE;
    link->bus = g_dbus_connection_new_for_address_sync(
        address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, cancellable, error);
    return link->bus != NULL;
}

static void
portal_link_close(PortalLink *link)
{
    if (link->bus != NULL)
        g_dbus_connection_close_sync(link->bus, NULL, NULL);
    g_clear_object(&link->bus);
    if (link->context != NULL) {
        /* What closing queued is dispatched on this context, not left to
           be leaked with it. */
        while (g_main_context_iteration(link->context, FALSE))
            ;
        g_main_context_pop_thread_default(link->context);
        g_main_context_unref(link->context);
        link->context = NULL;
    }
}

/* ── Requests ────────────────────────────────────────────────────────── */

/* A handle token only has to be unique among this connection's
   requests, not unguessable: the request path it makes is ours alone. */
gchar *
clawt_point_portal_token(void)
{
    return g_strdup_printf("clawt_%08x%08x", g_random_int(), g_random_int());
}

gchar *
clawt_point_portal_token_path(void)
{
    return g_build_filename(g_get_user_state_dir(), "clawtilla",
                            "point-screencast.token", NULL);
}

typedef struct {
    gboolean  done;
    gboolean  timed_out;
    guint32   response;
    GVariant *results;
} PortalResponse;

static void
on_response(GDBusConnection *connection,
            const gchar     *sender,
            const gchar     *path,
            const gchar     *interface,
            const gchar     *signal,
            GVariant        *parameters,
            gpointer         user_data)
{
    PortalResponse *r = user_data;

    (void)connection; (void)sender; (void)path; (void)interface;
    (void)signal;
    if (r->done ||
        !g_variant_is_of_type(parameters, G_VARIANT_TYPE("(ua{sv})")))
        return;
    g_variant_get(parameters, "(u@a{sv})", &r->response, &r->results);
    r->done = TRUE;
}

static gboolean
on_request_timeout(gpointer user_data)
{
    PortalResponse *r = user_data;

    r->timed_out = TRUE;
    return G_SOURCE_REMOVE;
}

/* Wakes the wait below when the request is cancelled from elsewhere. */
static gboolean
on_request_cancelled(GCancellable *cancellable, gpointer user_data)
{
    (void)cancellable;
    (void)user_data;
    return G_SOURCE_REMOVE;
}

GVariant *
clawt_point_portal_request(GDBusConnection  *bus,
                           const gchar      *interface,
                           const gchar      *method,
                           GVariant         *parameters,
                           const gchar      *handle_token,
                           guint             timeout_ms,
                           GCancellable     *cancellable,
                           GError          **error)
{
    g_autofree gchar *sender = g_strdup(g_dbus_connection_get_unique_name(bus) +
                                        1);
    g_autofree gchar *path = NULL;
    g_autoptr(GVariant) reply = NULL;
    GMainContext *context = g_main_context_ref_thread_default();
    GSource *timeout;
    GSource *cancel_source = NULL;
    PortalResponse r = { FALSE, FALSE, 0, NULL };
    guint subscription;
    gchar *p;

    /* The request path the portal will use, from our own name: ":1.42"
       becomes "1_42".  Subscribed before the call, or a fast portal
       answers before anybody listens. */
    for (p = sender; *p != '\0'; p++)
        if (*p == '.')
            *p = '_';
    path = g_strdup_printf("%s/request/%s/%s", PORTAL_PATH, sender,
                           handle_token);
    subscription = g_dbus_connection_signal_subscribe(
        bus, PORTAL_BUS, "org.freedesktop.portal.Request", "Response", path,
        NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_response, &r, NULL);

    reply = g_dbus_connection_call_sync(bus, PORTAL_BUS, PORTAL_PATH,
                                        interface, method, parameters,
                                        G_VARIANT_TYPE("(o)"),
                                        G_DBUS_CALL_FLAGS_NONE, -1,
                                        cancellable, error);
    if (reply == NULL) {
        g_dbus_connection_signal_unsubscribe(bus, subscription);
        g_main_context_unref(context);
        g_prefix_error(error, "%s.%s: ", interface, method);
        return NULL;
    }

    timeout = g_timeout_source_new(timeout_ms);
    g_source_set_callback(timeout, on_request_timeout, &r, NULL);
    g_source_attach(timeout, context);

    /*
     * A cancel made on another thread has to wake this wait: nothing
     * else on this context would, so remote view's cancel held the
     * worker -- and the operator's Share dialog -- for the whole two
     * minutes, and then said the request was not answered in time
     * (VENTURE #907).
     */
    if (cancellable != NULL) {
        cancel_source = g_cancellable_source_new(cancellable);
        g_source_set_callback(cancel_source,
                              (GSourceFunc)(void (*)(void))on_request_cancelled,
                              NULL, NULL);
        g_source_attach(cancel_source, context);
    }

    while (!r.done && !r.timed_out &&
           (cancellable == NULL || !g_cancellable_is_cancelled(cancellable)))
        g_main_context_iteration(context, TRUE);
    g_source_destroy(timeout);
    g_source_unref(timeout);
    if (cancel_source != NULL) {
        g_source_destroy(cancel_source);
        g_source_unref(cancel_source);
    }
    g_dbus_connection_signal_unsubscribe(bus, subscription);
    g_main_context_unref(context);

    if (!r.done) {
        /*
         * Withdrawn, so the portal takes its dialog down rather than
         * leaving it on the operator's screen asking about a request
         * nobody is waiting for.  No reply is wanted.
         */
        const gchar *handle = NULL;

        g_variant_get(reply, "(&o)", &handle);
        g_dbus_connection_call(bus, PORTAL_BUS, handle,
                               "org.freedesktop.portal.Request", "Close",
                               NULL, NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START,
                               -1, NULL, NULL, NULL);

        if (cancellable != NULL && g_cancellable_is_cancelled(cancellable)) {
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                        "%s.%s was cancelled before it was answered",
                        interface, method);
            return NULL;
        }
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
                    "%s.%s was not answered in time", interface, method);
        return NULL;
    }
    if (r.response != 0) {
        g_clear_pointer(&r.results, g_variant_unref);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    r.response == 1 ? "%s.%s was cancelled"
                                    : "%s.%s was refused",
                    interface, method);
        return NULL;
    }
    return r.results;
}

/* ── ScreenCast: one frame and the pointer ───────────────────────────── */

static guint32
available_cursor_modes(GDBusConnection *bus, GCancellable *cancellable)
{
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
        bus, PORTAL_BUS, PORTAL_PATH, "org.freedesktop.DBus.Properties",
        "Get", g_variant_new("(ss)", PORTAL_SCREENCAST, "AvailableCursorModes"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 2000, cancellable,
        NULL);
    g_autoptr(GVariant) value = NULL;

    if (reply == NULL)
        return 0;
    g_variant_get(reply, "(v)", &value);
    return g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32)
           ? g_variant_get_uint32(value) : 0;
}

static gchar *
load_restore_token(void)
{
    g_autofree gchar *path = clawt_point_portal_token_path();
    gchar *token = NULL;

    if (!g_file_get_contents(path, &token, NULL, NULL))
        return NULL;
    g_strstrip(token);
    if (*token == '\0')
        g_clear_pointer(&token, g_free);
    return token;
}

/* The portal hands out a new token with every session and the old one
   is spent, so every session's is kept. */
static void
save_restore_token(const gchar *token)
{
    g_autofree gchar *path = clawt_point_portal_token_path();
    g_autofree gchar *dir = g_path_get_dirname(path);

    if (token == NULL || *token == '\0')
        return;
    if (clawt_ensure_dir(dir, 0700, NULL))
        clawt_write_file_atomic(path, token, -1, 0600, FALSE, NULL);
}

typedef struct {
    GBytes   *rgba;
    gint      width;
    gint      height;
    gboolean  has_cursor;
    gint      cursor_x;      /* in the frame's pixels */
    gint      cursor_y;
    gint      stream_x;      /* the monitor's place in the layout */
    gint      stream_y;
} ScreenFrame;

static void
screen_frame_clear(ScreenFrame *f)
{
    g_clear_pointer(&f->rgba, g_bytes_unref);
}

static gboolean
screencast_frame(GDBusConnection  *bus,
                 ScreenFrame      *out,
                 GCancellable     *cancellable,
                 GError          **error)
{
    g_autofree gchar *token = NULL;
    g_autofree gchar *session_token = clawt_point_portal_token();
    g_autofree gchar *restore = load_restore_token();
    g_autofree gchar *session = NULL;
    g_autoptr(GVariant) results = NULL;
    g_autoptr(GVariant) streams = NULL;
    g_autoptr(GVariant) fd_reply = NULL;
    g_autoptr(GUnixFDList) fds = NULL;
    GVariantBuilder options;
    const gchar *new_restore = NULL;
    guint32 modes = available_cursor_modes(bus, cancellable);
    guint32 cursor = (modes & SCREENCAST_CURSOR_METADATA) != 0
                     ? SCREENCAST_CURSOR_METADATA : SCREENCAST_CURSOR_EMBEDDED;
    guint32 node = 0;
    GVariant *props = NULL;
    gint32 fd_index = -1;
    gint fd;
    gboolean ok = FALSE;

    memset(out, 0, sizeof *out);

    /* CreateSession */
    token = clawt_point_portal_token();
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token",
                          g_variant_new_string(token));
    g_variant_builder_add(&options, "{sv}", "session_handle_token",
                          g_variant_new_string(session_token));
    results = clawt_point_portal_request(bus, PORTAL_SCREENCAST,
                                         "CreateSession",
                                         g_variant_new("(a{sv})", &options),
                                         token, 10000, cancellable, error);
    if (results == NULL)
        return FALSE;
    if (!g_variant_lookup(results, "session_handle", "s", &session)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the ScreenCast portal made no session");
        return FALSE;
    }
    g_clear_pointer(&results, g_variant_unref);

    /* SelectSources: one monitor, the cursor as metadata where the
       portal can, kept for next time */
    g_clear_pointer(&token, g_free);
    token = clawt_point_portal_token();
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token",
                          g_variant_new_string(token));
    g_variant_builder_add(&options, "{sv}", "types",
                          g_variant_new_uint32(SCREENCAST_MONITOR));
    g_variant_builder_add(&options, "{sv}", "multiple",
                          g_variant_new_boolean(FALSE));
    g_variant_builder_add(&options, "{sv}", "cursor_mode",
                          g_variant_new_uint32(cursor));
    g_variant_builder_add(&options, "{sv}", "persist_mode",
                          g_variant_new_uint32(SCREENCAST_PERSIST_ALWAYS));
    if (restore != NULL)
        g_variant_builder_add(&options, "{sv}", "restore_token",
                              g_variant_new_string(restore));
    results = clawt_point_portal_request(
        bus, PORTAL_SCREENCAST, "SelectSources",
        g_variant_new("(oa{sv})", session, &options), token, 10000,
        cancellable, error);
    if (results == NULL)
        goto close;
    g_clear_pointer(&results, g_variant_unref);

    /* Start: this is where the portal asks, the first time */
    g_clear_pointer(&token, g_free);
    token = clawt_point_portal_token();
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token",
                          g_variant_new_string(token));
    results = clawt_point_portal_request(
        bus, PORTAL_SCREENCAST, "Start",
        g_variant_new("(osa{sv})", session, "", &options), token,
        PORTAL_DIALOG_MS, cancellable, error);
    if (results == NULL)
        goto close;
    if (g_variant_lookup(results, "restore_token", "&s", &new_restore))
        save_restore_token(new_restore);
    streams = g_variant_lookup_value(results, "streams",
                                     G_VARIANT_TYPE("a(ua{sv})"));
    if (streams == NULL || g_variant_n_children(streams) == 0) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the ScreenCast portal started no stream");
        goto close;
    }
    g_variant_get_child(streams, 0, "(u@a{sv})", &node, &props);
    if (!g_variant_lookup(props, "position", "(ii)", &out->stream_x,
                          &out->stream_y)) {
        out->stream_x = 0;
        out->stream_y = 0;
    }
    g_variant_unref(props);

    /* The PipeWire remote the stream is on */
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    fd_reply = g_dbus_connection_call_with_unix_fd_list_sync(
        bus, PORTAL_BUS, PORTAL_PATH, PORTAL_SCREENCAST, "OpenPipeWireRemote",
        g_variant_new("(oa{sv})", session, &options), G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE, 10000, NULL, &fds, cancellable, error);
    if (fd_reply == NULL)
        goto close;
    g_variant_get(fd_reply, "(h)", &fd_index);
    fd = g_unix_fd_list_get(fds, fd_index, error);
    if (fd < 0)
        goto close;

    /* No restore token means the person was just shown the ScreenCast
       dialog: the first frames still show it closing, so take the
       newest frame of the next moment rather than the first. */
    ok = clawt_point_pipewire_grab(fd, node,
                                   restore == NULL ? PORTAL_DIALOG_SETTLE_MS
                                                   : 0,
                                   &out->rgba, &out->width,
                                   &out->height, &out->has_cursor,
                                   &out->cursor_x, &out->cursor_y, error);

close:
    /* The session ends with the capture: a stream left open is a
       screen-sharing indicator left on. */
    {
        g_autoptr(GVariant) closed = g_dbus_connection_call_sync(
            bus, PORTAL_BUS, session, "org.freedesktop.portal.Session",
            "Close", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);

        (void)closed;
    }
    return ok;
}

/* ── The portal backend ──────────────────────────────────────────────── */

/* The accessibility bus's view, read on a link of the worker's own. */
static gboolean
atspi_read(gboolean               read_text,
           gboolean               have_pointer,
           gint                   x,
           gint                   y,
           ClawtPointAtspiFocus  *focus,
           GCancellable          *cancellable,
           GError               **error)
{
    PortalLink link;
    g_autoptr(GDBusConnection) a11y = NULL;
    gboolean ok = FALSE;

    if (portal_link_open(&link, cancellable, error)) {
        a11y = clawt_point_atspi_open(link.bus, cancellable, error);
        if (a11y != NULL) {
            ok = clawt_point_atspi_focus(a11y, NULL, read_text, have_pointer,
                                         x, y, focus, cancellable, error);
            g_dbus_connection_close_sync(a11y, NULL, NULL);
        }
    }
    portal_link_close(&link);
    return ok;
}

static gboolean
portal_identify(gpointer             data,
                gpointer            *state,
                ClawtPointContext   *context,
                ClawtPointSettings  *settings,
                GCancellable        *cancellable,
                GError             **error)
{
    ClawtPointAtspiFocus focus;

    (void)data; (void)state;

    /*
     * The portals hand over a monitor, never a window by id: there is no
     * window list to choose from, so a named window cannot be taken.
     */
    if (clawt_point_settings_get_scope(settings) == CLAWT_POINT_SCOPE_WINDOW) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "this desktop's portals cannot capture one window "
                            "by id; ask for the focused window or the screen");
        return FALSE;
    }

    if (!atspi_read(FALSE, FALSE, 0, 0, &focus, cancellable, error)) {
        g_prefix_error(error, "could not tell which window is focused: ");
        return FALSE;
    }
    clawt_point_context_set_app_id(context, focus.app_name);
    clawt_point_context_set_window_title(context, focus.window_title);
    /* GNOME does not say which window is under the pointer: this is the
       focused one, and the context says so. */
    clawt_point_context_set_focused_only(context, TRUE);
    clawt_point_atspi_focus_clear(&focus);
    return TRUE;
}

/* The monitor's frame, cropped around the pointer. */
static void
portal_picture(ClawtPointContext   *context,
               ClawtPointSettings  *settings,
               GCancellable        *cancellable)
{
    PortalLink link;
    ScreenFrame frame;
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) crop = NULL;
    g_autoptr(GBytes) png = NULL;
    gint want_w = 0;
    gint want_h = 0;
    gint cx;
    gint cy;
    gint cw;
    gint ch;

    memset(&frame, 0, sizeof frame);
    if (!portal_link_open(&link, cancellable, &error) ||
        !screencast_frame(link.bus, &frame, cancellable, &error)) {
        g_autofree gchar *note = g_strdup_printf(
            "no picture was taken: %s",
            error != NULL ? error->message : "the portal did not answer");

        portal_link_close(&link);
        screen_frame_clear(&frame);
        clawt_point_context_add_note(context, note);
        return;
    }
    portal_link_close(&link);

    if (frame.has_cursor)
        clawt_point_context_set_pointer(context,
                                        frame.stream_x + frame.cursor_x,
                                        frame.stream_y + frame.cursor_y,
                                        NULL);
    else
        clawt_point_context_add_note(context,
            "the screen stream did not say where the pointer is, so the "
            "picture is the middle of the screen");

    /*
     * Remote view's whole-screen and focused-window captures: the portal
     * gives a monitor and cannot say where a window is, so both are the
     * whole frame, scaled to fit -- and the context says so for focused.
     * The deny list was asked about the focused window only; that is
     * the limit docs/remote-view.org states for the portals.
     */
    if (clawt_point_settings_get_scope(settings) != CLAWT_POINT_SCOPE_POINTER) {
        png = clawt_point_image_encode_png_fit(frame.rgba, frame.width,
                                               frame.height,
                                               CLAWT_POINT_FIT_LONGEST,
                                               NULL, NULL, &error);
        screen_frame_clear(&frame);
        if (png == NULL) {
            g_autofree gchar *note = g_strdup_printf(
                "the picture could not be encoded: %s", error->message);

            clawt_point_context_add_note(context, note);
            return;
        }
        if (clawt_point_settings_get_scope(settings) == CLAWT_POINT_SCOPE_FOCUSED)
            clawt_point_context_add_note(context,
                "this desktop cannot picture one window, so this is the "
                "whole screen the focused window is on");
        clawt_point_context_set_image(context, png);
        return;
    }

    clawt_point_settings_get_crop(settings, &want_w, &want_h);
    clawt_point_crop_rect(frame.width, frame.height,
                          frame.has_cursor ? frame.cursor_x : frame.width / 2,
                          frame.has_cursor ? frame.cursor_y : frame.height / 2,
                          want_w, want_h, &cx, &cy, &cw, &ch);
    crop = clawt_point_image_crop(frame.rgba, frame.width, frame.height,
                                  cx, cy, cw, ch);
    png = clawt_point_image_encode_png(crop, cw, ch, &error);
    screen_frame_clear(&frame);
    if (png == NULL) {
        g_autofree gchar *note = g_strdup_printf(
            "the picture could not be encoded: %s", error->message);

        clawt_point_context_add_note(context, note);
        return;
    }
    clawt_point_context_set_image(context, png);
    if (frame.has_cursor)
        clawt_point_mark_pointer(context, cw, ch,
                                 frame.cursor_x - cx + 0.5,
                                 frame.cursor_y - cy + 0.5);
}

static gboolean
portal_capture(gpointer             data,
               gpointer             state,
               ClawtPointContext   *context,
               ClawtPointSettings  *settings,
               gboolean             want_image,
               GCancellable        *cancellable,
               GError             **error)
{
    ClawtPointAtspiFocus focus;
    g_autoptr(GError) text_error = NULL;
    gint x = 0;
    gint y = 0;
    gboolean have_pointer;

    (void)data; (void)state; (void)error;
    if (want_image)
        portal_picture(context, settings, cancellable);

    have_pointer = clawt_point_context_get_pointer(context, &x, &y);
    if (!atspi_read(TRUE, have_pointer, x, y, &focus, cancellable,
                    &text_error)) {
        g_autofree gchar *note = g_strdup_printf(
            "the focused window's text could not be read: %s",
            text_error->message);

        clawt_point_context_add_note(context, note);
        return TRUE;
    }
    if (focus.selected_text != NULL) {
        clawt_point_context_set_selected_text(context, focus.selected_text);
        clawt_point_context_set_target(context, CLAWT_POINT_TARGET_SELECTION);
    } else if (focus.element_text != NULL) {
        clawt_point_context_set_extracted_text(context, focus.element_text);
        clawt_point_context_set_target(context, CLAWT_POINT_TARGET_ELEMENT);
    } else if (focus.focused_is_text) {
        clawt_point_context_set_target(context, CLAWT_POINT_TARGET_FIELD);
    }
    if (focus.note != NULL)
        clawt_point_context_add_note(context, focus.note);
    clawt_point_atspi_focus_clear(&focus);
    return TRUE;
}

static const ClawtPointBackendVTable portal_vtable = {
    CLAWT_POINT_BACKEND_PORTAL,
    portal_identify,
    portal_capture,
    NULL,
    NULL,
};

const ClawtPointBackendVTable *
clawt_point_portal_backend(void)
{
    return &portal_vtable;
}

/* ── The pick backend ────────────────────────────────────────────────── */

static gboolean
pick_identify(gpointer             data,
              gpointer            *state,
              ClawtPointContext   *context,
              ClawtPointSettings  *settings,
              GCancellable        *cancellable,
              GError             **error)
{
    (void)data; (void)state; (void)settings; (void)cancellable;
    (void)error;
    /* Nothing is known until the person picks; what they pick is their
       choice, which is why the gate lets a pick through unnamed. */
    clawt_point_context_set_target(context, CLAWT_POINT_TARGET_REGION);
    return TRUE;
}

static gboolean
pick_capture(gpointer             data,
             gpointer             state,
             ClawtPointContext   *context,
             ClawtPointSettings  *settings,
             gboolean             want_image,
             GCancellable        *cancellable,
             GError             **error)
{
    PortalLink link;
    g_autofree gchar *token = clawt_point_portal_token();
    g_autoptr(GVariant) results = NULL;
    g_autofree gchar *uri = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *contents = NULL;
    gsize length = 0;
    GVariantBuilder options;

    (void)data; (void)state; (void)settings;
    if (!want_image) {
        clawt_point_context_add_note(context,
            "picking a region takes a picture, and sending pictures is "
            "off, so nothing was picked");
        return TRUE;
    }

    if (!portal_link_open(&link, cancellable, error)) {
        portal_link_close(&link);
        return FALSE;
    }
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token",
                          g_variant_new_string(token));
    g_variant_builder_add(&options, "{sv}", "interactive",
                          g_variant_new_boolean(TRUE));
    g_variant_builder_add(&options, "{sv}", "modal",
                          g_variant_new_boolean(TRUE));
    results = clawt_point_portal_request(
        link.bus, PORTAL_SCREENSHOT, "Screenshot",
        g_variant_new("(sa{sv})", "", &options), token, PORTAL_DIALOG_MS,
        cancellable, error);
    portal_link_close(&link);
    if (results == NULL)
        return FALSE;
    if (!g_variant_lookup(results, "uri", "s", &uri) ||
        (path = g_filename_from_uri(uri, NULL, NULL)) == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the Screenshot portal gave no picture");
        return FALSE;
    }
    if (!g_file_get_contents(path, &contents, &length, error))
        return FALSE;
    {
        g_autoptr(GBytes) png = g_bytes_new_take(g_steal_pointer(&contents),
                                                 length);

        clawt_point_context_set_image(context, png);
    }
    return TRUE;
}

static const ClawtPointBackendVTable pick_vtable = {
    CLAWT_POINT_BACKEND_PICK,
    pick_identify,
    pick_capture,
    NULL,
    NULL,
};

const ClawtPointBackendVTable *
clawt_point_pick_backend(void)
{
    return &pick_vtable;
}
