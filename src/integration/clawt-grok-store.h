/*
 * clawt-grok-store.h - The Grok jobs that are owed an answer, on disk
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A job is a question asked of somebody else's machine, answered minutes
 * or hours later into a listener that has to still know what it asked.
 * Held in memory it would be the shape AGENTS.md calls "a stored
 * question with an in-memory asker": a daemon restarted between the POST
 * and the callback would answer the bot with a 404 and the agent with
 * silence.  So every job is a row, its token a digest, and the expiry
 * sweep reads the clock off the rows rather than off timers it lost.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "integration/clawt-grok.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_GROK_STORE (clawt_grok_store_get_type())

/**
 * ClawtGrokStore:
 *
 * The Grok jobs and the replies waiting for a bot, in one sqlite file.
 *
 * Thread-safe per call.  Each public function holds the store's lock
 * across the statement and the connection state read after it (the
 * change count, the inserted row id, the error text), so a worker and
 * the daemon thread may share one store.  A sequence of calls is not
 * one critical section: settle, update and accept decide a race in the
 * SQL, by refusing a row that is already settled, rather than by the
 * caller holding a lock across the calls.
 */
G_DECLARE_FINAL_TYPE(ClawtGrokStore, clawt_grok_store, CLAWT, GROK_STORE,
                     GObject)

/**
 * clawt_grok_store_new:
 * @path: the database file, created 0600 if absent
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the store
 */
ClawtGrokStore *clawt_grok_store_new(const gchar *path, GError **error);

/**
 * clawt_grok_store_arm_stop: (skip)
 * @self: a #ClawtGrokStore
 * @flag: (nullable): an atomic #gint, not owned
 *
 * A statement waiting on the database lock reads @flag from that wait.
 * Non-zero ends the wait and the statement returns without writing.
 * The pointer is not freed here.  %NULL is the plain five-second timeout.
 */
void clawt_grok_store_arm_stop(ClawtGrokStore *self, gint *flag);

/**
 * clawt_grok_store_add:
 * @self: a #ClawtGrokStore
 * @job: the job, with every field it will be known by
 * @token_digest: clawt_grok_token_digest() of its callback token
 * @error: (out) (optional): return location for a #GError
 *
 * Written before the POST is sent, so a bot that answers faster than the
 * POST's own reply arrives finds its job already here.
 *
 * Returns: %TRUE if it was written
 */
gboolean clawt_grok_store_add(ClawtGrokStore  *self,
                              ClawtGrokJob    *job,
                              const gchar     *token_digest,
                              GError         **error);

/**
 * clawt_grok_store_get:
 * @self: a #ClawtGrokStore
 * @id: the job
 *
 * Returns: (transfer full) (nullable): the job, or %NULL if there is none
 */
ClawtGrokJob *clawt_grok_store_get(ClawtGrokStore *self, const gchar *id);

/**
 * clawt_grok_store_check_token:
 * @self: a #ClawtGrokStore
 * @id: the job
 * @presented: (nullable): the token the caller sent
 *
 * Returns: %TRUE when @presented is this job's token
 */
gboolean clawt_grok_store_check_token(ClawtGrokStore *self,
                                      const gchar    *id,
                                      const gchar    *presented);

/**
 * clawt_grok_store_update:
 * @self: a #ClawtGrokStore
 * @job: the job, as it now is
 * @error: (out) (optional): return location for a #GError
 *
 * Writes state, run id, result, note and updated time.  The identity
 * fields -- bot, agent, room, task, token -- are fixed at add.  A job
 * that is already settled is left alone, so a note that lost the race
 * to a report or the sweep cannot put it back in flight.
 *
 * Returns: %TRUE if the row was changed.  %FALSE with
 *   %CLAWT_ERROR_NOT_FOUND when there is no such job, or
 *   %CLAWT_ERROR_AGENT_STATE when it is already settled.
 */
gboolean clawt_grok_store_update(ClawtGrokStore  *self,
                                 ClawtGrokJob    *job,
                                 GError         **error);

/**
 * clawt_grok_store_accept:
 * @self: a #ClawtGrokStore
 * @id: the job
 * @run_uuid: (nullable): the run Grok assigned
 * @now: microseconds
 * @error: (out) (optional): return location for a #GError
 *
 * Records that Grok accepted the POST.  One statement.  %CLAWT_GROK_JOB_SENT
 * becomes %CLAWT_GROK_JOB_ACCEPTED.  A job the bot has already moved
 * keeps that state and still gains the run id.  A settled job is left
 * alone: a late POST answer must not wind it back.
 *
 * Returns: (transfer full) (nullable): the job as it stands after the
 *   write, or %NULL when it is missing or already settled (@error says
 *   which)
 */
ClawtGrokJob *clawt_grok_store_accept(ClawtGrokStore *self,
                                      const gchar    *id,
                                      const gchar    *run_uuid,
                                      gint64          now,
                                      GError        **error);

/**
 * clawt_grok_store_settle:
 * @self: a #ClawtGrokStore
 * @id: the job
 * @state: a settled state
 * @text: (nullable): the result, the question, or why
 * @now: microseconds
 * @error: (out) (optional): return location for a #GError
 *
 * Settles the job if, and only if, it is not settled already -- one
 * statement, so two reports racing (the HTTP route and the MCP tool, or
 * a report and the expiry sweep) cannot both win.
 *
 * Returns: (transfer full) (nullable): the job as settled, or %NULL when
 *   it was already settled or does not exist (@error says which)
 */
ClawtGrokJob *clawt_grok_store_settle(ClawtGrokStore     *self,
                                      const gchar        *id,
                                      ClawtGrokJobState   state,
                                      const gchar        *text,
                                      gint64              now,
                                      GError            **error);

/**
 * clawt_grok_store_list:
 * @self: a #ClawtGrokStore
 * @bot: (nullable): one bot's jobs, or every bot's
 * @agent_id: (nullable): one agent's jobs, or every agent's
 * @open_only: only jobs not yet settled
 * @limit: how many at most, newest first
 *
 * Returns: (transfer full) (element-type ClawtGrokJob): the jobs
 */
GPtrArray *clawt_grok_store_list(ClawtGrokStore *self,
                                 const gchar    *bot,
                                 const gchar    *agent_id,
                                 gboolean        open_only,
                                 guint           limit);

/**
 * clawt_grok_store_due:
 * @self: a #ClawtGrokStore
 * @now: microseconds
 *
 * The open jobs whose deadline has passed.
 *
 * Returns: (transfer full) (element-type ClawtGrokJob): the jobs
 */
GPtrArray *clawt_grok_store_due(ClawtGrokStore *self, gint64 now);

/**
 * clawt_grok_store_prune:
 * @self: a #ClawtGrokStore
 * @before: microseconds; settled jobs last changed before it go, and
 *   replies written before it that their bot has read
 *
 * Returns: how many jobs were removed
 */
guint clawt_grok_store_prune(ClawtGrokStore *self, gint64 before);

/**
 * clawt_grok_store_rename_agent:
 * @self: a #ClawtGrokStore
 * @from: an agent's id before a rename
 * @to: its id after
 *
 * The jobs an agent asked for and what it said back to a bot, under its
 * new id, with the rooms they are answered in.
 *
 * Since: 0.103.1
 */
void clawt_grok_store_rename_agent(ClawtGrokStore *self,
                                   const gchar    *from,
                                   const gchar    *to);

/**
 * clawt_grok_store_remove:
 * @self: a #ClawtGrokStore
 * @id: the job
 *
 * Forgets a settled job -- the operator saying "I have seen it" to a
 * job that needs somebody.  An open job is refused: settle it first, so
 * the agent waiting on it is told, and a late report finds nothing.
 *
 * Returns: %TRUE if a settled job was removed
 */
gboolean clawt_grok_store_remove(ClawtGrokStore *self, const gchar *id);

/**
 * clawt_grok_store_add_reply:
 * @self: a #ClawtGrokStore
 * @bot: the bot the reply is for
 * @agent_id: the agent that wrote it
 * @room_id: the conversation
 * @body: what it said
 * @depth: the hop depth it travels at
 * @error: (out) (optional): return location for a #GError
 *
 * Keeps an agent's reply to a bot until the bot reads it.
 *
 * Returns: the reply's id, or 0 if it was not written
 */
gint64 clawt_grok_store_add_reply(ClawtGrokStore  *self,
                                  const gchar     *bot,
                                  const gchar     *agent_id,
                                  const gchar     *room_id,
                                  const gchar     *body,
                                  gint             depth,
                                  GError         **error);

/**
 * clawt_grok_store_mark_reply_read:
 * @self: a #ClawtGrokStore
 * @id: the reply
 *
 * Marks a reply delivered -- after a push Grok accepted.
 */
void clawt_grok_store_mark_reply_read(ClawtGrokStore *self, gint64 id);

/**
 * clawt_grok_store_take_replies:
 * @self: a #ClawtGrokStore
 * @bot: whose replies
 * @agent_id: (nullable): from one agent only
 * @limit: how many at most, oldest first
 *
 * The unread replies for @bot, marked read as they are handed over.
 *
 * Returns: (transfer full): `{id, agent, conversation, body, depth,
 *   created_at}` objects
 */
JsonArray *clawt_grok_store_take_replies(ClawtGrokStore *self,
                                         const gchar    *bot,
                                         const gchar    *agent_id,
                                         guint           limit);

G_END_DECLS
