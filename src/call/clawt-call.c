/*
 * clawt-call.c - One call, as the daemon holds it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <string.h>

#include "call/clawt-call.h"
#include "call/clawt-call-line.h"
#include "call/clawt-call-pipe.h"

/* How long the helper may take over its goodbyes. */
#define GOODBYE_MS (3000)

/* The most pictures one note is about: a camera and a screen. */
#define MAX_PICTURES (2)

struct _ClawtCall {
	GObject parent_instance;

	gchar             *id;
	gchar             *agent;
	gchar             *room;
	guint64            client;
	gchar             *token;
	GMainContext      *context;

	ClawtCallLine     *notes;
	GSocketConnection *media;     /* the helper's, until the caller's comes */
	ClawtCallPipe     *pipe;
	GSubprocess       *process;
	GPtrArray         *pictures;  /* GBytes, ahead of the note they are for */
	GSource           *join_timer;
	GSource           *length_timer;
	GSource           *goodbye_timer;

	ClawtCallState     state;
	gboolean           ready;     /* the helper can hear and speak */
	gboolean           muted;
	gint64             started_at;
	gchar             *activity;
	gchar             *trouble;
	gchar             *line_trouble;
	gchar             *failure;   /* why the helper could not begin */
	gchar             *reason;
};

enum { SIGNAL_CHANGED, SIGNAL_CAPTION, SIGNAL_NOTE, SIGNAL_ENDED, N_SIGNALS };
static guint signals[N_SIGNALS];

G_DEFINE_TYPE(ClawtCall, clawt_call, G_TYPE_OBJECT)

static void
clear_timer(GSource **timer)
{
	if (*timer == NULL)
		return;
	g_source_destroy(*timer);
	g_clear_pointer(timer, g_source_unref);
}

static GSource *
arm(ClawtCall *self, guint milliseconds, GSourceFunc func)
{
	GSource *timer = g_timeout_source_new(milliseconds);

	g_source_set_callback(timer, func, self, NULL);
	g_source_attach(timer, self->context);
	return timer;
}

/* Both ends are there: this is what the caller calls the call. */
static void
maybe_live(ClawtCall *self)
{
	if (self->state != CLAWT_CALL_STATE_STARTING || !self->ready ||
	    self->pipe == NULL)
		return;
	self->state = CLAWT_CALL_STATE_LIVE;
	self->started_at = g_get_real_time();
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

static void
take_note(ClawtCall *self, JsonObject *note)
{
	const gchar *kind = json_object_get_string_member_with_default(note,
		"kind", "");
	const gchar *text = json_object_get_string_member_with_default(note,
		"text", "");

	if (g_str_equal(kind, "ready")) {
		self->ready = TRUE;
		maybe_live(self);
	} else if (g_str_equal(kind, "failed")) {
		g_free(self->failure);
		self->failure = g_strdup(text);
	} else if (g_str_equal(kind, "trouble")) {
		g_free(self->trouble);
		/* None any more, when it says nothing. */
		self->trouble = *text != '\0' ? g_strdup(text) : NULL;
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	} else if (g_str_equal(kind, "state")) {
		g_free(self->activity);
		self->activity = g_strdup(json_object_get_string_member_with_default(
			note, "state", "idle"));
		self->muted = json_object_get_boolean_member_with_default(note,
			"muted", FALSE);
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	} else if (g_str_equal(kind, "caption")) {
		g_signal_emit(self, signals[SIGNAL_CAPTION], 0,
			json_object_get_string_member_with_default(note, "who", ""),
			text, json_object_get_boolean_member_with_default(note,
				"final", FALSE));
	} else {
		g_autoptr(GPtrArray) pictures = g_steal_pointer(&self->pictures);

		self->pictures = g_ptr_array_new_with_free_func(
			(GDestroyNotify)g_bytes_unref);
		g_signal_emit(self, signals[SIGNAL_NOTE], 0, note, pictures);
	}
}

static void
on_frame(ClawtCallLine *line, guint kind, GBytes *payload, gpointer user_data)
{
	g_autoptr(ClawtCall) self = g_object_ref(user_data);

	(void)line;

	if (self->state == CLAWT_CALL_STATE_ENDED)
		return;
	if (kind == CLAWT_CALL_MEDIA_PICTURE) {
		/* The payload as it came, source and all. */
		if (self->pictures->len < MAX_PICTURES)
			g_ptr_array_add(self->pictures, g_bytes_ref(payload));
	} else if (kind == CLAWT_CALL_MEDIA_NOTE) {
		g_autoptr(JsonObject) note = clawt_call_media_parse_json(payload);

		if (note != NULL)
			take_note(self, note);
	}
}

static void
on_closed(ClawtCallLine *line, const gchar *reason, gpointer user_data)
{
	ClawtCall *self = user_data;
	/* A helper that crashed says nothing, and its line only stops. */
	gboolean silent = !clawt_call_line_said_goodbye(line);

	clawt_call_end(self, self->failure != NULL ? self->failure
	               : silent ? "the program that carries the call stopped"
	                        : reason);
}

static gboolean
on_nobody_came(gpointer user_data)
{
	ClawtCall *self = user_data;

	g_clear_pointer(&self->join_timer, g_source_unref);
	clawt_call_end(self, "the caller's sound never connected");
	return G_SOURCE_REMOVE;
}

static gboolean
on_long_enough(gpointer user_data)
{
	ClawtCall *self = user_data;

	g_clear_pointer(&self->length_timer, g_source_unref);
	clawt_call_end(self, "the call reached its time limit "
	                     "(calls.max_minutes)");
	return G_SOURCE_REMOVE;
}

static gboolean
on_goodbye_over(gpointer user_data)
{
	ClawtCall *self = user_data;

	g_clear_pointer(&self->goodbye_timer, g_source_unref);
	clawt_call_kill(self);
	/* The timer's own reference, from clawt_call_end(). */
	g_object_unref(self);
	return G_SOURCE_REMOVE;
}

void
clawt_call_begin(ClawtCall *self, GIOStream *notes, GSocketConnection *media,
                 GSubprocess *process, JsonObject *how, guint join_seconds,
                 guint max_seconds)
{
	g_return_if_fail(CLAWT_IS_CALL(self));
	g_return_if_fail(self->notes == NULL);
	g_return_if_fail(G_IS_IO_STREAM(notes));
	g_return_if_fail(G_IS_SOCKET_CONNECTION(media));
	g_return_if_fail(how != NULL);

	self->media = g_object_ref(media);
	self->process = process != NULL ? g_object_ref(process) : NULL;

	/* The line's reads belong to the context the call was made on. */
	g_main_context_push_thread_default(self->context);
	self->notes = clawt_call_line_new(notes);
	g_signal_connect(self->notes, "frame", G_CALLBACK(on_frame), self);
	g_signal_connect(self->notes, "closed", G_CALLBACK(on_closed), self);
	clawt_call_line_start(self->notes, NULL);
	clawt_call_send(self, json_object_ref(how));
	g_main_context_pop_thread_default(self->context);

	self->join_timer = arm(self, join_seconds * 1000, on_nobody_came);
	if (max_seconds > 0)
		self->length_timer = arm(self, max_seconds * 1000, on_long_enough);
}

gboolean
clawt_call_take_media(ClawtCall *self, const gchar *token, GIOStream *stream,
                      GSocketConnection *socket, const gchar *answer,
                      GError **error)
{
	g_return_val_if_fail(CLAWT_IS_CALL(self), FALSE);

	/* One answer to a wrong token, a used one and a call that is over. */
	if (token == NULL || self->token == NULL || self->media == NULL ||
	    self->state == CLAWT_CALL_STATE_ENDED ||
	    !clawt_secure_equals(self->token, token)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_AUTH,
		                    "no call is waiting for that token");
		return FALSE;
	}

	memset(self->token, 0, strlen(self->token));
	g_clear_pointer(&self->token, g_free);
	clear_timer(&self->join_timer);
	self->pipe = clawt_call_pipe_new(stream, socket, self->media, answer);
	maybe_live(self);
	return TRUE;
}

void
clawt_call_send(ClawtCall *self, JsonObject *note)
{
	g_return_if_fail(CLAWT_IS_CALL(self));
	g_return_if_fail(note != NULL);

	if (self->notes != NULL)
		clawt_call_line_send(self->notes, clawt_call_media_json(
			CLAWT_CALL_MEDIA_NOTE, note));
	json_object_unref(note);
}

void
clawt_call_end(ClawtCall *self, const gchar *reason)
{
	g_return_if_fail(CLAWT_IS_CALL(self));

	if (self->state == CLAWT_CALL_STATE_ENDED)
		return;

	self->state = CLAWT_CALL_STATE_ENDED;
	self->reason = g_strdup(reason != NULL ? reason : "hung up");
	clear_timer(&self->join_timer);
	clear_timer(&self->length_timer);

	/*
	 * The helper tells the caller why, on the media connection, and goes.
	 * One that does not go is stopped, and until then this keeps itself.
	 */
	g_object_ref(self);
	if (self->notes != NULL) {
		JsonObject *note = json_object_new();

		json_object_set_string_member(note, "kind", "end");
		json_object_set_string_member(note, "reason", self->reason);
		clawt_call_send(self, note);
		g_signal_handlers_disconnect_by_data(self->notes, self);
		clawt_call_line_close(self->notes, self->reason);
	}
	self->goodbye_timer = arm(self, GOODBYE_MS, on_goodbye_over);
	g_signal_emit(self, signals[SIGNAL_ENDED], 0, self->reason);
}

void
clawt_call_kill(ClawtCall *self)
{
	g_return_if_fail(CLAWT_IS_CALL(self));

	if (self->goodbye_timer != NULL) {
		clear_timer(&self->goodbye_timer);
		g_object_unref(self);
	}
	g_clear_pointer(&self->pipe, clawt_call_pipe_free);
	if (self->media != NULL)
		g_io_stream_close(G_IO_STREAM(self->media), NULL, NULL);
	g_clear_object(&self->media);
	if (self->process != NULL)
		g_subprocess_force_exit(self->process);
	g_clear_object(&self->process);
}

const gchar *
clawt_call_get_id(ClawtCall *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL(self), NULL);
	return self->id;
}

const gchar *
clawt_call_get_agent(ClawtCall *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL(self), NULL);
	return self->agent;
}

const gchar *
clawt_call_get_room(ClawtCall *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL(self), NULL);
	return self->room;
}

guint64
clawt_call_get_client(ClawtCall *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL(self), 0);
	return self->client;
}

const gchar *
clawt_call_get_token(ClawtCall *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL(self), NULL);
	return self->token;
}

ClawtCallState
clawt_call_get_state(ClawtCall *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL(self), CLAWT_CALL_STATE_ENDED);
	return self->state;
}

const gchar *
clawt_call_get_activity(ClawtCall *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL(self), NULL);
	return self->activity;
}

gboolean
clawt_call_get_muted(ClawtCall *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL(self), FALSE);
	return self->muted;
}

gint64
clawt_call_get_started_at(ClawtCall *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL(self), 0);
	return self->started_at;
}

const gchar *
clawt_call_get_reason(ClawtCall *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL(self), NULL);
	return self->reason;
}

const gchar *
clawt_call_get_trouble(ClawtCall *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL(self), NULL);
	return self->line_trouble != NULL ? self->line_trouble : self->trouble;
}

void
clawt_call_set_line_trouble(ClawtCall *self, const gchar *text)
{
	g_return_if_fail(CLAWT_IS_CALL(self));

	if (text != NULL && *text == '\0')
		text = NULL;
	if (self->state == CLAWT_CALL_STATE_ENDED ||
	    g_strcmp0(self->line_trouble, text) == 0)
		return;
	g_free(self->line_trouble);
	self->line_trouble = g_strdup(text);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

ClawtCall *
clawt_call_new(const gchar *id, const gchar *agent, const gchar *room,
               guint64 client)
{
	ClawtCall *self;

	g_return_val_if_fail(id != NULL && agent != NULL && room != NULL, NULL);

	self = g_object_new(CLAWT_TYPE_CALL, NULL);
	self->id = g_strdup(id);
	self->agent = g_strdup(agent);
	self->room = g_strdup(room);
	self->client = client;
	return self;
}

static void
clawt_call_finalize(GObject *object)
{
	ClawtCall *self = CLAWT_CALL(object);

	clear_timer(&self->join_timer);
	clear_timer(&self->length_timer);
	clawt_call_kill(self);
	if (self->notes != NULL) {
		g_signal_handlers_disconnect_by_data(self->notes, self);
		clawt_call_line_close(self->notes, "hung up");
	}
	g_clear_object(&self->notes);
	g_ptr_array_unref(self->pictures);
	g_main_context_unref(self->context);
	g_free(self->token);
	g_free(self->id);
	g_free(self->agent);
	g_free(self->room);
	g_free(self->activity);
	g_free(self->trouble);
	g_free(self->line_trouble);
	g_free(self->failure);
	g_free(self->reason);

	G_OBJECT_CLASS(clawt_call_parent_class)->finalize(object);
}

static void
clawt_call_class_init(ClawtCallClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = clawt_call_finalize;

	/**
	 * ClawtCall::changed:
	 * @self: the call
	 *
	 * It went live, or what clawt_call_get_activity(),
	 * clawt_call_get_muted() or clawt_call_get_trouble() say is new.
	 *
	 * Since: 0.107.0
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);

	/**
	 * ClawtCall::caption:
	 * @self: the call
	 * @who: `caller` or `agent`
	 * @text: their words
	 * @final: %FALSE while the caller is still speaking them
	 *
	 * Since: 0.107.0
	 */
	signals[SIGNAL_CAPTION] = g_signal_new("caption", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 3,
		G_TYPE_STRING, G_TYPE_STRING, G_TYPE_BOOLEAN);

	/**
	 * ClawtCall::note:
	 * @self: the call
	 * @note: (type JsonObject): what the helper said: `ask`, `join`,
	 *   `heard`, `interrupted`, `command` or `looked`
	 * @pictures: (element-type GBytes): the pictures that go with it, as
	 *   clawt_call_media_parse_picture() takes them
	 *
	 * Since: 0.107.0
	 */
	signals[SIGNAL_NOTE] = g_signal_new("note", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
		JSON_TYPE_OBJECT, G_TYPE_PTR_ARRAY);

	/**
	 * ClawtCall::ended:
	 * @self: the call
	 * @reason: why
	 *
	 * It is over.  Emitted once, however it ended.
	 *
	 * Since: 0.107.0
	 */
	signals[SIGNAL_ENDED] = g_signal_new("ended", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		G_TYPE_STRING);
}

static void
clawt_call_init(ClawtCall *self)
{
	self->context = g_main_context_ref_thread_default();
	self->pictures = g_ptr_array_new_with_free_func(
		(GDestroyNotify)g_bytes_unref);
	/* None when the kernel gives no randomness: then nothing can join. */
	self->token = clawt_generate_token(NULL);
	self->activity = g_strdup("idle");
}

/* ── For the clients ─────────────────────────────────────────────── */

static const gchar *
call_member(JsonObject *call, const gchar *name)
{
	JsonNode *node = call != NULL ? json_object_get_member(call, name) : NULL;

	return node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
	       json_node_get_value_type(node) == G_TYPE_STRING
		? json_node_get_string(node) : NULL;
}

const gchar *
clawt_call_matrix_refusal(ClawtRuntimeNetwork network, ClawtRuntimeType type)
{
	if (type == CLAWT_RUNTIME_EMBEDDED)
		return "an embedded agent has no process of its own to hold a "
		       "Matrix call; set runtime.type to process first";
	if (network != CLAWT_RUNTIME_NETWORK_OPEN)
		return "the sound of a Matrix call goes over UDP to addresses the "
		       "call names, which only runtime.network: open lets out; set "
		       "that first, or leave calls.matrix off (calls from a "
		       "clawtilla client work either way)";
	return NULL;
}

gchar *
clawt_call_status_line(JsonObject *call)
{
	const gchar *agent = call_member(call, "agent");
	const gchar *state = call_member(call, "state");
	const gchar *with = call_member(call, "with");
	const gchar *over = call_member(call, "over");
	g_autoptr(GDateTime) started = NULL;
	g_autofree gchar *clock = NULL;
	JsonNode *muted;
	JsonNode *at;
	gboolean quiet;

	if (agent == NULL || state == NULL || g_str_equal(state, "ended"))
		return NULL;
	/* Somebody else's call: who with is the news of it. */
	if (with != NULL && g_str_equal(state, "starting"))
		return g_strdup_printf("%s is calling %s%s%s", with, agent,
		                       over != NULL ? " over " : "",
		                       over != NULL ? over : "");
	if (g_str_equal(state, "starting"))
		return g_strdup_printf("Calling %s", agent);

	muted = json_object_get_member(call, "muted");
	quiet = muted != NULL && JSON_NODE_HOLDS_VALUE(muted) &&
	        json_node_get_value_type(muted) == G_TYPE_BOOLEAN &&
	        json_node_get_boolean(muted);
	at = json_object_get_member(call, "started_at");
	if (at != NULL && JSON_NODE_HOLDS_VALUE(at) && json_node_get_int(at) > 0)
		started = g_date_time_new_from_unix_local(json_node_get_int(at) /
		                                          G_USEC_PER_SEC);
	if (started != NULL)
		clock = g_date_time_format(started, " since %H:%M");
	if (with != NULL)
		return g_strdup_printf("%s is on a call with %s%s%s%s", agent, with,
		                       over != NULL ? " over " : "",
		                       over != NULL ? over : "",
		                       clock != NULL ? clock : "");
	return g_strdup_printf("On a call with %s%s%s", agent,
	                       clock != NULL ? clock : "",
	                       quiet ? " (muted)" : "");
}

gchar *
clawt_call_ring_line(JsonObject *ring)
{
	const gchar *agent = call_member(ring, "agent");
	const gchar *reason = call_member(ring, "reason");

	if (agent == NULL || g_strcmp0(call_member(ring, "state"), "ringing") != 0)
		return NULL;
	return g_strdup_printf("%s is calling you%s%s", agent,
	                       reason != NULL ? ": " : "",
	                       reason != NULL ? reason : "");
}
