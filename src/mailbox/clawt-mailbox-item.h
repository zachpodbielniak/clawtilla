/*
 * clawt-mailbox-item.h - One queued message
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "clawt-enums.h"
#include "clawt-types.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_MAILBOX_ITEM (clawt_mailbox_item_get_type())

GType clawt_mailbox_item_get_type(void) G_GNUC_CONST;

/**
 * CLAWT_MAILBOX_RESUME_SUBJECT:
 *
 * The subject of the note that carries a turn on after a restart resumed
 * its CLI session (VENTURE #230).  The note is posted already counted as
 * a replay, so a second cut is not resumed again; the subject is what
 * tells the router it is not a message handed over a second time, and
 * must not open with the rerun warning.
 */
#define CLAWT_MAILBOX_RESUME_SUBJECT "clawtilla:turn-resumed"

/**
 * CLAWT_MAILBOX_WORK_SUBJECT:
 *
 * The subject of a notice of the daemon's that tells a task's assignee to
 * go on with it (clawt_message_set_work()).  A turn on one that is cut is
 * not run again once the task has ended, where the daemon's other notices
 * are handed over again (VENTURE #1155).
 */
#define CLAWT_MAILBOX_WORK_SUBJECT "clawtilla:task-work"

/**
 * clawt_mailbox_item_is_work:
 * @self: a #ClawtMailboxItem
 *
 * Returns: %TRUE when @self tells a task's assignee to go on with it
 *   (#CLAWT_MAILBOX_WORK_SUBJECT)
 */
gboolean clawt_mailbox_item_is_work(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_is_resume:
 * @self: a #ClawtMailboxItem
 *
 * Returns: %TRUE when @self is the note a resumed turn is carried on
 *   with (#CLAWT_MAILBOX_RESUME_SUBJECT)
 */
gboolean clawt_mailbox_item_is_resume(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_new:
 * @from: sender's agent id, or a client identifier for a human
 * @to: recipient's agent id
 * @body: the message
 *
 * Creates an item with a fresh sortable id and the current time.
 *
 * Returns: (transfer full): a new #ClawtMailboxItem
 */
ClawtMailboxItem *clawt_mailbox_item_new(const gchar *from,
                                         const gchar *to,
                                         const gchar *body);

ClawtMailboxItem *clawt_mailbox_item_copy(ClawtMailboxItem *self);
void              clawt_mailbox_item_free(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_get_id:
 * @self: a #ClawtMailboxItem
 *
 * The accessors below read the item's fields, which are described on
 * #ClawtMailboxItem.  Documented as a group; a line each would repeat
 * the field name back.
 *
 * String getters are (transfer none), and everything except id, from, to
 * and body is (nullable): an item carries only what it was given.
 *
 * Returns: (transfer none): the item's identifier
 */
const gchar *clawt_mailbox_item_get_id(ClawtMailboxItem *self);
const gchar *clawt_mailbox_item_get_from(ClawtMailboxItem *self);
const gchar *clawt_mailbox_item_get_to(ClawtMailboxItem *self);
const gchar *clawt_mailbox_item_get_body(ClawtMailboxItem *self);
const gchar *clawt_mailbox_item_get_room(ClawtMailboxItem *self);
const gchar *clawt_mailbox_item_get_task_id(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_get_model:
 * @self: a #ClawtMailboxItem
 *
 * The model the delivery's turn runs on, from the message
 * (clawt_message_set_model()); stored with the item so a model survives
 * a daemon restart between queueing and delivery.
 *
 * Returns: (transfer none) (nullable): the model, or %NULL for the
 *   agent's own
 */
const gchar *clawt_mailbox_item_get_model(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_set_model:
 * @self: a #ClawtMailboxItem
 * @model: (nullable): the per-turn model
 */
void clawt_mailbox_item_set_model(ClawtMailboxItem *self, const gchar *model);
const gchar *clawt_mailbox_item_get_reply_to(ClawtMailboxItem *self);
const gchar *clawt_mailbox_item_get_subject(ClawtMailboxItem *self);
const gchar *clawt_mailbox_item_get_idempotency_key(ClawtMailboxItem *self);
const gchar *clawt_mailbox_item_get_last_error(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_set_request_context:
 * @self: a #ClawtMailboxItem
 * @room: (nullable): where the original peer question was asked
 * @origin: (nullable): who requested that enclosing work
 * @task_id: (nullable): the requester's enclosing task
 *
 * Persists the originating turn with a request and its answer. Old items
 * with no snapshot retain ordinary peer-origin behavior.
 */
void clawt_mailbox_item_set_request_context(ClawtMailboxItem *self,
	const gchar *room, const gchar *origin, const gchar *task_id);

/**
 * clawt_mailbox_item_get_request_room:
 * @self: a #ClawtMailboxItem
 * Returns: (transfer none) (nullable): the originating conversation
 */
const gchar *clawt_mailbox_item_get_request_room(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_get_request_origin:
 * @self: a #ClawtMailboxItem
 * Returns: (transfer none) (nullable): who requested the enclosing work
 */
const gchar *clawt_mailbox_item_get_request_origin(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_get_request_task:
 * @self: a #ClawtMailboxItem
 * Returns: (transfer none) (nullable): the enclosing task's identifier
 */
const gchar *clawt_mailbox_item_get_request_task(ClawtMailboxItem *self);

ClawtPriority     clawt_mailbox_item_get_priority(ClawtMailboxItem *self);
ClawtMailboxState clawt_mailbox_item_get_state(ClawtMailboxItem *self);

gint   clawt_mailbox_item_get_depth(ClawtMailboxItem *self);
gint   clawt_mailbox_item_get_attempts(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_get_invites_reply:
 * @self: a #ClawtMailboxItem
 *
 * Whether delivering this should leave the recipient free to answer it
 * by ordinary reply.  Carried from the #ClawtMessage it came from, and
 * stored, because an item can outlive the daemon that queued it.
 *
 * Returns: %TRUE unless the sender cleared it
 */
gboolean clawt_mailbox_item_get_invites_reply(ClawtMailboxItem *self);
gint64 clawt_mailbox_item_get_created_at(ClawtMailboxItem *self);
gint64 clawt_mailbox_item_get_not_before(ClawtMailboxItem *self);
gint64 clawt_mailbox_item_get_expires_at(ClawtMailboxItem *self);

void clawt_mailbox_item_set_id(ClawtMailboxItem *self, const gchar *id);
void clawt_mailbox_item_set_room(ClawtMailboxItem *self, const gchar *room);
void clawt_mailbox_item_set_task_id(ClawtMailboxItem *self, const gchar *task_id);
void clawt_mailbox_item_set_reply_to(ClawtMailboxItem *self, const gchar *reply_to);
void clawt_mailbox_item_set_subject(ClawtMailboxItem *self, const gchar *subject);
void clawt_mailbox_item_set_last_error(ClawtMailboxItem *self, const gchar *error);
void clawt_mailbox_item_set_priority(ClawtMailboxItem *self, ClawtPriority priority);
void clawt_mailbox_item_set_state(ClawtMailboxItem *self, ClawtMailboxState state);
/**
 * clawt_mailbox_item_set_depth:
 * @self: a #ClawtMailboxItem
 * @depth: how many hops this message has already travelled
 *
 * The setters below are for the router and the store, which know values
 * the sender does not: how far a message has come, how many times
 * delivery has been tried, and when it may next be delivered.
 *
 * Timestamps are SECONDS since the epoch -- g_get_real_time() divided by
 * G_USEC_PER_SEC -- because they are compared against SQLite's
 * strftime('%s','now') in the queue's own SQL. Zero means unset: an item
 * with no expires_at lives until it is delivered or dead-lettered.
 */
void clawt_mailbox_item_set_depth(ClawtMailboxItem *self, gint depth);
void clawt_mailbox_item_set_attempts(ClawtMailboxItem *self, gint attempts);

/**
 * clawt_mailbox_item_set_invites_reply:
 * @self: a #ClawtMailboxItem
 * @invites: %TRUE if an answer is wanted
 *
 * See clawt_message_set_invites_reply(), which is where the value comes
 * from.
 */
void clawt_mailbox_item_set_invites_reply(ClawtMailboxItem *self,
                                          gboolean          invites);

/**
 * clawt_mailbox_item_get_composed:
 * @self: a #ClawtMailboxItem
 *
 * Whether the daemon composed this body -- see
 * clawt_message_set_composed(), which is where the value comes from.
 * Stored, because an item can outlive the daemon that queued it.
 *
 * Returns: %TRUE for a body the daemon composed
 */
gboolean clawt_mailbox_item_get_composed(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_set_composed:
 * @self: a #ClawtMailboxItem
 * @composed: %TRUE when the daemon wrote this body
 *
 * See clawt_message_set_composed().
 */
void clawt_mailbox_item_set_composed(ClawtMailboxItem *self,
                                     gboolean          composed);

/**
 * clawt_mailbox_item_get_brief:
 * @self: a #ClawtMailboxItem
 *
 * Whether this is a task's brief -- the work itself, handed to whoever is
 * to do it -- and which one: the task's clawt_task_get_owner_round() it
 * was written for.
 *
 * Returns: the round, or 0 for anything else, and for a brief
 *   queued by a version that did not mark them
 *
 * Since: 0.106.0
 */
guint clawt_mailbox_item_get_brief(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_set_brief:
 * @self: a #ClawtMailboxItem
 * @brief: the round, or 0
 *
 * Set by the router from clawt_message_get_brief().
 *
 * Since: 0.106.0
 */
void clawt_mailbox_item_set_brief(ClawtMailboxItem *self, guint brief);

/**
 * clawt_mailbox_item_get_to_forward:
 * @self: a #ClawtMailboxItem
 *
 * Whether this was said about a task that has gone to another agent since,
 * and waits to be passed on to it.
 *
 * Returns: %TRUE when it is not for the agent whose mailbox it is in
 *
 * Since: 0.106.0
 */
gboolean clawt_mailbox_item_get_to_forward(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_set_to_forward:
 * @self: a #ClawtMailboxItem
 * @to_forward: whether it waits to be passed on
 *
 * Set as an item is read; clawt_mailbox_keep_to_forward() is what marks
 * one in the queue.
 *
 * Since: 0.106.0
 */
void clawt_mailbox_item_set_to_forward(ClawtMailboxItem *self,
                                       gboolean          to_forward);

/**
 * clawt_mailbox_item_get_review_of:
 * @self: a #ClawtMailboxItem
 *
 * The review a review request asks for -- see
 * clawt_message_set_review_of(), whose condition the drain applies.
 *
 * Returns: one more than the task's `review_round` when it was sent, or 0
 *   for any other item
 *
 * Since: 0.99.0
 */
guint clawt_mailbox_item_get_review_of(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_set_review_of:
 * @self: a #ClawtMailboxItem
 * @review_of: the mark, or 0 for an unconditional item
 *
 * Since: 0.99.0
 */
void clawt_mailbox_item_set_review_of(ClawtMailboxItem *self,
                                      guint             review_of);

/**
 * clawt_mailbox_item_get_stuck_since:
 * @self: a #ClawtMailboxItem
 *
 * The stall a stuck notice reports -- see clawt_message_set_stuck_since(),
 * which is where the value comes from.  Stored, because the notice can
 * wait in the queue across a restart.
 *
 * Returns: the task's `stuck_since` mark when it was sent, or 0
 *
 * Since: 0.94.0
 */
gint64 clawt_mailbox_item_get_stuck_since(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_set_stuck_since:
 * @self: a #ClawtMailboxItem
 * @stuck_since: the mark, or 0 for an unconditional item
 *
 * Since: 0.94.0
 */
void clawt_mailbox_item_set_stuck_since(ClawtMailboxItem *self,
                                        gint64            stuck_since);

/**
 * clawt_mailbox_item_get_operator_typed:
 * @self: a #ClawtMailboxItem
 *
 * Whether the item carries words a person typed; see
 * clawt_message_set_operator_typed(), which is where the value comes
 * from.  Only such an item is delivered with `$OVERRIDE(` allowed.
 *
 * Returns: %TRUE for the operator's own words
 */
gboolean clawt_mailbox_item_get_operator_typed(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_set_operator_typed:
 * @self: a #ClawtMailboxItem
 * @operator_typed: %TRUE when a person typed it
 */
void clawt_mailbox_item_set_operator_typed(ClawtMailboxItem *self,
                                           gboolean          operator_typed);

/**
 * clawt_mailbox_item_get_one_way:
 * @self: a #ClawtMailboxItem
 *
 * Whether the sender asked for no answer -- see
 * clawt_message_set_one_way(), which is where the value comes from.
 * Stored, because an item can outlive the daemon that queued it.
 *
 * Returns: %TRUE for a one-way notice
 */
gboolean clawt_mailbox_item_get_one_way(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_set_one_way:
 * @self: a #ClawtMailboxItem
 * @one_way: %TRUE when no answer is wanted
 *
 * See clawt_message_set_one_way().  Unlike that setter this one does not
 * touch the invite: the store reads the two columns back separately.
 */
void clawt_mailbox_item_set_one_way(ClawtMailboxItem *self,
                                    gboolean          one_way);

/**
 * clawt_mailbox_items_one_way_about:
 * @items: (nullable) (element-type ClawtMailboxItem): the deliveries of
 *   one turn
 * @task_id: (nullable): a task those deliveries may be about
 *
 * Whether every delivery in @items that is about @task_id is one-way.
 * A delivery whose task id differs, or is unset when @task_id is set, is
 * not work for that task and is skipped.  With @task_id unset, every
 * delivery counts.  No delivery counted -- @items is %NULL, empty, or
 * nothing names @task_id -- is not a one-way turn.
 *
 * One turn can carry a one-way notice and other work for the same task.
 * The other work decides: the turn is one-way only when every counted
 * delivery is.
 *
 * Returns: %TRUE when at least one delivery counted and each of them is
 *   one-way
 *
 * Since: 0.111.0
 */
gboolean clawt_mailbox_items_one_way_about(GPtrArray   *items,
                                           const gchar *task_id);

/**
 * clawt_mailbox_item_get_consult:
 * @self: a #ClawtMailboxItem
 *
 * Whether this delivery asks for a consultation -- see
 * #ClawtConsultRole.  The turn it starts is offered no tool that acts.
 * Stored, because an item can outlive the daemon that queued it, and a
 * consultation redelivered after a restart must still be one.
 *
 * Returns: %TRUE for a consultation
 */
gboolean clawt_mailbox_item_get_consult(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_set_consult:
 * @self: a #ClawtMailboxItem
 * @consult: %TRUE for a consultation
 *
 * Set by the router from clawt_message_get_consult() ==
 * %CLAWT_CONSULT_ASKED, and by nothing else.
 */
void clawt_mailbox_item_set_consult(ClawtMailboxItem *self,
                                    gboolean          consult);

/**
 * clawt_mailbox_item_get_replays:
 * @self: a #ClawtMailboxItem
 *
 * How many times this item has been handed back after a restart cut the
 * turn it started.  Zero for an ordinary delivery; one for the single
 * rerun clawt_mailbox_turn_recover() allows, after which a turn cut
 * again is reported as interrupted instead of being handed over a third
 * time.  Stored, because the rerun is decided across restarts.
 *
 * Returns: the replay count
 */
guint clawt_mailbox_item_get_replays(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_set_replays:
 * @self: a #ClawtMailboxItem
 * @replays: the replay count
 *
 * See clawt_mailbox_item_get_replays().
 */
void clawt_mailbox_item_set_replays(ClawtMailboxItem *self,
                                    guint             replays);

/**
 * clawt_mailbox_item_get_round:
 * @self: a #ClawtMailboxItem
 *
 * The round of a group room the message this item carries belongs to,
 * or 0 outside one (clawt_message_get_round()).  Stored, so a reply
 * written after a daemon restart still continues the right thread.
 *
 * Returns: the round, or 0
 */
guint clawt_mailbox_item_get_round(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_get_chain:
 * @self: a #ClawtMailboxItem
 *
 * The thread of replies the delivered message is part of, its sender
 * included (clawt_message_get_chain()).  The recipient's answer extends
 * it by one.
 *
 * Returns: (transfer none) (nullable): the chain, or %NULL
 */
const gchar *clawt_mailbox_item_get_chain(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_set_round_chain:
 * @self: a #ClawtMailboxItem
 * @round: the round, or 0
 * @chain: (nullable): the chain, or %NULL / "" for none
 *
 * Set together because one without the other describes nothing.
 */
void clawt_mailbox_item_set_round_chain(ClawtMailboxItem *self,
                                        guint             round,
                                        const gchar      *chain);

/**
 * clawt_mailbox_item_get_message_id:
 * @self: a #ClawtMailboxItem
 *
 * The id of the room message this item delivers, when it was posted as
 * one.  What a later note about the delivery -- that it was steered
 * into a running turn -- is attached to in the room.
 *
 * Returns: (transfer none) (nullable): the message id, or %NULL
 *
 * Since: 0.28.0
 */
const gchar *clawt_mailbox_item_get_message_id(ClawtMailboxItem *self);

/**
 * clawt_mailbox_item_set_message_id:
 * @self: a #ClawtMailboxItem
 * @message_id: (nullable): the room message's id
 *
 * Since: 0.28.0
 */
void clawt_mailbox_item_set_message_id(ClawtMailboxItem *self,
                                       const gchar      *message_id);

/**
 * clawt_mailbox_item_dup_delivered_body:
 * @self: a #ClawtMailboxItem
 *
 * The body as its recipient is handed it: passed through
 * clawt_preamble_escape() unless clawtilla itself sent it
 * (%CLAWT_SYSTEM_SENDER), the operator ("user") did, or the daemon
 * composed it (clawt_mailbox_item_get_composed()).  The router puts
 * this, never the raw body, after a delivery preamble, so a peer, a bot
 * or a webhook cannot write a line that reads as the daemon.  The
 * stored body is left as it was said.
 *
 * Returns: (transfer full): the body to deliver
 */
gchar *clawt_mailbox_item_dup_delivered_body(ClawtMailboxItem *self);
void clawt_mailbox_item_set_created_at(ClawtMailboxItem *self, gint64 when);
void clawt_mailbox_item_set_not_before(ClawtMailboxItem *self, gint64 when);
void clawt_mailbox_item_set_expires_at(ClawtMailboxItem *self, gint64 when);

/**
 * clawt_mailbox_item_set_idempotency_key:
 * @self: a #ClawtMailboxItem
 * @key: (nullable): a caller-chosen key
 *
 * Sets a key that makes posting this item at-most-once.
 *
 * A tool call that timed out on the agent's side but succeeded on ours
 * will be retried; without a key that retry enqueues a second copy and the
 * work happens twice.
 */
void clawt_mailbox_item_set_idempotency_key(ClawtMailboxItem *self,
                                            const gchar      *key);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtMailboxItem, clawt_mailbox_item_free)

G_END_DECLS
