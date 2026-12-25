/*
 * clawt-inbox-store.h - What arrived in agents' inboxes, and when to wake
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * `<state_dir>/inbox.db`.  One row per message clawtilla has seen in any
 * agent's inbox, with where it is in the wake pipeline, so a delayed
 * wake survives a daemon restart and a message found twice (a push and
 * the fallback poll) is only ever one arrival.  Message bodies are never
 * stored here: the mail service is the record, this is the schedule.
 */

#ifndef CLAWT_INBOX_STORE_H
#define CLAWT_INBOX_STORE_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

#include "clawt-enums.h"
#include "inbox/clawt-inbox.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_INBOX_STORE (clawt_inbox_store_get_type())

G_DECLARE_FINAL_TYPE(ClawtInboxStore, clawt_inbox_store, CLAWT, INBOX_STORE,
                     GObject)

/**
 * ClawtInboxDue:
 * @agent_id: the agent the inbox belongs to
 * @label: the inbox's label
 * @message_id: the service's id for the message
 * @attempts: how many times the server has already failed to say
 *   whether it is still unread
 *
 * One scheduled wake whose time has come.
 *
 * Since: 0.79.0
 */
typedef struct {
	gchar *agent_id;
	gchar *label;
	gchar *message_id;
	gint   attempts;
} ClawtInboxDue;

/**
 * clawt_inbox_due_free:
 * @due: (transfer full) (nullable): a #ClawtInboxDue
 */
void
clawt_inbox_due_free(
	ClawtInboxDue *due
);

/**
 * clawt_inbox_store_new:
 * @path: the database file, made 0600 in a 0700 directory
 * @error: (out) (optional): where a failure is written
 *
 * Returns: (transfer full) (nullable): the store
 */
ClawtInboxStore *
clawt_inbox_store_new(
	const gchar  *path,
	GError      **error
);

/**
 * clawt_inbox_store_record:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: the inbox
 * @message: the arrival
 * @state: where it starts
 * @wake_at: for %CLAWT_INBOX_STATE_SCHEDULED, when (microseconds)
 * @inserted: (out) (optional): %FALSE when the message was already known,
 *   in which case nothing is changed -- the first sighting decided it
 * @error: (out) (optional): where a failure is written
 *
 * Returns: %TRUE unless the database failed
 */
gboolean
clawt_inbox_store_record(
	ClawtInboxStore    *self,
	const gchar        *agent_id,
	const gchar        *label,
	ClawtInboxMessage  *message,
	ClawtInboxState     state,
	gint64              wake_at,
	gboolean           *inserted,
	GError            **error
);

/**
 * clawt_inbox_store_get_state:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: the inbox
 * @message_id: the message
 * @state: (out): where it is
 *
 * Returns: %TRUE when the message is known
 */
gboolean
clawt_inbox_store_get_state(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	const gchar     *message_id,
	ClawtInboxState *state
);

/**
 * clawt_inbox_store_get_message:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: the inbox
 * @message_id: the message
 *
 * What the store remembers of a message -- sender address, subject,
 * arrival time -- for a wake notice the mail service could not be asked
 * about.  Never its text: that was never stored.
 *
 * Returns: (transfer full) (nullable): the message, %NULL when unknown
 */
ClawtInboxMessage *
clawt_inbox_store_get_message(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	const gchar     *message_id
);

/**
 * clawt_inbox_store_set_state:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: the inbox
 * @message_id: the message
 * @state: where it is now
 * @error: (out) (optional): where a failure is written
 *
 * A message never known is not an error and changes nothing: a read of
 * mail older than the inbox's first poll has no row to move.
 *
 * Returns: %TRUE unless the database failed
 */
gboolean
clawt_inbox_store_set_state(
	ClawtInboxStore  *self,
	const gchar      *agent_id,
	const gchar      *label,
	const gchar      *message_id,
	ClawtInboxState   state,
	GError          **error
);

/**
 * clawt_inbox_store_mark_read:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: the inbox
 * @message_id: the message
 * @error: (out) (optional): where a failure is written
 *
 * The agent (or anybody) read it: a row still recorded, scheduled or due
 * becomes %CLAWT_INBOX_STATE_READ, so no wake follows.  A row already
 * woken, claimed or ignored keeps what it says -- that is history.
 *
 * Returns: %TRUE unless the database failed
 */
gboolean
clawt_inbox_store_mark_read(
	ClawtInboxStore  *self,
	const gchar      *agent_id,
	const gchar      *label,
	const gchar      *message_id,
	GError          **error
);

/**
 * clawt_inbox_store_claim:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: the inbox
 * @message_id: the message a wait the agent set has matched
 * @error: (out) (optional): where a failure is written
 *
 * A wait's own notice is the wake for this message, so a delayed wake
 * still scheduled for it is skipped (%CLAWT_INBOX_STATE_CLAIMED).
 *
 * Returns: %TRUE unless the database failed
 */
gboolean
clawt_inbox_store_claim(
	ClawtInboxStore  *self,
	const gchar      *agent_id,
	const gchar      *label,
	const gchar      *message_id,
	GError          **error
);

/**
 * clawt_inbox_store_take_due:
 * @self: a #ClawtInboxStore
 * @now: microseconds since the epoch
 *
 * Moves every scheduled row whose time has come to
 * %CLAWT_INBOX_STATE_DUE, in one transaction, and returns all the rows
 * in that state -- including any a previous daemon left there when it
 * stopped mid-check, which is how a restart never loses a wake.
 *
 * Returns: (transfer full) (element-type ClawtInboxDue): the due wakes,
 *   oldest first
 */
GPtrArray *
clawt_inbox_store_take_due(
	ClawtInboxStore *self,
	gint64           now
);

/**
 * clawt_inbox_store_retry:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: the inbox
 * @message_id: the message
 * @next_at: when to ask the server again (microseconds)
 * @error: (out) (optional): where a failure is written
 *
 * The server did not answer whether the message is still unread: back
 * to scheduled at @next_at, one attempt more.
 *
 * Returns: %TRUE unless the database failed
 */
gboolean
clawt_inbox_store_retry(
	ClawtInboxStore  *self,
	const gchar      *agent_id,
	const gchar      *label,
	const gchar      *message_id,
	gint64            next_at,
	GError          **error
);

/**
 * clawt_inbox_store_defer:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: the inbox
 * @message_id: the message
 * @next_at: when to wake for it instead (microseconds)
 * @error: (out) (optional): where a failure is written
 *
 * The hourly cap is spent, or the delivery could not be queued: back to
 * scheduled at @next_at, with the attempts left as they were -- nothing
 * failed to answer.  Every message deferred to the same moment comes
 * due together, which is what folds a flood into one notice.
 *
 * Returns: %TRUE unless the database failed
 */
gboolean
clawt_inbox_store_defer(
	ClawtInboxStore  *self,
	const gchar      *agent_id,
	const gchar      *label,
	const gchar      *message_id,
	gint64            next_at,
	GError          **error
);

/**
 * clawt_inbox_store_next_wake:
 * @self: a #ClawtInboxStore
 *
 * Returns: the earliest scheduled wake (microseconds), or 0 when none
 */
gint64
clawt_inbox_store_next_wake(
	ClawtInboxStore *self
);

/**
 * clawt_inbox_store_note_wake:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: the inbox
 * @at: when (microseconds)
 *
 * Counts one wake delivered, for the hourly cap.
 */
void
clawt_inbox_store_note_wake(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	gint64           at
);

/**
 * clawt_inbox_store_wakes_since:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: the inbox
 * @since: microseconds since the epoch
 *
 * Returns: how many wakes this inbox delivered since @since
 */
guint
clawt_inbox_store_wakes_since(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	gint64           since
);

/**
 * clawt_inbox_store_get_cursor:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: the inbox
 *
 * The backend's own marker for "everything up to here has been seen":
 * a timestamp for AgentMail, a JMAP state string for Stalwart.
 *
 * Returns: (transfer full) (nullable): the cursor, or %NULL before the
 *   first poll
 */
gchar *
clawt_inbox_store_get_cursor(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label
);

/**
 * clawt_inbox_store_test_fail_records: (skip)
 * @self: a #ClawtInboxStore
 * @count: how many of the next clawt_inbox_store_record() calls refuse
 *
 * Test seam: a record refused as a busy or full disk would refuse it.
 * Production never sets one.
 */
void
clawt_inbox_store_test_fail_records(
	ClawtInboxStore *self,
	guint            count
);

/**
 * clawt_inbox_store_set_cursor:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: the inbox
 * @cursor: the new cursor
 */
void
clawt_inbox_store_set_cursor(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	const gchar     *cursor
);

/**
 * clawt_inbox_store_find:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: (nullable): one inbox, or %NULL for any of the agent's
 * @from: (nullable): text the sender's address contains
 * @subject: (nullable): text the subject contains
 * @since: only messages received at or after this (microseconds)
 *
 * The newest message the agent received that matches, for a wait's
 * `inbox` condition.  Matching is case-insensitive and on what the store
 * keeps -- the sender's address and the subject, never a body.  Mail the
 * inbox sent never matches.
 *
 * Returns: (transfer full) (nullable): the label, id, from_address and
 *   subject of the match, as a JSON object, or %NULL when nothing matches
 */
JsonObject *
clawt_inbox_store_find(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	const gchar     *from,
	const gchar     *subject,
	gint64           since
);

/**
 * clawt_inbox_store_list:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: (nullable): one inbox, or %NULL for all of the agent's
 * @limit: the most rows
 *
 * What a client shows: each row's label, message id, sender address,
 * subject, received, state (nick) and wake time, newest first.
 *
 * Returns: (transfer full): a JSON array node
 */
JsonNode *
clawt_inbox_store_list(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	guint            limit
);

/**
 * clawt_inbox_store_rename_agent:
 * @self: a #ClawtInboxStore
 * @from: an agent's id before a rename
 * @to: its id after
 * @error: (out) (optional): return location for a #GError
 *
 * Its arrivals, the place each inbox was read to and its wake count,
 * under the new id: without them the next check reads the inbox as one
 * never seen.
 *
 * Returns: %TRUE when they all moved, or %FALSE with none of them moved
 *
 * Since: 0.104.0
 */
gboolean
clawt_inbox_store_rename_agent(
	ClawtInboxStore  *self,
	const gchar      *from,
	const gchar      *to,
	GError          **error
);

/**
 * clawt_inbox_store_forget:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: the inbox
 *
 * Drops an inbox's rows, cursor and wake count (deprovisioning).
 */
void
clawt_inbox_store_forget(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label
);

/**
 * clawt_inbox_store_set_source:
 * @self: a #ClawtInboxStore
 * @agent_id: the agent
 * @label: the inbox
 * @source: which mailbox this label now reads: its service and address
 *
 * Says whose rows and cursor these are, before the inbox is watched.
 *
 * A label outlives what it named: an AgentMail inbox removed and a
 * Stalwart one added under the same name has the same key here, and a
 * cursor means something only to the service that made it.  So when
 * @source is not the one recorded, everything kept under the label is
 * forgotten, as clawt_inbox_store_forget() does.  The same mailbox put
 * back keeps its cursor and its schedule.
 *
 * Returns: %TRUE when another mailbox's rows were forgotten
 *
 * Since: 0.106.0
 */
gboolean
clawt_inbox_store_set_source(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	const gchar     *source
);

/**
 * clawt_inbox_store_prune:
 * @self: a #ClawtInboxStore
 * @before: microseconds since the epoch
 *
 * Forgets settled rows (anything not scheduled or due) last changed
 * before @before, and wake counts older than that.  A pruned message
 * found again by a poll would look new, which is why the service only
 * polls forward from its cursor.
 */
void
clawt_inbox_store_prune(
	ClawtInboxStore *self,
	gint64           before
);

G_END_DECLS

#endif /* CLAWT_INBOX_STORE_H */
