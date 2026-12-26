/*
 * test-call-media.c - A call's media: the format, the line, the transport
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include <sys/socket.h>

#include "clawt-test-util.h"
#include "clawt-test-call.h"

static void
push_bytes(ClawtCallMediaReader *reader, GBytes *frame)
{
	gsize length = 0;
	gconstpointer data = g_bytes_get_data(frame, &length);

	clawt_call_media_reader_push(reader, data, length);
	g_bytes_unref(frame);
}

/* ── The format ──────────────────────────────────────────────────── */

/* Every frame comes out whole, however the bytes were cut up. */
static void
test_format_split(void)
{
	static const guint8 jpeg[] = { 0xff, 0xd8, 0xff, 0xe0, 1, 2, 3 };
	g_autoptr(GBytes) pcm = clawt_test_call_sound("hello", 0, 0);
	g_autoptr(GBytes) picture = g_bytes_new_static(jpeg, sizeof jpeg);
	g_autoptr(GByteArray) all = g_byte_array_new();
	GBytes *frames[5];
	gsize step;
	guint i;

	frames[0] = clawt_call_media_sound(7, 24000, pcm);
	frames[1] = clawt_call_media_frame(CLAWT_CALL_MEDIA_FLUSH, NULL, 0);
	frames[2] = clawt_call_media_picture(CLAWT_CALL_PICTURE_SCREEN, picture);
	frames[3] = clawt_call_media_picture(CLAWT_CALL_PICTURE_CAMERA, NULL);
	frames[4] = clawt_call_media_played(G_MAXUINT32);
	for (i = 0; i < G_N_ELEMENTS(frames); i++) {
		g_byte_array_append(all, g_bytes_get_data(frames[i], NULL),
		                    (guint)g_bytes_get_size(frames[i]));
		g_bytes_unref(frames[i]);
	}

	for (step = 1; step <= all->len; step += step < 40 ? 1 : 97) {
		ClawtCallMediaReader *reader = clawt_call_media_reader_new();
		GString *seen = g_string_new(NULL);
		gsize at;

		for (at = 0; at < all->len; at += step) {
			ClawtCallMediaKind kind;
			GBytes *payload = NULL;
			GError *error = NULL;

			clawt_call_media_reader_push(reader, all->data + at,
			                             MIN(step, all->len - at));
			while (clawt_call_media_reader_next(reader, &kind, &payload,
			                                    &error)) {
				g_autoptr(GBytes) held = NULL;
				ClawtCallPicture source;
				guint32 number = 0;
				guint32 rate = 0;

				if (kind == CLAWT_CALL_MEDIA_SOUND) {
					g_assert_true(clawt_call_media_parse_sound(payload,
						&number, &rate, &held));
					g_assert_true(g_bytes_equal(held, pcm));
					g_string_append_printf(seen, "sound %u %u,", number,
					                       rate);
				} else if (kind == CLAWT_CALL_MEDIA_PLAYED) {
					g_assert_true(clawt_call_media_parse_played(payload,
						&number));
					g_string_append_printf(seen, "played %u,", number);
				} else if (kind == CLAWT_CALL_MEDIA_PICTURE) {
					g_assert_true(clawt_call_media_parse_picture(payload,
						&source, &held));
					g_assert_true(held == NULL ||
					              g_bytes_equal(held, picture));
					g_string_append_printf(seen, "picture %d %s,", source,
					                       held != NULL ? "on" : "off");
				} else {
					g_string_append(seen, "flush,");
				}
				g_clear_pointer(&payload, g_bytes_unref);
			}
			g_assert_no_error(error);
		}
		g_assert_cmpstr(seen->str, ==, "sound 7 24000,flush,picture 2 on,"
		                "picture 1 off,played 4294967295,");
		g_string_free(seen, TRUE);
		clawt_call_media_reader_free(reader);
	}
}

/* Refused from the header, before a byte of it is waited for. */
static void
test_format_oversized(void)
{
	static const struct {
		guint8       head[8];
		const gchar *says;
	} cases[] = {
		{ { 2, 0, 0, 0, 0x00, 0x01, 0x00, 0x01 }, "over the limit" },
		{ { 5, 0, 0, 0, 0x00, 0x20, 0x00, 0x01 }, "over the limit" },
		{ { 99, 0, 0, 0, 0xff, 0xff, 0xff, 0xff }, "over the limit" },
		{ { '{', '"', 'k', 'i', 'n', 'd', '"', ':' }, "over the limit" },
		{ { 0, 0, 0, 0, 0, 0, 0, 1 }, "not call media" },
		{ { 2, 1, 0, 0, 0, 0, 0, 1 }, "not call media" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		ClawtCallMediaReader *reader = clawt_call_media_reader_new();
		g_autoptr(GBytes) payload = NULL;
		g_autoptr(GError) error = NULL;
		ClawtCallMediaKind kind;

		clawt_call_media_reader_push(reader, cases[i].head, 8);
		g_assert_false(clawt_call_media_reader_next(reader, &kind, &payload,
		                                            &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
		g_assert_nonnull(strstr(error->message, cases[i].says));
		g_clear_error(&error);

		/* And for good: what follows is not a frame's beginning. */
		push_bytes(reader, clawt_call_media_played(1));
		g_assert_false(clawt_call_media_reader_next(reader, &kind, &payload,
		                                            &error));
		clawt_call_media_reader_free(reader);
	}
}

/* A kind from a later clawtilla is passed over, wherever it is cut. */
static void
test_format_unknown(void)
{
	g_autofree guint8 *junk = g_malloc0(5000);
	g_autoptr(GBytes) later = clawt_call_media_frame(42, junk, 5000);
	gsize length = 0;
	const guint8 *data = g_bytes_get_data(later, &length);
	gsize cut;

	for (cut = 8; cut <= length; cut += 416) {
		ClawtCallMediaReader *reader = clawt_call_media_reader_new();
		g_autoptr(GBytes) payload = NULL;
		g_autoptr(GError) error = NULL;
		ClawtCallMediaKind kind;

		clawt_call_media_reader_push(reader, data, cut);
		g_assert_false(clawt_call_media_reader_next(reader, &kind, &payload,
		                                            &error) &&
		               cut < length);
		clawt_call_media_reader_push(reader, data + cut, length - cut);
		push_bytes(reader, clawt_call_media_played(3));
		g_assert_true(clawt_call_media_reader_next(reader, &kind, &payload,
		                                           &error));
		g_assert_no_error(error);
		g_assert_cmpint(kind, ==, CLAWT_CALL_MEDIA_PLAYED);
		clawt_call_media_reader_free(reader);
	}
}

static void
test_format_payloads(void)
{
	static const guint8 odd[] = { 0, 0, 0, 1, 0, 0, 0x3e, 0x80, 9 };
	static const guint8 fast[] = { 0, 0, 0, 1, 0, 1, 0, 0, 9, 9 };
	static const guint8 png[] = { 1, 0, 0, 0, 0x89, 'P', 'N', 'G' };
	static const guint8 where[] = { 3, 0, 0, 0, 0xff, 0xd8, 0xff, 0xe0 };
	static const guint8 list[] = "[1]";
	g_autoptr(GBytes) held = NULL;
	ClawtCallPicture source;
	guint32 number;
	guint32 rate;
	GBytes *bytes;

#define REFUSED(data, call) G_STMT_START { \
	bytes = g_bytes_new_static(data, sizeof data); \
	g_assert_false(call); \
	g_bytes_unref(bytes); } G_STMT_END

	REFUSED(odd, clawt_call_media_parse_sound(bytes, &number, &rate, &held));
	REFUSED(fast, clawt_call_media_parse_sound(bytes, &number, &rate, &held));
	REFUSED(odd, clawt_call_media_parse_played(bytes, &number));
	REFUSED(png, clawt_call_media_parse_picture(bytes, &source, &held));
	REFUSED(where, clawt_call_media_parse_picture(bytes, &source, &held));
	REFUSED(list, clawt_call_media_parse_json(bytes) != NULL);
#undef REFUSED
	g_assert_null(held);
}

/* ── The line ────────────────────────────────────────────────────── */

static void
test_line_goodbye(void)
{
	g_autoptr(GIOStream) one = NULL;
	g_autoptr(GIOStream) two = NULL;
	TestCaller *a;
	TestCaller *b;

	clawt_test_call_pair(&one, &two);
	a = clawt_test_caller_new(one);
	b = clawt_test_caller_new(two);

	clawt_test_caller_say(a, "before");
	clawt_call_line_close(a->line, "that was all");
	clawt_call_line_close(a->line, "again");
	g_assert_false(clawt_call_line_is_open(a->line));
	g_assert_false(clawt_call_line_send(a->line, clawt_call_media_played(1)));

	clawt_test_call_wait(b->closed != NULL && a->closed != NULL);
	g_assert_cmpstr(b->closed, ==, "that was all");
	g_assert_cmpstr(a->closed, ==, "that was all");

	clawt_test_caller_free(a);
	clawt_test_caller_free(b);
}

/* An end that vanishes, and one that talks nonsense. */
static void
test_line_broken(void)
{
	g_autoptr(GIOStream) one = NULL;
	g_autoptr(GIOStream) two = NULL;
	g_autoptr(GIOStream) three = NULL;
	g_autoptr(GIOStream) four = NULL;
	TestCaller *a;
	TestCaller *b;

	clawt_test_call_pair(&one, &two);
	a = clawt_test_caller_new(one);
	g_io_stream_close(two, NULL, NULL);
	clawt_test_call_wait(a->closed != NULL);
	g_assert_cmpstr(a->closed, ==, "the connection was closed");

	clawt_test_call_pair(&three, &four);
	b = clawt_test_caller_new(three);
	g_assert_true(g_output_stream_write_all(
		g_io_stream_get_output_stream(four), "GET / HTTP/1.1\r\n", 16, NULL,
		NULL, NULL));
	clawt_test_call_wait(b->closed != NULL);
	g_assert_nonnull(strstr(b->closed, "over the limit"));

	clawt_test_caller_free(a);
	clawt_test_caller_free(b);
}

/* Nobody reads the far end: the near one gives up instead of growing. */
static void
test_line_slow_reader(void)
{
	g_autoptr(GIOStream) one = NULL;
	g_autoptr(GIOStream) two = NULL;
	g_autofree guint8 *block = g_malloc0(CLAWT_CALL_MEDIA_MAX_OTHER);
	TestCaller *a;
	guint sent = 0;

	clawt_test_call_pair(&one, &two);
	a = clawt_test_caller_new(one);
	while (clawt_call_line_send(a->line, clawt_call_media_frame(
	       CLAWT_CALL_MEDIA_SOUND, block, CLAWT_CALL_MEDIA_MAX_OTHER))) {
		g_main_context_iteration(NULL, FALSE);
		g_assert_cmpuint(++sent, <, 400);
	}
	g_assert_cmpstr(a->closed, ==, "the other end has stopped listening");
	clawt_test_caller_free(a);
}

/* ── The transport ───────────────────────────────────────────────── */

typedef struct {
	ClawtCallTransport *transport;
	TestCaller         *caller;
	GString            *said;
	GPtrArray          *events;
	guint               done;
	GError             *failed;
} Fixture;

static void
on_joined(AiAudioTransport *transport, const gchar *speaker,
          const gchar *name, gpointer data)
{
	(void)transport;
	(void)name;
	g_ptr_array_add(((Fixture *)data)->events, g_strconcat("joined ", speaker,
	                                                       NULL));
}

static void
on_left(AiAudioTransport *transport, const gchar *speaker, gpointer data)
{
	(void)transport;
	g_ptr_array_add(((Fixture *)data)->events, g_strconcat("left ", speaker,
	                                                       NULL));
}

static void
on_audio(AiAudioTransport *transport, const gchar *speaker, GBytes *pcm,
         gpointer data)
{
	(void)transport;
	g_assert_cmpstr(speaker, ==, CLAWT_CALL_TRANSPORT_CALLER);
	/* Never from somebody who has not joined. */
	g_assert_cmpuint(((Fixture *)data)->events->len, >, 0);
	clawt_test_call_read(((Fixture *)data)->said, pcm);
}

static void
on_write(GObject *source, GAsyncResult *result, gpointer data)
{
	Fixture *fixture = data;

	g_clear_error(&fixture->failed);
	if (ai_audio_transport_write_pcm_finish(AI_AUDIO_TRANSPORT(source), result,
	                                        &fixture->failed))
		fixture->done++;
}

static void
fixture_setup(Fixture *fixture, gconstpointer data)
{
	g_autoptr(GIOStream) one = NULL;
	g_autoptr(GIOStream) two = NULL;
	g_autoptr(ClawtCallLine) line = NULL;

	(void)data;
	clawt_test_call_pair(&one, &two);
	line = clawt_call_line_new(one);
	fixture->said = g_string_new(NULL);
	fixture->events = g_ptr_array_new_with_free_func(g_free);
	fixture->transport = clawt_call_transport_new(line);
	fixture->caller = clawt_test_caller_new(two);
	g_signal_connect(fixture->transport, "participant-joined",
	                 G_CALLBACK(on_joined), fixture);
	g_signal_connect(fixture->transport, "participant-left",
	                 G_CALLBACK(on_left), fixture);
	g_signal_connect(fixture->transport, "audio", G_CALLBACK(on_audio),
	                 fixture);
	ai_audio_transport_join_async(AI_AUDIO_TRANSPORT(fixture->transport), "",
	                              "", NULL, NULL, NULL);
	clawt_test_call_wait(fixture->caller->rate == 16000);
}

static void
fixture_teardown(Fixture *fixture, gconstpointer data)
{
	(void)data;
	g_signal_handlers_disconnect_by_data(fixture->transport, fixture);
	g_clear_object(&fixture->transport);
	clawt_test_caller_free(fixture->caller);
	g_string_free(fixture->said, TRUE);
	g_ptr_array_unref(fixture->events);
	g_clear_error(&fixture->failed);
	clawt_test_call_settle(20);
}

static void
write_sound(Fixture *fixture, const gchar *text, guint ms, guint rate)
{
	g_autoptr(GBytes) pcm = clawt_test_call_sound(text, ms, 0);

	ai_audio_transport_write_pcm_async(AI_AUDIO_TRANSPORT(fixture->transport),
	                                   pcm, rate, NULL, on_write, fixture);
}

/* Both ways, and a write is over when it has been heard, not when sent. */
static void
test_transport_both_ways(Fixture *fixture, gconstpointer data)
{
	(void)data;

	clawt_test_caller_say(fixture->caller, "good morning");
	clawt_test_call_wait(g_str_equal(fixture->said->str, "good morning"));

	fixture->caller->deaf = TRUE;
	write_sound(fixture, "one", 250, 16000);
	write_sound(fixture, "two", 100, 16000);
	clawt_test_call_wait(fixture->caller->sounds == 4);
	clawt_test_call_settle(30);
	g_assert_cmpuint(fixture->done, ==, 0);

	/* The first is three pieces; two of them are not the whole of it. */
	clawt_call_line_send(fixture->caller->line, clawt_call_media_played(2));
	/* And nobody has heard what was never sent. */
	clawt_call_line_send(fixture->caller->line, clawt_call_media_played(900));
	clawt_test_call_settle(30);
	g_assert_cmpuint(fixture->done, ==, 0);
	clawt_call_line_send(fixture->caller->line, clawt_call_media_played(3));
	clawt_test_call_wait(fixture->done == 1);
	clawt_test_call_settle(30);
	g_assert_cmpuint(fixture->done, ==, 1);
	clawt_call_line_send(fixture->caller->line, clawt_call_media_played(4));
	clawt_test_call_wait(fixture->done == 2);
}

static void
test_transport_flush(Fixture *fixture, gconstpointer data)
{
	(void)data;

	/* Nothing to forget is nothing to say. */
	ai_audio_transport_flush(AI_AUDIO_TRANSPORT(fixture->transport));
	fixture->caller->deaf = TRUE;
	write_sound(fixture, "never mind", 300, 16000);
	clawt_test_call_wait(fixture->caller->sounds == 3);
	ai_audio_transport_flush(AI_AUDIO_TRANSPORT(fixture->transport));
	clawt_test_call_wait(fixture->failed != NULL);
	g_assert_error(fixture->failed, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	clawt_test_call_wait(fixture->caller->flushes == 1);

	/* What was forgotten is not heard late, either. */
	write_sound(fixture, "this", 100, 16000);
	clawt_call_line_send(fixture->caller->line, clawt_call_media_played(3));
	clawt_test_call_settle(30);
	g_assert_cmpuint(fixture->done, ==, 0);
	clawt_call_line_send(fixture->caller->line, clawt_call_media_played(4));
	clawt_test_call_wait(fixture->done == 1);
	g_assert_cmpuint(fixture->caller->flushes, ==, 1);
}

static void
test_transport_refusals(Fixture *fixture, gconstpointer data)
{
	static const guint rates[] = { 4000, 96000 };
	g_autoptr(GBytes) odd = g_bytes_new_static("abc", 3);
	guint i;

	(void)data;

	for (i = 0; i < G_N_ELEMENTS(rates); i++) {
		write_sound(fixture, "x", 10, rates[i]);
		clawt_test_call_wait(fixture->failed != NULL);
		g_assert_error(fixture->failed, G_IO_ERROR,
		               G_IO_ERROR_INVALID_ARGUMENT);
		g_clear_error(&fixture->failed);
	}
	ai_audio_transport_write_pcm_async(AI_AUDIO_TRANSPORT(fixture->transport),
	                                   odd, 16000, NULL, on_write, fixture);
	clawt_test_call_wait(fixture->failed != NULL);
	g_assert_error(fixture->failed, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
	g_assert_cmpuint(fixture->caller->sounds, ==, 0);
}

/* The caller hangs up with something still to be heard. */
static void
test_transport_left(Fixture *fixture, gconstpointer data)
{
	(void)data;

	fixture->caller->deaf = TRUE;
	write_sound(fixture, "are you there", 100, 16000);
	clawt_test_call_wait(fixture->caller->sounds == 1);
	clawt_call_line_close(fixture->caller->line, "bye");
	clawt_test_call_wait(fixture->failed != NULL);
	g_assert_error(fixture->failed, G_IO_ERROR, G_IO_ERROR_CLOSED);
	g_assert_cmpstr(g_ptr_array_index(fixture->events, 0), ==,
	                "joined caller");
	clawt_test_call_wait(fixture->events->len == 2);
	g_assert_cmpstr(g_ptr_array_index(fixture->events, 1), ==, "left caller");

	g_clear_error(&fixture->failed);
	write_sound(fixture, "hello", 100, 16000);
	clawt_test_call_wait(fixture->failed != NULL);
	g_assert_error(fixture->failed, G_IO_ERROR, G_IO_ERROR_CLOSED);
}

/* A caller's end that takes sound for ever and plays none of it. */
static void
test_transport_stall(Fixture *fixture, gconstpointer data)
{
	(void)data;

	clawt_call_transport_set_stall_ms(fixture->transport, 60);
	/* Silence with nothing to play is only silence. */
	clawt_test_call_settle(120);
	g_assert_null(fixture->caller->closed);
	fixture->caller->deaf = TRUE;
	write_sound(fixture, "hello", 100, 16000);
	clawt_test_call_wait(fixture->caller->closed != NULL);
	g_assert_cmpstr(fixture->caller->closed, ==,
	                "the caller's end stopped playing");
}

static void
test_transport_wrong_rate(Fixture *fixture, gconstpointer data)
{
	g_autoptr(GBytes) pcm = clawt_test_call_sound("fast", 20, 0);

	(void)data;

	clawt_call_line_send(fixture->caller->line,
	                     clawt_call_media_sound(1, 48000, pcm));
	clawt_test_call_wait(fixture->caller->closed != NULL);
	g_assert_nonnull(strstr(fixture->caller->closed, "16000 Hz"));
	g_assert_cmpstr(fixture->said->str, ==, "");
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/call-media/format/split", test_format_split);
	g_test_add_func("/call-media/format/oversized", test_format_oversized);
	g_test_add_func("/call-media/format/unknown", test_format_unknown);
	g_test_add_func("/call-media/format/payloads", test_format_payloads);
	g_test_add_func("/call-media/line/goodbye", test_line_goodbye);
	g_test_add_func("/call-media/line/broken", test_line_broken);
	g_test_add_func("/call-media/line/slow-reader", test_line_slow_reader);
#define TRANSPORT(name, function) \
	g_test_add("/call-media/transport/" name, Fixture, NULL, fixture_setup, \
	           function, fixture_teardown)
	TRANSPORT("both-ways", test_transport_both_ways);
	TRANSPORT("flush", test_transport_flush);
	TRANSPORT("refusals", test_transport_refusals);
	TRANSPORT("left", test_transport_left);
	TRANSPORT("stall", test_transport_stall);
	TRANSPORT("wrong-rate", test_transport_wrong_rate);
#undef TRANSPORT

	return g_test_run();
}
