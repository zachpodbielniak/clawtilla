/*
 * clawt-point-gowl.c - Point and Chat's gowl backend
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.  See clawt-point-capture.h.
 *
 * Under gowl -- standalone or cmacs --gowl -- the compositor knows
 * exactly which window is under the pointer, so nothing is guessed:
 *
 *   identify:  pointer.get  (the pointer, and the window under it)
 *              window.get   (its app id, title, output and geometry)
 *   capture:   window.screenshot  (its picture, cropped here)
 *              window.selection   (its field's selection: gowl 0.7.1;
 *                                  cmacs answers it under its own rules)
 *
 * One connection per capture, blocking, on the capture's worker thread,
 * with a socket timeout on every read: gowl answers on its own loop and
 * a compositor that has stopped answering must cost a timeout, not a
 * hung worker.  window.selection may be answered later than the calls
 * around it (gowl defers it until the application has spoken), so a
 * reply is matched to its request by id.
 */

#include "clawtilla.h"
#include "point/clawt-point-capture.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

/* The most of one reply line held.  gowl's replies to these calls are a
   few hundred bytes; a line past this is not one of them, and is
   refused before it is held, not after (AGENTS.md, "A limit applied
   after the read is not a limit"). */
#define GOWL_MAX_LINE (256 * 1024)

/* JSON-RPC's "no such method", what a gowl older than 0.7.1 answers
   window.selection with; and gowl's "refused". */
#define GOWL_RPC_METHOD_NOT_FOUND (-32601)
#define GOWL_RPC_REFUSED          (-32002)

typedef struct {
    GSocketConnection *connection;
    GString           *pending;     /* bytes read past the last line */
    gint64             next_id;
} GowlLink;

/* What identify() found, for capture(): the window the gate passed. */
typedef struct {
    gint64   window;
    gdouble  pointer_x;
    gdouble  pointer_y;
    gint     x;
    gint     y;
    gint     width;
    gint     height;
    gint     border;
    gboolean focused;

    /* Remote view's scopes (0.93.0): the whole window, uncropped, or a
       whole monitor, named here, with no window at all. */
    ClawtPointScope scope;
    gchar          *monitor;
} GowlTarget;

static void
gowl_target_free(gpointer data)
{
    GowlTarget *target = data;

    if (target == NULL)
        return;
    g_free(target->monitor);
    g_free(target);
}

static void
gowl_link_close(GowlLink *link)
{
    g_clear_object(&link->connection);
    if (link->pending != NULL)
        g_string_free(link->pending, TRUE);
    link->pending = NULL;
}

static gboolean
gowl_link_open(GowlLink *link, const gchar *path, GError **error)
{
    g_autofree gchar *resolved = path != NULL ? g_strdup(path)
                                              : clawt_point_gowl_socket_path();
    g_autoptr(GSocketClient) client = g_socket_client_new();
    g_autoptr(GSocketAddress) address = g_unix_socket_address_new(resolved);

    memset(link, 0, sizeof *link);
    g_socket_client_set_timeout(client, 2);
    link->connection = g_socket_client_connect(client,
                                               G_SOCKET_CONNECTABLE(address),
                                               NULL, error);
    if (link->connection == NULL) {
        g_prefix_error(error, "gowl does not answer at %s: ", resolved);
        return FALSE;
    }
    g_socket_set_timeout(g_socket_connection_get_socket(link->connection),
                         CLAWT_POINT_CAPTURE_TIMEOUT_MS / 1000);
    link->pending = g_string_new(NULL);
    link->next_id = 1;
    return TRUE;
}

/* One line from the socket, bounded as it accumulates. */
static gchar *
gowl_read_line(GowlLink *link, GError **error)
{
    GInputStream *in = g_io_stream_get_input_stream(
        G_IO_STREAM(link->connection));
    gchar chunk[4096];

    for (;;) {
        const gchar *nl = memchr(link->pending->str, '\n',
                                 link->pending->len);
        gssize n;

        if (nl != NULL) {
            gsize len = (gsize)(nl - link->pending->str);
            gchar *line = g_strndup(link->pending->str, len);

            g_string_erase(link->pending, 0, (gssize)len + 1);
            return line;
        }
        if (link->pending->len >= GOWL_MAX_LINE) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                        "gowl sent a line longer than %d bytes",
                        GOWL_MAX_LINE);
            return NULL;
        }
        n = g_input_stream_read(in, chunk,
                                MIN(sizeof chunk,
                                    GOWL_MAX_LINE - link->pending->len),
                                NULL, error);
        if (n < 0) {
            g_prefix_error(error, "reading from gowl: ");
            return NULL;
        }
        if (n == 0) {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
                                "gowl closed the connection");
            return NULL;
        }
        g_string_append_len(link->pending, chunk, n);
    }
}

/*
 * One call.  Returns the `result` node (JSON null included), or NULL
 * with @error set; a JSON-RPC error comes back as CLAWT_ERROR_PROTOCOL
 * with its code in *rpc_code (0 when it was not a JSON-RPC error).
 */
static JsonNode *
gowl_call(GowlLink     *link,
          const gchar  *method,
          JsonObject   *params,
          gint         *rpc_code,
          GError      **error)
{
    g_autoptr(JsonBuilder) b = json_builder_new();
    g_autoptr(JsonNode) request = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *line = NULL;
    gint64 id = link->next_id++;

    if (rpc_code != NULL)
        *rpc_code = 0;
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "jsonrpc");
    json_builder_add_string_value(b, "2.0");
    json_builder_set_member_name(b, "id");
    json_builder_add_int_value(b, id);
    json_builder_set_member_name(b, "method");
    json_builder_add_string_value(b, method);
    if (params != NULL) {
        JsonNode *p = json_node_new(JSON_NODE_OBJECT);

        json_node_set_object(p, params);
        json_builder_set_member_name(b, "params");
        json_builder_add_value(b, p);
    }
    json_builder_end_object(b);
    request = json_builder_get_root(b);
    text = json_to_string(request, FALSE);
    {
        g_autofree gchar *with_newline = g_strconcat(text, "\n", NULL);

        if (!g_output_stream_write_all(
                g_io_stream_get_output_stream(G_IO_STREAM(link->connection)),
                with_newline, strlen(with_newline), NULL, NULL, error)) {
            g_prefix_error(error, "writing to gowl: ");
            return NULL;
        }
    }

    /* Lines until the one answering this id: nothing here subscribes, so
       there are no events, but a late reply to an earlier call is
       possible in principle and is skipped. */
    for (;;) {
        g_autoptr(JsonNode) node = NULL;
        JsonObject *o;
        JsonNode *rid;

        g_clear_pointer(&line, g_free);
        line = gowl_read_line(link, error);
        if (line == NULL)
            return NULL;
        node = json_from_string(line, NULL);
        if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node) ||
            (o = json_node_get_object(node)) == NULL)
            continue;
        rid = json_object_get_member(o, "id");
        if (rid == NULL || !JSON_NODE_HOLDS_VALUE(rid) ||
            json_node_get_value_type(rid) != G_TYPE_INT64 ||
            json_node_get_int(rid) != id)
            continue;
        if (json_object_has_member(o, "error")) {
            JsonNode *en = json_object_get_member(o, "error");
            JsonObject *e = JSON_NODE_HOLDS_OBJECT(en)
                            ? json_node_get_object(en) : NULL;

            if (rpc_code != NULL && e != NULL)
                *rpc_code = (gint)json_object_get_int_member_with_default(
                    e, "code", 0);
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                        "gowl refused %s: %s", method,
                        e != NULL ? json_object_get_string_member_with_default(
                                        e, "message", "no reason given")
                                  : "no reason given");
            return NULL;
        }
        if (!json_object_has_member(o, "result")) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                        "gowl's answer to %s has no result", method);
            return NULL;
        }
        return json_node_copy(json_object_get_member(o, "result"));
    }
}

/* Typed readers of gowl's members: an integer gowl wrote as one, a
   pointer position it writes as a double. */
static gboolean
read_number(JsonObject *o, const gchar *name, gdouble *out)
{
    JsonNode *n = o != NULL ? json_object_get_member(o, name) : NULL;
    GType t;

    if (n == NULL || !JSON_NODE_HOLDS_VALUE(n))
        return FALSE;
    t = json_node_get_value_type(n);
    if (t == G_TYPE_INT64)
        *out = (gdouble)json_node_get_int(n);
    else if (t == G_TYPE_DOUBLE)
        *out = json_node_get_double(n);
    else
        return FALSE;
    return TRUE;
}

static gint
read_int(JsonObject *o, const gchar *name, gint fallback)
{
    gdouble d = 0.0;

    return read_number(o, name, &d) ? (gint)d : fallback;
}

static gboolean
gowl_identify_pointer(gpointer             data,
                      gpointer            *state,
                      ClawtPointContext   *context,
                      ClawtPointSettings  *settings,
                      GCancellable        *cancellable,
                      GError             **error)
{
    GowlLink link;
    g_autoptr(JsonNode) pointer = NULL;
    g_autoptr(JsonNode) window = NULL;
    g_autoptr(JsonObject) params = NULL;
    JsonObject *p;
    JsonObject *w;
    GowlTarget *target;
    gdouble window_id = 0.0;

    (void)settings;
    (void)cancellable;
    if (!gowl_link_open(&link, data, error))
        return FALSE;

    pointer = gowl_call(&link, "pointer.get", NULL, NULL, error);
    if (pointer == NULL) {
        gowl_link_close(&link);
        return FALSE;
    }
    p = JSON_NODE_HOLDS_OBJECT(pointer) ? json_node_get_object(pointer) : NULL;
    if (p == NULL || !read_number(p, "window", &window_id)) {
        gowl_link_close(&link);
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            "the pointer is not over a window");
        return FALSE;
    }

    params = json_object_new();
    json_object_set_int_member(params, "id", (gint64)window_id);
    window = gowl_call(&link, "window.get", params, NULL, error);
    gowl_link_close(&link);
    if (window == NULL)
        return FALSE;
    w = JSON_NODE_HOLDS_OBJECT(window) ? json_node_get_object(window) : NULL;
    if (w == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "gowl's window.get answered with no window");
        return FALSE;
    }

    target = g_new0(GowlTarget, 1);
    target->window = (gint64)window_id;
    read_number(p, "x", &target->pointer_x);
    read_number(p, "y", &target->pointer_y);
    target->x = read_int(w, "x", 0);
    target->y = read_int(w, "y", 0);
    target->width = read_int(w, "width", 0);
    target->height = read_int(w, "height", 0);
    target->border = read_int(w, "border", 0);
    {
        JsonNode *f = json_object_get_member(w, "focused");

        target->focused = f != NULL && JSON_NODE_HOLDS_VALUE(f) &&
                          json_node_get_value_type(f) == G_TYPE_BOOLEAN &&
                          json_node_get_boolean(f);
    }
    *state = target;

    clawt_point_context_set_app_id(
        context, json_object_get_string_member_with_default(w, "app_id",
                                                            NULL));
    clawt_point_context_set_window_title(
        context, json_object_get_string_member_with_default(w, "title",
                                                            NULL));
    clawt_point_context_set_focused_only(context, FALSE);
    clawt_point_context_set_pointer(
        context, (gint)target->pointer_x, (gint)target->pointer_y,
        json_object_get_string_member_with_default(w, "monitor", NULL));
    clawt_point_context_set_target(context, CLAWT_POINT_TARGET_WINDOW);
    return TRUE;
}


/*
 * A window object from gowl, as a target and the context's labels.
 * The pointer is wherever gowl last saw it; for a whole-window capture
 * it is only reported, never cropped around.
 */
static GowlTarget *
target_from_window(JsonObject *w, ClawtPointContext *context,
                   ClawtPointScope scope)
{
    GowlTarget *target = g_new0(GowlTarget, 1);
    JsonNode *f = json_object_get_member(w, "focused");
    gdouble id = 0.0;

    read_number(w, "id", &id);
    target->window = (gint64)id;
    target->scope = scope;
    target->x = read_int(w, "x", 0);
    target->y = read_int(w, "y", 0);
    target->width = read_int(w, "width", 0);
    target->height = read_int(w, "height", 0);
    target->border = read_int(w, "border", 0);
    target->focused = f != NULL && JSON_NODE_HOLDS_VALUE(f) &&
                      json_node_get_value_type(f) == G_TYPE_BOOLEAN &&
                      json_node_get_boolean(f);

    clawt_point_context_set_app_id(
        context, json_object_get_string_member_with_default(w, "app_id", NULL));
    clawt_point_context_set_window_title(
        context, json_object_get_string_member_with_default(w, "title", NULL));
    clawt_point_context_set_focused_only(context, FALSE);
    clawt_point_context_set_target(context, CLAWT_POINT_TARGET_WINDOW);
    return target;
}

/*
 * The focused window, or one by id.  The deny list is then asked by the
 * driver about exactly that window, as for a pointer capture.
 */
static gboolean
gowl_identify_window(gpointer             data,
                     gpointer            *state,
                     ClawtPointContext   *context,
                     ClawtPointSettings  *settings,
                     GError             **error)
{
    GowlLink link;
    g_autoptr(JsonNode) window = NULL;
    g_autoptr(JsonObject) params = NULL;
    ClawtPointScope scope = clawt_point_settings_get_scope(settings);
    JsonObject *w;

    if (!gowl_link_open(&link, data, error))
        return FALSE;

    if (scope == CLAWT_POINT_SCOPE_FOCUSED) {
        window = gowl_call(&link, "window.focused", NULL, NULL, error);
    } else {
        const gchar *id_text = clawt_point_settings_get_window_id(settings);
        gint64 id = 0;

        if (id_text == NULL ||
            !g_ascii_string_to_signed(id_text, 10, 1, G_MAXINT64, &id, NULL)) {
            gowl_link_close(&link);
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_INVALID_ARGUMENT,
                                "a window capture needs a window id from "
                                "the window list");
            return FALSE;
        }
        params = json_object_new();
        json_object_set_int_member(params, "id", id);
        window = gowl_call(&link, "window.get", params, NULL, error);
    }
    gowl_link_close(&link);
    if (window == NULL)
        return FALSE;

    w = JSON_NODE_HOLDS_OBJECT(window) ? json_node_get_object(window) : NULL;
    if (w == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            scope == CLAWT_POINT_SCOPE_FOCUSED
                                ? "no window has the keyboard"
                                : "there is no such window");
        return FALSE;
    }

    *state = target_from_window(w, context, scope);
    clawt_point_context_set_pointer(
        context, 0, 0,
        json_object_get_string_member_with_default(w, "monitor", NULL));
    return TRUE;
}

/*
 * A whole monitor.  There is no one window to ask the deny list about,
 * so every visible window on it is asked here, before anything is read:
 * a password manager in a corner of the screen refuses the whole
 * picture, naming itself.
 */
static gboolean
gowl_identify_screen(gpointer             data,
                     gpointer            *state,
                     ClawtPointContext   *context,
                     ClawtPointSettings  *settings,
                     GError             **error)
{
    GowlLink link;
    g_autoptr(JsonObject) params = json_object_new();
    g_autoptr(JsonObject) list_params = json_object_new();
    g_autoptr(JsonNode) monitor = NULL;
    g_autoptr(JsonNode) windows = NULL;
    const gchar *wanted = clawt_point_settings_get_monitor(settings);
    const gchar *name;
    g_autofree gchar *title = NULL;
    GowlTarget *target;
    JsonObject *m;
    guint i;

    if (!gowl_link_open(&link, data, error))
        return FALSE;

    json_object_set_string_member(params, "monitor",
                                  wanted != NULL ? wanted : "focused");
    monitor = gowl_call(&link, "monitor.get", params, NULL, error);
    m = (monitor != NULL && JSON_NODE_HOLDS_OBJECT(monitor))
            ? json_node_get_object(monitor) : NULL;
    name = m != NULL ? json_object_get_string_member_with_default(m, "name",
                                                                  NULL)
                     : NULL;
    if (name == NULL) {
        gowl_link_close(&link);
        if (error != NULL && *error == NULL)
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                                "gowl named no such monitor");
        return FALSE;
    }

    json_object_set_string_member(list_params, "monitor", name);
    json_object_set_boolean_member(list_params, "visible", TRUE);
    windows = gowl_call(&link, "windows.list", list_params, NULL, error);
    gowl_link_close(&link);
    if (windows == NULL || !JSON_NODE_HOLDS_ARRAY(windows)) {
        if (error != NULL && *error == NULL)
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                                "gowl did not list the windows on that "
                                "screen, so the deny list cannot be asked");
        return FALSE;
    }

    for (i = 0; i < json_array_get_length(json_node_get_array(windows)); i++) {
        JsonObject *w = json_array_get_object_element(
            json_node_get_array(windows), i);
        const gchar *app = w != NULL
            ? json_object_get_string_member_with_default(w, "app_id", NULL)
            : NULL;
        const gchar *wt = w != NULL
            ? json_object_get_string_member_with_default(w, "title", NULL)
            : NULL;
        g_autofree gchar *denied = clawt_point_settings_denies(settings, app,
                                                               wt);

        if (denied != NULL) {
            /* Anonymous, as the capture's own refusal is (VENTURE #866). */
            g_message("point: refused the screen: %s is on it and on the "
                      "deny list ('%s')", app != NULL ? app : wt, denied);
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_PERMISSION_DENIED,
                                "a window on the deny list is on screen; "
                                "the screen was not captured -- ask for "
                                "one window instead");
            return FALSE;
        }
    }

    target = g_new0(GowlTarget, 1);
    target->scope = CLAWT_POINT_SCOPE_SCREEN;
    target->monitor = g_strdup(name);
    *state = target;

    title = g_strdup_printf("screen %s", name);
    clawt_point_context_set_app_id(context, "screen");
    clawt_point_context_set_window_title(context, title);
    clawt_point_context_set_focused_only(context, FALSE);
    clawt_point_context_set_pointer(context, 0, 0, name);
    clawt_point_context_set_target(context, CLAWT_POINT_TARGET_REGION);
    return TRUE;
}

static gboolean
gowl_identify(gpointer             data,
              gpointer            *state,
              ClawtPointContext   *context,
              ClawtPointSettings  *settings,
              GCancellable        *cancellable,
              GError             **error)
{
    ClawtPointScope scope = clawt_point_settings_get_scope(settings);

    /* No default: a scope added later is a -Wswitch warning here. */
    switch (scope) {
    case CLAWT_POINT_SCOPE_POINTER:
        return gowl_identify_pointer(data, state, context, settings,
                                     cancellable, error);
    case CLAWT_POINT_SCOPE_FOCUSED:
    case CLAWT_POINT_SCOPE_WINDOW:
        return gowl_identify_window(data, state, context, settings, error);
    case CLAWT_POINT_SCOPE_SCREEN:
        return gowl_identify_screen(data, state, context, settings, error);
    }
    g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                        "unknown capture scope");
    return FALSE;
}

/*
 * A {x, y, width, height} member of @node in a picture @width x @height:
 * FALSE when it is missing, not whole numbers, empty, or not inside the
 * picture -- a box gowl could not have meant is no box at all.
 */
static gboolean
read_box(JsonNode *node, const gchar *member, gint width, gint height,
         gint *x, gint *y, gint *w, gint *h)
{
    JsonObject *o = (node != NULL && JSON_NODE_HOLDS_OBJECT(node))
        ? json_node_get_object(node) : NULL;
    JsonNode *n = o != NULL ? json_object_get_member(o, member) : NULL;
    JsonObject *b = (n != NULL && JSON_NODE_HOLDS_OBJECT(n))
        ? json_node_get_object(n) : NULL;
    const gchar *names[] = { "x", "y", "width", "height" };
    gint64 v[4];
    guint i;

    if (b == NULL)
        return FALSE;
    for (i = 0; i < G_N_ELEMENTS(names); i++) {
        JsonNode *e = json_object_get_member(b, names[i]);

        if (e == NULL || !JSON_NODE_HOLDS_VALUE(e) ||
            json_node_get_value_type(e) != G_TYPE_INT64)
            return FALSE;
        v[i] = json_node_get_int(e);
    }
    if (v[0] < 0 || v[1] < 0 || v[2] <= 0 || v[3] <= 0 ||
        v[0] + v[2] > width || v[1] + v[3] > height)
        return FALSE;
    *x = (gint)v[0];
    *y = (gint)v[1];
    *w = (gint)v[2];
    *h = (gint)v[3];
    return TRUE;
}

/* The window's picture, cropped around the pointer. */
static gboolean
gowl_picture(GowlLink            *link,
             GowlTarget          *target,
             ClawtPointContext   *context,
             ClawtPointSettings  *settings,
             GError             **error)
{
    g_autoptr(JsonObject) params = json_object_new();
    g_autoptr(JsonNode) shot = NULL;
    g_autoptr(GBytes) png = NULL;
    g_autoptr(GBytes) rgba = NULL;
    g_autoptr(GBytes) crop = NULL;
    g_autoptr(GBytes) out = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *contents = NULL;
    gsize length = 0;
    gint fd;
    gint shot_w = 0;
    gint shot_h = 0;
    gint content_x;
    gint content_y;
    gint content_w;
    gdouble scale;
    gdouble px;
    gdouble py;
    gboolean frame;
    gint box_x = 0;
    gint box_y = 0;
    gint box_w = 0;
    gint box_h = 0;
    gint want_w = 0;
    gint want_h = 0;
    gint cx;
    gint cy;
    gint cw;
    gint ch;

    /* A file of our own for gowl to write: the path is absolute, as
       window.screenshot requires, and removed whatever happens. */
    fd = g_file_open_tmp("clawt-point-XXXXXX.png", &path, error);
    if (fd < 0)
        return FALSE;
    g_close(fd, NULL);

    json_object_set_int_member(params, "id", target->window);
    json_object_set_string_member(params, "path", path);
    shot = gowl_call(link, "window.screenshot", params, NULL, error);
    if (shot != NULL)
        g_file_get_contents(path, &contents, &length, error);
    g_unlink(path);
    if (shot == NULL || contents == NULL)
        return FALSE;

    png = g_bytes_new_take(g_steal_pointer(&contents), length);
    rgba = clawt_point_image_decode_png(png, &shot_w, &shot_h, error);
    if (rgba == NULL)
        return FALSE;

    /*
     * The pointer in the picture's pixels.  gowl's geometry is the
     * window's outer box in layout pixels, border included; the picture
     * is its surface, in buffer pixels -- so take the border off and
     * scale by the picture's own width (a scaled output has more buffer
     * pixels than layout pixels).
     */
    content_x = target->x + target->border;
    content_y = target->y + target->border;
    content_w = target->width - 2 * target->border;
    if (content_w <= 0)
        content_w = shot_w;

    /*
     * Where the window's frame is in the picture.  A GTK window's buffer
     * carries its client-side shadow around the frame, so the picture is
     * larger than the window by the shadow -- twenty pixels a side -- and
     * mapping the pointer as if the picture began at the frame put the
     * crop, and the ring, that far up and to the left.  gowl 0.8.1 says
     * where the frame is (`content`); an older gowl does not, and the
     * whole picture is the best guess there is.
     */
    frame = read_box(shot, "content", shot_w, shot_h, &box_x, &box_y,
                     &box_w, &box_h);
    if (!frame) {
        box_x = 0;
        box_y = 0;
        box_w = shot_w;
        box_h = shot_h;
    }
    scale = (gdouble)box_w / (gdouble)content_w;
    px = box_x + (target->pointer_x - content_x) * scale;
    py = box_y + (target->pointer_y - content_y) * scale;

    /* The crop lies inside the frame: never into the shadow, never past
       the window into a neighbour. */
    clawt_point_settings_get_crop(settings, &want_w, &want_h);
    clawt_point_crop_rect(box_w, box_h, (gint)(px - box_x),
                          (gint)(py - box_y), (gint)(want_w * scale),
                          (gint)(want_h * scale), &cx, &cy, &cw, &ch);
    cx += box_x;
    cy += box_y;
    crop = clawt_point_image_crop(rgba, shot_w, shot_h, cx, cy, cw, ch);
    out = clawt_point_image_encode_png(crop, cw, ch, error);
    if (out == NULL)
        return FALSE;
    clawt_point_context_set_image(context, out);
    clawt_point_mark_pointer(context, cw, ch, px - cx, py - cy);
    return TRUE;
}


/*
 * A whole window (its frame, out of the shadow) or a whole monitor,
 * scaled to fit: remote view's screenshot.  gowl writes the picture to
 * a file of ours, which goes whatever happens.
 */
static gboolean
gowl_picture_whole(GowlLink            *link,
                   GowlTarget          *target,
                   ClawtPointContext   *context,
                   GError             **error)
{
    g_autoptr(JsonObject) params = json_object_new();
    g_autoptr(JsonNode) shot = NULL;
    g_autoptr(GBytes) png = NULL;
    g_autoptr(GBytes) rgba = NULL;
    g_autoptr(GBytes) crop = NULL;
    g_autoptr(GBytes) out = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *contents = NULL;
    gsize length = 0;
    gint fd;
    gint shot_w = 0;
    gint shot_h = 0;
    gint bx = 0;
    gint by = 0;
    gint bw = 0;
    gint bh = 0;

    fd = g_file_open_tmp("clawt-view-XXXXXX.png", &path, error);
    if (fd < 0)
        return FALSE;
    g_close(fd, NULL);

    json_object_set_string_member(params, "path", path);
    if (target->scope == CLAWT_POINT_SCOPE_SCREEN) {
        json_object_set_string_member(params, "monitor", target->monitor);
        shot = gowl_call(link, "monitor.screenshot", params, NULL, error);
    } else {
        json_object_set_int_member(params, "id", target->window);
        shot = gowl_call(link, "window.screenshot", params, NULL, error);
    }
    if (shot != NULL)
        g_file_get_contents(path, &contents, &length, error);
    g_unlink(path);
    if (shot == NULL || contents == NULL)
        return FALSE;

    png = g_bytes_new_take(g_steal_pointer(&contents), length);
    rgba = clawt_point_image_decode_png(png, &shot_w, &shot_h, error);
    if (rgba == NULL)
        return FALSE;

    /* A window's frame without its client-side shadow, when gowl says
       where the frame is; otherwise, and for a screen, all of it. */
    if (target->scope != CLAWT_POINT_SCOPE_SCREEN &&
        read_box(shot, "content", shot_w, shot_h, &bx, &by, &bw, &bh)) {
        crop = clawt_point_image_crop(rgba, shot_w, shot_h, bx, by, bw, bh);
    } else {
        crop = g_bytes_ref(rgba);
        bw = shot_w;
        bh = shot_h;
    }

    out = clawt_point_image_encode_png_fit(crop, bw, bh,
                                           CLAWT_POINT_FIT_LONGEST, NULL,
                                           NULL, error);
    if (out == NULL)
        return FALSE;
    clawt_point_context_set_image(context, out);
    return TRUE;
}

/* The field's selection, through window.selection.  Only the focused
   window has a field to read (text input reaches no other). */
static void
gowl_selection(GowlLink           *link,
               GowlTarget         *target,
               ClawtPointContext  *context)
{
    g_autoptr(JsonObject) params = json_object_new();
    g_autoptr(JsonNode) result = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *status;
    JsonObject *o;
    gint code = 0;

    if (!target->focused) {
        clawt_point_context_add_note(context,
            "the window under the pointer does not have the keyboard, so "
            "its selection could not be read");
        return;
    }
    json_object_set_int_member(params, "id", target->window);
    result = gowl_call(link, "window.selection", params, &code, &error);
    if (result == NULL) {
        g_autofree gchar *why = NULL;

        if (code == GOWL_RPC_METHOD_NOT_FOUND)
            why = g_strdup("this gowl cannot read a field's selection "
                           "(0.7.1 and later can)");
        else if (code == GOWL_RPC_REFUSED)
            /* The refusal's own words say why: a password field, cmacs's
               deny list or redaction rules. */
            why = g_strdup_printf("the selection was not read: %s",
                                  error->message);
        else
            why = g_strdup("the selection could not be read");
        clawt_point_context_add_note(context, why);
        return;
    }

    o = JSON_NODE_HOLDS_OBJECT(result) ? json_node_get_object(result) : NULL;
    status = o != NULL ? json_object_get_string_member_with_default(
                             o, "status", "") : "";
    if (g_strcmp0(status, "selection") == 0) {
        clawt_point_context_set_selected_text(
            context, json_object_get_string_member_with_default(o, "text",
                                                                NULL));
        clawt_point_context_set_target(context, CLAWT_POINT_TARGET_SELECTION);
        {
            JsonNode *c = json_object_get_member(o, "complete");

            if (c != NULL && JSON_NODE_HOLDS_VALUE(c) &&
                json_node_get_value_type(c) == G_TYPE_BOOLEAN &&
                !json_node_get_boolean(c))
                clawt_point_context_add_note(context,
                    "the field is longer than the application reports, so "
                    "the selection may be cut at its edge");
        }
    } else if (g_strcmp0(status, "no_selection") == 0 ||
               g_strcmp0(status, "no_text") == 0) {
        clawt_point_context_set_target(context, CLAWT_POINT_TARGET_FIELD);
    }
}

static gboolean
gowl_capture(gpointer             data,
             gpointer             state,
             ClawtPointContext   *context,
             ClawtPointSettings  *settings,
             gboolean             want_image,
             GCancellable        *cancellable,
             GError             **error)
{
    GowlTarget *target = state;
    GowlLink link;
    gboolean ok = TRUE;

    (void)cancellable;
    if (!gowl_link_open(&link, data, error))
        return FALSE;
    if (want_image)
        ok = target->scope == CLAWT_POINT_SCOPE_POINTER
                 ? gowl_picture(&link, target, context, settings, error)
                 : gowl_picture_whole(&link, target, context, error);
    /* A screen is not a field; there is no selection to read in it. */
    if (ok && target->scope != CLAWT_POINT_SCOPE_SCREEN)
        gowl_selection(&link, target, context);
    gowl_link_close(&link);
    return ok;
}

static const ClawtPointBackendVTable gowl_vtable = {
    CLAWT_POINT_BACKEND_GOWL,
    gowl_identify,
    gowl_capture,
    gowl_target_free,
    g_free,
};

const ClawtPointBackendVTable *
clawt_point_gowl_backend(void)
{
    return &gowl_vtable;
}


/* ── Keeping the bubble on top ──────────────────────────────────────── */

typedef struct {
    gchar *socket_path;
    gchar *title;
    gint   width;
    gint   height;
} KeepOnTop;

static void
keep_on_top_free(gpointer p)
{
    KeepOnTop *k = p;

    g_free(k->socket_path);
    g_free(k->title);
    g_free(k);
}

/* One call with an `id` and a few members; the reply is discarded. */
static gboolean
gowl_call_on_window(GowlLink     *link,
                    const gchar  *method,
                    gint64        window,
                    const gchar  *member,
                    JsonNode     *value,
                    gint         *rpc_code,
                    GError      **error)
{
    g_autoptr(JsonObject) params = json_object_new();
    g_autoptr(JsonNode) reply = NULL;

    json_object_set_int_member(params, "id", window);
    if (member != NULL)
        json_object_set_member(params, member, value);
    reply = gowl_call(link, method, params, rpc_code, error);
    return reply != NULL;
}

/* This process's mapped window titled exactly @title, or -1.  The title
   filter is a substring match and `mine` is the caller's process tree,
   so a child's window with a longer title is passed over. */
static gint64
find_own_window(GowlLink *link, const gchar *title, GError **error)
{
    g_autoptr(JsonObject) params = json_object_new();
    g_autoptr(JsonNode) reply = NULL;
    JsonArray *windows;
    guint i;

    json_object_set_boolean_member(params, "mine", TRUE);
    json_object_set_string_member(params, "title", title);
    reply = gowl_call(link, "windows.list", params, NULL, error);
    if (reply == NULL)
        return -2;
    if (!JSON_NODE_HOLDS_ARRAY(reply))
        return -1;
    windows = json_node_get_array(reply);
    for (i = 0; i < json_array_get_length(windows); i++) {
        JsonNode *n = json_array_get_element(windows, i);
        JsonObject *w = JSON_NODE_HOLDS_OBJECT(n) ? json_node_get_object(n)
                                                  : NULL;
        JsonNode *id;

        if (w == NULL || g_strcmp0(clawt_ipc_payload_string(w, "title"),
                                   title) != 0)
            continue;
        id = json_object_get_member(w, "id");
        if (id != NULL && JSON_NODE_HOLDS_VALUE(id) &&
            json_node_get_value_type(id) == G_TYPE_INT64)
            return json_node_get_int(id);
    }
    return -1;
}

static void
keep_on_top_thread(GTask        *task,
                   gpointer      source,
                   gpointer      data,
                   GCancellable *cancellable)
{
    KeepOnTop *k = data;
    GowlLink link;
    g_autoptr(GError) error = NULL;
    gint64 deadline;
    gint64 window = -1;
    gint code = 0;

    (void)source;
    if (!gowl_link_open(&link, k->socket_path, &error)) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
                                "%s", error->message);
        return;
    }

    /* The window is listed once it maps; ask until it is, a few times a
       second, giving up with the cancellable or the deadline.  The wait
       is a condition-variable timeout on the cancellable rather than a
       sleep, so cancelling ends it at once. */
    deadline = g_get_monotonic_time() +
               (gint64)CLAWT_POINT_KEEP_ON_TOP_WAIT_MS * 1000;
    for (;;) {
        window = find_own_window(&link, k->title, &error);
        if (window == -2) {
            gowl_link_close(&link);
            g_task_return_error(task, g_steal_pointer(&error));
            return;
        }
        if (window >= 0 || g_get_monotonic_time() >= deadline ||
            g_cancellable_is_cancelled(cancellable))
            break;
        {
            GPollFD fd;
            gboolean have_fd = g_cancellable_make_pollfd(cancellable, &fd);

            if (have_fd) {
                g_poll(&fd, 1, 50);
                g_cancellable_release_fd(cancellable);
            } else {
                g_usleep(50 * 1000);
            }
        }
    }
    if (g_task_return_error_if_cancelled(task)) {
        gowl_link_close(&link);
        return;
    }
    if (window < 0) {
        gowl_link_close(&link);
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                                "no window of ours titled \"%s\" appeared "
                                "in gowl within %d ms", k->title,
                                CLAWT_POINT_KEEP_ON_TOP_WAIT_MS);
        return;
    }

    /* Floated at the bubble's own size and centred: a tiled bubble would
       take half the screen from whatever it is asking about. */
    {
        g_autoptr(JsonObject) params = json_object_new();
        g_autoptr(JsonNode) reply = NULL;

        json_object_set_int_member(params, "id", window);
        json_object_set_int_member(params, "width", k->width);
        json_object_set_int_member(params, "height", k->height);
        reply = gowl_call(&link, "window.center", params, NULL, &error);
        if (reply == NULL) {
            gowl_link_close(&link);
            g_task_return_error(task, g_steal_pointer(&error));
            return;
        }
    }
    /* Above every other floating window, so focusing the window it is
       about cannot cover it.  gowl before 0.8.0 has no such state: the
       bubble then floats and is pinned, which is the most it can do. */
    if (!gowl_call_on_window(&link, "window.set_above", window, "value",
                             json_node_init_boolean(json_node_alloc(), TRUE),
                             &code, &error)) {
        if (code != GOWL_RPC_METHOD_NOT_FOUND) {
            gowl_link_close(&link);
            g_task_return_error(task, g_steal_pointer(&error));
            return;
        }
        g_info("Point and Chat: this gowl has no window.set_above (0.8.0); "
               "the bubble floats but another floating window can cover it");
        g_clear_error(&error);
    }
    /* On every tag, so following another application to its tag does not
       leave the bubble behind. */
    if (!gowl_call_on_window(&link, "window.set_sticky", window, "value",
                             json_node_init_boolean(json_node_alloc(), TRUE),
                             NULL, &error)) {
        gowl_link_close(&link);
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }
    gowl_link_close(&link);
    g_task_return_boolean(task, TRUE);
}

void
clawt_point_gowl_keep_on_top_async(const gchar         *socket_path,
                                   const gchar         *title,
                                   gint                 width,
                                   gint                 height,
                                   GCancellable        *cancellable,
                                   GAsyncReadyCallback  callback,
                                   gpointer             user_data)
{
    g_autoptr(GTask) task = NULL;
    KeepOnTop *k;

    g_return_if_fail(title != NULL);

    k = g_new0(KeepOnTop, 1);
    k->socket_path = g_strdup(socket_path);
    k->title = g_strdup(title);
    k->width = CLAMP(width, 64, 4096);
    k->height = CLAMP(height, 64, 4096);
    task = g_task_new(NULL, cancellable, callback, user_data);
    g_task_set_source_tag(task, clawt_point_gowl_keep_on_top_async);
    g_task_set_task_data(task, k, keep_on_top_free);
    g_task_run_in_thread(task, keep_on_top_thread);
}

gboolean
clawt_point_gowl_keep_on_top_finish(GAsyncResult  *result,
                                    GError       **error)
{
    g_return_val_if_fail(g_task_is_valid(result, NULL), FALSE);

    return g_task_propagate_boolean(G_TASK(result), error);
}


/* ── The window list (remote view's view_windows) ─────────────────────── */

/*
 * Every window gowl knows, with the deny list applied to each: a denied
 * window is listed as there, by id, with its name and title withheld --
 * the agent learns that something private is open, not what.  Plus each
 * monitor's tags, so "which workspace" has an answer.  Blocking: the
 * caller is a worker thread.
 */
JsonNode *
clawt_point_gowl_list_windows(const gchar         *socket_path,
                              ClawtPointSettings  *settings,
                              GError             **error)
{
    GowlLink link;
    g_autoptr(JsonNode) windows = NULL;
    g_autoptr(JsonNode) monitors = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    guint i;

    if (!gowl_link_open(&link, socket_path, error))
        return NULL;
    windows = gowl_call(&link, "windows.list", NULL, NULL, error);
    if (windows != NULL)
        monitors = gowl_call(&link, "monitors.list", NULL, NULL, NULL);
    gowl_link_close(&link);
    if (windows == NULL || !JSON_NODE_HOLDS_ARRAY(windows)) {
        if (error != NULL && *error == NULL)
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                                "gowl's windows.list answered with no list");
        return NULL;
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "backend");
    json_builder_add_string_value(builder, "gowl");
    json_builder_set_member_name(builder, "windows");
    json_builder_begin_array(builder);
    for (i = 0; i < json_array_get_length(json_node_get_array(windows)); i++) {
        JsonObject *w = json_array_get_object_element(
            json_node_get_array(windows), i);
        const gchar *app;
        const gchar *title;
        g_autofree gchar *denied = NULL;
        gdouble id = 0.0;

        if (w == NULL || !read_number(w, "id", &id))
            continue;
        app = json_object_get_string_member_with_default(w, "app_id", NULL);
        title = json_object_get_string_member_with_default(w, "title", NULL);
        denied = clawt_point_settings_denies(settings, app, title);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "id");
        json_builder_add_int_value(builder, (gint64)id);
        if (denied != NULL) {
            json_builder_set_member_name(builder, "private");
            json_builder_add_boolean_value(builder, TRUE);
        } else {
            json_builder_set_member_name(builder, "app_id");
            json_builder_add_string_value(builder, app != NULL ? app : "");
            json_builder_set_member_name(builder, "title");
            json_builder_add_string_value(builder, title != NULL ? title : "");
        }
        json_builder_set_member_name(builder, "monitor");
        json_builder_add_string_value(builder,
            json_object_get_string_member_with_default(w, "monitor", ""));
        json_builder_set_member_name(builder, "focused");
        json_builder_add_boolean_value(builder,
            json_object_get_boolean_member_with_default(w, "focused", FALSE));
        json_builder_set_member_name(builder, "visible");
        json_builder_add_boolean_value(builder,
            json_object_get_boolean_member_with_default(w, "visible", TRUE));
        if (json_object_has_member(w, "tags")) {
            json_builder_set_member_name(builder, "tags");
            json_builder_add_value(builder,
                                   json_node_copy(json_object_get_member(w, "tags")));
        }
        json_builder_end_object(builder);
    }
    json_builder_end_array(builder);

    json_builder_set_member_name(builder, "monitors");
    json_builder_begin_array(builder);
    for (i = 0; monitors != NULL && JSON_NODE_HOLDS_ARRAY(monitors) &&
                i < json_array_get_length(json_node_get_array(monitors)); i++) {
        JsonObject *m = json_array_get_object_element(
            json_node_get_array(monitors), i);

        if (m == NULL)
            continue;
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "name");
        json_builder_add_string_value(builder,
            json_object_get_string_member_with_default(m, "name", ""));
        json_builder_set_member_name(builder, "focused");
        json_builder_add_boolean_value(builder,
            json_object_get_boolean_member_with_default(m, "focused", FALSE));
        if (json_object_has_member(m, "tags")) {
            json_builder_set_member_name(builder, "tags");
            json_builder_add_value(builder,
                                   json_node_copy(json_object_get_member(m, "tags")));
        }
        json_builder_end_object(builder);
    }
    json_builder_end_array(builder);
    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}
