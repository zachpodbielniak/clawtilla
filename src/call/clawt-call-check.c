/*
 * clawt-call-check.c - Whether a call could be heard and spoken
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <ai-glib.h>
#include <string.h>

#include "call/clawt-call-check.h"
#include "call/clawt-call-media.h"
#include "call/clawt-call-speech.h"

#define CHECK_SPEAKER "check"

/* A tenth of a second at a time, as a call hands it over. */
#define CHECK_PIECE (CLAWT_CALL_MEDIA_CALLER_RATE / 10 * 2)

typedef struct {
	JsonObject   *hear;
	JsonObject   *speak;
	GObject      *recognizer;
	GObject      *synthesizer;
	guint         timeout_ms;
	GCancellable *cancel;      /* the voice, when it takes too long */
	GSource      *timer;
	GByteArray   *pcm;
	guint         rate;
	gint64        started;
	gint64        first_ms;    /* until there was sound; -1: none yet */
	gboolean      listening;
	JsonObject   *report;
} Check;

static void
clear_timer(Check *check)
{
	if (check->timer == NULL)
		return;
	g_source_destroy(check->timer);
	g_clear_pointer(&check->timer, g_source_unref);
}

static void
check_free(gpointer data)
{
	Check *check = data;

	clear_timer(check);
	json_object_unref(check->hear);
	json_object_unref(check->speak);
	g_clear_object(&check->recognizer);
	g_clear_object(&check->synthesizer);
	g_clear_object(&check->cancel);
	g_byte_array_unref(check->pcm);
	json_object_unref(check->report);
	g_free(check);
}

static gint64
elapsed_ms(Check *check)
{
	return (g_get_monotonic_time() - check->started) / 1000;
}

/* One half of the report. */
static void
report(Check *check, const gchar *half, gint64 ms, const gchar *text,
       const gchar *error)
{
	JsonObject *object = json_object_new();

	json_object_set_boolean_member(object, "ok", error == NULL);
	if (error == NULL)
		json_object_set_int_member(object, "ms", ms);
	else
		json_object_set_string_member(object, "error", error);
	if (text != NULL)
		json_object_set_string_member(object, "text", text);
	json_object_set_object_member(check->report, half, object);
}

/* Consumes the task, which the listening handlers hold. */
static void
finish(GTask *task)
{
	Check *check = g_task_get_task_data(task);

	clear_timer(check);
	if (check->recognizer != NULL)
		g_signal_handlers_disconnect_by_data(check->recognizer, task);
	if (check->synthesizer != NULL)
		g_signal_handlers_disconnect_by_data(check->synthesizer, task);
	check->listening = FALSE;
	g_task_return_pointer(task, json_object_ref(check->report),
	                      (GDestroyNotify)json_object_unref);
	g_object_unref(task);
}

static void
arm(GTask *task, GSourceFunc func)
{
	Check *check = g_task_get_task_data(task);

	clear_timer(check);
	check->started = g_get_monotonic_time();
	check->timer = g_timeout_source_new(check->timeout_ms);
	g_source_set_callback(check->timer, func, task, NULL);
	g_source_attach(check->timer, g_task_get_context(task));
}

/* ── The ear ─────────────────────────────────────────────────────── */

static gboolean
on_heard_nothing(gpointer user_data)
{
	GTask *task = user_data;
	Check *check = g_task_get_task_data(task);

	g_clear_pointer(&check->timer, g_source_unref);
	ai_speech_recognizer_cancel(AI_SPEECH_RECOGNIZER(check->recognizer),
	                            CHECK_SPEAKER);
	report(check, "hear", 0, NULL, "it did not answer in time");
	finish(task);
	return G_SOURCE_REMOVE;
}

static void
on_words(AiSpeechRecognizer *ear, const gchar *speaker, const gchar *text,
         gboolean final, gpointer user_data)
{
	GTask *task = user_data;
	Check *check = g_task_get_task_data(task);

	(void)ear;
	(void)speaker;

	if (!final || !check->listening)
		return;
	report(check, "hear", elapsed_ms(check), text,
	       text != NULL && *text != '\0' ? NULL
	       : "it answered, and heard no words in clear speech");
	finish(task);
}

static void
on_ear_error(AiSpeechRecognizer *ear, const gchar *speaker, GError *error,
             gpointer user_data)
{
	GTask *task = user_data;
	Check *check = g_task_get_task_data(task);

	(void)ear;
	(void)speaker;

	if (!check->listening)
		return;
	report(check, "hear", 0, NULL, error->message);
	finish(task);
}

/* What was said, at the rate a caller's sound has. */
static GByteArray *
at_caller_rate(Check *check)
{
	const gint16 *from = (const gint16 *)(gconstpointer)check->pcm->data;
	gsize samples = check->pcm->len / 2;
	gsize wanted = (gsize)((guint64)samples * CLAWT_CALL_MEDIA_CALLER_RATE /
	                       check->rate);
	GByteArray *out = g_byte_array_sized_new((guint)wanted * 2);
	gsize i;

	for (i = 0; i < wanted; i++) {
		gdouble at = (gdouble)i * check->rate / CLAWT_CALL_MEDIA_CALLER_RATE;
		gsize low = MIN((gsize)at, samples - 1);
		gsize high = MIN(low + 1, samples - 1);
		gdouble a = GINT16_FROM_LE(from[low]);
		gdouble b = GINT16_FROM_LE(from[high]);
		gint16 sample = GINT16_TO_LE((gint16)(a + (b - a) * (at - low)));

		g_byte_array_append(out, (const guint8 *)&sample, 2);
	}
	return out;
}

static void
listen(GTask *task)
{
	Check *check = g_task_get_task_data(task);
	AiSpeechRecognizer *ear;
	g_autoptr(GByteArray) sound = NULL;
	g_autoptr(GError) error = NULL;
	/* Silence after it, which is how some services know it is over. */
	static const guint8 quiet[CHECK_PIECE] = { 0 };
	gsize at;
	guint i;

	if (check->recognizer == NULL)
		check->recognizer = clawt_call_speech_new_recognizer(check->hear,
		                                                     &error);
	if (check->recognizer == NULL) {
		report(check, "hear", 0, NULL, error->message);
		finish(task);
		return;
	}
	if (check->pcm->len < 2) {
		report(check, "hear", 0, NULL,
		       "not tried: there was no voice to listen to");
		finish(task);
		return;
	}

	ear = AI_SPEECH_RECOGNIZER(check->recognizer);
	sound = at_caller_rate(check);
	for (i = 0; i < 5; i++)
		g_byte_array_append(sound, quiet, sizeof quiet);

	g_signal_connect(ear, "transcript", G_CALLBACK(on_words), task);
	g_signal_connect(ear, "error", G_CALLBACK(on_ear_error), task);
	arm(task, on_heard_nothing);
	check->listening = TRUE;

	/* A handler above may finish the check from inside any of these. */
	g_object_ref(task);
	if (!ai_speech_recognizer_begin(ear, CHECK_SPEAKER, &error))
		goto failed;
	for (at = 0; check->listening && at < sound->len; at += CHECK_PIECE) {
		g_autoptr(GBytes) piece = g_bytes_new(sound->data + at,
			MIN(CHECK_PIECE, sound->len - at));

		if (!ai_speech_recognizer_feed(ear, CHECK_SPEAKER, piece, &error))
			goto failed;
	}
	if (check->listening)
		ai_speech_recognizer_end(ear, CHECK_SPEAKER);
	g_object_unref(task);
	return;

failed:
	if (check->listening) {
		report(check, "hear", 0, NULL, error->message);
		finish(task);
	}
	g_object_unref(task);
}

/* ── The voice ───────────────────────────────────────────────────── */

static gboolean
on_said_nothing(gpointer user_data)
{
	GTask *task = user_data;
	Check *check = g_task_get_task_data(task);

	g_clear_pointer(&check->timer, g_source_unref);
	/* on_said() follows, with the cancellation as its error. */
	g_cancellable_cancel(check->cancel);
	return G_SOURCE_REMOVE;
}

static void
on_sound(AiSpeechSynthesizer *voice, GBytes *pcm, gint rate,
         gpointer user_data)
{
	Check *check = g_task_get_task_data(user_data);
	gsize length = 0;
	const guint8 *data = g_bytes_get_data(pcm, &length);

	(void)voice;

	if (length < 2 || rate <= 0)
		return;
	if (check->first_ms < 0)
		check->first_ms = elapsed_ms(check);
	check->rate = (guint)rate;
	g_byte_array_append(check->pcm, data, (guint)length);
}

static void
on_said(GObject *source, GAsyncResult *result, gpointer user_data)
{
	GTask *task = user_data;
	Check *check = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	gboolean spoke = ai_speech_synthesizer_synthesize_finish(
		AI_SPEECH_SYNTHESIZER(source), result, &error);

	clear_timer(check);
	if (!spoke)
		report(check, "speak", 0, NULL,
		       g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)
		       ? "it did not answer in time" : error->message);
	else if (check->first_ms < 0)
		report(check, "speak", 0, NULL, "it answered, with no sound");
	else
		report(check, "speak", check->first_ms, NULL, NULL);
	/* It works, and nobody can hold a conversation with it. */
	if (spoke && check->first_ms > CLAWT_CALL_SPEECH_SLOW_MS) {
		g_autofree gchar *advice = clawt_call_speech_dup_slow_advice(
			check->speak);

		json_object_set_string_member(json_object_get_object_member(
			check->report, "speak"), "advice", advice);
	}
	listen(task);
}

void
clawt_call_check_async(JsonObject *hear, JsonObject *speak,
                       GObject *recognizer, GObject *synthesizer,
                       guint timeout_ms, GAsyncReadyCallback callback,
                       gpointer user_data)
{
	g_autoptr(GError) error = NULL;
	Check *check;
	GTask *task;

	g_return_if_fail(hear != NULL && speak != NULL);

	check = g_new0(Check, 1);
	check->hear = json_object_ref(hear);
	check->speak = json_object_ref(speak);
	check->recognizer = recognizer != NULL ? g_object_ref(recognizer) : NULL;
	check->synthesizer = synthesizer != NULL ? g_object_ref(synthesizer)
	                                         : NULL;
	check->timeout_ms = timeout_ms;
	check->cancel = g_cancellable_new();
	check->pcm = g_byte_array_new();
	check->first_ms = -1;
	check->report = json_object_new();
	task = g_task_new(NULL, NULL, callback, user_data);
	g_task_set_source_tag(task, clawt_call_check_async);
	g_task_set_task_data(task, check, check_free);

	if (check->synthesizer == NULL)
		check->synthesizer = clawt_call_speech_new_synthesizer(speak, &error);
	if (check->synthesizer == NULL) {
		report(check, "speak", 0, NULL, error->message);
		listen(task);
		return;
	}
	g_signal_connect(check->synthesizer, "audio", G_CALLBACK(on_sound), task);
	arm(task, on_said_nothing);
	ai_speech_synthesizer_synthesize_async(
		AI_SPEECH_SYNTHESIZER(check->synthesizer), CLAWT_CALL_CHECK_PHRASE,
		check->cancel, on_said, task);
}

JsonObject *
clawt_call_check_finish(GAsyncResult *result)
{
	g_return_val_if_fail(G_IS_TASK(result), NULL);

	return g_task_propagate_pointer(G_TASK(result), NULL);
}
