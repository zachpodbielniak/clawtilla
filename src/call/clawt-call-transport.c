/*
 * clawt-call-transport.c - A call's line, as the voice engine sees it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <ai-glib.h>
#include <string.h>

#include "call/clawt-call-transport.h"

/*
 * One piece of sound, in milliseconds.  The other end says which pieces it
 * has played, so this is also how exactly that is known.
 */
#define PIECE_MS (100)

/* One write of the engine's: done when its last piece has been heard. */
typedef struct {
	GTask   *task;
	guint32  last;
} Write;

struct _ClawtCallTransport {
	GObject parent_instance;

	ClawtCallLine *line;
	GMainContext  *context;
	GQueue         writes;
	GSource       *stall;
	guint32        sent;     /* the last piece's number */
	guint          stall_ms;
	gboolean       joined;
	gboolean       gone;
};

enum { SIGNAL_PICTURE, N_SIGNALS };
static guint signals[N_SIGNALS];

static void transport_iface_init(AiAudioTransportInterface *iface);

G_DEFINE_TYPE_WITH_CODE(ClawtCallTransport, clawt_call_transport, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_AUDIO_TRANSPORT, transport_iface_init))

static void
write_free(Write *write)
{
	g_object_unref(write->task);
	g_free(write);
}

static void
disarm(ClawtCallTransport *self)
{
	if (self->stall == NULL)
		return;
	g_source_destroy(self->stall);
	g_clear_pointer(&self->stall, g_source_unref);
}

static gboolean
on_stall(gpointer user_data)
{
	ClawtCallTransport *self = user_data;

	g_clear_pointer(&self->stall, g_source_unref);
	clawt_call_line_close(self->line, "the caller's end stopped playing");
	return G_SOURCE_REMOVE;
}

/* While something is out there to be heard, and never otherwise. */
static void
rearm(ClawtCallTransport *self)
{
	disarm(self);
	if (g_queue_is_empty(&self->writes) || self->gone)
		return;
	self->stall = g_timeout_source_new(self->stall_ms);
	g_source_set_callback(self->stall, on_stall, self, NULL);
	g_source_attach(self->stall, self->context);
}

static void
fail_writes(ClawtCallTransport *self, gint code, const gchar *why)
{
	Write *write;

	disarm(self);
	while ((write = g_queue_pop_head(&self->writes)) != NULL) {
		g_task_return_new_error(write->task, G_IO_ERROR, code, "%s", why);
		write_free(write);
	}
}

/* Numbers wrap after thirteen years of talking, but not in a test. */
static gboolean
heard_through(guint32 number, guint32 last)
{
	return (gint32)(number - last) >= 0;
}

static void
on_played(ClawtCallTransport *self, guint32 number)
{
	Write *write;

	/* Nobody can have heard what was not sent. */
	if ((gint32)(number - self->sent) > 0)
		return;

	while ((write = g_queue_peek_head(&self->writes)) != NULL &&
	       heard_through(number, write->last)) {
		g_queue_pop_head(&self->writes);
		g_task_return_boolean(write->task, TRUE);
		write_free(write);
	}
	rearm(self);
}

static void
on_frame(ClawtCallLine *line, guint kind, GBytes *payload, gpointer user_data)
{
	ClawtCallTransport *self = user_data;
	g_autoptr(GBytes) held = NULL;
	guint32 number;
	guint32 rate;

	(void)line;

	if (kind == CLAWT_CALL_MEDIA_SOUND) {
		if (clawt_call_media_parse_sound(payload, &number, &rate, &held) &&
		    rate == CLAWT_CALL_MEDIA_CALLER_RATE)
			g_signal_emit_by_name(self, "audio",
			                      CLAWT_CALL_TRANSPORT_CALLER, held);
		else
			clawt_call_line_close(self->line,
			                      "sound has to be 16-bit mono at 16000 Hz");
	} else if (kind == CLAWT_CALL_MEDIA_PLAYED) {
		if (clawt_call_media_parse_played(payload, &number))
			on_played(self, number);
	} else if (kind == CLAWT_CALL_MEDIA_PICTURE) {
		ClawtCallPicture source;

		if (clawt_call_media_parse_picture(payload, &source, &held))
			g_signal_emit(self, signals[SIGNAL_PICTURE], 0, (guint)source,
			              held);
	}
}

static void
on_closed(ClawtCallLine *line, const gchar *reason, gpointer user_data)
{
	ClawtCallTransport *self = user_data;

	(void)line;

	self->gone = TRUE;
	fail_writes(self, G_IO_ERROR_CLOSED, reason);
	if (self->joined)
		g_signal_emit_by_name(self, "participant-left",
		                      CLAWT_CALL_TRANSPORT_CALLER);
}

/* ── AiAudioTransport ────────────────────────────────────────────── */

static void
transport_join_async(AiAudioTransport *transport, const gchar *room,
                     const gchar *token, GCancellable *cancellable,
                     GAsyncReadyCallback callback, gpointer user_data)
{
	ClawtCallTransport *self = CLAWT_CALL_TRANSPORT(transport);
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
	g_autofree gchar *ready = g_strdup_printf(
		"{\"format\":%d,\"caller_rate\":%d}", CLAWT_CALL_MEDIA_FORMAT,
		CLAWT_CALL_MEDIA_CALLER_RATE);

	(void)room;
	(void)token;

	if (self->joined || self->gone) {
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CLOSED,
		                        "this call has been joined already");
		return;
	}

	self->joined = TRUE;
	self->context = g_main_context_ref_thread_default();
	clawt_call_line_send(self->line, clawt_call_media_frame(
		CLAWT_CALL_MEDIA_READY, ready, strlen(ready)));
	clawt_call_line_start(self->line, NULL);
	g_signal_emit_by_name(self, "participant-joined",
	                      CLAWT_CALL_TRANSPORT_CALLER,
	                      CLAWT_CALL_TRANSPORT_CALLER_NAME);
	g_task_return_boolean(task, TRUE);
}

static gboolean
transport_join_finish(AiAudioTransport *transport, GAsyncResult *result,
                      GError **error)
{
	(void)transport;
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
transport_leave_async(AiAudioTransport *transport, GCancellable *cancellable,
                      GAsyncReadyCallback callback, gpointer user_data)
{
	ClawtCallTransport *self = CLAWT_CALL_TRANSPORT(transport);
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);

	clawt_call_line_close(self->line, "hung up");
	g_task_return_boolean(task, TRUE);
}

static void
transport_write_pcm_async(AiAudioTransport *transport, GBytes *pcm, guint rate,
                          GCancellable *cancellable,
                          GAsyncReadyCallback callback, gpointer user_data)
{
	ClawtCallTransport *self = CLAWT_CALL_TRANSPORT(transport);
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
	gsize length = g_bytes_get_size(pcm);
	gsize piece = (gsize)rate * PIECE_MS / 1000 * 2;
	gboolean idle = g_queue_is_empty(&self->writes);
	Write *write;
	gsize at;

	if (g_task_return_error_if_cancelled(task))
		return;
	if (rate < 8000 || rate > 48000 || length % 2 != 0) {
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		                        "sound has to be 16-bit mono between 8000 "
		                        "and 48000 Hz");
		return;
	}
	if (!self->joined || !clawt_call_line_is_open(self->line)) {
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CLOSED,
		                        "the call is over");
		return;
	}
	if (length == 0) {
		g_task_return_boolean(task, TRUE);
		return;
	}

	/*
	 * Listed before it is sent: a send that finds the line dead fails
	 * every write there is, this one with them.
	 */
	write = g_new0(Write, 1);
	write->task = g_object_ref(task);
	write->last = self->sent + (guint32)((length + piece - 1) / piece);
	g_queue_push_tail(&self->writes, write);

	for (at = 0; at < length && !self->gone; at += piece) {
		g_autoptr(GBytes) part = g_bytes_new_from_bytes(pcm, at,
			MIN(piece, length - at));

		clawt_call_line_send(self->line, clawt_call_media_sound(
			++self->sent, rate, part));
	}
	if (idle)
		rearm(self);
}

static void
transport_write_async(AiAudioTransport *transport, GBytes *pcm,
                      GCancellable *cancellable, GAsyncReadyCallback callback,
                      gpointer user_data)
{
	transport_write_pcm_async(transport, pcm, CLAWT_CALL_MEDIA_CALLER_RATE,
	                          cancellable, callback, user_data);
}

static void
transport_flush(AiAudioTransport *transport)
{
	ClawtCallTransport *self = CLAWT_CALL_TRANSPORT(transport);

	if (g_queue_is_empty(&self->writes))
		return;
	clawt_call_line_drop_sound(self->line);
	clawt_call_line_send(self->line, clawt_call_media_frame(
		CLAWT_CALL_MEDIA_FLUSH, NULL, 0));
	fail_writes(self, G_IO_ERROR_CANCELLED, "no longer wanted");
}

static void
transport_iface_init(AiAudioTransportInterface *iface)
{
	iface->join_async = transport_join_async;
	iface->join_finish = transport_join_finish;
	iface->leave_async = transport_leave_async;
	iface->leave_finish = transport_join_finish;
	iface->write_async = transport_write_async;
	iface->write_finish = transport_join_finish;
	iface->write_pcm_async = transport_write_pcm_async;
	iface->write_pcm_finish = transport_join_finish;
	iface->flush = transport_flush;
}

void
clawt_call_transport_set_stall_ms(ClawtCallTransport *self, guint milliseconds)
{
	g_return_if_fail(CLAWT_IS_CALL_TRANSPORT(self));

	self->stall_ms = milliseconds;
}

ClawtCallTransport *
clawt_call_transport_new(ClawtCallLine *line)
{
	ClawtCallTransport *self;

	g_return_val_if_fail(CLAWT_IS_CALL_LINE(line), NULL);

	self = g_object_new(CLAWT_TYPE_CALL_TRANSPORT, NULL);
	self->line = g_object_ref(line);
	g_signal_connect(line, "frame", G_CALLBACK(on_frame), self);
	g_signal_connect(line, "closed", G_CALLBACK(on_closed), self);
	return self;
}

static void
clawt_call_transport_dispose(GObject *object)
{
	ClawtCallTransport *self = CLAWT_CALL_TRANSPORT(object);

	if (self->line != NULL) {
		g_signal_handlers_disconnect_by_data(self->line, self);
		clawt_call_line_close(self->line, "hung up");
	}
	fail_writes(self, G_IO_ERROR_CLOSED, "the call is over");
	g_clear_object(&self->line);
	g_clear_pointer(&self->context, g_main_context_unref);

	G_OBJECT_CLASS(clawt_call_transport_parent_class)->dispose(object);
}

static void
clawt_call_transport_class_init(ClawtCallTransportClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = clawt_call_transport_dispose;

	/**
	 * ClawtCallTransport::picture:
	 * @self: the transport
	 * @source: a #ClawtCallPicture
	 * @jpeg: (nullable) (type GBytes): the picture, or %NULL when that
	 *   source has been turned off
	 *
	 * The caller's camera or screen.
	 *
	 * Since: 0.107.0
	 */
	signals[SIGNAL_PICTURE] = g_signal_new("picture",
		G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 2, G_TYPE_UINT, G_TYPE_BYTES);
}

static void
clawt_call_transport_init(ClawtCallTransport *self)
{
	g_queue_init(&self->writes);
	self->stall_ms = CLAWT_CALL_TRANSPORT_STALL_MS;
}
