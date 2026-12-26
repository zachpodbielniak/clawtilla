/*
 * clawt-call-realtime.c - A voice model that speaks for an agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * What the model asks of the agent goes out as an `ask` note, the same one
 * a caller's words are when the agent answers by itself, and comes back
 * the same way: the daemon does not have to know which of them asked, and
 * every rule about what an agent may do holds as it is.
 */

#include "clawtilla.h"

#include <ai-glib.h>
#include <string.h>

#include "clawt-beneath.h"
#include "call/clawt-call-realtime.h"
#include "call/clawt-call-speech.h"
#include "call/clawt-call-transport.h"

/* The most of an answer the voice is given, and of a sign of progress. */
#define ANSWER_CHARS (8000)
#define PROGRESS_CHARS (300)

/* What it can have asked and not heard back about. */
#define MOST_ASKS (4)

/* The most of what the agent wrote about itself. */
#define PERSONA_BYTES (8 * 1024)
#define PERSONA_FILE "SOUL.org"

/* What is said again after a lost connection. */
#define HISTORY_LINES (60)

/*
 * A line that drops is dialled again, so often and no more until one has
 * held for a while: a service that takes the call and hangs up would be
 * paid for it for ever.
 */
#define RETRIES (3)
#ifndef RETRY_MS    /* a test does not wait as long */
#define RETRY_MS (700)
#define HELD_USEC (30 * G_USEC_PER_SEC)
#endif

/* A goodbye is heard to its end, but not waited for all day. */
#ifndef GOODBYE_LOOK_MS
#define GOODBYE_LOOK_MS (300)
#endif
#define GOODBYE_LOOKS (40)

/* Something the agent was asked. */
typedef struct {
	gint64   turn;
	gchar   *id;         /* the service's, for the answer */
	gchar   *request;
	GString *answer;
	gchar   *tool;       /* what it is using now */
	gint64   asked_at;
} Ask;

typedef struct {
	gboolean caller;
	gchar   *text;
} Line;

struct _ClawtCallRealtime {
	GObject parent_instance;

	AiRealtimeVoice *voice;
	GPtrArray       *asks;       /* Ask, oldest first */
	GQueue           history;    /* Line */
	GPtrArray       *late;       /* answers that came while the line was down */
	gint64           turns;
	gboolean         was_ready;
	gboolean         over;
	guint            retries;
	gint64           ready_at;
	GSource         *retry;
	GSource         *goodbye;
	guint            looks;
	guint            quiet;
};

enum { SIGNAL_NOTE, SIGNAL_ENDED, N_SIGNALS };
static guint signals[N_SIGNALS];

G_DEFINE_TYPE(ClawtCallRealtime, clawt_call_realtime, G_TYPE_OBJECT)

static void
ask_free(gpointer data)
{
	Ask *ask = data;

	g_free(ask->id);
	g_free(ask->request);
	g_free(ask->tool);
	g_string_free(ask->answer, TRUE);
	g_free(ask);
}

static void
line_free(gpointer data)
{
	Line *line = data;

	g_free(line->text);
	g_free(line);
}

static void
drop_source(GSource **source)
{
	if (*source == NULL)
		return;
	g_source_destroy(*source);
	g_clear_pointer(source, g_source_unref);
}

static void
later(ClawtCallRealtime *self, GSource **source, guint milliseconds,
      GSourceFunc func)
{
	drop_source(source);
	*source = g_timeout_source_new(milliseconds);
	g_source_set_callback(*source, func, self, NULL);
	g_source_attach(*source, g_main_context_get_thread_default());
}

/* ── What the settings say ───────────────────────────────────────── */

static const gchar *
text_of(JsonObject *settings, const gchar *member)
{
	const gchar *text = json_object_get_string_member_with_default(settings,
		member, NULL);

	return text != NULL && *text != '\0' ? text : NULL;
}

static ClawtCallRealtimeService
service_of(JsonObject *settings)
{
	gint service = CLAWT_CALL_REALTIME_SERVICE_NONE;

	if (!clawt_enum_from_nick(CLAWT_TYPE_CALL_REALTIME_SERVICE,
	                          text_of(settings, "service"), &service))
		return CLAWT_CALL_REALTIME_SERVICE_NONE;
	return (ClawtCallRealtimeService)service;
}

gboolean
clawt_call_realtime_usable(ClawtCallRealtimeService service,
                           const gchar *url, GError **error)
{
	g_autoptr(GUri) uri = NULL;
	const gchar *scheme;

	if (service == CLAWT_CALL_REALTIME_SERVICE_NONE) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		                    "this agent's calls.mode is realtime, and there "
		                    "is no voice for it: choose "
		                    "calls.realtime.service (docs/calls.org)");
		return FALSE;
	}
	if (url == NULL || *url == '\0')
		return TRUE;
	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	scheme = uri != NULL ? g_uri_get_scheme(uri) : NULL;
	if (uri == NULL || g_uri_get_host(uri) == NULL ||
	    *g_uri_get_host(uri) == '\0' ||
	    (g_strcmp0(scheme, "ws") != 0 && g_strcmp0(scheme, "wss") != 0)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "calls.realtime.url has to be the service's "
		                    "ws:// or wss:// address");
		return FALSE;
	}
	return TRUE;
}

gchar *
clawt_call_realtime_leaves(ClawtCallRealtimeService service,
                           const gchar *url)
{
	if (service == CLAWT_CALL_REALTIME_SERVICE_NONE)
		return NULL;
	if (url == NULL || *url == '\0')
		url = service == CLAWT_CALL_REALTIME_SERVICE_XAI
			? AI_XAI_REALTIME_URL : AI_OPENAI_REALTIME_URL;
	return clawt_call_speech_leaves(CLAWT_CALL_SERVICE_OPENAI, url);
}

/* What the daemon says of the agent, and what the agent says of itself. */
static gchar *
instructions_of(JsonObject *settings)
{
	const gchar *given = text_of(settings, "instructions");
	const gchar *workspace = text_of(settings, "workspace");
	g_autofree gchar *path = NULL;
	g_autofree gchar *soul = NULL;
	g_autofree gchar *whole = NULL;
	gsize length = 0;

	if (given == NULL)
		given = "";
	if (workspace == NULL)
		return g_strdup(given);
	path = g_build_filename(workspace, PERSONA_FILE, NULL);
	/* The agent can write it, and put a link there: read by those rules. */
	if (!clawt_beneath_read(workspace, path,
	                        json_object_get_boolean_member_with_default(
	                        	settings, "follow", FALSE),
	                        1024 * 1024, &soul, &length, NULL))
		return g_strdup(given);
	whole = g_utf8_make_valid(soul, (gssize)length);
	if (strlen(whole) > PERSONA_BYTES)
		*g_utf8_find_prev_char(whole, whole + PERSONA_BYTES + 1) = '\0';
	return g_strdup_printf("%s\n\nWho you are, in your own words:\n%s", given,
	                       whole);
}

static AiRealtimeVoice *
voice_new(GObject *transport, JsonObject *settings, GError **error)
{
	static const gchar * const names[] = { "url", "model", "voice" };
	ClawtCallRealtimeService service = service_of(settings);
	AiRealtimeVoice *voice;
	guint i;

	if (!clawt_call_realtime_usable(service, text_of(settings, "url"), error))
		return NULL;
	voice = ai_realtime_voice_new(AI_AUDIO_TRANSPORT(transport),
		service == CLAWT_CALL_REALTIME_SERVICE_XAI
			? AI_SPEECH_PROTOCOL_XAI : AI_SPEECH_PROTOCOL_OPENAI);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
		if (text_of(settings, names[i]) != NULL)
			g_object_set(voice, names[i], text_of(settings, names[i]), NULL);
	g_object_set(voice, "api-key", text_of(settings, "key"), NULL);
	return voice;
}

/* ── Telling the daemon ──────────────────────────────────────────── */

static JsonObject *
note_new(const gchar *kind)
{
	JsonObject *note = json_object_new();

	json_object_set_string_member(note, "kind", kind);
	return note;
}

static void
send_note(ClawtCallRealtime *self, JsonObject *note)
{
	if (!self->over)
		g_signal_emit(self, signals[SIGNAL_NOTE], 0, note);
	json_object_unref(note);
}

static void
end(ClawtCallRealtime *self, const gchar *reason, gboolean failed)
{
	if (self->over)
		return;
	self->over = TRUE;
	g_signal_emit(self, signals[SIGNAL_ENDED], 0, reason, failed);
}

static void
caption(ClawtCallRealtime *self, gboolean caller, const gchar *text,
        gboolean final, gboolean cut)
{
	JsonObject *note;
	Line *line;

	if (final) {
		line = g_new0(Line, 1);
		line->caller = caller;
		line->text = g_strdup(text);
		g_queue_push_tail(&self->history, line);
		if (self->history.length > HISTORY_LINES)
			line_free(g_queue_pop_head(&self->history));
	}
	note = note_new("caption");
	json_object_set_string_member(note, "who", caller ? "caller" : "agent");
	json_object_set_string_member(note, "text", text);
	json_object_set_boolean_member(note, "final", final);
	if (cut)
		json_object_set_boolean_member(note, "cut", TRUE);
	send_note(self, note);
}

static void
on_transcript(AiRealtimeVoice *voice, const gchar *text, gboolean final,
              gpointer user_data)
{
	(void)voice;
	caption(user_data, TRUE, text, final, FALSE);
}

static void
on_reply(AiRealtimeVoice *voice, const gchar *text, gboolean interrupted,
         gpointer user_data)
{
	(void)voice;
	if (text != NULL && *text != '\0')
		caption(user_data, FALSE, text, TRUE, interrupted);
}

static void
on_state(GObject *voice, GParamSpec *pspec, gpointer user_data)
{
	JsonObject *note = note_new("state");
	g_autoptr(GEnumClass) klass = g_type_class_ref(AI_TYPE_VOICE_STATE);
	GEnumValue *value = g_enum_get_value(klass,
		(gint)ai_realtime_voice_get_state(AI_REALTIME_VOICE(voice)));
	gboolean muted = FALSE;

	(void)pspec;

	g_object_get(voice, "muted", &muted, NULL);
	json_object_set_string_member(note, "state",
	                              value != NULL ? value->value_nick : "");
	json_object_set_boolean_member(note, "muted", muted);
	send_note(user_data, note);
}

/* ── The three tools ─────────────────────────────────────────────── */

static Ask *
find_ask(ClawtCallRealtime *self, gint64 turn)
{
	guint i;

	for (i = 0; i < self->asks->len; i++) {
		Ask *ask = g_ptr_array_index(self->asks, i);

		if (ask->turn == turn)
			return ask;
	}
	return NULL;
}

static void
ask_agent(ClawtCallRealtime *self, const gchar *id, const gchar *arguments)
{
	g_autoptr(GBytes) bytes = g_bytes_new_static(arguments,
	                                             strlen(arguments));
	g_autoptr(JsonObject) object = clawt_call_media_parse_json(bytes);
	const gchar *request = object != NULL ? text_of(object, "request") : NULL;
	JsonObject *note;
	Ask *ask;

	if (request == NULL) {
		ai_realtime_voice_answer_tool(self->voice, id,
			"Nothing was asked: put what is wanted in request.");
		return;
	}
	if (self->asks->len >= MOST_ASKS) {
		ai_realtime_voice_answer_tool(self->voice, id,
			"Not asked: too much is being worked on already. Say that this "
			"has to wait until something of it is done.");
		return;
	}
	ask = g_new0(Ask, 1);
	ask->turn = ++self->turns;
	ask->id = g_strdup(id);
	ask->request = g_strdup(request);
	ask->answer = g_string_new(NULL);
	ask->asked_at = g_get_monotonic_time();
	g_ptr_array_add(self->asks, ask);
	note = note_new("ask");
	json_object_set_int_member(note, "turn", ask->turn);
	json_object_set_string_member(note, "text", request);
	send_note(self, note);
}

static void
check_progress(ClawtCallRealtime *self, const gchar *id)
{
	g_autoptr(GString) out = g_string_new(NULL);
	gint64 now = g_get_monotonic_time();
	guint i;

	for (i = 0; i < self->asks->len; i++) {
		Ask *ask = g_ptr_array_index(self->asks, i);

		g_string_append_printf(out, "\"%s\": not finished after %"
			G_GINT64_FORMAT " seconds", ask->request,
			(now - ask->asked_at) / G_USEC_PER_SEC);
		if (ask->tool != NULL)
			g_string_append_printf(out, ", using %s now", ask->tool);
		if (ask->answer->len > 0) {
			glong length = g_utf8_strlen(ask->answer->str, -1);

			g_string_append_printf(out, "; the last it wrote is: %s",
				g_utf8_offset_to_pointer(ask->answer->str,
					MAX(length - PROGRESS_CHARS, 0)));
		}
		g_string_append(out, ".\n");
	}
	if (out->len == 0)
		g_string_append(out, "Nothing is being worked on.");
	ai_realtime_voice_answer_tool(self->voice, id, out->str);
}

/* Once nothing has been said for two looks in a row, or it takes too long. */
static gboolean
on_goodbye_look(gpointer user_data)
{
	g_autoptr(ClawtCallRealtime) self = g_object_ref(user_data);

	self->quiet = ai_realtime_voice_get_state(self->voice) ==
	              AI_VOICE_SPEAKING ? 0 : self->quiet + 1;
	if (self->quiet < 2 && ++self->looks < GOODBYE_LOOKS)
		return G_SOURCE_CONTINUE;
	g_clear_pointer(&self->goodbye, g_source_unref);
	end(self, "the agent hung up", FALSE);
	return G_SOURCE_REMOVE;
}

static void
on_tool_call(AiRealtimeVoice *voice, const gchar *id, const gchar *name,
             const gchar *arguments, gpointer user_data)
{
	g_autoptr(ClawtCallRealtime) self = g_object_ref(user_data);

	if (g_str_equal(name, CLAWT_CALL_REALTIME_ASK))
		ask_agent(self, id, arguments);
	else if (g_str_equal(name, CLAWT_CALL_REALTIME_PROGRESS))
		check_progress(self, id);
	else if (g_str_equal(name, CLAWT_CALL_REALTIME_HANG_UP)) {
		/* Not answered: it would say something about that too. */
		if (self->goodbye == NULL)
			later(self, &self->goodbye, GOODBYE_LOOK_MS, on_goodbye_look);
	} else {
		/* A model can make one up.  There are three, and no fourth. */
		ai_realtime_voice_answer_tool(voice, id,
			"There is no such tool. Ask the agent with ask_agent.");
	}
}

/* ── The line ────────────────────────────────────────────────────── */

static gboolean
on_retry(gpointer user_data)
{
	g_autoptr(ClawtCallRealtime) self = g_object_ref(user_data);
	g_autoptr(GError) error = NULL;
	GList *each;

	g_clear_pointer(&self->retry, g_source_unref);
	if (!ai_realtime_voice_start(self->voice, &error)) {
		end(self, error->message, TRUE);
		return G_SOURCE_REMOVE;
	}
	/* It remembers nothing of the call it is on. */
	ai_realtime_voice_add_text(self->voice, "system",
		"The line dropped for a moment. This is what was said on the call "
		"until then; go on from there, and do not greet them again.");
	for (each = self->history.head; each != NULL; each = each->next) {
		Line *line = each->data;

		ai_realtime_voice_add_text(self->voice,
			line->caller ? "user" : "assistant", line->text);
	}
	if (self->late->len > 0) {
		guint i;

		for (i = 0; i < self->late->len; i++)
			ai_realtime_voice_add_text(self->voice, "system",
			                           g_ptr_array_index(self->late, i));
		g_ptr_array_set_size(self->late, 0);
		ai_realtime_voice_respond(self->voice, NULL);
	}
	return G_SOURCE_REMOVE;
}

static void
on_error(AiRealtimeVoice *voice, GError *error, gpointer user_data)
{
	g_autoptr(ClawtCallRealtime) self = g_object_ref(user_data);
	JsonObject *note;

	if (!ai_realtime_voice_is_connected(voice)) {
		if (self->ready_at != 0 &&
		    g_get_monotonic_time() - self->ready_at > HELD_USEC)
			self->retries = 0;
		self->ready_at = 0;
		/* One that never took the call would not take it now either. */
		if (!self->was_ready || self->retries >= RETRIES ||
		    self->goodbye != NULL) {
			end(self, error->message, TRUE);
			return;
		}
		self->retries++;
		later(self, &self->retry, RETRY_MS * self->retries, on_retry);
	}
	note = note_new("trouble");
	json_object_set_string_member(note, "text", error->message);
	send_note(self, note);
}

static void
on_connected(GObject *voice, GParamSpec *pspec, gpointer user_data)
{
	ClawtCallRealtime *self = user_data;

	(void)pspec;

	if (!ai_realtime_voice_is_connected(AI_REALTIME_VOICE(voice)))
		return;
	self->ready_at = g_get_monotonic_time();
	if (self->was_ready) {
		/* Told to be over, or the caller goes on reading of it. */
		send_note(self, note_new("trouble"));
		return;
	}
	self->was_ready = TRUE;
	send_note(self, note_new("ready"));
}

/* ── From the daemon ─────────────────────────────────────────────── */

/* The agent's answer, for the voice to give. */
static void
answer(ClawtCallRealtime *self, Ask *ask, const gchar *text,
       const gchar *failed)
{
	g_autofree gchar *whole = NULL;

	if (failed != NULL)
		whole = g_strdup_printf("That did not work: %s", failed);
	else if (ask->answer->len > 0)
		whole = g_utf8_substring(ask->answer->str, 0,
			MIN(g_utf8_strlen(ask->answer->str, -1), ANSWER_CHARS));
	else if (text != NULL && *text != '\0')
		whole = g_utf8_substring(text, 0,
			MIN(g_utf8_strlen(text, -1), ANSWER_CHARS));
	else
		whole = g_strdup("It is finished, and there is nothing to say "
		                 "about it.");

	if (!ai_realtime_voice_answer_tool(self->voice, ask->id, whole)) {
		/* Asked before the line dropped: the service has forgotten. */
		g_autofree gchar *late = g_strdup_printf("You had asked: \"%s\". "
			"The answer has come: %s", ask->request, whole);

		if (self->retry != NULL) {
			/* Nobody is there to be told: with the rest, when somebody is. */
			g_ptr_array_add(self->late, g_steal_pointer(&late));
		} else {
			ai_realtime_voice_add_text(self->voice, "system", late);
			ai_realtime_voice_respond(self->voice, NULL);
		}
	}
	g_ptr_array_remove(self->asks, ask);
}

static void
say(ClawtCallRealtime *self, const gchar *text)
{
	g_autofree gchar *how = g_strdup_printf("Say this to them now, in these "
		"words, and nothing else: %s", text);

	ai_realtime_voice_respond(self->voice, how);
}

gboolean
clawt_call_realtime_take(ClawtCallRealtime *self, JsonObject *note)
{
	const gchar *kind;
	const gchar *text;
	Ask *ask;

	g_return_val_if_fail(CLAWT_IS_CALL_REALTIME(self), FALSE);
	g_return_val_if_fail(note != NULL, FALSE);

	kind = json_object_get_string_member_with_default(note, "kind", "");
	text = json_object_get_string_member_with_default(note, "text", NULL);
	ask = find_ask(self, json_object_get_int_member_with_default(note, "turn",
	                                                             0));

	if (g_str_equal(kind, "text")) {
		if (ask != NULL && text != NULL)
			g_string_append(ask->answer, text);
	} else if (g_str_equal(kind, "tool")) {
		if (ask != NULL) {
			g_free(ask->tool);
			ask->tool = g_strdup(json_object_get_string_member_with_default(
				note, "name", "a tool"));
		}
	} else if (g_str_equal(kind, "tool_end")) {
		if (ask != NULL)
			g_clear_pointer(&ask->tool, g_free);
	} else if (g_str_equal(kind, "finished")) {
		if (ask != NULL)
			answer(self, ask, text,
			       json_object_get_string_member_with_default(note, "error",
			                                                  NULL));
	} else if (g_str_equal(kind, "say")) {
		if (text != NULL && *text != '\0')
			say(self, text);
	} else if (g_str_equal(kind, "mute")) {
		g_object_set(self->voice, "muted",
			json_object_get_boolean_member_with_default(note, "on", TRUE),
			NULL);
	} else {
		return FALSE;
	}
	return TRUE;
}

void
clawt_call_realtime_start(ClawtCallRealtime *self, const gchar *greeting)
{
	g_autoptr(GError) error = NULL;

	g_return_if_fail(CLAWT_IS_CALL_REALTIME(self));

	if (!ai_realtime_voice_start(self->voice, &error)) {
		end(self, error->message, TRUE);
		return;
	}
	if (greeting != NULL && *greeting != '\0')
		say(self, greeting);
}

void
clawt_call_realtime_stop(ClawtCallRealtime *self)
{
	g_return_if_fail(CLAWT_IS_CALL_REALTIME(self));

	self->over = TRUE;
	drop_source(&self->retry);
	drop_source(&self->goodbye);
	if (self->voice != NULL)
		ai_realtime_voice_stop(self->voice);
}

/* ── Trying it ───────────────────────────────────────────────────── */

typedef struct {
	AiRealtimeVoice *voice;
	GSource         *timer;
	gint64           started;
} Try;

static void
try_free(gpointer data)
{
	Try *attempt = data;

	drop_source(&attempt->timer);
	g_clear_object(&attempt->voice);
	g_free(attempt);
}

/* Consumes the task, which the handlers hold.  %NULL for no error. */
static void
try_over(GTask *task, const gchar *error)
{
	Try *attempt = g_task_get_task_data(task);
	JsonObject *report = json_object_new();

	drop_source(&attempt->timer);
	json_object_set_boolean_member(report, "ok", error == NULL);
	if (error != NULL)
		json_object_set_string_member(report, "error", error);
	else
		json_object_set_int_member(report, "ms",
			(g_get_monotonic_time() - attempt->started) / 1000);
	if (attempt->voice != NULL) {
		g_signal_handlers_disconnect_by_data(attempt->voice, task);
		ai_realtime_voice_stop(attempt->voice);
	}
	g_task_return_pointer(task, report, (GDestroyNotify)json_object_unref);
	g_object_unref(task);
}

static void
on_try_connected(GObject *voice, GParamSpec *pspec, gpointer user_data)
{
	(void)pspec;
	if (ai_realtime_voice_is_connected(AI_REALTIME_VOICE(voice)))
		try_over(user_data, NULL);
}

static void
on_try_error(AiRealtimeVoice *voice, GError *error, gpointer user_data)
{
	(void)voice;
	try_over(user_data, error->message);
}

static gboolean
on_try_late(gpointer user_data)
{
	try_over(user_data, "it did not answer in time");
	return G_SOURCE_REMOVE;
}

void
clawt_call_realtime_check_async(JsonObject *settings, guint timeout_ms,
                                GAsyncReadyCallback callback,
                                gpointer user_data)
{
	/* It is never joined, so nothing is heard and nothing is played. */
	g_autoptr(GObject) silent = g_object_new(AI_TYPE_LOCAL_AUDIO_TRANSPORT,
	                                         NULL);
	g_autoptr(GError) error = NULL;
	GTask *task;
	Try *attempt;

	g_return_if_fail(settings != NULL);

	attempt = g_new0(Try, 1);
	attempt->started = g_get_monotonic_time();
	task = g_task_new(NULL, NULL, callback, user_data);
	g_task_set_source_tag(task, clawt_call_realtime_check_async);
	g_task_set_task_data(task, attempt, try_free);

	attempt->voice = voice_new(silent, settings, &error);
	if (attempt->voice == NULL) {
		try_over(task, error->message);
		return;
	}
	g_signal_connect(attempt->voice, "notify::connected",
	                 G_CALLBACK(on_try_connected), task);
	g_signal_connect(attempt->voice, "error", G_CALLBACK(on_try_error), task);
	attempt->timer = g_timeout_source_new(timeout_ms);
	g_source_set_callback(attempt->timer, on_try_late, task, NULL);
	g_source_attach(attempt->timer, g_task_get_context(task));
	if (!ai_realtime_voice_start(attempt->voice, &error))
		try_over(task, error->message);
}

JsonObject *
clawt_call_realtime_check_finish(GAsyncResult *result)
{
	g_return_val_if_fail(G_IS_TASK(result), NULL);

	return g_task_propagate_pointer(G_TASK(result), NULL);
}

/* ── The object ──────────────────────────────────────────────────── */

static void
add_tools(AiRealtimeVoice *voice)
{
	g_autoptr(AiTool) ask = ai_tool_new(CLAWT_CALL_REALTIME_ASK,
		"Ask the agent you speak for to look something up, answer from what "
		"it knows, or do something. It can take from seconds to minutes; go "
		"on talking meanwhile. What the caller shows with their camera or "
		"screen goes to it with the question.");
	g_autoptr(AiTool) progress = ai_tool_new(CLAWT_CALL_REALTIME_PROGRESS,
		"Find out how far the agent is with what you asked it and have no "
		"answer to yet.");
	g_autoptr(AiTool) hang_up = ai_tool_new(CLAWT_CALL_REALTIME_HANG_UP,
		"End the call. Only when they have said goodbye or asked you to, and "
		"after you have said goodbye yourself.");

	ai_tool_add_parameter(ask, "request", "string",
		"What is wanted, in full: the agent has a transcript of the call, "
		"and does not hear it.", TRUE);
	ai_realtime_voice_add_tool(voice, ask);
	ai_realtime_voice_add_tool(voice, progress);
	ai_realtime_voice_add_tool(voice, hang_up);
}

ClawtCallRealtime *
clawt_call_realtime_new(GObject *transport, JsonObject *settings,
                        GError **error)
{
	g_autofree gchar *instructions = NULL;
	AiRealtimeVoice *voice;
	ClawtCallRealtime *self;

	g_return_val_if_fail(AI_IS_AUDIO_TRANSPORT(transport), NULL);
	g_return_val_if_fail(settings != NULL, NULL);

	voice = voice_new(transport, settings, error);
	if (voice == NULL)
		return NULL;
	instructions = instructions_of(settings);
	g_object_set(voice, "instructions", instructions,
	             "participant", CLAWT_CALL_TRANSPORT_CALLER, NULL);
	add_tools(voice);

	self = g_object_new(CLAWT_TYPE_CALL_REALTIME, NULL);
	self->voice = voice;
	g_signal_connect(voice, "transcript", G_CALLBACK(on_transcript), self);
	g_signal_connect(voice, "reply", G_CALLBACK(on_reply), self);
	g_signal_connect(voice, "tool-call", G_CALLBACK(on_tool_call), self);
	g_signal_connect(voice, "error", G_CALLBACK(on_error), self);
	g_signal_connect(voice, "notify::connected", G_CALLBACK(on_connected),
	                 self);
	g_signal_connect(voice, "notify::state", G_CALLBACK(on_state), self);
	g_signal_connect(voice, "notify::muted", G_CALLBACK(on_state), self);
	return self;
}

static void
clawt_call_realtime_dispose(GObject *object)
{
	ClawtCallRealtime *self = CLAWT_CALL_REALTIME(object);

	self->over = TRUE;
	drop_source(&self->retry);
	drop_source(&self->goodbye);
	if (self->voice != NULL) {
		g_signal_handlers_disconnect_by_data(self->voice, self);
		ai_realtime_voice_stop(self->voice);
	}
	g_clear_object(&self->voice);

	G_OBJECT_CLASS(clawt_call_realtime_parent_class)->dispose(object);
}

static void
clawt_call_realtime_finalize(GObject *object)
{
	ClawtCallRealtime *self = CLAWT_CALL_REALTIME(object);

	g_ptr_array_unref(self->asks);
	g_ptr_array_unref(self->late);
	g_queue_clear_full(&self->history, line_free);

	G_OBJECT_CLASS(clawt_call_realtime_parent_class)->finalize(object);
}

static void
clawt_call_realtime_class_init(ClawtCallRealtimeClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = clawt_call_realtime_dispose;
	G_OBJECT_CLASS(klass)->finalize = clawt_call_realtime_finalize;

	/**
	 * ClawtCallRealtime::note:
	 * @self: the voice
	 * @note: (type JsonObject): `ready`, `ask`, `caption`, `state` or
	 *   `trouble`
	 *
	 * Something for the daemon to know.
	 *
	 * Since: 0.110.0
	 */
	signals[SIGNAL_NOTE] = g_signal_new("note", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		JSON_TYPE_OBJECT);

	/**
	 * ClawtCallRealtime::ended:
	 * @self: the voice
	 * @reason: why, in words
	 * @failed: whether that is a failure
	 *
	 * It hung up, or its service did and does not come back.  Once.
	 *
	 * Since: 0.110.0
	 */
	signals[SIGNAL_ENDED] = g_signal_new("ended", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
		G_TYPE_STRING, G_TYPE_BOOLEAN);
}

static void
clawt_call_realtime_init(ClawtCallRealtime *self)
{
	self->asks = g_ptr_array_new_with_free_func(ask_free);
	self->late = g_ptr_array_new_with_free_func(g_free);
	g_queue_init(&self->history);
}
