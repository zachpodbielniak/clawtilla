/*
 * test-call-engine.c - What clawtilla-call does, with the daemon and the
 * caller both played by the test
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawt-test-util.h"
#include "clawt-test-call.h"

typedef struct {
	ClawtCallEngine *engine;
	ClawtCallLine   *notes;      /* the daemon's end */
	GIOStream       *notes_stream;
	GPtrArray       *took;       /* JsonObject, notes in order */
	GPtrArray       *pictures;   /* GBytes payloads, in order */
	TestCaller      *caller;
	gchar           *ended;
	gchar           *hung;       /* why the notes ended */
} Fixture;

static void
on_note(ClawtCallLine *line, guint kind, GBytes *payload, gpointer data)
{
	Fixture *fixture = data;

	(void)line;
	if (kind == CLAWT_CALL_MEDIA_PICTURE)
		g_ptr_array_add(fixture->pictures, g_bytes_ref(payload));
	else if (kind == CLAWT_CALL_MEDIA_NOTE)
		g_ptr_array_add(fixture->took, clawt_call_media_parse_json(payload));
}

static void
on_notes_closed(ClawtCallLine *line, const gchar *reason, gpointer data)
{
	(void)line;
	((Fixture *)data)->hung = g_strdup(reason);
}

static void
on_ended(ClawtCallEngine *engine, const gchar *reason, gpointer data)
{
	(void)engine;
	g_assert_null(((Fixture *)data)->ended);
	((Fixture *)data)->ended = g_strdup(reason);
}

/* The first note of @kind from @from on, or NULL. */
static JsonObject *
find_note(Fixture *fixture, const gchar *kind, guint from)
{
	guint i;

	for (i = from; i < fixture->took->len; i++) {
		JsonObject *note = g_ptr_array_index(fixture->took, i);

		if (g_str_equal(json_object_get_string_member(note, "kind"), kind))
			return note;
	}
	return NULL;
}

static guint
index_of(Fixture *fixture, JsonObject *note)
{
	guint i = 0;

	g_assert_true(g_ptr_array_find(fixture->took, note, &i));
	return i;
}

static void
tell(Fixture *fixture, const gchar *json)
{
	g_autoptr(GBytes) text = g_bytes_new_static(json, strlen(json));
	g_autoptr(JsonObject) note = clawt_call_media_parse_json(text);

	g_assert_nonnull(note);
	clawt_call_line_send(fixture->notes, clawt_call_media_json(
		CLAWT_CALL_MEDIA_NOTE, note));
}

/* A reply to turn @turn, whole or in pieces. */
static void
reply(Fixture *fixture, gint64 turn, const gchar *text, gboolean finished)
{
	g_autofree gchar *said = g_strdup_printf(
		"{\"kind\":\"text\",\"turn\":%" G_GINT64_FORMAT ",\"text\":\"%s\"}",
		turn, text);
	g_autofree gchar *over = g_strdup_printf(
		"{\"kind\":\"finished\",\"turn\":%" G_GINT64_FORMAT "}", turn);

	tell(fixture, said);
	if (finished)
		tell(fixture, over);
}

static void
fixture_setup(Fixture *fixture, gconstpointer begin)
{
	g_autoptr(GIOStream) notes_in = NULL;
	g_autoptr(GIOStream) notes_out = NULL;
	g_autoptr(GIOStream) media_in = NULL;
	g_autoptr(GIOStream) media_out = NULL;

	clawt_test_call_pair(&notes_in, &notes_out);
	clawt_test_call_pair(&media_in, &media_out);
	fixture->took = g_ptr_array_new_with_free_func(
		(GDestroyNotify)json_object_unref);
	fixture->pictures = g_ptr_array_new_with_free_func(
		(GDestroyNotify)g_bytes_unref);
	if (begin != NULL)
		fixture->engine = clawt_test_call_engine(notes_in, media_in);
	else
		fixture->engine = clawt_call_engine_new(notes_in, media_in);
	g_signal_connect(fixture->engine, "ended", G_CALLBACK(on_ended), fixture);
	fixture->notes = clawt_call_line_new(notes_out);
	fixture->notes_stream = g_object_ref(notes_out);
	g_signal_connect(fixture->notes, "frame", G_CALLBACK(on_note), fixture);
	g_signal_connect(fixture->notes, "closed", G_CALLBACK(on_notes_closed),
	                 fixture);
	clawt_call_line_start(fixture->notes, NULL);
	fixture->caller = clawt_test_caller_new(media_out);
	if (begin == NULL)
		return;
	tell(fixture, begin);
	clawt_test_call_wait(find_note(fixture, "ready", 0) != NULL &&
	                     fixture->caller->rate == 16000);
}

static void
fixture_teardown(Fixture *fixture, gconstpointer data)
{
	(void)data;
	g_signal_handlers_disconnect_by_data(fixture->engine, fixture);
	g_clear_object(&fixture->engine);
	g_signal_handlers_disconnect_by_data(fixture->notes, fixture);
	clawt_call_line_close(fixture->notes, "done");
	g_clear_object(&fixture->notes);
	clawt_test_caller_free(fixture->caller);
	g_ptr_array_unref(fixture->took);
	g_ptr_array_unref(fixture->pictures);
	g_free(fixture->ended);
	g_free(fixture->hung);
	g_clear_object(&fixture->notes_stream);
	clawt_test_call_settle(20);
}

static gint64
turn_of(JsonObject *note)
{
	return json_object_get_int_member(note, "turn");
}

/* A question goes out as words, and the answer comes back as sound. */
static void
test_talk(Fixture *fixture, gconstpointer data)
{
	JsonObject *ask;
	JsonObject *note;
	guint i;
	gboolean partial = FALSE;

	(void)data;
	clawt_test_call_wait(g_str_equal(fixture->caller->heard->str, "Hello."));
	clawt_test_caller_say(fixture->caller, "what time is it");
	clawt_test_call_wait((ask = find_note(fixture, "ask", 0)) != NULL);
	g_assert_cmpstr(json_object_get_string_member(ask, "text"), ==,
	                "what time is it");
	g_assert_cmpint(json_object_get_int_member(ask, "pictures"), ==, 0);

	/* The caption was there before the question was. */
	for (i = 0; i < fixture->took->len; i++) {
		note = g_ptr_array_index(fixture->took, i);
		if (g_str_equal(json_object_get_string_member(note, "kind"),
		                "caption") &&
		    g_str_equal(json_object_get_string_member(note, "who"),
		                "caller"))
			partial |= !json_object_get_boolean_member(note, "final");
	}
	g_assert_true(partial);

	/* The first sentence is said while the second is being written. */
	reply(fixture, turn_of(ask), "It is noon. ", FALSE);
	reply(fixture, turn_of(ask), "Or n", FALSE);
	clawt_test_call_wait(strstr(fixture->caller->heard->str, "It is noon.") !=
	                     NULL);
	/* What belongs to no turn is not said. */
	reply(fixture, 999, "Nonsense. ", TRUE);
	reply(fixture, turn_of(ask), "early so.", TRUE);
	clawt_test_call_wait(strstr(fixture->caller->heard->str,
	                            "Or nearly so.") != NULL);
	g_assert_null(strstr(fixture->caller->heard->str, "Nonsense"));

	/* And the next question is another turn. */
	i = fixture->took->len;
	clawt_test_caller_say(fixture->caller, "thank you");
	clawt_test_call_wait((note = find_note(fixture, "ask", i)) != NULL);
	g_assert_cmpint(turn_of(note), !=, turn_of(ask));
	tell(fixture, "{\"kind\":\"end\",\"reason\":\"that is all\"}");
	clawt_test_call_wait(fixture->ended != NULL && fixture->hung != NULL &&
	                     fixture->caller->closed != NULL);
	g_assert_cmpstr(fixture->ended, ==, "that is all");
	g_assert_cmpstr(fixture->caller->closed, ==, "that is all");
}

/* Talked over: quiet at once, the work goes on, and the words join it. */
static void
test_interrupt(Fixture *fixture, gconstpointer data)
{
	gboolean joins = strstr(data, "\"can_join\":true") != NULL;
	JsonObject *ask;
	JsonObject *note;
	guint from;

	clawt_test_caller_say(fixture->caller, "read me the news");
	clawt_test_call_wait((ask = find_note(fixture, "ask", 0)) != NULL);
	fixture->caller->deaf = TRUE;
	reply(fixture, turn_of(ask),
	      "The first thing is long. The second is longer. ", FALSE);
	clawt_test_call_wait(fixture->caller->sounds > 0);

	from = fixture->took->len;
	clawt_test_caller_say(fixture->caller, "only the weather");
	clawt_test_call_wait(fixture->caller->flushes > 0);
	clawt_test_call_wait((note = find_note(fixture, "interrupted", from)) !=
	                     NULL);
	g_assert_cmpint(turn_of(note), ==, turn_of(ask));
	g_assert_false(json_object_get_boolean_member(note, "stop"));
	if (!joins) {
		/* They wait for the turn that would not have them. */
		clawt_test_call_settle(50);
		g_assert_null(find_note(fixture, "ask", from));
		reply(fixture, turn_of(ask), "Third, the markets. ", TRUE);
	}
	clawt_test_call_wait((note = find_note(fixture, joins ? "join" : "ask",
	                                       from)) != NULL);
	g_assert_nonnull(strstr(json_object_get_string_member(note, "text"),
	                        "only the weather"));
	if (joins)
		g_assert_cmpint(json_object_get_int_member(note, "running"), ==,
		                turn_of(ask));

	/* The old turn has nothing more to say. */
	fixture->caller->deaf = FALSE;
	g_string_truncate(fixture->caller->heard, 0);
	reply(fixture, turn_of(ask), "Third, the markets. ", FALSE);
	reply(fixture, turn_of(note), "Rain.", TRUE);
	clawt_test_call_wait(strstr(fixture->caller->heard->str, "Rain.") != NULL);
	g_assert_null(strstr(fixture->caller->heard->str, "markets"));
}

/* Said to be stopped, the turn is not wanted, and nothing is asked. */
static void
test_stop_word(Fixture *fixture, gconstpointer data)
{
	JsonObject *ask;
	JsonObject *note;
	guint from;
	guint said;

	(void)data;
	clawt_test_caller_say(fixture->caller, "tidy the files");
	clawt_test_call_wait((ask = find_note(fixture, "ask", 0)) != NULL);
	from = fixture->took->len;
	clawt_test_caller_say(fixture->caller, "otter stop");
	/* The first word is only talk; the whole of it is a command. */
	clawt_test_call_wait((note = find_note(fixture, "command", from)) != NULL);
	said = index_of(fixture, note);
	clawt_test_call_wait((note = find_note(fixture, "interrupted", said)) !=
	                     NULL);
	g_assert_true(json_object_get_boolean_member(note, "stop"));
	g_assert_cmpint(turn_of(note), ==, turn_of(ask));
	note = find_note(fixture, "command", from);
	g_assert_cmpstr(json_object_get_string_member(note, "name"), ==, "stop");
	clawt_test_call_settle(50);
	g_assert_null(find_note(fixture, "ask", from));
	g_assert_null(find_note(fixture, "join", from));
	g_assert_null(fixture->ended);
}

static void
test_hang_up_words(Fixture *fixture, gconstpointer data)
{
	(void)data;
	clawt_test_caller_say(fixture->caller, "hang up");
	clawt_test_call_wait(fixture->ended != NULL &&
	                     fixture->caller->closed != NULL &&
	                     fixture->hung != NULL);
	g_assert_cmpstr(fixture->ended, ==, "the caller said to hang up");
	g_assert_null(find_note(fixture, "ask", 0));
	g_assert_nonnull(find_note(fixture, "command", 0));
}

/* A long tool is spoken over once; a quick one is not. */
static void
test_filler(Fixture *fixture, gconstpointer data)
{
	JsonObject *ask;
	g_autofree gchar *tool = NULL;

	(void)data;
	clawt_test_caller_say(fixture->caller, "check the logs");
	clawt_test_call_wait((ask = find_note(fixture, "ask", 0)) != NULL);
	tool = g_strdup_printf("{\"kind\":\"tool\",\"turn\":%" G_GINT64_FORMAT
	                       ",\"id\":\"1\",\"name\":\"Bash\"}", turn_of(ask));
	tell(fixture, tool);
	clawt_test_call_wait(strstr(fixture->caller->heard->str, "One second.") !=
	                     NULL);
	reply(fixture, turn_of(ask), "All quiet.", TRUE);
	clawt_test_call_wait(strstr(fixture->caller->heard->str, "All quiet.") !=
	                     NULL);
	g_assert_cmpuint(clawt_test_count_substrings(fixture->caller->heard->str,
	                                             "One second."), ==, 1);
}

static void
test_mute(Fixture *fixture, gconstpointer data)
{
	guint from;

	(void)data;
	tell(fixture, "{\"kind\":\"mute\",\"on\":true}");
	clawt_test_call_wait(find_note(fixture, "state", 0) != NULL);
	clawt_test_caller_say(fixture->caller, "a private word");
	clawt_test_call_settle(80);
	g_assert_null(find_note(fixture, "ask", 0));
	g_assert_null(find_note(fixture, "caption", 0));
	from = fixture->took->len;
	tell(fixture, "{\"kind\":\"mute\",\"on\":false}");
	clawt_test_call_wait(find_note(fixture, "state", from) != NULL);
	clawt_test_caller_say(fixture->caller, "a public one");
	clawt_test_call_wait(find_note(fixture, "ask", from) != NULL);
}

static void
show(Fixture *fixture, ClawtCallPicture source, const gchar *what)
{
	g_autoptr(GByteArray) jpeg = g_byte_array_new();
	g_autoptr(GBytes) bytes = NULL;

	if (what != NULL) {
		g_byte_array_append(jpeg, (const guint8 *)"\xff\xd8\xff", 3);
		g_byte_array_append(jpeg, (const guint8 *)what,
		                    (guint)strlen(what));
		bytes = g_bytes_new(jpeg->data, jpeg->len);
	}
	clawt_call_line_send(fixture->caller->line,
	                     clawt_call_media_picture(source, bytes));
}

static gboolean
picture_is(Fixture *fixture, guint n, const gchar *what)
{
	gsize length = 0;
	const gchar *data;

	g_assert_cmpuint(n, <, fixture->pictures->len);
	data = g_bytes_get_data(g_ptr_array_index(fixture->pictures, n), &length);
	return length == 7 + strlen(what) &&
	       memcmp(data + 7, what, strlen(what)) == 0;
}

static JsonObject *
ask_with(Fixture *fixture, const gchar *text)
{
	guint from = fixture->took->len;
	JsonObject *ask;

	clawt_test_caller_say(fixture->caller, text);
	clawt_test_call_wait((ask = find_note(fixture, "ask", from)) != NULL);
	reply(fixture, turn_of(ask), "Yes.", TRUE);
	clawt_test_call_wait(strstr(fixture->caller->heard->str, "Yes.") != NULL);
	g_string_truncate(fixture->caller->heard, 0);
	return ask;
}

/* The newest of each, when it is new, ahead of the words it goes with. */
static void
test_pictures(Fixture *fixture, gconstpointer data)
{
	JsonObject *note;

	(void)data;
	show(fixture, CLAWT_CALL_PICTURE_CAMERA, "old");
	show(fixture, CLAWT_CALL_PICTURE_CAMERA, "new");
	show(fixture, CLAWT_CALL_PICTURE_SCREEN, "desk");
	note = ask_with(fixture, "what do you see");
	g_assert_cmpint(json_object_get_int_member(note, "pictures"), ==, 2);
	g_assert_cmpuint(fixture->pictures->len, ==, 2);
	g_assert_true(picture_is(fixture, 0, "new"));
	g_assert_true(picture_is(fixture, 1, "desk"));

	/* The same again is not a new picture. */
	show(fixture, CLAWT_CALL_PICTURE_CAMERA, "new");
	note = ask_with(fixture, "and now");
	g_assert_cmpint(json_object_get_int_member(note, "pictures"), ==, 0);

	/* Asked to look, it is given what there is, seen or not. */
	tell(fixture, "{\"kind\":\"look\",\"id\":5}");
	clawt_test_call_wait((note = find_note(fixture, "looked", 0)) != NULL);
	g_assert_cmpint(json_object_get_int_member(note, "id"), ==, 5);
	g_assert_cmpint(json_object_get_int_member(note, "pictures"), ==, 2);
	g_assert_cmpuint(fixture->pictures->len, ==, 4);

	/* Turned off, there is nothing left of it. */
	show(fixture, CLAWT_CALL_PICTURE_CAMERA, NULL);
	show(fixture, CLAWT_CALL_PICTURE_SCREEN, "tidy");
	note = ask_with(fixture, "better");
	g_assert_cmpint(json_object_get_int_member(note, "pictures"), ==, 1);
	g_assert_true(picture_is(fixture, 4, "tidy"));
}

/* An agent's failure is told, and does not end the call. */
static void
test_failed_turn(Fixture *fixture, gconstpointer data)
{
	JsonObject *ask;
	g_autofree gchar *over = NULL;

	(void)data;
	clawt_test_caller_say(fixture->caller, "do it");
	clawt_test_call_wait((ask = find_note(fixture, "ask", 0)) != NULL);
	over = g_strdup_printf("{\"kind\":\"finished\",\"turn\":%" G_GINT64_FORMAT
	                       ",\"error\":\"the budget is spent\"}",
	                       turn_of(ask));
	tell(fixture, over);
	clawt_test_call_wait(fixture->caller->heard->len > 0);
	g_assert_null(fixture->ended);
	(void)ask_with(fixture, "again");
}

static void
test_daemon_gone(Fixture *fixture, gconstpointer data)
{
	(void)data;
	g_assert_true(g_io_stream_close(fixture->notes_stream, NULL, NULL));
	clawt_test_call_wait(fixture->ended != NULL &&
	                     fixture->caller->closed != NULL);
}

static void
test_caller_gone(Fixture *fixture, gconstpointer data)
{
	(void)data;
	clawt_call_line_close(fixture->caller->line, "closed the lid");
	clawt_test_call_wait(fixture->ended != NULL && fixture->hung != NULL);
	g_assert_cmpstr(fixture->ended, ==, "closed the lid");
	g_assert_cmpstr(fixture->hung, ==, "closed the lid");
}

/* What cannot be set up says which setting to change. */
static void
test_not_set_up(Fixture *fixture, gconstpointer data)
{
	JsonObject *note;

	(void)data;
	tell(fixture, "{\"kind\":\"begin\",\"hear\":{\"service\":\"none\"}}");
	clawt_test_call_wait(fixture->ended != NULL &&
	                     (note = find_note(fixture, "failed", 0)) != NULL);
	g_assert_nonnull(strstr(json_object_get_string_member(note, "text"),
	                        "calls.hear.service"));
	clawt_test_call_wait(fixture->caller->closed != NULL);
}

/* ── The services ────────────────────────────────────────────────── */

static void
test_speech_check(void)
{
	static const struct {
		ClawtCallService service;
		gboolean         speaks;
		const gchar     *url;
		const gchar     *model;
		const gchar     *says;      /* NULL when it will do */
	} cases[] = {
		{ CLAWT_CALL_SERVICE_NONE, TRUE, NULL, NULL, "calls.speak.service" },
		{ CLAWT_CALL_SERVICE_LOCAL, FALSE, NULL, NULL, "calls.hear.model" },
		{ CLAWT_CALL_SERVICE_LOCAL, FALSE, NULL, "/m", NULL },
		{ CLAWT_CALL_SERVICE_OPENAI, FALSE, NULL, NULL, "calls.hear.url" },
		{ CLAWT_CALL_SERVICE_OPENAI, TRUE, "speech.lan:80", NULL,
		  "calls.speak.url" },
		{ CLAWT_CALL_SERVICE_OPENAI, TRUE, "http://", NULL,
		  "calls.speak.url" },
		{ CLAWT_CALL_SERVICE_OPENAI, TRUE, "http://127.0.0.1:8880/v1", NULL,
		  NULL },
		{ CLAWT_CALL_SERVICE_STREAM, FALSE, "http://127.0.0.1:9", NULL,
		  "ws:// or wss://" },
		{ CLAWT_CALL_SERVICE_STREAM, FALSE, "ws://127.0.0.1:9", NULL, NULL },
		{ CLAWT_CALL_SERVICE_STREAM, TRUE, "http://127.0.0.1:9", NULL, NULL },
		{ CLAWT_CALL_SERVICE_XAI, FALSE, NULL, NULL, NULL },
		{ CLAWT_CALL_SERVICE_XAI, TRUE, "ftp://example.org", NULL,
		  "calls.speak.url" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(GError) error = NULL;
		gboolean ok = clawt_call_speech_check(cases[i].service,
			cases[i].speaks, cases[i].url, cases[i].model, &error);

		g_test_message("case %u: %s", i, error != NULL ? error->message
		                                               : "fine");
		g_assert_cmpint(ok, ==, cases[i].says == NULL);
		if (!ok)
			g_assert_nonnull(strstr(error->message, cases[i].says));
	}
}

static void
test_speech_leaves(void)
{
	static const struct {
		ClawtCallService service;
		const gchar     *url;
		const gchar     *host;
	} cases[] = {
		{ CLAWT_CALL_SERVICE_NONE, "https://example.org", NULL },
		{ CLAWT_CALL_SERVICE_LOCAL, "https://example.org", NULL },
		{ CLAWT_CALL_SERVICE_OPENAI, "http://127.0.0.1:8880", NULL },
		{ CLAWT_CALL_SERVICE_OPENAI, "http://[::1]:8880", NULL },
		{ CLAWT_CALL_SERVICE_OPENAI, "http://LocalHost/v1", NULL },
		{ CLAWT_CALL_SERVICE_OPENAI, "http://127.example.org",
		  "127.example.org" },
		{ CLAWT_CALL_SERVICE_STREAM, "ws://10.0.0.4:1", "10.0.0.4" },
		{ CLAWT_CALL_SERVICE_XAI, NULL, "api.grok.com" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *host = clawt_call_speech_leaves(cases[i].service,
		                                                  cases[i].url);

		g_assert_cmpstr(host, ==, cases[i].host);
	}
}

/* Each service is made as the settings say, and the key goes to it. */
static void
test_speech_made(void)
{
	static const gchar *hear[] = {
		"{\"service\":\"openai\",\"url\":\"http://127.0.0.1:9/v1\","
		"\"model\":\"whisper-1\",\"language\":\"nl\",\"key\":\"k-1\"}",
		"{\"service\":\"xai\",\"language\":\"nl\",\"key\":\"k-1\"}"
	};
	static const gchar *speak[] = {
		"{\"service\":\"openai\",\"url\":\"http://127.0.0.1:9/v1\","
		"\"voice\":\"af_sky\",\"key\":\"k-1\",\"speed\":1.25}",
		"{\"service\":\"xai\",\"voice\":\"af_sky\",\"key\":\"k-1\","
		"\"speed\":1.25}"
	};
	guint i;

	for (i = 0; i < 2; i++) {
		g_autoptr(GBytes) one = g_bytes_new_static(hear[i], strlen(hear[i]));
		g_autoptr(GBytes) two = g_bytes_new_static(speak[i],
		                                           strlen(speak[i]));
		g_autoptr(JsonObject) ear_of = clawt_call_media_parse_json(one);
		g_autoptr(JsonObject) voice_of = clawt_call_media_parse_json(two);
		g_autoptr(GError) error = NULL;
		g_autoptr(GObject) ear = clawt_call_speech_new_recognizer(ear_of,
		                                                          &error);
		g_autoptr(GObject) voice = clawt_call_speech_new_synthesizer(
			voice_of, &error);
		g_autofree gchar *language = NULL;
		g_autofree gchar *name = NULL;
		gdouble speed = 0;

		g_assert_no_error(error);
		g_object_get(ear, "language", &language, NULL);
		g_assert_cmpstr(language, ==, "nl");
		g_object_get(voice, "voice", &name, "speed", &speed, NULL);
		g_assert_cmpstr(name, ==, "af_sky");
		g_assert_cmpfloat(speed, ==, 1.25);
	}
}

#define BEGIN "{\"kind\":\"begin\",\"name\":\"otter\",\"filler_ms\":60," \
              "\"filler\":\"One second.\""

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

#define ENGINE(name, begin, function) \
	g_test_add("/call-engine/" name, Fixture, begin, fixture_setup, function, \
	           fixture_teardown)
	ENGINE("talk", BEGIN ",\"greeting\":\"Hello.\"}", test_talk);
	ENGINE("interrupt/joins", BEGIN ",\"can_join\":true}", test_interrupt);
	ENGINE("interrupt/waits", BEGIN "}", test_interrupt);
	ENGINE("stop-word", BEGIN "}", test_stop_word);
	ENGINE("hang-up-words", BEGIN "}", test_hang_up_words);
	ENGINE("filler", BEGIN "}", test_filler);
	ENGINE("mute", BEGIN "}", test_mute);
	ENGINE("pictures", BEGIN "}", test_pictures);
	ENGINE("failed-turn", BEGIN "}", test_failed_turn);
	ENGINE("daemon-gone", BEGIN "}", test_daemon_gone);
	ENGINE("caller-gone", BEGIN "}", test_caller_gone);
	ENGINE("not-set-up", NULL, test_not_set_up);
#undef ENGINE
	g_test_add_func("/call-engine/speech/check", test_speech_check);
	g_test_add_func("/call-engine/speech/leaves", test_speech_leaves);
	g_test_add_func("/call-engine/speech/made", test_speech_made);

	return g_test_run();
}
