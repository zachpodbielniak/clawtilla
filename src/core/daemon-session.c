/*
 * daemon-session.c - Several conversations with one agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A session is a room the daemon owns (session:<agent>:<sid>) and a row
 * in sessions.db.  Deliveries into that room carry an explicit
 * session_key, so an agent whose routing mode is `agent` still keeps
 * the conversation apart from its main dm room.  session.reset is one
 * chat.session_drop for that key.  It is not clawt_session_clear().
 */

#include "clawtilla.h"

#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "chat/clawt-session-store.h"
#include "clawt-store-writer.h"

#define SESSIONS_DATABASE_NAME "sessions.db"

/* Hourly is enough: a drop that missed its agent is retried then. */
#define SESSIONS_SWEEP_SECONDS 3600

/* A reset must not wait forever after the drop frame has gone out. */
#define SESSION_DROP_TIMEOUT_SECONDS 30

typedef struct {
	ClawtIpcPending *pending;
	gchar           *agent;
	gchar           *sid;
	gboolean         sweep;
	GSource         *timeout;
} DropWait;

typedef struct {
	ClawtDaemon *daemon;
	gchar       *envelope;
} DropTick;

static void
drop_tick_free(gpointer data)
{
	DropTick *tick = data;

	if (tick == NULL)
		return;

	g_free(tick->envelope);
	g_free(tick);
}

static void
drop_wait_free(gpointer data)
{
	DropWait *wait = data;

	/*
	 * Still holding a reply when the daemon stops: say so, rather
	 * than leaving the operator's client waiting on a socket that
	 * has gone.
	 */
	if (wait->pending != NULL) {
		clawt_ipc_pending_respond(wait->pending,
			clawt_ipc_error_new(
				clawt_ipc_pending_get_request(wait->pending),
				CLAWT_ERROR_CANCELLED,
				"the daemon stopped before the session drop "
				"was answered"));
		wait->pending = NULL;
	}

	if (wait->timeout != NULL) {
		g_source_destroy(wait->timeout);
		g_source_unref(wait->timeout);
		wait->timeout = NULL;
	}

	g_free(wait->agent);
	g_free(wait->sid);
	g_free(wait);
}

/*
 * End one wait.  @firing is TRUE when this is the timeout callback:
 * that source is already running, so it is unreffed and left for
 * G_SOURCE_REMOVE rather than destroyed out from under itself.
 */
static void
drop_wait_settle(ClawtDaemon *self,
		 const gchar *envelope,
		 const gchar *error_message,
		 gboolean     firing)
{
	DropWait *wait;
	GSource *timeout;
	ClawtIpcPending *pending;

	if (self->session_drops == NULL || envelope == NULL)
		return;

	wait = g_hash_table_lookup(self->session_drops, envelope);

	if (wait == NULL)
		return;

	timeout = wait->timeout;
	wait->timeout = NULL;
	pending = wait->pending;
	wait->pending = NULL;

	if (pending != NULL && error_message != NULL) {
		clawt_ipc_pending_respond(pending,
			clawt_ipc_error_new(
				clawt_ipc_pending_get_request(pending),
				CLAWT_ERROR_FAILED, error_message));
	}

	g_hash_table_remove(self->session_drops, envelope);

	if (timeout == NULL)
		return;

	if (!firing)
		g_source_destroy(timeout);

	g_source_unref(timeout);
}

static gboolean
on_drop_timeout(gpointer data)
{
	DropTick *tick = data;

	drop_wait_settle(tick->daemon, tick->envelope,
			 "the session drop was not answered", TRUE);

	return G_SOURCE_REMOVE;
}

static gchar *
session_title(const gchar *body)
{
	const gchar *start;
	const gchar *newline;
	gchar *line;
	glong chars;

	if (body == NULL)
		return NULL;

	start = body;

	while (*start == ' ' || *start == '\t')
		start++;

	newline = strchr(start, '\n');

	if (newline != NULL)
		line = g_strndup(start, (gsize)(newline - start));
	else
		line = g_strdup(start);

	g_strstrip(line);
	chars = g_utf8_strlen(line, -1);

	if (chars > CLAWT_SESSION_TITLE_MAX) {
		gchar *cut = g_utf8_substring(line, 0, CLAWT_SESSION_TITLE_MAX);

		g_free(line);
		line = cut;
		g_strstrip(line);
	}

	if (line[0] == '\0') {
		g_free(line);
		return NULL;
	}

	return line;
}

static void
watch_session_room(ClawtDaemon *self, ClawtRoom *room);

void
clawt_daemon_session_watch(ClawtDaemon *self, ClawtRoom *room)
{
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	watch_session_room(self, room);
}

/*
 * A message in a session's room: the row's last-used time, and the first
 * thing the operator says naming a session still called the default.
 * Both are SQLite, and this ran on the daemon's context for every message
 * of every session (VENTURE #416).  The title is worked out here; the
 * touch, the read and the rename run on the store writer, in order; only
 * a rename comes back, to name the room and say so.
 */
typedef struct {
	GWeakRef           daemon;
	GMainContext      *context;   /* owned */
	ClawtSessionStore *sessions;  /* owned */
	gchar             *room_id;
	gchar             *agent;
	gchar             *sid;
	gint64             timestamp;
	gchar             *title;     /* nullable: nothing to name it with */
	gboolean           renamed;
} SessionTouch;

static void
session_touch_free(gpointer data)
{
	SessionTouch *touch = data;

	g_weak_ref_clear(&touch->daemon);
	g_clear_pointer(&touch->context, g_main_context_unref);
	g_clear_object(&touch->sessions);
	g_free(touch->room_id);
	g_free(touch->agent);
	g_free(touch->sid);
	g_free(touch->title);
	g_free(touch);
}

/* Back on the daemon's context, after a rename. */
static gboolean
session_touch_landed(gpointer data)
{
	SessionTouch *touch = data;
	g_autoptr(ClawtDaemon) self = g_weak_ref_get(&touch->daemon);
	ClawtRoom *room;

	if (self == NULL || self->rooms == NULL)
		return G_SOURCE_REMOVE;

	room = clawt_room_manager_get(self->rooms, touch->room_id);
	if (room != NULL)
		clawt_room_set_name(room, touch->title);
	if (self->bus != NULL)
		clawt_event_bus_emit(self->bus, "session.changed", touch->room_id);

	return G_SOURCE_REMOVE;
}

static void
session_touch_run(gpointer data)
{
	SessionTouch *touch = data;
	g_autoptr(ClawtSessionRow) row = NULL;

	clawt_session_store_touch(touch->sessions, touch->agent, touch->sid,
				  touch->timestamp);

	if (touch->title != NULL) {
		row = clawt_session_store_get(touch->sessions, touch->agent,
					      touch->sid);
		touch->renamed = row != NULL &&
			g_strcmp0(row->name, CLAWT_SESSION_DEFAULT_NAME) == 0 &&
			clawt_session_store_rename(touch->sessions, touch->agent,
						   touch->sid, touch->title, NULL);
	}

	if (touch->renamed) {
		clawt_store_writer_return(touch->context, session_touch_landed,
					  touch, session_touch_free);
		return;
	}

	session_touch_free(touch);
}

static void
on_session_message(ClawtRoom    *room,
		   ClawtMessage *message,
		   ClawtDaemon  *self)
{
	g_autofree gchar *agent = NULL;
	g_autofree gchar *sid = NULL;
	SessionTouch *touch;

	if (self->sessions == NULL)
		return;

	if (!clawt_session_parse(clawt_room_get_id(room), &agent, &sid))
		return;

	touch = g_new0(SessionTouch, 1);
	g_weak_ref_init(&touch->daemon, self);
	touch->context = g_main_context_ref(self->main_context != NULL
		? self->main_context : g_main_context_default());
	touch->sessions = g_object_ref(self->sessions);
	touch->room_id = g_strdup(clawt_room_get_id(room));
	touch->agent = g_steal_pointer(&agent);
	touch->sid = g_steal_pointer(&sid);
	touch->timestamp = clawt_message_get_timestamp(message);

	/* Only the operator's words name a session. */
	if (g_strcmp0(clawt_message_get_sender_id(message),
		      CLAWT_SESSION_OPERATOR) == 0)
		touch->title = session_title(clawt_message_get_body(message));

	/* freed by the job, or by the landing a rename hands it to */
	clawt_store_writer_push(session_touch_run, touch, NULL);
}

static void
watch_session_room(ClawtDaemon *self, ClawtRoom *room)
{
	if (room == NULL)
		return;

	if (g_signal_handler_find(room, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
				  G_CALLBACK(on_session_message), NULL) != 0)
		return;

	g_signal_connect(room, "message-added",
			 G_CALLBACK(on_session_message), self);
}

static gint64
sessions_now(ClawtDaemon *self)
{
	if (self->sessions_clock > 0)
		return self->sessions_clock;

	return g_get_real_time() / G_USEC_PER_SEC;
}

static gint64
archive_drop_days(ClawtDaemon *self)
{
	if (self->config == NULL)
		return 7;

	return clawt_config_get_int(self->config, "sessions.archive_drop_days");
}

static gint64
max_open_for(ClawtDaemon *self, const gchar *agent)
{
	ClawtAgentConfig *config;

	if (self->config == NULL)
		return 8;

	config = clawt_config_get_agent(self->config, agent);

	if (config == NULL)
		return 8;

	return clawt_agent_config_get_int(config, "sessions.max_open");
}

static gboolean
send_drop(ClawtDaemon *self,
	  const gchar *agent,
	  const gchar *sid,
	  const gchar *key,
	  ClawtIpcPending *pending,
	  gboolean sweep,
	  GError **error)
{
	ClawtLink *link;
	g_autofree gchar *envelope = NULL;
	DropWait *wait;

	link = clawt_link_server_get_link(self->link_server, agent);

	if (link == NULL || !clawt_link_get_can_session_drop(link)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
				    "the agent's libreclaw is too old");
		return FALSE;
	}

	envelope = clawt_generate_id("drop");

	if (!clawt_link_session_drop(link, key, envelope, error))
		return FALSE;

	wait = g_new0(DropWait, 1);
	wait->pending = pending;
	wait->agent = g_strdup(agent);
	wait->sid = g_strdup(sid);
	wait->sweep = sweep;

	if (self->session_drops == NULL)
		self->session_drops = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, drop_wait_free);

	g_hash_table_insert(self->session_drops, g_strdup(envelope), wait);

	{
		DropTick *tick = g_new0(DropTick, 1);

		tick->daemon = self;
		tick->envelope = g_strdup(envelope);
		wait->timeout = clawt_timeout_add_seconds_full(
			SESSION_DROP_TIMEOUT_SECONDS, on_drop_timeout, tick,
			drop_tick_free);
	}

	return TRUE;
}

static gboolean
drop_outstanding(ClawtDaemon *self, const gchar *agent, const gchar *sid)
{
	GHashTableIter iter;
	gpointer value;

	if (self->session_drops == NULL)
		return FALSE;

	g_hash_table_iter_init(&iter, self->session_drops);

	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		DropWait *wait = value;

		if (g_strcmp0(wait->agent, agent) == 0 &&
		    g_strcmp0(wait->sid, sid) == 0)
			return TRUE;
	}

	return FALSE;
}

static gboolean
agent_configured(ClawtDaemon *self, const gchar *agent)
{
	if (self->config == NULL || agent == NULL)
		return FALSE;

	return clawt_config_get_agent(self->config, agent) != NULL;
}

/*
 * A deleted row that will never be dropped.  dropped_at stays 0: that
 * column is the archive sweep's record, and a deleted row is removed
 * instead of being marked.
 */
static void
remove_deleted_without_drop(ClawtDaemon    *self,
			    ClawtSessionRow *row,
			    const gchar     *why)
{
	g_message("sessions: removed deleted row %s/%s without a drop: %s",
		  row->agent, row->sid, why);
	clawt_session_store_remove(self->sessions, row->agent, row->sid);
}

static void
sessions_sweep(ClawtDaemon *self, const gchar *only_agent, gint64 now)
{
	g_autoptr(GPtrArray) due = NULL;
	guint i;
	gint64 days;

	if (self->sessions == NULL)
		return;

	if (now <= 0)
		now = sessions_now(self);

	days = archive_drop_days(self);
	due = clawt_session_store_due(self->sessions, days, now);

	for (i = 0; i < due->len; i++) {
		ClawtSessionRow *row = g_ptr_array_index(due, i);
		g_autofree gchar *key = clawt_session_key_for_room(row->room);
		g_autoptr(GError) error = NULL;
		ClawtLink *link;

		if (only_agent != NULL &&
		    g_strcmp0(row->agent, only_agent) != 0)
			continue;

		/*
		 * Nothing will ever answer a drop for this row.  Leaving
		 * it would ask again on every hello and every hour.
		 */
		if (row->deleted &&
		    (key == NULL || !agent_configured(self, row->agent))) {
			remove_deleted_without_drop(
				self, row,
				key == NULL
					? "the room has no session key"
					: "the agent is not in the config");
			continue;
		}

		if (key == NULL)
			continue;

		/*
		 * A hello and the hourly sweep both ask.  A drop that
		 * is already in flight is left alone, or the agent
		 * would be asked twice for one session.
		 */
		if (drop_outstanding(self, row->agent, row->sid))
			continue;

		link = self->link_server != NULL
			? clawt_link_server_get_link(self->link_server,
						     row->agent)
			: NULL;

		/*
		 * The link is up and its libreclaw cannot drop.  That
		 * answer will not change on the next sweep.  A link that
		 * is down is the other case: the row stays, and hello
		 * asks when the agent is back.
		 */
		if (row->deleted && link != NULL &&
		    !clawt_link_get_can_session_drop(link)) {
			remove_deleted_without_drop(
				self, row,
				"the agent's libreclaw has no session_drop");
			continue;
		}

		if (row->deleted && link == NULL)
			continue;

		/*
		 * A failure here leaves an archived row's dropped_at at
		 * 0, so the next sweep asks again.  A deleted row is
		 * asked again only while the link is down, or after the
		 * agent answers busy.
		 */
		send_drop(self, row->agent, row->sid, key, NULL, TRUE, &error);
	}
}

void
clawt_daemon_sessions_sweep(ClawtDaemon *self, gint64 now)
{
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	sessions_sweep(self, NULL, now);
}

void
clawt_daemon_sessions_link_up(ClawtDaemon *self, const gchar *agent_id)
{
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (agent_id == NULL || agent_id[0] == '\0')
		return;

	/*
	 * Start sweeps before any link exists, so every drop fails.
	 * The hello is the first moment this agent can be asked.
	 */
	sessions_sweep(self, agent_id, 0);
}

void
clawt_daemon_sessions_link_closed(ClawtDaemon *self, const gchar *agent_id)
{
	g_autoptr(GPtrArray) ids = NULL;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->session_drops == NULL || agent_id == NULL)
		return;

	ids = g_ptr_array_new_with_free_func(g_free);
	g_hash_table_iter_init(&iter, self->session_drops);

	while (g_hash_table_iter_next(&iter, &key, &value)) {
		DropWait *wait = value;

		if (g_strcmp0(wait->agent, agent_id) == 0)
			g_ptr_array_add(ids, g_strdup(key));
	}

	for (i = 0; i < ids->len; i++)
		drop_wait_settle(
			self, g_ptr_array_index(ids, i),
			"the agent's link closed before the session drop "
			"was answered",
			FALSE);
}

void
clawt_daemon_on_session_dropped(ClawtLinkServer *server,
				const gchar    *agent_id,
				const gchar    *envelope_id,
				const gchar    *session_key,
				gboolean        dropped,
				const gchar    *reason,
				const gchar    *error_text,
				ClawtDaemon    *self)
{
	DropWait *wait;
	g_autofree gchar *message = NULL;
	ClawtIpcPending *pending;

	(void)server;
	(void)session_key;

	if (self->session_drops == NULL || envelope_id == NULL)
		return;

	wait = g_hash_table_lookup(self->session_drops, envelope_id);

	if (wait == NULL)
		return;

	/*
	 * The envelope id is not the agent.  Another link answering
	 * with the same id must not finish this wait or mark this row.
	 */
	if (g_strcmp0(agent_id, wait->agent) != 0)
		return;

	message = clawt_session_drop_message(reason, dropped, error_text);

	/*
	 * The conversation is gone, so the turns recorded for it name
	 * nothing a native fork could resume (VENTURE #152).  A row the
	 * sweep removes below forgets its turns with it.
	 */
	if (message == NULL && self->sessions != NULL) {
		g_autofree gchar *dropped_room = clawt_session_room_id(
			wait->agent, wait->sid);

		clawt_session_store_forget_turns(self->sessions, dropped_room);

		/* And its own directory, on a worker (VENTURE #213). */
		clawt_daemon_session_dir_release(self, wait->agent,
		                                 dropped_room);
	}

	if (wait->sweep) {
		g_autoptr(ClawtSessionRow) row = NULL;

		row = clawt_session_store_get(self->sessions, wait->agent,
					      wait->sid);

		/*
		 * A deleted row is removed when the drop landed, and
		 * when the answer is a refusal that will not change
		 * (invalid, unsupported, absent, failed).  busy leaves
		 * it: the session is mid-turn, and the next sweep asks
		 * again.  An archived row only records a drop that
		 * happened, or a session that was already absent.
		 */
		if (row != NULL && row->deleted) {
			if (dropped)
				clawt_session_store_remove(self->sessions,
							   wait->agent,
							   wait->sid);
			else if (g_strcmp0(reason, "busy") != 0)
				remove_deleted_without_drop(
					self, row,
					reason != NULL
						? reason
						: "the agent gave no reason");
		} else if (message == NULL) {
			clawt_session_store_mark_dropped(self->sessions,
							 wait->agent, wait->sid,
							 sessions_now(self));
		}
	}

	pending = wait->pending;
	wait->pending = NULL;

	if (pending != NULL) {
		if (message != NULL) {
			clawt_ipc_pending_respond(pending,
				clawt_ipc_error_new(
					clawt_ipc_pending_get_request(pending),
					CLAWT_ERROR_FAILED, message));
		} else {
			g_autoptr(JsonBuilder) builder = json_builder_new();
			g_autofree gchar *room = clawt_session_room_id(
				wait->agent, wait->sid);

			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "agent");
			json_builder_add_string_value(builder, wait->agent);
			json_builder_set_member_name(builder, "sid");
			json_builder_add_string_value(builder, wait->sid);
			json_builder_set_member_name(builder, "room");
			json_builder_add_string_value(builder, room);
			json_builder_set_member_name(builder, "dropped");
			json_builder_add_boolean_value(builder, dropped);
			json_builder_end_object(builder);
			clawt_ipc_pending_respond(pending,
				clawt_ipc_response_new(
					clawt_ipc_pending_get_request(pending),
					json_builder_get_root(builder)));
		}
	}

	g_hash_table_remove(self->session_drops, envelope_id);
}

static gboolean on_sessions_hourly(gpointer data);

void
clawt_daemon_sessions_setup(ClawtDaemon *self)
{
	g_autofree gchar *path = NULL;
	g_autoptr(GError) error = NULL;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->state_dir == NULL || self->sessions != NULL)
		return;

	path = g_build_filename(self->state_dir, SESSIONS_DATABASE_NAME, NULL);
	self->sessions = clawt_session_store_new(path, &error);

	if (self->sessions == NULL) {
		g_warning("sessions: could not open %s: %s", path,
			  error != NULL ? error->message : "unknown");
		return;
	}

	if (self->session_drops == NULL)
		self->session_drops = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, drop_wait_free);

	/*
	 * On this thread's default context, which during start is the
	 * daemon's.  A drop that missed an offline agent is asked again
	 * from here, and when that agent next says hello.
	 */
	if (self->sessions_sweep == NULL)
		self->sessions_sweep = clawt_timeout_add_seconds(
			SESSIONS_SWEEP_SECONDS, on_sessions_hourly, self);
}

static gboolean
on_sessions_hourly(gpointer data)
{
	clawt_daemon_sessions_sweep(data, 0);

	return G_SOURCE_CONTINUE;
}

typedef struct {
	gchar     *agent;
	gchar     *sid;
	gchar     *name;
	ClawtRoom *room;
} Adopt;

static void
adopt_free(gpointer data)
{
	Adopt *one = data;

	if (one == NULL)
		return;

	g_free(one->agent);
	g_free(one->sid);
	g_free(one->name);
	g_free(one);
}

/* clawt_generate_id stamps time into the id, so a newer sid sorts later. */
static gint
adopt_newest_first(gconstpointer a, gconstpointer b)
{
	const Adopt *left;
	const Adopt *right;

	left = *(const Adopt **)a;
	right = *(const Adopt **)b;

	return g_strcmp0(right->sid, left->sid);
}

void
clawt_daemon_sessions_restore(ClawtDaemon *self)
{
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GPtrArray) rooms = NULL;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->sessions == NULL || self->rooms == NULL)
		return;

	rows = clawt_session_store_list_all(self->sessions);

	for (i = 0; i < rows->len; i++) {
		ClawtSessionRow *row = g_ptr_array_index(rows, i);
		ClawtRoom *room = clawt_room_manager_get_session(
			self->rooms, row->agent, row->sid, row->name);

		if (room != NULL && row->name != NULL && row->name[0] != '\0')
			clawt_room_set_name(room, row->name);

		watch_session_room(self, room);
	}

	rooms = clawt_room_manager_list(self->rooms);

	{
		g_autoptr(GPtrArray) adopt = g_ptr_array_new_with_free_func(
			adopt_free);

		for (i = 0; i < rooms->len; i++) {
			ClawtRoom *room = g_ptr_array_index(rooms, i);
			g_autofree gchar *agent = NULL;
			g_autofree gchar *sid = NULL;
			g_autoptr(ClawtSessionRow) row = NULL;
			Adopt *one;
			const gchar *name;

			if (!clawt_session_parse(clawt_room_get_id(room),
						 &agent, &sid))
				continue;

			row = clawt_session_store_get(self->sessions, agent,
						     sid);

			if (row != NULL) {
				watch_session_room(self, room);
				continue;
			}

			/*
			 * A transcript for an agent this config does not
			 * have is not a session.  Adopting it would make
			 * a row nothing can open.
			 */
			if (self->config == NULL ||
			    clawt_config_get_agent(self->config, agent) == NULL)
				continue;

			name = clawt_room_get_name(room);
			one = g_new0(Adopt, 1);
			one->agent = g_steal_pointer(&agent);
			one->sid = g_steal_pointer(&sid);
			one->name = g_strdup(name);
			one->room = room;
			g_ptr_array_add(adopt, one);
		}

		/*
		 * Ids sort by creation time.  Newest sid first, so the
		 * cap keeps the newest sessions open and the rest come
		 * back archived.
		 */
		g_ptr_array_sort(adopt, adopt_newest_first);

		for (i = 0; i < adopt->len; i++) {
			Adopt *one = g_ptr_array_index(adopt, i);
			g_autoptr(ClawtSessionRow) row = NULL;
			guint open;
			gint64 cap;

			open = clawt_session_store_count_open(self->sessions,
							      one->agent);
			cap = max_open_for(self, one->agent);
			row = clawt_session_store_add(self->sessions,
						      one->agent, one->sid,
						      one->name, 0, 0, FALSE,
						      NULL);

			if (row == NULL)
				continue;

			if (cap <= 0 || (gint64)open >= cap)
				clawt_session_store_archive(self->sessions,
							    one->agent, one->sid,
							    sessions_now(self),
							    NULL);

			watch_session_room(self, one->room);
		}
	}

	clawt_daemon_sessions_sweep(self, 0);
}

void
clawt_daemon_sessions_teardown(ClawtDaemon *self)
{
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	/* Forks first: a waiting one answers its caller as it goes. */
	clawt_daemon_sessions_forks_teardown(self);

	if (self->sessions_sweep != NULL) {
		g_source_destroy(self->sessions_sweep);
		g_clear_pointer(&self->sessions_sweep, g_source_unref);
	}

	g_clear_pointer(&self->session_drops, g_hash_table_unref);
	g_clear_object(&self->sessions);
}

static JsonNode *
require_agent(ClawtDaemon *self,
	      JsonNode    *request,
	      const gchar *agent)
{
	if (agent == NULL || agent[0] == '\0')
		return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
					   "which agent?");

	if (self->config == NULL ||
	    clawt_config_get_agent(self->config, agent) == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
					   "no such agent");

	if (self->sessions == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
					   "sessions are not available");

	return NULL;
}

static guint
session_unread(ClawtDaemon *self, const gchar *room_id)
{
	ClawtRoom *room;

	if (self->rooms == NULL)
		return 0;

	room = clawt_room_manager_get(self->rooms, room_id);

	if (room == NULL)
		return 0;

	return clawt_daemon_room_unread(self, room);
}

static void
refresh_last_ts(ClawtDaemon *self, ClawtSessionRow *row)
{
	ClawtRoom *room;
	g_autoptr(GPtrArray) history = NULL;
	ClawtMessage *message;
	gint64 ts;

	if (self->rooms == NULL)
		return;

	room = clawt_room_manager_get(self->rooms, row->room);

	if (room == NULL)
		return;

	history = clawt_room_get_history(room, 1);

	if (history == NULL || history->len == 0)
		return;

	message = g_ptr_array_index(history, history->len - 1);
	ts = clawt_message_get_timestamp(message);

	if (ts > row->last_ts) {
		clawt_session_store_touch(self->sessions, row->agent, row->sid,
					  ts);
		row->last_ts = ts;
	}
}

static JsonNode *
session_list(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
	const gchar *agent = clawt_ipc_payload_string(payload, "agent");
	gboolean archived = clawt_ipc_payload_boolean(payload, "archived",
						      FALSE);
	JsonNode *bad;
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	guint i;

	bad = require_agent(self, request, agent);

	if (bad != NULL)
		return bad;

	rows = clawt_session_store_list(self->sessions, agent, archived);
	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "sessions");
	json_builder_begin_array(builder);

	for (i = 0; i < rows->len; i++) {
		ClawtSessionRow *row = g_ptr_array_index(rows, i);

		refresh_last_ts(self, row);
		clawt_session_add_object(builder, row,
					 session_unread(self, row->room));
	}

	json_builder_end_array(builder);
	json_builder_end_object(builder);

	return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

static JsonNode *
session_new(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
	const gchar *agent = clawt_ipc_payload_string(payload, "agent");
	const gchar *name = clawt_ipc_payload_string(payload, "name");
	JsonNode *bad;
	g_autofree gchar *sid = NULL;
	g_autoptr(ClawtSessionRow) row = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonBuilder) builder = NULL;
	ClawtRoom *room;

	bad = require_agent(self, request, agent);

	if (bad != NULL)
		return bad;

	/*
	 * An up link that cannot keep a session key would deliver this
	 * room into the agent's main conversation.  No link yet is
	 * allowed: the key goes on the frames once the link can take it.
	 */
	{
		ClawtLink *link = self->link_server != NULL
			? clawt_link_server_get_link(self->link_server, agent)
			: NULL;

		if (link != NULL && !clawt_link_get_can_session_key(link))
			return clawt_ipc_error_new(
				request, CLAWT_ERROR_NOT_SUPPORTED,
				"this agent's libreclaw needs 0.30.18 or later "
				"for a separate session");
	}

	sid = clawt_generate_id(NULL);
	row = clawt_session_store_add(self->sessions, agent, sid, name, 0,
				      max_open_for(self, agent), TRUE, &error);

	if (row == NULL)
		return clawt_ipc_error_new(request, error->code, error->message);

	room = clawt_room_manager_get_session(self->rooms, agent, sid,
					      row->name);
	watch_session_room(self, room);
	clawt_event_bus_emit(self->bus, "session.created", row->room);

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "sid");
	json_builder_add_string_value(builder, row->sid);
	json_builder_set_member_name(builder, "room");
	json_builder_add_string_value(builder, row->room);
	json_builder_set_member_name(builder, "name");
	json_builder_add_string_value(builder, row->name);
	json_builder_set_member_name(builder, "agent");
	json_builder_add_string_value(builder, row->agent);
	json_builder_end_object(builder);

	return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

static JsonNode *
load_named(ClawtDaemon *self,
	   JsonNode    *request,
	   JsonObject  *payload,
	   ClawtSessionRow **out)
{
	const gchar *agent = clawt_ipc_payload_string(payload, "agent");
	const gchar *sid = clawt_ipc_payload_string(payload, "sid");
	JsonNode *bad;

	*out = NULL;
	bad = require_agent(self, request, agent);

	if (bad != NULL)
		return bad;

	if (sid == NULL || sid[0] == '\0')
		return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
					   "which session?");

	*out = clawt_session_store_get(self->sessions, agent, sid);

	if (*out == NULL || (*out)->deleted) {
		g_clear_pointer(out, clawt_session_row_free);
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
					   "no such session");
	}

	return NULL;
}

static JsonNode *
session_rename(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
	g_autoptr(ClawtSessionRow) row = NULL;
	JsonNode *bad;
	const gchar *name = clawt_ipc_payload_string(payload, "name");
	g_autoptr(GError) error = NULL;
	ClawtRoom *room;

	bad = load_named(self, request, payload, &row);

	if (bad != NULL)
		return bad;

	if (!clawt_session_store_rename(self->sessions, row->agent, row->sid,
					name, &error))
		return clawt_ipc_error_new(request,
					   error != NULL ? error->code
							 : CLAWT_ERROR_FAILED,
					   error != NULL ? error->message
							 : "could not rename");

	room = clawt_room_manager_get(self->rooms, row->room);

	if (room != NULL)
		clawt_room_set_name(room, name);

	clawt_event_bus_emit(self->bus, "session.changed", row->room);

	return clawt_ipc_response_new(request, NULL);
}

static JsonNode *
session_archive(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
	g_autoptr(ClawtSessionRow) row = NULL;
	JsonNode *bad;
	g_autoptr(GError) error = NULL;

	bad = load_named(self, request, payload, &row);

	if (bad != NULL)
		return bad;

	if (!clawt_session_store_archive(self->sessions, row->agent, row->sid,
					 sessions_now(self), &error))
		return clawt_ipc_error_new(request,
					   error != NULL ? error->code
							 : CLAWT_ERROR_FAILED,
					   error != NULL ? error->message
							 : "could not archive");

	clawt_event_bus_emit(self->bus, "session.changed", row->room);
	clawt_daemon_sessions_sweep(self, 0);

	return clawt_ipc_response_new(request, NULL);
}

static JsonNode *
session_delete(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
	g_autoptr(ClawtSessionRow) row = NULL;
	JsonNode *bad;
	gboolean confirm;
	g_autofree gchar *key = NULL;
	g_autofree gchar *refusal = NULL;
	g_autoptr(GError) error = NULL;

	bad = load_named(self, request, payload, &row);

	if (bad != NULL)
		return bad;

	confirm = clawt_ipc_payload_boolean(payload, "confirm", FALSE);

	if (!confirm) {
		refusal = g_strdup_printf(
			"Delete \"%s\"? The transcript and the libreclaw "
			"conversation cannot come back. Send again with "
			"confirm.",
			row->name);
		return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
					   refusal);
	}

	key = clawt_session_key_for_room(row->room);
	clawt_room_manager_forget(self->rooms, row->room);
	/* and out of what recall searches, or it is deleted in name only */
	if (self->transcripts != NULL)
		clawt_transcript_index_forget_room_queued(self->transcripts,
							  row->room);
	clawt_event_bus_emit(self->bus, "session.deleted", row->room);

	/*
	 * The row stays until the drop lands, or until it is clear
	 * nothing will drop it.  Removing it first left the libreclaw
	 * session behind whenever the agent was offline, and the
	 * confirmation had already said it was gone.  A row whose drop
	 * already happened has nothing left to ask.  A deleted row is
	 * not given a dropped_at.
	 */
	if (row->dropped_at > 0) {
		clawt_session_store_remove(self->sessions, row->agent,
					   row->sid);
	} else {
		clawt_session_store_mark_deleted(self->sessions, row->agent,
						 row->sid);

		if (key != NULL)
			send_drop(self, row->agent, row->sid, key, NULL, TRUE,
				  &error);
	}

	return clawt_ipc_response_new(request, NULL);
}

static JsonNode *
session_reset(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
	g_autoptr(ClawtSessionRow) row = NULL;
	JsonNode *bad;
	g_autofree gchar *key = NULL;
	g_autoptr(GError) error = NULL;
	ClawtIpcPending *pending;
	ClawtLink *link;

	bad = load_named(self, request, payload, &row);

	if (bad != NULL)
		return bad;

	key = clawt_session_key_for_room(row->room);
	link = self->link_server != NULL
		? clawt_link_server_get_link(self->link_server, row->agent)
		: NULL;

	if (link == NULL || !clawt_link_get_can_session_drop(link))
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
					   "the agent's libreclaw is too old");

	/*
	 * The drop frame is sent only when the reply can wait for
	 * chat.session_dropped.  An in-process caller has no connection
	 * to answer later, and a drop that cannot be reported would
	 * clear the session anyway.
	 */
	if (!clawt_ipc_server_can_defer(self->ipc_server))
		return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
					   "this request cannot be answered "
					   "later");

	pending = clawt_ipc_server_defer(self->ipc_server, request);

	if (pending == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
					   "this request cannot be answered "
					   "later");

	if (!send_drop(self, row->agent, row->sid, key, pending, FALSE,
		       &error)) {
		clawt_ipc_pending_respond(pending,
			clawt_ipc_error_new(request, error->code,
					    error->message));
	}

	return NULL;
}

/* Answers a deferred session.fork once the fork has settled. */
static void
on_fork_answered(ClawtDaemon  *self,
		 JsonNode     *answer,
		 const GError *error,
		 gpointer      user_data)
{
	ClawtIpcPending *pending = user_data;

	(void)self;

	if (answer != NULL)
		clawt_ipc_pending_respond(pending,
			clawt_ipc_response_new(
				clawt_ipc_pending_get_request(pending),
				json_node_copy(answer)));
	else
		clawt_ipc_pending_respond(pending,
			clawt_ipc_error_new(
				clawt_ipc_pending_get_request(pending),
				error != NULL ? error->code : CLAWT_ERROR_FAILED,
				error != NULL ? error->message
					      : "the fork failed"));
}

/* Keeps a fork's answer for a caller that cannot be answered later. */
static void
on_fork_answered_now(ClawtDaemon  *self,
		     JsonNode     *answer,
		     const GError *error,
		     gpointer      user_data)
{
	JsonNode **out = user_data;

	(void)self;
	(void)error;

	if (answer != NULL)
		*out = json_node_copy(answer);
}

static JsonNode *
session_fork(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
	const gchar *room = clawt_ipc_payload_string(payload, "room");
	const gchar *message_id = clawt_ipc_payload_string(payload,
							   "message_id");
	const gchar *name = clawt_ipc_payload_string(payload, "name");
	g_autoptr(GError) error = NULL;
	ClawtIpcPending *pending;

	/*
	 * A native fork waits for the agent's answer, which only a
	 * connection can do.  An in-process caller gets a replay, which
	 * settles before this returns.
	 */
	if (!clawt_ipc_server_can_defer(self->ipc_server)) {
		JsonNode *answer = NULL;

		if (!clawt_daemon_session_fork(self, room, message_id, name,
					       FALSE, on_fork_answered_now,
					       &answer, &error))
			return clawt_ipc_error_new(request, error->code,
						   error->message);

		if (answer == NULL)
			return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
						   "the fork did not settle");

		{
			JsonNode *response = clawt_ipc_response_new(request,
								    answer);

			return response;
		}
	}

	pending = clawt_ipc_server_defer(self->ipc_server, request);

	if (pending == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
					   "this request cannot be answered "
					   "later");

	if (!clawt_daemon_session_fork(self, room, message_id, name, TRUE,
				       on_fork_answered, pending, &error))
		clawt_ipc_pending_respond(pending,
			clawt_ipc_error_new(request, error->code,
					    error->message));

	return NULL;
}

JsonNode *
clawt_daemon_handle_session(ClawtDaemon *self,
			    const gchar *kind,
			    JsonNode    *request,
			    JsonObject  *payload,
			    gboolean    *handled)
{
	*handled = TRUE;

	if (g_strcmp0(kind, "session.list") == 0)
		return session_list(self, request, payload);

	if (g_strcmp0(kind, "session.new") == 0)
		return session_new(self, request, payload);

	if (g_strcmp0(kind, "session.rename") == 0)
		return session_rename(self, request, payload);

	if (g_strcmp0(kind, "session.archive") == 0)
		return session_archive(self, request, payload);

	if (g_strcmp0(kind, "session.delete") == 0)
		return session_delete(self, request, payload);

	if (g_strcmp0(kind, "session.reset") == 0)
		return session_reset(self, request, payload);

	if (g_strcmp0(kind, "session.fork") == 0)
		return session_fork(self, request, payload);

	*handled = FALSE;

	return NULL;
}
