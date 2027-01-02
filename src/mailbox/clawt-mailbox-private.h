/*
 * clawt-mailbox-private.h - A post confirmed only once it is on disk
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Private to the library: not in <clawtilla.h>, not scanned into the GIR.
 *
 * A mailbox with a file writes its in-memory copy first and the file
 * after, on the store writer (VENTURE #361).  That is fine for a lease
 * or an acknowledgement, whose loss in a crash is a redelivery, and not
 * for a post: a sender told "queued" has been promised the message
 * survives a crash.  So a post somebody is waiting to hear about is
 * *held* -- in the copy, counted, listed, but not leased -- until the
 * writer has committed it to the file, and only then confirmed.  A post
 * the file refused is taken out of the copy again, never having been
 * delivered, and the sender is told it failed.
 *
 * The router captures the posts a request makes
 * (clawt_mailbox_router_capture_begin()) and the daemon's request
 * dispatch holds the reply until every one of them has landed
 * (clawt-daemon.c, handle_request_posting()).
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>

#include "mailbox/clawt-mailbox.h"
#include "mailbox/clawt-mailbox-router.h"

G_BEGIN_DECLS

/*
 * How long a fresh session that is due waits for another channel of the
 * agent's, and its mail with it, before the mail goes to the old one.
 */
#define CLAWT_CHANNEL_WAIT_SECONDS 600

/*
 * clawt_mailbox_check_room:
 * @self: a #ClawtMailbox
 * @error: (out) (optional): the refusal a post would get
 *
 * Whether a post would be taken now, without making one or dropping
 * anything for it.  What the router asks before it records a message.
 *
 * Returns: %TRUE when it would
 */
gboolean clawt_mailbox_check_room(ClawtMailbox  *self,
                                  GError       **error);

/*
 * clawt_mailbox_has_key:
 * @self: a #ClawtMailbox
 * @key: an idempotency key
 *
 * Whether an item posted with @key is in the mailbox, whatever became of
 * it since: an acknowledged one stays for a day.  Asked of the copy in
 * memory, never of the file.
 *
 * Returns: %TRUE when one is
 */
gboolean clawt_mailbox_has_key(ClawtMailbox *self,
                               const gchar  *key);

/*
 * clawt_mailbox_purge_expired_into:
 * @self: a #ClawtMailbox
 * @removed: (nullable) (element-type ClawtMailboxItem): takes the items
 *
 * clawt_mailbox_purge_expired(), which also adds what it removed to
 * @removed, the oldest first.  They come from the statement that removes
 * them, so a mailbox with nothing expired is asked nothing more.
 *
 * Returns: how many were removed
 */
guint clawt_mailbox_purge_expired_into(ClawtMailbox *self,
                                       GPtrArray    *removed);

/*
 * ClawtTurnItemFate:
 * @CLAWT_TURN_ITEM_RETURNS: it goes back with its turn, which may as well
 *   be resumed in its CLI session
 * @CLAWT_TURN_ITEM_HANDED_BACK: it is handed over again, and its turn is not
 *   resumed: the session was at work that is over
 * @CLAWT_TURN_ITEM_STAYS: it is not handed over again
 *
 * What becomes of one item of a cut turn.
 */
typedef enum {
	CLAWT_TURN_ITEM_RETURNS,
	CLAWT_TURN_ITEM_HANDED_BACK,
	CLAWT_TURN_ITEM_STAYS
} ClawtTurnItemFate;

/*
 * ClawtTurnItemFunc:
 * @mailbox: the mailbox being recovered
 * @item: an item of a turn that is about to be handed back
 * @why: (out) (transfer none): why it stays, when it does
 * @user_data: as supplied
 *
 * Returns: what becomes of @item
 */
typedef ClawtTurnItemFate (*ClawtTurnItemFunc)(ClawtMailbox      *mailbox,
                                               ClawtMailboxItem  *item,
                                               const gchar      **why,
                                               gpointer           user_data);

/*
 * clawt_mailbox_turn_recover_items:
 * @self: a #ClawtMailbox
 * @replay: as for clawt_mailbox_turn_recover()
 * @reason: (nullable): as for clawt_mailbox_turn_recover()
 * @judge: asked about each item of a turn that would be handed back
 * @user_data: data for @judge
 * @error: return location for a #GError
 *
 * clawt_mailbox_turn_recover_full(), resuming, and deciding for each item
 * rather than for the turn (VENTURE #1155).  What stays is left where it is
 * (#ClawtTurnRecord.left) and the rest goes back to the queue; with nothing
 * to go back the turn ends as interrupted.
 *
 * The CLI session of a turn with an item that is anything but
 * %CLAWT_TURN_ITEM_RETURNS is resumed for no record: it holds the whole
 * delivery, so carrying it on would carry on the work that is over.  As
 * after a turn that acted outward, what goes back is handed back.
 *
 * Asked and written in the transaction that deletes the records.
 *
 * Returns: (transfer full) (element-type ClawtTurnRecord) (nullable): the
 *   settled records, or %NULL on failure
 */
GPtrArray *clawt_mailbox_turn_recover_items(ClawtMailbox       *self,
                                            gboolean            replay,
                                            const gchar        *reason,
                                            ClawtTurnItemFunc   judge,
                                            gpointer            user_data,
                                            GError            **error);

/*
 * clawt_mailbox_new_on_context:
 * @agent_id: the agent this belongs to
 * @db_path: where to keep the queue
 * @context: (nullable): the context its answers arrive on, or %NULL for
 *   the calling thread's
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_mailbox_new(), safe to call on a thread that is not the one
 * that will use the mailbox: the fleet's mailboxes are opened side by
 * side on worker threads while a daemon starts (VENTURE #718), and a
 * mailbox remembers the thread-default context it was made on.
 *
 * Returns: (transfer full) (nullable): the mailbox, or %NULL
 */
ClawtMailbox *clawt_mailbox_new_on_context(const gchar   *agent_id,
                                           const gchar   *db_path,
                                           GMainContext  *context,
                                           GError       **error);

/*
 * clawt_mailbox_post_held:
 * @self: a #ClawtMailbox
 * @item: (transfer none): the message
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_mailbox_post(), held until the file has it.  The item is in the
 * copy at once -- listed, counted in the depth, found by its idempotency
 * key -- but no lease takes it until the store writer has committed the
 * INSERT to the file.  Then "item-added" is emitted for it, as a plain
 * post emits it at once.  clawt_mailbox_landed_async() says when.
 *
 * A mailbox with no file (":memory:") has nothing to wait for: this is
 * clawt_mailbox_post().  A post answered from its idempotency key holds
 * nothing new; the item it names may itself still be held.
 *
 * Returns: (transfer full) (nullable): the item's id, or %NULL if it was
 *   refused
 */
gchar *clawt_mailbox_post_held(ClawtMailbox      *self,
                               ClawtMailboxItem  *item,
                               GError           **error);

/*
 * clawt_mailbox_landed_async:
 * @self: a #ClawtMailbox
 * @id: an item's id
 * @callback: (scope async): called on the caller's thread-default
 *   context once the item's post has reached the file, or failed to
 * @user_data: data for @callback
 *
 * Waits, without blocking, for a held post (clawt_mailbox_post_held())
 * to land.  An id that is not held -- posted plainly, landed already,
 * or never posted -- answers %TRUE straight away: there is nothing of it
 * still on its way.  Never blocks; the answer always comes back through
 * the main context, after the mailbox has released or rolled back the
 * item.
 */
void clawt_mailbox_landed_async(ClawtMailbox        *self,
                                const gchar         *id,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data);

/*
 * clawt_mailbox_landed_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError: set when the file refused the
 *   post, which is then no longer in the mailbox
 *
 * Returns: %TRUE when the post is on disk
 */
gboolean clawt_mailbox_landed_finish(GAsyncResult  *result,
                                     GError       **error);

/*
 * clawt_mailbox_is_held:
 * @self: a #ClawtMailbox
 * @id: an item's id
 *
 * Returns: whether @id is a post still waiting for the file
 */
gboolean clawt_mailbox_is_held(ClawtMailbox *self,
                               const gchar  *id);

/*
 * clawt_mailbox_test_fail_writes:
 * @self: a #ClawtMailbox with a file
 * @count: how many of the next file writes to refuse
 *
 * A test hook: the next @count write jobs for this mailbox's file fail
 * as a full disk would, before they touch it.
 */
void clawt_mailbox_test_fail_writes(ClawtMailbox *self,
                                    guint         count);

/*
 * clawt_mailbox_router_purge_expired:
 * @self: a #ClawtMailboxRouter
 * @mailbox: an agent's mailbox
 *
 * clawt_mailbox_purge_expired(), and tells each agent of this fleet whose
 * messages went unread with it, as the sweep does: once for @mailbox and
 * UTC day (VENTURE #1151).
 *
 * Returns: how many were removed
 */
guint clawt_mailbox_router_purge_expired(ClawtMailboxRouter *self,
                                         ClawtMailbox       *mailbox);

/*
 * clawt_mailbox_router_tell_cut:
 * @self: a #ClawtMailboxRouter
 * @agent_id: the agent whose turn was cut
 * @items: (element-type ClawtMailboxItem): what that turn was handed about
 *   tasks that have ended, which it is not handed again
 *
 * Tells each agent of this fleet that wrote one of @items, with the notice
 * of a message that was dropped when its task ended, and never with both
 * for one ending (VENTURE #1151).
 *
 * It sends, which drains mailboxes: not to be called halfway through
 * anything that reads them.
 */
void clawt_mailbox_router_tell_cut(ClawtMailboxRouter *self,
                                   const gchar        *agent_id,
                                   GPtrArray          *items);

/*
 * The idempotency key on the note that carries a resumed turn
 * (post_resume_note(), VENTURE #1161).  That note does not hold the
 * carrier's text, and the turn it opens names only the note, so a later
 * cut reads this key for the messages that were lost.  The items table
 * already has the column: resume:<id>[,<id>...]
 */
#define CLAWT_TURN_RESUME_OF_PREFIX "resume:"

/*
 * clawt_mailbox_router_tell_lost:
 * @self: a #ClawtMailboxRouter
 * @agent_id: the agent whose turn was cut
 * @records: (element-type ClawtTurnRecord): the turns that will not be
 *   run again because they had acted outside the fleet, or were already
 *   a rerun.  Not owned
 *
 * Tells each agent of this fleet that wrote a message of one of
 * @records, once for that turn and that sender (VENTURE #1161).  A
 * message about a task that has ended takes the notice
 * clawt_mailbox_router_tell_cut() sends, so the two are never both
 * queued.  One that has expired takes the expiry notice.  A resumed
 * turn's record holds only the resume note; the messages it carried are
 * read back from the note's idempotency key.
 *
 * It sends, which drains mailboxes: not to be called halfway through
 * anything that reads them, and only once every record is settled.
 */
void clawt_mailbox_router_tell_lost(ClawtMailboxRouter *self,
                                    const gchar        *agent_id,
                                    GPtrArray          *records);

/*
 * clawt_mailbox_router_item_is_over:
 * @item: a message to @agent_id
 * @task: the task it names
 * @agent_id: whose message it is
 *
 * Whether @item is, or belongs to, the work of @task, which was @agent_id's
 * and has ended (VENTURE #1155): its brief, a resumed turn of it, a notice
 * of the daemon's to go on with it (#CLAWT_MAILBOX_WORK_SUBJECT), and what
 * anybody but the daemon and the operator wrote to its assignee about it.
 *
 * Not what an agent is told of a task that it does not have -- a delegator
 * of its result.  Nor any other notice of the daemon's.  Nor the operator's
 * words, which the next drain queues without the task (VENTURE #493).
 *
 * Returns: %TRUE when @agent_id is not to be handed @item again
 */
gboolean clawt_mailbox_router_item_is_over(ClawtMailboxItem *item,
                                           ClawtTask        *task,
                                           const gchar      *agent_id);

/*
 * ClawtMailboxRouterCapture:
 *
 * The posts the router made while a capture was open: each one held
 * (clawt_mailbox_post_held()), with the mailbox and the member it went
 * to.
 */
typedef struct _ClawtMailboxRouterCapture ClawtMailboxRouterCapture;

/*
 * ClawtMailboxRouterLanded:
 * @error: (nullable): the first post the file refused, or %NULL when
 *   every post is on disk
 * @user_data: as supplied
 *
 * Called once, on the main context, when every captured post has landed.
 */
typedef void (*ClawtMailboxRouterLanded)(const GError *error,
                                         gpointer      user_data);

/*
 * clawt_mailbox_router_capture_begin:
 * @self: a #ClawtMailboxRouter
 *
 * From now until clawt_mailbox_router_capture_end(), every post the
 * router makes is held until its file has it, and remembered.  Captures
 * nest: the inner one takes only the posts made inside it.
 *
 * Returns: (transfer full): the capture, to end
 */
ClawtMailboxRouterCapture *
clawt_mailbox_router_capture_begin(ClawtMailboxRouter *self);

/*
 * clawt_mailbox_router_capture_end:
 * @self: a #ClawtMailboxRouter
 * @capture: (transfer full): from clawt_mailbox_router_capture_begin()
 *
 * Stops capturing.
 *
 * Returns: (transfer full) (nullable): the capture, or %NULL (freed)
 *   when it held no post
 */
ClawtMailboxRouterCapture *
clawt_mailbox_router_capture_end(ClawtMailboxRouter        *self,
                                 ClawtMailboxRouterCapture *capture);

/*
 * clawt_mailbox_router_capture_wait:
 * @self: a #ClawtMailboxRouter
 * @capture: (transfer full): an ended capture
 * @landed: (nullable): told when every post has landed
 * @user_data: data for @landed
 * @destroy: (nullable): frees @user_data after @landed
 *
 * Waits, without blocking, for each captured post to reach its file.
 * As each lands its member's queue is drained, since the delivery the
 * router tried at the post found it held.
 */
void clawt_mailbox_router_capture_wait(ClawtMailboxRouter        *self,
                                       ClawtMailboxRouterCapture *capture,
                                       ClawtMailboxRouterLanded   landed,
                                       gpointer                   user_data,
                                       GDestroyNotify             destroy);

/*
 * clawt_mailbox_router_capture_merge:
 * @into: (transfer full) (nullable): an ended capture
 * @from: (transfer full) (nullable): another ended capture
 *
 * One capture holding both sets of posts, for an answer that waits on
 * posts made at different times (a delegation's checkouts).
 *
 * Returns: (transfer full) (nullable): the merged capture
 */
ClawtMailboxRouterCapture *
clawt_mailbox_router_capture_merge(ClawtMailboxRouterCapture *into,
                                   ClawtMailboxRouterCapture *from);

/*
 * clawt_mailbox_router_capture_free:
 * @capture: (nullable): a capture
 */
void clawt_mailbox_router_capture_free(ClawtMailboxRouterCapture *capture);

G_END_DECLS
