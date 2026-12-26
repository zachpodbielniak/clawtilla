/*
 * clawt-call-phone.c - The caller's end of a call
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <ai-glib.h>

#include "call/clawt-call-line.h"
#include "call/clawt-call-media.h"

struct _ClawtCallPhone {
	GObject parent_instance;

	ClawtClient      *client;
	AiAudioTransport *devices;
	ClawtCallLine    *line;
	GCancellable     *cancel;
	GMainContext     *context;
	guint32           sent;
	gboolean          picked_up;
	gboolean          open;       /* the devices */
	gboolean          muted;
	gboolean          over;
	GQueue            playing;    /* Playing, not owned; the head is heard */
	gint64            began;      /* when the head began to be */
};

enum { SIGNAL_CONNECTED, SIGNAL_ENDED, N_SIGNALS };
static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(ClawtCallPhone, clawt_call_phone, G_TYPE_OBJECT)

/* A sound that is being played, and what to say when it has been. */
typedef struct {
	ClawtCallPhone *phone;    /* owned */
	guint32         number;
	GBytes         *pcm;
	guint32         rate;
} Playing;

/* The part of a sound one look at the mouth is about. */
#define MOUTH_MS (20)

static void
on_played(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Playing *playing = user_data;
	ClawtCallPhone *self = playing->phone;

	/* The next one is heard from now. */
	g_queue_remove(&self->playing, playing);
	self->began = g_get_monotonic_time();
	/* One that was cut off was not heard, and is not said to have been. */
	if (ai_audio_transport_write_pcm_finish(AI_AUDIO_TRANSPORT(source),
	                                        result, NULL) && !self->over)
		clawt_call_line_send(self->line,
		                     clawt_call_media_played(playing->number));
	g_object_unref(playing->phone);
	g_bytes_unref(playing->pcm);
	g_free(playing);
}

gdouble
clawt_call_phone_get_mouth(ClawtCallPhone *self)
{
	const Playing *playing;
	const gint16 *samples;
	gsize size;
	gsize count;
	gsize window;
	gsize at;

	g_return_val_if_fail(CLAWT_IS_CALL_PHONE(self), 0.0);

	playing = g_queue_peek_head(&self->playing);
	if (playing == NULL || self->over)
		return 0.0;
	samples = g_bytes_get_data(playing->pcm, &size);
	count = size / sizeof(gint16);
	window = MAX(playing->rate * MOUTH_MS / 1000, 1);
	at = (gsize)(MAX(g_get_monotonic_time() - self->began, 0) *
	             playing->rate / G_USEC_PER_SEC);
	/* Late to end: the speaker has said all of it. */
	if (at >= count)
		return 0.0;
	return clawt_face_mouth_open(samples + at, MIN(window, count - at));
}

gboolean
clawt_call_phone_send_picture(ClawtCallPhone *self, ClawtCallPicture source,
                              GBytes *jpeg)
{
	g_autoptr(GBytes) frame = NULL;

	g_return_val_if_fail(CLAWT_IS_CALL_PHONE(self), FALSE);

	if (self->over || self->line == NULL)
		return FALSE;
	frame = clawt_call_media_picture(source, jpeg);
	/* One over the limit would end the call. */
	if (g_bytes_get_size(frame) >
	    CLAWT_CALL_MEDIA_HEADER_BYTES + CLAWT_CALL_MEDIA_MAX_PICTURE)
		return FALSE;
	clawt_call_line_send(self->line, g_steal_pointer(&frame));
	return TRUE;
}

static void
on_frame(ClawtCallLine *line, guint kind, GBytes *payload, gpointer user_data)
{
	ClawtCallPhone *self = user_data;
	g_autoptr(GBytes) pcm = NULL;
	guint32 number;
	guint32 rate;

	(void)line;

	if (self->over)
		return;
	if (kind == CLAWT_CALL_MEDIA_FLUSH) {
		ai_audio_transport_flush(self->devices);
	} else if (kind == CLAWT_CALL_MEDIA_SOUND &&
	           clawt_call_media_parse_sound(payload, &number, &rate, &pcm)) {
		Playing *playing = g_new0(Playing, 1);

		playing->phone = g_object_ref(self);
		playing->number = number;
		playing->pcm = g_bytes_ref(pcm);
		playing->rate = rate;
		if (g_queue_is_empty(&self->playing))
			self->began = g_get_monotonic_time();
		g_queue_push_tail(&self->playing, playing);
		g_main_context_push_thread_default(self->context);
		ai_audio_transport_write_pcm_async(self->devices, pcm, rate,
			self->cancel, on_played, playing);
		g_main_context_pop_thread_default(self->context);
	}
}

static void
on_closed(ClawtCallLine *line, const gchar *reason, gpointer user_data)
{
	(void)line;
	clawt_call_phone_hang_up(user_data, reason);
}

/* What the microphone hears. */
static void
on_audio(AiAudioTransport *devices, const gchar *speaker, GBytes *pcm,
         gpointer user_data)
{
	ClawtCallPhone *self = user_data;

	(void)devices;
	(void)speaker;

	if (self->over || self->muted || self->line == NULL)
		return;
	clawt_call_line_send(self->line, clawt_call_media_sound(++self->sent,
		CLAWT_CALL_MEDIA_CALLER_RATE, pcm));
}

static void
on_device_error(AiAudioTransport *devices, const GError *error,
                gpointer user_data)
{
	g_autofree gchar *reason = g_strdup_printf("the microphone or the "
		"speaker stopped: %s", error->message);

	(void)devices;
	clawt_call_phone_hang_up(user_data, reason);
}

static void
on_devices_open(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(ClawtCallPhone) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!ai_audio_transport_join_finish(AI_AUDIO_TRANSPORT(source), result,
	                                    &error)) {
		g_autofree gchar *reason = g_strdup_printf("the microphone or the "
			"speaker did not open: %s", error->message);

		clawt_call_phone_hang_up(self, reason);
		return;
	}
	if (self->over) {
		ai_audio_transport_leave_async(self->devices, NULL, NULL, NULL);
		return;
	}
	self->open = TRUE;
	g_signal_emit(self, signals[SIGNAL_CONNECTED], 0);
}

static void
on_media(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(ClawtCallPhone) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) first = NULL;
	g_autoptr(GIOStream) stream = clawt_client_open_media_finish(
		CLAWT_CLIENT(source), result, &first, &error);

	if (stream == NULL) {
		clawt_call_phone_hang_up(self, error->message);
		return;
	}
	if (self->over) {
		g_io_stream_close(stream, NULL, NULL);
		return;
	}
	g_main_context_push_thread_default(self->context);
	self->line = clawt_call_line_new(stream);
	g_signal_connect_object(self->line, "frame", G_CALLBACK(on_frame), self,
	                        0);
	g_signal_connect_object(self->line, "closed", G_CALLBACK(on_closed), self,
	                        0);
	/* The microphone last: nothing is listened to before it can be sent. */
	ai_audio_transport_join_async(self->devices, NULL, NULL, self->cancel,
	                              on_devices_open, g_object_ref(self));
	clawt_call_line_start(self->line, first);
	g_main_context_pop_thread_default(self->context);
}

void
clawt_call_phone_pick_up(ClawtCallPhone *self, const gchar *call,
                         const gchar *token)
{
	g_return_if_fail(CLAWT_IS_CALL_PHONE(self));
	g_return_if_fail(!self->picked_up);
	g_return_if_fail(call != NULL && token != NULL);

	self->picked_up = TRUE;
	if (self->over)
		return;
	g_main_context_push_thread_default(self->context);
	clawt_client_open_media_async(self->client, call, token, self->cancel,
	                              on_media, g_object_ref(self));
	g_main_context_pop_thread_default(self->context);
}

void
clawt_call_phone_hang_up(ClawtCallPhone *self, const gchar *reason)
{
	g_autoptr(ClawtCallPhone) alive = NULL;
	g_autofree gchar *why = NULL;

	g_return_if_fail(CLAWT_IS_CALL_PHONE(self));

	if (self->over)
		return;
	alive = g_object_ref(self);
	why = g_strdup(reason != NULL ? reason : "you hung up");
	self->over = TRUE;
	g_cancellable_cancel(self->cancel);
	if (self->line != NULL)
		clawt_call_line_close(self->line, why);
	/* A microphone that is still opening is closed when it has. */
	if (self->open) {
		self->open = FALSE;
		g_main_context_push_thread_default(self->context);
		ai_audio_transport_leave_async(self->devices, NULL, NULL, NULL);
		g_main_context_pop_thread_default(self->context);
	}
	g_signal_emit(self, signals[SIGNAL_ENDED], 0, why);
}

void
clawt_call_phone_set_muted(ClawtCallPhone *self, gboolean muted)
{
	g_return_if_fail(CLAWT_IS_CALL_PHONE(self));

	self->muted = !!muted;
}

gboolean
clawt_call_phone_get_muted(ClawtCallPhone *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL_PHONE(self), FALSE);

	return self->muted;
}

static void
clawt_call_phone_dispose(GObject *object)
{
	ClawtCallPhone *self = CLAWT_CALL_PHONE(object);

	/* Nobody is told: whoever let go of it knows. */
	if (!self->over) {
		self->over = TRUE;
		g_cancellable_cancel(self->cancel);
		if (self->line != NULL)
			clawt_call_line_close(self->line, "the caller's client let go");
		if (self->open)
			ai_audio_transport_leave_async(self->devices, NULL, NULL, NULL);
	}
	g_clear_object(&self->line);
	g_clear_object(&self->devices);
	g_clear_object(&self->client);
	G_OBJECT_CLASS(clawt_call_phone_parent_class)->dispose(object);
}

static void
clawt_call_phone_finalize(GObject *object)
{
	ClawtCallPhone *self = CLAWT_CALL_PHONE(object);

	g_object_unref(self->cancel);
	g_main_context_unref(self->context);
	G_OBJECT_CLASS(clawt_call_phone_parent_class)->finalize(object);
}

static void
clawt_call_phone_class_init(ClawtCallPhoneClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = clawt_call_phone_dispose;
	object_class->finalize = clawt_call_phone_finalize;

	/**
	 * ClawtCallPhone::connected:
	 * @self: the phone
	 *
	 * The connection and the devices are both open.
	 *
	 * Since: 0.107.0
	 */
	signals[SIGNAL_CONNECTED] = g_signal_new("connected",
		G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 0);

	/**
	 * ClawtCallPhone::ended:
	 * @self: the phone
	 * @reason: why, in words
	 *
	 * It is over, whoever ended it.  Once.
	 *
	 * Since: 0.107.0
	 */
	signals[SIGNAL_ENDED] = g_signal_new("ended", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		G_TYPE_STRING);
}

static void
clawt_call_phone_init(ClawtCallPhone *self)
{
	self->cancel = g_cancellable_new();
	g_queue_init(&self->playing);
	self->context = g_main_context_ref_thread_default();
}

ClawtCallPhone *
clawt_call_phone_new(ClawtClient *client, GObject *devices)
{
	ClawtCallPhone *self;

	g_return_val_if_fail(CLAWT_IS_CLIENT(client), NULL);
	g_return_val_if_fail(AI_IS_AUDIO_TRANSPORT(devices), NULL);

	self = g_object_new(CLAWT_TYPE_CALL_PHONE, NULL);
	self->client = g_object_ref(client);
	self->devices = AI_AUDIO_TRANSPORT(g_object_ref(devices));
	g_signal_connect_object(devices, "audio", G_CALLBACK(on_audio), self, 0);
	g_signal_connect_object(devices, "error", G_CALLBACK(on_device_error),
	                        self, 0);
	return self;
}
