/*
 * daemon-trigger.c - The receiver, and the client surface: trigger.*
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A routine is a clock; a trigger is an event.  Both end in the same
 * queued run against the same agent, so the delivery path below builds a
 * prompt and hands it to a #ClawtRoutineRunFunc -- the callback the
 * routine runner already uses -- rather than growing an execution path
 * of its own.  Two paths would differ exactly once and the difference
 * would be found by an operator rather than by a test.
 */

#include "clawtilla.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "config/clawt-secret-ref-private.h"

/*
 * How long a receipt is worth keeping, and therefore how long a retry
 * stays idempotent. Seven days: longer than any forge's retry schedule,
 * short enough that a busy fleet's database does not grow without bound.
 */
#define DELIVERY_RETENTION_SECONDS (7 * 24 * 60 * 60)

/*
 * The largest delivery that will be read.
 *
 * A megabyte is far more than any forge's push payload and far less than
 * a body worth buffering from an unauthenticated caller. Refused at the
 * headers, before the body is read and therefore before any HMAC is
 * computed over it -- a cap enforced after buffering would still refuse,
 * having already paid for the attack it exists to stop.
 */
#define MAX_DELIVERY_BYTES ((gsize)(1024 * 1024))

/* The rate limit, per endpoint. */
#define RATE_WINDOW_SECONDS (60)
#define RATE_MAX_DELIVERIES (60)

/*
 * How many runs one trigger may have in flight is `triggers.max_pending`
 * (clawt_trigger_get_max_pending()), checked inside the batch claim.
 *
 * A push that fires a five-minute run, repeated twenty times while the
 * first is still going, is twenty concurrent agents on one machine. The
 * cap is checked *after* the duplicate check on purpose: a sender
 * retrying a delivery clawtilla already accepted must stay idempotent
 * even when the queue is full, so only new work consumes a slot.
 */

/* How many fields of a body `trigger.match_test` offers to pick from. */
#define MATCH_TEST_MAX_PATHS (200)

/* ── Running ─────────────────────────────────────────────────────── */

static gboolean
trigger_is_isolated(ClawtDaemon *self, const gchar *trigger_id)
{
    ClawtTrigger *trigger = clawt_config_get_trigger(self->config,
                                                     trigger_id);

    return trigger != NULL && clawt_trigger_get_boolean(trigger, "isolate");
}

/* All clients get every result, while the primary task keeps the original
 * single-agent response member for existing consumers. */
static void
append_results(JsonBuilder *builder, JsonNode *results)
{
    JsonArray *array = json_node_get_array(results);
    guint i, failed = 0;

    for (i = 0; i < json_array_get_length(array); i++) {
        JsonObject *row = json_array_get_object_element(array, i);
        if (json_object_has_member(row, "error"))
            failed++;
        if (i == 0 && json_object_has_member(row, "task")) {
            json_builder_set_member_name(builder, "task");
            json_builder_add_string_value(builder, json_object_get_string_member(row, "task"));
        }
    }
    json_builder_set_member_name(builder, "failed");
    json_builder_add_int_value(builder, failed);
    json_builder_set_member_name(builder, "results");
    json_builder_add_value(builder, json_node_copy(results));
}

/* A recorded batch with no queued tasks is not a fired trigger. */
static gboolean
results_started(JsonNode *results)
{
    JsonArray *array = json_node_get_array(results);
    guint i;
    for (i = 0; i < json_array_get_length(array); i++) {
        if (json_object_has_member(json_array_get_object_element(array, i), "task"))
            return TRUE;
    }
    return FALSE;
}

/*
 * The #ClawtRoutineRunFunc a trigger run goes through.
 *
 * Deliberately the same signature as run_routine()'s, because it is the
 * same kind of work: a prompt nobody typed, queued behind whatever the
 * agent is already doing, reported as a task.  What differs is only the
 * room namespace and the event that is published.
 */
/*
 * A worktree trigger's delivery, once its checkout exists.
 *
 * dispatch() has already stored the task id as queued and the HTTP
 * handler has already answered, so a checkout that cannot be made fails
 * the task with the same sentence instead of changing that status.  The
 * guidance still goes first, above the payload.
 */
typedef struct {
    gchar *task_id;
    gchar *prompt;
    gchar *sender;
    gchar *target;
    gchar *directory;
} TriggerCheckout;

static void
trigger_checkout_free(gpointer data)
{
    TriggerCheckout *job = data;

    if (job == NULL)
        return;

    g_free(job->task_id);
    g_free(job->prompt);
    g_free(job->sender);
    g_free(job->target);
    g_free(job->directory);
    g_free(job);
}

static void
on_trigger_checkout(ClawtDaemon *self, ClawtTask *task,
                    ClawtCheckoutThenKind kind, const GError *error,
                    gpointer data)
{
    TriggerCheckout *job = data;
    g_autoptr(GError) deliver_error = NULL;
    g_autofree gchar *why = NULL;

    if (kind == CLAWT_CHECKOUT_THEN_DROPPED || self->tasks == NULL)
        return;

    if (kind == CLAWT_CHECKOUT_THEN_FAILED || task == NULL) {
        why = g_strdup_printf(
            "its checkout of %s could not be made: %s", job->directory,
            (error != NULL && error->message != NULL)
                ? error->message : "it failed");
        clawt_task_manager_fail(self->tasks, job->task_id, why);
        return;
    }

    /*
     * A project that has stopped taking work fails the task.  It can no
     * longer change the HTTP status: that answer already went out with
     * the task id.
     */
    if (!clawt_daemon_project_place(self, task, NULL, job->directory,
                                    FALSE, &deliver_error)) {
        clawt_task_manager_fail(self->tasks, job->task_id,
                                deliver_error->message);
        return;
    }

    clawt_task_manager_save(self->tasks, task, NULL);

    {
        g_autofree gchar *where = clawt_task_checkout_guidance(task);
        g_autofree gchar *body = g_strconcat(g_strchug(where), "\n\n",
                                             job->prompt, NULL);

        if (clawt_mailbox_router_send_to(self->router, job->sender,
                                         job->target, body, job->task_id, 0,
                                         &deliver_error) < 0)
            clawt_task_manager_fail(
                self->tasks, job->task_id,
                (deliver_error != NULL) ? deliver_error->message
                                        : "it could not be delivered");
    }
}

static const gchar *
run_trigger(const gchar *trigger_id, const gchar *agent_id,
            const gchar *prompt, gboolean by_hand, gpointer user_data,
            GError **error)
{
    ClawtDaemon *self = user_data;
    ClawtTask *task;
    g_autofree gchar *room_id = NULL;
    const gchar *sender = "user";
    const gchar *target = agent_id;

    if (clawt_agent_manager_get(self->agents, agent_id) == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "trigger '%s' names '%s', which is not an agent",
                    trigger_id, agent_id);
        return NULL;
    }

    /*
     * A room and a sender of its own, when the trigger asked for them --
     * both, for the reason the routine path documents: libreclaw's
     * session key is channel, room and sender together.
     */
    if (trigger_is_isolated(self, trigger_id)) {
        ClawtTrigger *trigger = clawt_config_get_trigger(self->config, trigger_id);
        g_autofree gchar *owner = g_strcmp0(agent_id,
            clawt_trigger_get_string(trigger, "agent")) == 0
            ? g_strdup(trigger_id) : g_strdup_printf("%s:%s", trigger_id, agent_id);
        ClawtRoom *room = clawt_room_manager_get_trigger(self->rooms,
                                                         owner,
                                                         agent_id);

        if (room != NULL) {
            room_id = g_strdup(clawt_room_get_id(room));
            sender = "trigger";
            target = room_id;
        }
    }

    task = clawt_task_manager_create(self->tasks, sender, agent_id, prompt,
                                     NULL, error);

    if (task == NULL)
        return NULL;

    /*
     * Started before it is delivered, as the routine path does: an agent
     * that answers instantly would otherwise complete a task that had
     * not been marked running, which reads as a run that never happened.
     */
    clawt_task_manager_start(self->tasks, clawt_task_get_id(task));

    /* before delivery: the ledger asks about the first turn it causes */
    clawt_daemon_note_task_source(self, clawt_task_get_id(task),
                                  CLAWT_USAGE_ORIGIN_TRIGGER, trigger_id);

    /*
     * `worktree: true`: the run's own checkout of `directory`, as for a
     * routine.  Put first, not last: a trigger's prompt ends with the
     * caller's fenced payload, and a genuine [clawtilla] line after it
     * would read as part of what the caller wrote.
     */
    {
        ClawtTrigger *trigger = clawt_config_get_trigger(self->config,
                                                         trigger_id);
        const gchar *directory = (trigger != NULL)
            ? clawt_trigger_get_string(trigger, "directory") : NULL;

        if (trigger != NULL && directory != NULL && *directory != '\0' &&
            clawt_trigger_get_boolean(trigger, "worktree")) {
            TriggerCheckout *job = g_new0(TriggerCheckout, 1);
            const gchar *task_id = clawt_task_get_id(task);

            /*
             * Same shape as a worktree routine: the id is returned before
             * git, and the guidance is prepended only once the checkout
             * exists.  by_hand is unused on this path; the signature is
             * the routine runner's.
             */
            (void)by_hand;
            job->task_id = g_strdup(task_id);
            job->prompt = g_strdup(prompt);
            job->sender = g_strdup(sender);
            job->target = g_strdup(target);
            job->directory = g_strdup(directory);
            clawt_daemon_checkout_then(self, task, directory, NULL,
                                       on_trigger_checkout, job,
                                       trigger_checkout_free);
            return task_id;
        }
    }

    if (clawt_mailbox_router_send_to(self->router, sender, target, prompt,
                                     clawt_task_get_id(task), 0, error) < 0) {
        clawt_task_manager_fail(self->tasks, clawt_task_get_id(task),
                                (error != NULL && *error != NULL)
                                    ? (*error)->message
                                    : "it could not be delivered");
        return NULL;
    }

    return clawt_task_get_id(task);
}

/*
 * A `mode: post` delivery: rendered and written into the room, and
 * nothing run.
 *
 * Through clawt_mailbox_router_note(), which records a message from
 * clawtilla without a mailbox post or a drain -- so no member of the room
 * takes a turn over it.  That is the whole point of the mode, and a
 * routed message would wake every agent in the room instead.
 */
static gboolean
post_trigger(
	ClawtDaemon       *self,
	ClawtTrigger      *trigger,
	ClawtTriggerEvent *event,
	GError           **error
){
	g_autofree gchar *body = NULL;
	const gchar *room;

	room = clawt_trigger_get_string(trigger, "room");

	if (room == NULL || *room == '\0') {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "mode is post and no room is named");
		return FALSE;
	}

	body = clawt_trigger_render_post(trigger, event);

	return clawt_mailbox_router_note(self->router, room, body, error);
}

/* ── Secrets ─────────────────────────────────────────────────────── */

static void
wipe(gchar *secret)
{
    if (secret != NULL) {
        memset(secret, 0, strlen(secret));
        g_free(secret);
    }
}

/*
 * Mints a secret, writes it 0600, and points the trigger at the file.
 *
 * From /dev/urandom through clawt_generate_token(), never g_random_*:
 * that is a Mersenne Twister, and a handful of its outputs give away
 * every other one. A predictable webhook secret is no secret at all --
 * the endpoint is public by construction.
 *
 * Returns: (transfer full): the secret, to be shown exactly once
 */
static gchar *
mint_secret(ClawtDaemon *self, ClawtTrigger *trigger, GError **error)
{
    g_autofree gchar *secrets_dir =
        clawt_config_get_path_value(self->config, "secrets.dir");
    g_autofree gchar *path = NULL;
    gchar *secret;

    if (!clawt_ensure_dir(secrets_dir, 0700, error))
        return NULL;

    secret = clawt_generate_token(error);

    if (secret == NULL)
        return NULL;

    path = clawt_trigger_secret_path(secrets_dir,
                                     clawt_trigger_get_id(trigger));

    /*
     * 0600 and no backup: a .bak of a credential is a second copy of the
     * secret nobody asked for, and it outlives the rotation that was
     * meant to retire it.
     */
    if (!clawt_write_file_atomic(path, secret, -1, 0600, FALSE, error)) {
        g_free(secret);
        return NULL;
    }

    clawt_trigger_set_secret(trigger, "secret", CLAWT_SECRET_BACKEND_FILE,
                             path);

    /*
     * Same file, another value: the kept copy is dropped, or the secret
     * this one replaces went on opening the door for the rest of its
     * minute.
     */
    if (self->trigger_secrets != NULL)
        g_hash_table_remove(self->trigger_secrets,
                            clawt_trigger_get_id(trigger));

    return secret;
}

/*
 * What a removed trigger leaves behind goes once its removal is saved:
 * the secret clawtilla minted, and its address with the handshake it
 * passed.  Both stayed, so a trigger added later under the same name
 * answered at the old address and skipped the first-delivery capture.
 * @data is the trigger's id.  A refused save removed nothing, and a
 * trigger by that name again means somebody has already added a new one,
 * whose secret is in the same file.
 */
static void
on_remove_saved(ClawtDaemon *self, const GError *refused, gpointer data)
{
    const gchar *id = data;
    g_autofree gchar *secrets_dir = NULL;
    g_autofree gchar *path = NULL;

    if (refused != NULL || clawt_config_get_trigger(self->config, id) != NULL)
        return;

    if (self->trigger_store != NULL)
        clawt_trigger_store_forget_endpoint(self->trigger_store, id);

    if (self->trigger_secrets != NULL)
        g_hash_table_remove(self->trigger_secrets, id);

    /* only the file mint_secret() writes, never one the config named */
    secrets_dir = clawt_config_get_path_value(self->config, "secrets.dir");
    path = clawt_trigger_secret_path(secrets_dir, id);

    if (g_unlink(path) != 0 && errno != ENOENT)
        g_warning("trigger %s: its secret file %s was not removed: %s", id,
                  path, g_strerror(errno));
}

/*
 * A trigger.add whose save was refused added nothing, so its freshly
 * minted secret goes too: it was left behind, a credential for an
 * endpoint that does not exist (VENTURE #828).
 */
static void
on_add_saved(ClawtDaemon *self, const GError *refused, gpointer data)
{
    (void)self;
    if (refused != NULL)
        g_unlink((const gchar *)data);
}

/*
 * What a rotation replaces, kept until its save has landed.
 *
 * The secret file and the address are changed before the configuration
 * is written, and a save that was refused left both changed: the request
 * said it had failed, the values it made were never shown, and the
 * webhook answered at neither the old address nor the new one.
 */
typedef struct {
    gchar              *id;
    gchar              *path;        /* the file mint_secret() writes */
    gchar              *old_file;    /* what it held; NULL: it was not there */
    gchar              *minted;      /* what this rotation wrote in it */
    gboolean            had_ref;
    ClawtSecretBackend  backend;
    gchar              *locator;
    gboolean            enabled;
    gchar              *endpoint;    /* NULL: it had none */
    gboolean            verified;
    gchar              *capture;
} RotateUndo;

static void
rotate_undo_free(gpointer data)
{
    RotateUndo *undo = data;

    g_free(undo->id);
    g_free(undo->path);
    wipe(undo->old_file);
    wipe(undo->minted);
    g_free(undo->locator);
    g_free(undo->endpoint);
    g_free(undo->capture);
    g_free(undo);
}

/* Everything about @trigger a rotation is about to replace. */
static RotateUndo *
rotate_undo_new(ClawtDaemon *self, ClawtTrigger *trigger)
{
    RotateUndo *undo = g_new0(RotateUndo, 1);
    g_autofree gchar *secrets_dir =
        clawt_config_get_path_value(self->config, "secrets.dir");
    g_autoptr(ClawtSecretRef) ref = clawt_trigger_get_secret(trigger,
                                                             "secret");

    undo->id = g_strdup(clawt_trigger_get_id(trigger));
    undo->path = clawt_trigger_secret_path(secrets_dir, undo->id);
    g_file_get_contents(undo->path, &undo->old_file, NULL, NULL);
    undo->enabled = clawt_trigger_get_boolean(trigger, "enabled");

    if (ref != NULL) {
        undo->had_ref = TRUE;
        undo->backend = clawt_secret_ref_get_backend(ref);
        undo->locator = g_strdup(clawt_secret_ref_get_locator(ref));
    }

    if (self->trigger_store != NULL) {
        undo->endpoint = clawt_trigger_store_endpoint_for(
            self->trigger_store, undo->id, FALSE, NULL);
        undo->verified = !clawt_trigger_store_is_pending_verification(
            self->trigger_store, undo->id);
        undo->capture = clawt_trigger_store_get_capture(self->trigger_store,
                                                        undo->id);
    }

    return undo;
}

/*
 * Puts it all back when the save was refused, unless a later rotation
 * has written the file since: that one's values are the live ones.
 */
static void
on_rotate_saved(ClawtDaemon *self, const GError *refused, gpointer data)
{
    RotateUndo *undo = data;
    ClawtTrigger *trigger;
    gchar *now = NULL;
    gboolean ours;

    if (refused == NULL)
        return;

    ours = g_file_get_contents(undo->path, &now, NULL, NULL) &&
           g_strcmp0(now, undo->minted) == 0;
    wipe(now);

    if (!ours)
        return;

    if (undo->old_file != NULL) {
        g_autoptr(GError) error = NULL;

        if (!clawt_write_file_atomic(undo->path, undo->old_file, -1, 0600,
                                     FALSE, &error))
            g_warning("trigger %s: its secret was not put back after a "
                      "rotation that could not be saved: %s", undo->id,
                      error->message);
    } else {
        g_unlink(undo->path);
    }

    if (self->trigger_secrets != NULL)
        g_hash_table_remove(self->trigger_secrets, undo->id);

    if (self->trigger_store != NULL) {
        if (undo->endpoint != NULL)
            clawt_trigger_store_restore_endpoint(self->trigger_store, undo->id,
                                                 undo->endpoint,
                                                 undo->verified,
                                                 undo->capture);
        else
            clawt_trigger_store_forget_endpoint(self->trigger_store, undo->id);
    }

    trigger = clawt_config_get_trigger(self->config, undo->id);

    if (trigger != NULL) {
        clawt_trigger_set_secret(trigger, "secret", undo->backend,
                                 undo->had_ref ? undo->locator : NULL);
        clawt_trigger_set_boolean(trigger, "enabled", undo->enabled);
    }
}

/* ── Delivery ────────────────────────────────────────────────────── */

typedef struct {
    guint        status;
    const gchar *body;
} Answer;

static gchar *
finish(Answer answer, guint *out_status)
{
    *out_status = answer.status;

    return g_strdup(answer.body);
}

/*
 * One delivery, from the socket to a queued run.
 *
 * The order of the checks is the security, and it is this:
 *
 *   1. Is there an endpoint by that name, and a trigger behind it, and
 *      is it switched on?  All three answer 404, so scanning learns
 *      nothing and a disabled trigger does not advertise that it exists.
 *      (A trigger still waiting for its first delivery is let through:
 *      the capture is how it gets switched on.)
 *   2. Does it authenticate?  Before anything is parsed, over the raw
 *      bytes, in constant time.
 *   3. Is it a duplicate?  Before the pending cap, so a retry of
 *      accepted work stays idempotent even when the queue is full.
 *   4. Is it wanted -- the event list, the repository and branch
 *      filters?  A delivery outside them is *accepted* and recorded as
 *      ignored, because a sender told "error" for something you simply
 *      did not ask for will retry it for ever.
 *   5. Is this the handshake?  The first authenticated delivery is held
 *      and shown rather than run.
 *   6. Only then does anything start.
 */
/*
 * Steps 1 of that order, on the loop and with nothing to
 * wait for: the endpoint, its trigger, and whether it is on (or still
 * waiting for its first delivery).  NULL with @answer set when the
 * delivery ends here.
 */
static ClawtTrigger *
delivery_trigger(ClawtDaemon *self, const gchar *endpoint, gchar **out_id,
                 Answer *answer)
{
    g_autofree gchar *trigger_id = NULL;
    ClawtTrigger *trigger;

    if (self->trigger_store == NULL) {
        *answer = (Answer){ 503, "no trigger store\n" };
        return NULL;
    }

    trigger_id = clawt_trigger_store_trigger_for_endpoint(self->trigger_store,
                                                          endpoint);

    if (trigger_id == NULL) {
        *answer = (Answer){ 404, "no such endpoint\n" };
        return NULL;
    }

    trigger = clawt_config_get_trigger(self->config, trigger_id);

    if (trigger == NULL) {
        *answer = (Answer){ 404, "no such endpoint\n" };
        return NULL;
    }

    /*
     * A trigger that is switched off answers exactly as one that never
     * existed, except while it waits for its first delivery (see
     * above).
     */
    if (!clawt_trigger_get_boolean(trigger, "enabled") &&
        !clawt_trigger_store_is_pending_verification(self->trigger_store,
                                                     trigger_id)) {
        *answer = (Answer){ 404, "no such endpoint\n" };
        return NULL;
    }

    *out_id = g_steal_pointer(&trigger_id);
    return trigger;
}

/*
 * Steps 2 to 6 of that order, once the secret is in hand:
 * authentication over the raw bytes, then everything after it.
 */
static gchar *
delivery_with_secret(ClawtDaemon  *self,
                     ClawtTrigger *trigger,
                     const gchar  *trigger_id,
                     GHashTable   *headers,
                     const gchar  *presented,
                     const guchar *body,
                     gsize         body_length,
                     const gchar  *secret,
                     guint        *out_status)
{
    ClawtTriggerProvider provider;
    ClawtTriggerHandler *handler;
    g_autoptr(ClawtTriggerEvent) event = NULL;
    g_autoptr(GError) error = NULL;

    provider = clawt_trigger_get_provider(trigger);

    /*
     * Configured intent first.  Forgejo also sends Gitea- and
     * GitHub-shaped headers, so sniffing cannot decide for a trigger
     * that named its provider -- and sniffing may never *widen* what a
     * configured trigger accepts. It is reached only for `generic`,
     * which is the setting that means "I did not say".
     */
    if (provider == CLAWT_TRIGGER_PROVIDER_GENERIC &&
        !clawt_trigger_has_key(trigger, "provider")) {
        ClawtTriggerProvider sniffed;

        if (clawt_trigger_sniff_provider(headers, &sniffed))
            provider = sniffed;
    }

    handler = clawt_trigger_handler_for(provider);

    /*
     * A capability URL first, and only where it is allowed.
     *
     * A sender that can name a URL and nothing else -- podomation's
     * webhook module is the one this exists for -- has no way to prove
     * anything in a header. clawt_trigger_verify_url_secret() answers
     * for the provider rather than for this call site, so a
     * `provider: forgejo` trigger goes on requiring its signature and a
     * forge cannot be opened by a string somebody put in a query.
     */
    if (!clawt_trigger_verify_url_secret(provider, secret, presented, NULL) &&
        !clawt_trigger_handler_verify(handler, secret, headers, body,
                                      body_length, &error)) {
        /*
         * Recorded without the event, because nothing here is trusted
         * enough to have been parsed. The message names no header, no
         * length and no trigger detail: a caller that cannot
         * authenticate learns only that it did not.
         */
        clawt_trigger_store_record(self->trigger_store, trigger_id, NULL,
                                   CLAWT_DELIVERY_REFUSED,
                                   error != NULL ? error->message
                                                 : "it did not authenticate",
                                   NULL);

        clawt_event_bus_emit(self->bus, "trigger.refused", trigger_id);

        return finish((Answer){ 401,
                                "no\n" }, out_status);
    }

    event = clawt_trigger_handler_normalise(handler, headers, body,
                                            body_length);

    if (event == NULL)
        return finish((Answer){ 400,
                                "that body could not be read\n" },
                      out_status);

    /*
     * The configured header, for a generic sender that names its events
     * somewhere of its own choosing. Applied here because this is the
     * only place that has both the trigger and the headers.
     */
    if (clawt_trigger_event_get_name(event) == NULL) {
        const gchar *header_name = clawt_trigger_get_string(trigger,
                                                            "header");

        if (header_name != NULL && *header_name != '\0') {
            g_autofree gchar *lowered = g_ascii_strdown(header_name, -1);

            clawt_trigger_event_set_identity(
                event, g_hash_table_lookup(headers, lowered), NULL);
        }
    }

    {
        const gchar *text = NULL;

        *out_status = clawt_daemon_trigger_deliver(self, trigger, event,
                                                   &text);

        return g_strdup(text);
    }
}

/*
 * A trigger's secret, once resolved, is kept for this long.  Every
 * delivery used to resolve it afresh before it was authenticated, so
 * anybody who knew one endpoint could make the daemon run a password
 * manager per request (VENTURE #858).  Short, so a rotated secret is
 * picked up within a minute even without a reload; a changed reference
 * is noticed at once.
 */
#define TRIGGER_SECRET_TTL_US (60 * G_USEC_PER_SEC)

/*
 * Deliveries waiting on one trigger's resolve.  Per trigger: a burst at
 * one endpoint must not answer 503 to a forge delivering to another,
 * which a daemon-wide cap of 8 did -- and GitHub does not retry a 503.
 */
#define TRIGGER_SECRET_WAITERS_MAX (8)

typedef struct _SecretResolve SecretResolve;

/*
 * How long a secret that was read is still good for checking signatures
 * with, when its program does not answer.  It checks what somebody else
 * sends, so one that was taken away has to stop working: a locked
 * password manager is bridged, for a moment, and nothing else is.
 */
#define TRIGGER_SECRET_BRIDGE_US (5 * 60 * G_USEC_PER_SEC)

/* What the daemon knows of one trigger's secret. */
typedef struct {
    gchar         *secret;      /* NULL until resolved */
    gchar         *described;   /* the reference it was resolved from */
    gint64         read_at;     /* monotonic microseconds, when it was */
    SecretResolve *inflight;    /* borrowed: the resolve under way */
} TriggerSecret;

/* One delivery, paused, waiting on its trigger's secret. */
typedef struct {
    gchar       *endpoint;
    GHashTable  *headers;
    gchar       *presented;
    GBytes      *body;
    gpointer     message;   /* the paused SoupServerMessage, owned */
} DeliveryWait;

/* One resolve in flight, and everybody waiting on it. */
struct _SecretResolve {
    ClawtDaemon *daemon;    /* reffed */
    gchar       *trigger_id;
    gchar       *described;
    GPtrArray   *waiters;   /* DeliveryWait, each taken when answered */
};

static void
trigger_secret_free(gpointer data)
{
    TriggerSecret *slot = data;

    wipe(slot->secret);
    g_free(slot->described);
    g_free(slot);
}

static void
delivery_wait_free(gpointer data)
{
    DeliveryWait *wait = data;

    g_free(wait->endpoint);
    g_hash_table_unref(wait->headers);
    g_free(wait->presented);
    g_bytes_unref(wait->body);
    g_free(wait);
}

static void
secret_resolve_free(SecretResolve *job)
{
    g_object_unref(job->daemon);
    g_free(job->trigger_id);
    g_free(job->described);
    g_ptr_array_unref(job->waiters);
    g_free(job);
}

static void
slot_wipe(TriggerSecret *slot)
{
    g_clear_pointer(&slot->secret, wipe);
    g_clear_pointer(&slot->described, g_free);
    slot->read_at = 0;
}

void
clawt_daemon_trigger_secrets_forget(ClawtDaemon *self, gboolean asked)
{
    GHashTableIter iter;
    gpointer id;
    gpointer value;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->trigger_secrets == NULL)
        return;

    g_hash_table_iter_init(&iter, self->trigger_secrets);
    while (g_hash_table_iter_next(&iter, &id, &value)) {
        TriggerSecret *slot = value;

        if (clawt_config_get_trigger(self->config, id) == NULL) {
            g_hash_table_iter_remove(&iter);
        } else if (asked) {
            /*
             * Nothing to fall back on, and one being resolved was asked
             * for before whatever the reload is about: its deliveries
             * wait for another (answer_waiter()).
             */
            slot_wipe(slot);
            slot->inflight = NULL;
        }
    }
}

void
clawt_daemon_trigger_secrets_test_age(ClawtDaemon *self, gint64 usec)
{
    GHashTableIter iter;
    gpointer value;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->trigger_secrets == NULL)
        return;

    g_hash_table_iter_init(&iter, self->trigger_secrets);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        ((TriggerSecret *)value)->read_at -= usec;
}

/* One delivery, decided with @secret; it is over with. */
static void
deliver_now(ClawtDaemon *self, ClawtTrigger *trigger, const gchar *trigger_id,
            DeliveryWait *wait, const gchar *secret)
{
    guint status = 0;
    gsize length = 0;
    gconstpointer bytes = g_bytes_get_data(wait->body, &length);
    g_autofree gchar *text = delivery_with_secret(self, trigger, trigger_id,
                                                  wait->headers,
                                                  wait->presented, bytes,
                                                  length, secret, &status);

    clawt_webhook_ingress_answer(wait->message, status, text);
    delivery_wait_free(wait);
}

static void on_delivery_secret(GObject *source, GAsyncResult *result,
                               gpointer data);

/*
 * One delivery that got past step 1, taken: decided now when its
 * trigger's secret is in hand, and when it has been read otherwise.
 */
static void
deliver_when_read(ClawtDaemon *self, ClawtTrigger *trigger,
                  const gchar *trigger_id, DeliveryWait *wait)
{
    g_autoptr(ClawtSecretRef) ref = clawt_trigger_get_secret(trigger,
                                                             "secret");
    g_autofree gchar *secrets_dir = NULL;
    g_autofree gchar *described = NULL;
    TriggerSecret *slot;
    SecretResolve *job;

    /* No secret to fetch: nothing waits, so it is decided now. */
    if (ref == NULL) {
        deliver_now(self, trigger, trigger_id, wait, NULL);
        return;
    }

    if (self->trigger_secrets == NULL)
        self->trigger_secrets = g_hash_table_new_full(
            g_str_hash, g_str_equal, g_free, trigger_secret_free);

    described = clawt_secret_ref_describe(ref);
    slot = g_hash_table_lookup(self->trigger_secrets, trigger_id);
    if (slot == NULL) {
        slot = g_new0(TriggerSecret, 1);
        g_hash_table_insert(self->trigger_secrets, g_strdup(trigger_id), slot);
    }

    /* Kept, but from a reference the configuration names no longer. */
    if (slot->secret != NULL && g_strcmp0(slot->described, described) != 0)
        slot_wipe(slot);

    if (slot->secret != NULL &&
        g_get_monotonic_time() - slot->read_at < TRIGGER_SECRET_TTL_US) {
        deliver_now(self, trigger, trigger_id, wait, slot->secret);
        return;
    }

    /* A resolve of a reference since replaced is not waited on. */
    job = slot->inflight;
    if (job != NULL && g_strcmp0(job->described, described) != 0)
        job = NULL;

    if (job != NULL && job->waiters->len >= TRIGGER_SECRET_WAITERS_MAX) {
        clawt_webhook_ingress_answer(wait->message, 503, "busy; try again\n");
        delivery_wait_free(wait);
        return;
    }

    if (job != NULL) {
        g_ptr_array_add(job->waiters, wait);
        return;
    }

    job = g_new0(SecretResolve, 1);
    job->daemon = g_object_ref(self);
    job->trigger_id = g_strdup(trigger_id);
    job->described = g_steal_pointer(&described);
    job->waiters = g_ptr_array_new();
    g_ptr_array_add(job->waiters, wait);
    slot->inflight = job;

    secrets_dir = clawt_config_get_path_value(self->config, "secrets.dir");
    g_main_context_push_thread_default(self->main_context);
    clawt_secret_ref_resolve_async(ref, secrets_dir,
        (guint)clawt_config_get_int(self->config,
                                    "secrets.command_timeout_seconds"),
        NULL, on_delivery_secret, job);
    g_main_context_pop_thread_default(self->main_context);
}

/*
 * One waiter, once a secret has been read.  Step 1 is asked again: the
 * trigger may have been removed, switched off or given another secret
 * while the delivery waited, and it is judged as if it arrived now.
 * @current is whether the secret is still the one to judge it with; if
 * not, it waits for that one.
 */
static void
answer_waiter(ClawtDaemon *self, SecretResolve *job, DeliveryWait *wait,
              const gchar *secret, gboolean current)
{
    g_autofree gchar *trigger_id = NULL;
    g_autofree gchar *described = NULL;
    g_autoptr(ClawtSecretRef) ref = NULL;
    Answer answer = { 503, "stopping; try again\n" };
    ClawtTrigger *trigger = NULL;

    /*
     * With no store the daemon stopped while the secret resolved.
     * Nothing can record this delivery any more, so nothing may act on
     * it, and the forge shows it as one that failed and can be sent
     * again.
     */
    if (self->trigger_store != NULL && self->config != NULL)
        trigger = delivery_trigger(self, wait->endpoint, &trigger_id, &answer);

    if (trigger == NULL) {
        clawt_webhook_ingress_answer(wait->message, answer.status,
                                     answer.body);
        delivery_wait_free(wait);
        return;
    }

    ref = clawt_trigger_get_secret(trigger, "secret");
    if (ref != NULL)
        described = clawt_secret_ref_describe(ref);

    if (current && g_strcmp0(trigger_id, job->trigger_id) == 0 &&
        g_strcmp0(described, job->described) == 0)
        deliver_now(self, trigger, trigger_id, wait, secret);
    else
        deliver_when_read(self, trigger, trigger_id, wait);
}

/* The secret is in: keep it, then answer everybody who waited for it. */
static void
on_delivery_secret(GObject *source, GAsyncResult *result, gpointer data)
{
    SecretResolve *job = data;
    ClawtDaemon *self = job->daemon;
    g_autoptr(GError) error = NULL;
    gboolean unanswered = FALSE;
    gchar *secret = clawt_secret_ref_resolve_finish_full(result, &unanswered,
                                                         &error);
    TriggerSecret *slot;
    gboolean current;
    guint i;

    (void)source;

    slot = self->trigger_secrets != NULL
        ? g_hash_table_lookup(self->trigger_secrets, job->trigger_id) : NULL;
    current = slot != NULL && slot->inflight == job;

    if (current) {
        slot->inflight = NULL;

        if (secret != NULL) {
            slot_wipe(slot);
            slot->secret = g_strdup(secret);
            slot->described = g_strdup(job->described);
            slot->read_at = g_get_monotonic_time();
        } else {
            /*
             * A failure is not kept: the next delivery tries again.  The
             * secret is, for a moment, if the program may only have been
             * locked; a file or a variable that is gone has been taken
             * away, and with nothing to check a signature against every
             * waiter is refused.
             */
            if (!unanswered || slot->secret == NULL ||
                g_strcmp0(slot->described, job->described) != 0 ||
                g_get_monotonic_time() - slot->read_at >=
                    TRIGGER_SECRET_BRIDGE_US)
                slot_wipe(slot);
            else
                secret = g_strdup(slot->secret);

            g_warning("trigger '%s': could not resolve %s: %s; %s",
                      job->trigger_id, job->described, error->message,
                      secret != NULL
                          ? "still using the one it had, for a few minutes"
                          : "its deliveries are refused until it can be");
        }
    }

    for (i = 0; i < job->waiters->len; i++)
        answer_waiter(self, job, g_ptr_array_index(job->waiters, i), secret,
                      current);

    wipe(secret);
    secret_resolve_free(job);
}

/*
 * The listener's door: in that order, with the secret resolved
 * on a worker after the checks that need nothing (step 1).  It was
 * resolved on the loop before them: a locked pass store held the daemon
 * for the command's whole timeout on every request, and anybody who
 * could reach the port could repeat it (VENTURE #771).  And then it was
 * resolved on a worker for every request, under one daemon-wide cap, so
 * eight junk requests at one endpoint answered 503 to every other
 * trigger (VENTURE #858).  Now a trigger's secret is kept for
 * TRIGGER_SECRET_TTL_US, one resolve per trigger is ever in flight, and
 * the deliveries that arrive meanwhile wait on it, at most
 * TRIGGER_SECRET_WAITERS_MAX per trigger.
 */
static void
on_delivery_async(const gchar *endpoint,
                  GHashTable  *headers,
                  const gchar *presented,
                  GBytes      *body,
                  gpointer     message,
                  gpointer     user_data)
{
    ClawtDaemon *self = user_data;
    g_autofree gchar *trigger_id = NULL;
    Answer answer = { 0, NULL };
    ClawtTrigger *trigger = delivery_trigger(self, endpoint, &trigger_id,
                                             &answer);
    DeliveryWait *wait;

    if (trigger == NULL) {
        clawt_webhook_ingress_answer(message, answer.status, answer.body);
        g_hash_table_unref(headers);
        g_bytes_unref(body);
        return;
    }

    wait = g_new0(DeliveryWait, 1);
    wait->endpoint = g_strdup(endpoint);
    wait->headers = headers;
    wait->presented = g_strdup(presented);
    wait->body = body;
    wait->message = message;

    deliver_when_read(self, trigger, trigger_id, wait);
}

/*
 * Everything after authentication, for a delivery from any door.
 *
 * The webhook listener reaches it with a body it has just verified, and
 * the VENTURE business-event replay with an event it read back over an
 * authenticated API.  One function, so a replayed delivery meets the
 * same deduplication, filters and handshake as a pushed one -- two paths
 * would differ exactly once, and the difference would be an agent run
 * twice for one invoice.
 */
guint
clawt_daemon_trigger_deliver(ClawtDaemon        *self,
                             ClawtTrigger       *trigger,
                             ClawtTriggerEvent  *event,
                             const gchar       **out_text)
{
    const gchar *trigger_id = clawt_trigger_get_id(trigger);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *reason = NULL;
    g_autoptr(JsonNode) results = NULL;

    /* Every exit names its status and the sentence the sender is told. */
#define DELIVER_RETURN(code_, body_) \
    do { *out_text = (body_); return (guint)(code_); } while (0)

    /*
     * Deduplication, before the pending-run cap.
     *
     * A forge that retries a delivery clawtilla already accepted must
     * get the same answer however full the queue is -- otherwise a busy
     * trigger turns a retry into a refusal, the forge retries harder,
     * and the queue stays full because of the retries.
     */
    if (clawt_trigger_store_seen_delivery(
            self->trigger_store, trigger_id,
            clawt_trigger_event_get_delivery_id(event)))
        DELIVER_RETURN(200, "already had that one\n");

    if (clawt_trigger_store_recent_count(self->trigger_store, trigger_id,
                                         RATE_WINDOW_SECONDS)
        >= RATE_MAX_DELIVERIES) {
        /*
         * Unkeyed, as the 503 and max_pending refusals are: the sender
         * is told to come back, and a receipt keyed on its delivery id
         * answered the retry "already had that one" -- a catch-up page
         * past the limit lost every event after the sixtieth (VENTURE
         * #757).
         */
        clawt_trigger_store_record_unkeyed(self->trigger_store, trigger_id,
                                           event, CLAWT_DELIVERY_REFUSED,
                                           "more deliveries than this "
                                           "trigger's rate limit allows");

        DELIVER_RETURN(429, "slow down\n");
    }

    /*
     * A VENTURE ticket or comment changed: the task mirror reads VENTURE
     * back now rather than at its next minute (0.45.0).  Only a wake-up
     * -- the mirror reads with each agent's own token and acts on what it
     * finds, never on what the webhook says -- and the trigger runs as
     * configured as well.
     */
    if (clawt_trigger_event_get_provider(event) ==
            CLAWT_TRIGGER_PROVIDER_VENTURE &&
        g_str_has_prefix(clawt_trigger_event_get_name(event) != NULL
                             ? clawt_trigger_event_get_name(event) : "",
                         "ticket") &&
        self->venture_mirror != NULL)
        clawt_venture_mirror_poll(self->venture_mirror);

    /*
     * A trigger whose own configuration cannot be acted on -- a match
     * filter that does not read, a post with no room -- refuses rather
     * than acting on a filter or a destination it does not have.  503 and
     * an unkeyed receipt, so the sender's retry after the fix is taken
     * rather than answered "already had that one".
     */
    if (!clawt_trigger_validate(trigger, &error)) {
        g_autofree gchar *why = g_strdup_printf(
            "this trigger's configuration cannot be used: %s",
            error->message);

        clawt_trigger_store_record_unkeyed(self->trigger_store, trigger_id,
                                           event, CLAWT_DELIVERY_FAILED,
                                           why);

        DELIVER_RETURN(503, "this trigger is misconfigured; inspect "
                            "deliveries\n");
    }

    if (!clawt_trigger_accepts_event(trigger,
                                     clawt_trigger_event_get_name(event))) {
        clawt_trigger_store_record(self->trigger_store, trigger_id, event,
                                   CLAWT_DELIVERY_IGNORED,
                                   "the event is not in this trigger's "
                                   "events list", NULL);

        /*
         * 200, not 4xx.  A sender told "error" for a delivery clawtilla
         * deliberately did not want will keep retrying it, and a forge's
         * retry schedule outlives anybody's patience.
         */
        DELIVER_RETURN(200, "not wanted\n");
    }

    if (!clawt_trigger_accepts_delivery(trigger, event, &reason)) {
        clawt_trigger_store_record(self->trigger_store, trigger_id, event,
                                   CLAWT_DELIVERY_IGNORED, reason, NULL);

        DELIVER_RETURN(200, "not wanted\n");
    }

    /*
     * The handshake.
     *
     * The first authenticated delivery is captured and shown rather than
     * run, so somebody can read what the caller actually sends before an
     * agent acts on it. A trigger cannot be both enabled and pending --
     * `trigger.add` starts it disabled, and enabling it is the step that
     * says the captured body was what you expected.
     */
    if (clawt_trigger_store_is_pending_verification(self->trigger_store,
                                                    trigger_id)) {
        clawt_trigger_store_capture(self->trigger_store, trigger_id, event,
                                    NULL);
        clawt_trigger_store_record(self->trigger_store, trigger_id, event,
                                   CLAWT_DELIVERY_CAPTURED,
                                   "held for you to look at, because this "
                                   "is the first delivery this trigger has "
                                   "authenticated", NULL);

        clawt_event_bus_emit(self->bus, "trigger.verified", trigger_id);

        DELIVER_RETURN(200, "captured\n");
    }

    /*
     * A post spends nothing and holds no slot, so the pending cap does
     * not apply to it -- but deduplication does, through the keyed
     * receipt, so a forge retrying a post does not post it twice.
     */
    if (clawt_trigger_get_mode(trigger) == CLAWT_TRIGGER_MODE_POST) {
        g_autofree gchar *where = NULL;

        if (!post_trigger(self, trigger, event, &error)) {
            g_autofree gchar *why = g_strdup_printf(
                "it could not be posted: %s", error->message);

            clawt_trigger_store_record_unkeyed(self->trigger_store,
                                               trigger_id, event,
                                               CLAWT_DELIVERY_FAILED, why);

            DELIVER_RETURN(503, "it could not be posted; inspect "
                                "deliveries\n");
        }

        where = g_strdup_printf("posted into '%s'; no agent was run",
                                clawt_trigger_get_string(trigger, "room"));
        clawt_trigger_store_record(self->trigger_store, trigger_id, event,
                                   CLAWT_DELIVERY_POSTED, where, NULL);
        clawt_event_bus_emit(self->bus, "trigger.posted", trigger_id);

        DELIVER_RETURN(200, "posted\n");
    }

    results = clawt_trigger_dispatch(trigger, self->trigger_store, event,
        clawt_trigger_event_get_delivery_id(event), run_trigger, self, &error);
    if (results == NULL) {
        /*
         * Over the cap is the one refusal the sender is asked to retry
         * and the one most likely to go unseen: a fan-out of push events
         * meeting a trigger already at max_pending.  So it is recorded --
         * unkeyed, so the retry the 429 invites is not then a duplicate
         * -- and is never only a status code in a forge's log.
         */
        if (error != NULL && error->code == CLAWT_ERROR_LOOP_LIMIT) {
            g_autofree gchar *why = g_strdup_printf(
                "dropped: %s (max_pending is %u, with %u unfinished)",
                error->message, clawt_trigger_get_max_pending(trigger),
                clawt_trigger_store_count_unfinished(self->trigger_store,
                                                     trigger_id));

            clawt_trigger_store_record_unkeyed(self->trigger_store,
                                               trigger_id, event,
                                               CLAWT_DELIVERY_DROPPED, why);

            /*
             * And published, because a receipt is only read by somebody
             * who already suspects the trigger.  A forge shows a 429 in
             * a log nobody opens; a pod can bind this and say so.
             */
            {
                g_autoptr(ClawtEvent) dropped =
                    clawt_event_new("trigger.dropped", trigger_id);
                const gchar *delivery =
                    clawt_trigger_event_get_delivery_id(event);

                clawt_event_set_detail(dropped, "reason", why);
                if (delivery != NULL)
                    clawt_event_set_detail(dropped, "delivery", delivery);
                clawt_event_set_detail_int(
                    dropped, "max_pending",
                    clawt_trigger_get_max_pending(trigger));
                clawt_event_bus_publish(self->bus, dropped);
            }

            DELIVER_RETURN(429, "this trigger has as many runs unfinished "
                                "as it allows; retry later\n");
        }

        DELIVER_RETURN(503, "batch could not be reserved or recorded; inspect deliveries\n");
    }

    if (!results_started(results))
        DELIVER_RETURN(200, "no recipients started; inspect deliveries\n");
    clawt_event_bus_emit(self->bus, "trigger.fired", trigger_id);

    DELIVER_RETURN(200, "accepted\n");
}

/* ── Lifecycle ───────────────────────────────────────────────────── */

void
clawt_daemon_triggers_prune(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->trigger_store != NULL)
        clawt_trigger_store_prune(self->trigger_store,
                                  DELIVERY_RETENTION_SECONDS);
}

void
clawt_daemon_triggers_start(ClawtDaemon *self)
{
    g_autofree gchar *path = NULL;
    g_autoptr(GError) error = NULL;
    guint16 port;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    path = g_build_filename(self->state_dir, "triggers.db", NULL);
    self->trigger_store = clawt_trigger_store_new(path, &error);

    /*
     * A store that cannot open is a warning, not a refusal to start.
     * Losing the receipts is bad; losing the fleet because of it is
     * worse, and every other surface still works.
     */
    if (self->trigger_store == NULL) {
        g_warning("triggers: %s", error->message);
        return;
    }

    clawt_daemon_triggers_prune(self);

    /*
     * A run that ended while no store was open -- before this start, or
     * under a daemon that never marked one finished at all -- still
     * holds its slot. Settled here against the restored tasks, so a
     * trigger stuck at max_pending takes deliveries again without
     * anybody editing its database. A task the manager no longer knows
     * is not in flight either.
     */
    {
        g_autoptr(GPtrArray) open =
            clawt_trigger_store_list_unfinished_tasks(self->trigger_store);
        guint i;

        for (i = 0; open != NULL && i < open->len; i++) {
            const gchar *task_id = g_ptr_array_index(open, i);
            ClawtTask *task = self->tasks != NULL
                ? clawt_task_manager_get(self->tasks, task_id) : NULL;

            if (task == NULL || clawt_task_is_finished(task))
                clawt_trigger_store_finish(self->trigger_store, task_id);
        }
    }

    /*
     * Every configured trigger gets its endpoint now rather than on its
     * first delivery, so `trigger.list` can print an address for one
     * somebody added by editing the file by hand.
     */
    {
        GPtrArray *triggers = clawt_config_get_triggers(self->config);
        guint i;

        for (i = 0; triggers != NULL && i < triggers->len; i++) {
            ClawtTrigger *trigger = g_ptr_array_index(triggers, i);
            g_autoptr(GError) local = NULL;
            g_autofree gchar *endpoint = clawt_trigger_store_endpoint_for(
                self->trigger_store, clawt_trigger_get_id(trigger), TRUE,
                &local);

            if (endpoint == NULL)
                g_warning("triggers: '%s' has no endpoint: %s",
                          clawt_trigger_get_id(trigger),
                          local != NULL ? local->message : "unknown");
        }
    }

    if (!clawt_config_get_boolean(self->config, "daemon.webhook_enabled"))
        return;

    /* Refused rather than cut down to a port nobody configured. */
    if (!clawt_config_get_port(self->config, "daemon.webhook_port", &port,
                               &error)) {
        g_warning("triggers: %s; nothing can trigger this fleet from "
                  "outside until it is", error->message);
        return;
    }

    self->ingress = clawt_webhook_ingress_new(port, MAX_DELIVERY_BYTES);

    clawt_webhook_ingress_set_deliver_async_func(self->ingress,
                                                 on_delivery_async, self);

    if (!clawt_webhook_ingress_start(
            self->ingress,
            clawt_config_get_boolean(self->config, "daemon.tailscale"),
            &error)) {
        /*
         * The receiver failing is a warning rather than a refusal to
         * start, for the same reason the decision store's is: a fleet
         * that will not come up because a port is held is worse than one
         * that comes up unable to take deliveries and says so.
         */
        g_warning("triggers: the receiver could not listen on port %u: %s"
                  " -- no deliveries will arrive", (guint)port,
                  error->message);
        g_clear_object(&self->ingress);
        return;
    }

    /*
     * Announced from what was bound rather than from what was asked
     * for. A convenience address whose bind failed is exactly the
     * interesting case, and naming the request would say it was
     * reachable there.
     */
    {
        GPtrArray *where = clawt_webhook_ingress_get_addresses(self->ingress);
        guint i;

        for (i = 0; where != NULL && i < where->len; i++)
            g_message("webhooks: accepting deliveries at "
                      "http://%s:%u/hooks/... -- `clawtilla trigger list` "
                      "prints each endpoint",
                      (const gchar *)g_ptr_array_index(where, i),
                      (guint)port);
    }
}

void
clawt_daemon_triggers_task_settled(ClawtDaemon *self, ClawtTask *task)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(task != NULL);

    if (self->trigger_store == NULL || !clawt_task_is_finished(task))
        return;

    clawt_trigger_store_finish(self->trigger_store, clawt_task_get_id(task));
}

void
clawt_daemon_triggers_stop(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->ingress != NULL) {
        clawt_webhook_ingress_stop(self->ingress);
        g_clear_object(&self->ingress);
    }

    g_clear_object(&self->trigger_store);

    /* Wiped as they go; a resolve still in flight answers its waiters. */
    g_clear_pointer(&self->trigger_secrets, g_hash_table_unref);
}

/* ── The client surface ──────────────────────────────────────────── */

/*
 * One trigger, as a client sees it.
 *
 * The fields come from the schema rather than a list here, for the
 * reason the routine and integration ones do: a list in the daemon and a
 * list in the schema drift, and the drift is silent.
 *
 * With one exception that is not a drift risk but a rule:
 * %CLAWT_SCHEMA_SECRET is skipped outright. The generic loop would
 * otherwise read `secret` as a string and put the reference -- and for
 * an env or command backend, effectively the credential's whereabouts --
 * into every listing every client makes.
 */
static void
add_trigger_object(ClawtDaemon *self, JsonBuilder *builder,
                   ClawtTrigger *trigger)
{
    const gchar *id = clawt_trigger_get_id(trigger);
    const ClawtSchemaEntry *entries;
    gsize n_entries = 0;
    gsize k;

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "id");
    json_builder_add_string_value(builder, id);

    entries = clawt_config_schema_get(&n_entries);

    for (k = 0; k < n_entries; k++) {
        const gchar *leaf;

        if (!g_str_has_prefix(entries[k].key, "triggers."))
            continue;

        leaf = entries[k].key + strlen("triggers.");

        if (strchr(leaf, '.') != NULL || g_strcmp0(leaf, "id") == 0)
            continue;

        switch (entries[k].type) {
        case CLAWT_SCHEMA_SECRET:
            /*
             * Never. A secret's value must not reach an IPC response,
             * and neither must the reference: `{command: pass show
             * fleet/trigger-x}` names where the credential lives, to
             * every client on the tailnet.
             */
            break;

        case CLAWT_SCHEMA_BOOLEAN:
            json_builder_set_member_name(builder, leaf);
            json_builder_add_boolean_value(
                builder, clawt_trigger_get_boolean(trigger, leaf));
            break;

        case CLAWT_SCHEMA_INT:
            json_builder_set_member_name(builder, leaf);

            /*
             * The cap the daemon actually applies, not the number in the
             * file: an out-of-range hand edit reads as the default, and an
             * editor showing the typed value would show a cap nothing
             * enforces.
             */
            if (g_strcmp0(leaf, "max_pending") == 0)
                json_builder_add_int_value(
                    builder, clawt_trigger_get_max_pending(trigger));
            else
                json_builder_add_int_value(
                    builder, clawt_trigger_get_int(trigger, leaf));
            break;

        case CLAWT_SCHEMA_LIST_OF: {
            /*
             * `match` is the one list of mappings a trigger holds.  One
             * that cannot be read is reported as the error rather than as
             * an empty list: an editor showing no rows would invite a
             * save that quietly deletes the filter somebody wrote.  The
             * member is `match_error`; all three clients read it.
             */
            g_autoptr(GError) local = NULL;
            g_autoptr(GPtrArray) matches = clawt_trigger_get_match(trigger,
                                                                   &local);
            guint v;

            if (matches == NULL) {
                g_autofree gchar *member = g_strdup_printf("%s_error", leaf);

                json_builder_set_member_name(builder, member);
                json_builder_add_string_value(builder, local->message);
                break;
            }

            json_builder_set_member_name(builder, leaf);
            json_builder_begin_array(builder);

            for (v = 0; v < matches->len; v++) {
                ClawtTriggerMatch *match = g_ptr_array_index(matches, v);

                json_builder_begin_object(builder);
                json_builder_set_member_name(builder, "path");
                json_builder_add_string_value(builder, match->path);
                json_builder_set_member_name(builder, "value");
                json_builder_add_string_value(builder, match->value);
                json_builder_end_object(builder);
            }

            json_builder_end_array(builder);
            break;
        }

        case CLAWT_SCHEMA_STRING_LIST: {
            g_auto(GStrv) values = clawt_trigger_get_string_list(trigger,
                                                                 leaf);
            guint v;

            json_builder_set_member_name(builder, leaf);
            json_builder_begin_array(builder);

            for (v = 0; values != NULL && values[v] != NULL; v++)
                json_builder_add_string_value(builder, values[v]);

            json_builder_end_array(builder);
            break;
        }

        default: {
            const gchar *value = clawt_trigger_get_string(trigger, leaf);

            if (value == NULL)
                break;

            json_builder_set_member_name(builder, leaf);
            json_builder_add_string_value(builder, value);
            break;
        }
        }
    }

    /*
     * Whether a secret is configured at all, which is not the secret.
     * A trigger with none authenticates nothing and would refuse every
     * delivery, and "it is silently refusing everything" is exactly the
     * state a listing has to be able to show.
     */
    {
        g_autoptr(ClawtSecretRef) ref = clawt_trigger_get_secret(trigger,
                                                                 "secret");

        json_builder_set_member_name(builder, "has_secret");
        json_builder_add_boolean_value(builder, ref != NULL);
    }

    if (self->trigger_store != NULL) {
        g_autofree gchar *endpoint = clawt_trigger_store_endpoint_for(
            self->trigger_store, id, FALSE, NULL);
        gboolean pending = clawt_trigger_store_is_pending_verification(
            self->trigger_store, id);

        if (endpoint != NULL) {
            json_builder_set_member_name(builder, "endpoint");
            json_builder_add_string_value(builder, endpoint);
        }

        json_builder_set_member_name(builder, "pending_verification");
        json_builder_add_boolean_value(builder, pending);

        json_builder_set_member_name(builder, "unfinished");
        json_builder_add_int_value(
            builder, clawt_trigger_store_count_unfinished(self->trigger_store,
                                                          id));
    }

    /*
     * Where the receiver is listening, so a client can print a whole URL
     * rather than asking somebody to assemble one. Absent when nothing
     * is listening, which is how a client knows to say so.
     */
    if (self->ingress != NULL) {
        GPtrArray *where = clawt_webhook_ingress_get_addresses(self->ingress);
        guint i;

        json_builder_set_member_name(builder, "listening");
        json_builder_begin_array(builder);

        for (i = 0; where != NULL && i < where->len; i++) {
            g_autofree gchar *base = g_strdup_printf(
                "http://%s:%u",
                (const gchar *)g_ptr_array_index(where, i),
                (guint)clawt_webhook_ingress_get_port(self->ingress));

            json_builder_add_string_value(builder, base);
        }

        json_builder_end_array(builder);
    }

    json_builder_end_object(builder);
}

/*
 * A posted list: an array, or a comma-separated string, because that is
 * what a command line and an HTML form both produce, and both reach these
 * handlers.
 */
static GStrv
posted_list(
	JsonObject  *payload,
	const gchar *member
){
	const gchar *text = clawt_ipc_payload_string(payload, member);
	GStrv values;
	guint i;

	if (text == NULL)
		return clawt_ipc_payload_strv(payload, member);

	if (*text == '\0')
		return NULL;

	values = g_strsplit(text, ",", -1);
	for (i = 0; values[i] != NULL; i++)
		g_strstrip(values[i]);

	return values;
}

/*
 * Applies the posted fields, dispatching on what the schema says each
 * one is.
 *
 * A list written as a scalar is accepted, echoed back, saved, and read
 * as the default -- so `events: push` would silently mean "every event"
 * rather than "only push", which is the widest possible reading of the
 * narrowest possible instruction.
 */
static void
apply_trigger_fields(ClawtTrigger *trigger, JsonObject *payload)
{
    const ClawtSchemaEntry *entries;
    gsize n_entries = 0;
    gsize i;

    entries = clawt_config_schema_get(&n_entries);

    for (i = 0; i < n_entries; i++) {
        const gchar *leaf;

        if (!g_str_has_prefix(entries[i].key, "triggers."))
            continue;

        leaf = entries[i].key + strlen("triggers.");

        if (strchr(leaf, '.') != NULL || g_strcmp0(leaf, "id") == 0 ||
            !json_object_has_member(payload, leaf))
            continue;

        /* Not set: the key goes, and its default is what is read again. */
        if ((entries[i].type == CLAWT_SCHEMA_BOOLEAN ||
             entries[i].type == CLAWT_SCHEMA_INT) &&
            clawt_daemon_field_cleared(payload, leaf)) {
            clawt_trigger_set_string(trigger, leaf, NULL);
            continue;
        }

        switch (entries[i].type) {
        case CLAWT_SCHEMA_SECRET:
            /*
             * There is deliberately no way to post a secret. It is
             * generated by the daemon and shown once; a client that
             * could send one would have it in a JSON frame, a log and
             * possibly a shell history.
             */
            break;

        case CLAWT_SCHEMA_BOOLEAN:
            clawt_trigger_set_boolean(
                trigger, leaf,
                clawt_ipc_payload_boolean(payload, leaf, FALSE));
            break;

        case CLAWT_SCHEMA_INT:
            clawt_trigger_set_int(trigger, leaf,
                                  clawt_ipc_payload_int(payload, leaf, 0));
            break;

        case CLAWT_SCHEMA_LIST_OF: {
            /*
             * Already checked by check_trigger_fields(), so a parse that
             * fails here is a payload that changed underneath us -- and
             * the safe reading of that is to leave the filter alone.
             */
            g_autoptr(GPtrArray) matches = clawt_trigger_match_from_json(
                json_object_get_member(payload, leaf), NULL);

            if (matches != NULL)
                clawt_trigger_set_match(trigger, matches);
            break;
        }

        case CLAWT_SCHEMA_STRING_LIST: {
            g_auto(GStrv) values = posted_list(payload, leaf);

            clawt_trigger_set_string_list(trigger, leaf,
                                          (const gchar *const *)values);
            break;
        }

        case CLAWT_SCHEMA_ENUM: {
            /*
             * An empty choice is "the default", written as no key at all
             * -- an empty string would be a value the enum does not have
             * and warned about at every load.
             */
            const gchar *nick = clawt_ipc_payload_string(payload, leaf);

            clawt_trigger_set_string(trigger, leaf,
                                     (nick != NULL && *nick != '\0')
                                         ? nick : NULL);
            break;
        }

        default: {
            const gchar *text = clawt_ipc_payload_string(payload, leaf);

            /*
             * An emptied box is a key that is not set.  The two a trigger
             * cannot be without keep the blank, which the check at load
             * names; both are missing either way.
             */
            if (text != NULL && *text == '\0' &&
                (entries[i].flags & CLAWT_SCHEMA_FLAG_REQUIRED) == 0)
                text = NULL;

            clawt_trigger_set_string(trigger, leaf, text);
            break;
        }
        }
    }
}

/*
 * Everything trigger.add and trigger.update would write, checked before
 * any of it is.
 *
 * "Never accept a value the same daemon can already prove it will refuse
 * later": a match the loader would reject, a max_pending outside 1-50, a
 * mode the enum does not have, or a post with no room would otherwise be
 * saved, reported as saved, and turned into a load warning and a trigger
 * that refuses every delivery.  @trigger is the saved entry, or %NULL
 * when adding, and fills in whatever the payload leaves alone -- so
 * setting `mode: post` on a trigger that already has a room is fine, and
 * clearing the room of a post trigger is not.
 */
static gboolean
check_trigger_fields(
	ClawtDaemon   *self,
	ClawtTrigger  *trigger,
	JsonObject    *payload,
	GError       **error
){
	ClawtTriggerMode mode;
	const gchar *room;

	if (!clawt_daemon_text_ok(payload, error) ||
	    !clawt_daemon_fields_typed(payload, "triggers.", error))
		return FALSE;

	/*
	 * Who it runs and where it reports are there now.  An unknown one was
	 * saved and refused at every delivery instead, a long way from the
	 * typo.  What the entry already names may stay: a client sends every
	 * field back, and a trigger outlives an agent that is removed.
	 */
	{
		const gchar *agent = clawt_ipc_payload_string(payload, "agent");
		const gchar *named = clawt_ipc_payload_string(payload, "room");
		g_auto(GStrv) agents = NULL;
		g_auto(GStrv) already = (trigger != NULL)
			? clawt_trigger_get_string_list(trigger, "agents") : NULL;

		if (agent != NULL && *agent != '\0' &&
		    (trigger == NULL ||
		     g_strcmp0(agent, clawt_trigger_get_string(trigger,
		                                               "agent")) != 0) &&
		    !clawt_daemon_agent_known(self, agent, error))
			return FALSE;

		if (json_object_has_member(payload, "agents"))
			agents = posted_list(payload, "agents");

		if (!clawt_daemon_agents_known(self, (const gchar *const *)agents,
		                               (const gchar *const *)already,
		                               error))
			return FALSE;

		/*
		 * A declared room is one somebody made.  A derived one
		 * (`dm:...`, `trigger:...`) is made when it is first spoken in,
		 * and an agent's id means the operator's chat with it.
		 */
		if (named != NULL && *named != '\0' &&
		    clawt_room_is_declared(named) &&
		    clawt_config_get_agent(self->config, named) == NULL &&
		    (trigger == NULL ||
		     g_strcmp0(named, clawt_trigger_get_string(trigger,
		                                               "room")) != 0) &&
		    (self->rooms == NULL ||
		     clawt_room_manager_get(self->rooms, named) == NULL)) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			            "there is no room or agent called '%s'", named);
			return FALSE;
		}
	}

	if (json_object_has_member(payload, "match")) {
		g_autoptr(GPtrArray) matches = clawt_trigger_match_from_json(
			json_object_get_member(payload, "match"), error);

		if (matches == NULL)
			return FALSE;
	}

	/* cleared is the default, which apply_trigger_fields() goes back to */
	if (json_object_has_member(payload, "max_pending") &&
	    !clawt_daemon_field_cleared(payload, "max_pending")) {
		gint64 pending = clawt_ipc_payload_int(payload, "max_pending", 0);

		if (pending < CLAWT_TRIGGER_MAX_PENDING_MIN ||
		    pending > CLAWT_TRIGGER_MAX_PENDING_MAX) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "max_pending must be %d to %d; got %" G_GINT64_FORMAT,
			            CLAWT_TRIGGER_MAX_PENDING_MIN,
			            CLAWT_TRIGGER_MAX_PENDING_MAX, pending);
			return FALSE;
		}
	}

	/*
	 * Who is calling decides how a delivery is authenticated, and a name
	 * the enum does not have was saved and read as generic.  Blank is the
	 * default; what the entry already says may stay.
	 */
	{
		const gchar *provider = clawt_ipc_payload_string(payload, "provider");
		gint value = 0;

		if (provider != NULL && *provider != '\0' &&
		    !clawt_enum_from_nick(CLAWT_TYPE_TRIGGER_PROVIDER, provider,
		                          &value) &&
		    (trigger == NULL ||
		     g_strcmp0(provider, clawt_trigger_get_string(trigger,
		                                                  "provider")) != 0)) {
			g_autofree gchar *allowed = clawt_enum_nick_list(
				CLAWT_TYPE_TRIGGER_PROVIDER);

			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "'%s' is not a provider; it is one of: %s", provider,
			            allowed);
			return FALSE;
		}
	}

	mode = (trigger != NULL) ? clawt_trigger_get_mode(trigger)
	                         : CLAWT_TRIGGER_MODE_RUN;

	if (json_object_has_member(payload, "mode")) {
		const gchar *nick = clawt_ipc_payload_string(payload, "mode");
		gint value = 0;

		if (nick == NULL || *nick == '\0') {
			mode = CLAWT_TRIGGER_MODE_RUN;
		} else if (!clawt_enum_from_nick(CLAWT_TYPE_TRIGGER_MODE, nick,
		                                 &value)) {
			g_autofree gchar *allowed = clawt_enum_nick_list(
				CLAWT_TYPE_TRIGGER_MODE);

			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "'%s' is not a mode; it is one of: %s", nick,
			            allowed);
			return FALSE;
		} else {
			mode = (ClawtTriggerMode)value;
		}
	}

	room = json_object_has_member(payload, "room")
		? clawt_ipc_payload_string(payload, "room")
		: (trigger != NULL ? clawt_trigger_get_string(trigger, "room")
		                   : NULL);

	return clawt_trigger_check_settings(trigger, mode, room, error);
}

JsonNode *
clawt_daemon_handle_trigger(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
)
{
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(GError) error = NULL;

    builder = json_builder_new();
    *handled = TRUE;

    if (g_strcmp0(kind, "trigger.list") == 0) {
        GPtrArray *triggers = clawt_config_get_triggers(self->config);
        guint i;

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "triggers");
        json_builder_begin_array(builder);

        for (i = 0; triggers != NULL && i < triggers->len; i++)
            add_trigger_object(self, builder,
                               g_ptr_array_index(triggers, i));

        json_builder_end_array(builder);

        json_builder_set_member_name(builder, "receiving");
        json_builder_add_boolean_value(builder, self->ingress != NULL);

        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "trigger.add") == 0 ||
        g_strcmp0(kind, "trigger.update") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "id");
        gboolean adding = g_strcmp0(kind, "trigger.add") == 0;
        ClawtTrigger *trigger;
        g_autofree gchar *secret = NULL;
        g_autofree gchar *endpoint = NULL;

        if (!check_trigger_fields(
                self, adding || id == NULL
                    ? NULL : clawt_config_get_trigger(self->config, id),
                payload, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        if (adding) {
            trigger = clawt_config_add_trigger(self->config, id, &error);

            if (trigger == NULL)
                return clawt_ipc_error_new(request, error->code,
                                           error->message);
        } else {
            trigger = (id != NULL)
                ? clawt_config_get_trigger(self->config, id) : NULL;

            if (trigger == NULL)
                return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                           "there is no trigger called "
                                           "that");
        }

        /*
         * An enabled trigger can never be pending.
         *
         * Switching one on before it has ever been called is refused
         * rather than allowed, because the two states together are a
         * lie: the listing would say "on", and the next delivery would
         * still be captured instead of run. Somebody watching for a run
         * that the client told them to expect would go looking at the
         * forge, the secret and the filters, in that order, before
         * finding out that the trigger had simply not been verified.
         *
         * The remedy is one command and it is named here, because a
         * refusal that does not say what to do next is a refusal
         * somebody works around.
         */
        /*
         * Decided from the payload before anything is applied: the
         * fields used to be applied first, so a refused update left its
         * other changes in memory, saved by whatever saved next
         * (VENTURE #828).
         */
        /*
         * Only switching on is refused.  A trigger written by hand is on
         * and unverified from the start, and refusing every edit to it
         * for a field nobody sent left it impossible to change.
         */
        if (!adding &&
            clawt_ipc_payload_boolean(payload, "enabled", FALSE) &&
            !clawt_trigger_get_boolean(trigger, "enabled") &&
            self->trigger_store != NULL &&
            clawt_trigger_store_is_pending_verification(self->trigger_store,
                                                        id)) {
            return clawt_ipc_error_new(
                request, CLAWT_ERROR_AGENT_STATE,
                "that trigger has not had a delivery yet, so it cannot be "
                "switched on: point the webhook at its endpoint, let one "
                "arrive, read it with `clawtilla trigger capture`, and "
                "then switch it on");
        }

        apply_trigger_fields(trigger, payload);

        if (adding) {
            /*
             * A new trigger starts disabled, whatever was posted.
             *
             * The first authenticated delivery is captured and shown
             * rather than run, and an enabled trigger can never be
             * pending -- so honouring `enabled: true` here would run an
             * agent on the first body anybody sent, which is exactly
             * what the handshake exists to prevent.
             */
            clawt_trigger_set_boolean(trigger, "enabled", FALSE);

            /* one deleted from the file by hand left its address behind */
            if (self->trigger_store != NULL)
                clawt_trigger_store_forget_endpoint(self->trigger_store, id);

            secret = mint_secret(self, trigger, &error);

            if (secret == NULL) {
                clawt_config_remove_trigger(self->config, id);
                return clawt_ipc_error_new(request, error->code,
                                           error->message);
            }

            /* and taken back if the save that adds the trigger is refused */
            {
                g_autoptr(ClawtSecretRef) minted =
                    clawt_trigger_get_secret(trigger, "secret");

                if (minted != NULL)
                    clawt_daemon_after_save(
                        self, on_add_saved,
                        g_strdup(clawt_secret_ref_get_locator(minted)), g_free);
            }
        }

        if (!clawt_config_save(self->config, &error)) {
            /*
             * The trigger is not added, so neither is its secret: the
             * minted file was left behind, a credential for an endpoint
             * that does not exist (VENTURE #828).
             */
            if (adding) {
                g_autoptr(ClawtSecretRef) minted =
                    clawt_trigger_get_secret(trigger, "secret");

                if (minted != NULL &&
                    clawt_secret_ref_get_backend(minted) ==
                        CLAWT_SECRET_BACKEND_FILE)
                    g_unlink(clawt_secret_ref_get_locator(minted));
                clawt_config_remove_trigger(self->config, id);
            }

            return clawt_ipc_error_new(request, error->code, error->message);
        }

        /* Reloaded once the save lands (VENTURE #249), then announced. */
        if (!clawt_daemon_reload_after_save_emit(self, "trigger.changed", id,
                                                 &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        if (self->trigger_store != NULL)
            endpoint = clawt_trigger_store_endpoint_for(self->trigger_store,
                                                        id, TRUE, NULL);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "id");
        json_builder_add_string_value(builder, id);

        if (endpoint != NULL) {
            json_builder_set_member_name(builder, "endpoint");
            json_builder_add_string_value(builder, endpoint);
        }

        /*
         * The one and only time the secret crosses IPC.
         *
         * It is never stored anywhere a listing can reach and never
         * printed again, so a client that loses it has to rotate. That
         * is the trade: showing it twice means showing it to whoever
         * asks next.
         */
        if (secret != NULL) {
            json_builder_set_member_name(builder, "secret");
            json_builder_add_string_value(builder, secret);
            json_builder_set_member_name(builder, "secret_shown_once");
            json_builder_add_boolean_value(builder, TRUE);
        }

        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "trigger.remove") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "id");

        if (id == NULL || !clawt_config_remove_trigger(self->config, id))
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no trigger called that");

        if (!clawt_config_save(self->config, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        clawt_daemon_after_save(self, on_remove_saved, g_strdup(id), g_free);

        if (!clawt_daemon_reload_after_save_emit(self, "trigger.changed", id,
                                                 &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        return clawt_ipc_response_new(request, NULL);
    }

    if (g_strcmp0(kind, "trigger.rotate") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "id");
        ClawtTrigger *trigger = (id != NULL)
            ? clawt_config_get_trigger(self->config, id) : NULL;
        g_autofree gchar *secret = NULL;
        g_autofree gchar *endpoint = NULL;
        RotateUndo *undo;

        if (trigger == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no trigger called that");

        undo = rotate_undo_new(self, trigger);
        secret = mint_secret(self, trigger, &error);

        if (secret == NULL) {
            rotate_undo_free(undo);
            return clawt_ipc_error_new(request, error->code, error->message);
        }

        undo->minted = g_strdup(secret);

        /*
         * The address changes with the secret, and the trigger goes back
         * to pending. Rotating because a secret leaked and leaving the
         * endpoint in place would mean whoever had it still knows where
         * to knock; and the next delivery is from a registration nobody
         * has yet seen work, which is what the handshake is for.
         *
         * And it goes off, as a new one is: on and pending together is a
         * state every other door refuses, and it read as a trigger that
         * was running while its next delivery was only captured.
         */
        clawt_trigger_set_boolean(trigger, "enabled", FALSE);

        if (self->trigger_store != NULL)
            endpoint = clawt_trigger_store_rotate_endpoint(self->trigger_store,
                                                           id, &error);

        if (error != NULL || !clawt_config_save(self->config, &error)) {
            on_rotate_saved(self, error, undo);
            rotate_undo_free(undo);
            return clawt_ipc_error_new(request, error->code, error->message);
        }

        /* before the reload, so a refusal is undone before the re-read */
        clawt_daemon_after_save(self, on_rotate_saved, undo, rotate_undo_free);

        if (!clawt_daemon_reload_after_save_emit(self, "trigger.changed", id,
                                                 &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "id");
        json_builder_add_string_value(builder, id);
        json_builder_set_member_name(builder, "secret");
        json_builder_add_string_value(builder, secret);
        json_builder_set_member_name(builder, "secret_shown_once");
        json_builder_add_boolean_value(builder, TRUE);

        if (endpoint != NULL) {
            json_builder_set_member_name(builder, "endpoint");
            json_builder_add_string_value(builder, endpoint);
        }

        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "trigger.replay") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "id");
        ClawtTrigger *trigger = id != NULL
            ? clawt_config_get_trigger(self->config, id) : NULL;
        gint64 receipt = clawt_ipc_payload_int(payload, "receipt", 0);
        gboolean execute = clawt_ipc_payload_boolean(payload, "run", FALSE);
        g_autoptr(ClawtTriggerEvent) event = NULL;
        g_autofree gchar *reason = NULL;
        g_autofree gchar *key = NULL;
        g_autofree gchar *prompt = NULL;
        g_autofree gchar *report = NULL;
        g_autofree gchar *recipient_names = NULL;
        g_auto(GStrv) recipients = NULL;
        g_autoptr(JsonNode) results = NULL;
        gboolean matches;
        gboolean duplicate;
        gboolean posting;

        if (trigger == NULL || self->trigger_store == NULL || receipt < 0)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no trigger or invalid receipt");
        if (execute && receipt == 0)
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       "execution requires the receipt number shown by a preview");
        event = clawt_trigger_store_read_event(self->trigger_store, id,
                                               &receipt, &error);
        if (event == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED, error->message);
        key = g_strdup_printf("replay:%" G_GINT64_FORMAT, receipt);
        duplicate = clawt_trigger_store_seen_delivery(self->trigger_store, id, key);
        matches = clawt_trigger_accepts_event(trigger, clawt_trigger_event_get_name(event));
        if (!matches)
            reason = g_strdup("the event is not in this trigger's events list");
        else
            matches = clawt_trigger_accepts_delivery(trigger, event, &reason);
        recipients = clawt_trigger_get_recipients(trigger);
        if (reason == NULL && !clawt_trigger_get_boolean(trigger, "enabled"))
            reason = g_strdup("trigger is disabled");
        if (reason == NULL && clawt_trigger_store_is_pending_verification(self->trigger_store, id))
            reason = g_strdup("trigger is waiting for verification");
        if (reason == NULL && recipients[0] == NULL)
            reason = g_strdup("trigger has no primary agent");
        if (reason == NULL && duplicate)
            reason = g_strdup("this receipt already has a replay reservation; inspect deliveries");
        if (reason == NULL && !clawt_trigger_validate(trigger, &error)) {
            reason = g_strdup_printf("this trigger's configuration cannot be used: %s",
                                     error->message);
            g_clear_error(&error);
        }
        if (reason == NULL &&
            clawt_trigger_get_mode(trigger) == CLAWT_TRIGGER_MODE_RUN &&
            clawt_trigger_store_count_unfinished(self->trigger_store, id) +
                g_strv_length(recipients) > clawt_trigger_get_max_pending(trigger))
            reason = g_strdup_printf("recipient batch does not fit the %u in-flight slots",
                                     clawt_trigger_get_max_pending(trigger));
        if (reason == NULL && clawt_trigger_store_recent_count(self->trigger_store, id,
                RATE_WINDOW_SECONDS) >= RATE_MAX_DELIVERIES)
            reason = g_strdup("trigger has reached its delivery rate limit");
        posting = clawt_trigger_get_mode(trigger) == CLAWT_TRIGGER_MODE_POST;
        prompt = posting ? clawt_trigger_render_post(trigger, event)
                         : clawt_trigger_build_prompt(trigger, event);
        if (execute) {
            if (reason != NULL)
                return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED, reason);
            if (posting) {
                /* Reserved first, as a run is, so a replay posts once. */
                if (!clawt_trigger_store_claim_replay(self->trigger_store, id, key, &error))
                    return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED, error->message);
                if (!post_trigger(self, trigger, event, &error)) {
                    clawt_trigger_store_finish_replay(self->trigger_store, id, key, NULL,
                                                      error->message, NULL);
                    return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED, error->message);
                }
                clawt_trigger_store_finish_post(self->trigger_store, id, key,
                                                "replayed as a post; no agent was run", NULL);
                clawt_event_bus_emit(self->bus, "trigger.posted", id);
            } else {
                results = clawt_trigger_dispatch(trigger, self->trigger_store, event,
                    key, run_trigger, self, &error);
                if (results == NULL)
                    return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED, error->message);
                if (results_started(results))
                    clawt_event_bus_emit(self->bus, "trigger.fired", id);
            }
        }
        recipient_names = g_strjoinv(", ", recipients);
        report = g_strdup_printf("Receipt %" G_GINT64_FORMAT ": %s\n%s%s\n\n%s",
            receipt, reason != NULL ? reason :
                (execute ? (posting ? "posted into the room; no agent was run"
                                    : "batch execution recorded; inspect recipient results")
                         : "matches current filters; ready for explicit replay"),
            posting ? "Posts into: " : "Recipients: ",
            posting ? clawt_trigger_get_string(trigger, "room") : recipient_names,
            prompt);
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "receipt");
        json_builder_add_int_value(builder, receipt);
        json_builder_set_member_name(builder, "matches");
        json_builder_add_boolean_value(builder, matches);
        json_builder_set_member_name(builder, "eligible");
        json_builder_add_boolean_value(builder, reason == NULL);
        json_builder_set_member_name(builder, "duplicate");
        json_builder_add_boolean_value(builder, duplicate);
        json_builder_set_member_name(builder, "report");
        json_builder_add_string_value(builder, report);
        json_builder_set_member_name(builder, "prompt");
        json_builder_add_string_value(builder, prompt);
        if (reason != NULL) {
            json_builder_set_member_name(builder, "reason");
            json_builder_add_string_value(builder, reason);
        }
        if (results != NULL)
            append_results(builder, results);
        json_builder_set_member_name(builder, "recipients");
        json_builder_begin_array(builder);
        {
            guint recipient;
            for (recipient = 0; recipients[recipient] != NULL; recipient++)
                json_builder_add_string_value(builder, recipients[recipient]);
        }
        json_builder_end_array(builder);
        json_builder_end_object(builder);
        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "trigger.test") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "id");
        ClawtTrigger *trigger = (id != NULL)
            ? clawt_config_get_trigger(self->config, id) : NULL;
        g_autoptr(ClawtTriggerEvent) event = NULL;
        g_auto(GStrv) recipients = NULL;

        if (trigger == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no trigger called that");

        recipients = clawt_trigger_get_recipients(trigger);
        if (recipients[0] == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_CONFIG_INVALID,
                                       "that trigger has no agent");

        /*
         * A synthetic delivery, so somebody can see what the agent will
         * actually be asked before a forge sends anything.
         *
         * It goes through nothing that authenticates, because there is
         * no caller to authenticate -- and it is deliberately *not* a
         * loopback HTTP request against the real endpoint, which would
         * need the secret in a process listing to make it.
         */
        event = clawt_trigger_event_new(clawt_trigger_get_provider(trigger),
                                        clawt_ipc_payload_string(payload,
                                                                 "event"),
                                        NULL);

        if (clawt_trigger_event_get_name(event) == NULL)
            clawt_trigger_event_set_identity(event, "push", NULL);

        clawt_trigger_event_set_repo(
            event, clawt_trigger_get_string(trigger, "repo"));
        clawt_trigger_event_set_actor(event, "clawtilla");
        clawt_trigger_event_set_payload(
            event, "{\"note\": \"this is a test delivery from "
                   "clawtilla trigger test\"}");

        {
            const gchar *branch = clawt_trigger_get_string(trigger, "branch");

            if (branch != NULL && *branch != '\0') {
                g_autofree gchar *ref = g_strdup_printf("refs/heads/%s",
                                                        branch);

                clawt_trigger_event_set_ref(event, ref);
            }
        }

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "id");
        json_builder_add_string_value(builder, id);

        /*
         * A post trigger is previewed and run as what it does: the
         * message it would write into its room, and writing it.  Showing
         * a run's prompt for a trigger that never runs anything would be
         * a preview of something that cannot happen.
         */
        if (clawt_trigger_get_mode(trigger) == CLAWT_TRIGGER_MODE_POST) {
            g_autofree gchar *body = clawt_trigger_render_post(trigger, event);
            g_autofree gchar *report = NULL;

            if (!clawt_trigger_validate(trigger, &error))
                return clawt_ipc_error_new(request, CLAWT_ERROR_CONFIG_INVALID,
                                           error->message);

            if (clawt_ipc_payload_boolean(payload, "run", FALSE)) {
                if (!post_trigger(self, trigger, event, &error))
                    return clawt_ipc_error_new(request, error->code,
                                               error->message);

                clawt_event_bus_emit(self->bus, "trigger.posted", id);
                json_builder_set_member_name(builder, "posted");
                json_builder_add_string_value(
                    builder, clawt_trigger_get_string(trigger, "room"));
            }

            report = g_strdup_printf("Posts into: %s\n\n%s",
                                     clawt_trigger_get_string(trigger, "room"),
                                     body);
            json_builder_set_member_name(builder, "prompt");
            json_builder_add_string_value(builder, body);
            json_builder_set_member_name(builder, "report");
            json_builder_add_string_value(builder, report);
        } else if (clawt_ipc_payload_boolean(payload, "run", FALSE)) {
            g_autoptr(JsonNode) results = NULL;
            if (self->trigger_store == NULL)
                return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED, "trigger store unavailable");
            results = clawt_trigger_dispatch(trigger, self->trigger_store, event,
                NULL, run_trigger, self, &error);
            if (results == NULL)
                return clawt_ipc_error_new(request, error->code,
                                           error->message);
            append_results(builder, results);
        } else {
            g_autofree gchar *prompt =
                clawt_trigger_build_prompt(trigger, event);
            g_autofree gchar *names = g_strjoinv(", ", recipients);
            g_autofree gchar *report = g_strdup_printf("Recipients: %s\n\n%s", names, prompt);

            json_builder_set_member_name(builder, "prompt");
            json_builder_add_string_value(builder, prompt);
            json_builder_set_member_name(builder, "report");
            json_builder_add_string_value(builder, report);
        }

        json_builder_set_member_name(builder, "recipients");
        json_builder_begin_array(builder);
        {
            guint recipient;
            for (recipient = 0; recipients[recipient] != NULL; recipient++)
                json_builder_add_string_value(builder, recipients[recipient]);
        }
        json_builder_end_array(builder);

        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "trigger.deliveries") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "id");
        g_autoptr(GPtrArray) rows = NULL;
        guint i;

        if (self->trigger_store == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                       "this daemon has no trigger store");

        rows = clawt_trigger_store_list_deliveries(
            self->trigger_store, id,
            (guint)clawt_ipc_payload_int(payload, "limit", 50));

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "deliveries");
        json_builder_begin_array(builder);

        for (i = 0; i < rows->len; i++) {
            GHashTable *row = g_ptr_array_index(rows, i);
            static const gchar *columns[] = {
                "trigger", "delivery", "event", "repo", "branch", "actor",
                "outcome", "detail", "task", "at", "receipt"
            };
            gsize c;

            json_builder_begin_object(builder);

            for (c = 0; c < G_N_ELEMENTS(columns); c++) {
                const gchar *value = g_hash_table_lookup(row, columns[c]);

                if (value == NULL)
                    continue;

                json_builder_set_member_name(builder, columns[c]);
                json_builder_add_string_value(builder, value);
            }

            json_builder_end_object(builder);
        }

        json_builder_end_array(builder);

        /* A fifth is no answer about any trigger: there is none. */
        if (rows->len == 0 && id != NULL && *id != '\0' &&
            clawt_config_get_trigger(self->config, id) == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no trigger called that");

        /*
         * An empty list has four causes and they are not the same
         * thing, so it says which one this is rather than leaving a
         * reader to guess between "the forge never called" and "the
         * receiver is not running".
         */
        if (rows->len == 0) {
            json_builder_set_member_name(builder, "note");
            json_builder_add_string_value(
                builder,
                self->ingress != NULL
                    ? "nothing has been delivered yet"
                    : "the receiver is not running, so nothing can be "
                      "delivered -- set daemon.webhook_enabled");
        }

        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    /*
     * A match filter against a real delivery, before it is saved.
     *
     * The editor's question is "would these rows have let the last thing
     * that arrived through, and what is in it to filter on" -- answered
     * from the newest stored body (falling back to the handshake capture),
     * with the rows the editor is holding rather than the saved ones, so
     * a path can be checked while it is being typed.  Nothing is run and
     * nothing is written.
     */
    if (g_strcmp0(kind, "trigger.match_test") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "id");
        ClawtTrigger *trigger = (id != NULL)
            ? clawt_config_get_trigger(self->config, id) : NULL;
        gint64 receipt = clawt_ipc_payload_int(payload, "receipt", 0);
        g_autoptr(ClawtTriggerEvent) event = NULL;
        g_autoptr(GPtrArray) matches = NULL;
        g_autofree gchar *capture = NULL;
        g_autofree gchar *reason = NULL;
        const gchar *body = NULL;
        gboolean matched;

        if (trigger == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no trigger called that");

        matches = json_object_has_member(payload, "match")
            ? clawt_trigger_match_from_json(
                  json_object_get_member(payload, "match"), &error)
            : clawt_trigger_get_match(trigger, &error);

        if (matches == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       error->message);

        if (self->trigger_store != NULL && receipt >= 0) {
            event = clawt_trigger_store_read_event(self->trigger_store, id,
                                                   &receipt, NULL);

            if (event != NULL)
                body = clawt_trigger_event_get_payload(event);
            else
                capture = clawt_trigger_store_get_capture(self->trigger_store,
                                                          id);
        }

        if (body == NULL)
            body = capture;

        matched = clawt_trigger_match_evaluate(matches, body, &reason);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "id");
        json_builder_add_string_value(builder, id);

        if (event != NULL) {
            json_builder_set_member_name(builder, "receipt");
            json_builder_add_int_value(builder, receipt);
        }

        if (body != NULL) {
            json_builder_set_member_name(builder, "payload");
            json_builder_add_string_value(builder, body);
        } else {
            json_builder_set_member_name(builder, "note");
            json_builder_add_string_value(
                builder, "nothing has been delivered to this trigger yet, so "
                         "there is no body to check against");
        }

        json_builder_set_member_name(builder, "matches");
        json_builder_add_boolean_value(builder, body != NULL && matched);

        if (reason != NULL) {
            json_builder_set_member_name(builder, "reason");
            json_builder_add_string_value(builder, reason);
        }

        json_builder_set_member_name(builder, "results");
        json_builder_add_value(builder,
                               clawt_trigger_match_explain(matches, body));
        json_builder_set_member_name(builder, "paths");
        json_builder_add_value(builder,
                               clawt_trigger_match_paths(body,
                                                         MATCH_TEST_MAX_PATHS));
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "trigger.capture") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "id");
        g_autofree gchar *capture = NULL;

        if (self->trigger_store == NULL || id == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no trigger called that");

        capture = clawt_trigger_store_get_capture(self->trigger_store, id);

        if (capture == NULL &&
            clawt_config_get_trigger(self->config, id) == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no trigger called that");

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "id");
        json_builder_add_string_value(builder, id);

        if (capture != NULL) {
            json_builder_set_member_name(builder, "payload");
            json_builder_add_string_value(builder, capture);
        }

        json_builder_set_member_name(builder, "pending_verification");
        json_builder_add_boolean_value(
            builder,
            clawt_trigger_store_is_pending_verification(self->trigger_store,
                                                        id));

        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    *handled = FALSE;
    return NULL;
}
