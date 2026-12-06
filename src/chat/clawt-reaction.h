/*
 * clawt-reaction.h - One emoji reaction on a message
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
#include <json-glib/json-glib.h>

#include "clawt-types.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_REACTION (clawt_reaction_get_type())

GType clawt_reaction_get_type(void) G_GNUC_CONST;

/**
 * clawt_reaction_new:
 * @sender_id: who reacted: an agent id, "user" for the operator, or a
 *   federated "agent@peer"
 * @sender_name: (nullable): how to show them
 * @emoji: the reaction: one emoji, fully qualified (see
 *   clawt_emoji_reaction_key())
 * @timestamp: when, in unix seconds; 0 for now
 *
 * One participant's reaction on a message.  A message holds at most one
 * reaction per sender and emoji.
 *
 * Returns: (transfer full): a new #ClawtReaction
 *
 * Since: 0.83.0
 */
ClawtReaction *clawt_reaction_new(const gchar *sender_id,
                                  const gchar *sender_name,
                                  const gchar *emoji,
                                  gint64       timestamp);

/**
 * clawt_reaction_copy:
 * @self: a #ClawtReaction
 *
 * Returns: (transfer full): a copy
 *
 * Since: 0.83.0
 */
ClawtReaction *clawt_reaction_copy(const ClawtReaction *self);

/**
 * clawt_reaction_free:
 * @self: (nullable): a #ClawtReaction
 *
 * Since: 0.83.0
 */
void clawt_reaction_free(ClawtReaction *self);

/**
 * clawt_reaction_get_sender_id:
 * @self: a #ClawtReaction
 *
 * Returns: (transfer none): who reacted
 *
 * Since: 0.83.0
 */
const gchar *clawt_reaction_get_sender_id(const ClawtReaction *self);

/**
 * clawt_reaction_get_sender_name:
 * @self: a #ClawtReaction
 *
 * Returns: (transfer none): how to show who reacted: the name given,
 *   else the id
 *
 * Since: 0.83.0
 */
const gchar *clawt_reaction_get_sender_name(const ClawtReaction *self);

/**
 * clawt_reaction_get_emoji:
 * @self: a #ClawtReaction
 *
 * Returns: (transfer none): the emoji
 *
 * Since: 0.83.0
 */
const gchar *clawt_reaction_get_emoji(const ClawtReaction *self);

/**
 * clawt_reaction_get_timestamp:
 * @self: a #ClawtReaction
 *
 * Returns: when it was put on, in unix seconds
 *
 * Since: 0.83.0
 */
gint64 clawt_reaction_get_timestamp(const ClawtReaction *self);

/**
 * clawt_reaction_summary:
 * @reactions: (element-type ClawtReaction) (nullable): a message's
 *   reactions, as clawt_message_get_reactions() gives them
 *
 * The reactions grouped by emoji, in the order each emoji first
 * appeared, as one line a terminal or a log can show:
 * "👍 2 (user, kudu)  🎉 1 (user)".  Shared by the CLI and the tools so
 * every text surface says the same thing.
 *
 * Returns: (transfer full) (nullable): the line, or %NULL when there are
 *   no reactions
 *
 * Since: 0.83.0
 */
gchar *clawt_reaction_summary(GPtrArray *reactions);

/**
 * clawt_reactions_to_json:
 * @reactions: (element-type ClawtReaction) (nullable): reactions
 *
 * The wire form of a message's reactions, as `room.history` and the
 * `message.reaction` event carry them: an array of
 * `{"from", "name", "emoji", "ts"}` objects, oldest first ("name" only
 * when it differs from "from").
 *
 * Returns: (transfer full) (nullable): a JSON array node, or %NULL when
 *   there are no reactions
 *
 * Since: 0.83.0
 */
JsonNode *clawt_reactions_to_json(GPtrArray *reactions);

/**
 * clawt_reactions_from_json:
 * @node: (nullable): what clawt_reactions_to_json() made
 *
 * Reads the wire form back, as a client does from `room.history`.
 * Malformed entries are skipped.
 *
 * Returns: (transfer full) (element-type ClawtReaction): the reactions;
 *   empty for %NULL or anything that is not an array
 *
 * Since: 0.83.0
 */
GPtrArray *clawt_reactions_from_json(JsonNode *node);

/**
 * clawt_reaction_turn_is_human_facing:
 * @sender_id: (nullable): who sent the message that starts the turn
 * @task_id: (nullable): the delegated task it belongs to, if any
 *
 * Whether a turn is human-facing, which is where a reply may be a
 * reaction: a message from the operator that is not part of a delegated
 * task.  An agent's message to another agent, a daemon notice, an
 * integration's delivery and anything a task carries keep the old rule
 * -- the last thing said is the message, or the task's result.
 *
 * Returns: %TRUE for a human-facing turn
 *
 * Since: 0.83.0
 */
gboolean clawt_reaction_turn_is_human_facing(const gchar *sender_id,
                                             const gchar *task_id);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtReaction, clawt_reaction_free)

G_END_DECLS
