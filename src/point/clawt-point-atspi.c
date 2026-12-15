/*
 * clawt-point-atspi.c - Point and Chat: the accessibility bus, raw
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.  See clawt-point-private.h.
 *
 * AT-SPI spoken over plain GDBus rather than through libatspi, so
 * libclawt (which the daemon links) gains no library for it.  What is
 * used is small: the registry's applications, each one's windows and
 * their state bits, the focused element's Text interface, and the
 * Component interface's element-at-point.
 *
 * Without a shell extension GNOME does not say which window is under
 * the pointer, so this answers for the *active* window -- the focused
 * one -- and the backend says so ("focused: X").
 */

#include "clawtilla.h"
#include "point/clawt-point-capture.h"
#include "point/clawt-point-private.h"

#include <string.h>

/* AT-SPI's state bits (atspi-constants.h, AtspiStateType). */
#define ATSPI_STATE_ACTIVE   (1)
#define ATSPI_STATE_FOCUSED  (12)
#define ATSPI_STATE_SHOWING  (25)

/* How much of a tree is walked looking for the focused element: an
   application with thousands of nodes (a browser) is not walked whole
   on a key press. */
#define ATSPI_MAX_NODES      (400)

/* One call's own timeout; the walk as a whole has a deadline too. */
#define ATSPI_CALL_MS        (1000)

#define ATSPI_ACCESSIBLE     "org.a11y.atspi.Accessible"
#define ATSPI_TEXT           "org.a11y.atspi.Text"
#define ATSPI_COMPONENT      "org.a11y.atspi.Component"
#define ATSPI_ROOT           "/org/a11y/atspi/accessible/root"
#define ATSPI_NULL_PATH      "/org/a11y/atspi/null"

typedef struct {
    gchar *bus;
    gchar *path;
} Ref;

static void
ref_clear(Ref *r)
{
    g_clear_pointer(&r->bus, g_free);
    g_clear_pointer(&r->path, g_free);
}

void
clawt_point_atspi_focus_clear(ClawtPointAtspiFocus *focus)
{
    g_clear_pointer(&focus->app_name, g_free);
    g_clear_pointer(&focus->window_title, g_free);
    g_clear_pointer(&focus->selected_text, g_free);
    g_clear_pointer(&focus->element_text, g_free);
    g_clear_pointer(&focus->element_role, g_free);
    g_clear_pointer(&focus->note, g_free);
    focus->focused_is_text = FALSE;
}

GDBusConnection *
clawt_point_atspi_open(GDBusConnection  *session,
                       GCancellable     *cancellable,
                       GError          **error)
{
    g_autoptr(GVariant) reply = NULL;
    const gchar *address = NULL;
    GDBusConnection *a11y;

    /* Never auto-started.  GNOME and KDE start the accessibility bus with
       the session (at-spi-dbus-bus.service), and an application joins
       it when it starts: one launched here, late, would hold none of
       the windows already open, and would make every application
       started afterwards pay for accessibility nobody asked for.  A
       session without it says so, and the person can pick instead. */
    reply = g_dbus_connection_call_sync(session, "org.a11y.Bus",
                                        "/org/a11y/bus", "org.a11y.Bus",
                                        "GetAddress", NULL,
                                        G_VARIANT_TYPE("(s)"),
                                        G_DBUS_CALL_FLAGS_NO_AUTO_START,
                                        ATSPI_CALL_MS, cancellable, error);
    if (reply == NULL) {
        g_prefix_error(error, "the desktop's accessibility bus is not "
                              "running: ");
        return NULL;
    }
    g_variant_get(reply, "(&s)", &address);
    a11y = g_dbus_connection_new_for_address_sync(
        address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, cancellable, error);
    if (a11y == NULL)
        g_prefix_error(error, "could not reach the accessibility bus: ");
    return a11y;
}

/* ── One call each ───────────────────────────────────────────────────── */

typedef struct {
    GDBusConnection *bus;
    GCancellable    *cancellable;
    gint64           deadline;     /* monotonic µs */
    guint            visited;
} Walk;

static gboolean
walk_expired(Walk *w)
{
    return g_get_monotonic_time() > w->deadline ||
           (w->cancellable != NULL &&
            g_cancellable_is_cancelled(w->cancellable));
}

static GVariant *
call(Walk *w, const Ref *r, const gchar *iface, const gchar *method,
     GVariant *args, const gchar *reply_type)
{
    return g_dbus_connection_call_sync(w->bus, r->bus, r->path, iface,
                                       method, args,
                                       G_VARIANT_TYPE(reply_type),
                                       G_DBUS_CALL_FLAGS_NO_AUTO_START,
                                       ATSPI_CALL_MS, w->cancellable, NULL);
}

/* The children of @r, as refs; an empty array when it has none or
   would not say. */
static GArray *
children(Walk *w, const Ref *r)
{
    g_autoptr(GVariant) reply = call(w, r, ATSPI_ACCESSIBLE, "GetChildren",
                                     NULL, "(a(so))");
    GArray *out = g_array_new(FALSE, TRUE, sizeof(Ref));
    GVariantIter *iter = NULL;
    const gchar *bus;
    const gchar *path;

    g_array_set_clear_func(out, (GDestroyNotify)ref_clear);
    if (reply == NULL)
        return out;
    g_variant_get(reply, "(a(so))", &iter);
    while (g_variant_iter_next(iter, "(&s&o)", &bus, &path)) {
        Ref child;

        if (g_strcmp0(path, ATSPI_NULL_PATH) == 0)
            continue;
        child.bus = g_strdup(bus);
        child.path = g_strdup(path);
        g_array_append_val(out, child);
    }
    g_variant_iter_free(iter);
    return out;
}

/* @r's state bit @bit; FALSE when it would not say. */
static gboolean
has_state(Walk *w, const Ref *r, guint bit)
{
    g_autoptr(GVariant) reply = call(w, r, ATSPI_ACCESSIBLE, "GetState",
                                     NULL, "(au)");
    g_autoptr(GVariant) words = NULL;
    gsize n = 0;
    const guint32 *bits;

    if (reply == NULL)
        return FALSE;
    words = g_variant_get_child_value(reply, 0);
    bits = g_variant_get_fixed_array(words, &n, sizeof(guint32));
    return bit / 32 < n && (bits[bit / 32] & (1u << (bit % 32))) != 0;
}

static gchar *
name_of(Walk *w, const Ref *r)
{
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
        w->bus, r->bus, r->path, "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", ATSPI_ACCESSIBLE, "Name"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NO_AUTO_START,
        ATSPI_CALL_MS, w->cancellable, NULL);
    g_autoptr(GVariant) value = NULL;

    if (reply == NULL)
        return NULL;
    g_variant_get(reply, "(v)", &value);
    if (!g_variant_is_of_type(value, G_VARIANT_TYPE_STRING))
        return NULL;
    return g_strdup(g_variant_get_string(value, NULL));
}

static gchar *
role_of(Walk *w, const Ref *r)
{
    g_autoptr(GVariant) reply = call(w, r, ATSPI_ACCESSIBLE, "GetRoleName",
                                     NULL, "(s)");
    const gchar *s = NULL;

    if (reply == NULL)
        return NULL;
    g_variant_get(reply, "(&s)", &s);
    return g_strdup(s);
}

static gboolean
implements(Walk *w, const Ref *r, const gchar *iface)
{
    g_autoptr(GVariant) reply = call(w, r, ATSPI_ACCESSIBLE, "GetInterfaces",
                                     NULL, "(as)");
    g_autofree const gchar **names = NULL;
    gboolean found = FALSE;
    guint i;

    if (reply == NULL)
        return FALSE;
    {
        g_autoptr(GVariant) list = g_variant_get_child_value(reply, 0);

        names = g_variant_get_strv(list, NULL);
        for (i = 0; names[i] != NULL; i++)
            if (g_strcmp0(names[i], iface) == 0)
                found = TRUE;
    }
    return found;
}

/* The first selection of a Text element, or NULL for none. */
static gchar *
selection_of(Walk *w, const Ref *r)
{
    g_autoptr(GVariant) count = call(w, r, ATSPI_TEXT, "GetNSelections",
                                     NULL, "(i)");
    g_autoptr(GVariant) range = NULL;
    g_autoptr(GVariant) text = NULL;
    gint n = 0;
    gint start = 0;
    gint end = 0;
    const gchar *s = NULL;

    if (count == NULL)
        return NULL;
    g_variant_get(count, "(i)", &n);
    if (n <= 0)
        return NULL;
    range = call(w, r, ATSPI_TEXT, "GetSelection", g_variant_new("(i)", 0),
                 "(ii)");
    if (range == NULL)
        return NULL;
    g_variant_get(range, "(ii)", &start, &end);
    if (end <= start)
        return NULL;
    text = call(w, r, ATSPI_TEXT, "GetText",
                g_variant_new("(ii)", start, end), "(s)");
    if (text == NULL)
        return NULL;
    g_variant_get(text, "(&s)", &s);
    return s != NULL && *s != '\0' ? g_strdup(s) : NULL;
}

/* ── The walk ────────────────────────────────────────────────────────── */

/* The active window among @app's children, or FALSE. */
static gboolean
active_window(Walk *w, const Ref *app, Ref *out)
{
    g_autoptr(GArray) frames = children(w, app);
    guint i;

    for (i = 0; i < frames->len && !walk_expired(w); i++) {
        Ref *f = &g_array_index(frames, Ref, i);

        if (has_state(w, f, ATSPI_STATE_ACTIVE)) {
            out->bus = g_strdup(f->bus);
            out->path = g_strdup(f->path);
            return TRUE;
        }
    }
    return FALSE;
}

/* The focused element under @root, breadth first and bounded. */
static gboolean
focused_under(Walk *w, const Ref *root, Ref *out)
{
    GQueue queue = G_QUEUE_INIT;
    gboolean found = FALSE;
    Ref *first = g_new0(Ref, 1);

    first->bus = g_strdup(root->bus);
    first->path = g_strdup(root->path);
    g_queue_push_tail(&queue, first);

    while (!g_queue_is_empty(&queue) && !found &&
           w->visited < ATSPI_MAX_NODES && !walk_expired(w)) {
        Ref *r = g_queue_pop_head(&queue);

        w->visited++;
        if (r != first && has_state(w, r, ATSPI_STATE_FOCUSED)) {
            out->bus = g_steal_pointer(&r->bus);
            out->path = g_steal_pointer(&r->path);
            found = TRUE;
        } else {
            g_autoptr(GArray) kids = children(w, r);
            guint i;

            for (i = 0; i < kids->len; i++) {
                Ref *k = &g_array_index(kids, Ref, i);
                Ref *copy = g_new0(Ref, 1);

                copy->bus = g_strdup(k->bus);
                copy->path = g_strdup(k->path);
                g_queue_push_tail(&queue, copy);
            }
        }
        ref_clear(r);
        g_free(r);
    }
    while (!g_queue_is_empty(&queue)) {
        Ref *r = g_queue_pop_head(&queue);

        ref_clear(r);
        g_free(r);
    }
    return found;
}

gboolean
clawt_point_atspi_focus(GDBusConnection       *a11y,
                        const gchar           *registry,
                        gboolean               read_text,
                        gboolean               have_pointer,
                        gint                   pointer_x,
                        gint                   pointer_y,
                        ClawtPointAtspiFocus  *out,
                        GCancellable          *cancellable,
                        GError               **error)
{
    Walk w = { a11y, cancellable,
               g_get_monotonic_time() +
               (gint64)CLAWT_POINT_CAPTURE_TIMEOUT_MS * 1000, 0 };
    Ref root = { (gchar *)(registry != NULL ? registry
                                            : "org.a11y.atspi.Registry"),
                 (gchar *)ATSPI_ROOT };
    g_autoptr(GArray) apps = NULL;
    Ref window = { NULL, NULL };
    Ref app_ref = { NULL, NULL };
    guint i;

    memset(out, 0, sizeof *out);
    apps = children(&w, &root);
    for (i = 0; i < apps->len && window.path == NULL && !walk_expired(&w);
         i++) {
        Ref *app = &g_array_index(apps, Ref, i);

        if (active_window(&w, app, &window)) {
            app_ref.bus = g_strdup(app->bus);
            app_ref.path = g_strdup(app->path);
        }
    }
    if (window.path == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            apps->len == 0
                            ? "no application is on the accessibility bus"
                            : "no window is active on the accessibility bus");
        return FALSE;
    }
    out->app_name = name_of(&w, &app_ref);
    out->window_title = name_of(&w, &window);

    if (read_text) {
        Ref focused = { NULL, NULL };

        if (focused_under(&w, &window, &focused)) {
            if (implements(&w, &focused, ATSPI_TEXT)) {
                out->focused_is_text = TRUE;
                out->selected_text = selection_of(&w, &focused);
            }
            ref_clear(&focused);
        } else if (w.visited >= ATSPI_MAX_NODES || walk_expired(&w)) {
            out->note = g_strdup_printf(
                "the window's accessibility tree is too large to search "
                "for the focused element (stopped after %u elements)",
                w.visited);
        }

        /* Best effort, and only with a pointer to ask about: Wayland
           does not promise that screen coordinates mean anything to a
           client, so a miss is not an error. */
        if (have_pointer && !walk_expired(&w) &&
            implements(&w, &window, ATSPI_COMPONENT)) {
            g_autoptr(GVariant) hit = call(
                &w, &window, ATSPI_COMPONENT, "GetAccessibleAtPoint",
                g_variant_new("(iiu)", pointer_x, pointer_y, 0u), "((so))");

            if (hit != NULL) {
                const gchar *bus = NULL;
                const gchar *path = NULL;

                g_variant_get(hit, "((&s&o))", &bus, &path);
                if (g_strcmp0(path, ATSPI_NULL_PATH) != 0) {
                    Ref e = { (gchar *)bus, (gchar *)path };

                    out->element_text = name_of(&w, &e);
                    out->element_role = role_of(&w, &e);
                    if (out->element_text != NULL &&
                        *out->element_text == '\0')
                        g_clear_pointer(&out->element_text, g_free);
                }
            }
        }
    }
    ref_clear(&window);
    ref_clear(&app_ref);
    return TRUE;
}
