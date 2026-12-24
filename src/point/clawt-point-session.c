/*
 * clawt-point-session.c - Point and Chat: one bubble's conversation
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.  See clawt-point-session.h.
 */

#include "clawtilla.h"
#include "point/clawt-point-session.h"

#include <string.h>

typedef struct {
    gboolean  from_user;
    gchar    *text;
} Turn;

struct _ClawtPointSession {
    GObject                 parent_instance;
    ClawtClient            *client;
    ClawtPointSettings     *settings;
    JsonArray              *agents;
    gchar                  *fleet_chief;
    gchar                  *picked;          /* what the person chose */
    gchar                  *agent;
    gchar                  *agent_name;
    gboolean                agent_has_avatar;
    gchar                  *agent_color;
    gchar                  *agent_face;
    gchar                  *room;
    ClawtPointContext      *context;
    gboolean                context_sent;
    ClawtPointSessionState  state;
    gchar                  *status;
    GArray                 *turns;           /* Turn */
    GHashTable             *seen;            /* message ids already drawn */
};

G_DEFINE_FINAL_TYPE(ClawtPointSession, clawt_point_session, G_TYPE_OBJECT)

enum {
    SIGNAL_CHANGED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
turn_clear(gpointer p)
{
    Turn *t = p;

    g_free(t->text);
}

static void
changed(ClawtPointSession *self)
{
    g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

static void
set_status(ClawtPointSession *self, const gchar *status)
{
    g_free(self->status);
    self->status = g_strdup(status);
}

static void
add_turn(ClawtPointSession *self, gboolean from_user, const gchar *text)
{
    Turn t;

    t.from_user = from_user;
    t.text = g_strdup(text != NULL ? text : "");
    g_array_append_val(self->turns, t);
}

static void
clawt_point_session_dispose(GObject *object)
{
    ClawtPointSession *self = CLAWT_POINT_SESSION(object);

    g_clear_object(&self->client);
    g_clear_pointer(&self->agents, json_array_unref);
    g_clear_pointer(&self->context, clawt_point_context_unref);
    G_OBJECT_CLASS(clawt_point_session_parent_class)->dispose(object);
}

static void
clawt_point_session_finalize(GObject *object)
{
    ClawtPointSession *self = CLAWT_POINT_SESSION(object);

    clawt_point_settings_free(self->settings);
    g_free(self->fleet_chief);
    g_free(self->picked);
    g_free(self->agent);
    g_free(self->agent_name);
    g_free(self->agent_color);
    g_free(self->agent_face);
    g_free(self->room);
    g_free(self->status);
    g_array_unref(self->turns);
    g_hash_table_unref(self->seen);
    G_OBJECT_CLASS(clawt_point_session_parent_class)->finalize(object);
}

static void
clawt_point_session_class_init(ClawtPointSessionClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = clawt_point_session_dispose;
    object_class->finalize = clawt_point_session_finalize;

    /**
     * ClawtPointSession::changed:
     * @self: the session
     *
     * Something a bubble draws changed: the agent, the state, the status
     * line, or the conversation.
     */
    signals[SIGNAL_CHANGED] =
        g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
clawt_point_session_init(ClawtPointSession *self)
{
    self->turns = g_array_new(FALSE, TRUE, sizeof(Turn));
    g_array_set_clear_func(self->turns, turn_clear);
    self->seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    self->state = CLAWT_POINT_SESSION_COMPOSING;
}

ClawtPointSession *
clawt_point_session_new(ClawtClient *client, ClawtPointSettings *settings)
{
    ClawtPointSession *self = g_object_new(CLAWT_TYPE_POINT_SESSION, NULL);

    g_return_val_if_fail(CLAWT_IS_CLIENT(client), self);

    self->client = g_object_ref(client);
    self->settings = settings != NULL ? clawt_point_settings_copy(settings)
                                      : clawt_point_settings_new();
    return self;
}

/* ── Who it talks to ─────────────────────────────────────────────────── */

/* The agent.list entry for @id, or NULL. */
static JsonObject *
entry_for(ClawtPointSession *self, const gchar *id)
{
    guint i;

    if (self->agents == NULL || id == NULL)
        return NULL;
    for (i = 0; i < json_array_get_length(self->agents); i++) {
        JsonNode *n = json_array_get_element(self->agents, i);
        JsonObject *o = JSON_NODE_HOLDS_OBJECT(n) ? json_node_get_object(n)
                                                  : NULL;

        if (o != NULL &&
            g_strcmp0(json_object_get_string_member_with_default(o, "id",
                                                                 NULL),
                      id) == 0)
            return o;
    }
    return NULL;
}

/* Who the session talks to now, from the fleet and the pick. */
static void
resolve(ClawtPointSession *self)
{
    g_autofree gchar *target = clawt_point_resolve_target(
        self->agents, self->fleet_chief, self->picked);
    JsonObject *entry;

    if (g_strcmp0(target, self->agent) != 0) {
        /* A new recipient is a new conversation: the next message carries
           the pointed context again, and its answer comes in another
           room. */
        self->context_sent = FALSE;
        g_hash_table_remove_all(self->seen);
    }
    g_free(self->agent);
    self->agent = g_steal_pointer(&target);
    entry = entry_for(self, self->agent);
    g_free(self->agent_name);
    self->agent_name = g_strdup(entry != NULL
        ? json_object_get_string_member_with_default(entry, "name",
                                                     self->agent)
        : self->agent);
    if (self->agent_name != NULL && *self->agent_name == '\0') {
        g_free(self->agent_name);
        self->agent_name = g_strdup(self->agent);
    }
    /* How the recipient is drawn: its picture, its colour, its generated
       face -- the members the sidebar reads off the same agent.list row,
       each with the reader of its own kind, so a "true" string is not a
       picture.  Kept here so both bubbles draw one answer. */
    self->agent_has_avatar = clawt_ipc_payload_boolean(entry, "has_avatar",
                                                       FALSE);
    g_free(self->agent_color);
    self->agent_color = g_strdup(clawt_ipc_payload_string(entry, "color"));
    g_free(self->agent_face);
    self->agent_face = g_strdup(clawt_ipc_payload_string(entry, "face"));
    g_free(self->room);
    self->room = entry != NULL
        ? g_strdup(json_object_get_string_member_with_default(entry,
                                                              "dm_room",
                                                              NULL))
        : NULL;
    if (self->room != NULL && *self->room == '\0')
        g_clear_pointer(&self->room, g_free);
}

void
clawt_point_session_set_agents(ClawtPointSession *self,
                               JsonArray         *agents,
                               const gchar       *fleet_chief)
{
    g_return_if_fail(CLAWT_IS_POINT_SESSION(self));

    g_clear_pointer(&self->agents, json_array_unref);
    if (agents != NULL)
        self->agents = json_array_ref(agents);
    g_free(self->fleet_chief);
    self->fleet_chief = g_strdup(fleet_chief);
    resolve(self);
    changed(self);
}

JsonArray *
clawt_point_session_get_agents(ClawtPointSession *self)
{
    g_return_val_if_fail(CLAWT_IS_POINT_SESSION(self), NULL);

    return self->agents;
}

void
clawt_point_session_set_agent(ClawtPointSession *self, const gchar *agent_id)
{
    g_return_if_fail(CLAWT_IS_POINT_SESSION(self));

    g_free(self->picked);
    self->picked = g_strdup(agent_id);
    resolve(self);
    changed(self);
}

const gchar *
clawt_point_session_get_agent(ClawtPointSession *self)
{
    g_return_val_if_fail(CLAWT_IS_POINT_SESSION(self), NULL);

    return self->agent;
}

const gchar *
clawt_point_session_get_agent_name(ClawtPointSession *self)
{
    g_return_val_if_fail(CLAWT_IS_POINT_SESSION(self), NULL);

    return self->agent_name;
}

gboolean
clawt_point_session_get_agent_has_avatar(ClawtPointSession *self)
{
    g_return_val_if_fail(CLAWT_IS_POINT_SESSION(self), FALSE);

    return self->agent_has_avatar;
}

const gchar *
clawt_point_session_get_agent_color(ClawtPointSession *self)
{
    g_return_val_if_fail(CLAWT_IS_POINT_SESSION(self), NULL);

    return self->agent_color;
}

const gchar *
clawt_point_session_get_agent_face(ClawtPointSession *self)
{
    g_return_val_if_fail(CLAWT_IS_POINT_SESSION(self), NULL);

    return self->agent_face;
}

const gchar *
clawt_point_session_get_room(ClawtPointSession *self)
{
    g_return_val_if_fail(CLAWT_IS_POINT_SESSION(self), NULL);

    return self->room;
}

void
clawt_point_session_set_context(ClawtPointSession *self,
                                ClawtPointContext *context)
{
    g_return_if_fail(CLAWT_IS_POINT_SESSION(self));

    g_clear_pointer(&self->context, clawt_point_context_unref);
    if (context != NULL)
        self->context = clawt_point_context_ref(context);
    self->context_sent = FALSE;
    changed(self);
}

ClawtPointContext *
clawt_point_session_get_context(ClawtPointSession *self)
{
    g_return_val_if_fail(CLAWT_IS_POINT_SESSION(self), NULL);

    return self->context;
}

ClawtPointSessionState
clawt_point_session_get_state(ClawtPointSession *self)
{
    g_return_val_if_fail(CLAWT_IS_POINT_SESSION(self),
                         CLAWT_POINT_SESSION_FAILED);

    return self->state;
}

const gchar *
clawt_point_session_get_status(ClawtPointSession *self)
{
    g_return_val_if_fail(CLAWT_IS_POINT_SESSION(self), NULL);

    return self->status;
}

guint
clawt_point_session_get_turn_count(ClawtPointSession *self)
{
    g_return_val_if_fail(CLAWT_IS_POINT_SESSION(self), 0);

    return self->turns->len;
}

const gchar *
clawt_point_session_get_turn(ClawtPointSession *self,
                             guint              index,
                             gboolean          *out_from_user)
{
    Turn *t;

    g_return_val_if_fail(CLAWT_IS_POINT_SESSION(self), NULL);

    if (index >= self->turns->len)
        return NULL;
    t = &g_array_index(self->turns, Turn, index);
    if (out_from_user != NULL)
        *out_from_user = t->from_user;
    return t->text;
}

/* ── The send ────────────────────────────────────────────────────────── */

typedef struct {
    ClawtPointMode  mode;
    gchar          *text;
    gchar          *image_name;
    GString        *attachment;     /* the attachment block, when any */
    gboolean        with_context;
} SendJob;

static void
send_job_free(gpointer p)
{
    SendJob *job = p;

    g_free(job->text);
    g_free(job->image_name);
    if (job->attachment != NULL)
        g_string_free(job->attachment, TRUE);
    g_free(job);
}

static JsonNode *
payload(const gchar *first_key, ...)
{
    g_autoptr(JsonBuilder) b = json_builder_new();
    const gchar *key;
    va_list args;

    json_builder_begin_object(b);
    va_start(args, first_key);
    for (key = first_key; key != NULL; key = va_arg(args, const gchar *)) {
        json_builder_set_member_name(b, key);
        json_builder_add_string_value(b, va_arg(args, const gchar *));
    }
    va_end(args);
    json_builder_end_object(b);
    return json_builder_get_root(b);
}

static void
fail_send(GTask *task, GError *error)
{
    ClawtPointSession *self = g_task_get_source_object(task);

    self->state = CLAWT_POINT_SESSION_FAILED;
    set_status(self, error->message);
    changed(self);
    g_task_return_error(task, error);
    g_object_unref(task);
}

static void
on_sent(GObject *source, GAsyncResult *res, gpointer user_data)
{
    GTask *task = user_data;
    ClawtPointSession *self = g_task_get_source_object(task);
    SendJob *job = g_task_get_task_data(task);
    g_autoptr(JsonNode) reply = NULL;
    GError *error = NULL;
    JsonObject *o;
    const gchar *state = NULL;

    reply = clawt_client_request_finish(CLAWT_CLIENT(source), res, &error);
    if (reply == NULL) {
        fail_send(task, error);
        return;
    }
    if (job->with_context)
        self->context_sent = TRUE;
    self->state = CLAWT_POINT_SESSION_WAITING;

    /* A stopped agent's mailbox holds the message; a spinner for an
       answer that will not come until it starts is a lie, so the status
       says so. */
    o = JSON_NODE_HOLDS_OBJECT(reply) ? json_node_get_object(reply) : NULL;
    if (o != NULL && json_object_has_member(o, "target_state"))
        state = json_object_get_string_member_with_default(o, "target_state",
                                                           NULL);
    if (state != NULL && g_strcmp0(state, "running") != 0) {
        g_autofree gchar *held = g_strdup_printf(
            "%s is %s: the message is held until it starts",
            self->agent_name, state);

        set_status(self, held);
    } else {
        g_autofree gchar *waiting = g_strdup_printf("sent to %s",
                                                    self->agent_name);

        set_status(self, waiting);
    }
    changed(self);
    g_task_return_boolean(task, TRUE);
    g_object_unref(task);
}

/* The message itself: composed, the attachment block around it. */
static void
send_message(GTask *task)
{
    ClawtPointSession *self = g_task_get_source_object(task);
    SendJob *job = g_task_get_task_data(task);
    g_autofree gchar *body = NULL;
    g_autofree gchar *full = NULL;

    body = clawt_point_compose_message(
        job->with_context ? self->context : NULL, job->mode, job->text,
        clawt_point_settings_get_work_preamble(self->settings),
        job->attachment != NULL ? job->image_name : NULL);

    if (job->attachment != NULL) {
        /* The block from clawt_attachment_block_new() starts with the
           body; ours was started before the body existed, so the body
           goes in front of what the block holds. */
        GString *block = clawt_attachment_block_new(body);

        g_string_append(block, job->attachment->str);
        full = g_string_free(block, FALSE);
    } else {
        full = g_steal_pointer(&body);
    }

    clawt_client_request_async(self->client, "msg.send",
                               payload("target", self->agent,
                                       "body", full,
                                       "from", "user", NULL),
                               g_task_get_cancellable(task), on_sent, task);
}

/* The picture as it is sent: the capture's, with its marks drawn on. */
typedef struct {
    GBytes           *png;
    ClawtPointMarkup *markup;      /* a copy; nullable */
} RenderJob;

static void
render_job_free(gpointer p)
{
    RenderJob *r = p;

    g_bytes_unref(r->png);
    g_clear_pointer(&r->markup, clawt_point_markup_unref);
    g_free(r);
}

static void
render_marked(GTask *task, gpointer source, gpointer data,
              GCancellable *cancellable)
{
    RenderJob *r = data;
    g_autoptr(GBytes) rgba = NULL;
    g_autoptr(GBytes) marked = NULL;
    GBytes *png;
    GError *error = NULL;
    gint width = 0;
    gint height = 0;

    (void)source; (void)cancellable;
    if (r->markup == NULL || clawt_point_markup_get_count(r->markup) == 0) {
        g_task_return_pointer(task, g_bytes_ref(r->png),
                              (GDestroyNotify)g_bytes_unref);
        return;
    }
    rgba = clawt_point_image_decode_png(r->png, &width, &height, &error);
    if (rgba == NULL) {
        g_task_return_error(task, error);
        return;
    }
    marked = clawt_point_markup_render(r->markup, rgba, width, height);
    png = clawt_point_image_encode_png(marked, width, height, &error);
    if (png == NULL) {
        g_task_return_error(task, error);
        return;
    }
    g_task_return_pointer(task, png, (GDestroyNotify)g_bytes_unref);
}

static void on_attached(GObject *source, GAsyncResult *res,
                        gpointer user_data);

/* The marked picture, uploaded for the agent to open. */
static void
on_rendered(GObject *source, GAsyncResult *res, gpointer user_data)
{
    GTask *task = user_data;
    ClawtPointSession *self = g_task_get_source_object(task);
    SendJob *job = g_task_get_task_data(task);
    RenderJob *render = g_task_get_task_data(G_TASK(res));
    g_autoptr(GBytes) png = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GDateTime) now = g_date_time_new_now_utc();
    g_autofree gchar *stamp = g_date_time_format(now, "%Y%m%d-%H%M%S");

    (void)source;
    png = g_task_propagate_pointer(G_TASK(res), &error);
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        fail_send(task, g_steal_pointer(&error));
        return;
    }
    if (png == NULL) {
        /* An unmarked picture beats none: the block still says where
           the pointer was, and the failure is in the log. */
        g_warning("Point and Chat: the marks could not be drawn on the "
                  "picture (%s); sending it unmarked",
                  error != NULL ? error->message : "no reason given");
        png = g_bytes_ref(render->png);
    }
    job->image_name = g_strdup_printf("point-%s.png", stamp);
    clawt_client_put_attachment_async(self->client, self->agent,
                                      job->image_name, png,
                                      g_task_get_cancellable(task),
                                      on_attached, task);
}

static void
on_attached(GObject *source, GAsyncResult *res, gpointer user_data)
{
    GTask *task = user_data;
    SendJob *job = g_task_get_task_data(task);
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;
    JsonObject *o;

    reply = clawt_client_put_attachment_finish(CLAWT_CLIENT(source), res,
                                               &error);
    o = (reply != NULL && JSON_NODE_HOLDS_OBJECT(reply))
        ? json_node_get_object(reply) : NULL;
    /*
     * Only the file lines: send_message() puts the body and the marker
     * in front.  A refused upload is listed, not dropped: an agent told
     * nothing answers as if no picture was sent.
     */
    job->attachment = g_string_new(NULL);
    if (o != NULL) {
        GString *block = clawt_attachment_block_new(NULL);
        const gchar *marker_end;

        clawt_attachment_block_add(
            block, job->image_name,
            json_object_get_string_member_with_default(o, "host_path", NULL),
            json_object_get_string_member_with_default(o, "path", NULL),
            json_object_get_string_member_with_default(o, "id", NULL));
        /* Keep what follows the marker line */
        marker_end = strchr(block->str, '\n');
        g_string_append(job->attachment,
                        marker_end != NULL ? marker_end + 1 : block->str);
        g_string_free(block, TRUE);
    } else {
        GString *block = clawt_attachment_block_new(NULL);
        const gchar *marker_end;

        clawt_attachment_block_add_unsaved(block, job->image_name);
        marker_end = strchr(block->str, '\n');
        g_string_append(job->attachment,
                        marker_end != NULL ? marker_end + 1 : block->str);
        g_string_free(block, TRUE);
    }
    send_message(task);
}

/*
 * A message refused before anything was sent.  Said on the status line as
 * well as in @task: that line is where both clients tell the person how a
 * send went, and a refusal that reached only the callback -- which they
 * leave to it -- was a key press that did nothing.  The state stays as it
 * is, since a message already going out is still going out.
 */
static void
refuse_send(ClawtPointSession *self, GTask *task, gint code,
            const gchar *why)
{
    set_status(self, why);
    changed(self);
    g_task_return_new_error(task, CLAWT_ERROR, code, "%s", why);
    g_object_unref(task);
}

void
clawt_point_session_send_async(ClawtPointSession   *self,
                               ClawtPointMode       mode,
                               const gchar         *text,
                               GCancellable        *cancellable,
                               GAsyncReadyCallback  callback,
                               gpointer             user_data)
{
    GTask *task;
    SendJob *job;
    g_autofree gchar *typed = NULL;
    GBytes *image;

    g_return_if_fail(CLAWT_IS_POINT_SESSION(self));

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, clawt_point_session_send_async);

    if (self->state == CLAWT_POINT_SESSION_SENDING) {
        refuse_send(self, task, CLAWT_ERROR_AGENT_STATE,
                    "the last message is still being sent");
        return;
    }
    if (self->agent == NULL) {
        refuse_send(self, task, CLAWT_ERROR_INVALID_ARGUMENT,
                    "there is no agent to send to");
        return;
    }
    typed = g_strstrip(g_strdup(text != NULL ? text : ""));

    job = g_new0(SendJob, 1);
    job->mode = mode;
    job->text = g_strdup(typed);
    job->with_context = self->context != NULL && !self->context_sent;
    g_task_set_task_data(task, job, send_job_free);

    /* A follow-up with nothing typed is nothing to send; the first send
       always has the context, and a work item always has its words. */
    if (!job->with_context && *typed == '\0' &&
        mode == CLAWT_POINT_MODE_ASK) {
        refuse_send(self, task, CLAWT_ERROR_INVALID_ARGUMENT,
                    "type a question first");
        return;
    }

    self->state = CLAWT_POINT_SESSION_SENDING;
    {
        g_autofree gchar *line = NULL;

        if (mode == CLAWT_POINT_MODE_WORK)
            line = g_strdup_printf("Work item: %s", *typed != '\0'
                                   ? typed : "(the pointed context)");
        else
            line = g_strdup(*typed != '\0' ? typed : "(what I pointed at)");
        add_turn(self, TRUE, line);
    }
    set_status(self, "sending");
    changed(self);

    image = job->with_context ? clawt_point_context_get_image(self->context)
                              : NULL;
    if (image != NULL && clawt_point_settings_get_send_image(self->settings)) {
        ClawtPointMarkup *markup =
            clawt_point_context_get_markup(self->context);
        RenderJob *render = g_new0(RenderJob, 1);
        GTask *rendering;

        /*
         * The marks are drawn on the picture here, as it is sent, by the
         * renderer the bubble previewed with -- on a worker, since it is
         * a PNG round trip -- and from a copy, so a bubble still editing
         * cannot change the marks under it.
         */
        render->png = g_bytes_ref(image);
        render->markup = markup != NULL ? clawt_point_markup_copy(markup)
                                        : NULL;
        rendering = g_task_new(NULL, cancellable, on_rendered, task);
        g_task_set_task_data(rendering, render, render_job_free);
        g_task_run_in_thread(rendering, render_marked);
        g_object_unref(rendering);
        return;
    }
    send_message(task);
}

gboolean
clawt_point_session_send_finish(ClawtPointSession  *self,
                                GAsyncResult       *result,
                                GError            **error)
{
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

    return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── The answer ──────────────────────────────────────────────────────── */

gboolean
clawt_point_session_handle_event(ClawtPointSession *self, ClawtEvent *event)
{
    const gchar *kind;

    g_return_val_if_fail(CLAWT_IS_POINT_SESSION(self), FALSE);

    /* Nothing is ours until something was sent: a bubble that has not
       asked anything does not show the agent's other conversation. */
    if (event == NULL || self->room == NULL ||
        (self->state != CLAWT_POINT_SESSION_WAITING &&
         self->state != CLAWT_POINT_SESSION_COMPOSING) ||
        self->turns->len == 0)
        return FALSE;

    /*
     * A message's subject is its room; a step's subject is its agent and
     * its room is a member (clawt_turn_step_new_from_event()) -- so each
     * kind is matched on the room it says, not on the subject.
     */
    kind = clawt_event_get_kind(event);
    if (g_strcmp0(kind, "message") == 0) {
        if (g_strcmp0(clawt_event_get_subject(event), self->room) != 0)
            return FALSE;
    }
    if (g_strcmp0(kind, "message") == 0) {
        const gchar *from = clawt_event_get_detail(event, "from");
        const gchar *id = clawt_event_get_detail(event, "id");
        const gchar *body = clawt_event_get_detail(event, "body");

        /* The agent's words only: our own message comes back too, and a
           change note or a system notice is not the answer. */
        if (g_strcmp0(from, self->agent) != 0 ||
            clawt_event_get_detail(event, "change") != NULL ||
            body == NULL)
            return FALSE;
        if (id != NULL) {
            if (g_hash_table_contains(self->seen, id))
                return FALSE;
            g_hash_table_add(self->seen, g_strdup(id));
        }
        add_turn(self, FALSE, body);
        self->state = CLAWT_POINT_SESSION_COMPOSING;
        set_status(self, NULL);
        changed(self);
        return TRUE;
    }

    if (g_strcmp0(kind, "turn.step") == 0 &&
        self->state == CLAWT_POINT_SESSION_WAITING) {
        g_autoptr(ClawtTurnStep) step = clawt_turn_step_new_from_event(event);
        g_autofree gchar *line = NULL;

        if (step == NULL ||
            g_strcmp0(clawt_turn_step_get_room_id(step), self->room) != 0 ||
            g_strcmp0(clawt_turn_step_get_agent_id(step), self->agent) != 0)
            return FALSE;
        line = clawt_turn_step_summary(step);
        set_status(self, line);
        changed(self);
        return TRUE;
    }
    return FALSE;
}
