/*
 * clawt-room.h - A conversation with members
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Agents are managed as chats.  A room has members and a transcript;
 * posting into one enqueues to every member's mailbox.  A direct chat is a
 * room with two members, so there is one mechanism rather than two.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "clawt-types.h"
#include "chat/clawt-message.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_ROOM (clawt_room_get_type())

G_DECLARE_FINAL_TYPE(ClawtRoom, clawt_room, CLAWT, ROOM, GObject)

/**
 * clawt_room_new:
 * @room_id: the identifier used to address it
 * @transcript_path: (nullable): where to persist the transcript
 *
 * Returns: (transfer full): a new #ClawtRoom
 */
ClawtRoom *clawt_room_new(const gchar *room_id,
                          const gchar *transcript_path);

const gchar *clawt_room_get_id(ClawtRoom *self);
const gchar *clawt_room_get_name(ClawtRoom *self);
void         clawt_room_set_name(ClawtRoom *self, const gchar *name);

void     clawt_room_add_member(ClawtRoom *self, const gchar *agent_id);
gboolean clawt_room_remove_member(ClawtRoom *self, const gchar *agent_id);
gboolean clawt_room_has_member(ClawtRoom *self, const gchar *agent_id);

/**
 * clawt_room_get_members:
 * @self: a #ClawtRoom
 *
 * Returns: (transfer none) (element-type utf8): the agent ids in the room
 */
GPtrArray *clawt_room_get_members(ClawtRoom *self);

/**
 * clawt_room_set_require_mention:
 * @self: a #ClawtRoom
 * @require: whether a message must name an agent to reach it
 *
 * Worth turning on for a busy room: without it every agent takes a turn on
 * every message, which is expensive and rarely wanted.
 */
void clawt_room_set_require_mention(ClawtRoom *self, gboolean require);

/**
 * clawt_room_get_require_mention:
 * @self: a #ClawtRoom
 *
 * Whether a message must name a member to reach it.
 *
 * When nothing has set it, this follows the room's shape: two members
 * are a conversation and everything said in one is for the other, while
 * three or more is a group where delivering every remark to everybody
 * costs a model turn each.  One resolver, so a creation site cannot
 * arrive at a different answer -- the schema states the same rule.
 *
 * Returns: %TRUE if only named members receive
 */
gboolean clawt_room_get_require_mention(ClawtRoom *self);

/**
 * clawt_room_is_group:
 * @self: a #ClawtRoom
 *
 * Whether this room holds more than two members.
 *
 * The one spelling of the question, because it decides three separate
 * things -- the mention default above, which delivery preamble a member
 * is handed, and whether an agent's session may be partitioned by
 * sender.  There is deliberately no room-kind enum: the daemon's own
 * rooms are already told apart by their id prefix, and a fourth way of
 * asking what sort of room this is would be a fourth thing to drift.
 *
 * Returns: %TRUE if it has more than two members
 */
gboolean clawt_room_is_group(ClawtRoom *self);

/**
 * clawt_room_get_order:
 * @self: a #ClawtRoom
 *
 * Where it sits in the sidebar, on the same scale as an agent's, so a
 * client draws one list rather than two.
 *
 * Returns: the position, or 0 when it has none
 */
gint clawt_room_get_order(ClawtRoom *self);

/**
 * clawt_room_set_order:
 * @self: a #ClawtRoom
 * @order: where it sits, on the same scale as an agent's
 *
 * Set by the config loader and by `fleet.reorder`.  Both, because
 * `room.list` sorts on this and writing only the config left a reorder
 * invisible until the next daemon start.
 */
void clawt_room_set_order(ClawtRoom *self, gint order);

/**
 * clawt_room_get_team:
 * @self: a #ClawtRoom
 *
 * Which team's group it appears under.  Presentation and nothing else:
 * it changes neither who is in the room nor who a message reaches.
 *
 * Returns: (nullable) (transfer none): the team id, or %NULL
 */
const gchar *clawt_room_get_team(ClawtRoom *self);

/**
 * clawt_room_set_team:
 * @self: a #ClawtRoom
 * @team: (nullable): the team whose group it appears under, or %NULL
 *
 * Presentation only: it changes neither who is in the room nor who a
 * message reaches.
 */
void clawt_room_set_team(ClawtRoom *self, const gchar *team);

/**
 * clawt_room_get_catchup_messages:
 * @self: a #ClawtRoom
 *
 * How much of the room a member is caught up on when it is named.
 *
 * In a room that requires mentions an agent receives only what named
 * it, so without this it cannot follow the conversation at all -- the
 * transcript holds it and the model does not.
 *
 * Returns: the cap, or 0 for none
 */
guint clawt_room_get_catchup_messages(ClawtRoom *self);

/**
 * clawt_room_set_catchup_messages:
 * @self: a #ClawtRoom
 * @messages: how many to carry, or 0 for none
 */
void clawt_room_set_catchup_messages(ClawtRoom *self, guint messages);

/**
 * clawt_room_names_any_member:
 * @self: a #ClawtRoom
 * @body: (nullable): the message text
 * @agents: (transfer none) (nullable): the fleet, for display names
 *
 * Whether @body addresses anybody who is in this room.
 *
 * Asked of the members rather than of the text alone: naming somebody
 * who is not here has addressed nobody.  It resolves each member's
 * display name the same way delivery does, which is why it takes the
 * fleet -- two private copies of this walk passed %NULL for the name,
 * so a post naming an agent by the name its own roster advertises was
 * delivered and reported as having named nobody.
 *
 * Returns: %TRUE if any member is named
 */
gboolean clawt_room_names_any_member(ClawtRoom         *self,
                                     const gchar       *body,
                                     ClawtAgentManager *agents);

/**
 * clawt_room_is_declared:
 * @room_id: a room id
 *
 * Whether this room is one somebody wrote down, as against one the
 * daemon derives from who exists.
 *
 * A direct room, a routine's room and a trigger's room have no config
 * entry: their members follow from the pair or the owner, so editing
 * one is meaningless and removing one deletes nothing and comes back
 * the moment the two speak again.  So does a task's own room.  Told
 * apart by the colon every derived id has (`dm:`, `routine:`,
 * `trigger:`, `task:`, `incidents:`) -- a declared id cannot contain
 * one, so the two sets cannot overlap and a derived prefix added later
 * is covered without being listed.
 *
 * Takes an id rather than a room because every caller is checking
 * whether it may act on a name it was handed.
 *
 * Returns: %TRUE if it is a room somebody declared
 */
gboolean clawt_room_is_declared(const gchar *room_id);

/**
 * clawt_room_is_listed:
 * @room_id: (nullable): a room id
 *
 * Whether a client lists @room_id as a room of its own in the sidebar
 * and the navigation search: every declared room, and each team's
 * "Problems to look at" room.  Derived rooms are otherwise left out --
 * a direct conversation is the agent's own row and a routine's room
 * belongs to the routine -- but an incidents room is one the operator
 * is meant to read, and has no other row to be found under.
 *
 * One answer for every client, because "which rooms get a row" decides
 * which unread counts can ever be cleared.
 *
 * Returns: %TRUE if the room gets a row
 */
gboolean clawt_room_is_listed(const gchar *room_id);

/**
 * clawt_room_sidebar_subtitle:
 * @room_id: (nullable): the room's id
 * @members: how many members it has
 * @require_mention: whether a member answers only when named
 *
 * The line under a room's name in every client's sidebar: how many are
 * in it and whether being in it means answering everything -- "3
 * members · answers when named", "1 member · everyone answers".  A
 * "Problems to look at" room says what it holds instead, because its
 * one member is the desk that files the reports and nobody answers
 * there.
 *
 * Returns: (transfer full): the subtitle
 */
gchar *clawt_room_sidebar_subtitle(const gchar *room_id,
                                   guint        members,
                                   gboolean     require_mention);

/**
 * clawt_room_member_list:
 * @self: a #ClawtRoom
 *
 * Its members as one comma-separated string, which is how they cross
 * IPC and how they are written back to the config.
 *
 * Returns: (transfer full): the list, possibly empty
 */
gchar *clawt_room_member_list(ClawtRoom *self);

/**
 * clawt_room_message_is_for:
 * @self: a #ClawtRoom
 * @message: (transfer none): a message posted to the room
 * @agent_id: a member
 * @display_name: (nullable): what that member is called, when it differs
 *   from its id
 *
 * Whether @agent_id should receive @message.
 *
 * An agent never receives its own message, whatever the mention rules say
 * -- that alone would be an infinite loop.
 *
 * @display_name comes from the caller because a room holds ids and
 * nothing else: it has no view of the fleet, and giving it one so that
 * it could look a name up would be a second answer to who an agent is.
 *
 * Returns: %TRUE if it should be delivered
 */
gboolean clawt_room_message_is_for(ClawtRoom    *self,
                                   ClawtMessage *message,
                                   const gchar  *agent_id,
                                   const gchar  *display_name);

/**
 * clawt_room_append:
 * @self: a #ClawtRoom
 * @message: (transfer none): the message
 * @error: (out) (optional): return location for a #GError
 *
 * Adds a message to the room, and queues its line for the transcript
 * file on the store writer (VENTURE #416), behind every line pushed
 * before it.  A line the file refuses is logged on the writer; the
 * message stays in the room either way.
 *
 * Returns: %TRUE if it was recorded
 */
void clawt_room_set_transcript_path(ClawtRoom *self, const gchar *path);

void clawt_room_restore(ClawtRoom *self, ClawtMessage *message);

/**
 * clawt_room_mark_steered:
 * @self: a #ClawtRoom
 * @message_id: (nullable): the message's id
 * @outcome: "delivered" or "indeterminate"
 * @error: (out) (optional): return location for a #GError
 *
 * Records that a message in the room was steered into the turn its
 * recipient was running (clawt_message_get_steered()).  The transcript
 * is append-only, so the mark is a line of its own naming the message
 * (`{"annotates": id, "steered": outcome}`), read back by
 * clawt_room_restore_annotation().  Once per message.
 *
 * Returns: %TRUE when the message was found and marked (or already
 *   was); %FALSE when it is not in the room, or the line could not be
 *   written (with @error set)
 *
 * Since: 0.28.0
 */
gboolean clawt_room_mark_steered(ClawtRoom    *self,
                                 const gchar  *message_id,
                                 const gchar  *outcome,
                                 GError      **error);

/**
 * clawt_room_restore_annotation:
 * @self: a #ClawtRoom
 * @message_id: the annotated message's id
 * @member: what the line says about it ("steered")
 * @value: (nullable): its value
 *
 * Applies one annotation line read back from the transcript to a
 * message already restored, without writing anything.
 *
 * Returns: %TRUE when it applied
 *
 * Since: 0.28.0
 */
gboolean clawt_room_restore_annotation(ClawtRoom   *self,
                                       const gchar *message_id,
                                       const gchar *member,
                                       const gchar *value);

/**
 * clawt_room_react:
 * @self: a #ClawtRoom
 * @message_id: the reacted-to message's id
 * @reaction: who reacted, with what, and when
 * @add: %TRUE to put the reaction on, %FALSE to take it back
 * @changed: (out) (optional): whether anything changed (a reaction put on
 *   twice, or taken back when it was not there, changes nothing)
 * @error: (out) (optional): return location for a #GError
 *
 * Puts an emoji reaction on a message in the room, or takes one back.
 * A change is written to the transcript as a line of its own,
 * `{"annotates": id, "reaction": {"from", "name", "emoji", "ts",
 * "added"}}`, and read back by clawt_room_restore_reaction(), so the
 * transcript stays append-only and an older daemon skips the line.
 *
 * Returns: %TRUE when the message is in the room (whether or not
 *   anything changed); %FALSE with @error set when it is not
 *   (%G_IO_ERROR_NOT_FOUND) or the line could not be written
 *
 * Since: 0.83.0
 */
gboolean clawt_room_react(ClawtRoom           *self,
                          const gchar         *message_id,
                          const ClawtReaction *reaction,
                          gboolean             add,
                          gboolean            *changed,
                          GError             **error);

/**
 * clawt_room_restore_reaction:
 * @self: a #ClawtRoom
 * @message_id: the annotated message's id
 * @reaction: the line's "reaction" object
 *
 * Applies one reaction line read back from the transcript, without
 * writing anything.
 *
 * Returns: %TRUE when it applied
 *
 * Since: 0.83.0
 */
gboolean clawt_room_restore_reaction(ClawtRoom   *self,
                                     const gchar *message_id,
                                     JsonObject  *reaction);

/**
 * clawt_room_get_message:
 * @self: a #ClawtRoom
 * @message_id: (nullable): a message id
 *
 * Returns: (transfer none) (nullable): the message in the room with that
 *   id, or %NULL
 *
 * Since: 0.83.0
 */
ClawtMessage *clawt_room_get_message(ClawtRoom   *self,
                                     const gchar *message_id);

gboolean clawt_room_append(ClawtRoom     *self,
                           ClawtMessage  *message,
                           GError       **error);

/**
 * clawt_room_get_history:
 * @self: a #ClawtRoom
 * @limit: how many of the most recent to return, or 0 for all
 *
 * Returns: (transfer full) (element-type ClawtMessage): the transcript,
 *   oldest first
 */
GPtrArray *clawt_room_get_history(ClawtRoom *self, guint limit);

/**
 * clawt_room_get_history_before:
 * @self: a #ClawtRoom
 * @before: (nullable): a message id; %NULL for the end of the transcript
 * @limit: how many of the messages before it to return, or 0 for all
 * @out_more: (out) (optional): whether there are earlier ones still
 *
 * One page of the transcript, going back from @before, which is not in
 * it.
 *
 * Returns: (transfer full) (nullable) (element-type ClawtMessage): the
 *   page, oldest first, or %NULL when the room does not hold @before
 *
 * Since: 0.102.0
 */
GPtrArray *clawt_room_get_history_before(ClawtRoom   *self,
                                         const gchar *before,
                                         guint        limit,
                                         gboolean    *out_more);

/**
 * clawt_room_count_unread:
 * @self: a #ClawtRoom
 * @last_id: (nullable): the id of the last message the operator read
 * @last_ts: that message's timestamp, in seconds, or 0
 *
 * How many messages arrived after the operator's read mark.
 *
 * The daemon's half of the shared unread count (see #ClawtReadStore):
 * the mark is stored, the count is derived here from the history on
 * every ask, so the two can never disagree.
 *
 * - **Not the operator's own.**  A message from `user` is one the
 *   operator sent, and is never waiting for them -- the same rule as
 *   clawt_unread_should_count() applies to a live message.
 * - **By id first.**  The mark names a message, and the walk stops on
 *   it, so two messages in the same second are told apart.
 * - **By time when the id is gone.**  A message rewritten out of the
 *   history leaves a mark naming nothing; then every message stamped
 *   after @last_ts counts.  Ids are time-sortable, so this is the same
 *   answer the id would have given to the second.
 *
 * A %NULL @last_id with a @last_ts of 0 is a room nobody has read:
 * every message in it from somebody else counts.  An empty room counts
 * 0 whatever the mark.
 *
 * Returns: the number of messages after the mark not sent by `user`
 *
 * Since: 0.52.0
 */
guint clawt_room_count_unread(ClawtRoom   *self,
                              const gchar *last_id,
                              gint64       last_ts);

/**
 * clawt_room_get_latest:
 * @self: a #ClawtRoom
 * @out_id: (out) (optional) (transfer none) (nullable): the newest
 *   message's id
 * @out_ts: (out) (optional): its timestamp, in seconds
 *
 * Where a "read everything" mark goes, without copying the history.
 *
 * Returns: %TRUE if the room holds at least one message
 *
 * Since: 0.52.0
 */
gboolean clawt_room_get_latest(ClawtRoom    *self,
                               const gchar **out_id,
                               gint64       *out_ts);

/**
 * clawt_room_message_index:
 * @self: a #ClawtRoom
 * @message_id: (nullable): the message
 * @out_ts: (out) (optional): its timestamp, in seconds, or 0
 *
 * Where @message_id sits in the room's history, oldest first.
 *
 * What `room.read` checks a client's `upto` against, so a mark can only
 * ever name a message the room actually holds -- and how it tells
 * whether a new mark is ahead of the one held.  By position rather than
 * by id: ids sort by time only to the millisecond, and two messages in
 * the same millisecond sort by their random half.
 *
 * Returns: the index, or -1 if the room does not hold it
 *
 * Since: 0.52.0
 */
gint clawt_room_message_index(ClawtRoom   *self,
                              const gchar *message_id,
                              gint64      *out_ts);

/**
 * clawt_room_get_message_count:
 * @self: a #ClawtRoom
 *
 * How many messages the room holds.
 *
 * Separate from clawt_room_get_history() because a listing wants the
 * number beside every room and copying every message to count them is
 * the whole transcript per row.
 *
 * Returns: the count
 */
guint clawt_room_get_message_count(ClawtRoom *self);

/**
 * clawt_room_get_max_hops:
 * @self: a #ClawtRoom
 *
 * Returns: this room's hop limit, or 0 to use the global one
 */
guint clawt_room_get_max_hops(ClawtRoom *self);

/**
 * clawt_room_set_max_hops:
 * @self: a #ClawtRoom
 * @max_hops: the room's hop limit, or 0 to use the global one
 */
void clawt_room_set_max_hops(ClawtRoom *self, guint max_hops);

/**
 * clawt_room_get_max_chain:
 * @self: a #ClawtRoom
 *
 * How many replies one thread of a round may run to in this room
 * (`rooms.max_chain`).  A message whose thread already has this many is
 * recorded and not delivered to anybody it names.
 *
 * Returns: the cap, or 0 for none
 */
guint clawt_room_get_max_chain(ClawtRoom *self);

/**
 * clawt_room_set_max_chain:
 * @self: a #ClawtRoom
 * @max_chain: the cap, or 0 for none
 */
void clawt_room_set_max_chain(ClawtRoom *self, guint max_chain);

/**
 * clawt_room_get_round:
 * @self: a #ClawtRoom
 *
 * Which round this room is in: how many times a person, a routine or a
 * trigger has spoken in it, counted from its transcript.
 *
 * Returns: the round, or 0 before the first
 */
guint clawt_room_get_round(ClawtRoom *self);

/**
 * clawt_room_begin_round:
 * @self: a #ClawtRoom
 *
 * Starts the next round.  Called by the router for a message from a
 * person, a routine or a trigger into a group room, and by nothing else.
 *
 * Returns: the new round's number
 */
guint clawt_room_begin_round(ClawtRoom *self);

/**
 * clawt_room_get_turn_timeout:
 * @self: a #ClawtRoom
 *
 * How long one member may hold this room's turn, counted in work rather
 * than in wall time -- the clock holds while the turn is parked on an
 * open decision.
 *
 * Returns: the budget in seconds, or 0 for no bound
 */
guint clawt_room_get_turn_timeout(ClawtRoom *self);

/**
 * clawt_room_set_turn_timeout:
 * @self: a #ClawtRoom
 * @seconds: the budget, or 0 for no bound
 */
void clawt_room_set_turn_timeout(ClawtRoom *self, guint seconds);

G_END_DECLS
