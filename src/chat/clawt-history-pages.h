/*
 * clawt-history-pages.h - A whole conversation, one reply at a time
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

#include <glib.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * CLAWT_HISTORY_PAGE_MESSAGES:
 *
 * How many messages #ClawtHistoryPages asks for in one `room.history`.
 */
#define CLAWT_HISTORY_PAGE_MESSAGES (1000)

/**
 * ClawtHistoryPages:
 *
 * Reads a conversation back from the daemon from its last message to its
 * first, in as many `room.history` requests as that takes.
 *
 * One reply is one frame, and a frame has a limit
 * (%CLAWT_IPC_MAX_FRAME_BYTES), so a long conversation does not fit in
 * one.  Every client that takes a conversation away -- an export, a copy
 * -- needs the same loop, and each makes its requests its own way, so
 * this keeps the loop and leaves the asking to the caller:
 *
 * |[<!-- language="C" -->
 * while ((payload = clawt_history_pages_next(pages)) != NULL) {
 *     reply = ask(client, "room.history", payload, &error);
 *     if (!clawt_history_pages_take(pages, reply, error))
 *         return NULL;
 *     ...
 * }
 * ]|
 *
 * Since: 0.102.0
 */
typedef struct _ClawtHistoryPages ClawtHistoryPages;

#define CLAWT_TYPE_HISTORY_PAGES (clawt_history_pages_get_type())

GType clawt_history_pages_get_type(void) G_GNUC_CONST;

/**
 * clawt_history_pages_new:
 * @room: a room id, or an agent id for the direct room @as has with it
 * @as: (nullable): who is asking; %NULL is the operator
 *
 * Returns: (transfer full): the conversation, nothing read yet
 *
 * Since: 0.102.0
 */
ClawtHistoryPages *clawt_history_pages_new(const gchar *room,
                                           const gchar *as);

/**
 * clawt_history_pages_ref:
 * @self: a #ClawtHistoryPages
 *
 * Returns: (transfer full): @self
 *
 * Since: 0.102.0
 */
ClawtHistoryPages *clawt_history_pages_ref(ClawtHistoryPages *self);

/**
 * clawt_history_pages_unref:
 * @self: (transfer full): a #ClawtHistoryPages
 *
 * Since: 0.102.0
 */
void clawt_history_pages_unref(ClawtHistoryPages *self);

/**
 * clawt_history_pages_next:
 * @self: a #ClawtHistoryPages
 *
 * Returns: (transfer full) (nullable): the payload of the next
 *   `room.history` to send, or %NULL when there is nothing left to ask
 *
 * Since: 0.102.0
 */
JsonNode *clawt_history_pages_next(ClawtHistoryPages *self);

/**
 * clawt_history_pages_take:
 * @self: a #ClawtHistoryPages
 * @reply: (nullable): what the daemon answered, or %NULL with @error
 * @error: (nullable): why it did not
 *
 * Takes the answer to the last clawt_history_pages_next().  A reply too
 * big for one frame (%CLAWT_ERROR_PROTOCOL) is no failure: the next
 * request asks for half as many.
 *
 * Returns: %FALSE when the conversation cannot be read, for the reason
 *   in @error
 *
 * Since: 0.102.0
 */
gboolean clawt_history_pages_take(ClawtHistoryPages *self,
                                  JsonNode          *reply,
                                  const GError      *error);

/**
 * clawt_history_pages_get_room:
 * @self: a #ClawtHistoryPages
 *
 * Returns: (transfer none): the room the daemon says this is, or what was
 *   asked for until it has answered
 *
 * Since: 0.102.0
 */
const gchar *clawt_history_pages_get_room(ClawtHistoryPages *self);

/**
 * clawt_history_pages_get_messages:
 * @self: a #ClawtHistoryPages
 *
 * For when clawt_history_pages_next() has nothing more to ask.
 *
 * Returns: (transfer none) (element-type ClawtMessage): everything read,
 *   oldest first, timestamped, for clawt_export_transcript()
 *
 * Since: 0.102.0
 */
GPtrArray *clawt_history_pages_get_messages(ClawtHistoryPages *self);

/**
 * clawt_history_pages_dup_caveat:
 * @self: a #ClawtHistoryPages
 *
 * What to tell the person when the daemon could not give all of it: one
 * older than 0.102.0 has no `before` and only ever gives the end.
 *
 * Returns: (transfer full) (nullable): the sentence, or %NULL when
 *   nothing is missing
 *
 * Since: 0.102.0
 */
gchar *clawt_history_pages_dup_caveat(ClawtHistoryPages *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtHistoryPages, clawt_history_pages_unref)

G_END_DECLS
