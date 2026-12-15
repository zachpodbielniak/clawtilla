/*
 * clawt-point-shortcut.c - Point and Chat's key, through the portal
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.  See clawt-point-shortcut.h.
 *
 * Two portal requests, each answered by a Request object's Response
 * signal: CreateSession, then BindShortcuts.  Each is a step of one
 * GTask, driven by callbacks on the caller's main context; the Response
 * subscription is made before the call, because a fast portal answers
 * before a slow caller would have listened.
 */

#include "clawtilla.h"
#include "point/clawt-point-shortcut.h"

#include <string.h>

#define PORTAL_BUS   "org.freedesktop.portal.Desktop"
#define PORTAL_PATH  "/org/freedesktop/portal/desktop"
#define PORTAL_GS    "org.freedesktop.portal.GlobalShortcuts"

struct _ClawtPointShortcut {
    GObject          parent_instance;
    GDBusConnection *bus;
    gchar           *session;
    guint            activated_sub;
    gboolean         bound;
};

G_DEFINE_FINAL_TYPE(ClawtPointShortcut, clawt_point_shortcut, G_TYPE_OBJECT)

enum {
    SIGNAL_ACTIVATED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

typedef enum {
    STEP_CREATE_SESSION = 0,
    STEP_BIND
} BindStep;

typedef struct {
    gchar    *description;
    gchar    *trigger;
    guint     response_sub;
    BindStep  step;
} BindJob;

static void
bind_job_free(gpointer p)
{
    BindJob *job = p;

    g_free(job->description);
    g_free(job->trigger);
    g_free(job);
}

static void
clawt_point_shortcut_dispose(GObject *object)
{
    ClawtPointShortcut *self = CLAWT_POINT_SHORTCUT(object);

    if (self->bus != NULL && self->activated_sub != 0)
        g_dbus_connection_signal_unsubscribe(self->bus, self->activated_sub);
    self->activated_sub = 0;
    /* Closing the session gives the key back to the desktop. */
    if (self->bus != NULL && self->session != NULL)
        g_dbus_connection_call(self->bus, PORTAL_BUS, self->session,
                               "org.freedesktop.portal.Session", "Close",
                               NULL, NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL,
                               NULL, NULL);
    g_clear_object(&self->bus);
    G_OBJECT_CLASS(clawt_point_shortcut_parent_class)->dispose(object);
}

static void
clawt_point_shortcut_finalize(GObject *object)
{
    ClawtPointShortcut *self = CLAWT_POINT_SHORTCUT(object);

    g_free(self->session);
    G_OBJECT_CLASS(clawt_point_shortcut_parent_class)->finalize(object);
}

static void
clawt_point_shortcut_class_init(ClawtPointShortcutClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = clawt_point_shortcut_dispose;
    object_class->finalize = clawt_point_shortcut_finalize;

    /**
     * ClawtPointShortcut::activated:
     * @self: the shortcut
     *
     * The person pressed the Point and Chat key.  Emitted on the main
     * context the shortcut was bound from.
     */
    signals[SIGNAL_ACTIVATED] =
        g_signal_new("activated", G_TYPE_FROM_CLASS(klass),
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                     G_TYPE_NONE, 0);
}

static void
clawt_point_shortcut_init(ClawtPointShortcut *self)
{
    (void)self;
}

ClawtPointShortcut *
clawt_point_shortcut_new(void)
{
    return g_object_new(CLAWT_TYPE_POINT_SHORTCUT, NULL);
}

gboolean
clawt_point_shortcut_is_bound(ClawtPointShortcut *self)
{
    g_return_val_if_fail(CLAWT_IS_POINT_SHORTCUT(self), FALSE);

    return self->bound;
}

/* ── Activated ───────────────────────────────────────────────────────── */

static void
on_activated(GDBusConnection *connection,
             const gchar     *sender,
             const gchar     *path,
             const gchar     *interface,
             const gchar     *signal,
             GVariant        *parameters,
             gpointer         user_data)
{
    ClawtPointShortcut *self = user_data;
    const gchar *session = NULL;
    const gchar *id = NULL;

    (void)connection; (void)sender; (void)path; (void)interface;
    (void)signal;
    if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE("(osta{sv})")))
        return;
    g_variant_get(parameters, "(&o&st@a{sv})", &session, &id, NULL, NULL);
    /* Ours: this session, this shortcut. */
    if (g_strcmp0(session, self->session) == 0 &&
        g_strcmp0(id, CLAWT_POINT_SHORTCUT_ID) == 0)
        g_signal_emit(self, signals[SIGNAL_ACTIVATED], 0);
}

/* ── The two requests ────────────────────────────────────────────────── */

static void request_step(GTask *task);

/* A call the portal refused before any dialog: a desktop without the
   interface is "not supported", which a client answers with the
   fallback, not with an error. */
static void
fail_call(GTask *task, GError *error)
{
    if (g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN) ||
        g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_INTERFACE) ||
        g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD) ||
        g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_OBJECT) ||
        g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER))
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                                "this desktop has no GlobalShortcuts portal: "
                                "%s", error->message);
    else
        g_task_return_error(task, g_error_copy(error));
}

static void
on_response(GDBusConnection *connection,
            const gchar     *sender,
            const gchar     *path,
            const gchar     *interface,
            const gchar     *signal,
            GVariant        *parameters,
            gpointer         user_data)
{
    GTask *task = user_data;
    ClawtPointShortcut *self = g_task_get_source_object(task);
    BindJob *job = g_task_get_task_data(task);
    g_autoptr(GVariant) results = NULL;
    guint32 response = 2;

    (void)connection; (void)sender; (void)path; (void)interface;
    (void)signal;
    if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE("(ua{sv})")))
        return;
    g_dbus_connection_signal_unsubscribe(self->bus, job->response_sub);
    job->response_sub = 0;
    g_variant_get(parameters, "(u@a{sv})", &response, &results);

    if (response != 0) {
        g_task_return_new_error(task, CLAWT_ERROR,
                                CLAWT_ERROR_PERMISSION_DENIED,
                                response == 1
                                ? "the shortcut was declined"
                                : "the desktop would not bind the shortcut");
        g_object_unref(task);
        return;
    }

    switch (job->step) {
    case STEP_CREATE_SESSION:
        if (!g_variant_lookup(results, "session_handle", "s",
                              &self->session)) {
            g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                                    "the GlobalShortcuts portal made no "
                                    "session");
            g_object_unref(task);
            return;
        }
        job->step = STEP_BIND;
        request_step(task);
        return;
    case STEP_BIND: {
        g_autoptr(GVariant) shortcuts = g_variant_lookup_value(
            results, "shortcuts", G_VARIANT_TYPE("a(sa{sv})"));
        gsize i;

        /* The key as the desktop describes it, when it does */
        for (i = 0; shortcuts != NULL &&
                    i < g_variant_n_children(shortcuts); i++) {
            const gchar *id = NULL;
            g_autoptr(GVariant) props = NULL;

            g_variant_get_child(shortcuts, i, "(&s@a{sv})", &id, &props);
            if (g_strcmp0(id, CLAWT_POINT_SHORTCUT_ID) == 0)
                g_variant_lookup(props, "trigger_description", "s",
                                 &job->trigger);
        }
        self->bound = TRUE;
        g_task_return_boolean(task, TRUE);
        g_object_unref(task);
        return;
    }
    }
}

static void
on_called(GObject *source, GAsyncResult *res, gpointer user_data)
{
    GTask *task = user_data;
    BindJob *job = g_task_get_task_data(task);
    g_autoptr(GVariant) reply = NULL;
    g_autoptr(GError) error = NULL;

    reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res,
                                          &error);
    if (reply != NULL)
        return;     /* the Response signal carries the answer */
    if (job->response_sub != 0) {
        ClawtPointShortcut *self = g_task_get_source_object(task);

        g_dbus_connection_signal_unsubscribe(self->bus, job->response_sub);
        job->response_sub = 0;
    }
    fail_call(task, error);
    g_object_unref(task);
}

/* The task holds one reference for the whole conversation, dropped where
   it returns. */
static void
request_step(GTask *task)
{
    ClawtPointShortcut *self = g_task_get_source_object(task);
    BindJob *job = g_task_get_task_data(task);
    g_autofree gchar *sender = g_strdup(
        g_dbus_connection_get_unique_name(self->bus) + 1);
    g_autofree gchar *token = g_strdup_printf("clawt_%08x", g_random_int());
    g_autofree gchar *path = NULL;
    GVariantBuilder options;
    GVariant *params;
    const gchar *method;
    gchar *p;

    /* A handle token only has to be unique among our own requests. */
    for (p = sender; *p != '\0'; p++)
        if (*p == '.')
            *p = '_';
    path = g_strdup_printf("%s/request/%s/%s", PORTAL_PATH, sender, token);
    job->response_sub = g_dbus_connection_signal_subscribe(
        self->bus, PORTAL_BUS, "org.freedesktop.portal.Request", "Response",
        path, NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_response, task, NULL);

    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token",
                          g_variant_new_string(token));
    if (job->step == STEP_CREATE_SESSION) {
        g_autofree gchar *session_token = g_strdup_printf("clawt_s%08x",
                                                          g_random_int());

        g_variant_builder_add(&options, "{sv}", "session_handle_token",
                              g_variant_new_string(session_token));
        method = "CreateSession";
        params = g_variant_new("(a{sv})", &options);
    } else {
        GVariantBuilder list;
        GVariantBuilder props;

        g_variant_builder_init(&props, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&props, "{sv}", "description",
                              g_variant_new_string(job->description));
        g_variant_builder_add(&props, "{sv}", "preferred_trigger",
                              g_variant_new_string(
                                  CLAWT_POINT_SHORTCUT_TRIGGER));
        g_variant_builder_init(&list, G_VARIANT_TYPE("a(sa{sv})"));
        g_variant_builder_add(&list, "(sa{sv})", CLAWT_POINT_SHORTCUT_ID,
                              &props);
        method = "BindShortcuts";
        params = g_variant_new("(oa(sa{sv})sa{sv})", self->session, &list, "",
                               &options);
    }
    g_dbus_connection_call(self->bus, PORTAL_BUS, PORTAL_PATH, PORTAL_GS,
                           method, params, G_VARIANT_TYPE("(o)"),
                           G_DBUS_CALL_FLAGS_NONE, -1,
                           g_task_get_cancellable(task), on_called, task);
}

static void
start_with_bus(GTask *task, GDBusConnection *bus)
{
    ClawtPointShortcut *self = g_task_get_source_object(task);

    g_set_object(&self->bus, bus);
    if (self->activated_sub == 0)
        self->activated_sub = g_dbus_connection_signal_subscribe(
            self->bus, PORTAL_BUS, PORTAL_GS, "Activated", PORTAL_PATH, NULL,
            G_DBUS_SIGNAL_FLAGS_NONE, on_activated, self, NULL);
    request_step(task);
}

static void
on_bus(GObject *source, GAsyncResult *res, gpointer user_data)
{
    GTask *task = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GDBusConnection) bus = g_bus_get_finish(res, &error);

    (void)source;
    if (bus == NULL) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                                "no session bus: %s", error->message);
        g_object_unref(task);
        return;
    }
    start_with_bus(task, bus);
}

void
clawt_point_shortcut_bind_async(ClawtPointShortcut  *self,
                                GDBusConnection     *connection,
                                const gchar         *description,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data)
{
    GTask *task;
    BindJob *job;

    g_return_if_fail(CLAWT_IS_POINT_SHORTCUT(self));

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, clawt_point_shortcut_bind_async);
    job = g_new0(BindJob, 1);
    job->description = g_strdup(description != NULL ? description
                                                    : "Point and Chat");
    job->step = STEP_CREATE_SESSION;
    g_task_set_task_data(task, job, bind_job_free);

    if (connection != NULL)
        start_with_bus(task, connection);
    else
        g_bus_get(G_BUS_TYPE_SESSION, cancellable, on_bus, task);
}

gboolean
clawt_point_shortcut_bind_finish(ClawtPointShortcut  *self,
                                 GAsyncResult        *result,
                                 gchar              **out_trigger,
                                 GError             **error)
{
    BindJob *job;

    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

    job = g_task_get_task_data(G_TASK(result));
    if (out_trigger != NULL)
        *out_trigger = (job != NULL) ? g_steal_pointer(&job->trigger) : NULL;
    return g_task_propagate_boolean(G_TASK(result), error);
}
