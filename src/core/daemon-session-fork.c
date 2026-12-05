/*
 * daemon-session-fork.c - Fork a conversation into a new session
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * session.fork {room, message_id, name?} starts a new session with the
 * same agent whose history is the conversation up to and including one
 * message (VENTURE #152).  Three parts:
 *
 *   - the transcript: every line up to the message is copied into the
 *     new room, with a new id, its timestamp, and forked_from naming the
 *     original;
 *   - the agent's context: the CLI's own fork when that reproduces the
 *     point exactly (clawt_session_fork_native_why()), and otherwise a
 *     replay -- the first delivery into the new room carries the copied
 *     history as a fenced preamble (clawt_daemon_session_preface());
 *   - the lineage: the new session's row records forked_from, and the
 *     room gets a note saying where it came from and which mode it used.
 *
 * Nothing else forks.  Tasks, held deliveries, decisions and a turn in
 * progress belong to the conversation that started them; this file
 * never touches the task manager, the mailboxes or the decision store,
 * and a fork at a message whose turn is still running is refused.
 *
 * session_turns (clawt-session-store.c) is what makes the native rule
 * decidable: the reply path records, for each answered turn of a
 * session room, which delivery it took and which message answered it.
 */

#include "clawtilla.h"

#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "chat/clawt-session-store.h"

/*
 * How long a fork waits for the agent's chat.session_forked before it
 * replays instead.  An agent that listed the feature answers at once:
 * the record lookup is one indexed read.  A link that dropped between
 * the request and the answer never answers at all, and the operator is
 * waiting on the reply.
 */
#define FORK_ANSWER_TIMEOUT_MS (10000)

/* What the default config says, for a daemon with no config loaded. */
#define FORK_REPLAY_MAX_BYTES_DEFAULT (32768)

/* One fork waiting for chat.session_forked, by envelope id. */
typedef struct {
	ClawtDaemon               *self;
	gchar                     *envelope;
	gchar                     *agent;
	gchar                     *sid;
	gchar                     *source_room;
	gchar                     *source_name;
	gchar                     *message_id;
	gint64                     message_ts;
	guint                      copied;
	ClawtDaemonSessionForkDone done;
	gpointer                   user_data;
	GSource                   *timeout;
} ForkWait;

static void
fork_wait_free(gpointer data)
{
	ForkWait *wait = data;

	if (wait->timeout != NULL) {
		g_source_destroy(wait->timeout);
		g_source_unref(wait->timeout);
	}

	/*
	 * Still waiting when the daemon stops: whoever asked is told, so a
	 * client is not left waiting on a socket that has gone.
	 */
	if (wait->done != NULL) {
		g_autoptr(GError) error = g_error_new_literal(CLAWT_ERROR,
			CLAWT_ERROR_CANCELLED,
			"the daemon stopped before the fork was answered");

		wait->done(wait->self, NULL, error, wait->user_data);
	}

	g_free(wait->envelope);
	g_free(wait->agent);
	g_free(wait->sid);
	g_free(wait->source_room);
	g_free(wait->source_name);
	g_free(wait->message_id);
	g_free(wait);
}

/* ── The lineage ─────────────────────────────────────────────────── */

/*
 * forked_from as stored: where the session came from, how its context
 * was carried, and whether the replay is still owed to the agent.
 */
static gchar *
lineage_json(const gchar *source_room,
	     const gchar *source_name,
	     const gchar *message_id,
	     gint64       message_ts,
	     const gchar *mode,
	     guint        copied,
	     gboolean     replay_pending)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) root = NULL;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "room");
	json_builder_add_string_value(builder, source_room);
	json_builder_set_member_name(builder, "message");
	json_builder_add_string_value(builder, message_id);
	json_builder_set_member_name(builder, "ts");
	json_builder_add_int_value(builder, message_ts);
	json_builder_set_member_name(builder, "name");
	json_builder_add_string_value(builder,
		source_name != NULL ? source_name : source_room);
	json_builder_set_member_name(builder, "mode");
	json_builder_add_string_value(builder, mode);
	json_builder_set_member_name(builder, "replayed");
	json_builder_add_int_value(builder, (gint64)copied);
	json_builder_set_member_name(builder, "replay_pending");
	json_builder_add_boolean_value(builder, replay_pending);
	json_builder_end_object(builder);

	root = json_builder_get_root(builder);
	json_generator_set_root(generator, root);

	return json_generator_to_data(generator, NULL);
}

/*
 * The stored lineage, parsed.
 *
 * Returns: (transfer full) (nullable): the object, or %NULL when the row
 *   has none or it does not parse as one
 */
static JsonObject *
lineage_parse(const gchar *text)
{
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;

	if (text == NULL)
		return NULL;

	parser = json_parser_new();

	if (!json_parser_load_from_data(parser, text, -1, NULL))
		return NULL;

	root = json_parser_get_root(parser);

	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return NULL;

	return json_object_ref(json_node_get_object(root));
}

/* ── Which agent a room is a conversation with ───────────────────── */

/*
 * The agent @room is a one-to-one conversation with: a session room
 * names it, and the operator's direct room with an agent has it as the
 * other member.  Group rooms, task rooms and two agents' rooms are not
 * forked: a session is the operator and one agent.
 *
 * Returns: (transfer full) (nullable): the agent id
 */
static gchar *
conversation_agent(ClawtDaemon *self, ClawtRoom *room)
{
	g_autofree gchar *agent = NULL;
	GPtrArray *members;
	guint i;

	if (clawt_session_parse(clawt_room_get_id(room), &agent, NULL))
		return g_steal_pointer(&agent);

	members = clawt_room_get_members(room);

	for (i = 0; members != NULL && i < members->len; i++) {
		const gchar *member = g_ptr_array_index(members, i);
		g_autofree gchar *direct = NULL;

		if (g_strcmp0(member, CLAWT_SESSION_OPERATOR) == 0)
			continue;

		if (self->config == NULL ||
		    clawt_config_get_agent(self->config, member) == NULL)
			continue;

		direct = clawt_room_manager_direct_id(CLAWT_SESSION_OPERATOR,
						      member);

		if (g_strcmp0(direct, clawt_room_get_id(room)) == 0)
			return g_strdup(member);
	}

	return NULL;
}

/* ── Copying the transcript ──────────────────────────────────────── */

/*
 * One line of the source, as a line of the fork: a new id, the same
 * timestamp (so the day separators read truthfully), and forked_from
 * naming the original.  What a client draws a line by comes along;
 * what routed it does not -- a copied line invites no reply, and its
 * task id is shown, not re-owned.
 */
static ClawtMessage *
copy_line(ClawtMessage *original, const gchar *room_id)
{
	ClawtMessage *copy = clawt_message_new(room_id,
		clawt_message_get_sender_id(original),
		clawt_message_get_body(original));

	clawt_message_set_timestamp(copy, clawt_message_get_timestamp(original));
	clawt_message_set_sender_name(copy,
		clawt_message_get_sender_name(original));
	clawt_message_set_task_id(copy, clawt_message_get_task_id(original));
	clawt_message_set_invites_reply(copy, FALSE);
	clawt_message_set_interrupted(copy,
		clawt_message_get_interrupted(original));
	clawt_message_set_consult(copy, clawt_message_get_consult(original));
	clawt_message_set_answer_from(copy,
		clawt_message_get_answer_from(original));
	clawt_message_set_forked_from(copy, clawt_message_get_id(original));

	return copy;
}

/* ── Settling a fork ─────────────────────────────────────────────── */

static gint64
replay_max_bytes(ClawtDaemon *self)
{
	if (self->config == NULL)
		return FORK_REPLAY_MAX_BYTES_DEFAULT;

	return clawt_config_get_int(self->config,
				    "sessions.fork_replay_max_bytes");
}

/*
 * The note that opens the fork's own part of the room: where it came
 * from, and which mode carried the agent's context.  Recorded, never
 * delivered -- it is the operator's, and the agent has the history.
 */
static void
post_fork_note(ClawtDaemon *self,
	       const gchar *room_id,
	       const gchar *source_name,
	       const gchar *source_room,
	       gint64       message_ts,
	       gboolean     native,
	       guint        copied)
{
	g_autoptr(ClawtMessage) note = NULL;
	g_autoptr(GDateTime) when = NULL;
	g_autofree gchar *stamp = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *escaped = clawt_preamble_escape_all(
		source_name != NULL ? source_name : source_room);
	g_autofree gchar *name = clawt_preamble_defuse_override(escaped);

	when = g_date_time_new_from_unix_local(message_ts);
	stamp = when != NULL ? g_date_time_format(when, "%Y-%m-%d %H:%M")
			     : g_strdup("?");

	if (native)
		body = g_strdup_printf(
			"[clawtilla] Forked from \"%s\" at %s -- native fork: "
			"the agent's own context was copied at that message.",
			name, stamp);
	else
		body = g_strdup_printf(
			"[clawtilla] Forked from \"%s\" at %s -- replayed %u "
			"message%s: the agent is handed them as history with the "
			"first message sent here.",
			name, stamp, copied, copied == 1 ? "" : "s");

	note = clawt_message_new(room_id, CLAWT_SYSTEM_SENDER, body);
	clawt_message_set_invites_reply(note, FALSE);

	if (self->router != NULL)
		clawt_mailbox_router_record(self->router, note, NULL);
}

/*
 * Ends one fork: the lineage written with its mode, the note, the
 * event, and the answer.
 */
static void
settle_fork(ClawtDaemon               *self,
	    const gchar               *agent,
	    const gchar               *sid,
	    const gchar               *source_room,
	    const gchar               *source_name,
	    const gchar               *message_id,
	    gint64                     message_ts,
	    guint                      copied,
	    gboolean                   native,
	    const gchar               *why,
	    ClawtDaemonSessionForkDone done,
	    gpointer                   user_data)
{
	g_autofree gchar *lineage = NULL;
	g_autofree gchar *room = clawt_session_room_id(agent, sid);
	g_autoptr(ClawtSessionRow) row = NULL;
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) answer = NULL;
	g_autoptr(GError) error = NULL;

	lineage = lineage_json(source_room, source_name, message_id,
			       message_ts, native ? "native" : "replay", copied,
			       !native);

	if (!clawt_session_store_set_forked_from(self->sessions, agent, sid,
						 lineage, &error))
		g_warning("sessions: could not record the lineage of %s: %s",
			  room, error != NULL ? error->message : "no such row");

	post_fork_note(self, room, source_name, source_room, message_ts,
		       native, copied);

	g_message("sessions: forked %s at %s into %s (%s%s%s)", source_room,
		  message_id, room, native ? "native" : "replay",
		  why != NULL ? ": " : "", why != NULL ? why : "");

	clawt_event_bus_emit(self->bus, "session.created", room);

	if (done == NULL)
		return;

	row = clawt_session_store_get(self->sessions, agent, sid);
	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "agent");
	json_builder_add_string_value(builder, agent);
	json_builder_set_member_name(builder, "sid");
	json_builder_add_string_value(builder, sid);
	json_builder_set_member_name(builder, "room");
	json_builder_add_string_value(builder, room);
	json_builder_set_member_name(builder, "name");
	json_builder_add_string_value(builder,
		row != NULL ? row->name : CLAWT_SESSION_DEFAULT_NAME);
	json_builder_set_member_name(builder, "mode");
	json_builder_add_string_value(builder, native ? "native" : "replay");
	json_builder_set_member_name(builder, "replayed");
	json_builder_add_int_value(builder, native ? 0 : (gint64)copied);

	/* Why it is a replay, for the operator who expected otherwise. */
	if (!native && why != NULL) {
		json_builder_set_member_name(builder, "why");
		json_builder_add_string_value(builder, why);
	}

	json_builder_set_member_name(builder, "forked_from");
	{
		g_autoptr(JsonParser) parser = json_parser_new();

		if (json_parser_load_from_data(parser, lineage, -1, NULL))
			json_builder_add_value(builder, json_node_copy(
				json_parser_get_root(parser)));
		else
			json_builder_add_null_value(builder);
	}

	json_builder_end_object(builder);
	answer = json_builder_get_root(builder);

	done(self, answer, NULL, user_data);
}

/* Settles a waiting fork and forgets it. */
static void
settle_wait(ForkWait *wait, gboolean native, const gchar *why)
{
	ClawtDaemon *self = wait->self;
	ClawtDaemonSessionForkDone done = wait->done;
	g_autofree gchar *envelope = g_strdup(wait->envelope);

	/* Taken first, so freeing the wait does not answer a second time. */
	wait->done = NULL;

	settle_fork(self, wait->agent, wait->sid, wait->source_room,
		    wait->source_name, wait->message_id, wait->message_ts,
		    wait->copied, native, why, done, wait->user_data);

	if (self->session_forks != NULL)
		g_hash_table_remove(self->session_forks, envelope);
}

static gboolean
on_fork_timeout(gpointer data)
{
	ForkWait *wait = data;

	g_source_unref(wait->timeout);
	wait->timeout = NULL;

	settle_wait(wait, FALSE,
		    "the agent did not answer the fork request in time");

	return G_SOURCE_REMOVE;
}

void
clawt_daemon_on_session_forked(ClawtLinkServer *server,
			       const gchar     *agent_id,
			       const gchar     *envelope_id,
			       const gchar     *new_key,
			       const gchar     *mode,
			       const gchar     *reason,
			       const gchar     *error_text,
			       ClawtDaemon     *self)
{
	ForkWait *wait;
	g_autofree gchar *why = NULL;

	(void)server;
	(void)new_key;

	if (self->session_forks == NULL || envelope_id == NULL)
		return;

	wait = g_hash_table_lookup(self->session_forks, envelope_id);

	/* An answer from another agent's link does not settle this one. */
	if (wait == NULL || g_strcmp0(wait->agent, agent_id) != 0)
		return;

	if (g_strcmp0(mode, "native") == 0) {
		settle_wait(wait, TRUE, NULL);
		return;
	}

	/*
	 * Anything but native is a replay: the four reasons a fork cannot
	 * be native, and the request errors too.  Replay is always correct;
	 * a native fork the agent did not confirm is not.
	 */
	why = g_strdup_printf("the agent answered %s%s%s",
			      reason != NULL ? reason : "unavailable",
			      error_text != NULL ? ": " : "",
			      error_text != NULL ? error_text : "");
	settle_wait(wait, FALSE, why);
}

/* ── The request ─────────────────────────────────────────────────── */

gboolean
clawt_daemon_session_fork(ClawtDaemon               *self,
			  const gchar               *room_id,
			  const gchar               *message_id,
			  const gchar               *name,
			  gboolean                   allow_native,
			  ClawtDaemonSessionForkDone done,
			  gpointer                   user_data,
			  GError                   **error)
{
	ClawtRoom *source;
	ClawtRoom *target;
	ClawtAgent *agent_object = NULL;
	ClawtLink *link = NULL;
	g_autofree gchar *agent = NULL;
	g_autofree gchar *sid = NULL;
	g_autofree gchar *fork_name = NULL;
	g_autofree gchar *source_name = NULL;
	g_autofree gchar *from_key = NULL;
	g_autofree gchar *new_key = NULL;
	g_autoptr(GPtrArray) history = NULL;
	g_autoptr(ClawtSessionRow) row = NULL;
	g_autoptr(ClawtSessionTurn) latest = NULL;
	ClawtMessage *point = NULL;
	const gchar *why;
	gboolean source_is_session;
	gint64 point_ts;
	guint index = 0;
	guint i;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	if (self->sessions == NULL || self->rooms == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
				    "sessions are not available");
		return FALSE;
	}

	if (room_id == NULL || room_id[0] == '\0' || message_id == NULL ||
	    message_id[0] == '\0') {
		g_set_error_literal(error, CLAWT_ERROR,
				    CLAWT_ERROR_INVALID_ARGUMENT,
				    "a fork names a room and a message");
		return FALSE;
	}

	/* ── 1. The conversation and the message ── */

	source = clawt_room_manager_get(self->rooms, room_id);

	if (source == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			    "no room %s", room_id);
		return FALSE;
	}

	agent = conversation_agent(self, source);

	if (agent == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			    "%s is not a conversation with one agent; only a "
			    "session or the main conversation with an agent "
			    "can be forked", room_id);
		return FALSE;
	}

	if (self->config == NULL ||
	    clawt_config_get_agent(self->config, agent) == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			    "no such agent %s", agent);
		return FALSE;
	}

	/*
	 * A deleted session is a tombstone waiting for its drop: its room
	 * is forgotten, but a client holding an old id must not fork from
	 * what the operator was told is gone (#150).
	 */
	if (clawt_session_room_is(room_id)) {
		g_autofree gchar *deleted_sid = NULL;
		g_autoptr(ClawtSessionRow) deleted_row = NULL;

		clawt_session_parse(room_id, NULL, &deleted_sid);
		deleted_row = clawt_session_store_get(self->sessions, agent,
						      deleted_sid);

		if (deleted_row != NULL && deleted_row->deleted) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
				    "no room %s", room_id);
			return FALSE;
		}
	}

	history = clawt_room_get_history(source, 0);

	for (i = 0; history != NULL && i < history->len; i++) {
		ClawtMessage *message = g_ptr_array_index(history, i);

		if (g_strcmp0(clawt_message_get_id(message), message_id) == 0) {
			point = message;
			index = i;
			break;
		}
	}

	if (point == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			    "no message %s in %s", message_id, room_id);
		return FALSE;
	}

	/*
	 * ── 2. Not mid-turn ──
	 *
	 * A turn running in the source room answers its input message, so
	 * a fork at that message or anything after it would copy a
	 * conversation whose next line has not been written.  When the
	 * turn's input is not a room message (a merged delivery), the
	 * agent's own last line is where the answered part ends.
	 */
	if (self->agents != NULL)
		agent_object = clawt_agent_manager_get(self->agents, agent);

	if (agent_object != NULL &&
	    clawt_agent_is_typing_in(agent_object, room_id)) {
		ClawtMailboxItem *input =
			clawt_agent_get_turn_input_in(agent_object, room_id);
		const gchar *input_id = input != NULL
			? clawt_mailbox_item_get_message_id(input) : NULL;
		gboolean found = FALSE;
		guint start = 0;

		for (i = 0; input_id != NULL && i < history->len; i++) {
			if (g_strcmp0(clawt_message_get_id(
				    g_ptr_array_index(history, i)), input_id) == 0) {
				start = i;
				found = TRUE;
				break;
			}
		}

		if (!found) {
			/* Just after the agent's last line, or the start. */
			for (i = history->len; i > 0; i--) {
				if (g_strcmp0(clawt_message_get_sender_id(
					    g_ptr_array_index(history, i - 1)),
					    agent) == 0) {
					start = i;
					break;
				}
			}
		}

		if (index >= start) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
				    "%s is still answering that message; fork "
				    "from it once the turn has ended", agent);
			return FALSE;
		}
	}

	/* ── 3. The new session ── */

	source_is_session = clawt_session_room_is(room_id);

	if (source_is_session) {
		g_autofree gchar *source_sid = NULL;
		g_autoptr(ClawtSessionRow) source_row = NULL;

		clawt_session_parse(room_id, NULL, &source_sid);
		source_row = clawt_session_store_get(self->sessions, agent,
						     source_sid);
		source_name = g_strdup(source_row != NULL ? source_row->name
							  : clawt_room_get_name(source));
	} else {
		source_name = g_strdup(clawt_room_get_name(source) != NULL
			? clawt_room_get_name(source) : room_id);
	}

	if (name != NULL && name[0] != '\0') {
		fork_name = g_strdup(name);
	} else {
		g_autofree gchar *whole = g_strdup_printf("Fork of %s",
							  source_name);

		fork_name = g_utf8_substring(whole, 0, MIN(
			g_utf8_strlen(whole, -1), CLAWT_SESSION_TITLE_MAX));
	}

	sid = clawt_generate_id(NULL);
	row = clawt_session_store_add(self->sessions, agent, sid, fork_name, 0,
		self->config != NULL
			? clawt_agent_config_get_int(
				clawt_config_get_agent(self->config, agent),
				"sessions.max_open")
			: 8,
		TRUE, error);

	if (row == NULL)
		return FALSE;

	target = clawt_room_manager_get_session(self->rooms, agent, sid,
						row->name);

	if (target == NULL) {
		clawt_session_store_remove(self->sessions, agent, sid);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "could not create the room for session %s", sid);
		return FALSE;
	}

	/*
	 * The lineage is written before the copy, as a replay with the
	 * preamble still owed.  A daemon that stops between here and the
	 * answer comes back with a session that replays -- never with one
	 * that is silently missing its context.
	 */
	point_ts = clawt_message_get_timestamp(point);
	{
		g_autofree gchar *lineage = lineage_json(room_id, source_name,
			message_id, point_ts, "replay", index + 1, TRUE);

		clawt_session_store_set_forked_from(self->sessions, agent, sid,
						    lineage, NULL);
	}

	/* ── 4. The transcript, up to and including the message ── */

	for (i = 0; i <= index; i++) {
		g_autoptr(ClawtMessage) copy = copy_line(
			g_ptr_array_index(history, i), clawt_room_get_id(target));
		g_autoptr(GError) local = NULL;

		if (!clawt_room_append(target, copy, &local))
			g_warning("sessions: could not copy a line into %s: %s",
				  clawt_room_get_id(target),
				  local != NULL ? local->message : "unknown");
	}

	clawt_daemon_session_watch(self, target);
	clawt_session_store_touch(self->sessions, agent, sid, point_ts);

	/*
	 * ── 5. Native or replay ──
	 *
	 * Native only when the rule says the CLI's fork reproduces this
	 * point, and the request can wait for the agent's answer.
	 */
	if (self->link_server != NULL)
		link = clawt_link_server_get_link(self->link_server, agent);

	if (source_is_session)
		latest = clawt_session_store_latest_turn(self->sessions, room_id);

	why = clawt_session_fork_native_why(
		link != NULL && clawt_link_get_can_session_fork(link),
		source_is_session, latest, history, index, agent);

	if (why == NULL && !allow_native)
		why = "this request cannot wait for the agent's answer";

	if (why == NULL) {
		g_autofree gchar *envelope = clawt_generate_id("fork");
		g_autoptr(GError) local = NULL;

		from_key = clawt_session_key_for_room(room_id);
		new_key = clawt_session_key_for_room(clawt_room_get_id(target));

		if (clawt_link_session_fork(link, from_key, latest->item_id,
					    new_key, envelope, &local)) {
			ForkWait *wait = g_new0(ForkWait, 1);

			wait->self = self;
			wait->envelope = g_strdup(envelope);
			wait->agent = g_strdup(agent);
			wait->sid = g_strdup(sid);
			wait->source_room = g_strdup(room_id);
			wait->source_name = g_strdup(source_name);
			wait->message_id = g_strdup(message_id);
			wait->message_ts = point_ts;
			wait->copied = index + 1;
			wait->done = done;
			wait->user_data = user_data;
			wait->timeout = g_timeout_source_new(FORK_ANSWER_TIMEOUT_MS);
			g_source_set_callback(wait->timeout, on_fork_timeout, wait,
					      NULL);
			g_source_attach(wait->timeout, self->main_context);

			if (self->session_forks == NULL)
				self->session_forks = g_hash_table_new_full(
					g_str_hash, g_str_equal, g_free,
					fork_wait_free);

			g_hash_table_insert(self->session_forks,
					    g_steal_pointer(&envelope), wait);
			return TRUE;
		}

		g_message("sessions: could not ask %s to fork natively: %s",
			  agent, local != NULL ? local->message : "unknown");
		why = "the fork request did not reach the agent";
	}

	settle_fork(self, agent, sid, room_id, source_name, message_id,
		    point_ts, index + 1, FALSE, why, done, user_data);

	return TRUE;
}

/* ── The replay, on the first delivery ───────────────────────────── */

gchar *
clawt_daemon_session_preface(ClawtMailboxRouter *router,
			     const gchar        *agent_id,
			     const gchar        *room_id,
			     gboolean            consume,
			     gpointer            user_data)
{
	ClawtDaemon *self = user_data;
	g_autofree gchar *agent = NULL;
	g_autofree gchar *sid = NULL;
	g_autoptr(ClawtSessionRow) row = NULL;
	g_autoptr(JsonObject) lineage = NULL;
	g_autoptr(GPtrArray) history = NULL;
	g_autoptr(GPtrArray) copied = NULL;
	g_autofree gchar *preface = NULL;
	ClawtRoom *room;
	guint i;

	(void)router;

	if (self->sessions == NULL || self->rooms == NULL)
		return NULL;

	if (!clawt_session_parse(room_id, &agent, &sid) ||
	    g_strcmp0(agent, agent_id) != 0)
		return NULL;

	row = clawt_session_store_get(self->sessions, agent, sid);

	if (row == NULL || row->forked_from == NULL)
		return NULL;

	lineage = lineage_parse(row->forked_from);

	if (lineage == NULL ||
	    g_strcmp0(json_object_get_string_member_with_default(lineage,
		    "mode", NULL), "replay") != 0 ||
	    !json_object_get_boolean_member_with_default(lineage,
		    "replay_pending", FALSE))
		return NULL;

	/* Delivered: the replay is spent, and the row says so. */
	if (consume) {
		if (self->session_prefaces != NULL)
			g_hash_table_remove(self->session_prefaces, room_id);

		g_autofree gchar *spent = lineage_json(
			json_object_get_string_member_with_default(lineage,
				"room", ""),
			json_object_get_string_member_with_default(lineage,
				"name", NULL),
			json_object_get_string_member_with_default(lineage,
				"message", ""),
			json_object_get_int_member_with_default(lineage, "ts", 0),
			"replay",
			(guint)json_object_get_int_member_with_default(lineage,
				"replayed", 0),
			FALSE);

		clawt_session_store_set_forked_from(self->sessions, agent, sid,
						    spent, NULL);
		return NULL;
	}

	/* Built once for this fork; a retried delivery reads it back. */
	if (self->session_prefaces != NULL) {
		const gchar *built = g_hash_table_lookup(self->session_prefaces,
							 room_id);

		if (built != NULL)
			return g_strdup(built);
	}

	/*
	 * Built from the fork's own copy, not the source: the source may
	 * have moved on or been deleted since.  Only copied lines: the
	 * fork's note is the operator's.
	 */
	room = clawt_room_manager_get(self->rooms, room_id);

	if (room == NULL)
		return NULL;

	history = clawt_room_get_history(room, 0);
	copied = g_ptr_array_new();

	for (i = 0; history != NULL && i < history->len; i++) {
		ClawtMessage *message = g_ptr_array_index(history, i);

		if (clawt_message_get_forked_from(message) != NULL)
			g_ptr_array_add(copied, message);
	}

	preface = clawt_session_fork_preamble(
		json_object_get_string_member_with_default(lineage, "name",
							   NULL),
		json_object_get_string_member_with_default(lineage, "room",
							   room_id),
		copied, (gsize)MAX(replay_max_bytes(self), 0));

	if (preface == NULL)
		return NULL;

	if (self->session_prefaces == NULL)
		self->session_prefaces = g_hash_table_new_full(g_str_hash,
			g_str_equal, g_free, g_free);

	g_hash_table_replace(self->session_prefaces, g_strdup(room_id),
			     g_strdup(preface));

	return g_steal_pointer(&preface);
}

/* ── The turn record ─────────────────────────────────────────────── */

void
clawt_daemon_session_note_answer(ClawtDaemon      *self,
				 const gchar      *room_id,
				 ClawtMailboxItem *input,
				 ClawtMessage     *reply)
{
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->sessions == NULL || room_id == NULL || input == NULL ||
	    reply == NULL || !clawt_session_room_is(room_id))
		return;

	/* The turn this answer belongs to took a delivery into this room. */
	if (g_strcmp0(clawt_mailbox_item_get_room(input), room_id) != 0)
		return;

	clawt_session_store_record_turn(self->sessions, room_id,
		clawt_mailbox_item_get_id(input),
		clawt_mailbox_item_get_message_id(input),
		clawt_message_get_id(reply),
		clawt_message_get_timestamp(reply));
}

void
clawt_daemon_sessions_forks_teardown(ClawtDaemon *self)
{
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	g_clear_pointer(&self->session_forks, g_hash_table_unref);
	g_clear_pointer(&self->session_prefaces, g_hash_table_unref);
}
