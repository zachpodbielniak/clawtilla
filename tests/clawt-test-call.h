/*
 * clawt-test-call.h - Speech for a call's tests, without a sound
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A letter is a sample with its number, so a "recording" says exactly what
 * it says: the ear reads it back, and a test can read what the voice said
 * out of the sound that reached the caller.
 */

#pragma once

#include <ai-glib.h>
#include <gio/gio.h>
#include <string.h>
#include <sys/socket.h>

#include "clawtilla.h"

/* Ten milliseconds of the caller's sound, and how long a word is held. */
#define TEST_CALL_FRAME (320)
#define TEST_CALL_WORDS_MS (500)

/* A sample that is speech and no letter. */
#define TEST_CALL_HUM (1)

/* @text as sound: letters, then a hum to @ms, then @quiet_ms of nothing. */
G_GNUC_UNUSED static GBytes *
clawt_test_call_sound(const gchar *text, guint ms, guint quiet_ms)
{
	gsize letters = strlen(text);
	gsize spoken = MAX((gsize)ms * 16, letters);
	gsize samples;
	gint16 *data;
	gsize i;

	spoken = (spoken + 159) / 160 * 160;
	samples = spoken + (gsize)quiet_ms * 16;
	data = g_new0(gint16, samples);
	for (i = 0; i < spoken; i++)
		data[i] = GINT16_TO_LE(i < letters ? (gint16)(guchar)text[i]
		                                   : TEST_CALL_HUM);
	return g_bytes_new_take(data, samples * 2);
}

/* The letters in @pcm, added to @into. */
G_GNUC_UNUSED static void
clawt_test_call_read(GString *into, GBytes *pcm)
{
	gsize length = 0;
	const guint8 *data = g_bytes_get_data(pcm, &length);
	gsize i;

	for (i = 0; i + 1 < length; i += 2) {
		gint16 sample;

		memcpy(&sample, data + i, 2);
		sample = GINT16_FROM_LE(sample);
		if (sample > TEST_CALL_HUM && sample < 256)
			g_string_append_c(into, (gchar)sample);
	}
}

/* ── An ear ──────────────────────────────────────────────────────── */

typedef struct { GObject parent; GString *heard; } TestEar;
typedef struct { GObjectClass parent; } TestEarClass;

static GType test_ear_get_type(void);
static void test_ear_iface(AiSpeechRecognizerInterface *iface);
G_DEFINE_TYPE_WITH_CODE(TestEar, test_ear, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_SPEECH_RECOGNIZER, test_ear_iface))

static gboolean
test_ear_begin(AiSpeechRecognizer *self, const gchar *speaker, GError **error)
{
	(void)speaker;
	(void)error;
	g_string_truncate(((TestEar *)self)->heard, 0);
	return TRUE;
}

static gboolean
test_ear_feed(AiSpeechRecognizer *self, const gchar *speaker, GBytes *pcm,
              GError **error)
{
	TestEar *ear = (TestEar *)self;
	gsize before = ear->heard->len;

	(void)error;
	clawt_test_call_read(ear->heard, pcm);
	if (ear->heard->len > before) {
		g_autofree gchar *text = g_strdup(ear->heard->str);

		g_signal_emit_by_name(self, "transcript", speaker, text, FALSE);
	}
	return TRUE;
}

static void
test_ear_end(AiSpeechRecognizer *self, const gchar *speaker)
{
	g_autofree gchar *text = g_strdup(((TestEar *)self)->heard->str);

	g_signal_emit_by_name(self, "transcript", speaker, text, TRUE);
}

static void
test_ear_cancel(AiSpeechRecognizer *self, const gchar *speaker)
{
	(void)speaker;
	g_string_truncate(((TestEar *)self)->heard, 0);
}

static void
test_ear_iface(AiSpeechRecognizerInterface *iface)
{
	iface->begin = test_ear_begin;
	iface->feed = test_ear_feed;
	iface->end = test_ear_end;
	iface->cancel = test_ear_cancel;
}

static void
test_ear_finalize(GObject *object)
{
	g_string_free(((TestEar *)object)->heard, TRUE);
	G_OBJECT_CLASS(test_ear_parent_class)->finalize(object);
}

static void
test_ear_class_init(TestEarClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = test_ear_finalize;
}

static void
test_ear_init(TestEar *self)
{
	self->heard = g_string_new(NULL);
}

/* ── A voice ─────────────────────────────────────────────────────── */

/* How long the voice takes to begin a sentence. */
G_GNUC_UNUSED static guint test_voice_delay_ms;

typedef struct { GObject parent; } TestVoice;
typedef struct { GObjectClass parent; } TestVoiceClass;

static GType test_voice_get_type(void);
static void test_voice_iface(AiSpeechSynthesizerInterface *iface);
G_DEFINE_TYPE_WITH_CODE(TestVoice, test_voice, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_SPEECH_SYNTHESIZER, test_voice_iface))

/* The task's data is the sound; its source the voice. */
static gboolean
test_voice_late(gpointer user_data)
{
	GTask *task = user_data;

	if (!g_task_return_error_if_cancelled(task)) {
		g_signal_emit_by_name(g_task_get_source_object(task), "audio",
		                      g_task_get_task_data(task), 16000);
		g_task_return_boolean(task, TRUE);
	}
	return G_SOURCE_REMOVE;
}

static void
test_voice_synthesize_async(AiSpeechSynthesizer *self, const gchar *text,
                            GCancellable *cancellable,
                            GAsyncReadyCallback callback, gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
	g_autoptr(GBytes) pcm = clawt_test_call_sound(text, 200, 0);

	if (test_voice_delay_ms > 0) {
		g_task_set_task_data(task, g_bytes_ref(pcm),
		                     (GDestroyNotify)g_bytes_unref);
		g_timeout_add_full(G_PRIORITY_DEFAULT, test_voice_delay_ms,
		                   test_voice_late, g_object_ref(task),
		                   g_object_unref);
		return;
	}
	g_signal_emit_by_name(self, "audio", pcm, 16000);
	g_task_return_boolean(task, TRUE);
}

static gboolean
test_voice_synthesize_finish(AiSpeechSynthesizer *self, GAsyncResult *result,
                             GError **error)
{
	(void)self;
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
test_voice_iface(AiSpeechSynthesizerInterface *iface)
{
	iface->synthesize_async = test_voice_synthesize_async;
	iface->synthesize_finish = test_voice_synthesize_finish;
}

static void test_voice_class_init(TestVoiceClass *klass) { (void)klass; }
static void test_voice_init(TestVoice *self) { (void)self; }

/* ── Who knows when somebody is speaking ─────────────────────────── */

typedef struct { GObject parent; gboolean speaking; } TestActivity;
typedef struct { GObjectClass parent; } TestActivityClass;

static GType test_activity_get_type(void);
static void test_activity_iface(AiVoiceActivityInterface *iface);
G_DEFINE_TYPE_WITH_CODE(TestActivity, test_activity, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_VOICE_ACTIVITY, test_activity_iface))

static gint
test_activity_process(AiVoiceActivity *activity, const gchar *speaker,
                      GBytes *pcm, GError **error)
{
	TestActivity *self = (TestActivity *)activity;
	gsize length = 0;
	const guint8 *data = g_bytes_get_data(pcm, &length);
	gboolean before = self->speaking;
	gsize i;

	(void)speaker;
	(void)error;
	self->speaking = FALSE;
	for (i = 0; i < length; i++)
		self->speaking |= data[i] != 0;
	return self->speaking ? AI_VOICE_ACTIVITY_SPEECH
	       : before       ? AI_VOICE_ACTIVITY_END
	                      : 0;
}

static void
test_activity_reset(AiVoiceActivity *self, const gchar *speaker)
{
	(void)speaker;
	((TestActivity *)self)->speaking = FALSE;
}

static void
test_activity_iface(AiVoiceActivityInterface *iface)
{
	iface->process = test_activity_process;
	iface->reset = test_activity_reset;
}

static void test_activity_class_init(TestActivityClass *klass) { (void)klass; }
static void test_activity_init(TestActivity *self) { (void)self; }

/* An engine that hears and speaks this way. */
G_GNUC_UNUSED static ClawtCallEngine *
clawt_test_call_engine(GIOStream *notes, GIOStream *media)
{
	ClawtCallEngine *engine = clawt_call_engine_new(notes, media);
	g_autoptr(GObject) ear = g_object_new(test_ear_get_type(), NULL);
	g_autoptr(GObject) voice = g_object_new(test_voice_get_type(), NULL);
	g_autoptr(GObject) activity = g_object_new(test_activity_get_type(), NULL);

	clawt_call_engine_set_speech(engine, ear, voice, activity);
	return engine;
}

/* ── The caller's end ────────────────────────────────────────────── */

typedef struct {
	ClawtCallLine *line;
	GString       *heard;     /* what was said to them */
	gchar         *closed;    /* why the line ended */
	guint32        sent;
	guint          sounds;    /* pieces that came */
	guint          flushes;
	guint          rate;      /* what READY said */
	gboolean       deaf;      /* takes sound and never says it was played */
	guint32        last;      /* the last piece's number */
	guint          pictures[2]; /* of its face, and of its screen */
	gboolean       shown[2];
} TestCaller;

G_GNUC_UNUSED static void
clawt_test_caller_frame(ClawtCallLine *line, guint kind, GBytes *payload,
                        TestCaller *self)
{
	g_autoptr(GBytes) pcm = NULL;
	guint32 number;
	guint32 rate;

	if (kind == CLAWT_CALL_MEDIA_READY) {
		g_autoptr(JsonObject) said = clawt_call_media_parse_json(payload);

		self->rate = (guint)json_object_get_int_member(said, "caller_rate");
	} else if (kind == CLAWT_CALL_MEDIA_FLUSH) {
		self->flushes++;
	} else if (kind == CLAWT_CALL_MEDIA_PICTURE) {
		gsize length = 0;
		const guint8 *data = g_bytes_get_data(payload, &length);
		guint of = data[0] == CLAWT_CALL_PICTURE_FACE ? 0 : 1;

		/* The agent's face, or its screen; four bytes, then a JPEG. */
		g_assert_true(data[0] == CLAWT_CALL_PICTURE_FACE ||
		              data[0] == CLAWT_CALL_PICTURE_AGENT_SCREEN);
		g_assert_cmpuint(length, >=, 4);
		self->shown[of] = length > 4;
		self->pictures[of]++;
		if (length > 4) {
			g_assert_cmpuint(length, >, 104);
			g_assert_cmphex(data[4], ==, 0xff);
			g_assert_cmphex(data[5], ==, 0xd8);
		}
	} else if (kind == CLAWT_CALL_MEDIA_SOUND &&
	           clawt_call_media_parse_sound(payload, &number, &rate, &pcm)) {
		self->sounds++;
		self->last = number;
		if (self->deaf)
			return;
		clawt_test_call_read(self->heard, pcm);
		clawt_call_line_send(line, clawt_call_media_played(number));
	}
}

G_GNUC_UNUSED static void
clawt_test_caller_closed(ClawtCallLine *line, const gchar *reason,
                         TestCaller *self)
{
	(void)line;
	self->closed = g_strdup(reason);
}

G_GNUC_UNUSED static TestCaller *
clawt_test_caller_new(GIOStream *stream)
{
	TestCaller *self = g_new0(TestCaller, 1);

	self->heard = g_string_new(NULL);
	self->line = clawt_call_line_new(stream);
	g_signal_connect(self->line, "frame",
	                 G_CALLBACK(clawt_test_caller_frame), self);
	g_signal_connect(self->line, "closed",
	                 G_CALLBACK(clawt_test_caller_closed), self);
	clawt_call_line_start(self->line, NULL);
	return self;
}

G_GNUC_UNUSED static void
clawt_test_caller_free(TestCaller *self)
{
	g_signal_handlers_disconnect_by_data(self->line, self);
	clawt_call_line_close(self->line, "done");
	g_clear_object(&self->line);
	g_string_free(self->heard, TRUE);
	g_free(self->closed);
	g_free(self);
}

/* Says @text, holds it, and pauses. */
G_GNUC_UNUSED static void
clawt_test_caller_say(TestCaller *self, const gchar *text)
{
	g_autoptr(GBytes) pcm = clawt_test_call_sound(text, TEST_CALL_WORDS_MS,
	                                              50);
	gsize length = g_bytes_get_size(pcm);
	gsize at;

	for (at = 0; at < length; at += TEST_CALL_FRAME * 10) {
		g_autoptr(GBytes) part = g_bytes_new_from_bytes(pcm, at,
			MIN(TEST_CALL_FRAME * 10, length - at));

		clawt_call_line_send(self->line, clawt_call_media_sound(
			++self->sent, CLAWT_CALL_MEDIA_CALLER_RATE, part));
	}
}

/* ── Both ends ───────────────────────────────────────────────────── */

G_GNUC_UNUSED static void
clawt_test_call_pair(GIOStream **one, GIOStream **two)
{
	gint fds[2];
	guint i;

	g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds),
	                ==, 0);
	for (i = 0; i < 2; i++) {
		g_autoptr(GError) error = NULL;
		g_autoptr(GSocket) socket = g_socket_new_from_fd(fds[i], &error);

		g_assert_no_error(error);
		*(i == 0 ? one : two) = G_IO_STREAM(
			g_socket_connection_factory_create_connection(socket));
	}
}

G_GNUC_UNUSED static gboolean
clawt_test_call_late(gpointer flag)
{
	*(gboolean *)flag = TRUE;
	return G_SOURCE_REMOVE;
}

/* Runs the loop until @condition, or says which one never came. */
#define clawt_test_call_wait(condition) G_STMT_START { \
	gboolean late = FALSE; \
	guint timer = g_timeout_add_seconds(20, clawt_test_call_late, &late); \
	while (!(condition) && !late) \
		g_main_context_iteration(NULL, TRUE); \
	if (late) \
		g_error("%s:%d: never happened: %s", __FILE__, __LINE__, \
		        #condition); \
	g_source_remove(timer); \
} G_STMT_END

/* Runs the loop for what has already been sent to arrive. */
G_GNUC_UNUSED static void
clawt_test_call_settle(guint milliseconds)
{
	gboolean over = FALSE;

	g_timeout_add(milliseconds, clawt_test_call_late, &over);
	while (!over)
		g_main_context_iteration(NULL, TRUE);
}
