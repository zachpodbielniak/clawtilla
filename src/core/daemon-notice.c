/*
 * daemon-notice.c - One notification list, held by the daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The clients each used to build an alert list from the events they
 * happened to receive, and kept it in memory -- so a notice cleared in
 * one window stayed lit in the next, a restart forgot everything, and a
 * badge on one client could not be put out from another.  The daemon is
 * the one process that sees every event, so it keeps the list:
 *
 * - It listens on its own bus.  Each event clawt_alert_tier_for_event()
 *   rates an error or a notice becomes a row in <state_dir>/notices.db,
 *   worded by clawt_alert_text_for_event() -- the same words every client
 *   used to make for itself.
 * - `notice.list` answers with those rows, the muted agents, and the
 *   three other things that want somebody: unread conversations
 *   (the read store), decisions waiting (the decision store) and Grok
 *   jobs needing attention.  Each of the three leaves muted agents out.
 * - `notice.read`, `notice.dismiss`, `notice.clear`, `notice.mute` and
 *   `notice.unmute` change it, and each publishes `notice.changed`, which
 *   is every client's cue to ask again.
 *
 * A mute is per agent and holds everywhere: the agent's notices arrive
 * already read, its counts leave every total, and clawt_daemon_notify()
 * -- the one door to the push and desktop notifiers -- does not open for
 * it.
 */

#include "clawtilla.h"

#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "clawt-store-writer.h"

/* The file the list lives in, under the state directory. */
#define NOTICES_DATABASE_NAME "notices.db"

/* How many notices notice.list sends when it is not told; the panel's. */
#define NOTICES_LIST_DEFAULT (200)

/* ── The clock ───────────────────────────────────────────────────── */

gint64
clawt_daemon_notices_now(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), 0);

    /*
     * A test's clock when one is set, so a timed mute can lapse and a
     * prune by age can bite without the suite waiting for either.
     */
    if (self->notices_clock > 0)
        return self->notices_clock;

    return g_get_real_time() / G_USEC_PER_SEC;
}

/* ── The mutes, held here (VENTURE #369) ─────────────────────────── */

/*
 * The file is written only on the store writer, so a mute is read from
 * this table, never from notices.db: every recorded event asks whether
 * its agent is muted, and so does every notification on its way to a
 * phone.  Loaded once when the list is opened, and changed only once the
 * writer has committed the change, so the table never says something the
 * file does not.
 */
static GHashTable *
mutes_table(ClawtDaemon *self)
{
    if (self->notices_mutes == NULL)
        self->notices_mutes = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                    g_free, g_free);
    return self->notices_mutes;
}

/* @until is 0 for "until unmuted". */
static void
mutes_set(ClawtDaemon *self, const gchar *agent, gint64 until)
{
    gint64 *value = g_new(gint64, 1);

    *value = until;
    g_hash_table_replace(mutes_table(self), g_strdup(agent), value);
}

/* Forgets every mute that has lapsed by @now; returns how many. */
static guint
mutes_drop_lapsed(ClawtDaemon *self, gint64 now)
{
    GHashTableIter iter;
    gpointer value;
    guint dropped = 0;

    if (self->notices_mutes == NULL)
        return 0;

    g_hash_table_iter_init(&iter, self->notices_mutes);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        gint64 until = *(gint64 *)value;

        if (until != 0 && until <= now) {
            g_hash_table_iter_remove(&iter);
            dropped++;
        }
    }

    return dropped;
}

/* When the soonest timed mute lapses after @now, or 0 when none will. */
static gint64
mutes_next_lapse(ClawtDaemon *self, gint64 now)
{
    GHashTableIter iter;
    gpointer value;
    gint64 next = 0;

    if (self->notices_mutes == NULL)
        return 0;

    g_hash_table_iter_init(&iter, self->notices_mutes);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        gint64 until = *(gint64 *)value;

        if (until > now && (next == 0 || until < next))
            next = until;
    }

    return next;
}

gboolean
clawt_daemon_notices_is_muted(ClawtDaemon *self, const gchar *agent,
                              gint64 now)
{
    const gint64 *until;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    if (self->notices == NULL || agent == NULL ||
        self->notices_mutes == NULL)
        return FALSE;

    until = g_hash_table_lookup(self->notices_mutes, agent);

    return until != NULL && (*until == 0 || *until > now);
}

/*
 * Says the list moved, and why.  Every client asks for notice.list again
 * on this, so it carries only enough to explain itself in a log.
 */
static void
publish_changed(ClawtDaemon *self, const gchar *reason, const gchar *agent,
                gint64 id)
{
    g_autoptr(ClawtEvent) event = NULL;

    if (self->bus == NULL)
        return;

    event = clawt_event_new("notice.changed", agent);
    clawt_event_set_detail(event, "reason", reason);

    if (id > 0) {
        g_autofree gchar *text = g_strdup_printf("%" G_GINT64_FORMAT, id);

        clawt_event_set_detail(event, "id", text);
    }

    clawt_event_bus_publish(self->bus, event);
}

static void arm_lapse(ClawtDaemon *self);

/* ── Writing the list, on the store writer (VENTURE #369) ────────── */

/*
 * Every write to notices.db is one of these, run on the store writer --
 * the daemon's one serial thread for its stores -- in the order it was
 * pushed, and finished back on the daemon's context.  They used to run
 * where they were asked for: a row per alert-tier event on the bus, the
 * hourly prune, and the read, dismiss, clear, mute and unmute verbs, so
 * a slow disk stalled every agent, timer and client behind one notice.
 *
 * Durability is what it was.  Nothing that depends on a write is said
 * before the write is committed: `notice.changed` is published from the
 * finish, after the commit, and a verb's answer is deferred
 * (clawt_ipc_server_defer()) and sent from there too -- so a client told
 * "read: 3" or "muted" can read it back.  A request made in-process has
 * nobody to answer later, so it waits for the writer instead.
 */
typedef enum {
    NOTICE_JOB_ADD,
    NOTICE_JOB_READ,
    NOTICE_JOB_DISMISS,
    NOTICE_JOB_CLEAR,
    NOTICE_JOB_MUTE,
    NOTICE_JOB_UNMUTE,
    NOTICE_JOB_PRUNE,
    NOTICE_JOB_LAPSE,
    NOTICE_JOB_RENAME
} NoticeJobKind;

typedef struct {
    NoticeJobKind     kind;
    GWeakRef          daemon;
    GMainContext     *context;
    ClawtNoticeStore *store;
    ClawtIpcPending  *pending;    /* a deferred answer, or NULL */
    JsonNode         *request;    /* answered in place: the request */
    gboolean          in_place;   /* the caller waits and finishes it */

    /* what to do */
    ClawtNotice      *notice;
    gboolean          read;
    gint64            id;
    gchar            *agent;
    gchar            *renamed;    /* what @agent is called now */
    gint64            until;
    gint64            now;
    guint             keep;
    guint             days;

    /* what the writer made of it */
    gint64            added;
    guint             count;
    gboolean          ok;
    GError           *error;
    JsonNode         *reply;      /* answered in place: the answer */
} NoticeJob;

static void
notice_job_free(gpointer data)
{
    NoticeJob *job = data;

    /* never answered (the daemon went first): let go, not leaked */
    if (job->pending != NULL)
        clawt_ipc_pending_respond(job->pending, NULL);
    g_weak_ref_clear(&job->daemon);
    g_clear_pointer(&job->context, g_main_context_unref);
    g_clear_object(&job->store);
    g_clear_pointer(&job->request, json_node_unref);
    g_clear_pointer(&job->notice, clawt_notice_free);
    g_free(job->agent);
    g_free(job->renamed);
    g_clear_error(&job->error);
    g_clear_pointer(&job->reply, json_node_unref);
    g_free(job);
}

static JsonNode *
reply_count(JsonNode *request, const gchar *member, guint count)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, member);
    json_builder_add_int_value(builder, count);
    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

static JsonNode *
reply_muted(ClawtDaemon *self, JsonNode *request, const gchar *agent)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "agent");
    json_builder_add_string_value(builder, agent);
    json_builder_set_member_name(builder, "muted");
    json_builder_add_boolean_value(
        builder, clawt_daemon_notices_is_muted(self, agent,
                                               clawt_daemon_notices_now(self)));
    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/*
 * On the daemon's context, once the write is committed (or refused):
 * the table, the event and the answer, in that order, so a client that
 * hears the event and asks again is answered from what was committed.
 */
static void
notice_job_finish(ClawtDaemon *self, NoticeJob *job)
{
    JsonNode *request = (job->pending != NULL)
        ? clawt_ipc_pending_get_request(job->pending) : job->request;
    JsonNode *reply = NULL;
    gboolean open = self->notices != NULL;

    switch (job->kind) {
    case NOTICE_JOB_ADD:
        if (job->added == 0)
            g_warning("notices: could not record %s: %s",
                      job->notice->event_kind,
                      job->error != NULL ? job->error->message : "unknown");
        else
            publish_changed(self, "added", job->notice->agent, job->added);
        break;

    case NOTICE_JOB_READ:
        if (job->count > 0)
            publish_changed(self, "read", NULL, job->id);
        reply = reply_count(request, "read", job->count);
        break;

    case NOTICE_JOB_DISMISS:
        if (!job->ok) {
            reply = clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                        "there is no notice showing by "
                                        "that id");
            break;
        }
        publish_changed(self, "dismissed", NULL, job->id);
        reply = reply_count(request, "dismissed", 1);
        break;

    case NOTICE_JOB_CLEAR:
        if (job->count > 0)
            publish_changed(self, "cleared", job->agent, 0);
        reply = reply_count(request, "cleared", job->count);
        break;

    case NOTICE_JOB_MUTE:
        if (!job->ok) {
            reply = clawt_ipc_error_new(request,
                                        job->error != NULL
                                            ? job->error->code
                                            : CLAWT_ERROR_FAILED,
                                        job->error != NULL
                                            ? job->error->message
                                            : "the mute was not saved");
            break;
        }
        if (open)
            mutes_set(self, job->agent, job->until);
        arm_lapse(self);
        publish_changed(self, "muted", job->agent, 0);
        reply = reply_muted(self, request, job->agent);
        break;

    case NOTICE_JOB_UNMUTE:
        if (self->notices_mutes != NULL)
            g_hash_table_remove(self->notices_mutes, job->agent);
        arm_lapse(self);
        publish_changed(self, "unmuted", job->agent, 0);
        reply = reply_muted(self, request, job->agent);
        break;

    case NOTICE_JOB_PRUNE:
        break;

    case NOTICE_JOB_RENAME:
        if (!job->ok)
            g_warning("notices: the mute of %s was not saved under %s",
                      job->agent, job->renamed);
        break;

    case NOTICE_JOB_LAPSE:
        publish_changed(self, "unmuted", NULL, 0);
        break;
    }

    if (reply == NULL)
        return;

    if (job->pending != NULL)
        clawt_ipc_pending_respond(g_steal_pointer(&job->pending), reply);
    else
        job->reply = reply;
}

static gboolean
on_notice_job_done(gpointer data)
{
    NoticeJob *job = data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&job->daemon);

    /* the daemon went first: notice_job_free() lets the answer go */
    if (self == NULL)
        return G_SOURCE_REMOVE;

    /* the context is pushed: see clawt_store_writer_return() */
    notice_job_finish(self, job);

    return G_SOURCE_REMOVE;
}

/* On the store writer: the one statement, and nothing of the daemon's. */
static void
notice_job_run(gpointer data)
{
    NoticeJob *job = data;

    switch (job->kind) {
    case NOTICE_JOB_ADD:
        job->added = clawt_notice_store_add(job->store, job->notice,
                                            job->read, &job->error);
        break;
    case NOTICE_JOB_READ:
        job->count = clawt_notice_store_mark_read(job->store, job->id);
        break;
    case NOTICE_JOB_DISMISS:
        job->ok = clawt_notice_store_dismiss(job->store, job->id);
        break;
    case NOTICE_JOB_CLEAR:
        job->count = clawt_notice_store_clear(job->store, job->agent);
        break;
    case NOTICE_JOB_MUTE:
        job->ok = clawt_notice_store_mute(job->store, job->agent, job->until,
                                          &job->error);
        break;
    case NOTICE_JOB_UNMUTE:
        job->ok = clawt_notice_store_unmute(job->store, job->agent);
        break;
    case NOTICE_JOB_PRUNE:
        job->count = clawt_notice_store_prune(job->store, job->keep,
                                              job->days, job->now);
        break;
    case NOTICE_JOB_LAPSE:
        job->count = clawt_notice_store_prune(job->store, 0, 0, job->now);
        break;
    case NOTICE_JOB_RENAME:
        job->ok = clawt_notice_store_rename_mute(job->store, job->agent,
                                                 job->renamed);
        break;
    }

    /* answered in place: the caller is waiting in a flush */
    if (job->in_place)
        return;

    clawt_store_writer_return(job->context, on_notice_job_done, job,
                              notice_job_free);
}

static NoticeJob *
notice_job_new(NoticeJobKind kind)
{
    NoticeJob *job = g_new0(NoticeJob, 1);

    job->kind = kind;
    return job;
}

/*
 * Queues @job (taking it) behind every write pushed before it.  For a
 * verb, @request is what it answers: deferred over a connection, and
 * then this returns NULL; in-process there is nobody to answer later, so
 * the write is waited for here and the answer returned.
 */
static JsonNode *
notice_job_start(ClawtDaemon *self, NoticeJob *job, JsonNode *request)
{
    JsonNode *reply;

    g_weak_ref_init(&job->daemon, self);
    job->context = (self->main_context != NULL)
        ? g_main_context_ref(self->main_context)
        : g_main_context_ref_thread_default();
    job->store = g_object_ref(self->notices);

    if (request != NULL && self->ipc_server != NULL &&
        clawt_ipc_server_can_defer(self->ipc_server))
        job->pending = clawt_ipc_server_defer(self->ipc_server, request);

    if (request == NULL || job->pending != NULL) {
        clawt_store_writer_push(notice_job_run, job, NULL);
        return NULL;
    }

    job->in_place = TRUE;
    job->request = json_node_ref(request);
    clawt_store_writer_push(notice_job_run, job, NULL);
    clawt_store_writer_flush();
    notice_job_finish(self, job);
    reply = g_steal_pointer(&job->reply);
    notice_job_free(job);

    return reply;
}

/* ── Recording ───────────────────────────────────────────────────── */

gboolean
clawt_daemon_notices_record(ClawtDaemon *self, ClawtEvent *event, gint64 now)
{
    ClawtNotice notice = { 0 };
    ClawtAlertTier tier;
    g_autofree gchar *title = NULL;
    g_autofree gchar *source = NULL;
    g_autofree gchar *agent = NULL;
    NoticeJob *job;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
    g_return_val_if_fail(event != NULL, FALSE);

    if (self->notices == NULL)
        return FALSE;

    /*
     * Only the two loud tiers.  The routine stream is the event log's
     * (`event.list`), which already keeps every event with a retention
     * of its own; a second copy here would be a second retention policy
     * for the same rows.
     */
    tier = clawt_alert_tier_for_event(event);

    if (tier != CLAWT_ALERT_ERROR && tier != CLAWT_ALERT_NOTICE)
        return FALSE;

    title = clawt_alert_text_for_event(event, &source, &agent);

    if (title == NULL)
        return FALSE;

    notice.agent = agent;
    notice.tier = tier;
    notice.event_kind = (gchar *)clawt_event_get_kind(event);
    notice.source = source;
    notice.subject = (gchar *)clawt_event_get_subject(event);
    notice.title = title;
    notice.created_at = clawt_event_happened_at(event, now * G_USEC_PER_SEC) /
                        G_USEC_PER_SEC;

    job = notice_job_new(NOTICE_JOB_ADD);
    job->notice = clawt_notice_copy(&notice);

    /*
     * Arrives read when nothing would count it, or when its agent is
     * muted: it is still recorded -- the list is the record -- but it
     * does not reach the bell.  The surface is never "showing" from
     * here; whether somebody is looking is a client's to say, by opening
     * its panel, which reads everything.
     */
    job->read = clawt_alert_arrives_read(FALSE, tier) ||
                clawt_daemon_notices_is_muted(self, agent, now);

    notice_job_start(self, job, NULL);

    return TRUE;
}

void
clawt_daemon_notices_forget_agent(ClawtDaemon *self, const gchar *agent_id)
{
    NoticeJob *job;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->notices == NULL || agent_id == NULL || *agent_id == '\0')
        return;

    job = notice_job_new(NOTICE_JOB_CLEAR);
    job->agent = g_strdup(agent_id);
    notice_job_start(self, job, NULL);
}

static void
on_bus_event(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
    ClawtDaemon *self = user_data;

    (void)bus;

    clawt_daemon_notices_record(self, event, clawt_daemon_notices_now(self));
}

/* ── Pruning, and mutes lapsing ──────────────────────────────────── */

void
clawt_daemon_notices_prune(ClawtDaemon *self, gint64 now)
{
    gint64 keep;
    gint64 days;
    NoticeJob *job;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->notices == NULL)
        return;

    keep = clawt_config_get_int(self->config, "notices.keep");
    days = clawt_config_get_int(self->config, "notices.keep_days");

    /* the table at once; the file behind every write before it */
    mutes_drop_lapsed(self, now);

    job = notice_job_new(NOTICE_JOB_PRUNE);
    job->keep = (guint)CLAMP(keep, 0, G_MAXINT);
    job->days = (guint)CLAMP(days, 0, 36500);
    job->now = now;
    notice_job_start(self, job, NULL);
}

/*
 * The soonest timed mute has lapsed.  Said at once, rather than at the
 * next hourly prune, because a client draws the agent dimmed and its
 * counts left out for exactly as long as the mute holds.  The table
 * forgets it now -- a lapsed mute is lapsed whatever the file says --
 * and `notice.changed` goes out once the file has forgotten it too.
 */
static gboolean
on_lapse(gpointer user_data)
{
    ClawtDaemon *self = user_data;
    gint64 now = clawt_daemon_notices_now(self);

    g_clear_pointer(&self->notices_lapse, g_source_unref);

    if (self->notices != NULL) {
        NoticeJob *job = notice_job_new(NOTICE_JOB_LAPSE);

        mutes_drop_lapsed(self, now);
        job->now = now;
        notice_job_start(self, job, NULL);
    }

    arm_lapse(self);

    return G_SOURCE_REMOVE;
}

static void
arm_lapse(ClawtDaemon *self)
{
    gint64 now;
    gint64 next;

    if (self->notices_lapse != NULL) {
        g_source_destroy(self->notices_lapse);
        g_clear_pointer(&self->notices_lapse, g_source_unref);
    }

    if (self->notices == NULL)
        return;

    now = clawt_daemon_notices_now(self);
    next = mutes_next_lapse(self, now);

    if (next <= now)
        return;

    /* On the daemon's own context; see clawt_timeout_add_seconds(). */
    self->notices_lapse = clawt_timeout_add_seconds(
        (guint)MIN(next - now, (gint64)G_MAXUINT / 2), on_lapse, self);
}

/* ── Setup ───────────────────────────────────────────────────────── */

void
clawt_daemon_notices_setup(ClawtDaemon *self)
{
    g_autofree gchar *path = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) mutes = NULL;
    gint64 now;
    guint i;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->state_dir == NULL || self->notices != NULL)
        return;

    path = g_build_filename(self->state_dir, NOTICES_DATABASE_NAME, NULL);
    self->notices = clawt_notice_store_new(path, &error);

    if (self->notices == NULL) {
        /*
         * A warning rather than a refusal to start: without the list
         * notice.list says so, and the clients draw the other three
         * sources -- which live elsewhere -- with no alerts beside them.
         */
        g_warning("notices: could not open %s, so no notifications are "
                  "kept: %s", path,
                  error != NULL ? error->message : "unknown");
        return;
    }

    /*
     * The mutes, read once while the daemon starts -- the way the
     * mailboxes are -- so nothing after this reads them from the file.
     */
    now = clawt_daemon_notices_now(self);
    mutes = clawt_notice_store_list_mutes(self->notices, now);

    for (i = 0; mutes != NULL && i < mutes->len; i++) {
        ClawtNoticeMute *mute = g_ptr_array_index(mutes, i);

        mutes_set(self, mute->agent, mute->until);
    }

    clawt_daemon_notices_prune(self, now);

    if (self->bus != NULL)
        self->notices_bus_handler = g_signal_connect(
            self->bus, "event", G_CALLBACK(on_bus_event), self);

    arm_lapse(self);
}

void
clawt_daemon_notices_teardown(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->notices_bus_handler != 0 && self->bus != NULL)
        g_signal_handler_disconnect(self->bus, self->notices_bus_handler);

    self->notices_bus_handler = 0;

    if (self->notices_lapse != NULL) {
        g_source_destroy(self->notices_lapse);
        g_clear_pointer(&self->notices_lapse, g_source_unref);
    }

    g_clear_object(&self->notices);
    g_clear_pointer(&self->notices_mutes, g_hash_table_unref);
}

/* ── The one door to the notifiers ───────────────────────────────── */

void
clawt_daemon_notify(ClawtDaemon *self, ClawtNotification *notification)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (notification == NULL)
        return;

    /*
     * A rehearsal's copy buzzes nobody (VENTURE #148): a notification
     * is a message to a person, which no rehearsal may send.  Recorded
     * instead, as a call it would have made, before any sink or
     * notifier can see it.
     */
    if (clawt_daemon_rehearsal_of(self, notification->agent_id) != NULL) {
        g_autoptr(JsonObject) said = json_object_new();

        if (notification->title != NULL)
            json_object_set_string_member(said, "title", notification->title);
        if (notification->body != NULL)
            json_object_set_string_member(said, "body", notification->body);
        clawt_daemon_rehearsal_note_call(self, notification->agent_id, NULL,
                                         "notify", CLAWT_REHEARSAL_CONTAINED,
                                         "notified the operator", said);
        return;
    }

    /*
     * A muted agent buzzes nobody.  The mute is the operator saying "not
     * this one, not now", and a phone going off for it would make the
     * clients' quiet a lie.
     */
    if (clawt_daemon_notices_is_muted(self, notification->agent_id,
                                      clawt_daemon_notices_now(self))) {
        g_debug("notices: %s is muted, so it is not notified about",
                notification->agent_id);
        return;
    }

    /* A test's sink in place of the notifiers, which would reach out. */
    if (self->notify_sink != NULL) {
        self->notify_sink(self, notification, self->notify_sink_data);
        return;
    }

    if (self->notifier != NULL)
        clawt_notifier_notify(self->notifier, notification);
}

/* ── notice.list ─────────────────────────────────────────────────── */

/*
 * A string member, or null for a missing one -- a client reads "no
 * agent" from null and would read "" as an agent called nothing.
 */
static void
add_string(JsonBuilder *builder, const gchar *name, const gchar *value)
{
    json_builder_set_member_name(builder, name);

    if (value != NULL)
        json_builder_add_string_value(builder, value);
    else
        json_builder_add_null_value(builder);
}

/* An id or a time, sent as a number or as a numeric string. */
static gint64
payload_number(JsonObject *payload, const gchar *key, gint64 fallback)
{
    JsonNode *node;

    if (payload == NULL || !json_object_has_member(payload, key))
        return fallback;

    node = json_object_get_member(payload, key);

    if (JSON_NODE_HOLDS_VALUE(node)) {
        if (json_node_get_value_type(node) == G_TYPE_INT64)
            return json_node_get_int(node);

        /*
         * The GTK and lrg clients build payloads of strings
         * (clawt_build_payload()), so an id arrives as "12".
         */
        if (json_node_get_value_type(node) == G_TYPE_STRING) {
            const gchar *text = json_node_get_string(node);
            gchar *end = NULL;
            gint64 value;

            if (text == NULL || *text == '\0')
                return fallback;

            value = g_ascii_strtoll(text, &end, 10);

            if (end != NULL && *end == '\0')
                return value;
        }
    }

    return fallback;
}

static void
add_notice(JsonBuilder *builder, ClawtNotice *notice, GHashTable *muted)
{
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "id");
    json_builder_add_int_value(builder, notice->id);
    add_string(builder, "agent", notice->agent);
    add_string(builder, "tier", clawt_notice_tier_nick(notice->tier));
    add_string(builder, "kind", notice->event_kind);
    add_string(builder, "source", notice->source);
    add_string(builder, "subject", notice->subject);
    add_string(builder, "title", notice->title);
    json_builder_set_member_name(builder, "created_at");
    json_builder_add_int_value(builder, notice->created_at);
    json_builder_set_member_name(builder, "read");
    json_builder_add_boolean_value(builder, notice->read);
    json_builder_set_member_name(builder, "dismissed");
    json_builder_add_boolean_value(builder, notice->dismissed);
    json_builder_set_member_name(builder, "muted");
    json_builder_add_boolean_value(
        builder, notice->agent != NULL &&
                     g_hash_table_contains(muted, notice->agent));
    json_builder_end_object(builder);
}

/*
 * Conversations with something unread: the operator's own conversation
 * with each agent, and every group room -- the rooms a sidebar draws.
 * Peer rooms between two agents are never counted, by anybody.  Muted
 * agents are left out, here and in the total.
 *
 * Returns: the total unread
 */
static guint
add_chats(ClawtDaemon *self, JsonBuilder *builder, GHashTable *muted,
          const gchar *only_agent)
{
    g_autoptr(GPtrArray) rooms = NULL;
    guint total = 0;
    guint i;

    json_builder_set_member_name(builder, "chats");
    json_builder_begin_array(builder);

    if (self->rooms != NULL && self->reads != NULL) {
        rooms = clawt_room_manager_list(self->rooms);

        for (i = 0; i < rooms->len; i++) {
            ClawtRoom *room = g_ptr_array_index(rooms, i);
            const gchar *room_id = clawt_room_get_id(room);
            g_autofree gchar *agent = clawt_unread_room_agent(room_id);
            guint unread;

            if (agent == NULL && !clawt_room_is_group(room))
                continue;

            if (agent != NULL && g_hash_table_contains(muted, agent))
                continue;

            if (only_agent != NULL && g_strcmp0(agent, only_agent) != 0)
                continue;

            unread = clawt_daemon_room_unread(self, room);

            if (unread == 0)
                continue;

            total += unread;

            json_builder_begin_object(builder);
            add_string(builder, "room", room_id);
            add_string(builder, "agent", agent);
            add_string(builder, "name", clawt_room_get_name(room));
            json_builder_set_member_name(builder, "unread");
            json_builder_add_int_value(builder, unread);
            json_builder_end_object(builder);
        }
    }

    json_builder_end_array(builder);

    return total;
}

/* Open decisions, less the muted agents'.  Returns: how many. */
static guint
add_decisions(JsonBuilder *builder, GPtrArray *decisions, GHashTable *muted,
              const gchar *only_agent)
{
    guint count = 0;
    guint i;

    json_builder_set_member_name(builder, "decisions");
    json_builder_begin_array(builder);

    for (i = 0; decisions != NULL && i < decisions->len; i++) {
        ClawtDecision *decision = g_ptr_array_index(decisions, i);
        const gchar *agent = clawt_decision_get_agent(decision);

        if (agent != NULL && g_hash_table_contains(muted, agent))
            continue;

        if (only_agent != NULL && g_strcmp0(agent, only_agent) != 0)
            continue;

        count++;

        json_builder_begin_object(builder);
        add_string(builder, "id", clawt_decision_get_id(decision));
        add_string(builder, "agent", agent);
        add_string(builder, "question", clawt_decision_get_question(decision));
        json_builder_end_object(builder);
    }

    json_builder_end_array(builder);

    return count;
}

/* Grok jobs that ask for somebody, less the muted agents'. */
static guint
add_grok(ClawtDaemon *self, JsonBuilder *builder, GHashTable *muted,
         const gchar *only_agent, gint64 now)
{
    g_autoptr(GPtrArray) jobs = NULL;
    guint count = 0;
    guint i;

    json_builder_set_member_name(builder, "grok");
    json_builder_begin_array(builder);

    /* The same predicate the Grok badge counts with; microseconds there. */
    jobs = clawt_daemon_grok_attention_jobs(self, now * G_USEC_PER_SEC);

    for (i = 0; jobs != NULL && i < jobs->len; i++) {
        ClawtGrokJob *job = g_ptr_array_index(jobs, i);
        const gchar *agent = clawt_grok_job_get_agent_id(job);

        if (agent != NULL && g_hash_table_contains(muted, agent))
            continue;

        if (only_agent != NULL && g_strcmp0(agent, only_agent) != 0)
            continue;

        count++;

        json_builder_begin_object(builder);
        add_string(builder, "id", clawt_grok_job_get_id(job));
        add_string(builder, "agent", agent);
        add_string(builder, "bot", clawt_grok_job_get_bot(job));
        add_string(
            builder, "state",
            clawt_grok_job_state_label(clawt_grok_job_get_state(job)));
        add_string(builder, "note", clawt_grok_job_get_note(job));

        /*
         * The question to ask before removing it, worded by the daemon
         * so a client that only holds this list -- not the job -- asks
         * the same thing the Grok page does.
         */
        add_string(builder, "remove_question",
                   clawt_grok_job_remove_question(
                       clawt_grok_job_get_state(job)));
        json_builder_end_object(builder);
    }

    json_builder_end_array(builder);

    return count;
}

/*
 * What notice.list reads from its two stores, done apart from building
 * the reply (VENTURE #416): the notice store and the decision store are
 * SQLite files, and the list was read on the daemon's context every time
 * a client opened its bell.  Both stores are one connection each, which
 * SQLite serialises, so the reads can run on a pool thread.
 */
typedef struct {
    ClawtNoticeStore   *notices_store;    /* owned, nullable */
    ClawtDecisionStore *decisions_store;  /* owned, nullable */
    gchar              *agent;
    gboolean            dismissed;
    guint               limit;
    gint64              now;

    GHashTable         *muted;
    GPtrArray          *notices;
    GPtrArray          *mutes;
    GPtrArray          *decisions;
    guint               unread;

    ClawtIpcPending    *pending;          /* when answered later */
} NoticeListRead;

static void
notice_list_read_free(gpointer data)
{
    NoticeListRead *read = data;

    /* never answered (the daemon went first): let go, not leaked */
    if (read->pending != NULL)
        clawt_ipc_pending_respond(read->pending, NULL);
    g_clear_object(&read->notices_store);
    g_clear_object(&read->decisions_store);
    g_free(read->agent);
    g_clear_pointer(&read->muted, g_hash_table_unref);
    g_clear_pointer(&read->notices, g_ptr_array_unref);
    g_clear_pointer(&read->mutes, g_ptr_array_unref);
    g_clear_pointer(&read->decisions, g_ptr_array_unref);
    g_free(read);
}

static guint notice_read_delay_ms;

void
clawt_daemon_notice_set_read_delay(guint milliseconds)
{
    g_atomic_int_set(&notice_read_delay_ms, milliseconds);
}

/* Any thread: the store reads, nothing else. */
static void
notice_list_read(NoticeListRead *read)
{
    if (g_atomic_int_get(&notice_read_delay_ms) > 0)
        g_usleep((gulong)g_atomic_int_get(&notice_read_delay_ms) * 1000);

    read->muted = (read->notices_store != NULL)
        ? clawt_notice_store_muted_set(read->notices_store, read->now)
        : g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    if (read->notices_store != NULL) {
        read->notices = clawt_notice_store_list(read->notices_store,
                                                read->agent, read->dismissed,
                                                read->limit);
        read->unread = clawt_notice_store_count_unread(read->notices_store,
                                                       read->muted);
        read->mutes = clawt_notice_store_list_mutes(read->notices_store,
                                                    read->now);
    }

    if (read->decisions_store != NULL)
        read->decisions = clawt_decision_store_list(read->decisions_store,
                                                    TRUE);
}

/* On the daemon's context: the reply, from what was read. */
static JsonNode *
notice_list_reply(ClawtDaemon *self, JsonNode *request, NoticeListRead *read)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    guint chats;
    guint decisions;
    guint grok;
    guint i;

    json_builder_begin_object(builder);

    /*
     * Whether this daemon keeps the list at all, so a client can tell
     * "nothing has needed you" from "nothing is being kept".
     */
    json_builder_set_member_name(builder, "kept");
    json_builder_add_boolean_value(builder, read->notices_store != NULL);

    json_builder_set_member_name(builder, "notices");
    json_builder_begin_array(builder);

    for (i = 0; read->notices != NULL && i < read->notices->len; i++)
        add_notice(builder, g_ptr_array_index(read->notices, i), read->muted);

    json_builder_end_array(builder);

    json_builder_set_member_name(builder, "mutes");
    json_builder_begin_array(builder);

    for (i = 0; read->mutes != NULL && i < read->mutes->len; i++) {
        ClawtNoticeMute *mute = g_ptr_array_index(read->mutes, i);

        json_builder_begin_object(builder);
        add_string(builder, "agent", mute->agent);
        json_builder_set_member_name(builder, "until");
        json_builder_add_int_value(builder, mute->until);
        json_builder_end_object(builder);
    }

    json_builder_end_array(builder);

    chats = add_chats(self, builder, read->muted, read->agent);
    decisions = add_decisions(builder, read->decisions, read->muted,
                              read->agent);
    grok = add_grok(self, builder, read->muted, read->agent, read->now);

    /*
     * The three other things that want somebody, counted here so every
     * client's bell is the same number: the badge is these plus the
     * unread alerts, and nothing a client keeps for itself.
     */
    json_builder_set_member_name(builder, "sources");
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "chats_unread");
    json_builder_add_int_value(builder, chats);
    json_builder_set_member_name(builder, "decisions_pending");
    json_builder_add_int_value(builder, decisions);
    json_builder_set_member_name(builder, "grok_attention");
    json_builder_add_int_value(builder, grok);
    json_builder_end_object(builder);

    json_builder_set_member_name(builder, "unread");
    json_builder_add_int_value(builder, read->unread);
    json_builder_set_member_name(builder, "total");
    json_builder_add_int_value(builder,
                               (gint64)chats + decisions + grok + read->unread);

    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

static void
notice_list_thread(GTask *task, gpointer source, gpointer data,
                   GCancellable *cancellable)
{
    (void)source;
    (void)cancellable;

    notice_list_read(data);
    g_task_return_boolean(task, TRUE);
}

static void
on_notice_list_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtDaemon *self = CLAWT_DAEMON(source);
    NoticeListRead *read = g_task_get_task_data(G_TASK(result));
    JsonNode *request = clawt_ipc_pending_get_request(read->pending);

    (void)user_data;

    clawt_ipc_pending_respond(g_steal_pointer(&read->pending),
                              notice_list_reply(self, request, read));
}

static JsonNode *
handle_list(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    NoticeListRead *read = g_new0(NoticeListRead, 1);
    const gchar *agent = clawt_ipc_payload_string(payload, "agent");
    gint64 limit = payload_number(payload, "limit", NOTICES_LIST_DEFAULT);
    JsonNode *reply;

    if (agent != NULL && *agent == '\0')
        agent = NULL;

    read->agent = g_strdup(agent);
    read->dismissed = clawt_ipc_payload_boolean(payload, "include_dismissed",
                                                FALSE);
    read->limit = (guint)CLAMP(limit, 0, G_MAXINT);
    read->now = clawt_daemon_notices_now(self);
    if (self->notices != NULL)
        read->notices_store = g_object_ref(self->notices);
    if (self->decisions != NULL)
        read->decisions_store = g_object_ref(self->decisions);

    /*
     * Read on a pool thread and answered from there, over a connection
     * that can be answered later; in-process, here.  The task is made
     * under the daemon's context so the answer is built there: the rooms
     * and the Grok cache it also reads belong to that context.
     */
    if (self->ipc_server != NULL &&
        clawt_ipc_server_can_defer(self->ipc_server)) {
        g_autoptr(GTask) task = NULL;

        read->pending = clawt_ipc_server_defer(self->ipc_server, request);

        if (read->pending != NULL) {
            if (self->main_context != NULL)
                g_main_context_push_thread_default(self->main_context);
            /* the daemon as the source: held until the answer is built */
            task = g_task_new(self, NULL, on_notice_list_read, NULL);
            if (self->main_context != NULL)
                g_main_context_pop_thread_default(self->main_context);

            g_task_set_task_data(task, read, notice_list_read_free);
            g_task_run_in_thread(task, notice_list_thread);
            return NULL;
        }
    }

    notice_list_read(read);
    reply = notice_list_reply(self, request, read);
    notice_list_read_free(read);

    return reply;
}

/* ── The handler ─────────────────────────────────────────────────── */

JsonNode *
clawt_daemon_handle_notice(ClawtDaemon  *self,
                           const gchar  *kind,
                           JsonNode     *request,
                           JsonObject   *payload,
                           gboolean     *handled)
{
    if (kind == NULL || !g_str_has_prefix(kind, "notice."))
        return NULL;

    *handled = TRUE;

    if (g_strcmp0(kind, "notice.list") == 0)
        return handle_list(self, request, payload);

    if (self->notices == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                   "this daemon keeps no notifications");

    /*
     * One, or all of them.  "Read" is what opening the panel does, so
     * every client sends `all` on open; one by id is the row menu's.
     */
    if (g_strcmp0(kind, "notice.read") == 0) {
        gint64 id = payload_number(payload, "id", 0);
        gboolean all = clawt_ipc_payload_boolean(payload, "all", FALSE);
        NoticeJob *job;

        if (id <= 0 && !all)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "say which notice: \"id\", or "
                                       "\"all\": true");

        job = notice_job_new(NOTICE_JOB_READ);
        job->id = all ? 0 : id;

        return notice_job_start(self, job, request);
    }

    if (g_strcmp0(kind, "notice.dismiss") == 0) {
        gint64 id = payload_number(payload, "id", 0);
        NoticeJob *job;

        if (id <= 0)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "say which notice: \"id\"");

        job = notice_job_new(NOTICE_JOB_DISMISS);
        job->id = id;

        return notice_job_start(self, job, request);
    }

    if (g_strcmp0(kind, "notice.clear") == 0) {
        const gchar *agent = clawt_ipc_payload_string(payload, "agent");
        NoticeJob *job;

        if (agent != NULL && *agent == '\0')
            agent = NULL;

        job = notice_job_new(NOTICE_JOB_CLEAR);
        job->agent = g_strdup(agent);

        return notice_job_start(self, job, request);
    }

    if (g_strcmp0(kind, "notice.mute") == 0 ||
        g_strcmp0(kind, "notice.unmute") == 0) {
        const gchar *agent = clawt_ipc_payload_string(payload, "agent");
        gboolean mute = g_strcmp0(kind, "notice.mute") == 0;
        gint64 now = clawt_daemon_notices_now(self);
        NoticeJob *job;

        if (agent == NULL || *agent == '\0')
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "say which agent: \"agent\"");

        if (mute) {
            gint64 until = payload_number(payload, "until", 0);

            /*
             * Only an agent the fleet has: a mute for a typo would sit
             * in the table silencing nothing, and the person who typed
             * it would believe the real one was quiet.
             */
            if (clawt_config_get_agent(self->config, agent) == NULL)
                return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                           "there is no agent by that id");

            if (until != 0 && until <= now)
                return clawt_ipc_error_new(
                    request, CLAWT_ERROR_INVALID_ARGUMENT,
                    "\"until\" is in the past; leave it out to mute "
                    "until unmuted");

            job = notice_job_new(NOTICE_JOB_MUTE);
            job->until = until;
        } else {
            /*
             * Nor an unmute for a typo, which left the muted one muted.
             * A removed agent's own mute can still be taken off.
             */
            if (clawt_config_get_agent(self->config, agent) == NULL &&
                g_hash_table_lookup(mutes_table(self), agent) == NULL)
                return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                           "there is no agent by that id");

            job = notice_job_new(NOTICE_JOB_UNMUTE);
        }

        job->agent = g_strdup(agent);

        return notice_job_start(self, job, request);
    }

    {
        g_autofree gchar *message = g_strdup_printf(
            "this daemon does not understand '%s'", kind);

        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                   message);
    }
}

/*
 * The table first, unlike a mute: nothing may announce the agent under
 * its new id before the mute it had is in force for it.
 */
void
clawt_daemon_notices_rename_agent(ClawtDaemon *self, const gchar *from,
                                  const gchar *to)
{
    const gint64 *until;
    NoticeJob *job;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    until = self->notices_mutes != NULL
        ? g_hash_table_lookup(self->notices_mutes, from) : NULL;

    if (until == NULL)
        return;

    mutes_set(self, to, *until);
    g_hash_table_remove(self->notices_mutes, from);

    if (self->notices == NULL)
        return;

    job = notice_job_new(NOTICE_JOB_RENAME);
    job->agent = g_strdup(from);
    job->renamed = g_strdup(to);
    notice_job_start(self, job, NULL);
}
