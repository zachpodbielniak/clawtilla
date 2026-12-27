/*
 * clawt-call-engine.c - One call's voice: what clawtilla-call runs
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <ai-glib.h>

#include "call/clawt-call-engine.h"
#include "call/clawt-call-portrait.h"
#include "call/clawt-call-realtime.h"
#include "call/clawt-call-responder.h"
#include "call/clawt-call-speech.h"
#include "call/clawt-call-transport.h"

/*
 * How long a turn may take before the caller is told that it is taking too
 * long and it is given up.  An agent at work is not a chat model, and the
 * daemon has limits of its own (agents.turn_timeout_seconds).
 */
#define TURN_DEADLINE_MS (30 * 60 * 1000)

/*
 * How often a face is drawn while its mouth moves, and how often anyway: a
 * camera nobody hears from for long is taken to be off.
 */
#define FACE_MS (100)
#define FACE_STILL_MS (1000)

/* Pictures are not queued behind this much that was not taken. */
#define PICTURES_WAITING (512 * 1024)

/* The longest side of the agent's screen on a call. */
#define SCREEN_SIDE (1920)

/* A picture source, and how much of it the agent has been shown. */
typedef struct {
	GBytes   *newest;
	gboolean  fresh;      /* newer than what the agent has */
} Source;

struct _ClawtCallEngine {
	GObject parent_instance;

	ClawtCallLine      *notes;
	ClawtCallLine      *media;
	ClawtCallTransport *transport;
	ClawtCallResponder *responder;
	AiVoiceSession     *session;
	ClawtCallRealtime  *realtime;    /* in the place of the session */
	gchar              *greeting;    /* for it to say */
	GObject            *recognizer;
	GObject            *synthesizer;
	GObject            *activity;
	Source              sources[CLAWT_CALL_PICTURE_SCREEN + 1];

	/* For a caller's end that draws no face of its own. */
	ClawtCallPortrait  *portrait;
	GSource            *face_timer;
	gboolean            drawing;
	gint64              drawn_at;
	guint               drawn;       /* the mouth and the lids it had */

	gchar              *screen;      /* a picture of it, to be sent */
	gboolean            shrinking;
	gboolean            showing;     /* the last one sent was a picture */

	/* A voice that takes too long to begin what it is to say. */
	GSource            *slow_timer;
	guint               slow_ms;
	gchar              *slow_advice;
	gboolean            slow;        /* and it was said */

	gboolean            group;
	gboolean            over;
};

enum { SIGNAL_ENDED, N_SIGNALS };
static guint signals[N_SIGNALS];

G_DEFINE_TYPE(ClawtCallEngine, clawt_call_engine, G_TYPE_OBJECT)

static JsonObject *
note_new(const gchar *kind)
{
	JsonObject *note = json_object_new();

	json_object_set_string_member(note, "kind", kind);
	return note;
}

static void
send_note(ClawtCallEngine *self, JsonObject *note)
{
	clawt_call_line_send(self->notes, clawt_call_media_json(
		CLAWT_CALL_MEDIA_NOTE, note));
	json_object_unref(note);
}

static void
clear_slow_timer(ClawtCallEngine *self)
{
	if (self->slow_timer == NULL)
		return;
	g_source_destroy(self->slow_timer);
	g_clear_pointer(&self->slow_timer, g_source_unref);
}

/* The end of the call, once, and both connections with it. */
static void
end_call(ClawtCallEngine *self, const gchar *reason)
{
	if (self->over)
		return;
	self->over = TRUE;

	g_object_ref(self);
	clear_slow_timer(self);
	if (self->session != NULL)
		ai_voice_session_stop(self->session);
	if (self->realtime != NULL)
		clawt_call_realtime_stop(self->realtime);
	clawt_call_line_close(self->media, reason);
	clawt_call_line_close(self->notes, reason);
	g_signal_emit(self, signals[SIGNAL_ENDED], 0, reason);
	g_object_unref(self);
}

/* ── Pictures ────────────────────────────────────────────────────── */

static void
on_picture(ClawtCallTransport *transport, guint source, GBytes *jpeg,
           gpointer user_data)
{
	ClawtCallEngine *self = user_data;
	Source *from = &self->sources[source];

	(void)transport;

	/* The same picture again is nothing new to look at. */
	if (jpeg != NULL && from->newest != NULL &&
	    g_bytes_equal(jpeg, from->newest))
		return;

	g_clear_pointer(&from->newest, g_bytes_unref);
	if (jpeg != NULL)
		from->newest = g_bytes_ref(jpeg);
	from->fresh = jpeg != NULL;
}

/* Ahead of the note that says how many there are.  @all: seen or not. */
static guint
send_pictures(ClawtCallEngine *self, gboolean all)
{
	guint sent = 0;
	guint i;

	for (i = CLAWT_CALL_PICTURE_CAMERA; i <= CLAWT_CALL_PICTURE_SCREEN; i++) {
		Source *from = &self->sources[i];

		if (from->newest == NULL || (!from->fresh && !all))
			continue;
		from->fresh = FALSE;
		clawt_call_line_send(self->notes, clawt_call_media_picture(i,
			from->newest));
		sent++;
	}
	return sent;
}

/* ── The agent's own pictures ────────────────────────────────────── */

typedef struct {
	gdouble mouth;
	gint64  now_ms;
	gchar  *path;
} Drawing;

static void
drawing_free(gpointer data)
{
	Drawing *drawing = data;

	g_free(drawing->path);
	g_free(drawing);
}

static void
send_own(ClawtCallEngine *self, ClawtCallPicture source, GBytes *jpeg)
{
	if (!self->over && (jpeg == NULL ||
	    clawt_call_line_get_queued(self->media) < PICTURES_WAITING))
		clawt_call_line_send(self->media, clawt_call_media_picture(source,
			jpeg));
}

static void
face_run(GTask *task, gpointer source, gpointer data,
         GCancellable *cancellable)
{
	ClawtCallEngine *self = source;
	Drawing *drawing = data;
	GError *error = NULL;
	GBytes *jpeg = clawt_call_portrait_draw(self->portrait, drawing->now_ms,
	                                        drawing->mouth, &error);

	(void)cancellable;

	if (jpeg != NULL)
		g_task_return_pointer(task, jpeg, (GDestroyNotify)g_bytes_unref);
	else
		g_task_return_error(task, error);
}

static void
on_face(GObject *source, GAsyncResult *result, gpointer user_data)
{
	ClawtCallEngine *self = CLAWT_CALL_ENGINE(source);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) jpeg = g_task_propagate_pointer(G_TASK(result), &error);

	(void)user_data;

	self->drawing = FALSE;
	if (jpeg != NULL) {
		send_own(self, CLAWT_CALL_PICTURE_FACE, jpeg);
		return;
	}
	/* It would fail ten times a second for the whole call. */
	g_warning("call: no face is shown: %s", error->message);
	if (self->face_timer != NULL) {
		g_source_destroy(self->face_timer);
		g_clear_pointer(&self->face_timer, g_source_unref);
	}
}

static gboolean
on_face_due(gpointer user_data)
{
	ClawtCallEngine *self = user_data;
	g_autoptr(GTask) task = NULL;
	gint64 now = g_get_monotonic_time() / 1000;
	Drawing *drawing;
	guint looks;

	if (self->drawing || self->over)
		return G_SOURCE_CONTINUE;
	drawing = g_new0(Drawing, 1);
	drawing->now_ms = now;
	drawing->mouth = clawt_call_transport_get_mouth(self->transport);
	looks = (guint)(drawing->mouth * 32);
	if (looks == self->drawn && now - self->drawn_at < FACE_STILL_MS) {
		drawing_free(drawing);
		return G_SOURCE_CONTINUE;
	}
	self->drawn = looks;
	self->drawn_at = now;
	self->drawing = TRUE;
	task = g_task_new(self, NULL, on_face, NULL);
	g_task_set_source_tag(task, on_face_due);
	g_task_set_task_data(task, drawing, drawing_free);
	g_task_run_in_thread(task, face_run);
	return G_SOURCE_CONTINUE;
}

static void show_screen(ClawtCallEngine *self);

static void
screen_run(GTask *task, gpointer source, gpointer data,
           GCancellable *cancellable)
{
	const gchar *path = ((Drawing *)data)->path;
	g_autoptr(GBytes) image = NULL;
	GError *error = NULL;
	GBytes *jpeg = NULL;
	gchar *contents = NULL;
	gsize length = 0;

	(void)source;
	(void)cancellable;

	if (g_file_get_contents(path, &contents, &length, &error)) {
		image = g_bytes_new_take(contents, length);
		jpeg = clawt_call_picture_shrink(image, SCREEN_SIDE, &error);
	}
	if (jpeg != NULL)
		g_task_return_pointer(task, jpeg, (GDestroyNotify)g_bytes_unref);
	else
		g_task_return_error(task, error);
}

static void
on_screen(GObject *source, GAsyncResult *result, gpointer user_data)
{
	ClawtCallEngine *self = CLAWT_CALL_ENGINE(source);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) jpeg = g_task_propagate_pointer(G_TASK(result), &error);

	(void)user_data;

	self->shrinking = FALSE;
	/* One missing is one missing: the next comes within the second. */
	if (jpeg == NULL)
		g_info("call: a picture of the agent's screen was left out: %s",
		       error->message);
	else if (self->showing)
		send_own(self, CLAWT_CALL_PICTURE_AGENT_SCREEN, jpeg);
	show_screen(self);
}

/* Sends the newest picture of the agent's screen, one at a time. */
static void
show_screen(ClawtCallEngine *self)
{
	g_autoptr(GTask) task = NULL;
	Drawing *drawing;

	if (self->screen == NULL || self->shrinking || self->over)
		return;
	drawing = g_new0(Drawing, 1);
	drawing->path = g_steal_pointer(&self->screen);
	self->shrinking = TRUE;
	task = g_task_new(self, NULL, on_screen, NULL);
	g_task_set_source_tag(task, show_screen);
	g_task_set_task_data(task, drawing, drawing_free);
	g_task_run_in_thread(task, screen_run);
}

/* `screen`: `path` is a picture the daemon took; none, and it is off. */
static void
take_screen(ClawtCallEngine *self, JsonObject *note)
{
	const gchar *path = json_object_get_string_member_with_default(note,
		"path", NULL);

	g_clear_pointer(&self->screen, g_free);
	if (path == NULL) {
		if (self->showing)
			send_own(self, CLAWT_CALL_PICTURE_AGENT_SCREEN, NULL);
		self->showing = FALSE;
		return;
	}
	self->showing = TRUE;
	self->screen = g_strdup(path);
	show_screen(self);
}

/* ── From the voice engine ───────────────────────────────────────── */

static void
on_responder_note(ClawtCallResponder *responder, JsonObject *note,
                  gpointer user_data)
{
	ClawtCallEngine *self = user_data;
	const gchar *kind = json_object_get_string_member(note, "kind");

	(void)responder;

	if (g_str_equal(kind, "ask") || g_str_equal(kind, "join"))
		json_object_set_int_member(note, "pictures",
		                           send_pictures(self, FALSE));
	send_note(self, json_object_ref(note));
}

static void
on_transcript(AiVoiceSession *session, const gchar *speaker, const gchar *text,
              gboolean final, gpointer user_data)
{
	ClawtCallEngine *self = user_data;
	JsonObject *note = note_new("caption");

	(void)session;

	json_object_set_string_member(note, "who", "caller");
	/* Not while they still speak: whose words they are is known after. */
	if (self->group && final &&
	    g_strcmp0(speaker, CLAWT_CALL_TRANSPORT_CALLER_NAME) != 0)
		json_object_set_string_member(note, "speaker", speaker);
	json_object_set_string_member(note, "text", text);
	json_object_set_boolean_member(note, "final", final);
	send_note(user_data, note);
}

static void
send_trouble(ClawtCallEngine *self, const gchar *text)
{
	JsonObject *note = note_new("trouble");

	if (text != NULL)
		json_object_set_string_member(note, "text", text);
	send_note(self, note);
}

/*
 * A silence says nothing about whose it is: the agent has answered, and the
 * caller hears nothing for as long as the voice takes (VENTURE #1072).
 */
static gboolean
on_slow_voice(gpointer user_data)
{
	ClawtCallEngine *self = user_data;
	g_autofree gchar *text = g_strdup_printf("the voice is too slow: %.0f "
		"seconds and nothing to hear yet; %s", self->slow_ms / 1000.0,
		self->slow_advice);

	g_clear_pointer(&self->slow_timer, g_source_unref);
	if (!self->slow)
		send_trouble(self, text);
	self->slow = TRUE;
	return G_SOURCE_REMOVE;
}

/* The first sound of a sentence, or more of it. */
static void
on_voice(AiSpeechSynthesizer *voice, GBytes *pcm, gint rate,
         gpointer user_data)
{
	ClawtCallEngine *self = user_data;

	(void)voice;
	(void)pcm;
	(void)rate;

	/* In time, or the end of one that was not: only the first says that. */
	if (self->slow_timer == NULL)
		return;
	clear_slow_timer(self);
	if (self->slow)
		send_trouble(self, NULL);
	self->slow = FALSE;
}

/* A sentence, as it begins to be spoken. */
static void
on_reply(AiVoiceSession *session, const gchar *text, gpointer user_data)
{
	ClawtCallEngine *self = user_data;
	JsonObject *note = note_new("caption");

	(void)session;

	clear_slow_timer(self);
	self->slow_timer = g_timeout_source_new(self->slow_ms);
	g_source_set_callback(self->slow_timer, on_slow_voice, self, NULL);
	g_source_attach(self->slow_timer, g_main_context_get_thread_default());

	json_object_set_string_member(note, "who", "agent");
	json_object_set_string_member(note, "text", text);
	json_object_set_boolean_member(note, "final", TRUE);
	send_note(user_data, note);
}

static void
on_command(AiVoiceSession *session, const gchar *name, gpointer user_data)
{
	ClawtCallEngine *self = user_data;
	JsonObject *note = note_new("command");

	(void)session;

	json_object_set_string_member(note, "name", name);
	send_note(self, note);
	if (g_strcmp0(name, "hangup") == 0)
		end_call(self, "the caller said to hang up");
}

static void
on_state(GObject *session, GParamSpec *pspec, gpointer user_data)
{
	JsonObject *note = note_new("state");
	g_autoptr(GEnumClass) klass = g_type_class_ref(AI_TYPE_VOICE_STATE);
	AiVoiceState state = ai_voice_session_get_state(AI_VOICE_SESSION(session));
	GEnumValue *value = g_enum_get_value(klass, (gint)state);
	gboolean muted = FALSE;

	(void)pspec;

	/* Talked over: nobody waits for that sentence. */
	if (state != AI_VOICE_SPEAKING)
		clear_slow_timer(user_data);
	g_object_get(session, "muted", &muted, NULL);
	json_object_set_string_member(note, "state",
	                              value != NULL ? value->value_nick : "");
	json_object_set_boolean_member(note, "muted", muted);
	send_note(user_data, note);
}

/* A service failed.  The caller is told aloud; the daemon is told what. */
static void
on_trouble(AiVoiceSession *session, GError *error, gpointer user_data)
{
	ClawtCallEngine *self = user_data;

	(void)session;

	/* This one stands now, and a voice that keeps up does not end it. */
	self->slow = FALSE;
	send_trouble(self, error->message);
}

/* ── From the daemon ─────────────────────────────────────────────── */

static void
fail(ClawtCallEngine *self, const gchar *why)
{
	JsonObject *note = note_new("failed");

	json_object_set_string_member(note, "text", why);
	send_note(self, note);
	end_call(self, why);
}

static JsonObject *
member_object(JsonObject *note, const gchar *name)
{
	JsonNode *node = json_object_get_member(note, name);

	return node != NULL && JSON_NODE_HOLDS_OBJECT(node)
		? json_node_get_object(node) : NULL;
}

static void
on_joined(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(ClawtCallEngine) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!ai_audio_transport_join_finish(AI_AUDIO_TRANSPORT(source), result,
	                                    &error))
		fail(self, error->message);
	else if (!self->over) {
		/* That one says itself when it is ready to listen. */
		if (self->realtime != NULL)
			clawt_call_realtime_start(self->realtime, self->greeting);
		else
			send_note(self, note_new("ready"));
		if (self->over)
			return;
		if (self->portrait != NULL) {
			self->face_timer = g_timeout_source_new(FACE_MS);
			g_source_set_callback(self->face_timer, on_face_due, self, NULL);
			g_source_attach(self->face_timer,
			                g_main_context_get_thread_default());
			on_face_due(self);
		}
	}
}

/* ── A voice model in between ────────────────────────────────────── */

static void
on_realtime_note(ClawtCallRealtime *realtime, JsonObject *note,
                 gpointer user_data)
{
	ClawtCallEngine *self = user_data;

	(void)realtime;

	/* What they show is the agent's to see, whichever model speaks. */
	if (g_str_equal(json_object_get_string_member(note, "kind"), "ask"))
		json_object_set_int_member(note, "pictures",
		                           send_pictures(self, FALSE));
	send_note(self, json_object_ref(note));
}

static void
on_realtime_ended(ClawtCallRealtime *realtime, const gchar *reason,
                  gboolean failed, gpointer user_data)
{
	(void)realtime;
	if (failed)
		fail(user_data, reason);
	else
		end_call(user_data, reason);
}

static void
begin_realtime(ClawtCallEngine *self, JsonObject *settings, JsonObject *face,
               const gchar *greeting)
{
	g_autoptr(GError) error = NULL;

	self->realtime = clawt_call_realtime_new(G_OBJECT(self->transport),
	                                         settings, &error);
	if (self->realtime == NULL) {
		fail(self, error->message);
		return;
	}
	self->greeting = g_strdup(greeting);
	if (face != NULL)
		self->portrait = clawt_call_portrait_new(face);
	g_signal_connect(self->realtime, "note", G_CALLBACK(on_realtime_note),
	                 self);
	g_signal_connect(self->realtime, "ended", G_CALLBACK(on_realtime_ended),
	                 self);
	ai_audio_transport_join_async(AI_AUDIO_TRANSPORT(self->transport), "",
	                              "", NULL, on_joined, g_object_ref(self));
}

static void
begin(ClawtCallEngine *self, JsonObject *note)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) empty = json_object_new();
	JsonObject *hear = member_object(note, "hear");
	JsonObject *speak = member_object(note, "speak");
	JsonObject *face = member_object(note, "face");
	const gchar *names = json_object_get_string_member_with_default(note,
		"names", json_object_get_string_member_with_default(note, "name",
		                                                    NULL));
	const gchar *filler = json_object_get_string_member_with_default(note,
		"filler", "");
	const gchar *greeting = json_object_get_string_member_with_default(note,
		"greeting", "");
	gint64 filler_ms = json_object_get_int_member_with_default(note,
		"filler_ms", 1500);
	gint64 pause_ms = json_object_get_int_member_with_default(note,
		"pause_ms", 700);

	if (member_object(note, "realtime") != NULL) {
		begin_realtime(self, member_object(note, "realtime"), face, greeting);
		return;
	}
	if (self->recognizer == NULL)
		self->recognizer = clawt_call_speech_new_recognizer(
			hear != NULL ? hear : empty, &error);
	if (self->recognizer != NULL && self->synthesizer == NULL)
		self->synthesizer = clawt_call_speech_new_synthesizer(
			speak != NULL ? speak : empty, &error);
	if (self->recognizer == NULL || self->synthesizer == NULL) {
		fail(self, error->message);
		return;
	}
	if (self->activity == NULL) {
		self->activity = G_OBJECT(ai_webrtc_voice_activity_new());
		g_object_set(self->activity, "trailing-silence-ms",
		             (guint)CLAMP(pause_ms, 200, 5000), NULL);
	}

	clawt_call_responder_set_can_join(self->responder,
		json_object_get_boolean_member_with_default(note, "can_join",
		                                            FALSE));
	self->session = ai_voice_session_new_with_responder(
		AI_AUDIO_TRANSPORT(self->transport),
		AI_SPEECH_RECOGNIZER(self->recognizer),
		AI_SPEECH_SYNTHESIZER(self->synthesizer),
		AI_VOICE_ACTIVITY(self->activity),
		AI_VOICE_RESPONDER(self->responder));
	g_object_set(self->session,
	             "thinking-barge-in-confirm", TRUE,
	             "turn-deadline-ms", (guint)TURN_DEADLINE_MS,
	             "voice-commands", TRUE,
	             "assistant-names", names,
	             "tool-progress-message", filler,
	             "tool-progress-delay-ms", (guint)CLAMP(filler_ms, 0, 60000),
	             /* A turn may end with nothing to say, as in a chat. */
	             "empty-reply-message", "",
	             NULL);
	self->group = json_object_get_boolean_member_with_default(note, "group",
	                                                          FALSE);
	/*
	 * Among several people it answers what is said to it, by name, and is
	 * told the rest with that.
	 */
	if (self->group)
		g_object_set(self->session,
		             "room-mode", TRUE,
		             "speaker-identifier", self->transport,
		             NULL);
	if (face != NULL)
		self->portrait = clawt_call_portrait_new(face);
	self->slow_ms = (guint)CLAMP(json_object_get_int_member_with_default(note,
		"slow_ms", CLAWT_CALL_SPEECH_SLOW_MS), 1, G_MAXINT);
	self->slow_advice = clawt_call_speech_dup_slow_advice(
		speak != NULL ? speak : empty);
	g_signal_connect(self->synthesizer, "audio", G_CALLBACK(on_voice), self);
	g_signal_connect(self->session, "transcript", G_CALLBACK(on_transcript),
	                 self);
	g_signal_connect(self->session, "reply", G_CALLBACK(on_reply), self);
	g_signal_connect(self->session, "command", G_CALLBACK(on_command), self);
	g_signal_connect(self->session, "error", G_CALLBACK(on_trouble), self);
	g_signal_connect(self->session, "notify::state", G_CALLBACK(on_state),
	                 self);
	g_signal_connect(self->session, "notify::muted", G_CALLBACK(on_state),
	                 self);

	ai_audio_transport_join_async(AI_AUDIO_TRANSPORT(self->transport), "",
	                              "", NULL, on_joined, g_object_ref(self));
	if (*greeting != '\0')
		ai_voice_session_say(self->session, greeting);
}

static void
take_note(ClawtCallEngine *self, JsonObject *note)
{
	const gchar *kind = json_object_get_string_member_with_default(note,
		"kind", "");
	const gchar *text = json_object_get_string_member_with_default(note,
		"text", "");

	if (g_str_equal(kind, "end")) {
		end_call(self, json_object_get_string_member_with_default(note,
			"reason", "hung up"));
	} else if (self->session == NULL && self->realtime == NULL) {
		if (g_str_equal(kind, "begin"))
			begin(self, note);
	} else if (g_str_equal(kind, "screen")) {
		take_screen(self, note);
	} else if (g_str_equal(kind, "look")) {
		JsonObject *looked = note_new("looked");

		json_object_set_int_member(looked, "id",
			json_object_get_int_member_with_default(note, "id", 0));
		json_object_set_int_member(looked, "pictures",
		                           send_pictures(self, TRUE));
		send_note(self, looked);
	} else if (self->realtime != NULL) {
		clawt_call_realtime_take(self->realtime, note);
	} else if (g_str_equal(kind, "say")) {
		if (*text != '\0')
			ai_voice_session_say(self->session, text);
	} else if (g_str_equal(kind, "mute")) {
		g_object_set(self->session, "muted",
			json_object_get_boolean_member_with_default(note, "on",
			                                            TRUE), NULL);
	} else if (g_str_equal(kind, "can_join")) {
		clawt_call_responder_set_can_join(self->responder,
			json_object_get_boolean_member_with_default(note, "on",
			                                            FALSE));
	} else {
		clawt_call_responder_take(self->responder, note);
	}
}

static void
on_notes_frame(ClawtCallLine *line, guint kind, GBytes *payload,
               gpointer user_data)
{
	g_autoptr(ClawtCallEngine) self = g_object_ref(user_data);
	g_autoptr(JsonObject) note = NULL;

	(void)line;

	if (kind != CLAWT_CALL_MEDIA_NOTE || self->over)
		return;
	note = clawt_call_media_parse_json(payload);
	if (note != NULL)
		take_note(self, note);
}

static void
on_line_closed(ClawtCallLine *line, const gchar *reason, gpointer user_data)
{
	(void)line;
	end_call(user_data, reason);
}

void
clawt_call_engine_set_speech(ClawtCallEngine *self, GObject *recognizer,
                             GObject *synthesizer, GObject *activity)
{
	g_return_if_fail(CLAWT_IS_CALL_ENGINE(self));
	g_return_if_fail(AI_IS_SPEECH_RECOGNIZER(recognizer));
	g_return_if_fail(AI_IS_SPEECH_SYNTHESIZER(synthesizer));
	g_return_if_fail(AI_IS_VOICE_ACTIVITY(activity));

	g_set_object(&self->recognizer, recognizer);
	g_set_object(&self->synthesizer, synthesizer);
	g_set_object(&self->activity, activity);
}

ClawtCallEngine *
clawt_call_engine_new(GIOStream *notes, GIOStream *media)
{
	ClawtCallEngine *self;

	g_return_val_if_fail(G_IS_IO_STREAM(notes), NULL);
	g_return_val_if_fail(G_IS_IO_STREAM(media), NULL);

	self = g_object_new(CLAWT_TYPE_CALL_ENGINE, NULL);
	self->notes = clawt_call_line_new(notes);
	self->media = clawt_call_line_new(media);
	self->transport = clawt_call_transport_new(self->media);
	self->responder = clawt_call_responder_new();
	g_signal_connect(self->notes, "frame", G_CALLBACK(on_notes_frame), self);
	g_signal_connect(self->notes, "closed", G_CALLBACK(on_line_closed), self);
	g_signal_connect(self->media, "closed", G_CALLBACK(on_line_closed), self);
	g_signal_connect(self->transport, "picture", G_CALLBACK(on_picture), self);
	g_signal_connect(self->responder, "note", G_CALLBACK(on_responder_note),
	                 self);
	clawt_call_line_start(self->notes, NULL);
	return self;
}

static void
clawt_call_engine_dispose(GObject *object)
{
	ClawtCallEngine *self = CLAWT_CALL_ENGINE(object);
	guint i;

	self->over = TRUE;
	clear_slow_timer(self);
	if (self->synthesizer != NULL)
		g_signal_handlers_disconnect_by_data(self->synthesizer, self);
	if (self->face_timer != NULL) {
		g_source_destroy(self->face_timer);
		g_clear_pointer(&self->face_timer, g_source_unref);
	}
	if (self->session != NULL) {
		g_signal_handlers_disconnect_by_data(self->session, self);
		ai_voice_session_stop(self->session);
	}
	if (self->realtime != NULL) {
		g_signal_handlers_disconnect_by_data(self->realtime, self);
		clawt_call_realtime_stop(self->realtime);
	}
	/* A line that is being read keeps itself until it is closed. */
	if (self->notes != NULL) {
		g_signal_handlers_disconnect_by_data(self->notes, self);
		clawt_call_line_close(self->notes, "hung up");
	}
	if (self->media != NULL)
		g_signal_handlers_disconnect_by_data(self->media, self);
	if (self->transport != NULL)
		g_signal_handlers_disconnect_by_data(self->transport, self);
	if (self->responder != NULL)
		g_signal_handlers_disconnect_by_data(self->responder, self);
	g_clear_object(&self->session);
	g_clear_object(&self->realtime);
	g_clear_object(&self->transport);
	g_clear_object(&self->responder);
	g_clear_object(&self->notes);
	g_clear_object(&self->media);
	g_clear_object(&self->recognizer);
	g_clear_object(&self->synthesizer);
	g_clear_object(&self->activity);
	for (i = 0; i < G_N_ELEMENTS(self->sources); i++)
		g_clear_pointer(&self->sources[i].newest, g_bytes_unref);

	G_OBJECT_CLASS(clawt_call_engine_parent_class)->dispose(object);
}

static void
clawt_call_engine_finalize(GObject *object)
{
	ClawtCallEngine *self = CLAWT_CALL_ENGINE(object);

	/* Not before: a worker that draws keeps the engine, and uses this. */
	clawt_call_portrait_free(self->portrait);
	g_free(self->screen);
	g_free(self->greeting);
	g_free(self->slow_advice);

	G_OBJECT_CLASS(clawt_call_engine_parent_class)->finalize(object);
}

static void
clawt_call_engine_class_init(ClawtCallEngineClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = clawt_call_engine_dispose;
	G_OBJECT_CLASS(klass)->finalize = clawt_call_engine_finalize;

	/**
	 * ClawtCallEngine::ended:
	 * @self: the engine
	 * @reason: why, in words
	 *
	 * The call is over.  Emitted once; the goodbyes may still be on their
	 * way out.
	 *
	 * Since: 0.107.0
	 */
	signals[SIGNAL_ENDED] = g_signal_new("ended", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		G_TYPE_STRING);
}

static void
clawt_call_engine_init(ClawtCallEngine *self)
{
	(void)self;
}
