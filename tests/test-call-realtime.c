/*
 * test-call-realtime.c - A voice model that speaks for an agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The service is dialled over TCP, which a test here does not do, so the
 * file under test is built into this one on a voice that only writes down
 * what it was told.  The real one is in test-call-realtime-live.c.
 */

#include "clawt-test-util.h"
#include "clawt-test-call.h"

/* ── A voice that dials nobody ───────────────────────────────────── */

typedef struct {
	GObject  parent;
	GString *log;            /* what it was told, a line each */
	gchar   *text[7];        /* url, model, voice, api-key, ... */
	gint     state;
	gint     protocol;
	gboolean muted;
	gboolean connected;
	gboolean running;
	gboolean refuses;        /* it cannot even be started */
	guint    starts;
} FakeVoice;
typedef struct { GObjectClass parent; } FakeVoiceClass;

enum {
	FAKE_0, FAKE_URL, FAKE_MODEL, FAKE_VOICE, FAKE_KEY, FAKE_INSTRUCTIONS,
	FAKE_PARTICIPANT, FAKE_MUTED, FAKE_CONNECTED, FAKE_STATE
};

static GType fake_voice_get_type(void);
G_DEFINE_TYPE(FakeVoice, fake_voice, G_TYPE_OBJECT)

static FakeVoice *made;      /* the last one; the voice under test holds it */

static void
fake_set(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	FakeVoice *self = (FakeVoice *)object;

	(void)pspec;
	if (id == FAKE_MUTED) {
		self->muted = g_value_get_boolean(value);
	} else {
		g_free(self->text[id]);
		self->text[id] = g_value_dup_string(value);
	}
}

static void
fake_get(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	FakeVoice *self = (FakeVoice *)object;

	(void)pspec;
	if (id == FAKE_MUTED)
		g_value_set_boolean(value, self->muted);
	else if (id == FAKE_CONNECTED)
		g_value_set_boolean(value, self->connected);
}

static void
fake_finalize(GObject *object)
{
	FakeVoice *self = (FakeVoice *)object;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(self->text); i++)
		g_free(self->text[i]);
	g_string_free(self->log, TRUE);
	if (made == self)
		made = NULL;
	G_OBJECT_CLASS(fake_voice_parent_class)->finalize(object);
}

static void
fake_voice_class_init(FakeVoiceClass *klass)
{
	static const gchar * const texts[] = { NULL, "url", "model", "voice",
		"api-key", "instructions", "participant" };
	GObjectClass *object = G_OBJECT_CLASS(klass);
	GType type = G_TYPE_FROM_CLASS(klass);
	guint i;

	object->set_property = fake_set;
	object->get_property = fake_get;
	object->finalize = fake_finalize;
	for (i = FAKE_URL; i <= FAKE_PARTICIPANT; i++)
		g_object_class_install_property(object, i, g_param_spec_string(
			texts[i], NULL, NULL, NULL, G_PARAM_WRITABLE));
	g_object_class_install_property(object, FAKE_MUTED,
		g_param_spec_boolean("muted", NULL, NULL, FALSE, G_PARAM_READWRITE));
	g_object_class_install_property(object, FAKE_CONNECTED,
		g_param_spec_boolean("connected", NULL, NULL, FALSE,
		                     G_PARAM_READABLE));
	g_object_class_install_property(object, FAKE_STATE,
		g_param_spec_int("state", NULL, NULL, 0, 9, 0, G_PARAM_READABLE));
	g_signal_new("transcript", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	             G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_BOOLEAN);
	g_signal_new("reply", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	             G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_BOOLEAN);
	g_signal_new("tool-call", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	             G_TYPE_NONE, 3, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
	g_signal_new("error", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	             G_TYPE_NONE, 1, G_TYPE_ERROR);
}

static void
fake_voice_init(FakeVoice *self)
{
	self->log = g_string_new(NULL);
}

static FakeVoice *
fake_new(GObject *transport, gint protocol)
{
	g_assert_nonnull(transport);
	made = g_object_new(fake_voice_get_type(), NULL);
	made->protocol = protocol;
	return made;
}

static gboolean
fake_start(FakeVoice *self, GError **error)
{
	self->starts++;
	if (self->refuses) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "that is no address");
		return FALSE;
	}
	self->running = TRUE;
	g_string_append(self->log, "start\n");
	return TRUE;
}

static void
fake_stop(FakeVoice *self)
{
	if (!self->running)
		return;
	self->running = self->connected = FALSE;
	g_string_append(self->log, "stop\n");
}

static void
fake_add_text(FakeVoice *self, const gchar *role, const gchar *text)
{
	if (self->running)
		g_string_append_printf(self->log, "%s: %s\n", role, text);
}

static void
fake_respond(FakeVoice *self, const gchar *how)
{
	if (self->running)
		g_string_append_printf(self->log, "respond: %s\n",
		                       how != NULL ? how : "");
}

/* A call it was asked before the line dropped is one it does not know. */
static gboolean
fake_answer(FakeVoice *self, const gchar *id, const gchar *output)
{
	if (!self->running || (self->starts > 1 && g_str_has_prefix(id, "old")))
		return FALSE;
	g_string_append_printf(self->log, "answer %s: %s\n", id, output);
	return TRUE;
}

static void
fake_add_tool(FakeVoice *self, AiTool *tool)
{
	g_string_append_printf(self->log, "tool %s\n", ai_tool_get_name(tool));
}

#define AiRealtimeVoice FakeVoice
#undef AI_REALTIME_VOICE
#define AI_REALTIME_VOICE(object) ((FakeVoice *)(object))
#define ai_realtime_voice_new(transport, protocol) \
	fake_new(G_OBJECT(transport), (protocol))
#define ai_realtime_voice_start fake_start
#define ai_realtime_voice_stop fake_stop
#define ai_realtime_voice_add_text fake_add_text
#define ai_realtime_voice_respond fake_respond
#define ai_realtime_voice_answer_tool fake_answer
#define ai_realtime_voice_add_tool fake_add_tool
#define ai_realtime_voice_is_connected(voice) ((voice)->connected)
#define ai_realtime_voice_get_state(voice) ((voice)->state)

#define RETRY_MS (20)
#define HELD_USEC (200 * 1000)
#define GOODBYE_LOOK_MS (10)

#include "../src/call/clawt-call-realtime.c"

/* ── A call on it ────────────────────────────────────────────────── */

typedef struct {
	GObject           *transport;
	ClawtCallRealtime *voice;
	GPtrArray         *notes;    /* JsonObject */
	gchar             *ended;
	gboolean           failed;
} Fixture;

static JsonObject *
from_json(const gchar *text)
{
	g_autoptr(GBytes) bytes = g_bytes_new_static(text, strlen(text));
	JsonObject *object = clawt_call_media_parse_json(bytes);

	g_assert_nonnull(object);
	return object;
}

static void
on_note(ClawtCallRealtime *voice, JsonObject *note, gpointer data)
{
	(void)voice;
	g_ptr_array_add(((Fixture *)data)->notes, json_object_ref(note));
}

static void
on_over(ClawtCallRealtime *voice, const gchar *reason, gboolean failed,
        gpointer data)
{
	Fixture *fixture = data;

	(void)voice;
	g_assert_null(fixture->ended);
	fixture->ended = g_strdup(reason);
	fixture->failed = failed;
}

/* The last note of @kind, or %NULL. */
static JsonObject *
note_of(Fixture *fixture, const gchar *kind)
{
	guint i;

	for (i = fixture->notes->len; i > 0; i--) {
		JsonObject *note = g_ptr_array_index(fixture->notes, i - 1);

		if (g_str_equal(json_object_get_string_member(note, "kind"), kind))
			return note;
	}
	return NULL;
}

static guint
count_of(Fixture *fixture, const gchar *kind)
{
	guint count = 0;
	guint i;

	for (i = 0; i < fixture->notes->len; i++)
		if (g_str_equal(json_object_get_string_member(g_ptr_array_index(
		                fixture->notes, i), "kind"), kind))
			count++;
	return count;
}

static void
set_connected(gboolean connected)
{
	made->connected = connected;
	if (!connected)
		made->running = FALSE;
	g_object_notify(G_OBJECT(made), "connected");
}

static void
hang_up_on_it(void)
{
	g_autoptr(GError) error = g_error_new_literal(G_IO_ERROR,
		G_IO_ERROR_CONNECTION_CLOSED, "the line is gone");

	set_connected(FALSE);
	g_signal_emit_by_name(made, "error", error);
}

static void
calls_tool(const gchar *id, const gchar *name, const gchar *arguments)
{
	g_signal_emit_by_name(made, "tool-call", id, name, arguments);
}

static void
take(Fixture *fixture, const gchar *json)
{
	g_autoptr(JsonObject) note = from_json(json);

	g_assert_true(clawt_call_realtime_take(fixture->voice, note));
}

static void
setup(Fixture *fixture, gconstpointer settings)
{
	g_autoptr(JsonObject) how = from_json(settings);
	g_autoptr(GError) error = NULL;

	fixture->transport = g_object_new(AI_TYPE_LOCAL_AUDIO_TRANSPORT, NULL);
	fixture->notes = g_ptr_array_new_with_free_func(
		(GDestroyNotify)json_object_unref);
	fixture->voice = clawt_call_realtime_new(fixture->transport, how, &error);
	g_assert_no_error(error);
	g_signal_connect(fixture->voice, "note", G_CALLBACK(on_note), fixture);
	g_signal_connect(fixture->voice, "ended", G_CALLBACK(on_over), fixture);
	clawt_call_realtime_start(fixture->voice, "Hello there.");
	set_connected(TRUE);
	g_assert_cmpuint(count_of(fixture, "ready"), ==, 1);
}

static void
teardown(Fixture *fixture, gconstpointer data)
{
	(void)data;
	g_signal_handlers_disconnect_by_data(fixture->voice, fixture);
	g_clear_object(&fixture->voice);
	g_assert_null(made);
	g_clear_object(&fixture->transport);
	g_ptr_array_unref(fixture->notes);
	g_free(fixture->ended);
}

#define assert_log(text) g_assert_nonnull(strstr(made->log->str, (text)))
#define refute_log(text) g_assert_null(strstr(made->log->str, (text)))

/* It has three tools, and what it makes up beyond them does nothing. */
static void
test_three_tools(Fixture *fixture, gconstpointer data)
{
	static const gchar * const others[] = {
		"clawtilla_computer_exec", "approve", "ASK_AGENT", ""
	};
	guint i;

	(void)data;
	g_assert_cmpuint(clawt_test_count_substrings(made->log->str, "tool "),
	                 ==, 3);
	assert_log("tool ask_agent\n");
	assert_log("tool check_progress\n");
	assert_log("tool hang_up\n");
	assert_log("respond: Say this to them now, in these words, and nothing "
	           "else: Hello there.\n");
	for (i = 0; i < G_N_ELEMENTS(others); i++) {
		g_autofree gchar *id = g_strdup_printf("x%u", i);
		g_autofree gchar *said = g_strdup_printf("answer x%u: There is no "
		                                         "such tool.", i);

		calls_tool(id, others[i], "{\"request\":\"rm -r build\"}");
		assert_log(said);
	}
	g_assert_cmpuint(count_of(fixture, "ask"), ==, 0);
	g_assert_null(fixture->ended);
}

static void
test_ask(Fixture *fixture, gconstpointer data)
{
	JsonObject *ask;

	(void)data;
	calls_tool("a", "ask_agent", "{\"request\":\"what broke?\"}");
	ask = note_of(fixture, "ask");
	g_assert_nonnull(ask);
	g_assert_cmpstr(json_object_get_string_member(ask, "text"), ==,
	                "what broke?");
	g_assert_cmpint(json_object_get_int_member(ask, "turn"), ==, 1);
	calls_tool("b", "ask_agent", "{\"request\":\"and why?\"}");
	g_assert_cmpint(json_object_get_int_member(note_of(fixture, "ask"),
	                "turn"), ==, 2);

	/* The second is done first, and each answer goes to its question. */
	take(fixture, "{\"kind\":\"text\",\"turn\":1,\"text\":\"The \"}");
	take(fixture, "{\"kind\":\"text\",\"turn\":2,\"text\":\"A typo.\"}");
	refute_log("answer");
	take(fixture, "{\"kind\":\"finished\",\"turn\":2}");
	assert_log("answer b: A typo.\n");
	refute_log("answer a:");
	take(fixture, "{\"kind\":\"text\",\"turn\":1,\"text\":\"build.\"}");
	take(fixture, "{\"kind\":\"finished\",\"turn\":1}");
	assert_log("answer a: The build.\n");
	/* What belongs to none of them is dropped. */
	take(fixture, "{\"kind\":\"finished\",\"turn\":1,\"text\":\"again\"}");
	refute_log("again");

	/* An agent whose words come at the end, one that fails, one mute. */
	calls_tool("c", "ask_agent", "{\"request\":\"x\"}");
	take(fixture, "{\"kind\":\"finished\",\"turn\":3,\"text\":\"Whole.\"}");
	assert_log("answer c: Whole.\n");
	calls_tool("d", "ask_agent", "{\"request\":\"x\"}");
	take(fixture, "{\"kind\":\"finished\",\"turn\":4,"
	              "\"error\":\"it is over budget\"}");
	assert_log("answer d: That did not work: it is over budget\n");
	calls_tool("e", "ask_agent", "{\"request\":\"x\"}");
	take(fixture, "{\"kind\":\"finished\",\"turn\":5}");
	assert_log("answer e: It is finished, and there is nothing to say");

	/* Nothing to ask, or nothing that can be read. */
	calls_tool("f", "ask_agent", "{}");
	assert_log("answer f: Nothing was asked");
	calls_tool("g", "ask_agent", "no json");
	assert_log("answer g: Nothing was asked");
	g_assert_cmpuint(count_of(fixture, "ask"), ==, 5);
}

/* A voice that keeps asking does not fill an agent's mailbox. */
static void
test_too_many(Fixture *fixture, gconstpointer data)
{
	guint i;

	(void)data;
	for (i = 0; i < MOST_ASKS + 2; i++) {
		g_autofree gchar *id = g_strdup_printf("q%u", i);

		calls_tool(id, "ask_agent", "{\"request\":\"more\"}");
	}
	g_assert_cmpuint(count_of(fixture, "ask"), ==, MOST_ASKS);
	assert_log("answer q4: Not asked: too much");
	take(fixture, "{\"kind\":\"finished\",\"turn\":1,\"text\":\"ok\"}");
	calls_tool("again", "ask_agent", "{\"request\":\"more\"}");
	g_assert_cmpuint(count_of(fixture, "ask"), ==, MOST_ASKS + 1);
}

static void
test_progress(Fixture *fixture, gconstpointer data)
{
	(void)data;
	calls_tool("p", "check_progress", "{}");
	assert_log("answer p: Nothing is being worked on.");
	calls_tool("a", "ask_agent", "{\"request\":\"tidy up\"}");
	take(fixture, "{\"kind\":\"tool\",\"turn\":1,\"name\":\"Bash\"}");
	take(fixture, "{\"kind\":\"text\",\"turn\":1,\"text\":\"Halfway.\"}");
	calls_tool("q", "check_progress", "{}");
	assert_log("answer q: \"tidy up\": not finished after 0 seconds, using "
	           "Bash now; the last it wrote is: Halfway..\n");
	take(fixture, "{\"kind\":\"tool_end\",\"turn\":1,\"name\":\"Bash\"}");
	calls_tool("r", "check_progress", "{}");
	assert_log("answer r: \"tidy up\": not finished after 0 seconds; the");
	refute_log("answer a:");
}

/* The goodbye is heard, and then the call is over. */
static void
test_hang_up(Fixture *fixture, gconstpointer data)
{
	(void)data;
	made->state = AI_VOICE_SPEAKING;
	calls_tool("h", "hang_up", "{}");
	calls_tool("i", "hang_up", "{}");
	clawt_test_call_settle(80);
	g_assert_null(fixture->ended);
	made->state = AI_VOICE_LISTENING;
	clawt_test_call_wait(fixture->ended != NULL);
	g_assert_cmpstr(fixture->ended, ==, "the agent hung up");
	g_assert_false(fixture->failed);
}

/* One that never stops talking is hung up on all the same. */
static void
test_hang_up_at_last(Fixture *fixture, gconstpointer data)
{
	(void)data;
	made->state = AI_VOICE_SPEAKING;
	calls_tool("h", "hang_up", "{}");
	clawt_test_call_wait(fixture->ended != NULL);
	g_assert_false(fixture->failed);
}

static void
test_words(Fixture *fixture, gconstpointer data)
{
	JsonObject *note;

	(void)data;
	g_signal_emit_by_name(made, "transcript", "good mor", FALSE);
	note = note_of(fixture, "caption");
	g_assert_cmpstr(json_object_get_string_member(note, "who"), ==, "caller");
	g_assert_false(json_object_get_boolean_member(note, "final"));
	g_signal_emit_by_name(made, "reply", "Good morning to you.", TRUE);
	note = note_of(fixture, "caption");
	g_assert_cmpstr(json_object_get_string_member(note, "who"), ==, "agent");
	g_assert_true(json_object_get_boolean_member(note, "final"));
	g_assert_true(json_object_get_boolean_member(note, "cut"));

	take(fixture, "{\"kind\":\"mute\",\"on\":true}");
	g_assert_true(made->muted);
	g_assert_true(json_object_get_boolean_member(note_of(fixture, "state"),
	                                             "muted"));
	take(fixture, "{\"kind\":\"say\",\"text\":\"One minute left.\"}");
	assert_log("nothing else: One minute left.\n");
	{
		g_autoptr(JsonObject) other = from_json("{\"kind\":\"screen\"}");

		g_assert_false(clawt_call_realtime_take(fixture->voice, other));
	}
}

/*
 * A line that drops is dialled again, with what was said and with the
 * answers that came meanwhile: the service remembers neither.
 */
static void
test_dropped(Fixture *fixture, gconstpointer data)
{
	JsonObject *trouble;

	(void)data;
	g_signal_emit_by_name(made, "transcript", "is it done", TRUE);
	g_signal_emit_by_name(made, "reply", "Let me check.", FALSE);
	calls_tool("old1", "ask_agent", "{\"request\":\"is it done?\"}");
	calls_tool("old2", "ask_agent", "{\"request\":\"when?\"}");
	g_string_truncate(made->log, 0);
	hang_up_on_it();
	g_assert_null(fixture->ended);
	trouble = note_of(fixture, "trouble");
	g_assert_cmpstr(json_object_get_string_member(trouble, "text"), ==,
	                "the line is gone");
	take(fixture, "{\"kind\":\"finished\",\"turn\":1,\"text\":\"Done.\"}");
	refute_log("Done.");

	clawt_test_call_wait(made->starts == 2);
	set_connected(TRUE);
	assert_log("user: is it done\nassistant: Let me check.\n");
	assert_log("You had asked: \"is it done?\". The answer has come: Done.");
	refute_log("Hello there.");
	/* It is not ready twice, and the trouble is over. */
	g_assert_cmpuint(count_of(fixture, "ready"), ==, 1);
	g_assert_false(json_object_has_member(note_of(fixture, "trouble"),
	                                      "text"));
	take(fixture, "{\"kind\":\"finished\",\"turn\":2,\"text\":\"At two.\"}");
	assert_log("You had asked: \"when?\". The answer has come: At two.");

	/* One that has held for a while may drop as often again. */
	clawt_test_call_settle(260);
	hang_up_on_it();
	clawt_test_call_wait(made->starts == 3);
	set_connected(TRUE);
	hang_up_on_it();
	clawt_test_call_wait(made->starts == 4);
	hang_up_on_it();
	clawt_test_call_wait(made->starts == 5);
	g_assert_null(fixture->ended);
	hang_up_on_it();
	g_assert_cmpstr(fixture->ended, ==, "the line is gone");
	g_assert_true(fixture->failed);
}

/* What goes wrong without ending anything is said, and no more. */
static void
test_hiccup(Fixture *fixture, gconstpointer data)
{
	g_autoptr(GError) error = g_error_new_literal(G_IO_ERROR,
		G_IO_ERROR_FAILED, "it could not answer");

	(void)data;
	g_signal_emit_by_name(made, "error", error);
	g_assert_cmpuint(count_of(fixture, "trouble"), ==, 1);
	clawt_test_call_settle(60);
	g_assert_cmpuint(made->starts, ==, 1);
	g_assert_null(fixture->ended);
}

/* Stopped, it dials no more, and nobody hears of it. */
static void
test_stop(Fixture *fixture, gconstpointer data)
{
	guint notes;

	(void)data;
	hang_up_on_it();
	clawt_call_realtime_stop(fixture->voice);
	notes = fixture->notes->len;
	clawt_test_call_settle(60);
	g_assert_cmpuint(made->starts, ==, 1);
	g_assert_cmpuint(fixture->notes->len, ==, notes);
	g_assert_null(fixture->ended);
}

/* One the service never took is not dialled again. */
static void
test_refused(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GObject) transport = g_object_new(
		AI_TYPE_LOCAL_AUDIO_TRANSPORT, NULL);
	g_autoptr(JsonObject) how = from_json("{\"service\":\"xai\"}");
	g_autoptr(ClawtCallRealtime) voice = clawt_call_realtime_new(transport,
		how, NULL);

	g_signal_connect(voice, "ended", G_CALLBACK(on_over), &fixture);
	clawt_call_realtime_start(voice, NULL);
	g_assert_cmpint(made->protocol, ==, AI_SPEECH_PROTOCOL_XAI);
	refute_log("respond");
	hang_up_on_it();
	g_assert_cmpstr(fixture.ended, ==, "the line is gone");
	g_assert_true(fixture.failed);
	clawt_test_call_settle(60);
	g_assert_cmpuint(made->starts, ==, 1);
	g_clear_pointer(&fixture.ended, g_free);
}

static void
test_settings(void)
{
	g_autoptr(GObject) transport = g_object_new(
		AI_TYPE_LOCAL_AUDIO_TRANSPORT, NULL);
	g_autofree gchar *dir = g_dir_make_tmp("clawt-rt-XXXXXX", NULL);
	g_autofree gchar *soul = g_build_filename(dir, "SOUL.org", NULL);
	g_autofree gchar *secret = g_build_filename(dir, "elsewhere", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *host = NULL;
	g_autoptr(JsonObject) how = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtCallRealtime) voice = NULL;
	GString *whole = g_string_new("I am dry and brief.\n");
	gsize length;

	/* Long, and cut in the middle of no letter. */
	while (whole->len < 2 * PERSONA_BYTES)
		g_string_append(whole, "\303\251\303\250x");
	g_assert_true(g_file_set_contents(soul, whole->str, -1, NULL));
	g_string_free(whole, TRUE);
	text = g_strdup_printf("{\"service\":\"openai\",\"url\":\"ws://a/v1\","
		"\"model\":\"m\",\"voice\":\"v\",\"key\":\"fake-key\","
		"\"instructions\":\"You are Chief.\",\"workspace\":\"%s\"}", dir);
	how = from_json(text);
	voice = clawt_call_realtime_new(transport, how, &error);
	g_assert_no_error(error);
	g_assert_cmpint(made->protocol, ==, AI_SPEECH_PROTOCOL_OPENAI);
	g_assert_cmpstr(made->text[FAKE_URL], ==, "ws://a/v1");
	g_assert_cmpstr(made->text[FAKE_MODEL], ==, "m");
	g_assert_cmpstr(made->text[FAKE_VOICE], ==, "v");
	g_assert_cmpstr(made->text[FAKE_KEY], ==, "fake-key");
	g_assert_cmpstr(made->text[FAKE_PARTICIPANT], ==, "caller");
	g_assert_true(g_str_has_prefix(made->text[FAKE_INSTRUCTIONS],
	                               "You are Chief."));
	g_assert_nonnull(strstr(made->text[FAKE_INSTRUCTIONS],
	                        "I am dry and brief."));
	length = strlen(made->text[FAKE_INSTRUCTIONS]);
	g_assert_cmpuint(length, <, PERSONA_BYTES + 200);
	g_assert_true(g_utf8_validate(made->text[FAKE_INSTRUCTIONS], -1, NULL));
	g_clear_object(&voice);

	/* The agent may not aim it at a file of somebody else's. */
	g_assert_cmpint(g_unlink(soul), ==, 0);
	g_assert_true(g_file_set_contents(secret, "not yours", -1, NULL));
	g_assert_cmpint(symlink("/etc/passwd", soul), ==, 0);
	voice = clawt_call_realtime_new(transport, how, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(made->text[FAKE_INSTRUCTIONS], ==, "You are Chief.");
	g_clear_object(&voice);
	clawt_test_remove_tree(dir);

	/* What it cannot work with is said by its key. */
	json_object_set_string_member(how, "url", "https://a/v1");
	g_assert_null(clawt_call_realtime_new(transport, how, &error));
	g_assert_nonnull(strstr(error->message, "calls.realtime.url"));
	g_clear_error(&error);
	json_object_set_string_member(how, "service", "none");
	g_assert_null(clawt_call_realtime_new(transport, how, &error));
	g_assert_nonnull(strstr(error->message, "calls.realtime.service"));

	/* And where the sound goes. */
	host = clawt_call_realtime_leaves(CLAWT_CALL_REALTIME_SERVICE_XAI, NULL);
	g_assert_cmpstr(host, ==, "api.grok.com");
	g_free(host);
	host = clawt_call_realtime_leaves(CLAWT_CALL_REALTIME_SERVICE_OPENAI, "");
	g_assert_cmpstr(host, ==, "api.openai.com");
	g_free(host);
	host = clawt_call_realtime_leaves(CLAWT_CALL_REALTIME_SERVICE_OPENAI,
	                                  "ws://127.0.0.1:8080/v1");
	g_assert_null(host);
}

static void
on_checked(GObject *source, GAsyncResult *result, gpointer user_data)
{
	(void)source;
	*(JsonObject **)user_data = clawt_call_realtime_check_finish(result);
}

static void
test_check(void)
{
	static const gchar *says[] = { NULL, "the line is gone", "in time",
	                               "calls.realtime.service" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(says); i++) {
		g_autoptr(JsonObject) how = from_json(i == 3
			? "{\"service\":\"none\"}" : "{\"service\":\"xai\"}");
		g_autoptr(JsonObject) report = NULL;

		clawt_call_realtime_check_async(how, i == 2 ? 30 : 20000, on_checked,
		                                &report);
		if (i == 0)
			set_connected(TRUE);
		else if (i == 1)
			hang_up_on_it();
		clawt_test_call_wait(report != NULL);
		g_assert_true(json_object_get_boolean_member(report, "ok") ==
		              (says[i] == NULL));
		if (says[i] != NULL)
			g_assert_nonnull(strstr(json_object_get_string_member(report,
			                        "error"), says[i]));
		clawt_test_call_settle(5);
		g_assert_null(made);
	}
}

#define ADD(name, function) \
	g_test_add("/call-realtime/" name, Fixture, "{\"service\":\"openai\"}", \
	           setup, function, teardown)

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);

	ADD("three-tools", test_three_tools);
	ADD("ask", test_ask);
	ADD("too-many", test_too_many);
	ADD("progress", test_progress);
	ADD("hang-up", test_hang_up);
	ADD("hang-up-at-last", test_hang_up_at_last);
	ADD("words", test_words);
	ADD("dropped", test_dropped);
	ADD("hiccup", test_hiccup);
	ADD("stop", test_stop);
	g_test_add_func("/call-realtime/refused", test_refused);
	g_test_add_func("/call-realtime/settings", test_settings);
	g_test_add_func("/call-realtime/check", test_check);
	return g_test_run();
}
