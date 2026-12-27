/*
 * clawt-matrix-peer-call.c - The live Matrix peer's end of a call
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * For tests/test-call-matrix-integration.sh: the person who calls an
 * agent from another Matrix client.  It is matrix-glib's own MatrixRTC,
 * which is what lattice calls with, on the same servers.
 *
 * Its microphone is silent but for the files it is told to say; its
 * camera is a test picture; and it has no speaker.  What it listens for
 * is the tone the test's speech service speaks in (880 Hz), so that
 * "heard" means that sound went from that service through the helper, the
 * daemon's agent, the encryption and LiveKit, and arrived as itself.
 *
 *   RUNG                     the agent rings; `joincall` answers
 *   INCALL                   the call is joined, and has rung
 *   THERE                    the agent is in the call
 *   GONE                     and is not any more
 *   HEARD                    the tone, for a tenth of a second (once for
 *                            each `listen`)
 *   SAW <width>x<height>     the agent's picture, once
 *   DECLINED                 the agent took the call as refused
 *   HUNGUP                   the call is left
 *   ERROR <text>             it is lost
 */

#include <math.h>
#include <string.h>

#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <gst/audio/audio.h>
#include <matrix-glib-rtc.h>

#include "clawt-matrix-peer-call.h"

#define TONE_HZ       (880.0)
#define MICROPHONE_HZ (48000)
#define HEARING_HZ    (16000)
#define WINDOW        (HEARING_HZ / 50)   /* 20 ms */
#define WINDOWS       (5)

struct _PeerCall {
	MatrixRtcCall *call;
	MatrixClient  *client;
	gchar         *agent_id;
	PeerCallSay    say;
	gboolean       ring;
	gboolean       there;
	gboolean       leaving;
	gulong         people_id;
	gulong         state_id;
	gulong         declined_id;

	/* Beneath here is shared with GStreamer's threads. */
	GMutex         lock;
	GByteArray    *words;       /* what the microphone has yet to say */
	gint16         window[WINDOW];
	guint          filled;
	guint          tones;       /* windows in a row with the tone */
	gboolean       listening;
	gboolean       seen;
};

/* ── From other threads ──────────────────────────────────────────── */

typedef struct {
	PeerCallSay  say;
	gchar       *line;
} Said;

static gboolean
on_said(gpointer user_data)
{
	Said *said = user_data;

	said->say(said->line);
	g_free(said->line);
	g_free(said);
	return G_SOURCE_REMOVE;
}

/* Takes @line, and says it on the loop. */
static void
say_there(PeerCall *self, gchar *line)
{
	Said *said = g_new0(Said, 1);

	said->say = self->say;
	said->line = line;
	g_idle_add(on_said, said);
}

/* How much of a window is the tone: Goertzel's filter, over its power. */
static gboolean
is_tone(const gint16 *samples)
{
	gdouble turn = 2.0 * cos(2.0 * G_PI * TONE_HZ / HEARING_HZ);
	gdouble one = 0.0;
	gdouble two = 0.0;
	gdouble power = 0.0;
	guint i;

	for (i = 0; i < WINDOW; i++) {
		gdouble next = samples[i] + turn * one - two;

		two = one;
		one = next;
		power += (gdouble)samples[i] * samples[i];
	}
	/* Loud enough to be sound, and most of it at that one pitch. */
	return power / WINDOW > 200.0 * 200.0 &&
	       (one * one + two * two - turn * one * two) >
	       0.5 * power * WINDOW / 2.0;
}

static GstFlowReturn
on_heard(GstAppSink *sink, gpointer user_data)
{
	PeerCall *self = user_data;
	g_autoptr(GstSample) sample = gst_app_sink_pull_sample(sink);
	GstBuffer *buffer = sample != NULL ? gst_sample_get_buffer(sample) : NULL;
	GstMapInfo map;
	const gint16 *heard;
	gsize i;

	if (buffer == NULL || !gst_buffer_map(buffer, &map, GST_MAP_READ))
		return GST_FLOW_OK;
	heard = (const gint16 *)map.data;
	g_mutex_lock(&self->lock);
	for (i = 0; i < map.size / 2; i++) {
		self->window[self->filled++] = heard[i];
		if (self->filled < WINDOW)
			continue;
		self->filled = 0;
		self->tones = is_tone(self->window) ? self->tones + 1 : 0;
		if (self->tones == WINDOWS && self->listening) {
			self->listening = FALSE;
			say_there(self, g_strdup("HEARD"));
		}
	}
	g_mutex_unlock(&self->lock);
	gst_buffer_unmap(buffer, &map);
	return GST_FLOW_OK;
}

static GstFlowReturn
on_seen(GstAppSink *sink, gpointer user_data)
{
	PeerCall *self = user_data;
	g_autoptr(GstSample) sample = gst_app_sink_pull_sample(sink);
	GstCaps *caps = sample != NULL ? gst_sample_get_caps(sample) : NULL;
	gint width = 0;
	gint height = 0;

	if (caps == NULL)
		return GST_FLOW_OK;
	gst_structure_get_int(gst_caps_get_structure(caps, 0), "width", &width);
	gst_structure_get_int(gst_caps_get_structure(caps, 0), "height", &height);
	g_mutex_lock(&self->lock);
	if (!self->seen) {
		self->seen = TRUE;
		say_there(self, g_strdup_printf("SAW %dx%d", width, height));
	}
	g_mutex_unlock(&self->lock);
	return GST_FLOW_OK;
}

/* The microphone: each buffer of silence is filled with what is waiting. */
static GstPadProbeReturn
on_microphone(GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
	PeerCall *self = user_data;
	GstBuffer *buffer = gst_buffer_make_writable(
		GST_PAD_PROBE_INFO_BUFFER(info));
	GstMapInfo map;

	(void)pad;
	info->data = buffer;
	g_mutex_lock(&self->lock);
	if (self->words->len > 0 && gst_buffer_map(buffer, &map, GST_MAP_WRITE)) {
		gsize some = MIN((gsize)self->words->len, map.size);

		memcpy(map.data, self->words->data, some);
		g_byte_array_remove_range(self->words, 0, (guint)some);
		gst_buffer_unmap(buffer, &map);
	}
	g_mutex_unlock(&self->lock);
	return GST_PAD_PROBE_OK;
}

/* ── The call ────────────────────────────────────────────────────── */

static GstElement *
bin_new(const gchar *description)
{
	g_autoptr(GError) error = NULL;
	GstElement *bin = gst_parse_bin_from_description(description, TRUE,
	                                                 &error);

	if (bin == NULL)
		g_error("%s: %s", description, error->message);
	return bin;
}

static GstElement *
on_track(MatrixRtcParticipant *participant, MatrixRtcMediaKind kind,
         gpointer user_data)
{
	PeerCall *self = user_data;
	gboolean sound = kind == MATRIX_RTC_MEDIA_KIND_AUDIO;
	GstAppSinkCallbacks callbacks = { 0 };
	g_autofree gchar *description = NULL;
	g_autoptr(GstElement) out = NULL;
	GstElement *bin;

	(void)participant;
	description = sound
		? g_strdup_printf("audioconvert ! audioresample ! appsink name=out "
			"sync=false caps=audio/x-raw,format=S16LE,rate=%d,channels=1,"
			"layout=interleaved", HEARING_HZ)
		: g_strdup("videoconvert ! appsink name=out sync=false "
		           "max-buffers=1 drop=true caps=video/x-raw,format=I420");
	bin = bin_new(description);
	out = gst_bin_get_by_name(GST_BIN(bin), "out");
	callbacks.new_sample = sound ? on_heard : on_seen;
	gst_app_sink_set_callbacks(GST_APP_SINK(out), &callbacks, self, NULL);
	return bin;
}

static void
on_people(GListModel *people, guint position, guint removed, guint added,
          gpointer user_data)
{
	PeerCall *self = user_data;
	gboolean there = FALSE;
	guint i;

	(void)position;
	(void)removed;
	(void)added;
	for (i = 0; i < g_list_model_get_n_items(people); i++) {
		g_autoptr(MatrixRtcParticipant) one = g_list_model_get_item(people, i);

		there = there || g_strcmp0(matrix_rtc_participant_get_user_id(one),
		                           self->agent_id) == 0;
	}
	if (there == self->there)
		return;
	self->there = there;
	self->say(there ? "THERE" : "GONE");
}

static void
on_one_changed(MatrixRtcParticipant *one, GParamSpec *pspec,
               gpointer user_data)
{
	PeerCall *self = user_data;

	(void)one;
	(void)pspec;
	on_people(matrix_rtc_call_get_participants(self->call), 0, 0, 0, self);
}

/* Who somebody is can be known a moment after they are there. */
static void
on_people_changed(GListModel *people, guint position, guint removed,
                  guint added, gpointer user_data)
{
	guint i;

	for (i = position; i < position + added; i++) {
		g_autoptr(MatrixRtcParticipant) one = g_list_model_get_item(people, i);

		g_signal_connect(one, "notify", G_CALLBACK(on_one_changed), user_data);
	}
	on_people(people, position, removed, added, user_data);
}

static void
on_state(GObject *object, GParamSpec *pspec, gpointer user_data)
{
	PeerCall *self = user_data;
	const GError *error = matrix_rtc_call_get_error(self->call);

	(void)object;
	(void)pspec;
	if (matrix_rtc_call_get_state(self->call) == MATRIX_RTC_CALL_STATE_FAILED) {
		g_autofree gchar *line = g_strdup_printf("ERROR the call: %s",
			error != NULL ? error->message : "failed");

		self->say(line);
	}
}

static void
on_declined(MatrixRtcSession *session, const gchar *sender,
            const gchar *event_id, gpointer user_data)
{
	PeerCall *self = user_data;

	(void)session;
	(void)event_id;
	if (g_strcmp0(sender, self->agent_id) == 0)
		self->say("DECLINED");
}

static void
on_joined(GObject *source, GAsyncResult *result, gpointer user_data)
{
	PeerCall *self = user_data;
	g_autoptr(GError) error = NULL;
	const gchar *who[] = { self->agent_id, NULL };
	g_autoptr(MatrixEvent) echo = NULL;

	if (!matrix_rtc_call_join_finish(MATRIX_RTC_CALL(source), result,
	                                 &error)) {
		g_autofree gchar *line = g_strdup_printf("ERROR joining: %s",
		                                         error->message);

		self->say(line);
		return;
	}
	if (self->ring) {
		echo = matrix_rtc_session_send_notification(
			matrix_rtc_call_get_session(self->call),
			MATRIX_RTC_NOTIFICATION_KIND_RING, who, &error);
		if (echo == NULL) {
			g_autofree gchar *line = g_strdup_printf("ERROR ringing: %s",
			                                         error->message);

			self->say(line);
			return;
		}
	}
	self->say("INCALL");
}

typedef struct {
	PeerCallSay  say;
	gchar       *agent_id;
} Watch;

static void
on_notification(MatrixRtcSession *session, MatrixRtcNotification *ring,
                gpointer user_data)
{
	Watch *watch = user_data;

	(void)session;
	if (matrix_rtc_notification_get_kind(ring) ==
	    	MATRIX_RTC_NOTIFICATION_KIND_RING &&
	    g_strcmp0(matrix_rtc_notification_get_sender(ring),
	              watch->agent_id) == 0)
		watch->say("RUNG");
}

void
peer_call_watch(MatrixClient *client, MatrixRoom *room,
                MatrixCryptoMachine *machine, const gchar *agent_id,
                PeerCallSay say)
{
	/* Both are the process's, like the person who waits for a call. */
	MatrixRtcSession *session = matrix_rtc_session_new(client, room, machine);
	Watch *watch = g_new0(Watch, 1);

	watch->say = say;
	watch->agent_id = g_strdup(agent_id);
	g_signal_connect(session, "notification-received",
	                 G_CALLBACK(on_notification), watch);
}

PeerCall *
peer_call_new(MatrixClient *client, MatrixRoom *room,
              MatrixCryptoMachine *machine, const gchar *agent_id,
              gboolean video, gboolean ring, PeerCallSay say)
{
	PeerCall *self = g_new0(PeerCall, 1);
	g_autofree gchar *description = g_strdup_printf(
		"audiotestsrc is-live=true wave=silence samplesperbuffer=960 "
		"! capsfilter name=voice caps=audio/x-raw,format=S16LE,rate=%d,"
		"channels=1,layout=interleaved", MICROPHONE_HZ);
	GstElement *microphone;
	g_autoptr(GstElement) voice = NULL;
	g_autoptr(GstPad) pad = NULL;

	gst_init(NULL, NULL);
	g_mutex_init(&self->lock);
	self->words = g_byte_array_new();
	self->client = g_object_ref(client);
	self->agent_id = g_strdup(agent_id);
	self->ring = ring;
	self->say = say;
	self->call = matrix_rtc_call_new(client, room, machine);

	microphone = bin_new(description);
	voice = gst_bin_get_by_name(GST_BIN(microphone), "voice");
	pad = gst_element_get_static_pad(voice, "src");
	gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, on_microphone, self,
	                  NULL);
	matrix_rtc_call_set_audio_source(self->call, microphone);
	if (video)
		matrix_rtc_call_set_video_source(self->call, bin_new(
			"videotestsrc is-live=true pattern=ball "
			"! capsfilter caps=video/x-raw,width=640,height=480,"
			"framerate=15/1"));
	matrix_rtc_call_set_sink_factory(self->call, on_track, self, NULL);
	self->people_id = g_signal_connect(
		matrix_rtc_call_get_participants(self->call), "items-changed",
		G_CALLBACK(on_people_changed), self);
	self->state_id = g_signal_connect(self->call, "notify::state",
	                                  G_CALLBACK(on_state), self);
	self->declined_id = g_signal_connect(
		matrix_rtc_call_get_session(self->call), "declined",
		G_CALLBACK(on_declined), self);
	matrix_rtc_call_join_async(self->call,
		video ? MATRIX_RTC_CALL_INTENT_VIDEO : MATRIX_RTC_CALL_INTENT_AUDIO,
		NULL, on_joined, self);
	return self;
}

gboolean
peer_call_speak(PeerCall *self, const gchar *path, GError **error)
{
	g_autofree gchar *description = g_strdup_printf(
		"filesrc name=file ! wavparse ! audioconvert ! audioresample "
		"! audio/x-raw,format=S16LE,rate=%d,channels=1,layout=interleaved "
		"! appsink name=out sync=false", MICROPHONE_HZ);
	g_autoptr(GstElement) reader = gst_parse_launch(description, error);
	g_autoptr(GstElement) file = NULL;
	g_autoptr(GstElement) out = NULL;
	guint said = 0;

	if (reader == NULL)
		return FALSE;
	file = gst_bin_get_by_name(GST_BIN(reader), "file");
	out = gst_bin_get_by_name(GST_BIN(reader), "out");
	g_object_set(file, "location", path, NULL);
	gst_element_set_state(reader, GST_STATE_PLAYING);
	while (TRUE) {
		g_autoptr(GstSample) sample = gst_app_sink_try_pull_sample(
			GST_APP_SINK(out), 5 * GST_SECOND);
		GstMapInfo map;

		if (sample == NULL)
			break;
		if (!gst_buffer_map(gst_sample_get_buffer(sample), &map,
		                    GST_MAP_READ))
			continue;
		said += (guint)map.size;
		g_mutex_lock(&self->lock);
		g_byte_array_append(self->words, map.data, (guint)map.size);
		g_mutex_unlock(&self->lock);
		gst_buffer_unmap(gst_sample_get_buffer(sample), &map);
	}
	gst_element_set_state(reader, GST_STATE_NULL);
	if (said == 0) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "there is no sound in %s", path);
		return FALSE;
	}
	return TRUE;
}

void
peer_call_listen(PeerCall *self)
{
	g_mutex_lock(&self->lock);
	self->tones = 0;
	self->listening = TRUE;
	g_mutex_unlock(&self->lock);
}

static void
on_left(GObject *source, GAsyncResult *result, gpointer user_data)
{
	PeerCall *self = user_data;
	g_autoptr(GError) error = NULL;

	if (!matrix_rtc_call_leave_finish(MATRIX_RTC_CALL(source), result,
	                                  &error)) {
		g_autofree gchar *line = g_strdup_printf("ERROR leaving: %s",
		                                         error->message);

		self->say(line);
		return;
	}
	self->say("HUNGUP");
}

void
peer_call_hang_up(PeerCall *self)
{
	if (self->leaving)
		return;
	self->leaving = TRUE;
	matrix_rtc_call_leave_async(self->call, NULL, on_left, self);
}

void
peer_call_free(PeerCall *self)
{
	GListModel *people = matrix_rtc_call_get_participants(self->call);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(people); i++) {
		g_autoptr(MatrixRtcParticipant) one = g_list_model_get_item(people, i);

		g_signal_handlers_disconnect_by_data(one, self);
	}
	g_signal_handler_disconnect(people, self->people_id);
	g_signal_handler_disconnect(self->call, self->state_id);
	g_signal_handler_disconnect(matrix_rtc_call_get_session(self->call),
	                            self->declined_id);
	matrix_rtc_call_set_sink_factory(self->call, NULL, NULL, NULL);
	/*
	 * Its pipeline's threads still know @self, and this process is about
	 * to end: what they point at is left for the kernel to take back.
	 */
}
