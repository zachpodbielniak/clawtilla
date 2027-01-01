/*
 * clawt-mailbox.h - An agent's durable message queue
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Every agent has one.  It is what lets you message an agent that is
 * switched off: the message waits, and is delivered when the agent starts.
 * Without it, "send a message" would only work against agents that happen
 * to be running, and a chief-of-staff could not fan work out faster than
 * the workers drain it.
 *
 * Backed by SQLite so the queue survives the daemon being restarted --
 * which happens whenever the configuration changes.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "clawt-types.h"
#include "mailbox/clawt-mailbox-item.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_MAILBOX (clawt_mailbox_get_type())

G_DECLARE_FINAL_TYPE(ClawtMailbox, clawt_mailbox, CLAWT, MAILBOX, GObject)

/**
 * ClawtMailboxFilter:
 * @state: only items in this state, or -1 for any
 * @limit: at most this many, or 0 for no limit
 * @include_future: whether to include items whose not_before has not passed
 *
 * Narrows a listing.
 */
struct _ClawtMailboxFilter {
    gint     state;
    guint    limit;
    gboolean include_future;
};

/**
 * clawt_mailbox_new:
 * @agent_id: the agent this belongs to
 * @db_path: where to keep the queue
 * @error: (out) (optional): return location for a #GError
 *
 * Opens or creates an agent's mailbox.
 *
 * A database that cannot be read is moved aside and recreated rather than
 * failing: a corrupt queue should cost the messages in it, not the agent.
 *
 * The file is read once, here, into an in-memory copy that every later
 * call reads and writes; the copy's writes reach the file on the store
 * writer thread, in order (VENTURE #361).  Dropping the last reference
 * queues the file's close behind this mailbox's writes without waiting
 * for it (VENTURE #416).  Opening a file whose close is still queued
 * waits for the writer first, so a mailbox made again on the same file
 * reads every write.  A @db_path of ":memory:" has no file and no
 * writer.
 *
 * Returns: (transfer full) (nullable): the mailbox, or %NULL
 */
ClawtMailbox *clawt_mailbox_new(const gchar  *agent_id,
                                const gchar  *db_path,
                                GError      **error);

/**
 * clawt_mailbox_new_deferred:
 * @agent_id: the agent this belongs to
 * @db_path: where to keep the queue
 *
 * clawt_mailbox_new() without touching the disk on the calling thread
 * (VENTURE #416).  The in-memory copy is made at once, empty, and every
 * call works on it straight away; the file is opened, migrated (or
 * quarantined and recreated) and read on the store writer, ahead of the
 * first write the copy sends there.  A file with nothing in it is the
 * copy already.  One that held items or turn records is loaded into the
 * copy once a snapshot of it lands with no write of the copy's
 * outstanding, and #ClawtMailbox::item-added is emitted for each pending
 * item it brought; until then a listing or a lease does not see them.
 * #ClawtMailbox::opened says when that is done, or that the file could
 * not be opened -- the copy then goes on, and its writes are refused at
 * the file.
 *
 * Use it where a mailbox is made while the daemon serves; at daemon
 * start, where what the file held must be there before anything reads
 * it, use clawt_mailbox_new().
 *
 * Returns: (transfer full) (nullable): the mailbox, or %NULL when not
 *   even the copy could be made
 *
 * Since: 0.87.0
 */
ClawtMailbox *clawt_mailbox_new_deferred(const gchar *agent_id,
                                         const gchar *db_path);

/**
 * clawt_mailbox_is_loading:
 * @self: a #ClawtMailbox
 *
 * Returns: %TRUE while a mailbox made with clawt_mailbox_new_deferred()
 *   has not yet loaded its file
 *
 * Since: 0.87.0
 */
gboolean clawt_mailbox_is_loading(ClawtMailbox *self);

/**
 * clawt_mailbox_set_policy:
 * @self: a #ClawtMailbox
 * @max_depth: how many undelivered items to hold, or 0 for no limit
 * @overflow: what to do when full
 * @max_attempts: deliveries before dead-lettering
 * @lease_seconds: how long an agent has to acknowledge
 * @backoff_seconds: base for the retry backoff
 * @default_ttl_seconds: how long an item lives, or 0 for forever
 *
 * Sets the queue's limits.
 */
void clawt_mailbox_set_policy(ClawtMailbox        *self,
                              guint                max_depth,
                              ClawtOverflowPolicy  overflow,
                              guint                max_attempts,
                              guint                lease_seconds,
                              guint                backoff_seconds,
                              guint                default_ttl_seconds);

/**
 * clawt_mailbox_post:
 * @self: a #ClawtMailbox
 * @item: (transfer none): the message
 * @error: (out) (optional): return location for a #GError
 *
 * Enqueues a message.
 *
 * Returns: (transfer full) (nullable): the item's id, or %NULL if it was
 *   refused
 */
gchar *clawt_mailbox_post(ClawtMailbox      *self,
                          ClawtMailboxItem  *item,
                          GError           **error);

/**
 * clawt_mailbox_lease:
 * @self: a #ClawtMailbox
 * @lease_seconds: how long the caller has, or 0 for the configured default
 *
 * Takes the next deliverable item and marks it leased.
 *
 * The lease is what makes delivery survive an agent dying mid-turn: the
 * item returns to the queue when the lease expires, rather than being lost
 * or silently delivered twice.
 *
 * Returns: (transfer full) (nullable): the item, or %NULL if none is ready
 */
ClawtMailboxItem *clawt_mailbox_lease(ClawtMailbox *self,
                                      guint         lease_seconds);

/**
 * clawt_mailbox_lease_id:
 * @self: a #ClawtMailbox
 * @id: the item to lease
 * @lease_seconds: how long the caller has, or 0 for the configured default
 *
 * Leases one particular item, if it is deliverable now: pending, past
 * its not_before and not expired -- the same conditions
 * clawt_mailbox_lease() applies, so naming an item cannot take it out of
 * its backoff early.
 *
 * For the router's merge, which finds the other results waiting in the
 * same room with clawt_mailbox_list() and then takes exactly those.
 *
 * Returns: (transfer full) (nullable): the item, or %NULL if it is not
 *   deliverable
 */
ClawtMailboxItem *clawt_mailbox_lease_id(ClawtMailbox *self,
                                         const gchar  *id,
                                         guint         lease_seconds);

/**
 * clawt_mailbox_ack:
 * @self: a #ClawtMailbox
 * @id: the item's id
 * @error: (out) (optional): return location for a #GError
 *
 * Marks a leased item done.
 *
 * Returns: %TRUE if the item was leased and is now acknowledged
 */
gboolean clawt_mailbox_ack(ClawtMailbox  *self,
                           const gchar   *id,
                           GError       **error);

/**
 * clawt_mailbox_discard:
 * @self: a #ClawtMailbox
 * @id: the item's id
 * @error: (out) (optional): return location for a #GError
 *
 * Takes a waiting item, or a dead letter, out of the queue for good: it is
 * settled without having been delivered.  For the operator, who may decide
 * that nobody needs a message; an agent settles only what it was handed,
 * with clawt_mailbox_ack().
 *
 * Returns: %TRUE if the item was waiting or dead and is now settled
 *
 * Since: 0.105.0
 */
gboolean clawt_mailbox_discard(ClawtMailbox  *self,
                               const gchar   *id,
                               GError       **error);

/**
 * clawt_mailbox_nack:
 * @self: a #ClawtMailbox
 * @id: the item's id
 * @reason: (nullable): why it failed, kept for the dead-letter view
 * @error: (out) (optional): return location for a #GError
 *
 * Returns a leased item to the queue, or dead-letters it if its attempts
 * are exhausted.  The retry is delayed by an exponential backoff with
 * jitter, so a failing dependency is not hammered in lockstep.
 *
 * Returns: %TRUE if the item was leased and has been handled
 */
gboolean clawt_mailbox_nack(ClawtMailbox  *self,
                            const gchar   *id,
                            const gchar   *reason,
                            GError       **error);

/**
 * clawt_mailbox_keep_to_forward:
 * @self: a #ClawtMailbox
 * @id: the item's id
 * @error: (out) (optional): return location for a #GError
 *
 * Marks a queued item as one to pass on to its task's new owner, so that a
 * restart before that does not give it to this mailbox's agent.
 *
 * Returns: %TRUE if the item was queued and is marked
 *
 * Since: 0.106.0
 */
gboolean clawt_mailbox_keep_to_forward(ClawtMailbox  *self,
                                       const gchar   *id,
                                       GError       **error);

/**
 * clawt_mailbox_set_item_brief:
 * @self: a #ClawtMailbox
 * @id: the item's id
 * @brief: the round of its task's ownership it is the brief of, or 0
 * @error: (out) (optional): return location for a #GError
 *
 * Changes which round an item is the brief of, whatever state it is in: a
 * notice its agent has read, of a handoff that then came to nothing, must
 * not be taken for the notice of the next one.
 *
 * Returns: %TRUE if the item is there and says so now
 *
 * Since: 0.106.0
 */
gboolean clawt_mailbox_set_item_brief(ClawtMailbox  *self,
                                      const gchar   *id,
                                      guint          brief,
                                      GError       **error);

/**
 * clawt_mailbox_move_item:
 * @self: a #ClawtMailbox
 * @id: the item's id
 * @room: the room it is to be delivered in
 * @task_id: (nullable): the task it is about
 * @error: (out) (optional): return location for a #GError
 *
 * Changes which conversation a waiting item is delivered in.  Written to
 * the queue rather than to a copy, so the turn it starts, a restart that
 * reruns that turn and a merge all see the same room.  Its place in the
 * queue does not change.
 *
 * Returns: %TRUE if the item was waiting and has been moved
 *
 * Since: 0.99.0
 */
gboolean clawt_mailbox_move_item(ClawtMailbox  *self,
                                 const gchar   *id,
                                 const gchar   *room,
                                 const gchar   *task_id,
                                 GError       **error);

/**
 * clawt_mailbox_rename_agent:
 * @self: a #ClawtMailbox
 * @from: an agent's id before a rename
 * @to: its id after
 * @error: (out) (optional): return location for a #GError
 *
 * Every item and turn that names @from -- who sent it, the room it is
 * answered in, the request it answers -- names @to.  Any agent's mailbox
 * may: a question waiting for a peer is answered in the room the two
 * share, whose id carries both.  In one transaction.
 *
 * A mailbox still being opened (clawt_mailbox_is_loading()) has nothing
 * to rename yet; do it once ClawtMailbox::opened has been emitted.
 *
 * Returns: %TRUE when the queue names @from nowhere
 *
 * Since: 0.104.0
 */
gboolean clawt_mailbox_rename_agent(ClawtMailbox  *self,
                                    const gchar   *from,
                                    const gchar   *to,
                                    GError       **error);

/**
 * clawt_mailbox_unlease:
 * @self: a #ClawtMailbox
 * @id: the item's id
 * @error: (out) (optional): return location for a #GError
 *
 * Puts a leased item back to pending without counting the lease as an
 * attempt and without a retry delay.  A delivery that is waiting for
 * its task scope uses this, then leases the same item again.
 *
 * Returns: %TRUE if the item was leased and is pending again
 *
 * Since: 0.86.1
 */
gboolean clawt_mailbox_unlease(ClawtMailbox  *self,
                               const gchar   *id,
                               GError       **error);

/**
 * clawt_mailbox_drop:
 * @self: a #ClawtMailbox
 * @id: the item's id
 * @reason: (nullable): why it will not be delivered, kept on the item
 * @error: (out) (optional): return location for a #GError
 *
 * Marks a pending or leased item dead so it is not delivered.  An item
 * that is already dead is left as it is.  Attempts are not counted.
 *
 * Returns: %TRUE if the item is dead
 */
gboolean clawt_mailbox_drop(ClawtMailbox  *self,
                            const gchar   *id,
                            const gchar   *reason,
                            GError       **error);

/**
 * clawt_mailbox_requeue:
 * @self: a #ClawtMailbox
 * @id: a dead-lettered item's id
 * @error: (out) (optional): return location for a #GError
 *
 * Puts a dead letter back in the queue with its attempts reset.
 *
 * Returns: %TRUE if the item was dead and is now pending
 */
gboolean clawt_mailbox_requeue(ClawtMailbox  *self,
                               const gchar   *id,
                               GError       **error);

/**
 * clawt_mailbox_list:
 * @self: a #ClawtMailbox
 * @filter: (nullable): what to include, or %NULL for everything pending
 *
 * Returns: (transfer full) (element-type ClawtMailboxItem): matching items,
 *   in delivery order
 */
GPtrArray *clawt_mailbox_list(ClawtMailbox       *self,
                              ClawtMailboxFilter *filter);

/**
 * clawt_mailbox_get:
 * @self: a #ClawtMailbox
 * @id: an item's id
 *
 * Returns: (transfer full) (nullable): the item, or %NULL
 */
ClawtMailboxItem *clawt_mailbox_get(ClawtMailbox *self, const gchar *id);

/**
 * clawt_mailbox_dead_letters:
 * @self: a #ClawtMailbox
 *
 * Returns: (transfer full) (element-type ClawtMailboxItem): items that
 *   exhausted their attempts
 */
GPtrArray *clawt_mailbox_dead_letters(ClawtMailbox *self);

/**
 * clawt_mailbox_purge_expired:
 * @self: a #ClawtMailbox
 *
 * Removes items past their expiry, logging each.
 *
 * Returns: how many were removed
 */
guint clawt_mailbox_purge_expired(ClawtMailbox *self);

/**
 * clawt_mailbox_reclaim_expired_leases:
 * @self: a #ClawtMailbox
 *
 * Returns items whose lease ran out to the pending queue.
 *
 * This is what recovers work from an agent that died holding it.
 *
 * Returns: how many were reclaimed
 */
guint clawt_mailbox_reclaim_expired_leases(ClawtMailbox *self);

/**
 * clawt_mailbox_depth:
 * @self: a #ClawtMailbox
 *
 * Returns: how many items are waiting to be delivered
 */
guint clawt_mailbox_depth(ClawtMailbox *self);

/**
 * clawt_mailbox_get_agent_id:
 * @self: a #ClawtMailbox
 *
 * Returns: (transfer none): the agent this belongs to
 */
const gchar *clawt_mailbox_get_agent_id(ClawtMailbox *self);

/**
 * ClawtTurnRecord: (skip)
 * @id: the record's own id
 * @room: (nullable): the room the turn ran in
 * @items: (array zero-terminated=1): the mailbox items the delivery
 *   carried -- one, or every part of a merged delivery
 * @replays: how many times those items had already been handed back
 * @outward: (nullable): what the turn did outside the fleet, comma
 *   separated, or %NULL when nothing outward is known
 * @opened_at: when the delivery was handed over, in microseconds
 * @redelivered: set by clawt_mailbox_turn_recover(): %TRUE when the
 *   items went back into the queue
 * @reason: (nullable): set by clawt_mailbox_turn_recover() when they did
 *   not: why the turn ends as interrupted instead
 * @from: (nullable): who sent the first item, if it is still queued
 * @body: (nullable): the first item's body, if it is still queued
 * @cli_session: (nullable): the CLI session the turn ran in, as its
 *   agent reported it (clawt_mailbox_turn_set_cli_session()), or %NULL
 *   when it never said.  Since VENTURE #230
 * @resumed: set by clawt_mailbox_turn_recover_full(): %TRUE when the
 *   turn is to be resumed in @cli_session rather than handed back.  The
 *   items stay where they are and the caller posts the note that carries
 *   the turn on.  Since VENTURE #230
 * @resumed_with: set by clawt_mailbox_turn_recover_full(): the id of the
 *   record that resumes this one's CLI session for it, when an older
 *   open record of the same room already resumes the same session, or 0.
 *   Its items stay where they are, it gets no note of its own, and the
 *   carrying record's note quotes what it carried.  Since VENTURE #456
 * @left: (nullable) (array zero-terminated=1): the items that were not
 *   handed back although the turn may have been, or %NULL.  @reason says
 *   why, and @from and @body are then of the first of them.  Since
 *   VENTURE #1155
 *
 * One delivery an agent was handed and had not finished, as the
 * mailbox remembers it across a restart.
 */
typedef struct {
	gint64    id;
	gchar    *room;
	gchar   **items;
	guint     replays;
	gchar    *outward;
	gint64    opened_at;
	gboolean  redelivered;
	gchar    *reason;
	gchar    *from;
	gchar    *body;
	gchar    *cli_session;
	gboolean  resumed;
	gint64    resumed_with;
	gchar   **left;
} ClawtTurnRecord;

/**
 * clawt_turn_record_free: (skip)
 * @record: (nullable): a #ClawtTurnRecord
 *
 * Frees @record.
 */
void clawt_turn_record_free(ClawtTurnRecord *record);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtTurnRecord, clawt_turn_record_free)

/**
 * clawt_mailbox_turn_open:
 * @self: a #ClawtMailbox
 * @room_id: (nullable): the room the delivery went into
 * @item_ids: (array zero-terminated=1): the items it carried
 * @replays: how many times they had already been handed back
 * @error: return location for a #GError
 *
 * Records a delivery an agent has just been handed, before it has
 * started -- or finished -- the turn it sets up.
 *
 * The queue forgets a delivery once it is acknowledged at the socket,
 * and libreclaw's own queue is in memory, so without this a process
 * that died mid-turn took the turn with it and nothing knew to say so.
 * The record is closed when the turn ends (clawt_mailbox_turn_close())
 * and read back on the next start (clawt_mailbox_turn_recover()).  The
 * items it names are kept from the acknowledged-item sweep while it is
 * open, so they can be handed back.
 *
 * Returns: the record's id, or 0 on failure
 */
gint64 clawt_mailbox_turn_open(ClawtMailbox        *self,
                               const gchar         *room_id,
                               const gchar * const *item_ids,
                               guint                replays,
                               GError             **error);

/**
 * clawt_mailbox_turn_mark_outward:
 * @self: a #ClawtMailbox
 * @turn: a record from clawt_mailbox_turn_open()
 * @what: a short label for what the turn did outside the fleet
 * @error: return location for a #GError
 *
 * Marks an open turn as having acted outward -- sent something to a
 * person, written through a connector, run a command on a machine that
 * is not a sandbox.  A marked turn is never rerun after a restart,
 * because the rerun would do it twice; it ends as interrupted instead.
 * Each label is kept once.
 *
 * Returns: %TRUE if the record was marked
 */
gboolean clawt_mailbox_turn_mark_outward(ClawtMailbox  *self,
                                         gint64         turn,
                                         const gchar   *what,
                                         GError       **error);

/**
 * clawt_mailbox_turn_close:
 * @self: a #ClawtMailbox
 * @turn: a record from clawt_mailbox_turn_open()
 * @error: return location for a #GError
 *
 * Forgets a turn that ended normally.
 *
 * Returns: %TRUE on success, including a record already gone
 */
gboolean clawt_mailbox_turn_close(ClawtMailbox  *self,
                                  gint64         turn,
                                  GError       **error);

/**
 * clawt_mailbox_turn_join:
 * @self: a #ClawtMailbox
 * @into: the record of the turn that took a steered message
 * @from: the steered message's own record
 * @error: return location for a #GError
 *
 * Moves @from's items onto @into and forgets @from, in one transaction.
 * A steered message never starts a turn of its own: its words are part
 * of the turn @into records.  Joined, a restart that cut that turn hands
 * every item back as one turn, or ends it as interrupted, and never
 * reruns the steered words alone after the turn that already read them.
 * @into keeps the higher replay count and gains @from's outward marks.
 *
 * When @into is gone -- a rescue handed the running turn back, or it
 * closed -- @from is closed instead: its items would otherwise sit on a
 * record nothing closes or recovers.
 *
 * Returns: %TRUE on success, including @from already gone
 *
 * Since: 0.28.0
 */
gboolean clawt_mailbox_turn_join(ClawtMailbox  *self,
                                 gint64         into,
                                 gint64         from,
                                 GError       **error);

/**
 * clawt_mailbox_turn_list_open: (skip)
 * @self: a #ClawtMailbox
 *
 * Returns: (transfer full) (element-type ClawtTurnRecord): every open
 *   turn record, oldest first
 */
GPtrArray *clawt_mailbox_turn_list_open(ClawtMailbox *self);

/**
 * clawt_mailbox_turn_count_open:
 * @self: a #ClawtMailbox
 *
 * Returns: how many turn records are open
 */
guint clawt_mailbox_turn_count_open(ClawtMailbox *self);

/**
 * ClawtTurnVetoFunc: (skip)
 * @mailbox: the mailbox being recovered
 * @record: a turn about to be handed back
 * @user_data: as supplied
 *
 * A last word on a turn clawt_mailbox_turn_recover() would rerun, for a
 * reason only the caller knows -- the task it belonged to has already
 * been failed, say.
 *
 * Returns: (transfer none) (nullable): why it must not be rerun, or
 *   %NULL to let it be
 */
typedef const gchar *(*ClawtTurnVetoFunc)(ClawtMailbox    *mailbox,
                                          ClawtTurnRecord *record,
                                          gpointer         user_data);

/**
 * clawt_mailbox_turn_recover: (skip)
 * @self: a #ClawtMailbox
 * @replay: %FALSE to end every open turn as interrupted, for a stop
 *   somebody asked for
 * @reason: (nullable): why, when @replay is %FALSE
 * @veto: (nullable) (scope call): asked about each turn that would be
 *   handed back
 * @veto_data: data for @veto
 * @error: return location for a #GError
 *
 * Settles every open turn record, once, after the process that held
 * them has gone.
 *
 * A turn is handed back -- its items returned to the queue with their
 * replay count raised -- only when nothing outward is known of it, it
 * was not itself a rerun, and its items are still there.  Every other
 * turn ends as interrupted, with @reason set on its record for the
 * notice the caller posts.  Either way the record is deleted in the
 * same transaction, so no turn is handed back twice however many
 * restarts follow.
 *
 * Returns: (transfer full) (element-type ClawtTurnRecord) (nullable):
 *   the settled records, with @redelivered or @reason filled in, or
 *   %NULL on failure
 */
GPtrArray *clawt_mailbox_turn_recover(ClawtMailbox       *self,
                                      gboolean            replay,
                                      const gchar        *reason,
                                      ClawtTurnVetoFunc   veto,
                                      gpointer            veto_data,
                                      GError            **error);

/**
 * clawt_mailbox_turn_recover_full: (skip)
 * @self: a #ClawtMailbox
 * @replay: as for clawt_mailbox_turn_recover()
 * @resume: %TRUE to resume a turn that would be handed back, when its
 *   record names the CLI session it ran in
 * @reason: (nullable): as for clawt_mailbox_turn_recover()
 * @veto: (nullable) (scope call): as for clawt_mailbox_turn_recover()
 * @veto_data: data for @veto
 * @error: return location for a #GError
 *
 * clawt_mailbox_turn_recover(), with one more outcome (VENTURE #230).
 * A turn that passes every test a hand-back does -- nothing outward, not
 * itself a rerun, items still there, no veto -- and whose record has a
 * @cli_session is marked @resumed instead of handed back: its items are
 * left as they are, because the session already holds them, and the
 * caller carries the turn on with a short note.  A resumed turn is
 * decided once, like a hand-back: the record goes in the same
 * transaction.
 *
 * Returns: (transfer full) (element-type ClawtTurnRecord) (nullable):
 *   the settled records, or %NULL on failure
 */
GPtrArray *clawt_mailbox_turn_recover_full(ClawtMailbox       *self,
                                           gboolean            replay,
                                           gboolean            resume,
                                           const gchar        *reason,
                                           ClawtTurnVetoFunc   veto,
                                           gpointer            veto_data,
                                           GError            **error);

/**
 * clawt_mailbox_turn_set_cli_session:
 * @self: a #ClawtMailbox
 * @room_id: the room the turn runs in
 * @cli_session: the CLI session id the agent reported for it
 * @error: return location for a #GError
 *
 * Records @cli_session on every open turn record in @room_id
 * (VENTURE #230), so a restart that cuts the turn can resume that
 * session.  Records that already name it are left alone.
 *
 * Safe to call from any thread.  It writes the mailbox's in-memory copy
 * (VENTURE #361), whose connection serializes callers, and the store
 * writer carries it to the file after every write before it.  A mailbox
 * with no file (an in-memory one) records nothing and returns %TRUE.
 *
 * Returns: %TRUE when the statement ran
 */
gboolean clawt_mailbox_turn_set_cli_session(ClawtMailbox  *self,
                                            const gchar   *room_id,
                                            const gchar   *cli_session,
                                            GError       **error);

/**
 * clawt_mailbox_turn_set_cli_session_async:
 * @self: a #ClawtMailbox
 * @room_id: the room the turn runs in
 * @cli_session: the CLI session id the agent reported for it
 * @callback: (nullable) (scope async): called on the thread-default
 *   main context of the caller when the write has landed
 * @user_data: data for @callback
 *
 * clawt_mailbox_turn_set_cli_session() on a worker thread.  A failure is
 * logged and otherwise ignored: the cost of a missing session id is that
 * a restart hands the turn back instead of resuming it.
 */
void clawt_mailbox_turn_set_cli_session_async(ClawtMailbox        *self,
                                              const gchar         *room_id,
                                              const gchar         *cli_session,
                                              GAsyncReadyCallback  callback,
                                              gpointer             user_data);

/**
 * clawt_mailbox_turn_set_cli_session_finish:
 * @self: a #ClawtMailbox
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the write landed
 */
gboolean clawt_mailbox_turn_set_cli_session_finish(ClawtMailbox  *self,
                                                   GAsyncResult  *result,
                                                   GError       **error);

/**
 * clawt_mailbox_turn_hand_back_full:
 * @self: a #ClawtMailbox
 * @room_id: (nullable): the room, when @turn is 0
 * @turn: the running turn's record (clawt_agent_get_turn_record_in()),
 *   or 0 for the newest open record in @room_id
 * @model: (nullable): as for clawt_mailbox_turn_hand_back()
 * @error: return location for a #GError
 *
 * clawt_mailbox_turn_hand_back() for a named record.  A delivery waiting
 * to hear whether it was steered (agents.steer) has an open record of its
 * own, newer than the running turn's, so "the newest in the room" can be
 * the wrong one; the agent knows which record its running turn holds.
 * Items a steered delivery joined to the turn are handed back with it,
 * and libreclaw's steer journal keeps them from running twice.
 *
 * Returns: how many items went back to the queue, 0 on refusal
 *
 * Since: 0.28.0
 */
guint clawt_mailbox_turn_hand_back_full(ClawtMailbox  *self,
                                        const gchar   *room_id,
                                        gint64         turn,
                                        const gchar   *model,
                                        GError       **error);

/**
 * clawt_mailbox_turn_return_untaken:
 * @self: a #ClawtMailbox
 * @turn: the record of a delivery the agent never started a turn on
 * @error: return location for a #GError
 *
 * Puts the items of @turn back in the queue, as they were queued, for a
 * delivery the agent's link lost before the agent took it (VENTURE
 * #429): the frame reached the socket, so the items were acknowledged,
 * and the connection went before libreclaw read it.  Not a crash rerun
 * and not a person's retry: the replay count and the item's per-turn
 * model are left as they were.
 *
 * Refused, with the reason, as clawt_mailbox_turn_hand_back_full() is:
 * a turn that acted outside the fleet, items no longer in the queue, or
 * no such open record.  The items and the record are one transaction.
 *
 * Returns: how many items went back, or 0 with @error set
 *
 * Since: 0.88.0
 */
guint clawt_mailbox_turn_return_untaken(ClawtMailbox  *self,
                                        gint64         turn,
                                        GError       **error);

/**
 * clawt_mailbox_turn_hand_back:
 * @self: a #ClawtMailbox
 * @room_id: the room whose running turn is handed back
 * @model: (nullable): the model the items run on when they are delivered
 *   again, or %NULL for the agent's own
 * @error: return location for a #GError
 *
 * Puts the items of @room_id's open turn back in the queue, now, for a
 * person who asked for the same message to run again -- the first-reply
 * rescue's "try another model".  Deliberately not a crash rerun: the
 * replay count is left as it was, so a later restart can still rerun
 * the turn once.
 *
 * Refused, with the reason, when the turn has already acted outside the
 * fleet (running it again could do that twice), when its items are no
 * longer in the queue, and when there is no open turn in @room_id.  The
 * items and the record are one transaction.
 *
 * Returns: how many items went back, or 0 with @error set
 */
guint clawt_mailbox_turn_hand_back(ClawtMailbox  *self,
                                   const gchar   *room_id,
                                   const gchar   *model,
                                   GError       **error);

G_END_DECLS
