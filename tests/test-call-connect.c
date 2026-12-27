/*
 * test-call-connect.c - A call's connections: the caller's to the daemon,
 * and the daemon's to clawtilla-call
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawt-test-util.h"
#include "clawt-test-call.h"

typedef struct {
	gchar           *directory;
	gchar           *socket;
	ClawtIpcServer  *server;
	ClawtClient     *client;
	ClawtCall       *call;
	ClawtCallEngine *engine;     /* or none, for the real helper */
	GSubprocess     *helper;
	GPtrArray       *took;       /* JsonObject */
	guint            changes;
	guint            endings;
	gchar           *ended;
	TestCaller      *caller;
} Fixture;

typedef struct {
	GIOStream *stream;
	GBytes    *first;
	GError    *error;
	gboolean   done;
} Opened;

static gboolean
on_media(ClawtIpcServer *server, JsonObject *payload, GIOStream *stream,
         GSocketConnection *connection, const gchar *answer,
         gpointer user_data, GError **error)
{
	Fixture *fixture = user_data;

	(void)server;
	return clawt_call_take_media(fixture->call,
		payload != NULL ? json_object_get_string_member_with_default(payload,
			"token", NULL) : NULL, stream, connection, answer, error);
}

static void
on_note(ClawtCall *call, JsonObject *note, GPtrArray *pictures,
        gpointer user_data)
{
	(void)call;
	(void)pictures;
	g_ptr_array_add(((Fixture *)user_data)->took, json_object_ref(note));
}

static void
on_changed(ClawtCall *call, gpointer user_data)
{
	(void)call;
	((Fixture *)user_data)->changes++;
}

static void
on_ended(ClawtCall *call, const gchar *reason, gpointer user_data)
{
	Fixture *fixture = user_data;

	(void)call;
	fixture->endings++;
	g_free(fixture->ended);
	fixture->ended = g_strdup(reason);
}

static JsonObject *
from_json(const gchar *text)
{
	g_autoptr(GBytes) bytes = g_bytes_new_static(text, strlen(text));

	return clawt_call_media_parse_json(bytes);
}

/* A server, a client of it, and a call that has not begun. */
static void
fixture_setup(Fixture *fixture, gconstpointer data)
{
	g_autoptr(GError) error = NULL;

	(void)data;
	fixture->directory = g_dir_make_tmp("clawt-call-XXXXXX", &error);
	g_assert_no_error(error);
	fixture->socket = g_build_filename(fixture->directory, "ipc.sock", NULL);
	fixture->took = g_ptr_array_new_with_free_func(
		(GDestroyNotify)json_object_unref);
	fixture->server = clawt_ipc_server_new(fixture->socket);
	clawt_ipc_server_set_media_handler(fixture->server, on_media, fixture);
	g_assert_true(clawt_ipc_server_start(fixture->server, &error));
	g_assert_no_error(error);
	fixture->client = clawt_client_new(fixture->socket);

	fixture->call = clawt_call_new("call-1", "chief", "session:chief:c1", 7);
	g_signal_connect(fixture->call, "note", G_CALLBACK(on_note), fixture);
	g_signal_connect(fixture->call, "changed", G_CALLBACK(on_changed),
	                 fixture);
	g_signal_connect(fixture->call, "ended", G_CALLBACK(on_ended), fixture);
}

/* Begins it with an engine in this process. */
static void
begin(Fixture *fixture, guint join_seconds, guint max_seconds)
{
	g_autoptr(GIOStream) notes = NULL;
	g_autoptr(GIOStream) notes_helper = NULL;
	g_autoptr(GIOStream) media = NULL;
	g_autoptr(GIOStream) media_helper = NULL;
	g_autoptr(JsonObject) how = from_json("{\"kind\":\"begin\"}");

	clawt_test_call_pair(&notes, &notes_helper);
	clawt_test_call_pair(&media, &media_helper);
	fixture->engine = clawt_test_call_engine(notes_helper, media_helper);
	clawt_call_begin(fixture->call, notes, G_SOCKET_CONNECTION(media), NULL,
	                 how, join_seconds, max_seconds);
}

static void
on_opened(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Opened *opened = user_data;

	opened->stream = clawt_client_open_media_finish(CLAWT_CLIENT(source),
		result, &opened->first, &opened->error);
	opened->done = TRUE;
}

/* Opens the caller's connection with @token. */
static void
open_media(Fixture *fixture, const gchar *token, Opened *opened)
{
	clawt_client_open_media_async(fixture->client, "call-1", token, NULL,
	                              on_opened, opened);
	clawt_test_call_wait(opened->done);
}

static void
opened_clear(Opened *opened)
{
	if (opened->stream != NULL)
		g_io_stream_close(opened->stream, NULL, NULL);
	g_clear_object(&opened->stream);
	g_clear_pointer(&opened->first, g_bytes_unref);
	g_clear_error(&opened->error);
}

/* The caller joins, as a client would. */
static void
join(Fixture *fixture)
{
	g_autofree gchar *token =
		g_strdup(clawt_call_get_token(fixture->call));
	Opened opened = { 0 };

	open_media(fixture, token, &opened);
	g_assert_no_error(opened.error);
	fixture->caller = g_new0(TestCaller, 1);
	fixture->caller->heard = g_string_new(NULL);
	fixture->caller->line = clawt_call_line_new(opened.stream);
	g_signal_connect(fixture->caller->line, "frame",
	                 G_CALLBACK(clawt_test_caller_frame), fixture->caller);
	g_signal_connect(fixture->caller->line, "closed",
	                 G_CALLBACK(clawt_test_caller_closed), fixture->caller);
	clawt_call_line_start(fixture->caller->line, opened.first);
	g_clear_object(&opened.stream);
	g_clear_pointer(&opened.first, g_bytes_unref);
}

static void
fixture_teardown(Fixture *fixture, gconstpointer data)
{
	(void)data;
	g_signal_handlers_disconnect_by_data(fixture->call, fixture);
	clawt_call_end(fixture->call, "done");
	clawt_call_kill(fixture->call);
	g_clear_object(&fixture->call);
	g_clear_object(&fixture->engine);
	g_clear_object(&fixture->helper);
	g_clear_pointer(&fixture->caller, clawt_test_caller_free);
	g_clear_object(&fixture->client);
	clawt_ipc_server_stop(fixture->server);
	g_clear_object(&fixture->server);
	g_ptr_array_unref(fixture->took);
	g_free(fixture->ended);
	clawt_test_call_settle(30);
	clawt_test_remove_tree(fixture->directory);
	g_free(fixture->directory);
	g_free(fixture->socket);
}

static JsonObject *
took(Fixture *fixture, const gchar *kind)
{
	guint i;

	for (i = 0; i < fixture->took->len; i++) {
		JsonObject *note = g_ptr_array_index(fixture->took, i);

		if (g_str_equal(json_object_get_string_member(note, "kind"), kind))
			return note;
	}
	return NULL;
}

/* Words go all the way in, and the answer all the way back. */
static void
test_talk(Fixture *fixture, gconstpointer data)
{
	gint64 turn;

	(void)data;
	begin(fixture, 20, 0);
	g_assert_cmpint(clawt_call_get_state(fixture->call), ==,
	                CLAWT_CALL_STATE_STARTING);
	join(fixture);
	clawt_test_call_wait(clawt_call_get_state(fixture->call) ==
	                     CLAWT_CALL_STATE_LIVE);
	g_assert_cmpint(clawt_call_get_started_at(fixture->call), >, 0);
	g_assert_cmpuint(fixture->changes, >, 0);
	/* What came right behind the answer was not lost. */
	clawt_test_call_wait(fixture->caller->rate == 16000);

	clawt_test_caller_say(fixture->caller, "hello");
	clawt_test_call_wait(took(fixture, "ask") != NULL);
	g_assert_cmpstr(json_object_get_string_member(took(fixture, "ask"),
	                "text"), ==, "hello");
	turn = json_object_get_int_member(took(fixture, "ask"), "turn");
	{
		g_autofree gchar *text = g_strdup_printf("{\"kind\":\"text\","
			"\"turn\":%" G_GINT64_FORMAT ",\"text\":\"Good morning.\"}", turn);
		g_autofree gchar *over = g_strdup_printf("{\"kind\":\"finished\","
			"\"turn\":%" G_GINT64_FORMAT "}", turn);

		clawt_call_send(fixture->call, from_json(text));
		clawt_call_send(fixture->call, from_json(over));
	}
	clawt_test_call_wait(strstr(fixture->caller->heard->str,
	                            "Good morning.") != NULL);

	/* Both ends hear why it is over, and it is over once. */
	clawt_call_end(fixture->call, "you hung up");
	clawt_call_end(fixture->call, "again");
	clawt_test_call_wait(fixture->caller->closed != NULL);
	g_assert_cmpstr(fixture->caller->closed, ==, "you hung up");
	g_assert_cmpstr(fixture->ended, ==, "you hung up");
	g_assert_cmpuint(fixture->endings, ==, 1);
	g_assert_cmpstr(clawt_call_get_reason(fixture->call), ==, "you hung up");
}

/* A wrong token takes nothing from the right one, which works once. */
static void
test_token(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *token =
		g_strdup(clawt_call_get_token(fixture->call));
	Opened wrong = { 0 };
	Opened again = { 0 };

	(void)data;
	g_assert_cmpuint(strlen(token), >=, 32);
	begin(fixture, 20, 0);
	open_media(fixture, "0123456789abcdef0123456789abcdef", &wrong);
	g_assert_error(wrong.error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
	g_assert_null(wrong.stream);
	g_assert_null(strstr(wrong.error->message, token));

	join(fixture);
	g_assert_null(clawt_call_get_token(fixture->call));
	open_media(fixture, token, &again);
	g_assert_error(again.error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
	/* and the caller who was there first still is */
	clawt_test_call_wait(fixture->caller->rate == 16000);
	g_assert_cmpuint(fixture->endings, ==, 0);
	opened_clear(&wrong);
	opened_clear(&again);
}

/* The token of a call that is over opens nothing. */
static void
test_token_after(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *token =
		g_strdup(clawt_call_get_token(fixture->call));
	Opened late = { 0 };

	(void)data;
	begin(fixture, 20, 0);
	clawt_call_end(fixture->call, "over");
	open_media(fixture, token, &late);
	g_assert_error(late.error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
	opened_clear(&late);
}

static void
on_got(GObject *source, GAsyncResult *result, gpointer user_data)
{
	*(gssize *)user_data = g_input_stream_read_finish(
		G_INPUT_STREAM(source), result, NULL);
}

/* Media, or a second frame, before the answer: this is not a client. */
static void
test_not_alone(Fixture *fixture, gconstpointer data)
{
	g_autoptr(GSocketClient) socket_client = g_socket_client_new();
	g_autoptr(GSocketAddress) address =
		g_unix_socket_address_new(fixture->socket);
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *lines = NULL;
	gchar buffer[2048] = { 0 };
	gssize got = -2;

	(void)data;
	begin(fixture, 20, 0);
	connection = g_socket_client_connect(socket_client,
		G_SOCKET_CONNECTABLE(address), NULL, &error);
	g_assert_no_error(error);
	lines = g_strdup_printf("{\"v\":1,\"id\":\"1\",\"kind\":\"call.media\","
		"\"payload\":{\"token\":\"%s\"}}\n{\"v\":1,\"id\":\"2\","
		"\"kind\":\"agent.list\"}\n", clawt_call_get_token(fixture->call));
	g_assert_true(g_output_stream_write_all(g_io_stream_get_output_stream(
		G_IO_STREAM(connection)), lines, strlen(lines), NULL, NULL, &error));
	g_input_stream_read_async(g_io_stream_get_input_stream(
		G_IO_STREAM(connection)), buffer, sizeof buffer - 1,
		G_PRIORITY_DEFAULT, NULL, on_got, &got);
	clawt_test_call_wait(got != -2);
	g_assert_cmpint(got, >, 0);
	g_assert_nonnull(strstr(buffer, "connection of its own"));
	/* The second frame is not answered: the connection is closed. */
	g_assert_null(strstr(buffer, "\"2\""));
	got = -2;
	g_input_stream_read_async(g_io_stream_get_input_stream(
		G_IO_STREAM(connection)), buffer, sizeof buffer - 1,
		G_PRIORITY_DEFAULT, NULL, on_got, &got);
	clawt_test_call_wait(got != -2);
	g_assert_cmpint(got, <=, 0);
	/* and the token was not spent on it */
	g_assert_nonnull(clawt_call_get_token(fixture->call));
}

static void
test_no_calls_here(Fixture *fixture, gconstpointer data)
{
	Opened opened = { 0 };

	(void)data;
	clawt_ipc_server_set_media_handler(fixture->server, NULL, NULL);
	open_media(fixture, "anything", &opened);
	g_assert_error(opened.error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED);
	opened_clear(&opened);
}

static void
test_nobody_came(Fixture *fixture, gconstpointer data)
{
	(void)data;
	begin(fixture, 1, 0);
	clawt_test_call_wait(fixture->ended != NULL);
	g_assert_cmpstr(fixture->ended, ==, "the caller's sound never connected");
}

static void
test_time_limit(Fixture *fixture, gconstpointer data)
{
	(void)data;
	begin(fixture, 20, 1);
	join(fixture);
	clawt_test_call_wait(fixture->caller->closed != NULL);
	g_assert_nonnull(strstr(fixture->ended, "calls.max_minutes"));
	g_assert_nonnull(strstr(fixture->caller->closed, "calls.max_minutes"));
	g_assert_cmpuint(fixture->endings, ==, 1);
}

/* The caller's client is gone: nobody is left to talk to. */
static void
test_caller_leaves(Fixture *fixture, gconstpointer data)
{
	(void)data;
	begin(fixture, 20, 0);
	join(fixture);
	clawt_test_call_wait(fixture->caller->rate == 16000);
	clawt_call_line_close(fixture->caller->line, "bye");
	clawt_test_call_wait(fixture->ended != NULL);
	g_assert_cmpuint(fixture->endings, ==, 1);
}

static gboolean
on_tick(gpointer user_data)
{
	(*(guint *)user_data)++;
	return G_SOURCE_CONTINUE;
}

/*
 * A caller who stops reading: their connection fills up, the daemon's loop
 * does not notice, and the call can still be ended and let go of.
 */
static void
test_slow_caller(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *token =
		g_strdup(clawt_call_get_token(fixture->call));
	g_autoptr(GIOStream) notes = NULL;
	g_autoptr(GIOStream) notes_helper = NULL;
	g_autoptr(GIOStream) media = NULL;
	g_autoptr(GIOStream) media_helper = NULL;
	g_autoptr(JsonObject) how = from_json("{\"kind\":\"begin\"}");
	g_autoptr(GBytes) lot = NULL;
	Opened opened = { 0 };
	gint64 before;
	guint ticks = 0;
	guint timer;

	(void)data;
	clawt_test_call_pair(&notes, &notes_helper);
	clawt_test_call_pair(&media, &media_helper);
	clawt_call_begin(fixture->call, notes, G_SOCKET_CONNECTION(media), NULL,
	                 how, 20, 0);
	open_media(fixture, token, &opened);
	g_assert_no_error(opened.error);

	/* As much as nobody will take. */
	lot = g_bytes_new_take(g_malloc0(8 * 1024 * 1024), 8 * 1024 * 1024);
	g_output_stream_write_bytes_async(g_io_stream_get_output_stream(
		media_helper), lot, G_PRIORITY_DEFAULT, NULL, NULL, NULL);
	timer = g_timeout_add(10, on_tick, &ticks);
	clawt_test_call_settle(400);
	g_source_remove(timer);
	g_assert_cmpuint(ticks, >=, 10);

	before = g_get_monotonic_time();
	clawt_call_end(fixture->call, "enough");
	clawt_call_kill(fixture->call);
	/* A thread that waited for the caller would hold this for ever. */
	g_assert_cmpint(g_get_monotonic_time() - before, <, 5 * G_USEC_PER_SEC);
	opened_clear(&opened);
}

/* ── The real program ────────────────────────────────────────────── */

static void
start_helper(Fixture *fixture, const gchar *how_text)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *program = clawt_call_helper_find();
	g_autoptr(GSocketConnection) notes = NULL;
	g_autoptr(GSocketConnection) media = NULL;
	g_autoptr(JsonObject) how = from_json(how_text);

	g_assert_nonnull(program);
	fixture->helper = clawt_call_helper_start(program, &notes, &media,
	                                          &error);
	g_assert_no_error(error);
	clawt_call_begin(fixture->call, G_IO_STREAM(notes), media,
	                 fixture->helper, how, 20, 0);
}

static void
on_gone(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
	*(gboolean *)user_data = TRUE;
}

/* Services nothing is asked of until somebody speaks. */
#define SERVICES "{\"kind\":\"begin\"," \
	"\"hear\":{\"service\":\"openai\",\"url\":\"http://127.0.0.1:9/v1\"}," \
	"\"speak\":{\"service\":\"openai\",\"url\":\"http://127.0.0.1:9/v1\"}}"

/* It carries a call, says goodbye and goes, by itself. */
static void
test_helper_runs(Fixture *fixture, gconstpointer data)
{
	gboolean gone = FALSE;

	(void)data;
	start_helper(fixture, SERVICES);
	g_subprocess_wait_async(fixture->helper, NULL, on_gone, &gone);
	join(fixture);
	clawt_test_call_wait(clawt_call_get_state(fixture->call) ==
	                     CLAWT_CALL_STATE_LIVE &&
	                     fixture->caller->rate == 16000);
	clawt_call_end(fixture->call, "you hung up");
	clawt_test_call_wait(gone && fixture->caller->closed != NULL);
	g_assert_cmpstr(fixture->caller->closed, ==, "you hung up");
	g_assert_true(g_subprocess_get_successful(fixture->helper));
}

/* A directory that looks like a Kokoro model, for a library that is not one. */
static gchar *
fake_model(Fixture *fixture)
{
	static const gchar * const files[] = {
		"model.onnx", "voices.bin", "tokens.txt", "lexicon.txt"
	};
	gchar *directory = g_build_filename(fixture->directory, "kokoro", NULL);
	guint i;

	g_assert_cmpint(g_mkdir(directory, 0700), ==, 0);
	for (i = 0; i < G_N_ELEMENTS(files); i++) {
		g_autofree gchar *path = g_build_filename(directory, files[i], NULL);

		g_assert_true(g_file_set_contents(path, "", 0, NULL));
	}
	return directory;
}

/*
 * The call is over while the voice is in the middle of a sentence, which
 * its library cannot stop.  The stand-in (deps/libreclaw/deps/ai-glib/
 * tests/fake-sherpa.c) does what the real one does to a program that runs
 * its exit handlers then: it aborts (VENTURE #1073).
 */
static void
test_helper_mid_sentence(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *here = g_path_get_dirname(self);
	g_autofree gchar *library = g_build_filename(here, "libfake-sherpa.so",
	                                             NULL);
	g_autofree gchar *model = fake_model(fixture);
	g_autofree gchar *how = g_strdup_printf("{\"kind\":\"begin\","
		"\"greeting\":\"held, and never finished.\","
		"\"hear\":{\"service\":\"openai\",\"url\":\"http://127.0.0.1:9/v1\"},"
		"\"speak\":{\"service\":\"local\",\"model\":\"%s\"}}", model);
	gboolean gone = FALSE;

	(void)data;
	g_setenv("AI_SHERPA_LIBRARY", library, TRUE);
	start_helper(fixture, how);
	g_unsetenv("AI_SHERPA_LIBRARY");
	g_subprocess_wait_async(fixture->helper, NULL, on_gone, &gone);
	join(fixture);
	clawt_test_call_wait(clawt_call_get_state(fixture->call) ==
	                     CLAWT_CALL_STATE_LIVE);
	/* For its thread to be well inside the sentence. */
	clawt_test_call_settle(300);
	clawt_call_end(fixture->call, "you hung up");
	clawt_test_call_wait(gone);
	g_assert_true(g_subprocess_get_if_exited(fixture->helper));
	g_assert_cmpint(g_subprocess_get_exit_status(fixture->helper), ==, 0);
	g_assert_cmpstr(fixture->ended, ==, "you hung up");
}

/* It dies in the middle: the call ends, and says so. */
static void
test_helper_dies(Fixture *fixture, gconstpointer data)
{
	(void)data;
	start_helper(fixture, SERVICES);
	join(fixture);
	clawt_test_call_wait(clawt_call_get_state(fixture->call) ==
	                     CLAWT_CALL_STATE_LIVE);
	g_subprocess_force_exit(fixture->helper);
	clawt_test_call_wait(fixture->ended != NULL);
	g_assert_cmpstr(fixture->ended, ==,
	                "the program that carries the call stopped");
	clawt_test_call_wait(fixture->caller->closed != NULL);
	g_assert_cmpuint(fixture->endings, ==, 1);
}

/* With nothing to hear by, the call ends with the setting to change. */
static void
test_helper_not_set_up(Fixture *fixture, gconstpointer data)
{
	(void)data;
	start_helper(fixture, "{\"kind\":\"begin\",\"hear\":{\"service\":"
	             "\"none\"},\"speak\":{\"service\":\"none\"}}");
	clawt_test_call_wait(fixture->ended != NULL);
	g_assert_nonnull(strstr(fixture->ended, "calls.hear.service"));
}

static void
on_communicated(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GError) error = NULL;

	g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result,
	                                     user_data, NULL, &error);
	g_assert_no_error(error);
}

/* `--check` tries what it is told of, and says what each half lacks. */
static void
test_helper_check(void)
{
	g_autofree gchar *program = clawt_call_helper_find();
	g_autoptr(GError) error = NULL;
	g_autoptr(GSubprocess) helper = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(JsonObject) report = NULL;
	gchar *out = NULL;

	g_assert_nonnull(program);
	helper = clawt_call_helper_start_check(program, &error);
	g_assert_no_error(error);
	g_subprocess_communicate_utf8_async(helper,
		"{\"hear\":{\"service\":\"stream\",\"url\":\"http://x\"},"
		"\"speak\":{\"service\":\"local\"}}", NULL, on_communicated, &out);
	clawt_test_call_wait(out != NULL);
	bytes = g_bytes_new_take(out, strlen(out));
	report = clawt_call_media_parse_json(bytes);
	g_assert_nonnull(report);
	g_assert_nonnull(strstr(json_object_get_string_member(
		json_object_get_object_member(report, "hear"), "error"), "ws://"));
	g_assert_nonnull(strstr(json_object_get_string_member(
		json_object_get_object_member(report, "speak"), "error"),
		"calls.speak.model"));
}

/* ── Trying the services ─────────────────────────────────────────── */

typedef struct { GObject parent; } TestMute;
typedef struct { GObjectClass parent; } TestMuteClass;

static GType test_mute_get_type(void);
static void test_mute_iface(AiSpeechRecognizerInterface *iface);
G_DEFINE_TYPE_WITH_CODE(TestMute, test_mute, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_SPEECH_RECOGNIZER, test_mute_iface))

static gboolean
test_mute_begin(AiSpeechRecognizer *self, const gchar *speaker,
                GError **error)
{
	(void)self;
	(void)speaker;
	(void)error;
	return TRUE;
}

static gboolean
test_mute_feed(AiSpeechRecognizer *self, const gchar *speaker, GBytes *pcm,
               GError **error)
{
	(void)pcm;
	return test_mute_begin(self, speaker, error);
}

static void
test_mute_stop(AiSpeechRecognizer *self, const gchar *speaker)
{
	(void)self;
	(void)speaker;
}

static void
test_mute_iface(AiSpeechRecognizerInterface *iface)
{
	iface->begin = test_mute_begin;
	iface->feed = test_mute_feed;
	iface->end = test_mute_stop;
	iface->cancel = test_mute_stop;
}

static void test_mute_class_init(TestMuteClass *klass) { (void)klass; }
static void test_mute_init(TestMute *self) { (void)self; }

static void
on_checked(GObject *source, GAsyncResult *result, gpointer user_data)
{
	(void)source;
	*(JsonObject **)user_data = clawt_call_check_finish(result);
}

static void
test_check(void)
{
	g_autoptr(JsonObject) nothing = from_json("{\"service\":\"none\"}");
	g_autoptr(GObject) ear = g_object_new(test_ear_get_type(), NULL);
	g_autoptr(GObject) deaf = g_object_new(test_mute_get_type(), NULL);
	g_autoptr(GObject) voice = g_object_new(test_voice_get_type(), NULL);
	g_autoptr(JsonObject) local = from_json("{\"service\":\"local\","
	                                        "\"model\":\"/m/kokoro\"}");
	g_autoptr(JsonObject) good = NULL;
	g_autoptr(JsonObject) tardy = NULL;
	g_autoptr(JsonObject) slow = NULL;
	g_autoptr(JsonObject) mute = NULL;
	JsonObject *half;

	/* What was said is what was heard. */
	clawt_call_check_async(nothing, nothing, ear, voice, 20000, on_checked,
	                       &good);
	clawt_test_call_wait(good != NULL);
	half = json_object_get_object_member(good, "speak");
	g_assert_true(json_object_get_boolean_member(half, "ok"));
	half = json_object_get_object_member(good, "hear");
	g_assert_true(json_object_get_boolean_member(half, "ok"));
	g_assert_cmpstr(json_object_get_string_member(half, "text"), ==,
	                CLAWT_CALL_CHECK_PHRASE);

	g_assert_false(json_object_has_member(
		json_object_get_object_member(good, "speak"), "advice"));

	/* A voice nobody can wait for works, and comes with what to do. */
	test_voice_delay_ms = CLAWT_CALL_SPEECH_SLOW_MS + 100;
	clawt_call_check_async(nothing, local, ear, voice, 20000, on_checked,
	                       &tardy);
	clawt_test_call_wait(tardy != NULL);
	test_voice_delay_ms = 0;
	half = json_object_get_object_member(tardy, "speak");
	g_assert_true(json_object_get_boolean_member(half, "ok"));
	g_assert_nonnull(strstr(json_object_get_string_member(half, "advice"),
	                        "vits-piper-en_US-amy-low"));

	/* An ear that never answers is given up on. */
	clawt_call_check_async(nothing, nothing, deaf, voice, 100, on_checked,
	                       &slow);
	clawt_test_call_wait(slow != NULL);
	half = json_object_get_object_member(slow, "hear");
	g_assert_false(json_object_get_boolean_member(half, "ok"));
	g_assert_nonnull(strstr(json_object_get_string_member(half, "error"),
	                        "in time"));

	/* No voice: said once, and the ear is not blamed for it. */
	clawt_call_check_async(nothing, nothing, ear, NULL, 20000, on_checked,
	                       &mute);
	clawt_test_call_wait(mute != NULL);
	half = json_object_get_object_member(mute, "speak");
	g_assert_nonnull(strstr(json_object_get_string_member(half, "error"),
	                        "calls.speak.service"));
	half = json_object_get_object_member(mute, "hear");
	g_assert_nonnull(strstr(json_object_get_string_member(half, "error"),
	                        "not tried"));
}

#define ADD(name, function) \
	g_test_add("/call-connect/" name, Fixture, NULL, fixture_setup, \
	           function, fixture_teardown)

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);

	ADD("talk", test_talk);
	ADD("token", test_token);
	ADD("token-after", test_token_after);
	ADD("not-alone", test_not_alone);
	ADD("no-calls-here", test_no_calls_here);
	ADD("nobody-came", test_nobody_came);
	ADD("time-limit", test_time_limit);
	ADD("caller-leaves", test_caller_leaves);
	ADD("slow-caller", test_slow_caller);
	ADD("helper/runs", test_helper_runs);
	ADD("helper/mid-sentence", test_helper_mid_sentence);
	ADD("helper/dies", test_helper_dies);
	ADD("helper/not-set-up", test_helper_not_set_up);
	g_test_add_func("/call-connect/helper/check", test_helper_check);
	g_test_add_func("/call-connect/check", test_check);

	return g_test_run();
}
