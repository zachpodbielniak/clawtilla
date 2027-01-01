/*
 * clawt-mailbox-item.c - One queued message
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "mailbox/clawt-mailbox-item.h"

struct _ClawtMailboxItem {
    gint ref_count;

    gchar *id;
    gchar *from;
    gchar *to;
    gchar *body;
    gchar *room;
    gchar *task_id;
    gchar *model;
    gchar *reply_to;
    gchar *subject;
    gchar *idempotency_key;
    gchar *last_error;
	gchar *request_room;
	gchar *request_origin;
	gchar *request_task;

    ClawtPriority     priority;
    ClawtMailboxState state;

    gint     depth;
    gint     attempts;
    gboolean invites_reply;
	gboolean composed;
	gboolean one_way;
	gboolean operator_typed;
	gint64   stuck_since;  /* the stall a stuck notice reports, or 0 */
	guint    review_of;    /* the review a request asks for, or 0 */
	guint    brief;        /* the owner round a task's brief is for, or 0 */
	gboolean to_forward;   /* for its task's new owner, who has not had it */
	gboolean consult;
	guint    replays;
	guint    round;
	gchar   *chain;
	gchar   *message_id;   /* the room message it was posted as */
    gint64   created_at;
    gint64   not_before;
    gint64   expires_at;
};

static ClawtMailboxItem *
clawt_mailbox_item_ref(ClawtMailboxItem *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    g_atomic_int_inc(&self->ref_count);
    return self;
}

G_DEFINE_BOXED_TYPE(ClawtMailboxItem, clawt_mailbox_item,
                    clawt_mailbox_item_ref, clawt_mailbox_item_free)

ClawtMailboxItem *
clawt_mailbox_item_new(const gchar *from, const gchar *to, const gchar *body)
{
    ClawtMailboxItem *self;

    g_return_val_if_fail(body != NULL, NULL);

    self = g_new0(ClawtMailboxItem, 1);
    self->ref_count = 1;

    /*
     * The id sorts by creation time, so "next item" is an ORDER BY rather
     * than a separate sequence column and an index to go with it.
     */
    self->id = clawt_generate_id(NULL);
    self->from = g_strdup(from);
    self->to = g_strdup(to);
    self->body = g_strdup(body);

    self->priority = CLAWT_PRIORITY_NORMAL;
    self->state = CLAWT_MAILBOX_PENDING;
    self->invites_reply = TRUE;
    self->created_at = g_get_real_time() / G_USEC_PER_SEC;

    return self;
}

ClawtMailboxItem *
clawt_mailbox_item_copy(ClawtMailboxItem *self)
{
    ClawtMailboxItem *copy;

    g_return_val_if_fail(self != NULL, NULL);

    copy = g_new0(ClawtMailboxItem, 1);
    copy->ref_count = 1;

    copy->id = g_strdup(self->id);
    copy->from = g_strdup(self->from);
    copy->to = g_strdup(self->to);
    copy->body = g_strdup(self->body);
    copy->room = g_strdup(self->room);
    copy->task_id = g_strdup(self->task_id);
    copy->model = g_strdup(self->model);
    copy->reply_to = g_strdup(self->reply_to);
    copy->subject = g_strdup(self->subject);
    copy->idempotency_key = g_strdup(self->idempotency_key);
    copy->last_error = g_strdup(self->last_error);
	copy->request_room = g_strdup(self->request_room);
	copy->request_origin = g_strdup(self->request_origin);
	copy->request_task = g_strdup(self->request_task);

    copy->priority = self->priority;
    copy->state = self->state;
    copy->depth = self->depth;
    copy->attempts = self->attempts;
    copy->invites_reply = self->invites_reply;
	copy->composed = self->composed;
	copy->one_way = self->one_way;
	copy->operator_typed = self->operator_typed;
	copy->stuck_since = self->stuck_since;
	copy->review_of = self->review_of;
	copy->brief = self->brief;
	copy->to_forward = self->to_forward;
	copy->consult = self->consult;
	copy->replays = self->replays;
	copy->round = self->round;
	copy->chain = g_strdup(self->chain);
	copy->message_id = g_strdup(self->message_id);
    copy->created_at = self->created_at;
    copy->not_before = self->not_before;
    copy->expires_at = self->expires_at;

    return copy;
}

void
clawt_mailbox_item_free(ClawtMailboxItem *self)
{
    if (self == NULL)
        return;

    if (!g_atomic_int_dec_and_test(&self->ref_count))
        return;

    g_free(self->id);
    g_free(self->from);
    g_free(self->to);
    g_free(self->body);
    g_free(self->room);
    g_free(self->task_id);
    g_free(self->model);
    g_free(self->reply_to);
    g_free(self->subject);
    g_free(self->idempotency_key);
    g_free(self->last_error);
	g_free(self->request_room);
	g_free(self->request_origin);
	g_free(self->request_task);
	g_free(self->chain);
	g_free(self->message_id);
    g_free(self);
}

#define GETTER_STR(name, field)                                     \
    const gchar *                                                   \
    clawt_mailbox_item_get_##name(ClawtMailboxItem *self)           \
    {                                                               \
        g_return_val_if_fail(self != NULL, NULL);                   \
        return self->field;                                         \
    }

GETTER_STR(id, id)
GETTER_STR(from, from)
GETTER_STR(to, to)
GETTER_STR(body, body)
GETTER_STR(room, room)
GETTER_STR(task_id, task_id)
GETTER_STR(model, model)
GETTER_STR(reply_to, reply_to)
GETTER_STR(subject, subject)
GETTER_STR(idempotency_key, idempotency_key)
GETTER_STR(last_error, last_error)
GETTER_STR(request_room, request_room)
GETTER_STR(request_origin, request_origin)
GETTER_STR(request_task, request_task)

#undef GETTER_STR

#define SETTER_STR(name, field)                                     \
    void                                                            \
    clawt_mailbox_item_set_##name(ClawtMailboxItem *self,           \
                                  const gchar      *value)          \
    {                                                               \
        g_return_if_fail(self != NULL);                             \
        g_free(self->field);                                        \
        self->field = g_strdup(value);                              \
    }

SETTER_STR(id, id)
SETTER_STR(room, room)
SETTER_STR(task_id, task_id)
SETTER_STR(model, model)
SETTER_STR(reply_to, reply_to)
SETTER_STR(subject, subject)
SETTER_STR(last_error, last_error)
SETTER_STR(idempotency_key, idempotency_key)

#undef SETTER_STR

/* This snapshot travels with the queued item, including across restarts. */
void
clawt_mailbox_item_set_request_context(ClawtMailboxItem *self,
	const gchar *room, const gchar *origin, const gchar *task_id)
{
	g_return_if_fail(self != NULL);
	g_free(self->request_room);
	g_free(self->request_origin);
	g_free(self->request_task);
	self->request_room = g_strdup(room);
	self->request_origin = g_strdup(origin);
	self->request_task = g_strdup(task_id);
}

ClawtPriority
clawt_mailbox_item_get_priority(ClawtMailboxItem *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_PRIORITY_NORMAL);
    return self->priority;
}

ClawtMailboxState
clawt_mailbox_item_get_state(ClawtMailboxItem *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_MAILBOX_PENDING);
    return self->state;
}

gint
clawt_mailbox_item_get_depth(ClawtMailboxItem *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->depth;
}

gint
clawt_mailbox_item_get_attempts(ClawtMailboxItem *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->attempts;
}

gboolean
clawt_mailbox_item_get_invites_reply(ClawtMailboxItem *self)
{
    g_return_val_if_fail(self != NULL, TRUE);
    return self->invites_reply;
}

void
clawt_mailbox_item_set_invites_reply(ClawtMailboxItem *self, gboolean invites)
{
    g_return_if_fail(self != NULL);
    self->invites_reply = invites;
}

gboolean
clawt_mailbox_item_get_composed(
	ClawtMailboxItem *self
){
	g_return_val_if_fail(self != NULL, FALSE);
	return self->composed;
}

void
clawt_mailbox_item_set_composed(
	ClawtMailboxItem *self,
	gboolean          composed
){
	g_return_if_fail(self != NULL);
	self->composed = composed;
}

guint
clawt_mailbox_item_get_brief(
	ClawtMailboxItem *self
){
	g_return_val_if_fail(self != NULL, 0);

	return self->brief;
}

gboolean
clawt_mailbox_item_get_to_forward(
	ClawtMailboxItem *self
){
	g_return_val_if_fail(self != NULL, FALSE);

	return self->to_forward;
}

void
clawt_mailbox_item_set_to_forward(
	ClawtMailboxItem *self,
	gboolean          to_forward
){
	g_return_if_fail(self != NULL);

	self->to_forward = to_forward;
}

void
clawt_mailbox_item_set_brief(
	ClawtMailboxItem *self,
	guint brief
){
	g_return_if_fail(self != NULL);

	self->brief = brief;
}

guint
clawt_mailbox_item_get_review_of(
	ClawtMailboxItem *self
){
	g_return_val_if_fail(self != NULL, 0);

	return self->review_of;
}

void
clawt_mailbox_item_set_review_of(
	ClawtMailboxItem *self,
	guint             review_of
){
	g_return_if_fail(self != NULL);

	self->review_of = review_of;
}

gint64
clawt_mailbox_item_get_stuck_since(
	ClawtMailboxItem *self
){
	g_return_val_if_fail(self != NULL, 0);

	return self->stuck_since;
}

void
clawt_mailbox_item_set_stuck_since(
	ClawtMailboxItem *self,
	gint64            stuck_since
){
	g_return_if_fail(self != NULL);

	self->stuck_since = MAX(stuck_since, 0);
}

gboolean
clawt_mailbox_item_get_operator_typed(
	ClawtMailboxItem *self
){
	g_return_val_if_fail(self != NULL, FALSE);

	return self->operator_typed;
}

void
clawt_mailbox_item_set_operator_typed(
	ClawtMailboxItem *self,
	gboolean          operator_typed
){
	g_return_if_fail(self != NULL);

	self->operator_typed = operator_typed;
}

gboolean
clawt_mailbox_item_get_one_way(
	ClawtMailboxItem *self
){
	g_return_val_if_fail(self != NULL, FALSE);
	return self->one_way;
}

void
clawt_mailbox_item_set_one_way(
	ClawtMailboxItem *self,
	gboolean          one_way
){
	g_return_if_fail(self != NULL);
	self->one_way = one_way;
}

gboolean
clawt_mailbox_items_one_way_about(
	GPtrArray   *items,
	const gchar *task_id
){
	gboolean saw = FALSE;
	guint i;

	if (items == NULL)
		return FALSE;

	/*
	 * Other work for this task decides.  A delivery about a different
	 * task is not that work, and with no task named every delivery in
	 * the turn is.
	 */
	for (i = 0; i < items->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(items, i);
		const gchar *item_task;

		if (item == NULL)
			continue;

		item_task = clawt_mailbox_item_get_task_id(item);

		if (task_id != NULL && g_strcmp0(item_task, task_id) != 0)
			continue;

		saw = TRUE;

		if (!clawt_mailbox_item_get_one_way(item))
			return FALSE;
	}

	return saw;
}

gboolean
clawt_mailbox_item_get_consult(
	ClawtMailboxItem *self
){
	g_return_val_if_fail(self != NULL, FALSE);
	return self->consult;
}

void
clawt_mailbox_item_set_consult(
	ClawtMailboxItem *self,
	gboolean          consult
){
	g_return_if_fail(self != NULL);
	self->consult = consult;
}

guint
clawt_mailbox_item_get_round(
	ClawtMailboxItem *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->round;
}

const gchar *
clawt_mailbox_item_get_chain(
	ClawtMailboxItem *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->chain;
}

void
clawt_mailbox_item_set_round_chain(
	ClawtMailboxItem *self,
	guint             round,
	const gchar      *chain
){
	g_return_if_fail(self != NULL);

	self->round = round;
	g_free(self->chain);
	self->chain = (chain != NULL && *chain != '\0') ? g_strdup(chain) : NULL;
}

guint
clawt_mailbox_item_get_replays(
	ClawtMailboxItem *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->replays;
}

void
clawt_mailbox_item_set_replays(
	ClawtMailboxItem *self,
	guint             replays
){
	g_return_if_fail(self != NULL);
	self->replays = replays;
}

const gchar *
clawt_mailbox_item_get_message_id(
	ClawtMailboxItem *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->message_id;
}

void
clawt_mailbox_item_set_message_id(
	ClawtMailboxItem *self,
	const gchar      *message_id
){
	g_return_if_fail(self != NULL);
	g_free(self->message_id);
	self->message_id = (message_id != NULL && *message_id != '\0')
		? g_strdup(message_id) : NULL;
}

gchar *
clawt_mailbox_item_dup_delivered_body(
	ClawtMailboxItem *self
){
	const gchar *from;

	g_return_val_if_fail(self != NULL, NULL);

	/*
	 * Two senders are spared, and a flag.  The daemon's own notices are
	 * its voice.  The operator is who the marker answers to, and the
	 * clients put CLAWT_ATTACHMENT_MARKER -- itself a [clawtilla] line
	 * -- into what the operator sends.  A body the daemon composed
	 * under somebody else's name (an assignment, a handoff) carries
	 * genuine lines of its own, and its composer escaped what it quoted.
	 * Everybody else -- a peer, a Grok bot, a trigger -- is escaped
	 * whole.
	 */
	from = self->from;

	if (g_strcmp0(from, CLAWT_SYSTEM_SENDER) == 0 ||
		g_strcmp0(from, "user") == 0 || self->composed)
		return g_strdup(self->body);

	return clawt_preamble_escape(self->body);
}

gboolean
clawt_mailbox_item_is_resume(
	ClawtMailboxItem *self
){
	g_return_val_if_fail(self != NULL, FALSE);

	return g_strcmp0(self->subject, CLAWT_MAILBOX_RESUME_SUBJECT) == 0;
}

gboolean
clawt_mailbox_item_is_work(
	ClawtMailboxItem *self
){
	g_return_val_if_fail(self != NULL, FALSE);

	return g_strcmp0(self->subject, CLAWT_MAILBOX_WORK_SUBJECT) == 0;
}

gint64
clawt_mailbox_item_get_created_at(ClawtMailboxItem *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->created_at;
}

gint64
clawt_mailbox_item_get_not_before(ClawtMailboxItem *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->not_before;
}

gint64
clawt_mailbox_item_get_expires_at(ClawtMailboxItem *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->expires_at;
}

void
clawt_mailbox_item_set_priority(ClawtMailboxItem *self, ClawtPriority priority)
{
    g_return_if_fail(self != NULL);
    self->priority = priority;
}

void
clawt_mailbox_item_set_state(ClawtMailboxItem *self, ClawtMailboxState state)
{
    g_return_if_fail(self != NULL);
    self->state = state;
}

void
clawt_mailbox_item_set_depth(ClawtMailboxItem *self, gint depth)
{
    g_return_if_fail(self != NULL);
    self->depth = depth;
}

void
clawt_mailbox_item_set_attempts(ClawtMailboxItem *self, gint attempts)
{
    g_return_if_fail(self != NULL);
    self->attempts = attempts;
}

void
clawt_mailbox_item_set_created_at(ClawtMailboxItem *self, gint64 when)
{
    g_return_if_fail(self != NULL);
    self->created_at = when;
}

void
clawt_mailbox_item_set_not_before(ClawtMailboxItem *self, gint64 when)
{
    g_return_if_fail(self != NULL);
    self->not_before = when;
}

void
clawt_mailbox_item_set_expires_at(ClawtMailboxItem *self, gint64 when)
{
    g_return_if_fail(self != NULL);
    self->expires_at = when;
}
