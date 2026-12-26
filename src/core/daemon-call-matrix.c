/*
 * daemon-call-matrix.c - Calls over Matrix
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The agent's libreclaw is the one in the call, because it holds the
 * agent's encryption keys.  It neither hears nor speaks: it asks here
 * whether to take a ring up, and joins what it carries to a call of the
 * daemon's as a client of ours does, with a token on a connection of its
 * own (libreclaw's docs/bridge.org, "Calls").  From there a call is a call
 * (daemon-call.c), and this file keeps who it is with.
 *
 * Whose rings arrive is libreclaw's to say: those of the people whose
 * messages the agent answers.
 *
 * The person who calls is not taken for the operator.  Their words are
 * theirs in the record, and the operator's chat with the agent is not
 * quoted to an agent that is about to talk to them.
 */

#include "clawtilla.h"

#include <string.h>

#include "core/daemon-call.h"

/* Rings of one agent that are being looked at, at most. */
#define MAX_RINGS (8)

/* The longest user id Matrix has. */
#define USER_ID_BYTES (255)

/* The most messages one `matrix.tool` history brings. */
#define HISTORY_MOST (50)

typedef struct {
	ClawtDaemon *daemon;
	guint64      number;     /* which, for a secret that answers late */
	gchar       *agent;
	gchar       *ring;
	gchar       *room;
	gchar       *sender;     /* @user:server */
	gchar       *name;
	gboolean     video;
	gboolean     group;
	gboolean     trusted;
	gint64       expires_ms;
	gchar       *call;       /* once it is taken up */
	gchar       *seed;       /* the envelope id of a history asked for */
	gboolean     left;       /* the agent is not in it any more */
	gboolean     placed;     /* the agent made it: @call is the ring's id */
	gboolean     answered;   /* they took it over Matrix */
	gboolean     taken;      /* and there is a call of ours with them */
} Leg;

struct _ClawtDaemonLegs {
	GPtrArray *legs;
	guint64    made;
};

static void
leg_free(gpointer data)
{
	Leg *leg = data;

	g_free(leg->agent);
	g_free(leg->ring);
	g_free(leg->room);
	g_free(leg->sender);
	g_free(leg->name);
	g_free(leg->call);
	g_free(leg->seed);
	g_free(leg);
}

static Leg *
find_leg(ClawtDaemon *self, guint64 number)
{
	guint i;

	for (i = 0; self->legs != NULL && i < self->legs->legs->len; i++) {
		Leg *leg = g_ptr_array_index(self->legs->legs, i);

		if (leg->number == number)
			return leg;
	}
	return NULL;
}

static Leg *
find_call(ClawtDaemon *self, const gchar *call)
{
	guint i;

	for (i = 0; call != NULL && self->legs != NULL &&
	     i < self->legs->legs->len; i++) {
		Leg *leg = g_ptr_array_index(self->legs->legs, i);

		if (g_strcmp0(leg->call, call) == 0)
			return leg;
	}
	return NULL;
}

/*
 * Takes @payload.  %FALSE when the agent was not told: a link that breaks
 * on it is lost before this returns, and with it the agent's legs that are
 * no call yet, so a leg is found again after.
 */
static gboolean
tell(ClawtDaemon *self, const gchar *agent, const gchar *verb,
     JsonObject *payload, GError **error)
{
	ClawtLink *link = self->link_server != NULL
		? clawt_link_server_get_link(self->link_server, agent) : NULL;
	gboolean told = FALSE;

	if (link == NULL)
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
		                    "the agent is not running");
	else
		told = clawt_link_call(link, verb, payload, error);
	json_object_unref(payload);
	return told;
}

/* ── A ring ──────────────────────────────────────────────────────── */

/*
 * Turns the ring down, with a line in the room.  What is wrong is for the
 * operator to read, in the log: whoever called can do nothing about it.
 */
static void
refuse(Leg *leg, GError *why)
{
	ClawtDaemon *self = leg->daemon;
	g_autoptr(GError) error = NULL;
	JsonObject *payload = json_object_new();
	const gchar *text;
	guint64 number = leg->number;
	g_autofree gchar *agent = g_strdup(leg->agent);

	if (g_error_matches(why, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS))
		text = "I am on another call. Try again in a while.";
	else if (g_error_matches(why, CLAWT_ERROR,
	                         CLAWT_ERROR_PERMISSION_DENIED))
		text = "I take no calls. Write to me here instead.";
	else
		text = "I cannot take a call at the moment. Write to me here "
		       "instead.";
	g_message("call: %s did not take a call from %s: %s", leg->agent,
	          leg->sender, why->message);
	json_object_set_string_member(payload, "ring", leg->ring);
	json_object_set_string_member(payload, "text", text);
	if (!tell(self, agent, "refuse", payload, &error))
		g_message("call: %s was not told to turn it down: %s", agent,
		          error->message);
	leg = find_leg(self, number);
	if (leg != NULL)
		g_ptr_array_remove(self->legs->legs, leg);
}

/* Asks for what was said in the room before; it comes, or it does not. */
static void
ask_history(Leg *leg)
{
	ClawtDaemon *self = leg->daemon;
	ClawtLink *link = clawt_link_server_get_link(self->link_server,
	                                             leg->agent);
	gint64 count = clawt_config_get_int(self->config,
	                                    "calls.context_messages");
	g_autoptr(JsonObject) payload = NULL;
	g_autoptr(GError) error = NULL;

	if (count <= 0 || link == NULL ||
	    !clawt_link_get_can_matrix_tools(link))
		return;
	payload = json_object_new();
	json_object_set_string_member(payload, "action", "history");
	json_object_set_string_member(payload, "room", leg->room);
	json_object_set_int_member(payload, "limit", MIN(count, HISTORY_MOST));
	leg->seed = g_strconcat(CLAWT_CALL_SEED_PREFIX, leg->call, NULL);
	if (!clawt_link_matrix_tool(link, leg->seed, payload, &error))
		g_message("call: what was said before was not asked for: %s",
		          error->message);
}

/*
 * The leg goes, and the agent leaves the call it stands for.  @leg is found
 * again by number: a link that breaks on the word takes its legs along.
 */
static void
drop_placed(ClawtDaemon *self, guint64 number, const gchar *reason)
{
	Leg *leg = find_leg(self, number);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *agent = NULL;
	JsonObject *payload;

	if (leg == NULL)
		return;
	if (!leg->left) {
		agent = g_strdup(leg->agent);
		payload = json_object_new();
		json_object_set_string_member(payload, "call", leg->call);
		json_object_set_string_member(payload, "reason", reason);
		leg->left = TRUE;
		if (!tell(self, agent, "leave", payload, &error))
			g_message("call: %s was not told to stop ringing: %s", agent,
			          error->message);
		leg = find_leg(self, number);
	}
	if (leg != NULL)
		g_ptr_array_remove(self->legs->legs, leg);
}

/* The operator answered over Matrix what the agent placed. */
static void
take_placed(Leg *leg)
{
	ClawtDaemon *self = leg->daemon;
	g_autofree gchar *sender = g_strconcat("matrix:", leg->sender, NULL);
	g_autofree gchar *id = g_strdup(leg->call);
	/* calls.matrix_user says that this is the operator. */
	ClawtCallGuest guest = { sender, leg->name, "Matrix", FALSE, TRUE,
	                         FALSE };
	ClawtCallPlaced placed;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtCall) call = NULL;
	guint64 number = leg->number;
	JsonObject *payload;

	/* Somebody was quicker at a client of ours. */
	if (!clawt_daemon_rings_placed(self, id, &placed)) {
		drop_placed(self, number, "it was answered elsewhere");
		return;
	}
	call = clawt_daemon_calls_open(self, leg->agent, &guest, &placed,
	                               &error);
	if (call == NULL) {
		drop_placed(self, number, error->message);
		clawt_daemon_rings_failed(self, id, error->message);
		return;
	}
	g_object_ref(call);
	leg = find_leg(self, number);
	if (leg == NULL) {
		clawt_call_end(call, "the agent is not running any more");
		return;
	}
	leg->taken = TRUE;
	payload = json_object_new();
	json_object_set_string_member(payload, "call", id);
	json_object_set_string_member(payload, "token",
	                              clawt_call_get_token(call));
	if (!tell(self, leg->agent, "join", payload, &error)) {
		leg = find_leg(self, number);
		if (leg != NULL)
			leg->left = TRUE;
		clawt_call_end(call, error->message);
		clawt_daemon_rings_failed(self, id, error->message);
		return;
	}
	clawt_daemon_rings_answered(self, id, "over Matrix");
}

static void
take_up(Leg *leg)
{
	ClawtDaemon *self = leg->daemon;
	g_autofree gchar *sender = g_strconcat("matrix:", leg->sender, NULL);
	ClawtCallGuest guest = { sender, leg->name, "Matrix", leg->group,
	                         leg->trusted, leg->video };
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtCall) call = NULL;
	guint64 number = leg->number;
	JsonObject *payload;

	if (leg->expires_ms > 0 &&
	    leg->expires_ms < g_get_real_time() / 1000) {
		g_message("call: %s stopped ringing before %s could answer",
		          leg->sender, leg->agent);
		g_ptr_array_remove(self->legs->legs, leg);
		return;
	}
	call = clawt_daemon_calls_open(self, leg->agent, &guest, NULL, &error);
	if (call == NULL) {
		refuse(leg, error);
		return;
	}
	/* The seat's own reference goes with the seat. */
	g_object_ref(call);
	leg->call = g_strdup(clawt_call_get_id(call));
	g_message("call: %s takes a call from %s in %s", leg->agent, leg->sender,
	          leg->room);
	payload = json_object_new();
	json_object_set_string_member(payload, "call", leg->call);
	json_object_set_string_member(payload, "token",
	                              clawt_call_get_token(call));
	json_object_set_string_member(payload, "ring", leg->ring);
	if (!tell(self, leg->agent, "join", payload, &error)) {
		leg = find_leg(self, number);
		if (leg != NULL)
			leg->left = TRUE;
		clawt_call_end(call, error->message);
		return;
	}
	ask_history(leg);
}

/* What a secret that answers late is for. */
typedef struct {
	guint64 leg;
	guint   key;     /* which of keys[] comes next */
} Asking;

static const gchar * const keys[] = { "calls.hear.key", "calls.speak.key" };

/* One key after the other, then the call: a key can be a program to run. */
static void
on_key(ClawtDaemon *self, gboolean stopped, gpointer data)
{
	Asking *asking = data;
	Leg *leg = stopped ? NULL : find_leg(self, asking->leg);

	while (leg != NULL && asking->key < G_N_ELEMENTS(keys)) {
		const gchar *name = keys[asking->key++];
		g_autoptr(ClawtSecretRef) ref = clawt_config_get_secret(self->config,
		                                                        name);

		if (ref == NULL)
			continue;
		/* It may answer inside this, and then @asking is gone. */
		clawt_daemon_secret_ask(self, ref, name, on_key, asking);
		return;
	}
	g_free(asking);
	if (leg != NULL && leg->placed)
		take_placed(leg);
	else if (leg != NULL)
		take_up(leg);
}

static const gchar *
text_of(JsonObject *payload, const gchar *member)
{
	const gchar *text = clawt_ipc_payload_string(payload, member);

	return text != NULL ? text : "";
}

/* `@user:server`, and nothing that would read as something else. */
static gboolean
is_user_id(const gchar *id)
{
	const gchar *p;

	if (*id != '@' || strchr(id, ':') == NULL || strlen(id) > USER_ID_BYTES)
		return FALSE;
	for (p = id; *p != '\0'; p++)
		if (*p <= ' ' || *p == 0x7f || (guchar)*p >= 0x80 ||
		    strchr("<>`\"", *p) != NULL)
			return FALSE;
	return TRUE;
}

/*
 * What to call @id, which is_user_id(), when nobody says their name: the
 * part before the server.  The whole of it, once made plain, read as
 * "youexampleorg".
 */
static gchar *
local_part(const gchar *id)
{
	return g_strndup(id + 1, (gsize)(strchr(id, ':') - id - 1));
}

/* What is asked of an agent for Matrix, beside what any call asks. */
static gboolean
may_over_matrix(ClawtDaemon *self, const gchar *id, GError **error)
{
	ClawtAgent *agent = clawt_agent_manager_get(self->agents, id);
	ClawtAgentConfig *config = agent != NULL
		? clawt_agent_get_config(agent) : NULL;
	const gchar *why;

	if (config == NULL)
		return TRUE;
	if (!clawt_agent_config_get_boolean(config, "calls.matrix")) {
		g_set_error_literal(error, CLAWT_ERROR,
		                    CLAWT_ERROR_PERMISSION_DENIED,
		                    "it takes no calls over Matrix (its "
		                    "calls.matrix is off)");
		return FALSE;
	}
	why = clawt_call_matrix_refusal(
		(ClawtRuntimeNetwork)clawt_agent_config_get_enum(config,
			"runtime.network"),
		(ClawtRuntimeType)clawt_agent_config_get_enum(config,
			"runtime.type"));
	if (why != NULL)
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		                    why);
	return why == NULL;
}

static void
take_ring(ClawtDaemon *self, const gchar *agent, JsonObject *payload)
{
	const gchar *ring = text_of(payload, "ring");
	const gchar *sender = text_of(payload, "sender");
	const gchar *name = text_of(payload, "sender_name");
	g_autoptr(GError) error = NULL;
	Asking *asking;
	Leg *leg;
	guint rings = 0;
	guint i;

	if (*ring == '\0' || !is_user_id(sender) ||
	    *text_of(payload, "room") != '!') {
		g_warning("call: %s reported a ring that names nobody", agent);
		return;
	}
	for (i = 0; i < self->legs->legs->len; i++) {
		leg = g_ptr_array_index(self->legs->legs, i);
		if (g_strcmp0(leg->agent, agent) != 0)
			continue;
		if (g_strcmp0(leg->ring, ring) == 0)
			return;
		if (leg->call == NULL)
			rings++;
	}
	if (rings >= MAX_RINGS) {
		g_message("call: %s is rung too often; not answered", agent);
		return;
	}

	leg = g_new0(Leg, 1);
	leg->daemon = self;
	leg->number = ++self->legs->made;
	leg->agent = g_strdup(agent);
	leg->ring = g_strdup(ring);
	leg->room = g_strdup(text_of(payload, "room"));
	leg->sender = g_strdup(sender);
	leg->name = *name != '\0' ? g_strdup(name) : local_part(sender);
	leg->video = clawt_ipc_payload_boolean(payload, "video", FALSE);
	leg->group = clawt_ipc_payload_boolean(payload, "group", TRUE);
	leg->trusted = clawt_ipc_payload_boolean(payload, "trusted", FALSE);
	leg->expires_ms = clawt_ipc_payload_int(payload, "expires_ms", 0);
	g_ptr_array_add(self->legs->legs, leg);

	/* Before a key is asked for: that can put a question to the operator. */
	if (!may_over_matrix(self, agent, &error) ||
	    !clawt_daemon_calls_may(self, agent, &error)) {
		refuse(leg, error);
		return;
	}
	asking = g_new0(Asking, 1);
	asking->leg = leg->number;
	on_key(self, FALSE, asking);
}

/* ── What the agent says of a call ───────────────────────────────── */

/* A call the agent placed, before there is anybody on it. */
static void
take_placed_state(ClawtDaemon *self, Leg *leg, const gchar *state,
                  const gchar *reason)
{
	g_autofree gchar *id = g_strdup(leg->call);
	Asking *asking;

	if (g_str_equal(state, "answered")) {
		if (leg->answered)
			return;
		leg->answered = TRUE;
		if (!clawt_daemon_rings_hold(self, id)) {
			drop_placed(self, leg->number, "it was answered elsewhere");
			return;
		}
		asking = g_new0(Asking, 1);
		asking->leg = leg->number;
		on_key(self, FALSE, asking);
	} else if (g_str_equal(state, "left")) {
		gboolean answered = leg->answered;
		/* libreclaw's words for it: `@you:server declined the call`. */
		gboolean declined = g_str_has_suffix(reason, " declined the call");

		g_message("call: %s stopped ringing over Matrix: %s", leg->agent,
		          reason);
		g_ptr_array_remove(self->legs->legs, leg);
		if (declined)
			clawt_daemon_rings_declined(self, id);
		else if (answered)
			clawt_daemon_rings_failed(self, id, reason);
		/* Else it still rings here, for as long as it does. */
	}
}

static void
take_state(ClawtDaemon *self, const gchar *agent, JsonObject *payload)
{
	const gchar *state = text_of(payload, "state");
	const gchar *reason = text_of(payload, "reason");
	Leg *leg = find_call(self, text_of(payload, "call"));
	ClawtCall *call;

	/* An agent speaks of its own calls only. */
	if (leg == NULL || g_strcmp0(leg->agent, agent) != 0)
		return;
	if (leg->placed && !leg->taken) {
		take_placed_state(self, leg, state, reason);
		return;
	}
	call = clawt_daemon_calls_find(self, leg->call);
	if (g_str_equal(state, "trouble")) {
		if (call != NULL)
			clawt_call_set_line_trouble(call, reason);
	} else if (g_str_equal(state, "left")) {
		leg->left = TRUE;
		if (call != NULL)
			clawt_call_end(call, *reason != '\0' ? reason
			                                     : "they hung up");
	}
}

static void
on_call(ClawtLinkServer *server, const gchar *agent, const gchar *kind,
        JsonObject *payload, gpointer user_data)
{
	ClawtDaemon *self = user_data;

	(void)server;

	if (self->legs == NULL || agent == NULL || payload == NULL)
		return;
	if (g_strcmp0(kind, "ring") == 0)
		take_ring(self, agent, payload);
	else if (g_strcmp0(kind, "state") == 0)
		take_state(self, agent, payload);
}

/* What was said in the room, for the agent to know what this is about. */
static void
on_history(ClawtLinkServer *server, const gchar *agent, const gchar *envelope,
           JsonObject *payload, gpointer user_data)
{
	ClawtDaemon *self = user_data;
	g_autoptr(GPtrArray) lines = NULL;
	JsonNode *node;
	JsonArray *messages;
	Leg *leg;
	guint i;

	(void)server;

	if (self->legs == NULL || payload == NULL || envelope == NULL ||
	    !g_str_has_prefix(envelope, CLAWT_CALL_SEED_PREFIX))
		return;
	leg = find_call(self, envelope + strlen(CLAWT_CALL_SEED_PREFIX));
	node = json_object_get_member(payload, "messages");
	if (leg == NULL || g_strcmp0(leg->agent, agent) != 0 ||
	    g_strcmp0(leg->seed, envelope) != 0 || node == NULL ||
	    !JSON_NODE_HOLDS_ARRAY(node))
		return;
	g_clear_pointer(&leg->seed, g_free);
	messages = json_node_get_array(node);
	lines = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < json_array_get_length(messages); i++) {
		JsonNode *element = json_array_get_element(messages, i);
		JsonObject *message = JSON_NODE_HOLDS_OBJECT(element)
			? json_node_get_object(element) : NULL;
		const gchar *body = message != NULL ? text_of(message, "body") : "";

		if (*body != '\0')
			g_ptr_array_add(lines, g_strdup_printf("%s: %s",
				text_of(message, "sender"), body));
	}
	clawt_daemon_calls_seed(self, leg->call, lines);
}

/* ── A call the agent makes ──────────────────────────────────────── */

gboolean
clawt_daemon_calls_matrix_place(ClawtDaemon *self, const gchar *agent,
                                const gchar *id, const gchar *user,
                                GError **error)
{
	ClawtLink *link = self->link_server != NULL
		? clawt_link_server_get_link(self->link_server, agent) : NULL;
	JsonObject *payload;
	Leg *leg;
	guint64 number;

	if (self->legs == NULL || link == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
		                    "the agent is not running");
		return FALSE;
	}
	if (!is_user_id(user)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "calls.matrix_user is not a Matrix id such as "
		                    "@you:example.org");
		return FALSE;
	}
	if (!may_over_matrix(self, agent, error))
		return FALSE;

	leg = g_new0(Leg, 1);
	leg->daemon = self;
	leg->number = number = ++self->legs->made;
	leg->agent = g_strdup(agent);
	leg->sender = g_strdup(user);
	leg->name = local_part(user);
	leg->call = g_strdup(id);
	leg->placed = TRUE;
	g_ptr_array_add(self->legs->legs, leg);
	payload = json_object_new();
	json_object_set_string_member(payload, "call", id);
	json_object_set_string_member(payload, "user", user);
	json_object_set_boolean_member(payload, "video", FALSE);
	if (tell(self, agent, "place", payload, error))
		return TRUE;
	leg = find_leg(self, number);
	if (leg != NULL)
		g_ptr_array_remove(self->legs->legs, leg);
	return FALSE;
}

void
clawt_daemon_calls_matrix_unplace(ClawtDaemon *self, const gchar *id,
                                  const gchar *reason)
{
	Leg *leg = find_call(self, id);

	if (leg != NULL && leg->placed && !leg->taken)
		drop_placed(self, leg->number, reason);
}

/* ── The end ─────────────────────────────────────────────────────── */

void
clawt_daemon_calls_matrix_ended(ClawtDaemon *self, const gchar *id,
                                const gchar *reason)
{
	Leg *leg = find_call(self, id);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *agent = NULL;
	JsonObject *payload;

	if (leg == NULL || leg->left)
		return;
	leg->left = TRUE;
	agent = g_strdup(leg->agent);
	payload = json_object_new();
	json_object_set_string_member(payload, "call", id);
	json_object_set_string_member(payload, "reason", reason);
	if (!tell(self, agent, "leave", payload, &error))
		g_message("call: %s was not told to leave: %s", agent,
		          error->message);
}

/*
 * The call was held in a session of its own, so the conversation it was
 * made from has not heard of it.  It is told, and what the agent writes
 * then is posted there: the callers' own copy of what was agreed.
 */
void
clawt_daemon_calls_matrix_closed(ClawtDaemon *self, const gchar *id,
                                 const gchar *length, const gchar *written)
{
	Leg *leg = find_call(self, id);
	ClawtLink *link;

	if (leg == NULL)
		return;
	link = self->link_server != NULL
		? clawt_link_server_get_link(self->link_server, leg->agent) : NULL;
	/* Which room the agent rang in is not known; their chat has it all. */
	if (written != NULL && *written != '\0' && link != NULL &&
	    leg->room != NULL &&
	    clawt_link_get_can_inject(link)) {
		g_autoptr(GError) error = NULL;
		g_autofree gchar *escaped = clawt_preamble_escape_all(written);
		g_autofree gchar *fenced = clawt_incident_fence("call", escaped);
		g_autofree gchar *body = g_strdup_printf(
			"[clawtilla] The call with %s in this conversation is over "
			"(%s).  You wrote down of it:\n%s\n\n"
			"[clawtilla] What you write at the end of this turn is posted "
			"in this room: one to three sentences for whoever was on the "
			"call, on what was agreed and what you will do.  Do what you "
			"said you would do first, if it is quick.", leg->sender, length,
			fenced);

		if (!clawt_link_deliver_channel(link, "matrix", leg->room,
		                                leg->sender, body, &error))
			g_message("call: %s was not told of it in %s: %s", leg->agent,
			          leg->room, error->message);
	}
	g_ptr_array_remove(self->legs->legs, leg);
}

void
clawt_daemon_calls_matrix_agent_gone(ClawtDaemon *self, const gchar *agent)
{
	guint i;

	for (i = self->legs != NULL ? self->legs->legs->len : 0; i > 0; i--) {
		Leg *leg = g_ptr_array_index(self->legs->legs, i - 1);

		if (g_strcmp0(leg->agent, agent) != 0)
			continue;
		/* A call that is on is ended by daemon-call.c, and closed. */
		leg->left = TRUE;
		if (leg->call == NULL || (leg->placed && !leg->taken))
			g_ptr_array_remove_index(self->legs->legs, i - 1);
	}
}

/* ── What is missing ─────────────────────────────────────────────── */

typedef struct {
	ClawtIpcPending *pending;
	JsonArray       *agents;
	guint            waiting;
} MatrixCheck;

/* One agent's half of a check: what was seen here, then its server. */
typedef struct {
	MatrixCheck *check;
	JsonObject  *report;
	gchar       *homeserver;
} AgentCheck;

static void
matrix_check_done(MatrixCheck *check)
{
	JsonNode *payload;
	JsonObject *answer;

	if (--check->waiting > 0)
		return;
	answer = json_object_new();
	json_object_set_array_member(answer, "agents",
	                             g_steal_pointer(&check->agents));
	payload = json_node_init_object(json_node_alloc(), answer);
	json_object_unref(answer);
	clawt_ipc_pending_respond(check->pending, clawt_ipc_response_new(
		clawt_ipc_pending_get_request(check->pending), payload));
	g_free(check);
}

static void
add_problem(JsonObject *report, const gchar *problem)
{
	json_array_add_string_element(json_object_get_array_member(report,
		"problems"), problem);
}

static void
agent_check_done(AgentCheck *agent)
{
	MatrixCheck *check = agent->check;

	json_object_unref(agent->report);
	g_free(agent->homeserver);
	g_free(agent);
	matrix_check_done(check);
}

static void
on_server_checked(GObject *source, GAsyncResult *result, gpointer user_data)
{
	AgentCheck *agent = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) found = clawt_matrix_rtc_check_finish(result,
	                                                            &error);

	(void)source;

	if (found == NULL)
		add_problem(agent->report, error->message);
	else if (!json_object_get_boolean_member(found, "ok"))
		add_problem(agent->report, text_of(found, "problem"));
	if (found != NULL && json_object_has_member(found, "service"))
		json_object_set_string_member(agent->report, "service",
		                              text_of(found, "service"));
	agent_check_done(agent);
}

static void
on_check_token(GObject *source, GAsyncResult *result, gpointer user_data)
{
	AgentCheck *agent = user_data;
	g_autoptr(GError) error = NULL;
	gchar *token = clawt_secret_ref_resolve_finish(result, &error);

	(void)source;

	if (token == NULL) {
		g_autofree gchar *problem = g_strdup_printf(
			"its access_token could not be read: %s", error->message);

		add_problem(agent->report, problem);
	}
	/* Without a token too: the well-known entry is there for anybody. */
	clawt_matrix_rtc_check_async(agent->homeserver, token, NULL,
	                             on_server_checked, agent);
	if (token != NULL)
		explicit_bzero(token, strlen(token));
	g_free(token);
}

/* What can be told from here, without asking anybody. */
static void
check_here(ClawtDaemon *self, const gchar *id, ClawtAgentConfig *config,
           JsonObject *report)
{
	ClawtLink *link = self->link_server != NULL
		? clawt_link_server_get_link(self->link_server, id) : NULL;
	const gchar *why = clawt_call_matrix_refusal(
		(ClawtRuntimeNetwork)clawt_agent_config_get_enum(config,
			"runtime.network"),
		(ClawtRuntimeType)clawt_agent_config_get_enum(config,
			"runtime.type"));

	if (!clawt_config_get_boolean(self->config, "calls.enabled"))
		add_problem(report, "calls are switched off (calls.enabled)");
	if (!clawt_agent_config_get_boolean(config, "calls.enabled"))
		add_problem(report, "this agent takes no calls (its calls.enabled "
		                    "is off)");
	else if (!clawt_agent_config_get_boolean(config, "calls.matrix"))
		add_problem(report, "this agent takes no calls over Matrix (its "
		                    "calls.matrix is off)");
	if (why != NULL)
		add_problem(report, why);
	if (!clawt_config_agent_wants_matrix_glib(self->config, config))
		add_problem(report, "its Matrix integration is on the older "
		                    "backend, which has no calls; set backend: "
		                    "matrix-glib");
	else if (link == NULL)
		add_problem(report, "it is not running, so nobody would answer");
	else if (!clawt_link_get_can_calls(link))
		add_problem(report, "it cannot carry a call: its libreclaw is older "
		                    "than 0.50.0 or built without MATRIX_GLIB=1, or "
		                    "its Matrix channel has not connected");
}

JsonNode *
clawt_daemon_calls_matrix_check(ClawtDaemon *self, JsonNode *request,
                                JsonObject *payload)
{
	const gchar *only = clawt_ipc_payload_string(payload, "agent");
	GPtrArray *agents = clawt_config_get_agents(self->config);
	g_autofree gchar *secrets_dir = clawt_config_get_path_value(self->config,
		"secrets.dir");
	ClawtIpcPending *pending = clawt_ipc_server_defer(self->ipc_server,
	                                                  request);
	MatrixCheck *check;
	guint i;

	if (pending == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
		                           "this is asked over the socket");
	check = g_new0(MatrixCheck, 1);
	check->pending = pending;
	check->agents = json_array_new();
	/* One more, so that it is not answered before all have been asked. */
	check->waiting = 1;
	g_main_context_push_thread_default(self->main_context);
	for (i = 0; i < agents->len; i++) {
		ClawtAgentConfig *config = g_ptr_array_index(agents, i);
		const gchar *id = clawt_agent_config_get_id(config);
		g_autoptr(GPtrArray) bindings = NULL;
		g_autoptr(ClawtSecretRef) token = NULL;
		ClawtIntegrationBinding *matrix;
		AgentCheck *agent;
		const gchar *homeserver;

		if (only != NULL && g_strcmp0(only, id) != 0)
			continue;
		bindings = clawt_integration_resolve_for_agent(self->config, config);
		matrix = clawt_integration_find_binding(bindings, "matrix");
		if (matrix == NULL && only == NULL)
			continue;
		agent = g_new0(AgentCheck, 1);
		agent->check = check;
		agent->report = json_object_new();
		json_object_set_string_member(agent->report, "agent", id);
		json_object_set_array_member(agent->report, "problems",
		                             json_array_new());
		json_array_add_object_element(check->agents,
		                              json_object_ref(agent->report));
		check->waiting++;
		if (matrix == NULL) {
			add_problem(agent->report, "it has no Matrix integration");
			agent_check_done(agent);
			continue;
		}
		check_here(self, id, config, agent->report);
		homeserver = clawt_integration_binding_get_string(matrix,
		                                                  "homeserver");
		if (homeserver == NULL || *homeserver == '\0') {
			add_problem(agent->report, "it has no homeserver to sign in to");
			agent_check_done(agent);
			continue;
		}
		agent->homeserver = g_strdup(homeserver);
		json_object_set_string_member(agent->report, "homeserver",
		                              homeserver);
		token = clawt_integration_binding_get_secret(matrix, "access_token");
		if (token == NULL) {
			add_problem(agent->report, "it has no access_token: sign it in "
			                           "first");
			clawt_matrix_rtc_check_async(homeserver, NULL, NULL,
			                             on_server_checked, agent);
			continue;
		}
		/* A password manager may take its time: never on the loop. */
		clawt_secret_ref_resolve_async(token, secrets_dir,
			(guint)clawt_config_get_int(self->config,
			                            "secrets.command_timeout_seconds"),
			NULL, on_check_token, agent);
	}
	g_main_context_pop_thread_default(self->main_context);
	matrix_check_done(check);
	return NULL;
}

/* ── Coming and going ────────────────────────────────────────────── */

static gboolean
take_media(ClawtLink *link, JsonObject *payload,
           GSocketConnection *connection, const gchar *answer,
           gpointer user_data, GError **error)
{
	(void)link;
	return clawt_daemon_calls_take_media(user_data, payload,
	                                     G_IO_STREAM(connection), connection,
	                                     answer, error);
}

void
clawt_daemon_calls_matrix_start(ClawtDaemon *self)
{
	if (self->legs != NULL || self->link_server == NULL)
		return;
	self->legs = g_new0(struct _ClawtDaemonLegs, 1);
	self->legs->legs = g_ptr_array_new_with_free_func(leg_free);
	g_signal_connect(self->link_server, "call", G_CALLBACK(on_call), self);
	g_signal_connect(self->link_server, "matrix-tool-result",
	                 G_CALLBACK(on_history), self);
	clawt_link_server_set_media_handler(self->link_server, take_media, self);
}

void
clawt_daemon_calls_matrix_stop(ClawtDaemon *self)
{
	if (self->legs == NULL)
		return;
	if (self->link_server != NULL) {
		clawt_link_server_set_media_handler(self->link_server, NULL, NULL);
		g_signal_handlers_disconnect_by_func(self->link_server, on_call,
		                                     self);
		g_signal_handlers_disconnect_by_func(self->link_server, on_history,
		                                     self);
	}
	g_ptr_array_unref(self->legs->legs);
	g_clear_pointer(&self->legs, g_free);
}
