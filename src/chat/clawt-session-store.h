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
 * forked_from says where a forked session came from (VENTURE #152): a
 * JSON object, or NULL for a session somebody started.  The store also
 * keeps one small table of its own beside the rows, session_turns: which
 * delivery each answered turn of a session room took and which message
 * answered it, so a fork can tell whether the message it starts from is
 * the conversation's latest answer -- the only point the CLI's own fork
 * reproduces (docs/sessions.org, "Forking").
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
 * @forked_from: (nullable): where a forked session came from, as JSON
 *   text (an object with room, message, ts, name, mode, replayed and
 *   replay_pending), or %NULL for a session nobody forked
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
 * clawt_session_store_rename_agent:
 * @self: a #ClawtSessionStore
 * @from: an agent's id now
 * @to: the id it is to have
 * @error: (out) (optional): return location for a #GError
 *
 * Moves every session row of @from's, tombstones included, to @to, with
 * its room id (clawt_session_room_id()) and the turns recorded under it,
 * in one transaction.
 *
 * Returns: %TRUE when the store was changed or had nothing of @from's
 *
 * Since: 0.92.0
 */
gboolean clawt_session_store_rename_agent(ClawtSessionStore *self,
					  const gchar       *from,
					  const gchar       *to,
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

/**
 * ClawtSessionTurn:
 * @room: the session room
 * @item_id: the mailbox delivery the turn took -- the message_id the
 *   link sent, which is what libreclaw keys its per-turn record on
 * @input_id: (nullable): the room message that delivery carried
 * @reply_id: the room message that answered it, the latest when a turn
 *   wrote more than one
 * @ts: seconds, when the answer was recorded
 *
 * One answered turn of a session room.
 *
 * Since: 0.82.0
 */
typedef struct {
	gchar  *room;
	gchar  *item_id;
	gchar  *input_id;
	gchar  *reply_id;
	gint64  ts;
} ClawtSessionTurn;

/**
 * clawt_session_turn_free:
 * @turn: (nullable): a #ClawtSessionTurn
 *
 * Since: 0.82.0
 */
void clawt_session_turn_free(ClawtSessionTurn *turn);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtSessionTurn, clawt_session_turn_free)

/**
 * clawt_session_store_set_forked_from:
 * @self: a #ClawtSessionStore
 * @agent: the agent
 * @sid: the session id
 * @forked_from: (nullable): the lineage as JSON text, or %NULL to clear it
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE if a row was changed
 *
 * Since: 0.82.0
 */
gboolean clawt_session_store_set_forked_from(ClawtSessionStore *self,
					     const gchar       *agent,
					     const gchar       *sid,
					     const gchar       *forked_from,
					     GError           **error);

/**
 * clawt_session_store_record_turn:
 * @self: a #ClawtSessionStore
 * @room: the session room the answer went into
 * @item_id: the delivery the turn took
 * @input_id: (nullable): the room message that delivery carried
 * @reply_id: the answer's room message
 * @ts: seconds, or 0 for now
 *
 * Records that a turn of @room answered.  A second answer from the same
 * turn (a progress note, then the reply) replaces the first, and the
 * row becomes the room's latest.
 *
 * Returns: %TRUE if it was written
 *
 * Since: 0.82.0
 */
gboolean clawt_session_store_record_turn(ClawtSessionStore *self,
					 const gchar       *room,
					 const gchar       *item_id,
					 const gchar       *input_id,
					 const gchar       *reply_id,
					 gint64             ts);

/**
 * clawt_session_store_latest_turn: (skip)
 * @self: a #ClawtSessionStore
 * @room: a session room
 *
 * The turn of @room that answered last.
 *
 * Returns: (transfer full) (nullable): the turn, or %NULL when none has
 *   been recorded
 *
 * Since: 0.82.0
 */
ClawtSessionTurn *clawt_session_store_latest_turn(ClawtSessionStore *self,
						  const gchar       *room);

/**
 * clawt_session_store_forget_turns:
 * @self: a #ClawtSessionStore
 * @room: a session room
 *
 * Deletes every turn recorded for @room: the session was deleted or
 * reset, and the conversation those turns named is gone.
 *
 * Returns: %TRUE if the statement ran
 *
 * Since: 0.82.0
 */
gboolean clawt_session_store_forget_turns(ClawtSessionStore *self,
					  const gchar       *room);

/**
 * CLAWT_SESSION_FORK_REPLAY_MIN:
 *
 * The smallest replay preamble clawt_session_fork_preamble() builds,
 * whatever sessions.fork_replay_max_bytes says: below this not even the
 * heading and one message fit.
 */
#define CLAWT_SESSION_FORK_REPLAY_MIN 1024

/**
 * clawt_session_fork_native_why:
 * @link_can_fork: the agent's hello listed session_fork
 * @source_is_session: the source room is a session room, so it has an
 *   explicit libreclaw key to fork from
 * @latest: (nullable): the source room's latest answered turn
 * @history: (element-type ClawtMessage): the source room's history,
 *   oldest first
 * @point: the index in @history of the message the fork starts after
 * @agent_id: the agent
 *
 * The rule that decides whether a fork may use the CLI's own fork
 * instead of replaying the transcript (VENTURE #152).  libreclaw
 * resumes the CLI session recorded after a turn; Claude Code keeps one
 * session id across turns, so that id is the conversation as it stands
 * *now*, not as it stood after an earlier turn.  clawtilla cannot read
 * the ids libreclaw recorded, so only the latest answer is safe: the
 * point must be the reply of the room's latest answered turn, and
 * nothing may have been said in the room after it but the agent's own
 * lines.
 *
 * Returns: (nullable): %NULL when the fork may be native, otherwise
 *   why it is a replay, as a static string
 *
 * Since: 0.82.0
 */
const gchar *clawt_session_fork_native_why(gboolean                link_can_fork,
					   gboolean                source_is_session,
					   const ClawtSessionTurn *latest,
					   GPtrArray              *history,
					   guint                   point,
					   const gchar            *agent_id);

/**
 * clawt_session_fork_preamble:
 * @source_name: (nullable): the name of the conversation forked from
 * @source_room: the room forked from
 * @messages: (element-type ClawtMessage): the copied history, oldest
 *   first
 * @max_bytes: sessions.fork_replay_max_bytes; raised to
 *   %CLAWT_SESSION_FORK_REPLAY_MIN when smaller
 *
 * The catch-up a replayed fork's first delivery carries.  Every body is
 * escaped with clawt_preamble_escape_all(), because it sits after a
 * "sender:" label the daemon wrote, and the whole history is fenced, so
 * a forged `[clawtilla]` line in it cannot speak as the daemon.  When
 * the history does not fit, the first message is kept, then the most
 * recent ones that fit, and the heading says how many were left out.
 *
 * Returns: (transfer full) (nullable): the preamble, never longer than
 *   the cap, or %NULL when @messages is empty
 *
 * Since: 0.82.0
 */
gchar *clawt_session_fork_preamble(const gchar *source_name,
				   const gchar *source_room,
				   GPtrArray   *messages,
				   gsize        max_bytes);

/**
 * clawt_session_lineage_label:
 * @session: a session.list element
 *
 * What a session dropdown says about where a forked session came from:
 * "forked from NAME at 14:02", with the date as well when the fork
 * point was not today.  One wording for every client.
 *
 * Returns: (transfer full) (nullable): the label, or %NULL for a
 *   session nobody forked
 *
 * Since: 0.82.0
 */
gchar *clawt_session_lineage_label(JsonObject *session);

G_END_DECLS
