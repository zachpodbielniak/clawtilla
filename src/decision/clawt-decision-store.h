/*
 * clawt-decision-store.h - Decisions that outlive the agent that asked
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

#include "decision/clawt-decision.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_DECISION_STORE (clawt_decision_store_get_type())

G_DECLARE_FINAL_TYPE(ClawtDecisionStore, clawt_decision_store, CLAWT,
                     DECISION_STORE, GObject)

/**
 * clawt_decision_store_new:
 * @path: where to keep them
 * @error: (out) (optional): return location for a #GError
 *
 * Durable, because a decision is worth less than nothing if it can be
 * lost: an agent that asked and got no answer carried on with its
 * default, and an operator who never saw the question has no way to
 * know that happened.  The mailbox is durable for the same reason one
 * layer along.
 *
 * Returns: (transfer full) (nullable): the store
 */
ClawtDecisionStore *clawt_decision_store_new(const gchar *path,
                                             GError     **error);

/**
 * clawt_decision_store_post:
 * @self: a #ClawtDecisionStore
 * @decision: (transfer none): the question
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the id it was stored under
 */
gchar *clawt_decision_store_post(ClawtDecisionStore *self,
                                 ClawtDecision      *decision,
                                 GError            **error);

/**
 * clawt_decision_store_list:
 * @self: a #ClawtDecisionStore
 * @open_only: %TRUE for the ones still waiting on somebody
 *
 * Ordered by urgency and then by age: an item whose deadline is close
 * comes first, because an inbox with no ordering is read top to bottom
 * until somebody gets bored and the one that stops being answerable
 * today would be as likely to be at the end as the start.
 *
 * Returns: (transfer full) (element-type ClawtDecision): the decisions
 */
GPtrArray *clawt_decision_store_list(ClawtDecisionStore *self,
                                     gboolean            open_only);

/**
 * clawt_decision_store_list_room:
 * @self: a #ClawtDecisionStore
 * @room: (nullable): a room id
 *
 * The decisions asked from @room, in any state, oldest first: the chat's
 * view of the same records the inbox lists.  Every open one, and the
 * newest %CLAWT_DECISION_PAGE of the rest -- a busy room asks thousands.  A %NULL or empty
 * @room matches nothing -- a decision nobody could place belongs to no
 * conversation, and listing those under every room would draw the same
 * question in all of them.
 *
 * Returns: (transfer full) (element-type ClawtDecision): the decisions
 */
GPtrArray *clawt_decision_store_list_room(ClawtDecisionStore *self,
                                          const gchar        *room);

/**
 * CLAWT_DECISION_PAGE:
 *
 * How many settled decisions a list holds when nobody said.
 */
#define CLAWT_DECISION_PAGE 200

/**
 * clawt_decision_store_list_settled:
 * @self: a #ClawtDecisionStore
 * @limit: at most this many, 0 for %CLAWT_DECISION_PAGE
 * @before: 0, or only those asked before this Unix time
 * @before_id: (nullable): with @before, only those after this one in the
 *   order below, so two asked in the same second are both listed
 *
 * The decisions that are no longer open, newest first: a page of a
 * history that only grows.
 *
 * Returns: (transfer full) (element-type ClawtDecision): the decisions
 */
GPtrArray *clawt_decision_store_list_settled(ClawtDecisionStore *self,
                                             guint               limit,
                                             gint64              before,
                                             const gchar        *before_id);

/**
 * clawt_decision_store_prune:
 * @self: a #ClawtDecisionStore
 * @before: a Unix time
 *
 * Deletes the decisions settled before @before.  One still open is never
 * deleted, however old: somebody is waiting on it.  At most a few
 * thousand at a time, because the store is on the daemon's loop; what is
 * left goes at the next call.
 *
 * Returns: how many
 */
guint clawt_decision_store_prune(ClawtDecisionStore *self, gint64 before);

/**
 * clawt_decision_store_get:
 * @self: a #ClawtDecisionStore
 * @id: which one
 *
 * Returns: (transfer full) (nullable): the decision
 */
ClawtDecision *clawt_decision_store_get(ClawtDecisionStore *self,
                                        const gchar        *id);

/**
 * clawt_decision_store_answer:
 * @self: a #ClawtDecisionStore
 * @id: which one
 * @answer: what the person chose
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the answered decision, so the
 *   caller can route it back to whoever asked without a second lookup
 */
ClawtDecision *clawt_decision_store_answer(ClawtDecisionStore *self,
                                           const gchar        *id,
                                           const gchar        *answer,
                                           GError            **error);

/**
 * clawt_decision_store_answer_as:
 * @self: a #ClawtDecisionStore
 * @id: the decision
 * @answer: the answer
 * @who: (nullable): the agent answering, or %NULL for the operator
 * @error: (out) (optional): why it was refused
 *
 * clawt_decision_store_answer(), recording who answered.  An agent
 * answers only a decision routed to it, which the caller checks; the
 * store refuses a second answer whoever gives it.
 *
 * Returns: (transfer full) (nullable): the settled decision
 */
ClawtDecision *clawt_decision_store_answer_as(ClawtDecisionStore *self,
                                              const gchar        *id,
                                              const gchar        *answer,
                                              const gchar        *who,
                                              GError            **error);

/**
 * clawt_decision_store_answer_from:
 * @self: a #ClawtDecisionStore
 * @id: which decision
 * @answer: what was answered
 * @via: (nullable): the surface, as for clawt_decision_store_answer_via()
 * @who: (nullable): the agent that answered, as for
 *   clawt_decision_store_answer_as(); %NULL is the operator
 * @error: (out) (optional): return location for a #GError
 *
 * An answer with both: one an agent gave with the command line in its
 * own shell.
 *
 * Returns: (transfer full) (nullable): the settled decision
 * Since: 0.101.0
 */
ClawtDecision *clawt_decision_store_answer_from(ClawtDecisionStore *self,
                                                const gchar        *id,
                                                const gchar        *answer,
                                                const gchar        *via,
                                                const gchar        *who,
                                                GError            **error);

/**
 * clawt_decision_store_answer_via:
 * @self: a #ClawtDecisionStore
 * @id: which one
 * @answer: what the person chose
 * @via: (nullable): where they chose it -- `chat`, `inbox` or `cli`
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_decision_store_answer(), recording which surface the answer came
 * from so both views can say how it was settled.  A decision that is no
 * longer open is refused with clawt_decision_refusal_text() as the
 * message: a stale press and the second press of a double tap are the
 * same thing, and both are told what already happened.
 *
 * Returns: (transfer full) (nullable): the answered decision
 */
ClawtDecision *clawt_decision_store_answer_via(ClawtDecisionStore *self,
                                               const gchar        *id,
                                               const gchar        *answer,
                                               const gchar        *via,
                                               GError            **error);

/**
 * clawt_decision_store_dismiss:
 * @self: a #ClawtDecisionStore
 * @id: which one
 * @error: (out) (optional): return location for a #GError
 *
 * Passes on an open decision.  One that is already settled -- answered,
 * defaulted, dismissed -- is refused with %CLAWT_ERROR_FAILED and the
 * sentence saying what did happen, the way a second answer is (since
 * 0.96.0).
 *
 * Returns: %TRUE if it was there and open, and is now dismissed
 */
gboolean clawt_decision_store_dismiss(ClawtDecisionStore *self,
                                      const gchar        *id,
                                      GError            **error);

/**
 * clawt_decision_store_delete:
 * @self: a #ClawtDecisionStore
 * @id: which one
 * @error: (out) (optional): return location for a #GError
 *
 * Removes the decision from the store altogether, whatever its state.
 * Dismissing keeps the record (it says the person passed); deleting is
 * for an entry nobody wants to see again -- a stale ask, one raised by
 * mistake. Settling an open one first (releasing a turn, a waiting
 * policy call) is the caller's job; this only forgets it.
 *
 * Returns: %TRUE if it was there and is now gone; %FALSE with
 *   %CLAWT_ERROR_NOT_FOUND when there was no such decision, or
 *   %CLAWT_ERROR_FAILED when the store could not be written
 */
gboolean clawt_decision_store_delete(ClawtDecisionStore *self,
                                     const gchar        *id,
                                     GError            **error);

/**
 * clawt_decision_store_settle_default:
 * @self: a #ClawtDecisionStore
 * @id: which one
 * @error: (out) (optional): return location for a #GError
 *
 * Settles an open decision with its own default, as
 * %CLAWT_DECISION_DEFAULTED: the work went the default's way and nobody
 * chose it. Answered and defaulted stay different states, because the
 * inbox exists to say which.
 *
 * Returns: (transfer full) (nullable): the settled decision, or %NULL when
 *   it is not there, already settled, or has no default
 */
ClawtDecision *clawt_decision_store_settle_default(ClawtDecisionStore *self,
                                                   const gchar        *id,
                                                   GError            **error);

/**
 * clawt_decision_store_rename_agent:
 * @self: a #ClawtDecisionStore
 * @from: the agent's id
 * @to: its new id
 * @error: (nullable): return location for a #GError
 *
 * Rewrites every decision that names @from -- who asked, whom it was put
 * to first, who answered -- and the direct room it was asked in, open and
 * settled alike, all or nothing.
 *
 * Returns: how many decisions changed, or -1 with @error set
 *
 * Since: 0.103.0
 */
gint clawt_decision_store_rename_agent(ClawtDecisionStore *self,
                                       const gchar        *from,
                                       const gchar        *to,
                                       GError            **error);

/**
 * clawt_decision_store_count_open:
 * @self: a #ClawtDecisionStore
 *
 * Returns: how many are still waiting on a person
 */
guint clawt_decision_store_count_open(ClawtDecisionStore *self);

/**
 * clawt_decision_store_checkpoint:
 * @self: a #ClawtDecisionStore
 *
 * Folds the write-ahead log into the file and empties it, so that what a
 * settled question no longer says is in neither.  It writes to the disk and
 * waits for it, which is for a daemon that starts or stops and not for one
 * that is running; for another program that has the file open it does not
 * wait longer than a fraction of a second.
 *
 * Returns: whether the log is empty now
 *
 * Since: 0.106.0
 */
gboolean clawt_decision_store_checkpoint(ClawtDecisionStore *self);

G_END_DECLS
