/*
 * clawt-session-store.h - Named conversations with one agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A session is a room of its own (session:<agent>:<sid>) plus the
 * metadata the room does not carry: a name, when it was archived, and
 * whether its libreclaw conversation has been dropped.  It is not
 * configuration.  The rows live in <state_dir>/sessions.db, and the
 * transcript lives beside the other rooms'.
 *
 * forked_from is a column and a member so a later story can fill it.
 * Nothing here writes it.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

#define CLAWT_TYPE_SESSION_STORE (clawt_session_store_get_type())

G_DECLARE_FINAL_TYPE(ClawtSessionStore, clawt_session_store, CLAWT,
		     SESSION_STORE, GObject)

/**
 * CLAWT_SESSION_DEFAULT_NAME:
 *
 * The name a session has until the operator renames it or the first
 * message of theirs titles it.
 */
#define CLAWT_SESSION_DEFAULT_NAME "New session"

/**
 * CLAWT_SESSION_TITLE_MAX:
 *
 * How much of that first message becomes the name.
 */
#define CLAWT_SESSION_TITLE_MAX 48

/**
 * CLAWT_SESSION_OPERATOR:
 *
 * The sender id the operator's messages use, and the sender
 * lc_session_key_parse reads off the end of a session key.  Every
 * delivery into a session room uses this, whoever wrote the message,
 * so the room is one libreclaw session.
 */
#define CLAWT_SESSION_OPERATOR "user"

/**
 * ClawtSessionRow:
 * @sid: the id, from clawt_generate_id()
 * @agent: the agent the session is with
 * @name: what the dropdown shows
 * @room: `session:<agent>:<sid>`
 * @created: seconds
 * @last_ts: seconds of the last message, or 0
 * @archived: hidden from the open list
 * @archived_at: when it was archived, or 0
 * @forked_from: always %NULL; the column is there for a later story
 * @dropped_at: when the libreclaw session was dropped after archive, or 0
 * @deleted: hidden from session.list until the drop lands, or the row
 *   is discarded because nothing will drop it
 *
 * One row of sessions.db.
 *
 * Since: 0.82.0
 */
typedef struct _ClawtSessionRow ClawtSessionRow;

struct _ClawtSessionRow {
	gchar   *sid;
	gchar   *agent;
	gchar   *name;
	gchar   *room;
	gint64   created;
	gint64   last_ts;
	gboolean archived;
	gint64   archived_at;
	gchar   *forked_from;
	gint64   dropped_at;
	gboolean deleted;
};

GType clawt_session_row_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_SESSION_ROW (clawt_session_row_get_type())

/**
 * clawt_session_row_copy:
 * @row: a row
 *
 * Returns: (transfer full): a copy of @row
 *
 * Since: 0.82.0
 */
ClawtSessionRow *clawt_session_row_copy(const ClawtSessionRow *row);

/**
 * clawt_session_row_free:
 * @row: (transfer full) (nullable): a row
 *
 * Since: 0.82.0
 */
void clawt_session_row_free(ClawtSessionRow *row);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtSessionRow, clawt_session_row_free)

/**
 * clawt_session_room_id:
 * @agent: an agent id
 * @sid: a session id
 *
 * Returns: (transfer full) (nullable): `session:<agent>:<sid>`, or
 *   %NULL when either part is empty or contains a colon
 *
 * Since: 0.82.0
 */
gchar *clawt_session_room_id(const gchar *agent, const gchar *sid);

/**
 * clawt_session_room_is:
 * @room_id: (nullable): a room id
 *
 * Returns: %TRUE when @room_id is `session:<agent>:<sid>` with both
 *   parts non-empty and free of colons
 *
 * Since: 0.82.0
 */
gboolean clawt_session_room_is(const gchar *room_id);

/**
 * clawt_session_parse:
 * @room_id: a room id
 * @agent: (out) (optional) (transfer full): the agent
 * @sid: (out) (optional) (transfer full): the session id
 *
 * Returns: %TRUE when clawt_session_room_is() would
 *
 * Since: 0.82.0
 */
gboolean clawt_session_parse(const gchar *room_id,
			     gchar      **agent,
			     gchar      **sid);

/**
 * clawt_session_key_for_room:
 * @room_id: (nullable): a room id
 *
 * The session_key libreclaw uses verbatim.  The channel is `clawtilla`,
 * the room is the whole id, and the sender is %CLAWT_SESSION_OPERATOR,
 * which is what lc_session_key_parse keeps: channel up to the first
 * colon, sender after the last, room everything between.
 *
 * A shorter key with no operator would parse the sid as the sender and
 * drop it from the room, so two sessions would be one.
 *
 * Returns: (transfer full) (nullable): `clawtilla:<room>:user`, or
 *   %NULL when @room_id is not a session room
 *
 * Since: 0.82.0
 */
gchar *clawt_session_key_for_room(const gchar *room_id);

/**
 * clawt_session_drop_message:
 * @reason: (nullable): `absent`, `busy`, `invalid`, `unsupported`,
 *   `failed`, or %NULL when the agent cannot be asked
 * @dropped: what chat.session_dropped said
 * @detail: (nullable): the error member, used when @reason is `failed`
 *
 * The sentence the operator sees.  A drop that happened, and a session
 * that was already absent, are not errors.
 *
 * Returns: (transfer full) (nullable): the sentence, or %NULL on success
 *
 * Since: 0.82.0
 */
gchar *clawt_session_drop_message(const gchar *reason,
				  gboolean     dropped,
				  const gchar *detail);

/**
 * clawt_session_add_object:
 * @builder: a builder positioned where an object may begin
 * @row: the session
 * @unread: how many messages the operator has not read
 *
 * Writes the object session.list returns for one session.  The member
 * names are the contract a client reads: agent, sid, name, room,
 * last_ts, unread, archived, forked_from.  forked_from is JSON null.
 *
 * Since: 0.82.0
 */
void clawt_session_add_object(JsonBuilder            *builder,
			      const ClawtSessionRow  *row,
			      guint                   unread);

/**
 * clawt_session_store_new:
 * @path: the database file, usually `<state_dir>/sessions.db`
 * @error: (out) (optional): return location for a #GError
 *
 * Opens the store, creating the file when there is none.
 *
 * Returns: (transfer full) (nullable): the store, or %NULL with @error
 *
 * Since: 0.82.0
 */
ClawtSessionStore *clawt_session_store_new(const gchar *path, GError **error);

/**
 * clawt_session_store_add: (skip)
 * @self: a #ClawtSessionStore
 * @agent: the agent
 * @sid: the session id
 * @name: (nullable): the name, or %NULL for %CLAWT_SESSION_DEFAULT_NAME
 * @created: seconds, or 0 for now
 * @max_open: agents.sessions.max_open for this agent
 * @enforce_cap: %FALSE when a restart is adopting a room that already
 *   exists; a new session the operator asked for passes %TRUE
 * @error: (out) (optional): return location for a #GError
 *
 * Inserts one open session.  A cap of 0 or less, with @enforce_cap,
 * refuses.  At the cap the error is %CLAWT_ERROR_LOOP_LIMIT and names
 * agents.sessions.max_open.
 *
 * Returns: (transfer full) (nullable): the row, or %NULL with @error
 *
 * Since: 0.82.0
 */
ClawtSessionRow *clawt_session_store_add(ClawtSessionStore *self,
					 const gchar       *agent,
					 const gchar       *sid,
					 const gchar       *name,
					 gint64             created,
					 gint64             max_open,
					 gboolean           enforce_cap,
					 GError           **error);

/**
 * clawt_session_store_get: (skip)
 * @self: a #ClawtSessionStore
 * @agent: the agent
 * @sid: the session id
 *
 * Gives back the row, including one session.delete has hidden.  A caller
 * that wants a session the operator can still open checks the row's
 * deleted field.
 *
 * Returns: (transfer full) (nullable): the row, or %NULL when there is
 *   no row for @agent and @sid
 *
 * Since: 0.82.0
 */
ClawtSessionRow *clawt_session_store_get(ClawtSessionStore *self,
					 const gchar       *agent,
					 const gchar       *sid);

/**
 * clawt_session_store_list:
 * @self: a #ClawtSessionStore
 * @agent: the agent
 * @include_archived: whether archived sessions are included
 *
 * Returns: (transfer full) (element-type ClawtSessionRow): the rows,
 *   newest activity first
 *
 * Since: 0.82.0
 */
GPtrArray *clawt_session_store_list(ClawtSessionStore *self,
				    const gchar       *agent,
				    gboolean           include_archived);

/**
 * clawt_session_store_list_all:
 * @self: a #ClawtSessionStore
 *
 * Every row that is still a session, for the restart that makes a
 * room for each one. A row marked deleted is a tombstone and is left
 * out, so the restart does not bring that room back.
 *
 * Returns: (transfer full) (element-type ClawtSessionRow): the rows
 *
 * Since: 0.82.0
 */
GPtrArray *clawt_session_store_list_all(ClawtSessionStore *self);

/**
 * clawt_session_store_count_open:
 * @self: a #ClawtSessionStore
 * @agent: the agent
 *
 * Returns: how many of @agent's sessions are open: not archived and
 *   not waiting on a delete drop
 *
 * Since: 0.82.0
 */
guint clawt_session_store_count_open(ClawtSessionStore *self,
				     const gchar       *agent);

/**
 * clawt_session_store_rename:
 * @self: a #ClawtSessionStore
 * @agent: the agent
 * @sid: the session id
 * @name: the new name
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE if a row was renamed
 *
 * Since: 0.82.0
 */
gboolean clawt_session_store_rename(ClawtSessionStore *self,
				    const gchar       *agent,
				    const gchar       *sid,
				    const gchar       *name,
				    GError           **error);

/**
 * clawt_session_store_archive:
 * @self: a #ClawtSessionStore
 * @agent: the agent
 * @sid: the session id
 * @now: seconds
 * @error: (out) (optional): return location for a #GError
 *
 * Hides the session.  Archiving one that is already archived leaves
 * archived_at where it was.
 *
 * Returns: %TRUE if the row is archived afterwards
 *
 * Since: 0.82.0
 */
gboolean clawt_session_store_archive(ClawtSessionStore *self,
				     const gchar       *agent,
				     const gchar       *sid,
				     gint64             now,
				     GError           **error);

/**
 * clawt_session_store_touch:
 * @self: a #ClawtSessionStore
 * @agent: the agent
 * @sid: the session id
 * @last_ts: seconds
 *
 * Moves last_ts forward.  An older stamp does not.
 *
 * Returns: %TRUE if the row exists
 *
 * Since: 0.82.0
 */
gboolean clawt_session_store_touch(ClawtSessionStore *self,
				   const gchar       *agent,
				   const gchar       *sid,
				   gint64             last_ts);

/**
 * clawt_session_store_mark_dropped:
 * @self: a #ClawtSessionStore
 * @agent: the agent
 * @sid: the session id
 * @when: seconds
 *
 * Records that the libreclaw session was dropped, so the archive sweep
 * does not ask again. A deleted row is removed by the caller instead
 * of being marked here.
 *
 * Returns: %TRUE if the row exists
 *
 * Since: 0.82.0
 */
gboolean clawt_session_store_mark_dropped(ClawtSessionStore *self,
					  const gchar       *agent,
					  const gchar       *sid,
					  gint64             when);

/**
 * clawt_session_store_mark_deleted:
 * @self: a #ClawtSessionStore
 * @agent: the agent
 * @sid: the session id
 *
 * Keeps the row, hidden from session.list, until the drop is settled.
 * Every session.delete of a row that has not already been dropped calls
 * this, whether or not the agent can be asked yet.
 *
 * Returns: %TRUE if the row exists
 *
 * Since: 0.82.0
 */
gboolean clawt_session_store_mark_deleted(ClawtSessionStore *self,
					  const gchar       *agent,
					  const gchar       *sid);

/**
 * clawt_session_store_remove:
 * @self: a #ClawtSessionStore
 * @agent: the agent
 * @sid: the session id
 *
 * Returns: %TRUE if a row was removed
 *
 * Since: 0.82.0
 */
gboolean clawt_session_store_remove(ClawtSessionStore *self,
				    const gchar       *agent,
				    const gchar       *sid);

/**
 * clawt_session_store_due:
 * @self: a #ClawtSessionStore
 * @days: sessions.archive_drop_days; 0 drops as soon as a session is
 *   archived
 * @now: seconds, so a test does not wait
 *
 * Sessions whose libreclaw conversation has not been dropped and that
 * are due for a drop: a deleted row is due immediately, and an archived
 * row is due once archived_at is at least @days old.
 *
 * Returns: (transfer full) (element-type ClawtSessionRow): those rows
 *
 * Since: 0.82.0
 */
GPtrArray *clawt_session_store_due(ClawtSessionStore *self,
				   gint64             days,
				   gint64             now);

G_END_DECLS
