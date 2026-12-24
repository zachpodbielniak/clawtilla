/*
 * clawt-trigger-store.h - What a trigger has been sent, and what came of it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Two jobs, and they are the same job: remembering deliveries.
 *
 * *Deduplication.* Every forge retries. A delivery already accepted must
 * not run twice however many times it arrives, so the sender's own
 * delivery id is the key -- and the duplicate check happens before the
 * pending-run cap, so a retry of accepted work stays idempotent even
 * when the queue is full. Only new work consumes a slot.
 *
 * *Receipts.* "Nothing happened" has four causes -- the endpoint is
 * wrong, the secret is wrong, the event was filtered out, or the run
 * failed -- and without a record they are indistinguishable from each
 * other and from a forge that never called. A receipt per delivery is
 * what makes `clawtilla trigger deliveries` an answer.
 *
 * It also holds the endpoint and the verification handshake, because
 * those are state rather than configuration: writing them into
 * clawtilla.yaml would rewrite somebody's file on the first delivery,
 * and a file that rewrites itself is one people stop keeping in git.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "clawt-enums.h"
#include "clawt-types.h"
#include "trigger/clawt-trigger-event.h"

G_BEGIN_DECLS

/**
 * clawt_trigger_store_claim_batch:
 * @self: durable store
 * @trigger_id: trigger id
 * @event: normalized snapshot for the parent receipt
 * @key: (nullable): parent deduplication key, or NULL for a fresh batch
 * @recipients: (array zero-terminated=1): unique recipient ids
 * @limit: maximum total unfinished recipient runs
 * @error: (out) (optional): error location
 *
 * Atomically reserves all recipients and capacity before side effects. The
 * primary row retains @key; child rows link to it and each carry an agent id.
 * Returns: (transfer full) (array zero-terminated=1) (nullable): reserved keys
 */
gchar **clawt_trigger_store_claim_batch(ClawtTriggerStore *self,
    const gchar *trigger_id, ClawtTriggerEvent *event, const gchar *key,
    const gchar * const *recipients, guint limit, GError **error);

/**
 * clawt_trigger_store_read_event:
 * @self: the store
 * @trigger_id: owning trigger
 * @receipt: (inout): receipt number, or zero for latest replayable event
 * @error: (out) (optional): error location
 *
 * Read the authenticated normalized snapshot. Old receipts without a
 * snapshot are refused, rather than reconstructed from incomplete fields.
 *
 * Returns: (transfer full) (nullable): persisted event
 */
ClawtTriggerEvent *clawt_trigger_store_read_event(ClawtTriggerStore *self,
    const gchar *trigger_id, gint64 *receipt, GError **error);

/**
 * clawt_trigger_store_claim_replay:
 * @self: the store
 * @trigger_id: owning trigger
 * @key: stable replay idempotency key
 * @error: (out) (optional): error location
 *
 * Reserve a replay before performing side effects. Reservations survive
 * restart; duplicate keys fail without running anything.
 *
 * Returns: whether the caller owns this replay
 */
gboolean clawt_trigger_store_claim_replay(ClawtTriggerStore *self,
    const gchar *trigger_id, const gchar *key, GError **error);

/**
 * clawt_trigger_store_finish_replay:
 * @self: the store
 * @trigger_id: owning trigger
 * @key: reserved key
 * @task_id: (nullable): started task, or NULL on failure
 * @detail: (nullable): result explanation
 * @error: (out) (optional): error location
 *
 * Record the result without removing the durable reservation.
 *
 * Returns: whether the result was saved
 */
gboolean clawt_trigger_store_finish_replay(ClawtTriggerStore *self,
    const gchar *trigger_id, const gchar *key, const gchar *task_id,
    const gchar *detail, GError **error);

/**
 * clawt_trigger_store_finish_post:
 * @self: the store
 * @trigger_id: owning trigger
 * @key: a key reserved with clawt_trigger_store_claim_replay()
 * @detail: (nullable): result explanation
 * @error: (out) (optional): error location
 *
 * Records a reserved replay as posted rather than run: a `mode: post`
 * trigger's replay writes into its room and starts no task, and leaving
 * the reservation reading "failed" would report a success as the
 * opposite.
 *
 * Returns: whether the result was saved
 */
gboolean clawt_trigger_store_finish_post(ClawtTriggerStore *self,
    const gchar *trigger_id, const gchar *key, const gchar *detail,
    GError **error);

/**
 * CLAWT_TRIGGER_REFUSALS_KEPT:
 *
 * How many refusal receipts one trigger keeps a minute.  Refusals do not
 * count against the delivery rate, so this is what bounds them (since
 * 0.96.0).
 */
#define CLAWT_TRIGGER_REFUSALS_KEPT (60)

/**
 * ClawtDeliveryOutcome:
 * @CLAWT_DELIVERY_RAN: it started a run
 * @CLAWT_DELIVERY_DUPLICATE: the same delivery id had been seen before
 * @CLAWT_DELIVERY_IGNORED: it was outside the event list or the filters
 * @CLAWT_DELIVERY_CAPTURED: it was the handshake delivery, held to be shown
 * @CLAWT_DELIVERY_REFUSED: it did not authenticate, or was too large
 * @CLAWT_DELIVERY_FAILED: it should have run and could not
 * @CLAWT_DELIVERY_DROPPED: the trigger already had `max_pending` runs
 *   unfinished, so it was answered 429 and not taken
 * @CLAWT_DELIVERY_POSTED: a `mode: post` trigger wrote it into its room,
 *   and nothing ran
 *
 * What became of one delivery.
 *
 * Five of the six are not errors, which is the point of recording them:
 * a forge that retries a delivery clawtilla deliberately ignored will
 * keep retrying it if it is told anything other than "received".
 */
typedef enum {
    CLAWT_DELIVERY_RAN = 0,
    CLAWT_DELIVERY_DUPLICATE,
    CLAWT_DELIVERY_IGNORED,
    CLAWT_DELIVERY_CAPTURED,
    CLAWT_DELIVERY_REFUSED,
    CLAWT_DELIVERY_FAILED,
    CLAWT_DELIVERY_DROPPED,
    CLAWT_DELIVERY_POSTED
} ClawtDeliveryOutcome;

GType clawt_delivery_outcome_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_DELIVERY_OUTCOME (clawt_delivery_outcome_get_type())

#define CLAWT_TYPE_TRIGGER_STORE (clawt_trigger_store_get_type())

G_DECLARE_FINAL_TYPE(ClawtTriggerStore, clawt_trigger_store,
                     CLAWT, TRIGGER_STORE, GObject)

/**
 * clawt_trigger_store_new:
 * @path: where the database lives
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the store
 */
ClawtTriggerStore *clawt_trigger_store_new(const gchar  *path,
                                           GError      **error);

/**
 * clawt_trigger_store_endpoint_for:
 * @self: a #ClawtTriggerStore
 * @trigger_id: which trigger
 * @create: whether to mint one if there is none
 * @error: (out) (optional): return location for a #GError
 *
 * The endpoint id this trigger answers on.
 *
 * Minted once and then stable: a trigger whose address changed every
 * time the daemon restarted would have to be re-registered with the
 * forge every time, and the symptom would be deliveries that stop
 * arriving with nothing anywhere saying why.
 *
 * Returns: (transfer full) (nullable): the endpoint id
 */
gchar *clawt_trigger_store_endpoint_for(ClawtTriggerStore  *self,
                                        const gchar        *trigger_id,
                                        gboolean            create,
                                        GError            **error);

/**
 * clawt_trigger_store_trigger_for_endpoint:
 * @self: a #ClawtTriggerStore
 * @endpoint: the endpoint id from the request path
 *
 * Which trigger answers on @endpoint.
 *
 * Returns: (transfer full) (nullable): the trigger id
 */
gchar *clawt_trigger_store_trigger_for_endpoint(ClawtTriggerStore *self,
                                                const gchar       *endpoint);

/**
 * clawt_trigger_store_rotate_endpoint:
 * @self: a #ClawtTriggerStore
 * @trigger_id: which trigger
 * @error: (out) (optional): return location for a #GError
 *
 * Gives the trigger a new address and forgets the old one at once.
 *
 * Returns: (transfer full) (nullable): the new endpoint id
 */
gchar *clawt_trigger_store_rotate_endpoint(ClawtTriggerStore  *self,
                                           const gchar        *trigger_id,
                                           GError            **error);

/**
 * clawt_trigger_store_is_pending_verification:
 * @self: a #ClawtTriggerStore
 * @trigger_id: which trigger
 *
 * Whether this trigger is still waiting for its first delivery.
 *
 * A new trigger starts unverified and the first delivery that
 * authenticates is *captured and shown* rather than run, so somebody can
 * see what the caller actually sends before an agent acts on it.
 *
 * Returns: %TRUE if the handshake has not happened
 */
gboolean clawt_trigger_store_is_pending_verification(ClawtTriggerStore *self,
                                                     const gchar *trigger_id);

/**
 * clawt_trigger_store_capture:
 * @self: a #ClawtTriggerStore
 * @trigger_id: which trigger
 * @event: the delivery to hold
 * @error: (out) (optional): return location for a #GError
 *
 * Records the handshake delivery and clears the pending flag.
 *
 * Returns: %TRUE if it was recorded
 */
gboolean clawt_trigger_store_capture(ClawtTriggerStore  *self,
                                     const gchar        *trigger_id,
                                     ClawtTriggerEvent  *event,
                                     GError            **error);

/**
 * clawt_trigger_store_get_capture:
 * @self: a #ClawtTriggerStore
 * @trigger_id: which trigger
 *
 * The body of the handshake delivery, for somebody to look at.
 *
 * Returns: (transfer full) (nullable): the captured payload
 */
gchar *clawt_trigger_store_get_capture(ClawtTriggerStore *self,
                                       const gchar       *trigger_id);

/**
 * clawt_trigger_store_reset_verification:
 * @self: a #ClawtTriggerStore
 * @trigger_id: which trigger
 *
 * Puts the trigger back to waiting for its first delivery.
 */
void clawt_trigger_store_reset_verification(ClawtTriggerStore *self,
                                            const gchar       *trigger_id);

/**
 * clawt_trigger_store_restore_endpoint:
 * @self: a #ClawtTriggerStore
 * @trigger_id: which trigger
 * @endpoint: the address it had
 * @verified: whether its first delivery had arrived
 * @capture: (nullable): that delivery's body
 *
 * Puts back what clawt_trigger_store_rotate_endpoint() replaced, for a
 * rotation that could not be saved.
 *
 * Returns: %TRUE when it is back
 *
 * Since: 0.102.0
 */
gboolean clawt_trigger_store_restore_endpoint(ClawtTriggerStore *self,
                                              const gchar       *trigger_id,
                                              const gchar       *endpoint,
                                              gboolean           verified,
                                              const gchar       *capture);

/**
 * clawt_trigger_store_forget_endpoint:
 * @self: a #ClawtTriggerStore
 * @trigger_id: a trigger that has been removed
 *
 * Forgets the trigger's address, its handshake and the captured body, so
 * a trigger added later under the same id gets an address of its own and
 * is unverified like any new one.  Its receipts stay.
 *
 * Since: 0.102.0
 */
void clawt_trigger_store_forget_endpoint(ClawtTriggerStore *self,
                                         const gchar       *trigger_id);

/**
 * clawt_trigger_store_seen_delivery:
 * @self: a #ClawtTriggerStore
 * @trigger_id: which trigger
 * @delivery_id: (nullable): the sender's id for this delivery
 *
 * Whether this exact delivery has been dealt with before.
 *
 * A %NULL or empty @delivery_id is never a duplicate: a sender that
 * gives no id has told us nothing about whether this is a retry, and
 * treating "we cannot tell" as "already done" would drop real work.
 *
 * Returns: %TRUE if it has been seen
 */
gboolean clawt_trigger_store_seen_delivery(ClawtTriggerStore *self,
                                           const gchar       *trigger_id,
                                           const gchar       *delivery_id);

/**
 * clawt_trigger_store_record:
 * @self: a #ClawtTriggerStore
 * @trigger_id: which trigger
 * @event: (nullable): the delivery, when it got far enough to be one
 * @outcome: what became of it
 * @detail: (nullable): a sentence for a person
 * @task_id: (nullable): the run it started
 *
 * Writes one receipt.
 */
void clawt_trigger_store_record(ClawtTriggerStore    *self,
                                const gchar          *trigger_id,
                                ClawtTriggerEvent    *event,
                                ClawtDeliveryOutcome  outcome,
                                const gchar          *detail,
                                const gchar          *task_id);

/**
 * clawt_trigger_store_record_unkeyed:
 * @self: a #ClawtTriggerStore
 * @trigger_id: which trigger
 * @event: (nullable): the delivery
 * @outcome: what became of it
 * @detail: (nullable): a sentence for a person
 *
 * Writes a receipt that does *not* take the delivery's id.
 *
 * For an answer that asks the sender to come back: a delivery dropped
 * because the trigger was at its cap, or refused because the trigger's
 * own configuration cannot be acted on.  Keyed, the receipt would make
 * the retry a duplicate, and the work the 429 or 503 promised could
 * happen later would never happen at all.  The sender's id is put in
 * the detail instead, so the receipt still names which delivery it was.
 */
void clawt_trigger_store_record_unkeyed(ClawtTriggerStore    *self,
                                        const gchar          *trigger_id,
                                        ClawtTriggerEvent    *event,
                                        ClawtDeliveryOutcome  outcome,
                                        const gchar          *detail);

/**
 * clawt_trigger_store_list_deliveries:
 * @self: a #ClawtTriggerStore
 * @trigger_id: (nullable): one trigger, or %NULL for every one
 * @limit: how many at most
 *
 * The receipts, newest first.
 *
 * Returns: (transfer full) (element-type GHashTable): one string table
 *   per delivery
 */
GPtrArray *clawt_trigger_store_list_deliveries(ClawtTriggerStore *self,
                                               const gchar       *trigger_id,
                                               guint              limit);

/**
 * clawt_trigger_store_count_unfinished:
 * @self: a #ClawtTriggerStore
 * @trigger_id: which trigger
 *
 * How many runs this trigger has started that nothing has finished.
 *
 * Returns: the count
 */
guint clawt_trigger_store_count_unfinished(ClawtTriggerStore *self,
                                           const gchar       *trigger_id);

/**
 * clawt_trigger_store_finish:
 * @self: a #ClawtTriggerStore
 * @task_id: the run that ended
 *
 * Marks the receipt that started @task_id as finished.
 */
void clawt_trigger_store_finish(ClawtTriggerStore *self,
                                const gchar       *task_id);

/**
 * clawt_trigger_store_list_unfinished_tasks:
 * @self: a #ClawtTriggerStore
 *
 * Every task a receipt started that is not yet marked finished, once
 * each. For the daemon's start, to settle receipts whose run ended while
 * nothing was listening.
 *
 * Returns: (transfer full) (element-type utf8): the task ids
 */
GPtrArray *clawt_trigger_store_list_unfinished_tasks(ClawtTriggerStore *self);

/**
 * clawt_trigger_store_recent_count:
 * @self: a #ClawtTriggerStore
 * @trigger_id: which trigger
 * @within_seconds: how far back to look
 *
 * How many deliveries this trigger has taken lately, for the rate limit.
 *
 * Returns: the count
 */
guint clawt_trigger_store_recent_count(ClawtTriggerStore *self,
                                       const gchar       *trigger_id,
                                       gint64             within_seconds);

/**
 * clawt_trigger_store_prune:
 * @self: a #ClawtTriggerStore
 * @retain_seconds: how long a receipt is worth keeping
 *
 * Drops receipts older than @retain_seconds.
 *
 * Bounded on purpose: the dedup window is exactly as long as the
 * retention, so a forge that retries a week-old delivery after a prune
 * runs it again. That is the trade, and it is written down here rather
 * than discovered -- an unbounded table would be a database that grows
 * by one row per push for ever.
 */
void clawt_trigger_store_prune(ClawtTriggerStore *self,
                               gint64             retain_seconds);

/**
 * clawt_trigger_store_get_cursor:
 * @self: a #ClawtTriggerStore
 * @trigger_id: which trigger
 *
 * How far a pull-based catch-up has read the sender's feed.
 *
 * %NULL means it has never read it, which is different from having read
 * an empty one: the first read only finds where the feed ends.
 *
 * Returns: (transfer full) (nullable): the cursor
 */
gchar *clawt_trigger_store_get_cursor(ClawtTriggerStore *self,
                                      const gchar       *trigger_id);

/**
 * clawt_trigger_store_set_cursor:
 * @self: a #ClawtTriggerStore
 * @trigger_id: which trigger
 * @cursor: how far it has now read
 * @error: (out) (optional): return location for a #GError
 *
 * Saved only after every event up to it has been delivered or
 * deduplicated, so a crash between the two re-reads a page rather than
 * skipping one.
 *
 * Returns: %TRUE if it was written
 */
gboolean clawt_trigger_store_set_cursor(ClawtTriggerStore  *self,
                                        const gchar        *trigger_id,
                                        const gchar        *cursor,
                                        GError            **error);

G_END_DECLS
