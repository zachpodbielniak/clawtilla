/*
 * clawt-call-source.c - The caller's camera or screen, as pictures
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A camera is opened as GStreamer finds it.  A screen comes from the
 * desktop's ScreenCast portal, which shows its own picker: persist_mode is
 * 0 and no restore token is read or written, unlike Point and Chat's, so
 * that sharing a screen on a call is asked for on every call.
 *
 * Opening either waits on something slow (a person, a device), so it is
 * done on a worker and the pipeline is handed back.
 */

#include "clawtilla.h"

#include <gio/gunixfdlist.h>
#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <unistd.h>

#include "call/clawt-call-source.h"
#include "point/clawt-point-private.h"

#define PORTAL_BUS        "org.freedesktop.portal.Desktop"
#define PORTAL_PATH       "/org/freedesktop/portal/desktop"
#define PORTAL_SCREENCAST "org.freedesktop.portal.ScreenCast"
#define PORTAL_SESSION    "org.freedesktop.portal.Session"

/* The longest a session's end is waited for. */
#define CLOSE_MS 5000

/* The portal's bits: a monitor or a window, and the pointer drawn in. */
#define SOURCES_ANY       (1u | 2u)
#define CURSOR_EMBEDDED   (2u)

/* How long the person may look at the picker. */
#define PICK_MS           (120 * 1000)
#define PORTAL_MS         (10 * 1000)

/* How long a device may take to give its first state. */
#define OPEN_SECONDS      (15)

/*
 * One a second, no side over 1280 (a face) or 1920 (a page: smaller, and
 * its text cannot be read).  Newest wins: a slow taker gets what is there
 * now.
 */
#define PICTURES \
	" ! queue leaky=downstream max-size-buffers=1 ! videorate drop-only=true" \
	" ! video/x-raw,framerate=[0/1,1/1] ! videoconvert ! videoscale" \
	" ! video/x-raw,width=[1,%d],height=[1,%d],pixel-aspect-ratio=1/1" \
	" ! videoconvert ! jpegenc quality=80" \
	" ! appsink name=pictures sync=false max-buffers=1 drop=true"

struct _ClawtCallSource {
	GObject parent_instance;

	ClawtCallPicture  from;
	gchar            *input;
	GMainContext     *context;
	GCancellable     *cancel;       /* what stopping cancels */
	GstElement       *pipeline;
	GSource          *watch;        /* the pipeline's bus */
	GDBusConnection  *bus;          /* a screen's; the session lives on it */
	gchar            *session;
	guint             closed;       /* the subscription to its end */
	gboolean          started;
	gboolean          stopped;
};

enum { SIGNAL_PICTURE, SIGNAL_STOPPED, N_SIGNALS };
static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(ClawtCallSource, clawt_call_source, G_TYPE_OBJECT)

/* What the worker opened, until the source takes it. */
typedef struct {
	gchar           *input;
	gchar           *parent;
	gint             side;
	gboolean         pick;
	GstElement      *pipeline;
	GDBusConnection *bus;
	gchar           *session;
} Opening;

typedef struct {
	GDBusConnection *bus;
	gchar           *session;
} Closing;

static gpointer
session_close_run(gpointer data)
{
	Closing *closing = data;
	g_autoptr(GVariant) answer = NULL;

	answer = g_dbus_connection_call_sync(closing->bus, PORTAL_BUS,
		closing->session, PORTAL_SESSION, "Close", NULL, NULL,
		G_DBUS_CALL_FLAGS_NONE, CLOSE_MS, NULL, NULL);
	g_object_unref(closing->bus);
	g_free(closing->session);
	g_free(closing);
	return NULL;
}

/*
 * The desktop's sharing sign goes out.  Nobody waits here, and the
 * connection is kept until it is answered: one dropped with the answer
 * unread is an error to the bus, which then throws away what was sent.
 */
static void
session_close(GDBusConnection *bus, const gchar *session)
{
	Closing *closing = g_new0(Closing, 1);
	GThread *thread;

	closing->bus = g_object_ref(bus);
	closing->session = g_strdup(session);
	thread = g_thread_try_new("call-source-end", session_close_run, closing,
	                          NULL);
	if (thread != NULL)
		g_thread_unref(thread);
	else
		session_close_run(closing);
}

static void
pipeline_close(gpointer data, gpointer unused)
{
	(void)unused;
	gst_element_set_state(data, GST_STATE_NULL);
	gst_object_unref(data);
}

/* A device can take its time to close, and nobody waits for it here. */
static void
pipeline_drop(GstElement *pipeline)
{
	g_autoptr(GError) error = NULL;
	GThread *thread = g_thread_try_new("call-source-close",
		(GThreadFunc)(void (*)(void))pipeline_close, pipeline, &error);

	if (thread != NULL)
		g_thread_unref(thread);
	else
		pipeline_close(pipeline, NULL);
}

static void
opening_free(gpointer data)
{
	Opening *opening = data;

	if (opening->pipeline != NULL)
		pipeline_drop(opening->pipeline);
	if (opening->session != NULL)
		session_close(opening->bus, opening->session);
	g_clear_object(&opening->bus);
	g_free(opening->session);
	g_free(opening->input);
	g_free(opening->parent);
	g_free(opening);
}

/* ── The desktop's picker ────────────────────────────────────────── */

static GVariant *
portal_ask(Opening *opening, const gchar *method, GVariantBuilder *options,
           guint wait, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *token = clawt_point_portal_token();
	GVariant *arguments;

	g_variant_builder_add(options, "{sv}", "handle_token",
	                      g_variant_new_string(token));
	if (opening->session == NULL)
		arguments = g_variant_new("(a{sv})", options);
	else if (g_str_equal(method, "Start"))
		arguments = g_variant_new("(osa{sv})", opening->session,
		                          opening->parent, options);
	else
		arguments = g_variant_new("(oa{sv})", opening->session, options);
	return clawt_point_portal_request(opening->bus, PORTAL_SCREENCAST, method,
	                                  arguments, token, wait, cancellable,
	                                  error);
}

/* Asks which screen, and gives the PipeWire remote it is on. */
static gint
screen_pick(Opening *opening, guint32 *node, GCancellable *cancellable,
            GError **error)
{
	g_autofree gchar *address = NULL;
	g_autofree gchar *name = clawt_point_portal_token();
	g_autoptr(GVariant) made = NULL;
	g_autoptr(GVariant) chosen = NULL;
	g_autoptr(GVariant) begun = NULL;
	g_autoptr(GVariant) streams = NULL;
	g_autoptr(GVariant) remote = NULL;
	g_autoptr(GUnixFDList) fds = NULL;
	GVariantBuilder options;
	gint32 index = -1;

	address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, cancellable,
	                                          error);
	if (address == NULL)
		return -1;
	/* One of its own: the portal ends a session with its connection. */
	opening->bus = g_dbus_connection_new_for_address_sync(address,
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
		G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, cancellable,
		error);
	if (opening->bus == NULL)
		return -1;

	g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&options, "{sv}", "session_handle_token",
	                      g_variant_new_string(name));
	made = portal_ask(opening, "CreateSession", &options, PORTAL_MS,
	                  cancellable, error);
	if (made == NULL)
		return -1;
	if (!g_variant_lookup(made, "session_handle", "s", &opening->session)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
		                    "the desktop made no session to share a screen");
		return -1;
	}

	g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&options, "{sv}", "types",
	                      g_variant_new_uint32(SOURCES_ANY));
	g_variant_builder_add(&options, "{sv}", "multiple",
	                      g_variant_new_boolean(FALSE));
	g_variant_builder_add(&options, "{sv}", "cursor_mode",
	                      g_variant_new_uint32(CURSOR_EMBEDDED));
	g_variant_builder_add(&options, "{sv}", "persist_mode",
	                      g_variant_new_uint32(0));
	chosen = portal_ask(opening, "SelectSources", &options, PORTAL_MS,
	                    cancellable, error);
	if (chosen == NULL)
		return -1;

	g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
	begun = portal_ask(opening, "Start", &options, PICK_MS, cancellable,
	                   error);
	if (begun == NULL)
		return -1;
	streams = g_variant_lookup_value(begun, "streams",
	                                 G_VARIANT_TYPE("a(ua{sv})"));
	if (streams != NULL && g_variant_n_children(streams) > 0)
		g_variant_get_child(streams, 0, "(ua{sv})", node, NULL);
	if (*node == 0) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
		                    "the desktop shared no screen");
		return -1;
	}

	g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
	remote = g_dbus_connection_call_with_unix_fd_list_sync(opening->bus,
		PORTAL_BUS, PORTAL_PATH, PORTAL_SCREENCAST, "OpenPipeWireRemote",
		g_variant_new("(oa{sv})", opening->session, &options),
		G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, PORTAL_MS, NULL, &fds,
		cancellable, error);
	if (remote == NULL)
		return -1;
	g_variant_get(remote, "(h)", &index);
	return g_unix_fd_list_get(fds, index, error);
}

/* ── Opening ─────────────────────────────────────────────────────── */

/* What the pipeline said went wrong, in words. */
static void
bus_error(GstElement *pipeline, GError **error)
{
	g_autoptr(GstBus) bus = gst_element_get_bus(pipeline);
	g_autoptr(GstMessage) message = gst_bus_pop_filtered(bus,
		GST_MESSAGE_ERROR);
	g_autoptr(GError) why = NULL;

	if (message != NULL)
		gst_message_parse_error(message, &why, NULL);
	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, "%s",
	            why != NULL ? why->message : "it did not open in time");
}

static void
open_on_worker(GTask *task, gpointer source, gpointer data,
               GCancellable *cancellable)
{
	Opening *opening = data;
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(GString) text = g_string_new(NULL);
	GstState state = GST_STATE_NULL;
	GError *error = NULL;
	guint32 node = 0;
	gint fd = -1;

	(void)source;

	/* The portal helper waits on the thread-default context. */
	g_main_context_push_thread_default(context);
	if (!gst_init_check(NULL, NULL, &error))
		goto out;
	if (opening->pick) {
		fd = screen_pick(opening, &node, cancellable, &error);
		if (fd < 0)
			goto out;
		g_string_printf(text, "pipewiresrc name=screen fd=%d path=%u "
		                "do-timestamp=true", fd, node);
	} else {
		g_string_assign(text, opening->input);
	}
	g_string_append_printf(text, PICTURES, opening->side, opening->side);
	opening->pipeline = gst_parse_launch_full(text->str, NULL,
	                                          GST_PARSE_FLAG_FATAL_ERRORS,
	                                          &error);
	if (opening->pipeline == NULL)
		goto out;
	gst_object_ref_sink(opening->pipeline);
	/* pipewiresrc keeps a copy of its own. */
	gst_element_set_state(opening->pipeline, GST_STATE_PAUSED);
	if (gst_element_get_state(opening->pipeline, &state, NULL,
	                          OPEN_SECONDS * GST_SECOND) ==
	    GST_STATE_CHANGE_FAILURE || state != GST_STATE_PAUSED)
		bus_error(opening->pipeline, &error);
out:
	if (fd >= 0)
		close(fd);
	g_main_context_pop_thread_default(context);
	if (error != NULL)
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

/* ── While it is on ──────────────────────────────────────────────── */

typedef struct {
	GWeakRef source;
	GBytes  *jpeg;
} Picture;

static void
picture_free(gpointer data)
{
	Picture *picture = data;

	g_weak_ref_clear(&picture->source);
	g_bytes_unref(picture->jpeg);
	g_free(picture);
}

static gboolean
picture_deliver(gpointer data)
{
	Picture *picture = data;
	g_autoptr(ClawtCallSource) self = g_weak_ref_get(&picture->source);

	if (self != NULL && !self->stopped)
		g_signal_emit(self, signals[SIGNAL_PICTURE], 0, picture->jpeg);
	return G_SOURCE_REMOVE;
}

/* On GStreamer's thread: it only carries the picture over. */
static GstFlowReturn
on_sample(GstAppSink *sink, gpointer user_data)
{
	GWeakRef *ref = user_data;
	g_autoptr(ClawtCallSource) self = g_weak_ref_get(ref);
	g_autoptr(GstSample) sample = gst_app_sink_pull_sample(sink);
	GstBuffer *buffer = sample != NULL ? gst_sample_get_buffer(sample) : NULL;
	GstMapInfo map;
	Picture *picture;
	GSource *source;

	if (self == NULL || buffer == NULL ||
	    !gst_buffer_map(buffer, &map, GST_MAP_READ))
		return GST_FLOW_OK;
	picture = g_new0(Picture, 1);
	g_weak_ref_init(&picture->source, self);
	picture->jpeg = g_bytes_new(map.data, map.size);
	gst_buffer_unmap(buffer, &map);
	source = g_idle_source_new();
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, picture_deliver, picture, picture_free);
	g_source_attach(source, self->context);
	g_source_unref(source);
	return GST_FLOW_OK;
}

static void
weak_ref_free(gpointer data)
{
	g_weak_ref_clear(data);
	g_free(data);
}

/* It ended by itself: the desktop's own button, or a camera pulled out. */
static void
ended_there(ClawtCallSource *self, const gchar *why)
{
	g_autoptr(ClawtCallSource) alive = g_object_ref(self);

	if (self->stopped)
		return;
	clawt_call_source_stop(self);
	g_signal_emit(self, signals[SIGNAL_STOPPED], 0, why);
}

static gboolean
on_bus(GstBus *bus, GstMessage *message, gpointer user_data)
{
	ClawtCallSource *self = user_data;
	g_autoptr(GError) error = NULL;

	(void)bus;
	if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
		gst_message_parse_error(message, &error, NULL);
		ended_there(self, error->message);
		return G_SOURCE_REMOVE;
	}
	if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS) {
		ended_there(self, "it ended");
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void
on_session_closed(GDBusConnection *bus, const gchar *sender,
                  const gchar *path, const gchar *interface,
                  const gchar *signal, GVariant *parameters,
                  gpointer user_data)
{
	g_autoptr(ClawtCallSource) self = g_weak_ref_get(user_data);

	(void)bus;
	(void)sender;
	(void)path;
	(void)interface;
	(void)signal;
	(void)parameters;
	if (self != NULL)
		ended_there(self, "the desktop stopped sharing it");
}

static GWeakRef *
weak_ref_to(ClawtCallSource *self)
{
	GWeakRef *ref = g_new0(GWeakRef, 1);

	g_weak_ref_init(ref, self);
	return ref;
}

static void
on_opened(GObject *object, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GTask) task = user_data;
	ClawtCallSource *self = g_task_get_source_object(task);
	Opening *opening = g_task_get_task_data(G_TASK(result));
	GstAppSinkCallbacks callbacks = { NULL };
	g_autoptr(GstElement) sink = NULL;
	g_autoptr(GstBus) bus = NULL;
	GError *error = NULL;

	(void)object;
	if (!g_task_propagate_boolean(G_TASK(result), &error) || self->stopped) {
		/* The picker's Cancel is an answer, and no failure. */
		if (self->stopped ||
		    g_error_matches(error, CLAWT_ERROR,
		                    CLAWT_ERROR_PERMISSION_DENIED)) {
			g_clear_error(&error);
			error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED,
			                            "nothing was picked");
		}
		self->stopped = TRUE;
		g_task_return_error(task, error);
		return;
	}
	self->pipeline = g_steal_pointer(&opening->pipeline);
	self->bus = g_steal_pointer(&opening->bus);
	self->session = g_steal_pointer(&opening->session);

	g_main_context_push_thread_default(self->context);
	if (self->session != NULL)
		self->closed = g_dbus_connection_signal_subscribe(self->bus,
			PORTAL_BUS, PORTAL_SESSION, "Closed", self->session, NULL,
			G_DBUS_SIGNAL_FLAGS_NONE, on_session_closed, weak_ref_to(self),
			weak_ref_free);
	g_main_context_pop_thread_default(self->context);

	bus = gst_element_get_bus(self->pipeline);
	self->watch = gst_bus_create_watch(bus);
	g_source_set_callback(self->watch,
	                      (GSourceFunc)(void (*)(void))on_bus, self, NULL);
	g_source_attach(self->watch, self->context);

	sink = gst_bin_get_by_name(GST_BIN(self->pipeline), "pictures");
	callbacks.new_sample = on_sample;
	gst_app_sink_set_callbacks(GST_APP_SINK(sink), &callbacks,
	                           weak_ref_to(self), weak_ref_free);
	gst_element_set_state(self->pipeline, GST_STATE_PLAYING);
	g_task_return_boolean(task, TRUE);
}

static void
on_cancelled(GCancellable *cancellable, gpointer user_data)
{
	(void)cancellable;
	g_cancellable_cancel(user_data);
}

void
clawt_call_source_start_async(ClawtCallSource *self,
                              const gchar *parent_window,
                              GCancellable *cancellable,
                              GAsyncReadyCallback callback, gpointer user_data)
{
	g_autoptr(GTask) task = NULL;
	g_autoptr(GTask) worker = NULL;
	Opening *opening;

	g_return_if_fail(CLAWT_IS_CALL_SOURCE(self));
	g_return_if_fail(!self->started);

	self->started = TRUE;
	opening = g_new0(Opening, 1);
	opening->pick = self->input == NULL &&
	                self->from == CLAWT_CALL_PICTURE_SCREEN;
	opening->input = g_strdup(self->input != NULL ? self->input
	                                              : "autovideosrc");
	opening->parent = g_strdup(parent_window != NULL ? parent_window : "");
	opening->side = self->from == CLAWT_CALL_PICTURE_SCREEN ? 1920 : 1280;

	/* Stopping cancels it too, so there is one cancellable below. */
	if (cancellable != NULL)
		g_cancellable_connect(cancellable, G_CALLBACK(on_cancelled),
		                      g_object_ref(self->cancel), g_object_unref);
	g_main_context_push_thread_default(self->context);
	task = g_task_new(self, cancellable, callback, user_data);
	/*
	 * With no source object: the worker's thread lets go of its task after
	 * this one has its answer, and would take the last reference to us.
	 */
	worker = g_task_new(NULL, self->cancel, on_opened, g_object_ref(task));
	g_task_set_task_data(worker, opening, opening_free);
	g_task_run_in_thread(worker, open_on_worker);
	g_main_context_pop_thread_default(self->context);
}

gboolean
clawt_call_source_start_finish(ClawtCallSource *self, GAsyncResult *result,
                               GError **error)
{
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	return g_task_propagate_boolean(G_TASK(result), error);
}

void
clawt_call_source_stop(ClawtCallSource *self)
{
	g_return_if_fail(CLAWT_IS_CALL_SOURCE(self));

	if (self->stopped)
		return;
	self->stopped = TRUE;
	g_cancellable_cancel(self->cancel);
	if (self->watch != NULL) {
		g_source_destroy(self->watch);
		g_clear_pointer(&self->watch, g_source_unref);
	}
	if (self->pipeline != NULL)
		pipeline_drop(g_steal_pointer(&self->pipeline));
	if (self->closed != 0)
		g_dbus_connection_signal_unsubscribe(self->bus, self->closed);
	self->closed = 0;
	if (self->session != NULL)
		session_close(self->bus, self->session);
	g_clear_pointer(&self->session, g_free);
	g_clear_object(&self->bus);
}

ClawtCallPicture
clawt_call_source_get_from(ClawtCallSource *self)
{
	g_return_val_if_fail(CLAWT_IS_CALL_SOURCE(self),
	                     CLAWT_CALL_PICTURE_CAMERA);

	return self->from;
}

static void
clawt_call_source_dispose(GObject *object)
{
	clawt_call_source_stop(CLAWT_CALL_SOURCE(object));
	G_OBJECT_CLASS(clawt_call_source_parent_class)->dispose(object);
}

static void
clawt_call_source_finalize(GObject *object)
{
	ClawtCallSource *self = CLAWT_CALL_SOURCE(object);

	g_free(self->input);
	g_object_unref(self->cancel);
	g_main_context_unref(self->context);
	G_OBJECT_CLASS(clawt_call_source_parent_class)->finalize(object);
}

static void
clawt_call_source_class_init(ClawtCallSourceClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = clawt_call_source_dispose;
	object_class->finalize = clawt_call_source_finalize;

	/**
	 * ClawtCallSource::picture:
	 * @self: the source
	 * @jpeg: (type GBytes): what it sees now, as a JPEG
	 *
	 * Once a second at most, and not when nothing on the screen moves.
	 *
	 * Since: 0.108.0
	 */
	signals[SIGNAL_PICTURE] = g_signal_new("picture",
		G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 1, G_TYPE_BYTES);

	/**
	 * ClawtCallSource::stopped:
	 * @self: the source
	 * @reason: why, in words
	 *
	 * It went off by itself, and not by clawt_call_source_stop(): the
	 * desktop's own button, or a camera that was pulled out.
	 *
	 * Since: 0.108.0
	 */
	signals[SIGNAL_STOPPED] = g_signal_new("stopped",
		G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
clawt_call_source_init(ClawtCallSource *self)
{
	self->cancel = g_cancellable_new();
	self->context = g_main_context_ref_thread_default();
}

ClawtCallSource *
clawt_call_source_new(ClawtCallPicture from, const gchar *input)
{
	ClawtCallSource *self = g_object_new(CLAWT_TYPE_CALL_SOURCE, NULL);

	self->from = from;
	self->input = g_strdup(input);
	return self;
}
