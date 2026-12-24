/*
 * clawt-history-pages.c - A whole conversation, one reply at a time
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "chat/clawt-history-pages.h"

struct _ClawtHistoryPages {
	gatomicrefcount  refs;
	gchar           *room;       /* as asked for, then as answered */
	gchar           *as;
	gchar           *asked_room; /* what every request names */
	gchar           *before;     /* the oldest message read, or NULL */
	gchar           *newest;     /* the last message of the conversation */
	/*
	 * ClawtMessage, newest first while pages are being taken: each page
	 * comes before all that was read, and putting it at the front of an
	 * array moved everything already there once per message.
	 */
	GPtrArray       *messages;
	gboolean         in_order;   /* turned round, for the caller */
	guint            limit;
	gboolean         paged;      /* the daemon has named a next page */
	gboolean         probing;    /* asked for one it did not name */
	gboolean         done;
	gboolean         cut;        /* there is more, and no way to ask */
};

G_DEFINE_BOXED_TYPE(ClawtHistoryPages, clawt_history_pages,
                    clawt_history_pages_ref, clawt_history_pages_unref)

ClawtHistoryPages *
clawt_history_pages_new(
	const gchar *room,
	const gchar *as
){
	ClawtHistoryPages *self;

	g_return_val_if_fail(room != NULL, NULL);

	self = g_new0(ClawtHistoryPages, 1);
	g_atomic_ref_count_init(&self->refs);
	self->asked_room = g_strdup(room);
	self->room = g_strdup(room);
	self->as = g_strdup(as);
	self->limit = CLAWT_HISTORY_PAGE_MESSAGES;
	self->messages = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_message_free);

	return self;
}

ClawtHistoryPages *
clawt_history_pages_ref(
	ClawtHistoryPages *self
){
	g_return_val_if_fail(self != NULL, NULL);

	g_atomic_ref_count_inc(&self->refs);
	return self;
}

void
clawt_history_pages_unref(
	ClawtHistoryPages *self
){
	g_return_if_fail(self != NULL);

	if (!g_atomic_ref_count_dec(&self->refs))
		return;

	g_free(self->room);
	g_free(self->as);
	g_free(self->asked_room);
	g_free(self->before);
	g_free(self->newest);
	g_ptr_array_unref(self->messages);
	g_free(self);
}

JsonNode *
clawt_history_pages_next(
	ClawtHistoryPages *self
){
	g_autofree gchar *limit = NULL;

	g_return_val_if_fail(self != NULL, NULL);

	if (self->done)
		return NULL;

	limit = g_strdup_printf("%u", self->limit);

	/* clawt_ipc_payload_new() leaves out a member that is NULL */
	return clawt_ipc_payload_new(
		"room", self->asked_room,
		"as", self->as != NULL ? self->as : "user",
		"limit", limit,
		"before", self->before,
		NULL);
}

/* Puts the messages the other way round. */
static void
turn_round(
	GPtrArray *messages
){
	guint i;

	for (i = 0; i < messages->len / 2; i++) {
		gpointer kept = messages->pdata[i];

		messages->pdata[i] = messages->pdata[messages->len - 1 - i];
		messages->pdata[messages->len - 1 - i] = kept;
	}
}

/* The object at @index of @list, or %NULL. */
static JsonObject *
message_at(
	JsonArray *list,
	guint      index
){
	JsonNode *element = json_array_get_element(list, index);

	return JSON_NODE_HOLDS_OBJECT(element)
		? json_node_get_object(element) : NULL;
}

/* Whether @list holds a message this has already read. */
static gboolean
read_before(
	ClawtHistoryPages *self,
	JsonArray         *list,
	guint              count
){
	guint i;

	for (i = 0; i < count; i++) {
		const gchar *id = clawt_ipc_payload_string(message_at(list, i), "id");

		if (id != NULL && (g_strcmp0(id, self->newest) == 0 ||
		                   g_strcmp0(id, self->before) == 0))
			return TRUE;
	}

	return FALSE;
}

gboolean
clawt_history_pages_take(
	ClawtHistoryPages *self,
	JsonNode          *reply,
	const GError      *error
){
	JsonObject *object;
	JsonArray *list = NULL;
	const gchar *room;
	const gchar *next;
	guint count;
	guint i;

	g_return_val_if_fail(self != NULL, FALSE);

	if (reply == NULL) {
		if (self->limit > 1 &&
			g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL)) {
			self->limit /= 2;
			return TRUE;
		}

		self->done = TRUE;
		return FALSE;
	}

	object = clawt_ipc_reply_object(reply);
	if (object != NULL && json_object_has_member(object, "messages") &&
		JSON_NODE_HOLDS_ARRAY(json_object_get_member(object, "messages")))
		list = json_object_get_array_member(object, "messages");
	count = list != NULL ? json_array_get_length(list) : 0;

	/* It knows no `before`, and gave the end of the conversation again. */
	if (self->probing && read_before(self, list, count)) {
		self->done = TRUE;
		self->cut = TRUE;
		return TRUE;
	}

	room = clawt_ipc_payload_string(object, "room");
	if (room != NULL) {
		g_free(self->room);
		self->room = g_strdup(room);
	}

	if (self->in_order) {
		turn_round(self->messages);
		self->in_order = FALSE;
	}

	for (i = count; i > 0; i--) {
		JsonObject *one = message_at(list, i - 1);
		const gchar *sender = clawt_ipc_payload_string(one, "sender");
		const gchar *body = clawt_ipc_payload_string(one, "body");
		ClawtMessage *message = clawt_message_new(
			self->room, sender != NULL ? sender : "?",
			body != NULL ? body : "");

		/* clawt_message_new() stamps now; when it was sent is the record */
		clawt_message_set_timestamp(message,
			clawt_ipc_payload_int(one, "ts", 0));
		g_ptr_array_add(self->messages, message);
	}

	if (self->newest == NULL && count > 0)
		self->newest = g_strdup(clawt_ipc_payload_string(
			message_at(list, count - 1), "id"));

	/*
	 * `next` is the `before` of the page before this one, and its absence
	 * is the beginning of the conversation -- from a daemon that has
	 * them.  An older one sends none either way, so a first page that
	 * came full is followed by one more question: only an older daemon
	 * answers it with what was read already.
	 */
	next = clawt_ipc_payload_string(object, "next");
	if (next != NULL && g_strcmp0(next, self->before) != 0) {
		self->paged = TRUE;
		self->limit = MIN(self->limit * 2, CLAWT_HISTORY_PAGE_MESSAGES);
	} else if (next == NULL && !self->paged && !self->probing &&
	           count >= self->limit) {
		self->probing = TRUE;
		next = clawt_ipc_payload_string(message_at(list, 0), "id");
	} else {
		next = NULL;
	}

	g_free(self->before);
	self->before = g_strdup(next);
	self->done = next == NULL;

	return TRUE;
}

const gchar *
clawt_history_pages_get_room(
	ClawtHistoryPages *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->room;
}

GPtrArray *
clawt_history_pages_get_messages(
	ClawtHistoryPages *self
){
	g_return_val_if_fail(self != NULL, NULL);

	if (!self->in_order) {
		turn_round(self->messages);
		self->in_order = TRUE;
	}

	return self->messages;
}

gchar *
clawt_history_pages_dup_caveat(
	ClawtHistoryPages *self
){
	g_return_val_if_fail(self != NULL, NULL);

	if (!self->cut)
		return NULL;

	return g_strdup_printf("This daemon is older than its client and gives "
	                       "only the end of a long conversation: the last "
	                       "%u messages are here.", self->messages->len);
}
