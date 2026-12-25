/*
 * clawt-room.c - A conversation with members
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "chat/clawt-room-private.h"
#include "chat/clawt-room.h"
#include "clawt-store-writer.h"

#include <errno.h>

#include <json-glib/json-glib.h>
#include <string.h>

enum {
    SIGNAL_MESSAGE_ADDED,
    SIGNAL_MEMBERS_CHANGED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

struct _ClawtRoom {
    GObject parent_instance;

    gchar     *room_id;
    gchar     *name;
    gchar     *transcript_path;
    GPtrArray *members;      /* gchar* */
    GPtrArray *messages;     /* ClawtMessage*, oldest first */

    gboolean   require_mention;
    gboolean   require_mention_set;
    guint      max_hops;
    guint      turn_timeout_seconds;
    gint       order;
    gchar     *team;
    guint      catchup_messages;

    /*
     * The round this room is in, and how long one thread of it may run.
     * A counter per room rather than per anything else: a round is
     * something that happens *to a room*, when a person, a routine or a
     * trigger speaks in it.  Rebuilt from the transcript on load, so a
     * restart does not number the next round 1 again.
     */
    guint      round;
    guint      max_chain;
};

G_DEFINE_FINAL_TYPE(ClawtRoom, clawt_room, G_TYPE_OBJECT)

ClawtRoom *
clawt_room_new(const gchar *room_id, const gchar *transcript_path)
{
    ClawtRoom *self;

    g_return_val_if_fail(room_id != NULL, NULL);

    self = g_object_new(CLAWT_TYPE_ROOM, NULL);
    self->room_id = g_strdup(room_id);
    self->transcript_path = clawt_expand_path(transcript_path);

    return self;
}

const gchar *
clawt_room_get_id(ClawtRoom *self)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), NULL);
    return self->room_id;
}

const gchar *
clawt_room_get_name(ClawtRoom *self)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), NULL);

    return (self->name != NULL) ? self->name : self->room_id;
}

void
clawt_room_set_name(ClawtRoom *self, const gchar *name)
{
    g_return_if_fail(CLAWT_IS_ROOM(self));

    g_free(self->name);
    self->name = g_strdup(name);
}

void
clawt_room_add_member(ClawtRoom *self, const gchar *agent_id)
{
    g_return_if_fail(CLAWT_IS_ROOM(self));
    g_return_if_fail(agent_id != NULL);

    if (clawt_room_has_member(self, agent_id))
        return;

    g_ptr_array_add(self->members, g_strdup(agent_id));
    g_signal_emit(self, signals[SIGNAL_MEMBERS_CHANGED], 0);
}

gboolean
clawt_room_remove_member(ClawtRoom *self, const gchar *agent_id)
{
    guint i;

    g_return_val_if_fail(CLAWT_IS_ROOM(self), FALSE);
    g_return_val_if_fail(agent_id != NULL, FALSE);

    for (i = 0; i < self->members->len; i++) {
        if (g_strcmp0(g_ptr_array_index(self->members, i), agent_id) != 0)
            continue;

        g_ptr_array_remove_index(self->members, i);
        g_signal_emit(self, signals[SIGNAL_MEMBERS_CHANGED], 0);
        return TRUE;
    }

    return FALSE;
}

gboolean
clawt_room_has_member(ClawtRoom *self, const gchar *agent_id)
{
    guint i;

    g_return_val_if_fail(CLAWT_IS_ROOM(self), FALSE);

    for (i = 0; i < self->members->len; i++) {
        if (g_strcmp0(g_ptr_array_index(self->members, i), agent_id) == 0)
            return TRUE;
    }

    return FALSE;
}

GPtrArray *
clawt_room_get_members(ClawtRoom *self)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), NULL);
    return self->members;
}

void
clawt_room_set_require_mention(ClawtRoom *self, gboolean require)
{
    g_return_if_fail(CLAWT_IS_ROOM(self));

    self->require_mention = require;
    self->require_mention_set = TRUE;
}

gboolean
clawt_room_get_require_mention(ClawtRoom *self)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), FALSE);

    if (self->require_mention_set)
        return self->require_mention;

    /*
     * One resolver rather than a schema default and a second answer at
     * every creation site.  A room nobody has decided about follows its
     * shape: two members are a conversation and everything said in it is
     * for the other one, while three or more is a group, where delivering
     * every remark to every member costs a model turn each and is never
     * what anybody meant.
     */
    return clawt_room_is_group(self);
}

gboolean
clawt_room_is_group(ClawtRoom *self)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), FALSE);

    return self->members->len > 2;
}

gint
clawt_room_get_order(ClawtRoom *self)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), 0);

    return self->order;
}

void
clawt_room_set_order(ClawtRoom *self, gint order)
{
    g_return_if_fail(CLAWT_IS_ROOM(self));

    self->order = order;
}

const gchar *
clawt_room_get_team(ClawtRoom *self)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), NULL);

    return self->team;
}

void
clawt_room_set_team(ClawtRoom *self, const gchar *team)
{
    g_return_if_fail(CLAWT_IS_ROOM(self));

    g_free(self->team);
    self->team = g_strdup(team);
}

guint
clawt_room_get_catchup_messages(ClawtRoom *self)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), 0);

    return self->catchup_messages;
}

void
clawt_room_set_catchup_messages(ClawtRoom *self, guint messages)
{
    g_return_if_fail(CLAWT_IS_ROOM(self));

    self->catchup_messages = messages;
}

gboolean
clawt_room_names_any_member(ClawtRoom         *self,
                            const gchar       *body,
                            ClawtAgentManager *agents)
{
    guint i;

    g_return_val_if_fail(CLAWT_IS_ROOM(self), FALSE);

    if (body == NULL)
        return FALSE;

    for (i = 0; i < self->members->len; i++) {
        const gchar *member = g_ptr_array_index(self->members, i);
        ClawtAgent *agent = (agents != NULL)
            ? clawt_agent_manager_get(agents, member) : NULL;

        /*
         * With the member's display name, exactly as delivery resolves
         * it.  Two private copies of this walk passed NULL there, so a
         * post saying "@Oryx take it" was *delivered* to the agent whose
         * name is Oryx and simultaneously reported to its sender as
         * having named nobody -- and marked as inviting no answer, so
         * the reply it earned was dropped as a sign-off.  One walk, one
         * answer.
         */
        if (clawt_mention_names(body, member,
                                (agent != NULL) ? clawt_agent_get_name(agent)
                                                : NULL))
            return TRUE;
    }

    return FALSE;
}

gboolean
clawt_room_is_declared(const gchar *room_id)
{
    if (room_id == NULL)
        return FALSE;

    /*
     * A derived room is one the daemon names for itself, and its
     * membership follows from who exists rather than from anything
     * anybody wrote down.  Told apart by the prefixes that already name
     * them, because those prefixes are the only place the distinction
     * has ever lived -- and a colon cannot appear in a declared id, so
     * the two sets cannot overlap.
     */
    /*
     * Any colon, not a list of the prefixes known today.  A task's own
     * room (`task:<id>`, delegation with `thread: new`) was missing from
     * that list, so every one of them was a "declared" group room: it
     * filled the sidebar as "alpha, gamma -- 2 members", offered Remove
     * on a room that would come straight back, and counted in the
     * rounds settings.  The next derived prefix would have done the same.
     */
    return strchr(room_id, ':') == NULL;
}

gboolean
clawt_room_is_listed(const gchar *room_id)
{
    /* A room another fleet shares with this one is listed like one of ours. */
    return clawt_room_is_declared(room_id) || clawt_incident_room_is(room_id) ||
           clawt_fed_shared_room_parse(room_id, NULL, NULL);
}

gchar *
clawt_room_sidebar_subtitle(const gchar *room_id,
                            guint        members,
                            gboolean     require_mention)
{
    /*
     * An incidents room's members are the desk that files and the lead
     * it reports to; "1 members · everyone answers" described a room
     * nobody answers in, with a plural on one.
     */
    if (clawt_incident_room_is(room_id))
        return g_strdup("Broken runs, reported to the team's lead");

    return g_strdup_printf("%u %s \302\267 %s", members,
                           members == 1 ? "member" : "members",
                           require_mention ? "answers when named"
                                           : "everyone answers");
}

gchar *
clawt_room_member_list(ClawtRoom *self)
{
    g_autoptr(GString) out = NULL;
    guint i;

    g_return_val_if_fail(CLAWT_IS_ROOM(self), NULL);

    out = g_string_new(NULL);

    for (i = 0; i < self->members->len; i++) {
        if (out->len > 0)
            g_string_append_c(out, ',');

        g_string_append(out, g_ptr_array_index(self->members, i));
    }

    return g_string_free(g_steal_pointer(&out), FALSE);
}


guint
clawt_room_get_max_hops(ClawtRoom *self)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), 0);
    return self->max_hops;
}

void
clawt_room_set_max_hops(ClawtRoom *self, guint max_hops)
{
    g_return_if_fail(CLAWT_IS_ROOM(self));
    self->max_hops = max_hops;
}

guint
clawt_room_get_max_chain(ClawtRoom *self)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), 0);

    return self->max_chain;
}

void
clawt_room_set_max_chain(ClawtRoom *self, guint max_chain)
{
    g_return_if_fail(CLAWT_IS_ROOM(self));

    self->max_chain = max_chain;
}

guint
clawt_room_get_round(ClawtRoom *self)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), 0);

    return self->round;
}

guint
clawt_room_begin_round(ClawtRoom *self)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), 0);

    self->round++;

    return self->round;
}

guint
clawt_room_get_turn_timeout(ClawtRoom *self)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), 0);

    return self->turn_timeout_seconds;
}

void
clawt_room_set_turn_timeout(ClawtRoom *self, guint seconds)
{
    g_return_if_fail(CLAWT_IS_ROOM(self));

    self->turn_timeout_seconds = seconds;
}

gboolean
clawt_room_message_is_for(ClawtRoom    *self,
                          ClawtMessage *message,
                          const gchar  *agent_id,
                          const gchar  *display_name)
{
    const gchar *body;

    g_return_val_if_fail(CLAWT_IS_ROOM(self), FALSE);
    g_return_val_if_fail(message != NULL, FALSE);
    g_return_val_if_fail(agent_id != NULL, FALSE);

    /*
     * Never back to its sender.  That alone is an infinite loop, and no
     * mention rule should be able to switch it back on.
     */
    if (g_strcmp0(clawt_message_get_sender_id(message), agent_id) == 0)
        return FALSE;

    if (!clawt_room_has_member(self, agent_id))
        return FALSE;

    /*
     * An addressed message reaches its addressee and nobody else --
     * stronger than a mention, which only ever widens.  A settle notice
     * is the case that needs it: the room holds the delegator and the
     * assignee, the transcript should show the notice once, and only
     * the delegator's mailbox should take it.
     */
    {
        const gchar *only_for = clawt_message_get_only_for(message);

        /* A list, comma-separated: ids cannot hold a comma (0.72.0). */
        if (only_for != NULL) {
            g_auto(GStrv) ids = g_strsplit(only_for, ",", -1);
            return agent_id != NULL && g_strv_contains((const gchar * const *)ids, agent_id);
        }
    }

    /*
     * Through the getter, not the field.
     *
     * The field is only meaningful when somebody set it; a room that
     * declared nothing resolves the rule from its own shape.  Reading
     * the field here meant a group made from a client -- which sets
     * nothing, on purpose -- delivered every remark to every member,
     * while every test passed because each set it explicitly.  A
     * default is not a default unless every reader goes through the
     * resolver.
     */
    if (!clawt_room_get_require_mention(self))
        return TRUE;

    body = clawt_message_get_body(message);

    if (body == NULL)
        return FALSE;

    /*
     * Everybody, but only from a sender that is not an agent.
     *
     * An agent that could broadcast would turn one reply into a turn
     * for every other member, each of which could broadcast again --
     * the runaway the mention rule exists to prevent, rebuilt out of
     * one word.  So an agent's `@all` falls through and names nobody
     * unless it also named somebody individually, and the tool that
     * posts refuses it out loud rather than leaving the agent to wonder
     * where its message went.
     *
     * The test is clawt_agent_id_is_reserved(), which is already the
     * list of senders that are not agents -- the operator, the daemon
     * itself, and the routine and trigger runners.  None of those is a
     * model that can decide to broadcast again, and all of them are
     * saying something the operator arranged.  Asking it this way also
     * means a room needs no view of the fleet to answer.
     */
    if (clawt_mention_is_broadcast(body) &&
        clawt_agent_id_is_reserved(clawt_message_get_sender_id(message)))
        return TRUE;

    /*
     * The matching itself is clawt_mention_names(), because both
     * clients need the same answer -- one to offer a completion, the
     * other to warn before a message is sent to nobody -- and three
     * copies of a boundary rule is three chances to disagree about
     * whether `@bobby` addresses `bob`.
     */
    return clawt_mention_names(body, agent_id, display_name);
}

/* ── Lines appended on the store writer (VENTURE #416) ──────────── */

/*
 * A line of a room's transcript used to be appended here, on the
 * daemon's context, for every message routed and every annotation.  The
 * line is built here -- it reads the message -- and appended on the store
 * writer, whose one thread keeps lines in the order they were pushed, so
 * a room's file reads exactly as it did.  A line that cannot be written is
 * logged there; the message stays in memory, as it always did when the
 * file refused it.
 */
typedef struct {
	gchar *path;
	gchar *line;
} TranscriptLine;

static void
transcript_line_free(
	gpointer data
){
	TranscriptLine *job = data;

	g_free(job->path);
	g_free(job->line);
	g_free(job);
}

/*
 * Lines the disk or the descriptors had no room for, oldest first, and
 * how many it may come to.  Written on the store writer; locked because a
 * rename nobody can wait for asks from the thread it was called on
 * (clawt_room_unwritten_settle()).
 *
 * The sender was told its message was sent, and the transcript is where
 * it is read back from: a line dropped here was a message that had been
 * answered and was gone after the next restart (VENTURE #1023).
 */
static GQueue unwritten = G_QUEUE_INIT;
static GMutex unwritten_lock;

#define UNWRITTEN_MAX     20000
#define UNWRITTEN_WAIT_US (250 * 1000)

/*
 * The thread that has them tried again.  It is there only while lines
 * wait, and only asks the writer: a retry that stayed in the writer's own
 * queue, asking again from there, kept every flush waiting for as long as
 * the shortage went on, and a flush is often the daemon's loop.
 */
static GMutex   retry_lock;
static gboolean retry_running = FALSE;   /* the thread is there */
static gboolean retry_wanted = FALSE;    /* lines are waiting */
static gboolean retry_asked = FALSE;     /* the writer has yet to try */

/*
 * Whether it was written, or never will be: FALSE is try again.  What did
 * go in of a line that did not fit is taken back by clawt_append_line(),
 * so nothing is written twice and no half of a line begins the next.
 */
static gboolean
transcript_line_write(
	TranscriptLine *job
){
	g_autofree gchar *dir = g_path_get_dirname(job->path);
	g_autoptr(GError) error = NULL;
	gint why;

	if (!clawt_ensure_dir(dir, 0700, &error)) {
		g_warning("room: %s: %s", job->path, error->message);
		return TRUE;
	}

	if (clawt_append_line(job->path, job->line, &error))
		return TRUE;

	why = errno;
	if (why == EMFILE || why == ENFILE || why == ENOSPC || why == EDQUOT)
		return FALSE;

	g_warning("room: a line was not written to %s: %s", job->path,
	          error->message);
	return TRUE;
}

/* As many as can be written, in the order they were said.  Locked. */
static gboolean
unwritten_drain(void)
{
	TranscriptLine *line;

	while ((line = g_queue_peek_head(&unwritten)) != NULL) {
		if (!transcript_line_write(line))
			return FALSE;
		transcript_line_free(g_queue_pop_head(&unwritten));
	}

	return TRUE;
}

/* On the writer: one try, and whether another is wanted. */
static void
unwritten_try(
	gpointer data
){
	gboolean done;

	(void)data;

	g_mutex_lock(&unwritten_lock);
	done = unwritten_drain();
	g_mutex_unlock(&unwritten_lock);

	g_mutex_lock(&retry_lock);
	retry_asked = FALSE;
	retry_wanted = !done;
	g_mutex_unlock(&retry_lock);
}

static gpointer
unwritten_retry(
	gpointer data
){
	gboolean wanted = TRUE;

	(void)data;

	while (wanted) {
		gboolean ask;

		g_usleep(UNWRITTEN_WAIT_US);

		g_mutex_lock(&retry_lock);
		wanted = retry_wanted;
		/* One at a time: a writer that is stuck is not given a pile. */
		ask = wanted && !retry_asked;
		if (ask)
			retry_asked = TRUE;
		if (!wanted)
			retry_running = FALSE;
		g_mutex_unlock(&retry_lock);

		if (ask)
			clawt_store_writer_push(unwritten_try, NULL, NULL);
	}

	return NULL;
}

/* Lines are waiting: somebody has to ask for them again. */
static void
unwritten_retry_start(void)
{
	GThread *thread = NULL;

	g_mutex_lock(&retry_lock);
	retry_wanted = TRUE;
	if (!retry_running) {
		/* With no thread to be had, the next line said asks instead. */
		thread = g_thread_try_new("clawt-unwritten", unwritten_retry,
		                          NULL, NULL);
		retry_running = thread != NULL;
	}
	g_mutex_unlock(&retry_lock);

	if (thread != NULL)
		g_thread_unref(thread);
}

/* The line, behind any that are still waiting for room. */
static void
transcript_line_run(
	gpointer data
){
	TranscriptLine *job = data;
	TranscriptLine *line = g_new0(TranscriptLine, 1);
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&unwritten_lock);
	gboolean waiting = !g_queue_is_empty(&unwritten);

	(void)locker;

	line->path = g_steal_pointer(&job->path);
	line->line = g_steal_pointer(&job->line);
	g_queue_push_tail(&unwritten, line);

	if (unwritten_drain())
		return;

	/* The first to find a shortage says so. */
	if (!waiting)
		g_warning("room: there is no room to write %s; its lines are kept "
		          "and tried again", line->path);
	unwritten_retry_start();

	while (g_queue_get_length(&unwritten) > UNWRITTEN_MAX) {
		line = g_queue_pop_head(&unwritten);
		g_warning("room: a line was not written to %s: too many are "
		          "waiting", line->path);
		transcript_line_free(line);
	}
}

void
clawt_room_unwritten_try(void)
{
	clawt_store_writer_push(unwritten_try, NULL, NULL);
}

void
clawt_room_unwritten_forget(
	const gchar *path
){
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&unwritten_lock);
	GList *link = unwritten.head;

	(void)locker;

	while (link != NULL) {
		GList *next = link->next;
		TranscriptLine *line = link->data;

		if (g_strcmp0(line->path, path) == 0) {
			transcript_line_free(line);
			g_queue_delete_link(&unwritten, link);
		}
		link = next;
	}
}

gboolean
clawt_room_unwritten_settle(
	const gchar *path
){
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&unwritten_lock);
	GList *link;

	(void)locker;

	/* Whether another try is wanted is the retry's own to find out. */
	if (unwritten_drain())
		return TRUE;

	for (link = unwritten.head; link != NULL; link = link->next)
		if (g_strcmp0(((TranscriptLine *)link->data)->path, path) == 0)
			return FALSE;

	return TRUE;
}

gboolean
clawt_room_unwritten_any(void)
{
	gboolean any;

	g_mutex_lock(&unwritten_lock);
	any = !g_queue_is_empty(&unwritten);
	g_mutex_unlock(&unwritten_lock);

	return any;
}

/* Queues @line (taken) as the next line of @path. */
static void
queue_transcript_line(
	const gchar *path,
	gchar       *line
){
	TranscriptLine *job = g_new0(TranscriptLine, 1);

	job->path = g_strdup(path);
	job->line = line;

	clawt_store_writer_push(transcript_line_run, job, transcript_line_free);
}

/*
 * Transcripts are JSON lines: one message per line, appended.
 *
 * Append-only because a transcript is replayed into every context rebuild,
 * so rewriting the file to change a message would change history an agent
 * has already reasoned from.  One line per message means a truncated write
 * costs the last message rather than the file.
 */
static gboolean
append_to_transcript(ClawtRoom     *self,
                     ClawtMessage  *message,
                     GError       **error)
{
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(JsonGenerator) generator = NULL;
    g_autoptr(JsonNode) root = NULL;
    g_autofree gchar *line = NULL;
    g_autofree gchar *redacted = NULL;

    (void)error;

    if (self->transcript_path == NULL)
        return TRUE;

    /*
     * Redacted on the way in.  A transcript gets replayed into every
     * context rebuild, so a key that reached the file would be handed back
     * to the model for ever; redacting at display time would leave it on
     * disk.
     */
    redacted = clawt_redact_secrets(clawt_message_get_body(message));

    builder = json_builder_new();
    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "id");
    json_builder_add_string_value(builder, clawt_message_get_id(message));
    json_builder_set_member_name(builder, "room");
    json_builder_add_string_value(builder, clawt_message_get_room_id(message));
    json_builder_set_member_name(builder, "sender");
    json_builder_add_string_value(builder,
                                  clawt_message_get_sender_id(message));
    json_builder_set_member_name(builder, "body");
    json_builder_add_string_value(builder, redacted);
    /*
     * `ts`, not `timestamp`.  This writer spelled it the second way and
     * the room manager's spelled it the first, and nothing anywhere read
     * `timestamp` -- so unifying on the spelling every transcript on disk
     * already uses makes this an append to those files rather than a
     * format they would need migrating out of.
     */
    json_builder_set_member_name(builder, "ts");
    json_builder_add_int_value(builder, clawt_message_get_timestamp(message));
    json_builder_set_member_name(builder, "depth");
    json_builder_add_int_value(builder, clawt_message_get_depth(message));

    if (clawt_message_get_sender_name(message) != NULL) {
        json_builder_set_member_name(builder, "sender_name");
        json_builder_add_string_value(builder,
                                      clawt_message_get_sender_name(message));
    }

    if (clawt_message_get_task_id(message) != NULL) {
        json_builder_set_member_name(builder, "task_id");
        json_builder_add_string_value(builder,
                                      clawt_message_get_task_id(message));
    }

    if (clawt_message_get_parent_id(message) != NULL) {
        json_builder_set_member_name(builder, "parent_id");
        json_builder_add_string_value(builder,
                                      clawt_message_get_parent_id(message));
    }

	/*
	 * Only when set: an answer recorded without waking its addressee,
	 * and the router's note of a merged delivery.  Both are what a
	 * client draws differently, and both must survive a restart or the
	 * room would forget why an answer went unanswered.
	 */
	if (clawt_message_get_acknowledged(message)) {
		json_builder_set_member_name(builder, "acknowledged");
		json_builder_add_boolean_value(builder, TRUE);
	}

	if (clawt_message_get_merged(message) > 0) {
		json_builder_set_member_name(builder, "merged");
		json_builder_add_int_value(builder,
			(gint64)clawt_message_get_merged(message));
	}

	/* A consultation's question or answer; see #ClawtConsultRole. */
	if (clawt_message_get_consult(message) != CLAWT_CONSULT_NONE) {
		json_builder_set_member_name(builder, "consult");
		json_builder_add_int_value(builder,
			(gint64)clawt_message_get_consult(message));
	}

	/* And the notice that a turn was cut short, for the same reason. */
	if (clawt_message_get_interrupted(message)) {
		json_builder_set_member_name(builder, "interrupted");
		json_builder_add_boolean_value(builder, TRUE);
	}

	/*
	 * A group room's round and thread, and any mention that was not
	 * delivered with the reason.  Written only when set, so a pair's
	 * transcript is unchanged; read back so the round count survives a
	 * restart and a client opening the room later still sees why a
	 * named member never answered.
	 */
	if (clawt_message_get_round(message) > 0) {
		json_builder_set_member_name(builder, "round");
		json_builder_add_int_value(builder,
			(gint64)clawt_message_get_round(message));
	}

	if (clawt_message_get_chain(message) != NULL) {
		json_builder_set_member_name(builder, "chain");
		json_builder_add_string_value(builder,
			clawt_message_get_chain(message));
	}

	if (clawt_message_get_steered(message) != NULL) {
		json_builder_set_member_name(builder, "steered");
		json_builder_add_string_value(builder,
			clawt_message_get_steered(message));
	}

	/* A cross-talk summary's jump targets, so a restart keeps the link. */
	if (clawt_message_get_crosstalk_rooms(message) != NULL) {
		json_builder_set_member_name(builder, "crosstalk_room");
		json_builder_add_string_value(builder,
			clawt_message_get_crosstalk_rooms(message));
		json_builder_set_member_name(builder, "crosstalk_message");
		json_builder_add_string_value(builder,
			clawt_message_get_crosstalk_messages(message));
	}

	/* A change note's kind and who made it (since 0.74.0). */
	if (clawt_message_get_change(message) != NULL) {
		json_builder_set_member_name(builder, "change");
		json_builder_add_string_value(builder,
			clawt_message_get_change(message));
		json_builder_set_member_name(builder, "change_actor");
		json_builder_add_string_value(builder,
			clawt_message_get_change_actor(message));
	}

	/* A handed-back answer and an interim line (since 0.34.2). */
	if (clawt_message_get_answer_from(message) != NULL) {
		json_builder_set_member_name(builder, "answer_from");
		json_builder_add_string_value(builder,
			clawt_message_get_answer_from(message));
	}

	/* A line a fork copied: the original's id (since 0.82.0). */
	if (clawt_message_get_forked_from(message) != NULL) {
		json_builder_set_member_name(builder, "forked_from");
		json_builder_add_string_value(builder,
			clawt_message_get_forked_from(message));
	}

	if (clawt_message_get_waiting_on(message) != NULL) {
		json_builder_set_member_name(builder, "waiting_on");
		json_builder_add_string_value(builder,
			clawt_message_get_waiting_on(message));
	}

	if (clawt_message_get_skipped(message) != NULL) {
		json_builder_set_member_name(builder, "skipped");
		json_builder_add_string_value(builder,
			clawt_message_get_skipped(message));
		json_builder_set_member_name(builder, "skip_reason");
		json_builder_add_string_value(builder,
			clawt_message_get_skip_reason(message) != NULL
				? clawt_message_get_skip_reason(message) : "");
	}

    json_builder_end_object(builder);

    root = json_builder_get_root(builder);
    generator = json_generator_new();
    json_generator_set_root(generator, root);
    line = json_generator_to_data(generator, NULL);

    queue_transcript_line(self->transcript_path, g_steal_pointer(&line));
    return TRUE;
}

/**
 * clawt_room_set_transcript_path:
 * @self: a #ClawtRoom
 * @path: (nullable): where to append this room's transcript, or %NULL
 *   for a room that is not persisted
 *
 * Where clawt_room_append() writes.  #ClawtRoomManager sets this from the
 * transcript directory it was given, in one place, so a room's file is
 * named for its id and nothing else -- the manager used to hand
 * clawt_room_new() the room's *display name* for this argument, which
 * aimed a transcript at whatever somebody had called the room.
 */
void
clawt_room_set_transcript_path(ClawtRoom *self, const gchar *path)
{
    g_return_if_fail(CLAWT_IS_ROOM(self));

    g_free(self->transcript_path);
    self->transcript_path = clawt_expand_path(path);
}

/**
 * clawt_room_restore:
 * @self: a #ClawtRoom
 * @message: (transfer none): a message read back from the transcript
 *
 * Puts a message into the room's history without writing it anywhere and
 * without emitting #ClawtRoom::message-added.
 *
 * This exists because the transcript is append-only.  Loading a room
 * through clawt_room_append() would append every line it had just read
 * straight back into the file, so a transcript would double in length on
 * every daemon start -- which is the one way an append-only file can
 * still lose a conversation, by burying it.
 *
 * No signal, either: a restore is not something happening in the room,
 * it is the room being rebuilt, and a subscriber told about a hundred
 * old messages at start has no way to tell them from a hundred new ones.
 */
void
clawt_room_restore(ClawtRoom *self, ClawtMessage *message)
{
    g_return_if_fail(CLAWT_IS_ROOM(self));
    g_return_if_fail(message != NULL);

    g_ptr_array_add(self->messages, clawt_message_copy(message));

    /* The highest round on record is the one the room is in. */
    if (clawt_message_get_round(message) > self->round)
        self->round = clawt_message_get_round(message);
}

gboolean
clawt_room_append(ClawtRoom *self, ClawtMessage *message, GError **error)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), FALSE);
    g_return_val_if_fail(message != NULL, FALSE);

    g_ptr_array_add(self->messages, clawt_message_copy(message));

    if (!append_to_transcript(self, message, error)) {
        /*
         * The message stays in memory even when the file could not be
         * written.  A full disk should not make the conversation vanish
         * from the running daemon as well.
         */
        g_signal_emit(self, signals[SIGNAL_MESSAGE_ADDED], 0, message);
        return FALSE;
    }

    g_signal_emit(self, signals[SIGNAL_MESSAGE_ADDED], 0, message);

    return TRUE;
}

/*
 * One line that annotates a message already in the transcript.
 *
 * The transcript is append-only -- rewriting a line would change history
 * an agent has already reasoned from -- so what is learnt about a
 * message after it was written is a line of its own, naming the message
 * by id.  It has no `sender` or `body`, so a daemon that predates it
 * skips it as it skips any line it cannot read, and the message reads as
 * it did before.
 */
static gboolean write_annotation_line(ClawtRoom  *self,
                                      JsonNode   *root,
                                      GError    **error);

static gboolean
append_annotation(
	ClawtRoom    *self,
	const gchar  *message_id,
	const gchar  *member,
	const gchar  *value,
	GError      **error
){
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) root = NULL;

	if (self->transcript_path == NULL)
		return TRUE;

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "annotates");
	json_builder_add_string_value(builder, message_id);
	json_builder_set_member_name(builder, member);
	json_builder_add_string_value(builder, value);
	json_builder_end_object(builder);

	root = json_builder_get_root(builder);
	return write_annotation_line(self, root, error);
}

/*
 * The line itself, appended to the transcript: shared by every kind of
 * annotation, whatever its value is.
 */
static gboolean
write_annotation_line(
	ClawtRoom    *self,
	JsonNode     *root,
	GError      **error
){
	g_autoptr(JsonGenerator) generator = NULL;
	g_autofree gchar *line = NULL;

	(void)error;

	if (self->transcript_path == NULL)
		return TRUE;

	generator = json_generator_new();
	json_generator_set_root(generator, root);
	line = json_generator_to_data(generator, NULL);

	queue_transcript_line(self->transcript_path, g_steal_pointer(&line));
	return TRUE;
}

/* The message with @message_id, newest first since that is where it is. */
static ClawtMessage *
find_message(
	ClawtRoom   *self,
	const gchar *message_id
){
	guint i;

	if (message_id == NULL)
		return NULL;

	for (i = self->messages->len; i > 0; i--) {
		ClawtMessage *message = g_ptr_array_index(self->messages, i - 1);

		if (g_strcmp0(clawt_message_get_id(message), message_id) == 0)
			return message;
	}

	return NULL;
}

gboolean
clawt_room_mark_steered(
	ClawtRoom    *self,
	const gchar  *message_id,
	const gchar  *outcome,
	GError      **error
){
	ClawtMessage *message;

	g_return_val_if_fail(CLAWT_IS_ROOM(self), FALSE);
	g_return_val_if_fail(outcome != NULL, FALSE);

	message = find_message(self, message_id);
	if (message == NULL)
		return FALSE;

	/* Once: a second answer for the same message changes nothing. */
	if (clawt_message_get_steered(message) != NULL)
		return TRUE;

	clawt_message_set_steered(message, outcome);

	return append_annotation(self, message_id, "steered", outcome, error);
}

gboolean
clawt_room_restore_annotation(
	ClawtRoom   *self,
	const gchar *message_id,
	const gchar *member,
	const gchar *value
){
	ClawtMessage *message;

	g_return_val_if_fail(CLAWT_IS_ROOM(self), FALSE);

	message = find_message(self, message_id);
	if (message == NULL || member == NULL)
		return FALSE;

	if (g_strcmp0(member, "steered") == 0) {
		clawt_message_set_steered(message, value);
		return TRUE;
	}

	/* A kind this build does not know: left alone, as an unread line. */
	return FALSE;
}

ClawtMessage *
clawt_room_get_message(
	ClawtRoom   *self,
	const gchar *message_id
){
	g_return_val_if_fail(CLAWT_IS_ROOM(self), NULL);

	return find_message(self, message_id);
}

gboolean
clawt_room_react(
	ClawtRoom           *self,
	const gchar         *message_id,
	const ClawtReaction *reaction,
	gboolean             add,
	gboolean            *changed,
	GError             **error
){
	ClawtMessage *message;
	gboolean did;
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) root = NULL;

	g_return_val_if_fail(CLAWT_IS_ROOM(self), FALSE);
	g_return_val_if_fail(reaction != NULL, FALSE);

	if (changed != NULL)
		*changed = FALSE;

	message = find_message(self, message_id);
	if (message == NULL) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            "no message %s in room %s", message_id ? message_id : "(none)",
		            self->room_id);
		return FALSE;
	}

	/* 1. The message itself, in memory. */
	did = add ? clawt_message_add_reaction(message, reaction)
	          : clawt_message_remove_reaction(message,
	                clawt_reaction_get_sender_id(reaction),
	                clawt_reaction_get_emoji(reaction));
	if (!did)
		return TRUE;
	if (changed != NULL)
		*changed = TRUE;

	/* 2. The transcript: one annotation line, appended. */
	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "annotates");
	json_builder_add_string_value(builder, message_id);
	json_builder_set_member_name(builder, "reaction");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "from");
	json_builder_add_string_value(builder, clawt_reaction_get_sender_id(reaction));
	if (g_strcmp0(clawt_reaction_get_sender_name(reaction),
	              clawt_reaction_get_sender_id(reaction)) != 0) {
		json_builder_set_member_name(builder, "name");
		json_builder_add_string_value(builder,
			clawt_reaction_get_sender_name(reaction));
	}
	json_builder_set_member_name(builder, "emoji");
	json_builder_add_string_value(builder, clawt_reaction_get_emoji(reaction));
	json_builder_set_member_name(builder, "ts");
	json_builder_add_int_value(builder, clawt_reaction_get_timestamp(reaction));
	json_builder_set_member_name(builder, "added");
	json_builder_add_boolean_value(builder, add);
	json_builder_end_object(builder);
	json_builder_end_object(builder);

	root = json_builder_get_root(builder);
	return write_annotation_line(self, root, error);
}

gboolean
clawt_room_restore_reaction(
	ClawtRoom   *self,
	const gchar *message_id,
	JsonObject  *reaction
){
	ClawtMessage *message;
	const gchar *from;
	const gchar *emoji;
	g_autoptr(ClawtReaction) r = NULL;

	g_return_val_if_fail(CLAWT_IS_ROOM(self), FALSE);

	message = find_message(self, message_id);
	if (message == NULL || reaction == NULL)
		return FALSE;

	from = json_object_get_string_member_with_default(reaction, "from", NULL);
	emoji = json_object_get_string_member_with_default(reaction, "emoji", NULL);
	if (from == NULL || emoji == NULL || *emoji == '\0')
		return FALSE;

	if (!json_object_get_boolean_member_with_default(reaction, "added", TRUE))
		return clawt_message_remove_reaction(message, from, emoji);

	r = clawt_reaction_new(from,
		json_object_get_string_member_with_default(reaction, "name", NULL),
		emoji, json_object_get_int_member_with_default(reaction, "ts", 0));
	return clawt_message_add_reaction(message, r);
}

guint
clawt_room_get_message_count(ClawtRoom *self)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), 0);

    return self->messages->len;
}

GPtrArray *
clawt_room_peek_messages(ClawtRoom *self)
{
    g_return_val_if_fail(CLAWT_IS_ROOM(self), NULL);

    return self->messages;
}

GPtrArray *
clawt_room_get_history(ClawtRoom *self, guint limit)
{
    return clawt_room_get_history_before(self, NULL, limit, NULL);
}

GPtrArray *
clawt_room_get_history_before(ClawtRoom *self, const gchar *before,
                              guint limit, gboolean *out_more)
{
    GPtrArray *out;
    guint start;
    guint end;
    guint i;

    if (out_more != NULL)
        *out_more = FALSE;

    g_return_val_if_fail(CLAWT_IS_ROOM(self), NULL);

    end = self->messages->len;

    if (before != NULL) {
        gint index = clawt_room_message_index(self, before, NULL);

        if (index < 0)
            return NULL;

        end = (guint)index;
    }

    out = g_ptr_array_new_with_free_func((GDestroyNotify)clawt_message_free);

    start = (limit > 0 && end > limit) ? end - limit : 0;

    if (out_more != NULL)
        *out_more = start > 0;

    for (i = start; i < end; i++)
        g_ptr_array_add(out,
                        clawt_message_copy(g_ptr_array_index(self->messages,
                                                             i)));

    return out;
}

/*
 * Whether a message is one the operator is waiting to read.
 *
 * Everything but their own: the same exclusion the live rule
 * (clawt_unread_should_count()) makes, so a count seeded from the
 * daemon and one kept from events agree on what they count.
 */
static gboolean
counts_as_unread(ClawtMessage *message)
{
    /* Nor a change note, as clawt_unread_should_count_message() says. */
    return g_strcmp0(clawt_message_get_sender_id(message), "user") != 0 &&
           clawt_message_get_change(message) == NULL;
}

guint
clawt_room_count_unread(ClawtRoom   *self,
                        const gchar *last_id,
                        gint64       last_ts)
{
    guint count = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_ROOM(self), 0);

    /*
     * By id: walked backwards from the newest, stopping on the mark.
     * The common case is a mark a few messages from the end, so this
     * reads a handful of entries rather than the whole history.
     *
     * The walk also stops once it is past the mark's second -- a
     * message older than that cannot be the one marked -- and then the
     * id is gone, so the count falls back to the time below.
     */
    if (last_id != NULL) {
        for (i = self->messages->len; i > 0; i--) {
            ClawtMessage *message = g_ptr_array_index(self->messages, i - 1);

            if (g_strcmp0(clawt_message_get_id(message), last_id) == 0)
                return count;

            if (clawt_message_get_timestamp(message) < last_ts)
                break;

            if (counts_as_unread(message))
                count++;
        }

        count = 0;
    }

    /*
     * By time: what is left when the id is missing or was never given.
     * Strictly after the mark's second, so a message from the same
     * second as a mark whose message is gone is taken as read -- the
     * conservative side, since a count that is one short is noticed far
     * less than one that never clears.
     */
    for (i = self->messages->len; i > 0; i--) {
        ClawtMessage *message = g_ptr_array_index(self->messages, i - 1);

        if (clawt_message_get_timestamp(message) <= last_ts)
            break;

        if (counts_as_unread(message))
            count++;
    }

    return count;
}

gboolean
clawt_room_get_latest(ClawtRoom    *self,
                      const gchar **out_id,
                      gint64       *out_ts)
{
    ClawtMessage *message;

    if (out_id != NULL)
        *out_id = NULL;

    if (out_ts != NULL)
        *out_ts = 0;

    g_return_val_if_fail(CLAWT_IS_ROOM(self), FALSE);

    if (self->messages->len == 0)
        return FALSE;

    message = g_ptr_array_index(self->messages, self->messages->len - 1);

    if (out_id != NULL)
        *out_id = clawt_message_get_id(message);

    if (out_ts != NULL)
        *out_ts = clawt_message_get_timestamp(message);

    return TRUE;
}

gint
clawt_room_message_index(ClawtRoom   *self,
                         const gchar *message_id,
                         gint64      *out_ts)
{
    guint i;

    if (out_ts != NULL)
        *out_ts = 0;

    g_return_val_if_fail(CLAWT_IS_ROOM(self), -1);

    if (message_id == NULL)
        return -1;

    /* From the newest, where a mark almost always is. */
    for (i = self->messages->len; i > 0; i--) {
        ClawtMessage *message = g_ptr_array_index(self->messages, i - 1);

        if (g_strcmp0(clawt_message_get_id(message), message_id) == 0) {
            if (out_ts != NULL)
                *out_ts = clawt_message_get_timestamp(message);

            return (gint)(i - 1);
        }
    }

    return -1;
}

static void
clawt_room_finalize(GObject *object)
{
    ClawtRoom *self = CLAWT_ROOM(object);

    g_clear_pointer(&self->room_id, g_free);
    g_clear_pointer(&self->name, g_free);
    g_clear_pointer(&self->transcript_path, g_free);
    g_clear_pointer(&self->team, g_free);
    g_clear_pointer(&self->members, g_ptr_array_unref);
    g_clear_pointer(&self->messages, g_ptr_array_unref);

    G_OBJECT_CLASS(clawt_room_parent_class)->finalize(object);
}

static void
clawt_room_class_init(ClawtRoomClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = clawt_room_finalize;

    /**
     * ClawtRoom::message-added:
     * @self: the room
     * @message: the message
     */
    signals[SIGNAL_MESSAGE_ADDED] =
        g_signal_new("message-added", CLAWT_TYPE_ROOM, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 1, CLAWT_TYPE_MESSAGE);

    /**
     * ClawtRoom::members-changed:
     * @self: the room
     */
    signals[SIGNAL_MEMBERS_CHANGED] =
        g_signal_new("members-changed", CLAWT_TYPE_ROOM, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
clawt_room_init(ClawtRoom *self)
{
    const ClawtSchemaEntry *entry = clawt_config_schema_lookup("rooms.max_chain");

    /*
     * The schema's default, for every room -- a direct room, one an
     * agent made with clawtilla_create_room, one a routine owns -- and
     * not only the declared rooms whose spec carries it.  Read from the
     * table rather than written here as a 3, so the documented default
     * and this one are the same number.
     */
    self->max_chain = (entry != NULL && entry->default_value != NULL)
        ? (guint)g_ascii_strtoull(entry->default_value, NULL, 10) : 0;

    self->members = g_ptr_array_new_with_free_func(g_free);
    self->messages = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_message_free);
}
