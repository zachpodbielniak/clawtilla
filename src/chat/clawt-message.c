/*
 * clawt-message.c - One message in a room
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "chat/clawt-message.h"

struct _ClawtMessage {
    gint ref_count;

    gchar *id;
    gchar *room_id;
    gchar *sender_id;
    gchar *sender_name;
    gchar *body;
    gchar *task_id;
    gchar *parent_id;
    gchar *only_for;
	gchar *delivered_body;
	gchar *answer_from;
	gchar *forked_from;
	gchar *waiting_on;
	gchar *reply_to;
	gchar *request_room;
	gchar *request_origin;
	gchar *request_task;
    gchar *model;
	gchar *once_key;

    gint64        timestamp;
    gint          depth;
    ClawtPriority priority;
    gboolean      invites_reply;
	gboolean      by_hand;
	gboolean      composed;
	gboolean      work;
	gboolean      redelivery;
	gboolean      hand_over;
	gboolean      wait_question;
	gboolean      one_way;
	gboolean      operator_typed;
	gint64        stuck_since;
	guint         review_of;
	guint         brief;    /* the owner round a brief is for, or 0 */
	gboolean      acknowledged;
	guint         merged;
	ClawtConsultRole consult;
	gboolean      interrupted;

	/* A group room's round, and the thread of replies within it. */
	guint         round;
	gchar        *chain;
	gchar        *skipped;
	gchar        *skip_reason;

	/* Steered into a running turn: libreclaw's outcome, or NULL. */
	gchar        *steered;

	/* Emoji reactions (ClawtReaction*), oldest first; NULL for none.
	 * At most one per sender and emoji (Since 0.83.0). */
	GPtrArray    *reactions;

	/*
	 * A cross-talk summary's jump targets: the Flow rooms and the first
	 * message of each exchange, space-separated and paired by position.
	 */
	gchar        *crosstalk_rooms;
	gchar        *crosstalk_messages;

	/*
	 * A change note: the kind of change (a ClawtChangeKind nick) and
	 * who made it.  Both or neither.
	 */
	gchar        *change;
	gchar        *change_actor;
};

static ClawtMessage *
clawt_message_ref(ClawtMessage *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    g_atomic_int_inc(&self->ref_count);
    return self;
}

G_DEFINE_BOXED_TYPE(ClawtMessage, clawt_message,
                    clawt_message_ref, clawt_message_free)

ClawtMessage *
clawt_message_new(const gchar *room_id,
                  const gchar *sender_id,
                  const gchar *body)
{
    ClawtMessage *self;

    g_return_val_if_fail(body != NULL, NULL);

    self = g_new0(ClawtMessage, 1);
    self->ref_count = 1;
    self->id = clawt_generate_id(NULL);
    self->room_id = g_strdup(room_id);
    self->sender_id = g_strdup(sender_id);
    self->body = g_strdup(body);
    self->timestamp = g_get_real_time() / G_USEC_PER_SEC;

    /*
     * Named rather than left to g_new0().  Zero is CLAWT_PRIORITY_LOW,
     * which is the band drop-oldest sheds first -- the opposite of a
     * neutral default, and not something to arrive at by accident.
     */
    self->priority = CLAWT_PRIORITY_NORMAL;

    /*
     * A message invites a reply unless whoever made it says otherwise.
     *
     * Deliberate messages -- an agent calling clawtilla_message_agent, an
     * operator typing -- are the ones that arrive here, and every one of
     * them is somebody choosing to write.  The exception is the reply
     * itself, built in the daemon's link handler, which clears this: see
     * clawt_message_set_invites_reply().
     */
    self->invites_reply = TRUE;

    return self;
}

ClawtMessage *
clawt_message_copy(ClawtMessage *self)
{
    ClawtMessage *copy;

    g_return_val_if_fail(self != NULL, NULL);

    copy = g_new0(ClawtMessage, 1);
    copy->ref_count = 1;
    copy->id = g_strdup(self->id);
    copy->room_id = g_strdup(self->room_id);
    copy->sender_id = g_strdup(self->sender_id);
    copy->sender_name = g_strdup(self->sender_name);
    copy->body = g_strdup(self->body);
    copy->task_id = g_strdup(self->task_id);
    copy->model = g_strdup(self->model);
	copy->once_key = g_strdup(self->once_key);
	copy->work = self->work;
    copy->parent_id = g_strdup(self->parent_id);
    copy->only_for = g_strdup(self->only_for);
	copy->delivered_body = g_strdup(self->delivered_body);
	copy->answer_from = g_strdup(self->answer_from);
	copy->forked_from = g_strdup(self->forked_from);
	copy->waiting_on = g_strdup(self->waiting_on);
	copy->reply_to = g_strdup(self->reply_to);
	copy->request_room = g_strdup(self->request_room);
	copy->request_origin = g_strdup(self->request_origin);
	copy->request_task = g_strdup(self->request_task);
    copy->timestamp = self->timestamp;
    copy->depth = self->depth;
    copy->priority = self->priority;
    copy->invites_reply = self->invites_reply;
	copy->by_hand = self->by_hand;
	copy->composed = self->composed;
	copy->redelivery = self->redelivery;
	copy->hand_over = self->hand_over;
	copy->wait_question = self->wait_question;
	copy->one_way = self->one_way;
	copy->operator_typed = self->operator_typed;
	copy->stuck_since = self->stuck_since;
	copy->review_of = self->review_of;
	copy->brief = self->brief;
	copy->acknowledged = self->acknowledged;
	copy->merged = self->merged;
	copy->consult = self->consult;
	copy->interrupted = self->interrupted;
	copy->round = self->round;
	copy->chain = g_strdup(self->chain);
	copy->steered = g_strdup(self->steered);
	if (self->reactions != NULL) {
		guint ri;

		copy->reactions = g_ptr_array_new_with_free_func(
			(GDestroyNotify)clawt_reaction_free);
		for (ri = 0; ri < self->reactions->len; ri++)
			g_ptr_array_add(copy->reactions, clawt_reaction_copy(
				g_ptr_array_index(self->reactions, ri)));
	}
	copy->crosstalk_rooms = g_strdup(self->crosstalk_rooms);
	copy->crosstalk_messages = g_strdup(self->crosstalk_messages);
	copy->change = g_strdup(self->change);
	copy->change_actor = g_strdup(self->change_actor);
	copy->skipped = g_strdup(self->skipped);
	copy->skip_reason = g_strdup(self->skip_reason);

    return copy;
}

void
clawt_message_set_sender_id(ClawtMessage *self, const gchar *sender_id)
{
    g_return_if_fail(self != NULL);
    g_return_if_fail(sender_id != NULL);

    g_free(self->sender_id);
    self->sender_id = g_strdup(sender_id);
}

void
clawt_message_free(ClawtMessage *self)
{
    if (self == NULL)
        return;

    if (!g_atomic_int_dec_and_test(&self->ref_count))
        return;

    g_free(self->id);
    g_free(self->room_id);
    g_free(self->sender_id);
    g_free(self->sender_name);
    g_free(self->body);
    g_free(self->task_id);
    g_free(self->model);
	g_free(self->once_key);
    g_free(self->parent_id);
    g_free(self->only_for);
	g_free(self->delivered_body);
	g_free(self->answer_from);
	g_free(self->forked_from);
	g_free(self->waiting_on);
	g_free(self->reply_to);
	g_free(self->request_room);
	g_free(self->request_origin);
	g_free(self->request_task);
	g_free(self->chain);
	g_free(self->steered);
	g_clear_pointer(&self->reactions, g_ptr_array_unref);
	g_free(self->crosstalk_rooms);
	g_free(self->crosstalk_messages);
	g_free(self->change);
	g_free(self->change_actor);
	g_free(self->skipped);
	g_free(self->skip_reason);
    g_free(self);
}

#define GETTER(name, field)                                     \
    const gchar *                                               \
    clawt_message_get_##name(ClawtMessage *self)                \
    {                                                           \
        g_return_val_if_fail(self != NULL, NULL);               \
        return self->field;                                     \
    }

GETTER(id, id)
GETTER(room_id, room_id)
GETTER(sender_id, sender_id)
GETTER(sender_name, sender_name)
GETTER(body, body)
GETTER(task_id, task_id)
GETTER(parent_id, parent_id)
GETTER(reply_to, reply_to)
GETTER(request_room, request_room)
GETTER(request_origin, request_origin)
GETTER(request_task, request_task)
GETTER(model, model)

#undef GETTER

#define SETTER(name, field)                                     \
    void                                                        \
    clawt_message_set_##name(ClawtMessage *self,                \
                             const gchar  *value)               \
    {                                                           \
        g_return_if_fail(self != NULL);                         \
        g_free(self->field);                                    \
        self->field = g_strdup(value);                          \
    }

SETTER(id, id)
SETTER(room_id, room_id)
SETTER(sender_name, sender_name)
SETTER(task_id, task_id)
SETTER(parent_id, parent_id)
SETTER(only_for, only_for)
SETTER(delivered_body, delivered_body)
SETTER(answer_from, answer_from)
SETTER(forked_from, forked_from)
SETTER(waiting_on, waiting_on)
SETTER(reply_to, reply_to)
SETTER(model, model)

#undef SETTER

/* Keep the originating turn together when a request or answer is copied. */
void
clawt_message_set_request_context(ClawtMessage *self, const gchar *room,
	const gchar *origin, const gchar *task_id)
{
	g_return_if_fail(self != NULL);
	g_free(self->request_room);
	g_free(self->request_origin);
	g_free(self->request_task);
	self->request_room = g_strdup(room);
	self->request_origin = g_strdup(origin);
	self->request_task = g_strdup(task_id);
}

const gchar *
clawt_message_get_only_for(ClawtMessage *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->only_for;
}

gboolean
clawt_message_is_from_system(ClawtMessage *self)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return g_strcmp0(self->sender_id, CLAWT_SYSTEM_SENDER) == 0;
}

gint64
clawt_message_get_timestamp(ClawtMessage *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->timestamp;
}

gint
clawt_message_get_depth(ClawtMessage *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->depth;
}

void
clawt_message_set_timestamp(ClawtMessage *self, gint64 timestamp)
{
    g_return_if_fail(self != NULL);
    self->timestamp = timestamp;
}

void
clawt_message_set_depth(ClawtMessage *self, gint depth)
{
    g_return_if_fail(self != NULL);
    self->depth = depth;
}

gboolean
clawt_message_get_invites_reply(ClawtMessage *self)
{
    g_return_val_if_fail(self != NULL, TRUE);
    return self->invites_reply;
}

void
clawt_message_set_invites_reply(ClawtMessage *self, gboolean invites)
{
    g_return_if_fail(self != NULL);
    self->invites_reply = invites;
}

gboolean
clawt_message_get_by_hand(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, FALSE);
	return self->by_hand;
}

void
clawt_message_set_by_hand(
	ClawtMessage *self,
	gboolean      by_hand
){
	g_return_if_fail(self != NULL);
	self->by_hand = by_hand;
}

gboolean
clawt_message_get_composed(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, FALSE);
	return self->composed;
}

void
clawt_message_set_composed(
	ClawtMessage *self,
	gboolean      composed
){
	g_return_if_fail(self != NULL);
	self->composed = composed;
}

gboolean
clawt_message_get_redelivery(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, FALSE);
	return self->redelivery;
}

void
clawt_message_set_redelivery(
	ClawtMessage *self,
	gboolean      redelivery
){
	g_return_if_fail(self != NULL);
	self->redelivery = redelivery;
}

gboolean
clawt_message_get_hand_over(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, FALSE);
	return self->hand_over;
}

void
clawt_message_set_hand_over(
	ClawtMessage *self,
	gboolean      hand_over
){
	g_return_if_fail(self != NULL);
	self->hand_over = hand_over;
}

gboolean
clawt_message_get_wait_question(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, FALSE);
	return self->wait_question;
}

void
clawt_message_set_wait_question(
	ClawtMessage *self,
	gboolean      wait_question
){
	g_return_if_fail(self != NULL);
	self->wait_question = wait_question;
}

ClawtPriority
clawt_message_get_priority(ClawtMessage *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_PRIORITY_NORMAL);
    return self->priority;
}

void
clawt_message_set_priority(ClawtMessage *self, ClawtPriority priority)
{
    g_return_if_fail(self != NULL);
    self->priority = priority;
}

gboolean
clawt_message_priority_from_nick(const gchar    *nick,
                                 ClawtPriority  *out_priority,
                                 gchar         **out_refusal)
{
    gint band = CLAWT_PRIORITY_NORMAL;

    g_return_val_if_fail(out_priority != NULL, FALSE);

    *out_priority = CLAWT_PRIORITY_NORMAL;

    if (nick == NULL || *nick == '\0')
        return TRUE;

    /*
     * clawt_enum_from_nick() rather than g_enum_get_value_by_nick(),
     * because the latter's case-insensitivity arrived in a particular
     * GLib and whether "Urgent" is accepted must not depend on which one
     * this was built against.
     */
    if (!clawt_enum_from_nick(CLAWT_TYPE_PRIORITY, nick, &band)) {
        if (out_refusal != NULL) {
            g_autofree gchar *bands =
                clawt_enum_nick_list(CLAWT_TYPE_PRIORITY);

            *out_refusal = g_strdup_printf(
                "'%s' is not a priority. It is one of %s -- leave it out "
                "for normal. Nothing was sent, so send it again with a "
                "band from that list.", nick, bands);
        }

        return FALSE;
    }

    *out_priority = (ClawtPriority)band;

    return TRUE;
}

gchar *
clawt_message_body_fingerprint(ClawtMessage *self)
{
    g_autofree gchar *combined = NULL;

    g_return_val_if_fail(self != NULL, NULL);

    /*
     * Sender and room are part of it, not just the body.  Two agents both
     * saying "on it" is normal; one agent saying "on it" in the same room
     * for the fourth time is a loop.
     *
     * And the task it names: two agents share one direct room for every
     * task between them, and "please carry on" said once for each of two
     * tasks was taken for a repeat (VENTURE #916).
     */
    combined = g_strdup_printf("%s\x1f%s\x1f%s\x1f%s",
                               self->sender_id != NULL ? self->sender_id : "",
                               self->room_id != NULL ? self->room_id : "",
                               self->task_id != NULL ? self->task_id : "",
                               self->body != NULL ? self->body : "");

    return g_compute_checksum_for_string(G_CHECKSUM_SHA256, combined, -1);
}

gboolean
clawt_unread_should_count(const gchar *room_id, const gchar *viewing_room,
                          const gchar *from, gint64 event_ts,
                          gint64 connected_at, GHashTable *rows)
{
    if (room_id == NULL || from == NULL)
        return FALSE;

    /* The operator's own turn. */
    if (g_strcmp0(from, "user") == 0)
        return FALSE;

    /* The conversation on screen; the transcript's own rule has that. */
    if (viewing_room != NULL && g_strcmp0(room_id, viewing_room) == 0)
        return FALSE;

    /*
     * Replayed rather than new.  Replayed events keep their original
     * timestamps, which is the whole of the test.
     */
    if (event_ts > 0 && event_ts < connected_at)
        return FALSE;

    /*
     * And a room somebody can actually open to clear it.
     *
     * Peer traffic between two agents, and every routine's and
     * trigger's room, has no row in either sidebar -- so a count
     * against it can only ever go up.  It used to be excluded by each
     * client resolving the room to an agent first, which is exactly why
     * counting group rooms dropped it: a group resolves to no agent.
     */
    if (rows == NULL || !g_hash_table_contains(rows, room_id))
        return FALSE;

    return TRUE;
}

gboolean
clawt_unread_should_count_message(const gchar *room_id,
                                  const gchar *viewing_room,
                                  const gchar *from,
                                  const gchar *change,
                                  gint64       event_ts,
                                  gint64       connected_at,
                                  GHashTable  *rows)
{
    if (change != NULL && *change != '\0')
        return FALSE;

    return clawt_unread_should_count(room_id, viewing_room, from, event_ts,
                                     connected_at, rows);
}

gint
clawt_unread_rule_index(JsonArray *messages, const gchar *read_upto)
{
    guint length;
    guint start = 0;
    guint i;

    /* A daemon that holds no marks: nothing true to say. */
    if (messages == NULL || read_upto == NULL)
        return -1;

    length = json_array_get_length(messages);

    /*
     * Where the unread run can begin: just after the marked message,
     * or -- when the mark is not among these -- after every message
     * whose id sorts at or before it.  An empty mark is a room never
     * read, and every message is after it.
     */
    if (*read_upto != '\0') {
        for (i = length; i > 0; i--) {
            JsonObject *message = json_array_get_object_element(messages,
                                                                i - 1);
            const gchar *id = (message != NULL &&
                               json_object_has_member(message, "id"))
                ? json_object_get_string_member(message, "id") : NULL;

            if (id != NULL && g_strcmp0(id, read_upto) <= 0) {
                start = i;
                break;
            }
        }
    }

    for (i = start; i < length; i++) {
        JsonObject *message = json_array_get_object_element(messages, i);
        const gchar *sender = (message != NULL &&
                               json_object_has_member(message, "sender"))
            ? json_object_get_string_member(message, "sender") : NULL;

        /*
         * Not a change note either: it is never counted as unread, so a
         * rule above one would announce new messages that no badge ever
         * said were there.
         */
        if (message != NULL && json_object_has_member(message, "change"))
            continue;

        if (sender != NULL && g_strcmp0(sender, "user") != 0)
            return (gint)i;
    }

    return -1;
}

gboolean
clawt_unread_seed(GHashTable  *unread,
                  JsonArray   *rooms,
                  GHashTable  *rows,
                  const gchar *viewing_room)
{
    gboolean supplied = FALSE;
    guint i;

    if (unread == NULL || rooms == NULL)
        return FALSE;

    for (i = 0; i < json_array_get_length(rooms); i++) {
        JsonObject *room = json_array_get_object_element(rooms, i);
        const gchar *id;
        gint64 count;

        if (room == NULL || !json_object_has_member(room, "unread"))
            continue;

        supplied = TRUE;
        id = json_object_has_member(room, "id")
            ? json_object_get_string_member(room, "id") : NULL;

        /*
         * Only rooms with a row: the same restriction the live rule
         * makes, so a count can always be cleared by clicking what it
         * is drawn on.
         */
        if (id == NULL || rows == NULL || !g_hash_table_contains(rows, id))
            continue;

        count = json_object_get_int_member(room, "unread");

        if (count <= 0 || g_strcmp0(id, viewing_room) == 0)
            g_hash_table_remove(unread, id);
        else
            g_hash_table_insert(unread, g_strdup(id),
                                GUINT_TO_POINTER((guint)count));
    }

    return supplied;
}

gchar *
clawt_agent_menu_read_label(guint unread)
{
    if (unread == 0)
        return g_strdup("Mark as read");

    return g_strdup_printf("Mark as read (%u)", unread);
}

gchar *
clawt_agent_menu_mute_label(gboolean muted)
{
    return g_strdup(muted ? "Unmute" : "Mute notifications");
}

gchar *
clawt_unread_room_agent(const gchar *room_id)
{
    g_auto(GStrv) parts = NULL;

    if (room_id == NULL || !g_str_has_prefix(room_id, "dm:"))
        return NULL;

    /*
     * Three parts exactly: "dm", then the sorted pair.  Anything else is
     * not a name clawt_room_manager_direct_id() makes, and guessing at
     * one would mute a room nobody asked about.
     */
    parts = g_strsplit(room_id, ":", -1);

    if (g_strv_length(parts) != 3)
        return NULL;

    if (g_strcmp0(parts[1], "user") == 0 && g_strcmp0(parts[2], "user") != 0)
        return g_strdup(parts[2]);

    if (g_strcmp0(parts[2], "user") == 0 && g_strcmp0(parts[1], "user") != 0)
        return g_strdup(parts[1]);

    return NULL;
}

guint
clawt_unread_total(GHashTable *unread, GHashTable *muted)
{
    GHashTableIter iter;
    gpointer key;
    gpointer value;
    guint total = 0;

    if (unread == NULL)
        return 0;

    g_hash_table_iter_init(&iter, unread);

    while (g_hash_table_iter_next(&iter, &key, &value)) {
        if (muted != NULL && g_hash_table_size(muted) > 0) {
            g_autofree gchar *agent = clawt_unread_room_agent(key);

            if (agent != NULL && g_hash_table_contains(muted, agent))
                continue;
        }

        total += GPOINTER_TO_UINT(value);
    }

    return total;
}

gboolean
clawt_transcript_is_at_bottom(gdouble value, gdouble upper, gdouble page_size)
{
    gdouble bottom = upper - page_size;

    /*
     * Shorter than the viewport: there is nowhere else to be.
     *
     * The comparison below already answers this correctly -- a negative
     * bottom is less than the tolerance -- so this is not a fix.  It says
     * the intent out loud, because a case that is right by accident is
     * one a later edit breaks without noticing.
     */
    if (bottom <= 0.0)
        return TRUE;

    return (bottom - value) < CLAWT_TRANSCRIPT_FOLLOW_TOLERANCE;
}

/*
 * reply: none.  Kept apart from invites_reply because the two say
 * different things to the recipient: a cleared invite on its own means
 * "this is somebody answering you", which is a lie about an FYI, and the
 * preamble has to be able to tell a notice from an answer.
 */
gboolean
clawt_message_get_operator_typed(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, FALSE);

	return self->operator_typed;
}

void
clawt_message_set_operator_typed(
	ClawtMessage *self,
	gboolean      operator_typed
){
	g_return_if_fail(self != NULL);

	self->operator_typed = operator_typed;
}

guint
clawt_message_get_brief(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, 0);

	return self->brief;
}

void
clawt_message_set_brief(
	ClawtMessage *self,
	guint brief
){
	g_return_if_fail(self != NULL);

	self->brief = brief;
}

gboolean
clawt_message_get_work(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, FALSE);

	return self->work;
}

void
clawt_message_set_work(
	ClawtMessage *self,
	gboolean      work
){
	g_return_if_fail(self != NULL);

	self->work = work;
}

const gchar *
clawt_message_get_once_key(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->once_key;
}

void
clawt_message_set_once_key(
	ClawtMessage *self,
	const gchar  *once_key
){
	g_return_if_fail(self != NULL);

	g_free(self->once_key);
	self->once_key = g_strdup(once_key);
}

/*
 * The review a review request asks for (VENTURE #943): a condition on its
 * delivery too, as the stall below is.
 */
guint
clawt_message_get_review_of(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, 0);

	return self->review_of;
}

void
clawt_message_set_review_of(
	ClawtMessage *self,
	guint         review_of
){
	g_return_if_fail(self != NULL);

	self->review_of = review_of;
}

/*
 * The stall a stuck notice reports (VENTURE #457): only a condition on
 * its delivery, carried onto the mailbox item by the router.
 */
gint64
clawt_message_get_stuck_since(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, 0);

	return self->stuck_since;
}

void
clawt_message_set_stuck_since(
	ClawtMessage *self,
	gint64        stuck_since
){
	g_return_if_fail(self != NULL);

	self->stuck_since = MAX(stuck_since, 0);
}

gboolean
clawt_message_get_one_way(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, FALSE);

	return self->one_way;
}

void
clawt_message_set_one_way(
	ClawtMessage *self,
	gboolean      one_way
){
	g_return_if_fail(self != NULL);

	self->one_way = one_way;

	/*
	 * A one-way message never invites an answer: the two are set
	 * together so no caller can produce the contradiction.
	 */
	if (one_way)
		self->invites_reply = FALSE;
}

gboolean
clawt_message_get_acknowledged(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, FALSE);

	return self->acknowledged;
}

void
clawt_message_set_acknowledged(
	ClawtMessage *self,
	gboolean      acknowledged
){
	g_return_if_fail(self != NULL);

	self->acknowledged = acknowledged;
}

guint
clawt_message_get_merged(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, 0);

	return self->merged;
}

void
clawt_message_set_merged(
	ClawtMessage *self,
	guint         parts
){
	g_return_if_fail(self != NULL);

	self->merged = parts;
}

gboolean
clawt_message_get_interrupted(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, FALSE);

	return self->interrupted;
}

void
clawt_message_set_interrupted(
	ClawtMessage *self,
	gboolean      interrupted
){
	g_return_if_fail(self != NULL);

	self->interrupted = interrupted;
}

const gchar *
clawt_message_get_steered(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->steered;
}

void
clawt_message_set_steered(
	ClawtMessage *self,
	const gchar  *outcome
){
	g_return_if_fail(self != NULL);

	g_free(self->steered);
	self->steered = (outcome != NULL && *outcome != '\0')
		? g_strdup(outcome) : NULL;
}

GPtrArray *
clawt_message_get_reactions(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->reactions;
}

/* The index of @sender_id's @emoji in the reactions, or -1. */
static gint
reaction_index(
	ClawtMessage *self,
	const gchar  *sender_id,
	const gchar  *emoji
){
	guint i;

	if (self->reactions == NULL)
		return -1;

	for (i = 0; i < self->reactions->len; i++) {
		ClawtReaction *r = g_ptr_array_index(self->reactions, i);

		if (g_strcmp0(clawt_reaction_get_sender_id(r), sender_id) == 0 &&
		    g_strcmp0(clawt_reaction_get_emoji(r), emoji) == 0)
			return (gint)i;
	}
	return -1;
}

gboolean
clawt_message_has_reaction(
	ClawtMessage *self,
	const gchar  *sender_id,
	const gchar  *emoji
){
	g_return_val_if_fail(self != NULL, FALSE);

	return reaction_index(self, sender_id, emoji) >= 0;
}

gboolean
clawt_message_add_reaction(
	ClawtMessage        *self,
	const ClawtReaction *reaction
){
	g_return_val_if_fail(self != NULL, FALSE);
	g_return_val_if_fail(reaction != NULL, FALSE);

	/* One per sender and emoji: a second identical one is no change. */
	if (reaction_index(self, clawt_reaction_get_sender_id(reaction),
	                   clawt_reaction_get_emoji(reaction)) >= 0)
		return FALSE;

	if (self->reactions == NULL)
		self->reactions = g_ptr_array_new_with_free_func(
			(GDestroyNotify)clawt_reaction_free);
	g_ptr_array_add(self->reactions, clawt_reaction_copy(reaction));
	return TRUE;
}

gboolean
clawt_message_remove_reaction(
	ClawtMessage *self,
	const gchar  *sender_id,
	const gchar  *emoji
){
	gint at;

	g_return_val_if_fail(self != NULL, FALSE);

	at = reaction_index(self, sender_id, emoji);
	if (at < 0)
		return FALSE;

	g_ptr_array_remove_index(self->reactions, (guint)at);
	if (self->reactions->len == 0)
		g_clear_pointer(&self->reactions, g_ptr_array_unref);
	return TRUE;
}

const gchar *
clawt_message_get_crosstalk_rooms(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->crosstalk_rooms;
}

const gchar *
clawt_message_get_crosstalk_messages(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->crosstalk_messages;
}

void
clawt_message_set_crosstalk(
	ClawtMessage *self,
	const gchar  *rooms,
	const gchar  *messages
){
	g_return_if_fail(self != NULL);

	g_clear_pointer(&self->crosstalk_rooms, g_free);
	g_clear_pointer(&self->crosstalk_messages, g_free);

	/*
	 * Both or neither: a message id with no room has nowhere to open,
	 * and a client pairing the two lists by position must never find
	 * one longer than the other because a half was dropped here.
	 */
	if (rooms == NULL || *rooms == '\0')
		return;

	self->crosstalk_rooms = g_strdup(rooms);
	self->crosstalk_messages = g_strdup(messages != NULL ? messages : "");
}

const gchar *
clawt_message_get_change(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->change;
}

const gchar *
clawt_message_get_change_actor(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->change_actor;
}

void
clawt_message_set_change(
	ClawtMessage *self,
	const gchar  *kind,
	const gchar  *actor
){
	g_return_if_fail(self != NULL);

	g_clear_pointer(&self->change, g_free);
	g_clear_pointer(&self->change_actor, g_free);

	/* Both or neither, as the crosstalk pair is. */
	if (kind == NULL || *kind == '\0')
		return;

	self->change = g_strdup(kind);
	self->change_actor = g_strdup(actor != NULL ? actor : "");
}

guint
clawt_message_get_round(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, 0);

	return self->round;
}

void
clawt_message_set_round(
	ClawtMessage *self,
	guint         round
){
	g_return_if_fail(self != NULL);

	self->round = round;
}

const gchar *
clawt_message_get_chain(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->chain;
}

void
clawt_message_set_chain(
	ClawtMessage *self,
	const gchar  *chain
){
	g_return_if_fail(self != NULL);

	g_free(self->chain);
	self->chain = (chain != NULL && *chain != '\0') ? g_strdup(chain) : NULL;
}

const gchar *
clawt_message_get_skipped(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->skipped;
}

const gchar *
clawt_message_get_skip_reason(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->skip_reason;
}

void
clawt_message_set_skipped(
	ClawtMessage *self,
	const gchar  *skipped,
	const gchar  *reason
){
	g_return_if_fail(self != NULL);

	g_free(self->skipped);
	g_free(self->skip_reason);

	/* The two travel together: a reason about nobody says nothing. */
	if (skipped == NULL || *skipped == '\0') {
		self->skipped = NULL;
		self->skip_reason = NULL;
		return;
	}

	self->skipped = g_strdup(skipped);
	self->skip_reason = g_strdup(reason);
}

const gchar *
clawt_message_get_delivered_body(ClawtMessage *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->delivered_body;
}

const gchar *
clawt_message_get_answer_from(ClawtMessage *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->answer_from;
}

const gchar *
clawt_message_get_forked_from(ClawtMessage *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->forked_from;
}

const gchar *
clawt_message_get_waiting_on(ClawtMessage *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->waiting_on;
}

gchar *
clawt_message_answer_label(const gchar *answer_from)
{
	return g_strdup_printf("Answer from %s",
		(answer_from != NULL && *answer_from != '\0') ? answer_from
		                                               : "a teammate");
}

gchar *
clawt_message_waiting_note(const gchar *waiting_on)
{
	return g_strdup_printf("Waiting on %s \xe2\x80\x94 the answer will "
	                       "arrive here",
		(waiting_on != NULL && *waiting_on != '\0') ? waiting_on
		                                             : "a teammate");
}

const gchar *
clawt_message_waiting_tooltip(void)
{
	return "This turn asked a teammate something and ended. The answer "
	       "comes back to this conversation and starts the agent's next "
	       "turn here.";
}

const gchar *
clawt_message_ack_label(void)
{
	return "acknowledged (no wake)";
}

const gchar *
clawt_message_interrupted_label(void)
{
	return "interrupted \xe2\x80\x94 not resumed";
}

const gchar *
clawt_message_interrupted_tooltip(void)
{
	return "A restart or a stop cut this turn short. It is not rerun, so "
	       "nothing it already did outside the fleet is done twice. Check "
	       "what was done and ask again if it still needs doing.";
}

const gchar *
clawt_message_ack_tooltip(void)
{
	return "This answer only acknowledged a message, so clawtilla recorded "
	       "it here instead of waking the agent that asked. That agent "
	       "is told about it on its next turn.";
}

ClawtConsultRole
clawt_message_get_consult(
	ClawtMessage *self
){
	g_return_val_if_fail(self != NULL, CLAWT_CONSULT_NONE);

	return self->consult;
}

void
clawt_message_set_consult(
	ClawtMessage     *self,
	ClawtConsultRole  role
){
	g_return_if_fail(self != NULL);

	self->consult = role;
}

/*
 * An int rather than the enum, because the clients read the role back
 * off the wire as a plain integer and a value from a newer daemon must
 * fall through to "no label" rather than be cast into a role it is not.
 */
const gchar *
clawt_message_consult_label(
	gint role
){
	switch (role) {
	case CLAWT_CONSULT_ASKED:
		return "consultation";
	case CLAWT_CONSULT_ANSWERED:
		return "consultation answer";
	default:
		return NULL;
	}
}

const gchar *
clawt_message_consult_tooltip(void)
{
	return "A consultation: the agent asked was offered no tool that "
	       "acts -- no delegation, no messaging, no connector writes, no "
	       "commands -- so it could only answer from what it knows or can "
	       "read.";
}
