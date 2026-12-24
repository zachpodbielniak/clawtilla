/*
 * clawt-descriptors.c - File descriptors: how many, and when they run out
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * See clawt-descriptors.h (VENTURE #1023).
 */

#include "clawtilla.h"
#include "clawt-descriptors.h"

#include <errno.h>
#include <sys/resource.h>

/* The soft limit this process was started with; read in a forked child. */
static struct rlimit started_with;
static gboolean      raised = FALSE;

guint
clawt_descriptors_raise(void)
{
	struct rlimit limit;

	if (getrlimit(RLIMIT_NOFILE, &limit) != 0) {
		g_warning("the limit on open files cannot be read: %s",
		          g_strerror(errno));
		return 0;
	}

	if (!raised)
		started_with = limit;

	if (limit.rlim_cur < limit.rlim_max &&
	    limit.rlim_cur < CLAWT_DESCRIPTORS_WANTED) {
		struct rlimit more = limit;

		more.rlim_cur = MIN(limit.rlim_max,
		                    (rlim_t)CLAWT_DESCRIPTORS_WANTED);

		if (setrlimit(RLIMIT_NOFILE, &more) == 0) {
			raised = TRUE;
			limit = more;
		} else {
			g_warning("the limit on open files stays at %u: %s",
			          (guint)limit.rlim_cur, g_strerror(errno));
		}
	}

	return (guint)MIN(limit.rlim_cur, (rlim_t)G_MAXUINT);
}

void
clawt_descriptors_restore(void)
{
	if (raised)
		(void)setrlimit(RLIMIT_NOFILE, &started_with);
}

gboolean
clawt_descriptors_scarce(gint fd)
{
	struct rlimit limit;

	if (getrlimit(RLIMIT_NOFILE, &limit) != 0 ||
	    limit.rlim_cur == RLIM_INFINITY)
		return FALSE;

	/* A limit too small to keep some back is not kept back from. */
	if (limit.rlim_cur < 4 * CLAWT_DESCRIPTORS_RESERVE)
		return FALSE;

	return (rlim_t)fd >= limit.rlim_cur - CLAWT_DESCRIPTORS_RESERVE;
}

/* ── Accepting ───────────────────────────────────────────────────── */

/* How long before another try when there was no descriptor to accept with. */
#define ACCEPT_RETRY_MS 1000

typedef struct {
	GSocketService *service;   /* borrowed: this is its data */
	GCancellable   *cancel;
	GMainContext   *context;
	GSource        *retry;
	gboolean        reserve;
	gboolean        warned;    /* once per shortage */
} Accepting;

static GQuark
accepting_quark(void)
{
	return g_quark_from_static_string("clawt-accepting");
}

static void accept_next(Accepting *self);

static void
accepting_free(gpointer data)
{
	Accepting *self = data;

	if (self->retry != NULL) {
		g_source_destroy(self->retry);
		g_source_unref(self->retry);
	}
	g_cancellable_cancel(self->cancel);
	g_object_unref(self->cancel);
	g_main_context_unref(self->context);
	g_free(self);
}

static gboolean
on_accept_retry(gpointer user_data)
{
	Accepting *self = user_data;

	g_clear_pointer(&self->retry, g_source_unref);
	accept_next(self);

	return G_SOURCE_REMOVE;
}

static gboolean
is_shortage(const GError *error)
{
	return g_error_matches(error, G_IO_ERROR,
	                       G_IO_ERROR_TOO_MANY_OPEN_FILES) ||
	       g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE) ||
	       /* ENFILE, ENOBUFS and ENOMEM have no code of their own */
	       g_error_matches(error, G_IO_ERROR, G_IO_ERROR_FAILED);
}

static void
on_accepted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GSocketService *service = G_SOCKET_SERVICE(source);
	GCancellable *cancel = user_data;
	Accepting *self;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(GObject) from = NULL;
	g_autoptr(GError) error = NULL;
	gboolean stopped = g_cancellable_is_cancelled(cancel);
	gboolean handled = FALSE;

	connection = g_socket_listener_accept_finish(G_SOCKET_LISTENER(service),
	                                             result, &from, &error);
	g_object_unref(cancel);

	/* Stopped, and its data with it; or stopped and started again. */
	if (stopped)
		return;
	self = g_object_get_qdata(source, accepting_quark());

	if (connection == NULL) {
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CLOSED) ||
		    g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			return;

		if (!is_shortage(error)) {
			/* That connection's own failure: gone before it was taken. */
			g_debug("a connection was not accepted: %s", error->message);
			accept_next(self);
			return;
		}

		if (!self->warned) {
			g_warning("a connection cannot be accepted: %s; trying again "
			          "every second", error->message);
			self->warned = TRUE;
		}

		self->retry = g_timeout_source_new(ACCEPT_RETRY_MS);
		g_source_set_callback(self->retry, on_accept_retry, self, NULL);
		g_source_attach(self->retry, self->context);
		return;
	}

	/* Listening again first, since a handler may iterate the loop. */
	accept_next(self);

	if (self->reserve && clawt_descriptors_scarce(g_socket_get_fd(
			g_socket_connection_get_socket(connection)))) {
		if (!self->warned)
			g_warning("nearly out of file descriptors; new connections "
			          "are turned away, all but the operator's own");
		self->warned = TRUE;
		(void)g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
		return;
	}

	self->warned = FALSE;
	g_signal_emit_by_name(service, "incoming", connection, from, &handled);
}

static void
accept_next(Accepting *self)
{
	/* The context by name: this also runs from a source's callback. */
	g_main_context_push_thread_default(self->context);
	g_socket_listener_accept_async(G_SOCKET_LISTENER(self->service),
	                               self->cancel, on_accepted,
	                               g_object_ref(self->cancel));
	g_main_context_pop_thread_default(self->context);
}

GSocketService *
clawt_accept_service_new(void)
{
	GSocketService *service = g_socket_service_new();

	g_socket_service_stop(service);

	return service;
}

void
clawt_accept_start(
	GSocketService *service,
	gboolean        reserve
){
	Accepting *self;

	g_return_if_fail(G_IS_SOCKET_SERVICE(service));
	g_return_if_fail(!g_socket_service_is_active(service));

	self = g_new0(Accepting, 1);
	self->service = service;
	self->cancel = g_cancellable_new();
	self->context = g_main_context_ref_thread_default();
	self->reserve = reserve;
	g_object_set_qdata_full(G_OBJECT(service), accepting_quark(), self,
	                        accepting_free);
	accept_next(self);
}

void
clawt_accept_stop(
	GSocketService *service
){
	g_return_if_fail(G_IS_SOCKET_SERVICE(service));

	g_object_set_qdata(G_OBJECT(service), accepting_quark(), NULL);
}
