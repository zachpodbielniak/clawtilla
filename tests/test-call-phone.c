/*
 * test-call-phone.c - The caller's end: a microphone, a speaker and a line
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawt-test-call-daemon.h"

/* ── Devices that are not there ──────────────────────────────────── */

typedef struct {
	GObject    parent;
	GQueue     playing;   /* GTask: written, not heard yet */
	GPtrArray *played;    /* GBytes, all that was ever written */
	GTask     *opening;
	guint      left;
	guint      flushes;
	gboolean   broken;
	gboolean   slow;      /* opens when the test says so */
} TestDevices;

typedef struct {
	GObjectClass parent;
} TestDevicesClass;

GType test_devices_get_type(void);
static void test_devices_iface(AiAudioTransportInterface *iface);

G_DEFINE_TYPE_WITH_CODE(TestDevices, test_devices, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_AUDIO_TRANSPORT, test_devices_iface))

static void
devices_join(AiAudioTransport *transport, const gchar *room,
             const gchar *token, GCancellable *cancellable,
             GAsyncReadyCallback callback, gpointer user_data)
{
	TestDevices *self = (TestDevices *)transport;
	g_autoptr(GTask) task = g_task_new(self, NULL, callback, user_data);

	(void)room;
	(void)token;
	(void)cancellable;
	if (self->broken)
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		                        "no such microphone");
	else if (self->slow)
		self->opening = g_object_ref(task);
	else
		g_task_return_boolean(task, TRUE);
}

static gboolean
devices_finish(AiAudioTransport *transport, GAsyncResult *result,
               GError **error)
{
	(void)transport;
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
devices_leave(AiAudioTransport *transport, GCancellable *cancellable,
              GAsyncReadyCallback callback, gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(transport, cancellable, callback,
	                                   user_data);

	((TestDevices *)transport)->left++;
	g_task_return_boolean(task, TRUE);
}

static void
devices_write(AiAudioTransport *transport, GBytes *pcm, guint rate,
              GCancellable *cancellable, GAsyncReadyCallback callback,
              gpointer user_data)
{
	TestDevices *self = (TestDevices *)transport;

	(void)rate;
	(void)cancellable;
	g_ptr_array_add(self->played, g_bytes_ref(pcm));
	g_queue_push_tail(&self->playing,
	                  g_task_new(self, NULL, callback, user_data));
}

static void
devices_flush(AiAudioTransport *transport)
{
	TestDevices *self = (TestDevices *)transport;
	GTask *task;

	self->flushes++;
	while ((task = g_queue_pop_head(&self->playing)) != NULL) {
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
		                        "cut off");
		g_object_unref(task);
	}
}

/* The first of what is waiting has been heard. */
static void
devices_heard(TestDevices *self)
{
	GTask *task = g_queue_pop_head(&self->playing);

	g_assert_nonnull(task);
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static void
test_devices_iface(AiAudioTransportInterface *iface)
{
	iface->join_async = devices_join;
	iface->join_finish = devices_finish;
	iface->leave_async = devices_leave;
	iface->leave_finish = devices_finish;
	iface->write_pcm_async = devices_write;
	iface->write_pcm_finish = devices_finish;
	iface->flush = devices_flush;
}

static void
test_devices_finalize(GObject *object)
{
	TestDevices *self = (TestDevices *)object;

	devices_flush(AI_AUDIO_TRANSPORT(self));
	g_ptr_array_unref(self->played);
	G_OBJECT_CLASS(test_devices_parent_class)->finalize(object);
}

static void
test_devices_class_init(TestDevicesClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = test_devices_finalize;
}

static void
test_devices_init(TestDevices *self)
{
	self->played = g_ptr_array_new_with_free_func(
		(GDestroyNotify)g_bytes_unref);
}

/* ── A phone in a hand ───────────────────────────────────────────── */

typedef struct {
	TestDaemon      daemon;
	TestDevices    *devices;
	ClawtCallPhone *phone;
	guint           connected;
	guint           over;
	gchar          *reason;
	ClawtCallLine  *media;      /* the helper's end */
	GPtrArray      *frames;     /* what reached it */
	GArray         *kinds;
} Fixture;

static void
on_connected(ClawtCallPhone *phone, gpointer user_data)
{
	(void)phone;
	((Fixture *)user_data)->connected++;
}

static void
on_ended(ClawtCallPhone *phone, const gchar *reason, gpointer user_data)
{
	Fixture *f = user_data;

	(void)phone;
	f->over++;
	g_free(f->reason);
	f->reason = g_strdup(reason);
}

static void
on_frame(ClawtCallLine *line, guint kind, GBytes *payload, gpointer user_data)
{
	Fixture *f = user_data;

	(void)line;
	g_ptr_array_add(f->frames, g_bytes_ref(payload));
	g_array_append_val(f->kinds, kind);
}

/* How many of @kind came, and the last of them. */
static guint
got(Fixture *f, guint kind, GBytes **last)
{
	guint count = 0;
	guint i;

	for (i = 0; i < f->kinds->len; i++) {
		if (g_array_index(f->kinds, guint, i) != kind)
			continue;
		count++;
		if (last != NULL)
			*last = g_ptr_array_index(f->frames, i);
	}
	return count;
}

static void
setup(Fixture *f, gconstpointer data)
{
	/* With the voice's own engine there, or the test in its place. */
	f->daemon.by_hand = data == NULL;
	test_daemon_start(&f->daemon, "calls:\n  summary: false\n"
	                  TEST_CALLS_SPEECH TEST_CALLS_AGENTS);
	test_agent_open(&f->daemon, &f->daemon.chief, "chief",
	                TEST_ALL_FEATURES);
	test_call(&f->daemon, "chief");
	f->frames = g_ptr_array_new_with_free_func(
		(GDestroyNotify)g_bytes_unref);
	f->kinds = g_array_new(FALSE, FALSE, sizeof(guint));
	if (f->daemon.by_hand) {
		f->media = clawt_call_line_new(f->daemon.helper_media);
		g_signal_connect(f->media, "frame", G_CALLBACK(on_frame), f);
		clawt_call_line_start(f->media, NULL);
	}
	f->devices = g_object_new(test_devices_get_type(), NULL);
	f->phone = clawt_call_phone_new(f->daemon.client,
	                                G_OBJECT(f->devices));
	g_signal_connect(f->phone, "connected", G_CALLBACK(on_connected), f);
	g_signal_connect(f->phone, "ended", G_CALLBACK(on_ended), f);
}

static void
teardown(Fixture *f, gconstpointer data)
{
	(void)data;
	g_clear_object(&f->phone);
	clawt_test_call_settle(20);
	if (f->media != NULL) {
		g_signal_handlers_disconnect_by_data(f->media, f);
		clawt_call_line_close(f->media, "done");
	}
	g_clear_object(&f->media);
	g_clear_object(&f->devices);
	test_daemon_stop(&f->daemon);
	g_ptr_array_unref(f->frames);
	g_array_unref(f->kinds);
	g_free(f->reason);
}

static void
pick_up(Fixture *f)
{
	clawt_call_phone_pick_up(f->phone, f->daemon.call, f->daemon.token);
	clawt_test_call_wait(f->connected == 1);
}

static void
speak(Fixture *f, const gchar *four)
{
	g_autoptr(GBytes) pcm = g_bytes_new(four, 4);

	g_signal_emit_by_name(f->devices, "audio", "me", pcm);
}

static void
play(Fixture *f, guint32 number, const gchar *four)
{
	g_autoptr(GBytes) pcm = g_bytes_new(four, 4);

	clawt_call_line_send(f->media,
	                     clawt_call_media_sound(number, 24000, pcm));
}

static void
test_both_ways(Fixture *f, gconstpointer data)
{
	GBytes *last = NULL;
	guint32 number = 0;
	guint32 rate = 0;
	g_autoptr(GBytes) pcm = NULL;

	(void)data;
	speak(f, "none");
	pick_up(f);
	speak(f, "abcd");
	clawt_test_call_wait(got(f, CLAWT_CALL_MEDIA_SOUND, &last) == 1);
	g_assert_true(clawt_call_media_parse_sound(last, &number, &rate, &pcm));
	g_assert_cmpuint(number, ==, 1);
	g_assert_cmpuint(rate, ==, CLAWT_CALL_MEDIA_CALLER_RATE);
	g_assert_cmpmem(g_bytes_get_data(pcm, NULL), 4, "abcd", 4);

	/* It is said to be heard when it was, and not when it came. */
	play(f, 1, "wxyz");
	clawt_test_call_wait(f->devices->played->len == 1);
	g_assert_cmpmem(g_bytes_get_data(g_ptr_array_index(f->devices->played, 0),
	                                 NULL), 4, "wxyz", 4);
	clawt_test_call_settle(50);
	g_assert_cmpuint(got(f, CLAWT_CALL_MEDIA_PLAYED, NULL), ==, 0);
	devices_heard(f->devices);
	clawt_test_call_wait(got(f, CLAWT_CALL_MEDIA_PLAYED, &last) == 1);
	g_assert_true(clawt_call_media_parse_played(last, &number));
	g_assert_cmpuint(number, ==, 1);

	/* Talked over: it stops, and is not said to have been heard. */
	play(f, 2, "2222");
	clawt_test_call_wait(f->devices->played->len == 2);
	clawt_call_line_send(f->media, clawt_call_media_frame(
		CLAWT_CALL_MEDIA_FLUSH, NULL, 0));
	clawt_test_call_wait(f->devices->flushes == 1);
	clawt_test_call_settle(50);
	g_assert_cmpuint(got(f, CLAWT_CALL_MEDIA_PLAYED, NULL), ==, 1);
}

/*
 * The mouth moves with the sound that is being heard: loud, then quiet, in
 * the order it is played, and shut when there is none.
 */
static void
test_mouth(Fixture *f, gconstpointer data)
{
	const guint rate = 8000;
	const guint count = rate * 2;      /* two seconds: a slow machine too */
	g_autofree gint16 *loud = g_new(gint16, count);
	g_autofree gint16 *still = g_new0(gint16, count);
	g_autoptr(GBytes) one = NULL;
	g_autoptr(GBytes) two = NULL;
	guint i;

	(void)data;
	for (i = 0; i < count; i++)
		loud[i] = (i / 8) % 2 ? 12000 : -12000;
	one = g_bytes_new(loud, count * sizeof *loud);
	two = g_bytes_new(still, count * sizeof *still);
	pick_up(f);
	g_assert_cmpfloat(clawt_call_phone_get_mouth(f->phone), ==, 0.0);

	/* Arrived second, and not yet heard: the first is what counts. */
	clawt_call_line_send(f->media, clawt_call_media_sound(1, rate, one));
	clawt_call_line_send(f->media, clawt_call_media_sound(2, rate, two));
	clawt_test_call_wait(f->devices->played->len == 2);
	g_assert_cmpfloat(clawt_call_phone_get_mouth(f->phone), >, 0.8);
	devices_heard(f->devices);
	clawt_test_call_wait(got(f, CLAWT_CALL_MEDIA_PLAYED, NULL) == 1);
	g_assert_cmpfloat(clawt_call_phone_get_mouth(f->phone), ==, 0.0);

	/* Talked over: shut at once. */
	clawt_call_line_send(f->media, clawt_call_media_sound(3, rate, one));
	clawt_test_call_wait(f->devices->played->len == 3);
	devices_heard(f->devices);
	clawt_test_call_wait(got(f, CLAWT_CALL_MEDIA_PLAYED, NULL) == 2);
	g_assert_cmpfloat(clawt_call_phone_get_mouth(f->phone), >, 0.8);
	clawt_call_line_send(f->media, clawt_call_media_frame(
		CLAWT_CALL_MEDIA_FLUSH, NULL, 0));
	clawt_test_call_wait(clawt_call_phone_get_mouth(f->phone) == 0.0);
}

/* What is shown goes over the same line; off is said, and too big is not. */
static void
test_pictures(Fixture *f, gconstpointer data)
{
	static const gchar face[] = "\xff\xd8\xff\xe0 a face";
	g_autoptr(GBytes) jpeg = g_bytes_new_static(face, sizeof face);
	g_autoptr(GBytes) back = NULL;
	g_autoptr(GBytes) huge = g_bytes_new_take(
		g_malloc0(CLAWT_CALL_MEDIA_MAX_PICTURE), CLAWT_CALL_MEDIA_MAX_PICTURE);
	GBytes *last = NULL;
	ClawtCallPicture from;

	(void)data;
	g_assert_false(clawt_call_phone_send_picture(f->phone,
		CLAWT_CALL_PICTURE_CAMERA, jpeg));
	pick_up(f);
	g_assert_true(clawt_call_phone_send_picture(f->phone,
		CLAWT_CALL_PICTURE_SCREEN, jpeg));
	clawt_test_call_wait(got(f, CLAWT_CALL_MEDIA_PICTURE, &last) == 1);
	g_assert_true(clawt_call_media_parse_picture(last, &from, &back));
	g_assert_cmpint(from, ==, CLAWT_CALL_PICTURE_SCREEN);
	g_assert_true(g_bytes_equal(back, jpeg));
	g_clear_pointer(&back, g_bytes_unref);

	g_assert_false(clawt_call_phone_send_picture(f->phone,
		CLAWT_CALL_PICTURE_SCREEN, huge));
	g_assert_true(clawt_call_phone_send_picture(f->phone,
		CLAWT_CALL_PICTURE_SCREEN, NULL));
	clawt_test_call_wait(got(f, CLAWT_CALL_MEDIA_PICTURE, &last) == 2);
	g_assert_true(clawt_call_media_parse_picture(last, &from, &back));
	g_assert_null(back);
	g_assert_cmpuint(f->over, ==, 0);

	clawt_call_phone_hang_up(f->phone, NULL);
	g_assert_false(clawt_call_phone_send_picture(f->phone,
		CLAWT_CALL_PICTURE_CAMERA, jpeg));
}

static void
test_muted(Fixture *f, gconstpointer data)
{
	(void)data;
	pick_up(f);
	clawt_call_phone_set_muted(f->phone, TRUE);
	speak(f, "shhh");
	clawt_test_call_settle(50);
	g_assert_cmpuint(got(f, CLAWT_CALL_MEDIA_SOUND, NULL), ==, 0);
	clawt_call_phone_set_muted(f->phone, FALSE);
	speak(f, "abcd");
	clawt_test_call_wait(got(f, CLAWT_CALL_MEDIA_SOUND, NULL) == 1);
}

static void
test_hang_up(Fixture *f, gconstpointer data)
{
	(void)data;
	pick_up(f);
	clawt_call_phone_hang_up(f->phone, NULL);
	g_assert_cmpstr(f->reason, ==, "you hung up");
	clawt_test_call_wait(test_event(&f->daemon, "call.changed", "state",
	                                "ended"));
	clawt_call_phone_hang_up(f->phone, "again");
	speak(f, "late");
	clawt_test_call_settle(50);
	g_assert_cmpuint(f->over, ==, 1);
	g_assert_cmpuint(f->devices->left, ==, 1);
	g_assert_cmpuint(got(f, CLAWT_CALL_MEDIA_SOUND, NULL), ==, 0);
}

/* The daemon ends it: the microphone is let go of, once. */
static void
test_ended_there(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonObject) reply = NULL;

	(void)data;
	pick_up(f);
	reply = test_request(f->daemon.client, "call.hangup", "{}", NULL);
	clawt_test_call_wait(f->over == 1);
	g_assert_cmpuint(f->devices->left, ==, 1);
	g_assert_cmpstr(f->reason, !=, "you hung up");
}

static void
test_no_microphone(Fixture *f, gconstpointer data)
{
	(void)data;
	f->devices->broken = TRUE;
	clawt_call_phone_pick_up(f->phone, f->daemon.call, f->daemon.token);
	clawt_test_call_wait(f->over == 1);
	g_assert_nonnull(strstr(f->reason, "no such microphone"));
	g_assert_cmpuint(f->connected, ==, 0);
	clawt_test_call_wait(test_event(&f->daemon, "call.changed", "state",
	                                "ended"));
}

/* Unplugged in the middle. */
static void
test_microphone_stops(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = g_error_new(G_IO_ERROR, G_IO_ERROR_FAILED,
	                                      "unplugged");

	(void)data;
	pick_up(f);
	g_signal_emit_by_name(f->devices, "error", error);
	g_assert_cmpuint(f->over, ==, 1);
	g_assert_nonnull(strstr(f->reason, "unplugged"));
}

/* Hung up on while the microphone was opening: it does not stay open. */
static void
test_too_late(Fixture *f, gconstpointer data)
{
	(void)data;
	f->devices->slow = TRUE;
	clawt_call_phone_pick_up(f->phone, f->daemon.call, f->daemon.token);
	clawt_test_call_wait(f->devices->opening != NULL);
	clawt_call_phone_hang_up(f->phone, NULL);
	g_assert_cmpuint(f->devices->left, ==, 0);
	g_task_return_boolean(f->devices->opening, TRUE);
	g_clear_object(&f->devices->opening);
	clawt_test_call_wait(f->devices->left == 1);
	g_assert_cmpuint(f->connected, ==, 0);
}

static void
test_wrong_token(Fixture *f, gconstpointer data)
{
	(void)data;
	clawt_call_phone_pick_up(f->phone, f->daemon.call, "wrong");
	clawt_test_call_wait(f->over == 1);
	g_assert_cmpuint(f->connected, ==, 0);
	g_assert_cmpuint(f->devices->left, ==, 0);
}

#define ADD(name, function) \
	g_test_add("/call-phone/" name, Fixture, NULL, setup, function, teardown)
#define ADD_REAL(name, function) \
	g_test_add("/call-phone/" name, Fixture, "engine", setup, function, \
	           teardown)

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);

	ADD("both-ways", test_both_ways);
	ADD("muted", test_muted);
	ADD_REAL("hang-up", test_hang_up);
	ADD("ended-there", test_ended_there);
	ADD_REAL("no-microphone", test_no_microphone);
	ADD("mouth", test_mouth);
	ADD("pictures", test_pictures);
	ADD("microphone-stops", test_microphone_stops);
	ADD("too-late", test_too_late);
	ADD("wrong-token", test_wrong_token);
	return g_test_run();
}
