/*
 * clawt-call-pipe.c - A call's media, past the daemon and not through it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <string.h>

#include "call/clawt-call-pipe.h"

#define PIPE_CHUNK (32 * 1024)

struct _ClawtCallPipe {
	GIOStream         *caller;
	GSocketConnection *caller_socket;
	GSocketConnection *helper;
	gchar             *first;
	GCancellable      *cancellable;
	GThread           *up;     /* caller to helper */
	GThread           *down;   /* helper to caller */
};

/* Until one end is done, or either is cancelled. */
static void
carry(GInputStream *from, GOutputStream *to, GCancellable *cancellable)
{
	g_autofree guint8 *chunk = g_malloc(PIPE_CHUNK);

	for (;;) {
		gssize got = g_input_stream_read(from, chunk, PIPE_CHUNK,
		                                 cancellable, NULL);

		if (got <= 0 ||
		    !g_output_stream_write_all(to, chunk, (gsize)got, NULL,
		                               cancellable, NULL))
			return;
	}
}

static gpointer
carry_up(gpointer data)
{
	ClawtCallPipe *self = data;

	carry(g_io_stream_get_input_stream(self->caller),
	      g_io_stream_get_output_stream(G_IO_STREAM(self->helper)),
	      self->cancellable);
	/* Nothing more from the caller; the helper may still say goodbye. */
	g_socket_shutdown(g_socket_connection_get_socket(self->helper), FALSE,
	                  TRUE, NULL);
	return NULL;
}

static gpointer
carry_down(gpointer data)
{
	ClawtCallPipe *self = data;
	GOutputStream *caller = g_io_stream_get_output_stream(self->caller);

	if (self->first == NULL ||
	    g_output_stream_write_all(caller, self->first, strlen(self->first),
	                              NULL, self->cancellable, NULL))
		carry(g_io_stream_get_input_stream(G_IO_STREAM(self->helper)),
		      caller, self->cancellable);

	/*
	 * The helper is done, or the caller takes nothing more; either ends
	 * the call.  The write half only: closing a socket with words of the
	 * caller's still unread would throw away the goodbye behind them.
	 */
	g_socket_shutdown(g_socket_connection_get_socket(self->caller_socket),
	                  FALSE, TRUE, NULL);
	g_socket_shutdown(g_socket_connection_get_socket(self->helper), TRUE,
	                  FALSE, NULL);
	return NULL;
}

ClawtCallPipe *
clawt_call_pipe_new(GIOStream *caller, GSocketConnection *caller_socket,
                    GSocketConnection *helper, const gchar *first)
{
	ClawtCallPipe *self;

	g_return_val_if_fail(G_IS_IO_STREAM(caller), NULL);
	g_return_val_if_fail(G_IS_SOCKET_CONNECTION(caller_socket), NULL);
	g_return_val_if_fail(G_IS_SOCKET_CONNECTION(helper), NULL);

	self = g_new0(ClawtCallPipe, 1);
	self->caller = g_object_ref(caller);
	self->caller_socket = g_object_ref(caller_socket);
	self->helper = g_object_ref(helper);
	self->first = g_strdup(first);
	self->cancellable = g_cancellable_new();
	self->up = g_thread_new("clawt-call-up", carry_up, self);
	self->down = g_thread_new("clawt-call-down", carry_down, self);
	return self;
}

void
clawt_call_pipe_free(ClawtCallPipe *self)
{
	if (self == NULL)
		return;

	/* Both threads wait on this beside their socket, so neither lingers. */
	g_cancellable_cancel(self->cancellable);
	g_thread_join(self->up);
	g_thread_join(self->down);

	/*
	 * The socket before the TLS layer over it, whose goodbye would be a
	 * blocking write on the daemon's loop (client_close(), #44).
	 */
	g_socket_close(g_socket_connection_get_socket(self->caller_socket), NULL);
	g_io_stream_close(self->caller, NULL, NULL);
	g_io_stream_close(G_IO_STREAM(self->helper), NULL, NULL);

	g_clear_object(&self->caller);
	g_clear_object(&self->caller_socket);
	g_clear_object(&self->helper);
	g_clear_object(&self->cancellable);
	g_free(self->first);
	g_free(self);
}
