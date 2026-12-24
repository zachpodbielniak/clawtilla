/*
 * clawt-transcript-index.h - Searching every conversation the fleet had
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

#include "chat/clawt-message.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_TRANSCRIPT_HIT (clawt_transcript_hit_get_type())

/**
 * ClawtTranscriptHit:
 * @id: the message's id, so a caller can go and find it
 * @room_id: the room it was said in
 * @sender_id: who said it
 * @sender_name: (nullable): their display name at the time
 * @body: what was said, in full
 * @timestamp: unix seconds, which is what #ClawtMessage carries
 *
 * One message a search matched.
 *
 * A plain record with public fields, like #ClawtMemory: it is data, and
 * everything on it is read by whoever renders the result.
 *
 * @room_id and @sender_id are here because a hit has to be *filtered*
 * before it is shown.  A recall that returned the body without saying
 * where it came from could not be permission-checked by anything
 * downstream, and permission is the whole difficulty with searching
 * somebody else's conversations.
 */
typedef struct {
    gchar  *id;
    gchar  *room_id;
    gchar  *sender_id;
    gchar  *sender_name;
    gchar  *body;
    gint64  timestamp;
} ClawtTranscriptHit;

GType clawt_transcript_hit_get_type(void) G_GNUC_CONST;

/**
 * clawt_transcript_hit_copy:
 * @self: a #ClawtTranscriptHit
 *
 * Returns: (transfer full): a deep copy
 */
ClawtTranscriptHit *clawt_transcript_hit_copy(ClawtTranscriptHit *self);

/**
 * clawt_transcript_hit_free:
 * @self: (transfer full): a #ClawtTranscriptHit
 *
 * Frees it.
 */
void clawt_transcript_hit_free(ClawtTranscriptHit *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtTranscriptHit, clawt_transcript_hit_free)

#define CLAWT_TYPE_TRANSCRIPT_INDEX (clawt_transcript_index_get_type())

G_DECLARE_FINAL_TYPE(ClawtTranscriptIndex, clawt_transcript_index, CLAWT,
                     TRANSCRIPT_INDEX, GObject)

/**
 * clawt_transcript_index_new:
 * @path: the database file
 * @error: (out) (optional): return location for a #GError
 *
 * Opens, and creates, the fleet's searchable transcript.
 *
 * One database for the whole fleet rather than one per agent, unlike
 * #ClawtMemoryStore: a conversation belongs to a *room*, and the same
 * room holds several agents.  So isolation cannot be a property of the
 * file here, and every read takes the rooms the caller may see -- see
 * clawt_transcript_index_search().
 *
 * Returns: (transfer full) (nullable): the index, or %NULL on failure
 */
ClawtTranscriptIndex *clawt_transcript_index_new(const gchar  *path,
                                                 GError      **error);

/**
 * clawt_transcript_index_add:
 * @self: a #ClawtTranscriptIndex
 * @room_id: the room the message landed in
 * @message: (transfer none): the message
 * @error: (out) (optional): return location for a #GError
 *
 * Records one message.
 *
 * @room_id is passed rather than read off @message because the router
 * resolves an agent id into the direct room between two agents, and the
 * message still names the agent.  Indexing what the message says would
 * file half the fleet's conversations under a room that does not exist.
 *
 * Writing the same message twice replaces the first, so re-indexing a
 * transcript at start is idempotent rather than a way to make every
 * search return everything three times.
 *
 * Returns: %TRUE if it was recorded
 */
gboolean clawt_transcript_index_add(ClawtTranscriptIndex  *self,
                                    const gchar           *room_id,
                                    ClawtMessage          *message,
                                    GError               **error);

/**
 * clawt_transcript_index_add_queued:
 * @self: a #ClawtTranscriptIndex
 * @room_id: the room the message landed in
 * @message: (transfer none): the message; copied
 *
 * clawt_transcript_index_add(), run on the daemon's store writer instead
 * of the calling thread (VENTURE #416).  The router indexes every message
 * it records, on the daemon's main context, and the insert is SQLite on
 * the index's file -- two statements more where the full-text table
 * exists.
 *
 * Queued behind every store job pushed before it and run in order, so a
 * message is indexed after the one recorded before it.  A search made on
 * the calling thread before the writer gets there does not see the
 * message yet, so a search that must see what was just routed is queued
 * too: clawt_transcript_index_search_queued().  A failure is logged on
 * the writer: indexing never failed a send, and there is nobody waiting
 * for it.
 */
void clawt_transcript_index_add_queued(ClawtTranscriptIndex *self,
                                       const gchar          *room_id,
                                       ClawtMessage         *message);

/**
 * clawt_transcript_index_forget_agent:
 * @self: a #ClawtTranscriptIndex
 * @agent_id: an agent whose conversations are being deleted
 * @error: (nullable): return location for a #GError
 *
 * Deletes every message of the conversations that are @agent_id's own
 * (clawt_room_id_is_of_agent()), so what its transcripts said cannot be
 * recalled once they are gone.  SQLite on the calling thread: run it on
 * the store writer, behind the inserts already queued.
 *
 * Returns: %TRUE unless the index could not be written
 *
 * Since: 0.102.0
 */
gboolean clawt_transcript_index_forget_agent(ClawtTranscriptIndex  *self,
                                             const gchar           *agent_id,
                                             GError               **error);

/**
 * clawt_transcript_index_rename_agent:
 * @self: a #ClawtTranscriptIndex
 * @from: the agent's id
 * @to: the id it now has
 * @error: (nullable): return location for a #GError
 *
 * Files the messages of @from's conversations under the ids those rooms
 * have after a rename (clawt_room_id_rename_agent()), and those it sent in
 * them as sent by @to, as its transcripts are rewritten.  SQLite on the
 * calling thread: run it on the store writer, behind the inserts already
 * queued.
 *
 * Returns: %TRUE unless the index could not be written
 *
 * Since: 0.102.0
 */
gboolean clawt_transcript_index_rename_agent(ClawtTranscriptIndex  *self,
                                             const gchar           *from,
                                             const gchar           *to,
                                             GError               **error);

/**
 * clawt_transcript_index_forget_room_queued:
 * @self: a #ClawtTranscriptIndex
 * @room_id: a conversation that was deleted
 *
 * Deletes every message of @room_id, on the store writer.  A failure is
 * logged there.
 *
 * Since: 0.102.0
 */
void clawt_transcript_index_forget_room_queued(ClawtTranscriptIndex *self,
                                               const gchar          *room_id);

/**
 * ClawtTranscriptGatherFunc:
 * @room_ids: (element-type utf8): fill with the room of each message
 * @messages: (element-type ClawtMessage): fill with copies of the messages
 * @user_data: data passed to clawt_transcript_index_seed_queued()
 *
 * Collects what an unseeded index should be seeded with.  Runs on the
 * context given to clawt_transcript_index_seed_queued(), never on the
 * writer, so it may read the daemon's rooms.
 */
typedef void (*ClawtTranscriptGatherFunc)(GPtrArray *room_ids,
                                          GPtrArray *messages,
                                          gpointer   user_data);

/**
 * clawt_transcript_index_seed_queued:
 * @self: a #ClawtTranscriptIndex
 * @context: (nullable): where @gather runs; %NULL for the global default
 * @gather: (scope notified): collects the messages to seed with
 * @user_data: data for @gather
 * @destroy: (nullable): frees @user_data -- on @context after @gather,
 *   or on the store writer when the index was already seeded and @gather
 *   never ran, so it must be safe on any thread
 *
 * Seeds the index with the messages already on disk -- the daemon's
 * start-time re-index of transcripts that predate the index, which used
 * to count and insert on the main context (VENTURE #416).  The check runs
 * on the store writer; only when no seed has finished into this file is
 * @gather called, back on @context, and its messages inserted on the
 * writer, after which the file is marked seeded.  It used to seed only
 * an empty index, so a seed cut short or one live message indexed first
 * left the rest of history unindexed for good (VENTURE #907).  A seeded
 * index costs one query and nothing on @context.
 */
void clawt_transcript_index_seed_queued(ClawtTranscriptIndex      *self,
                                        GMainContext              *context,
                                        ClawtTranscriptGatherFunc  gather,
                                        gpointer                   user_data,
                                        GDestroyNotify             destroy);

/**
 * clawt_transcript_index_search:
 * @self: a #ClawtTranscriptIndex
 * @query: what to look for
 * @rooms: (nullable) (array zero-terminated=1): the rooms the caller may
 *   read, or %NULL for every room
 * @sender: (nullable): narrow to one agent's own messages
 * @since: only messages at or after this unix second, 0 for all
 * @limit: how many at most, 0 for a sensible default
 * @error: (out) (optional): return location for a #GError
 *
 * Full-text search across the fleet's conversations, newest first.
 *
 * @rooms is the permission check and it is not optional in the way a
 * nullable argument usually is: %NULL means *every room*, which is what
 * an operator's own client asks for and what an agent must never be
 * given.  Callers acting for an agent pass the rooms that agent is a
 * member of, so a room it is not in cannot appear in a result however
 * the query was spelled.
 *
 * @query is quoted as an FTS5 phrase literal.  An FTS5 query is syntax,
 * not a search string: a stray quote, a bare `NOT` or an unbalanced
 * paren is a parse error, and a failed search reports no matches -- which
 * is indistinguishable from a fleet that never said the word.
 *
 * Returns: (transfer full) (element-type ClawtTranscriptHit): the matches
 */
GPtrArray *clawt_transcript_index_search(ClawtTranscriptIndex  *self,
                                         const gchar           *query,
                                         const gchar * const   *rooms,
                                         const gchar           *sender,
                                         gint64                 since,
                                         guint                  limit,
                                         GError               **error);

/**
 * ClawtTranscriptSearchFunc:
 * @hits: (element-type ClawtTranscriptHit) (transfer none): the matches,
 *   newest first
 * @indexed: how many messages the index held when it was searched
 * @error: (nullable): why the search could not run, if it could not
 * @user_data: data passed to clawt_transcript_index_search_queued()
 *
 * The answer to a queued search, on the context it was asked from.
 */
typedef void (*ClawtTranscriptSearchFunc)(GPtrArray    *hits,
                                          guint         indexed,
                                          const GError *error,
                                          gpointer      user_data);

/**
 * clawt_transcript_index_search_queued:
 * @self: a #ClawtTranscriptIndex
 * @query: what to look for
 * @rooms: (nullable) (array zero-terminated=1): as for
 *   clawt_transcript_index_search(); copied
 * @sender: (nullable): as for clawt_transcript_index_search()
 * @since: as for clawt_transcript_index_search()
 * @limit: as for clawt_transcript_index_search()
 * @context: (nullable): where @func runs; %NULL for the global default
 * @func: (scope notified): called once with the answer
 * @user_data: data for @func
 * @destroy: (nullable): frees @user_data, on @context after @func
 *
 * clawt_transcript_index_search() on the store writer, queued behind
 * every index write pushed before it.  The router indexes a message with
 * clawt_transcript_index_add_queued(), so a search made on the calling
 * thread straight after a send ran before the insert and missed the
 * message the caller had just routed; queued, it is ordered after it, as
 * the writer orders a read after every write pushed ahead of it.  It
 * also keeps the query off the caller's context.  @func runs on
 * @context, never on the writer; a context destroyed before it gets
 * there runs only @destroy, so @destroy is where a waiting caller is let
 * go.
 */
void clawt_transcript_index_search_queued(ClawtTranscriptIndex      *self,
                                          const gchar               *query,
                                          const gchar * const       *rooms,
                                          const gchar               *sender,
                                          gint64                     since,
                                          guint                      limit,
                                          GMainContext              *context,
                                          ClawtTranscriptSearchFunc  func,
                                          gpointer                   user_data,
                                          GDestroyNotify             destroy);

/**
 * clawt_transcript_index_count:
 * @self: a #ClawtTranscriptIndex
 *
 * Returns: how many messages are indexed
 */
guint clawt_transcript_index_count(ClawtTranscriptIndex *self);

/**
 * clawt_transcript_index_has_full_text:
 * @self: a #ClawtTranscriptIndex
 *
 * Whether search is FTS5-ranked or a substring fallback.
 *
 * Returns: %TRUE when FTS5 is in use
 */
gboolean clawt_transcript_index_has_full_text(ClawtTranscriptIndex *self);

G_END_DECLS
