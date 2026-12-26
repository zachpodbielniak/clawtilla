/*
 * clawt-call-line.c - One end of a call's media connection
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include "call/clawt-call-line.h"

#define READ_BYTES (32 * 1024)

/* How long a goodbye may take to be written. */
#define GOODBYE_MS (1000)

struct _ClawtCallLine {
	GObject parent_instance;

	GIOStream            *stream;
	GMainContext         *context;
	GCancellable         *cancel;
	ClawtCallMediaReader *reader;
	GQueue                out;      /* GBytes, the head being written */
	gsize                 queued;
	gsize                 written;  /* of the head */
	gboolean              started;
	gboolean              writing;
	gboolean              leaving;  /* the goodbye is the last frame */
	gboolean              closed;
	gboolean              goodbye_heard;
	gchar                *reason;
	GSource              *goodbye;
	guint8                chunk[READ_BYTES];
};

enum { SIGNAL_FRAME, SIGNAL_CLOSED, N_SIGNALS };
static guint signals[N_SIGNALS];

G_DEFINE_TYPE(ClawtCallLine, clawt_call_line, G_TYPE_OBJECT)

static void read_more(ClawtCallLine *self);
static void write_more(ClawtCallLine *self);

static void
drop_source(GSource **source)
{
	if (*source == NULL)
		return;
	g_source_destroy(*source);
	g_clear_pointer(source, g_source_unref);
}

/* The end, whoever brought it about: told once, and nothing after it. */
static void
finish(ClawtCallLine *self, const gchar *reason)
{
	if (self->closed)
		return;

	self->closed = TRUE;
	if (self->reason == NULL)
		self->reason = g_strdup(reason);
	drop_source(&self->goodbye);
	g_cancellable_cancel(self->cancel);

	/*
	 * The socket before the stream: closing a TLS stream writes, and an
	 * end that has stopped reading would hold the loop (as in
	 * clawt-ipc-server.c).
	 */
	if (G_IS_SOCKET_CONNECTION(self->stream))
		g_socket_close(g_socket_connection_get_socket(
			G_SOCKET_CONNECTION(self->stream)), NULL);
	else if (G_IS_TLS_CONNECTION(self->stream)) {
		g_autoptr(GIOStream) base = NULL;

		g_object_get(self->stream, "base-io-stream", &base, NULL);
		if (G_IS_SOCKET_CONNECTION(base))
			g_socket_close(g_socket_connection_get_socket(
				G_SOCKET_CONNECTION(base)), NULL);
	}
	g_io_stream_close_async(self->stream, G_PRIORITY_DEFAULT, NULL, NULL,
	                        NULL);

	g_queue_clear_full(&self->out, (GDestroyNotify)g_bytes_unref);
	self->queued = 0;

	g_object_ref(self);
	g_signal_emit(self, signals[SIGNAL_CLOSED], 0, self->reason);
	g_object_unref(self);
}

/* Every whole frame in what has arrived. */
static void
take_frames(ClawtCallLine *self)
{
	while (!self->closed) {
		g_autoptr(GBytes) payload = NULL;
		g_autoptr(GError) error = NULL;
		ClawtCallMediaKind kind;

		if (!clawt_call_media_reader_next(self->reader, &kind, &payload,
		                                  &error)) {
			if (error != NULL)
				finish(self, error->message);
			return;
		}

		if (kind == CLAWT_CALL_MEDIA_BYE) {
			g_autoptr(JsonObject) said =
				clawt_call_media_parse_json(payload);

			self->goodbye_heard = TRUE;
			finish(self, said != NULL
				? json_object_get_string_member_with_default(said,
					"reason", "hung up")
				: "hung up");
			return;
		}

		g_signal_emit(self, signals[SIGNAL_FRAME], 0, (guint)kind, payload);
	}
}

static void
on_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(ClawtCallLine) self = user_data;
	g_autoptr(GError) error = NULL;
	gssize got = g_input_stream_read_finish(G_INPUT_STREAM(source), result,
	                                        &error);

	if (self->closed)
		return;
	if (got <= 0) {
		finish(self, got == 0 ? "the connection was closed"
		                      : error->message);
		return;
	}

	clawt_call_media_reader_push(self->reader, self->chunk, (gsize)got);
	take_frames(self);
	read_more(self);
}

static void
read_more(ClawtCallLine *self)
{
	if (self->closed)
		return;

	g_main_context_push_thread_default(self->context);
	g_input_stream_read_async(g_io_stream_get_input_stream(self->stream),
	                          self->chunk, sizeof self->chunk,
	                          G_PRIORITY_DEFAULT, self->cancel, on_read,
	                          g_object_ref(self));
	g_main_context_pop_thread_default(self->context);
}

static void
on_written(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(ClawtCallLine) self = user_data;
	g_autoptr(GError) error = NULL;
	gssize wrote = g_output_stream_write_finish(G_OUTPUT_STREAM(source),
	                                            result, &error);
	GBytes *head;

	self->writing = FALSE;
	if (self->closed)
		return;
	if (wrote < 0) {
		finish(self, error->message);
		return;
	}

	head = g_queue_peek_head(&self->out);
	self->written += (gsize)wrote;
	self->queued -= (gsize)wrote;
	if (self->written == g_bytes_get_size(head)) {
		g_bytes_unref(g_queue_pop_head(&self->out));
		self->written = 0;
	}
	write_more(self);
}

static void
write_more(ClawtCallLine *self)
{
	GBytes *head = g_queue_peek_head(&self->out);
	const guint8 *data;
	gsize length = 0;

	if (self->closed || self->writing || !self->started)
		return;
	if (head == NULL) {
		if (self->leaving)
			finish(self, NULL);
		return;
	}

	data = g_bytes_get_data(head, &length);
	self->writing = TRUE;
	g_main_context_push_thread_default(self->context);
	g_output_stream_write_async(g_io_stream_get_output_stream(self->stream),
	                            data + self->written, length - self->written,
	                            G_PRIORITY_DEFAULT, self->cancel, on_written,
	                            g_object_ref(self));
	g_main_context_pop_thread_default(self->context);
}

static gboolean
on_begin(gpointer user_data)
{
	ClawtCallLine *self = user_data;

	take_frames(self);
	read_more(self);
	return G_SOURCE_REMOVE;
}

void
clawt_call_line_start(ClawtCallLine *self, GBytes *first)
{
	g_autoptr(GSource) source = NULL;

	g_return_if_fail(CLAWT_IS_CALL_LINE(self));
	g_return_if_fail(!self->started);

	self->started = TRUE;
	self->context = g_main_context_ref_thread_default();
	if (first != NULL) {
		gsize length = 0;
		gconstpointer data = g_bytes_get_data(first, &length);

		clawt_call_media_reader_push(self->reader, data, length);
	}

	source = g_idle_source_new();
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, on_begin, g_object_ref(self),
	                      g_object_unref);
	g_source_attach(source, self->context);
	write_more(self);
}

gboolean
clawt_call_line_send(ClawtCallLine *self, GBytes *frame)
{
	g_return_val_if_fail(CLAWT_IS_CALL_LINE(self), FALSE);
	g_return_val_if_fail(frame != NULL, FALSE);

	if (self->closed || self->leaving) {
		g_bytes_unref(frame);
		return FALSE;
	}

	self->queued += g_bytes_get_size(frame);
	g_queue_push_tail(&self->out, frame);
	if (self->queued > CLAWT_CALL_LINE_MAX_QUEUED) {
		finish(self, "the other end has stopped listening");
		return FALSE;
	}
	write_more(self);
	return TRUE;
}

void
clawt_call_line_drop_sound(ClawtCallLine *self)
{
	GList *link;

	g_return_if_fail(CLAWT_IS_CALL_LINE(self));

	link = g_queue_peek_head_link(&self->out);
	/* Half a frame on the wire has to be followed by its other half. */
	if (link != NULL && (self->writing || self->written > 0))
		link = link->next;

	while (link != NULL) {
		GList *next = link->next;
		GBytes *frame = link->data;

		if (((const guint8 *)g_bytes_get_data(frame, NULL))[0] ==
		    CLAWT_CALL_MEDIA_SOUND) {
			self->queued -= g_bytes_get_size(frame);
			g_bytes_unref(frame);
			g_queue_delete_link(&self->out, link);
		}
		link = next;
	}
}

static gboolean
on_goodbye_timeout(gpointer user_data)
{
	finish(user_data, NULL);
	return G_SOURCE_REMOVE;
}

void
clawt_call_line_close(ClawtCallLine *self, const gchar *reason)
{
	g_autoptr(JsonObject) object = NULL;

	g_return_if_fail(CLAWT_IS_CALL_LINE(self));

	if (self->closed || self->leaving)
		return;

	self->reason = g_strdup(reason != NULL ? reason : "hung up");
	if (!self->started) {
		finish(self, NULL);
		return;
	}

	object = json_object_new();
	json_object_set_string_member(object, "reason", self->reason);

	clawt_call_line_drop_sound(self);
	clawt_call_line_send(self, clawt_call_media_json(CLAWT_CALL_MEDIA_BYE,
	                                                 object));
	if (self->closed)
		return;
	self->leaving = TRUE;
	self->goodbye = g_timeout_source_new(GOODBYE_MS);
	g_source_set_callback(self->goodbye, on_goodbye_timeout, self, NULL);
	g_source_attach(self->goodbye, self->context);
	write_more(self);
}

gsize
clawt_call_line_get_queued(ClawtCallLine *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL_LINE(self), 0);

	return self->queued;
}

gboolean
clawt_call_line_is_open(ClawtCallLine *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL_LINE(self), FALSE);

	return !self->closed && !self->leaving;
}

gboolean
clawt_call_line_said_goodbye(ClawtCallLine *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL_LINE(self), FALSE);

	return self->goodbye_heard;
}

ClawtCallLine *
clawt_call_line_new(GIOStream *stream)
{
	ClawtCallLine *self;

	g_return_val_if_fail(G_IS_IO_STREAM(stream), NULL);

	self = g_object_new(CLAWT_TYPE_CALL_LINE, NULL);
	self->stream = g_object_ref(stream);
	return self;
}

static void
clawt_call_line_dispose(GObject *object)
{
	ClawtCallLine *self = CLAWT_CALL_LINE(object);

	/* Let go without a word: nobody is left to hear ::closed. */
	if (!self->closed && self->stream != NULL) {
		self->closed = TRUE;
		drop_source(&self->goodbye);
		g_cancellable_cancel(self->cancel);
		g_io_stream_close_async(self->stream, G_PRIORITY_DEFAULT, NULL,
		                        NULL, NULL);
	}
	g_clear_object(&self->stream);

	G_OBJECT_CLASS(clawt_call_line_parent_class)->dispose(object);
}

static void
clawt_call_line_finalize(GObject *object)
{
	ClawtCallLine *self = CLAWT_CALL_LINE(object);

	g_queue_clear_full(&self->out, (GDestroyNotify)g_bytes_unref);
	g_clear_pointer(&self->reader, clawt_call_media_reader_free);
	g_clear_pointer(&self->context, g_main_context_unref);
	g_clear_object(&self->cancel);
	g_free(self->reason);

	G_OBJECT_CLASS(clawt_call_line_parent_class)->finalize(object);
}

static void
clawt_call_line_class_init(ClawtCallLineClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = clawt_call_line_dispose;
	object_class->finalize = clawt_call_line_finalize;

	/**
	 * ClawtCallLine::frame:
	 * @self: the line
	 * @kind: a #ClawtCallMediaKind
	 * @payload: (type GBytes): what it carries
	 *
	 * A frame arrived.  A goodbye is #ClawtCallLine::closed instead.
	 *
	 * Since: 0.107.0
	 */
	signals[SIGNAL_FRAME] = g_signal_new("frame",
		G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 2, G_TYPE_UINT, G_TYPE_BYTES);

	/**
	 * ClawtCallLine::closed:
	 * @self: the line
	 * @reason: why, in words
	 *
	 * The line has ended, whichever end it was.  Emitted once.
	 *
	 * Since: 0.107.0
	 */
	signals[SIGNAL_CLOSED] = g_signal_new("closed",
		G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
clawt_call_line_init(ClawtCallLine *self)
{
	self->cancel = g_cancellable_new();
	self->reader = clawt_call_media_reader_new();
	g_queue_init(&self->out);
}
