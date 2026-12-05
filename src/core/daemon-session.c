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

#define SESSIONS_DATABASE_NAME "sessions.db"

typedef struct {
	ClawtIpcPending *pending;
	gchar           *agent;
	gchar           *sid;
	gboolean         sweep;
} DropWait;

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

	g_free(wait->agent);
	g_free(wait->sid);
	g_free(wait);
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

static void
on_session_message(ClawtRoom    *room,
		   ClawtMessage *message,
		   ClawtDaemon  *self)
{
	g_autofree gchar *agent = NULL;
	g_autofree gchar *sid = NULL;
	g_autoptr(ClawtSessionRow) row = NULL;
	const gchar *body;
	gchar *title;

	if (self->sessions == NULL)
		return;

	if (!clawt_session_parse(clawt_room_get_id(room), &agent, &sid))
		return;

	clawt_session_store_touch(self->sessions, agent, sid,
				  clawt_message_get_timestamp(message));

	row = clawt_session_store_get(self->sessions, agent, sid);

	if (row == NULL)
		return;

	if (g_strcmp0(row->name, CLAWT_SESSION_DEFAULT_NAME) != 0)
		return;

	if (g_strcmp0(clawt_message_get_sender_id(message),
		      CLAWT_SESSION_OPERATOR) != 0)
		return;

	body = clawt_message_get_body(message);
	title = session_title(body);

	if (title == NULL)
		return;

	if (!clawt_session_store_rename(self->sessions, agent, sid, title,
					NULL)) {
		g_free(title);
		return;
	}

	clawt_room_set_name(room, title);
	g_free(title);
	clawt_event_bus_emit(self->bus, "session.changed",
			     clawt_room_get_id(room));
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

	return TRUE;
}

void
clawt_daemon_sessions_sweep(ClawtDaemon *self, gint64 now)
{
	g_autoptr(GPtrArray) due = NULL;
	guint i;
	gint64 days;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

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

		if (key == NULL)
			continue;

		/*
		 * A failure here leaves dropped_at at 0, so the next
		 * sweep asks again.  An agent that is mid-turn answers
		 * busy and is asked after the turn, the same way.
		 */
		send_drop(self, row->agent, row->sid, key, NULL, TRUE, &error);
	}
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
	(void)agent_id;
	(void)session_key;

	if (self->session_drops == NULL || envelope_id == NULL)
		return;

	wait = g_hash_table_lookup(self->session_drops, envelope_id);

	if (wait == NULL)
		return;

	message = clawt_session_drop_message(reason, dropped, error_text);

	if (wait->sweep && message == NULL)
		clawt_session_store_mark_dropped(self->sessions, wait->agent,
						 wait->sid, sessions_now(self));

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

	for (i = 0; i < rooms->len; i++) {
		ClawtRoom *room = g_ptr_array_index(rooms, i);
		g_autofree gchar *agent = NULL;
		g_autofree gchar *sid = NULL;
		g_autoptr(ClawtSessionRow) row = NULL;
		const gchar *name;

		if (!clawt_session_parse(clawt_room_get_id(room), &agent, &sid))
			continue;

		row = clawt_session_store_get(self->sessions, agent, sid);

		if (row != NULL) {
			watch_session_room(self, room);
			continue;
		}

		name = clawt_room_get_name(room);
		row = clawt_session_store_add(self->sessions, agent, sid, name,
					      0, 0, FALSE, NULL);
		watch_session_room(self, room);
	}

	clawt_daemon_sessions_sweep(self, 0);
}

void
clawt_daemon_sessions_teardown(ClawtDaemon *self)
{
	g_return_if_fail(CLAWT_IS_DAEMON(self));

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

	if (*out == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
					   "no such session");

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
	clawt_session_store_remove(self->sessions, row->agent, row->sid);
	clawt_room_manager_forget(self->rooms, row->room);
	clawt_event_bus_emit(self->bus, "session.deleted", row->room);

	/*
	 * Best effort.  The row and the transcript are already gone; a
	 * libreclaw that cannot drop, or is mid-turn, does not bring
	 * them back.  The answer is not waited on.
	 */
	if (key != NULL)
		send_drop(self, row->agent, row->sid, key, NULL, TRUE, &error);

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

	*handled = FALSE;

	return NULL;
}
