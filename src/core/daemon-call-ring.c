/*
 * daemon-call-ring.c - An agent calls the operator
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * clawtilla_call_user.  A ring goes to every client of ours, to the
 * notifiers, and over Matrix when calls.matrix_user is set; the first to
 * answer has the call, and the rest stop.  The tool answers when it is
 * known which.  One that nobody takes is a message in the chat, so that
 * nothing an agent thought worth a call is lost by being out of the room.
 *
 * There is one ring at a time, for the whole fleet: there is one operator.
 */

#include "clawtilla.h"

#include <string.h>

#include "core/clawt-daemon-private.h"
#include "core/daemon-call.h"

/* What may be written about a call, in characters. */
#define REASON_CHARS (200)
#define SAY_CHARS    (500)
#define NOTES_CHARS  (4000)

/* calls.ring_seconds, whatever it says. */
#define RING_LEAST (10)
#define RING_MOST  (120)

#define HOUR_US ((gint64)3600 * G_USEC_PER_SEC)

typedef struct {
	ClawtDaemon        *daemon;
	gchar              *id;       /* the call's too, once there is one */
	gchar              *agent;
	gchar              *reason;
	gchar              *say;
	gchar              *notes;
	gchar              *silent;   /* why Matrix does not ring */
	gint64              since;    /* wall clock */
	gint64              until;
	GSource            *timer;    /* NULL while an answer is connected */
	ClawtMcpMediaReply  reply;
	gpointer            reply_data;
} Ring;

struct _ClawtDaemonRings {
	Ring       *ring;     /* the one that rings, or NULL */
	GHashTable *rung;     /* agent -> GArray of gint64, monotonic */
	guint       ms;       /* a test's; 0 for calls.ring_seconds */
};

static void
ring_free(Ring *ring)
{
	if (ring->timer != NULL) {
		g_source_destroy(ring->timer);
		g_source_unref(ring->timer);
	}
	g_free(ring->id);
	g_free(ring->agent);
	g_free(ring->reason);
	g_free(ring->say);
	g_free(ring->notes);
	g_free(ring->silent);
	g_free(ring);
}

static Ring *
find_ring(ClawtDaemon *self, const gchar *id)
{
	Ring *ring = self->rings != NULL ? self->rings->ring : NULL;

	return ring != NULL && g_strcmp0(ring->id, id) == 0 ? ring : NULL;
}

static void
publish(Ring *ring, const gchar *state)
{
	g_autoptr(ClawtEvent) event = clawt_event_new("call.ring", ring->agent);
	g_autofree gchar *until = g_strdup_printf("%" G_GINT64_FORMAT,
	                                          ring->until);

	clawt_event_set_detail(event, "ring", ring->id);
	clawt_event_set_detail(event, "agent", ring->agent);
	clawt_event_set_detail(event, "state", state);
	clawt_event_set_detail(event, "reason", ring->reason);
	clawt_event_set_detail(event, "until", until);
	clawt_event_bus_publish(ring->daemon->bus, event);
}

/* What the call was to be about, in the chat, from the agent. */
static void
leave_message(Ring *ring)
{
	ClawtDaemon *self = ring->daemon;
	ClawtRoom *chat = clawt_room_manager_get_direct(self->rooms, "user",
	                                                ring->agent);
	g_autofree gchar *body = g_strdup_printf("I tried to call you: %s",
	                                         ring->reason);
	g_autoptr(ClawtMessage) message = clawt_message_new(
		clawt_room_get_id(chat), ring->agent, body);
	g_autoptr(GError) error = NULL;

	clawt_message_set_depth(message, 0);
	clawt_message_set_invites_reply(message, FALSE);
	if (!clawt_mailbox_router_record(self->router, message, &error))
		g_warning("call: that %s tried to call was not written down: %s",
		          ring->agent, error->message);
}

/*
 * The ring is over.  Out of the table first: everything after can come back
 * here, the agent's link breaking on a word to it among them.
 */
static void
settle(Ring *ring, const gchar *state, const gchar *why,
       const gchar *text, gboolean is_error)
{
	ClawtDaemon *self = ring->daemon;
	g_autofree gchar *whole = NULL;

	self->rings->ring = NULL;
	g_message("call: %s's call to the operator: %s", ring->agent, state);
	publish(ring, state);
	clawt_daemon_calls_matrix_unplace(self, ring->id, why);
	if (g_str_equal(state, "missed") || g_str_equal(state, "declined"))
		leave_message(ring);
	if (ring->silent != NULL)
		whole = g_strdup_printf("%s  (It rang in clawtilla only, not over "
		                        "Matrix: %s.)", text, ring->silent);
	ring->reply(whole != NULL ? whole : text, NULL, is_error,
	            ring->reply_data);
	ring_free(ring);
}

static gboolean
on_unanswered(gpointer user_data)
{
	settle(user_data, "missed", "nobody answered",
	       "Nobody answered.  They have been left a message in your chat "
	       "with them, with your reason; do not ring again for the same "
	       "thing unless it gets worse.", FALSE);
	return G_SOURCE_REMOVE;
}

/* ── Whether it may ring ─────────────────────────────────────────── */

/* Whether this is an hour nobody is to be rung in; %NULL when not. */
static gchar *
quiet_refusal(ClawtDaemon *self)
{
	const gchar *quiet = clawt_config_get_string(self->config,
	                                             "calls.quiet_hours");
	g_autoptr(GDateTime) now = NULL;
	gint start = 0;
	gint end = 0;

	if (quiet == NULL || *quiet == '\0')
		return NULL;
	/* A typing error is no reason to wake anybody. */
	if (!clawt_notify_parse_quiet_hours(quiet, &start, &end))
		return g_strdup("Not rung: calls.quiet_hours cannot be read (it is "
		                "written as 22:00-08:00), so nobody is rung.  Write "
		                "to them with clawtilla_message_user, and say so.");
	now = g_date_time_new_now_local();
	if (!clawt_notify_in_quiet_hours(start, end,
	                                 g_date_time_get_hour(now) * 60 +
	                                 g_date_time_get_minute(now)))
		return NULL;
	return g_strdup_printf("Not rung: these are your operator's quiet hours "
	                       "(%s).  Write to them with "
	                       "clawtilla_message_user instead; they read it "
	                       "when they are up.", quiet);
}

/* The rings of @agent in the last hour, those before it forgotten. */
static GArray *
rings_of(ClawtDaemon *self, const gchar *agent)
{
	GArray *rung = g_hash_table_lookup(self->rings->rung, agent);
	gint64 before = g_get_monotonic_time() - HOUR_US;

	if (rung == NULL) {
		rung = g_array_new(FALSE, FALSE, sizeof(gint64));
		g_hash_table_insert(self->rings->rung, g_strdup(agent), rung);
	}
	while (rung->len > 0 && g_array_index(rung, gint64, 0) < before)
		g_array_remove_index(rung, 0);
	return rung;
}

/* @text as one that can be shown and said; %NULL when it is too long. */
static gchar *
words(const gchar *text, glong most)
{
	g_autofree gchar *whole = g_utf8_make_valid(text != NULL ? text : "", -1);

	g_strstrip(whole);
	return g_utf8_strlen(whole, -1) > most ? NULL
	                                       : g_steal_pointer(&whole);
}

/* A refusal to give the agent (transfer full), or %NULL. */
static gchar *
refusal(ClawtDaemon *self, const gchar *agent)
{
	const gchar *user = clawt_config_get_string(self->config,
	                                            "calls.matrix_user");
	gint64 most = clawt_config_get_int(self->config, "calls.rings_per_hour");
	g_autoptr(GError) error = NULL;
	gchar *quiet;

	if (!clawt_daemon_rings_may(agent, self))
		return g_strdup("You may not call your operator "
		                "(calls.may_call_me).  Write to them with "
		                "clawtilla_message_user.");
	quiet = quiet_refusal(self);
	if (quiet != NULL)
		return quiet;
	if (clawt_daemon_calls_operator_busy(self, user))
		return g_strdup("Not rung: your operator is on a call already.  "
		                "Write to them with clawtilla_message_user.");
	if (self->rings->ring != NULL)
		return g_strdup("Not rung: your operator is being rung already.  "
		                "Write to them with clawtilla_message_user.");
	if (!clawt_daemon_calls_may(self, agent, &error))
		return g_strdup_printf("Not rung: %s.", error->message);
	if (most > 0 && (gint64)rings_of(self, agent)->len >= most)
		return g_strdup_printf("Not rung: you have rung %" G_GINT64_FORMAT
			" times in the last hour, which is all you may "
			"(calls.rings_per_hour).  Write to them with "
			"clawtilla_message_user.", most);
	return NULL;
}

gboolean
clawt_daemon_rings_may(const gchar *agent, gpointer user_data)
{
	ClawtDaemon *self = user_data;
	ClawtAgentConfig *config = clawt_config_get_agent(self->config, agent);

	return config != NULL && self->rings != NULL &&
	       clawt_daemon_calls_offered(self, agent) &&
	       clawt_agent_config_get_boolean(config, "calls.may_call_me");
}

/* ── Ringing ─────────────────────────────────────────────────────── */

/* Buzzes whatever the operator has: they may be nowhere near a client. */
static void
notify(Ring *ring)
{
	ClawtDaemon *self = ring->daemon;
	ClawtAgentConfig *config = clawt_config_get_agent(self->config,
	                                                  ring->agent);
	const gchar *name = config != NULL
		? clawt_agent_config_get_string(config, "name") : NULL;
	g_autoptr(ClawtNotification) notification = NULL;
	g_autofree gchar *title = NULL;

	if (self->notifier == NULL && self->notify_sink == NULL)
		return;
	title = g_strdup_printf("%s is calling you",
	                        name != NULL && *name != '\0' ? name
	                                                      : ring->agent);
	notification = clawt_notification_new(CLAWT_NOTIFY_EVENTS_CALL,
	                                      ring->agent, name, title,
	                                      ring->reason);
	clawt_daemon_notify(self, notification);
}

void
clawt_daemon_rings_ring(const gchar *agent, const gchar *reason,
                        const gchar *say, const gchar *notes,
                        ClawtMcpMediaReply reply, gpointer reply_data,
                        gpointer user_data)
{
	ClawtDaemon *self = user_data;
	g_autofree gchar *why = words(reason, REASON_CHARS);
	g_autofree gchar *first = words(say, SAY_CHARS);
	g_autofree gchar *known = words(notes, NOTES_CHARS);
	g_autofree gchar *refused = NULL;
	g_autofree gchar *id = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *user;
	gint64 length;
	gint64 now;
	Ring *ring;

	if (why == NULL || *why == '\0' || first == NULL || known == NULL) {
		refused = g_strdup_printf("Not rung: a call needs a reason of at most "
			"%d characters; say takes %d and notes %d.", REASON_CHARS,
			SAY_CHARS, NOTES_CHARS);
		reply(refused, NULL, TRUE, reply_data);
		return;
	}
	refused = refusal(self, agent);
	if (refused != NULL) {
		reply(refused, NULL, TRUE, reply_data);
		return;
	}

	length = self->rings->ms > 0 ? self->rings->ms
		: 1000 * CLAMP(clawt_config_get_int(self->config,
			"calls.ring_seconds"), RING_LEAST, RING_MOST);
	now = g_get_monotonic_time();
	g_array_append_val(rings_of(self, agent), now);
	ring = g_new0(Ring, 1);
	ring->daemon = self;
	ring->id = clawt_generate_id(NULL);
	ring->agent = g_strdup(agent);
	ring->reason = g_steal_pointer(&why);
	/* One line, so that it cannot be laid out as something else. */
	g_strdelimit(ring->reason, "\r\n\t", ' ');
	ring->say = g_steal_pointer(&first);
	ring->notes = g_steal_pointer(&known);
	ring->since = g_get_real_time();
	ring->until = ring->since + length * 1000;
	ring->reply = reply;
	ring->reply_data = reply_data;
	ring->timer = g_timeout_source_new((guint)length);
	g_source_set_callback(ring->timer, on_unanswered, ring, NULL);
	g_source_attach(ring->timer, self->main_context);
	self->rings->ring = ring;
	id = g_strdup(ring->id);
	publish(ring, "ringing");
	notify(ring);

	user = clawt_config_get_string(self->config, "calls.matrix_user");
	if (user == NULL || *user == '\0' ||
	    clawt_daemon_calls_matrix_place(self, agent, id, user, &error))
		return;
	g_message("call: %s does not ring over Matrix: %s", agent,
	          error->message);
	/* A link that broke on it has ended the ring by now. */
	ring = find_ring(self, id);
	if (ring != NULL)
		ring->silent = g_strdup(error->message);
}

JsonArray *
clawt_daemon_rings_to_json(ClawtDaemon *self)
{
	JsonArray *rings = json_array_new();
	Ring *ring = self->rings != NULL ? self->rings->ring : NULL;
	JsonObject *object;

	/* One that is answered and not connected yet rings no more. */
	if (ring == NULL || ring->timer == NULL)
		return rings;
	object = json_object_new();
	json_object_set_string_member(object, "ring", ring->id);
	json_object_set_string_member(object, "agent", ring->agent);
	json_object_set_string_member(object, "state", "ringing");
	json_object_set_string_member(object, "reason", ring->reason);
	json_object_set_int_member(object, "since", ring->since);
	json_object_set_int_member(object, "until", ring->until);
	json_array_add_object_element(rings, object);
	return rings;
}

/* ── What becomes of it ──────────────────────────────────────────── */

JsonNode *
clawt_daemon_rings_handle(ClawtDaemon *self, const gchar *kind,
                          JsonNode *request, JsonObject *payload,
                          guint64 client)
{
	const gchar *named = clawt_ipc_payload_string(payload, "ring");
	Ring *ring = self->rings != NULL ? self->rings->ring : NULL;
	g_autofree gchar *id = NULL;
	ClawtCallPlaced placed;
	JsonNode *reply;
	gboolean opened = FALSE;

	if (ring != NULL && named != NULL && !g_str_equal(ring->id, named))
		ring = NULL;
	if (ring == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
		                           named != NULL
		                           	? "that call is not ringing any more"
		                           	: "nobody is calling you");
	id = g_strdup(ring->id);
	if (g_str_equal(kind, "call.decline")) {
		clawt_daemon_rings_declined(self, id);
		return clawt_ipc_response_new(request, NULL);
	}

	clawt_daemon_rings_placed(self, id, &placed);
	reply = clawt_daemon_calls_begin(self, request, ring->agent, client,
	                                 &placed, &opened);
	if (opened)
		clawt_daemon_rings_answered(self, id, "in clawtilla");
	return reply;
}

gboolean
clawt_daemon_rings_hold(ClawtDaemon *self, const gchar *id)
{
	Ring *ring = find_ring(self, id);

	if (ring == NULL)
		return FALSE;
	if (ring->timer != NULL) {
		g_source_destroy(ring->timer);
		g_clear_pointer(&ring->timer, g_source_unref);
	}
	return TRUE;
}

gboolean
clawt_daemon_rings_placed(ClawtDaemon *self, const gchar *id,
                          ClawtCallPlaced *placed)
{
	Ring *ring = find_ring(self, id);

	if (ring == NULL)
		return FALSE;
	placed->id = ring->id;
	placed->reason = ring->reason;
	placed->say = ring->say;
	placed->notes = ring->notes;
	return TRUE;
}

void
clawt_daemon_rings_answered(ClawtDaemon *self, const gchar *id,
                            const gchar *where)
{
	Ring *ring = find_ring(self, id);
	g_autofree gchar *text = NULL;

	if (ring == NULL)
		return;
	text = g_strdup_printf("They answered %s.  You are on the call with them "
	                       "in a conversation of its own, which has your "
	                       "reason and your notes; what you write here is not "
	                       "heard.  End this turn unless there is other work "
	                       "in it.", where);
	settle(ring, "answered", "it was answered elsewhere", text, FALSE);
}

void
clawt_daemon_rings_declined(ClawtDaemon *self, const gchar *id)
{
	Ring *ring = find_ring(self, id);

	if (ring != NULL)
		settle(ring, "declined", "they declined it",
		       "They declined the call.  Your reason is in your chat with "
		       "them; do not ring again for it, and wait for them to write.",
		       FALSE);
}

void
clawt_daemon_rings_failed(ClawtDaemon *self, const gchar *id,
                          const gchar *why)
{
	Ring *ring = find_ring(self, id);
	g_autofree gchar *text = NULL;

	if (ring == NULL)
		return;
	text = g_strdup_printf("They answered, and the call could not be "
	                       "connected: %s.  Your reason is in your chat with "
	                       "them.", why);
	settle(ring, "missed", why, text, TRUE);
}

/* ── Coming and going ────────────────────────────────────────────── */

void
clawt_daemon_rings_agent_gone(ClawtDaemon *self, const gchar *agent)
{
	Ring *ring = self->rings != NULL ? self->rings->ring : NULL;

	/* Answered now, there would be nobody to talk to. */
	if (ring != NULL && g_strcmp0(ring->agent, agent) == 0)
		settle(ring, "missed", "the agent stopped",
		       "You were stopped while it rang.", TRUE);
}

void
clawt_daemon_rings_start(ClawtDaemon *self)
{
	if (self->rings != NULL)
		return;
	self->rings = g_new0(struct _ClawtDaemonRings, 1);
	self->rings->rung = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
		(GDestroyNotify)g_array_unref);
}

void
clawt_daemon_rings_set_ms(ClawtDaemon *self, guint milliseconds)
{
	self->rings->ms = milliseconds;
}

void
clawt_daemon_rings_stop(ClawtDaemon *self)
{
	if (self->rings == NULL)
		return;
	if (self->rings->ring != NULL)
		settle(self->rings->ring, "missed", "clawtilla is stopping",
		       "clawtilla stopped while it rang.", TRUE);
	g_hash_table_unref(self->rings->rung);
	g_clear_pointer(&self->rings, g_free);
}
