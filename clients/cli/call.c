/*
 * call.c - `clawtilla call`: talking to an agent from a terminal
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "call.h"

#include <ai-glib.h>
#include <glib-unix.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static const gchar *usage =
"Usage: clawtilla call <agent> [options]\n"
"       clawtilla call <command>\n"
"\n"
"Talk to an agent out loud. What you say is written down and goes to the\n"
"agent; what it answers is read out to you while it is still writing.\n"
"Speak over it and it stops. See docs/calls.org.\n"
"\n"
"Commands:\n"
"  start AGENT             the same as `call AGENT`, for an agent whose\n"
"                          name is one of the words below\n"
"  answer [RING]           take the call an agent is making to you\n"
"  decline [RING]          do not; it leaves its reason in your chat\n"
"  status                  the calls that are on, and who is calling you\n"
"  hangup [CALL]           end a call; with no CALL, the only one there is\n"
"  check [AGENT]           try what hears and what speaks, and say what is\n"
"                          missing; with AGENT, in its own voice\n"
"  check --matrix [AGENT]  what is missing for calls over Matrix: on the\n"
"                          homeserver, and for each agent that is there\n"
"  models                  the speech models that can run on the daemon's\n"
"                          own machine, and which are there\n"
"  models download NAME    fetch one (run it on the daemon's machine)\n"
"\n"
"Options:\n"
"  --input DEVICE          the microphone, as GStreamer describes it\n"
"                          (autoaudiosrc)\n"
"  --output DEVICE         the speaker (autoaudiosink)\n"
"  --echo                  leave what the speaker plays in what the\n"
"                          microphone hears; for headphones\n"
"\n"
"During a call: m mutes the microphone and turns it on again, q hangs up.\n"
"\n"
"Examples:\n"
"  clawtilla call chief\n"
"  clawtilla call chief --echo\n"
"  clawtilla call answer\n"
"  clawtilla call check\n"
"  clawtilla call check --matrix\n"
"  clawtilla call models download kokoro-int8-en-v0_19\n";

/* What a request answers, or NULL having said why not. */
static JsonObject *
ask(ClawtClient *client, const gchar *kind, JsonObject *payload)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = NULL;
	JsonNode *node = json_node_init_object(json_node_alloc(), payload);

	json_object_unref(payload);
	reply = clawt_client_request(client, kind, node, &error);
	if (reply == NULL) {
		g_printerr("clawtilla: %s\n", error->message);
		return NULL;
	}
	return json_object_ref(json_node_get_object(reply));
}

static const gchar *
text_of(JsonObject *object, const gchar *member)
{
	return json_object_get_string_member_with_default(object, member, "");
}

/* ── A call ──────────────────────────────────────────────────────── */

typedef struct {
	ClawtClient    *client;
	ClawtCallPhone *phone;
	GMainLoop      *loop;
	gchar          *call;
	const gchar    *agent;
	gchar          *ended;
	gchar          *activity;
	gchar          *trouble;
	gboolean        connected;
	struct termios  terminal;
	gboolean        raw;
} Talk;

static void
on_ended(ClawtCallPhone *phone, const gchar *reason, gpointer user_data)
{
	Talk *talk = user_data;

	(void)phone;
	talk->ended = g_strdup(reason);
	g_main_loop_quit(talk->loop);
}

static void
on_connected(ClawtCallPhone *phone, gpointer user_data)
{
	(void)phone;
	((Talk *)user_data)->connected = TRUE;
	g_print("Connected. Speak when you like; m mutes, q hangs up.\n");
}

static void
on_disconnected(ClawtClient *client, gpointer user_data)
{
	(void)client;
	clawt_call_phone_hang_up(((Talk *)user_data)->phone,
	                         "lost the daemon");
}

static void
on_event(ClawtClient *client, ClawtEvent *event, gpointer user_data)
{
	Talk *talk = user_data;
	const gchar *kind = clawt_event_get_kind(event);
	const gchar *text;

	(void)client;

	if (g_strcmp0(clawt_event_get_detail(event, "call"), talk->call) != 0)
		return;
	if (g_strcmp0(kind, "call.transcript") == 0 &&
	    g_strcmp0(clawt_event_get_detail(event, "final"), "true") == 0) {
		gboolean mine = g_strcmp0(clawt_event_get_detail(event, "who"),
		                          "caller") == 0;

		text = clawt_event_get_detail(event, "text");
		if (text != NULL && *text != '\0')
			g_print("%s: %s\n", mine ? "you" : talk->agent, text);
	} else if (g_strcmp0(kind, "call.changed") == 0) {
		text = clawt_event_get_detail(event, "trouble");
		if (text != NULL && g_strcmp0(text, talk->trouble) != 0) {
			g_printerr("clawtilla: %s\n", text);
			g_free(talk->trouble);
			talk->trouble = g_strdup(text);
		}
	}
}

static void
on_mute_told(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(JsonNode) reply = clawt_client_request_finish(
		CLAWT_CLIENT(source), result, NULL);

	(void)user_data;
}

static void
toggle_mute(Talk *talk)
{
	gboolean muted = !clawt_call_phone_get_muted(talk->phone);
	JsonObject *payload = json_object_new();
	g_autoptr(JsonNode) node = json_node_alloc();

	clawt_call_phone_set_muted(talk->phone, muted);
	json_object_set_string_member(payload, "call", talk->call);
	json_object_set_boolean_member(payload, "on", muted);
	json_node_init_object(node, payload);
	json_object_unref(payload);
	clawt_client_request_async(talk->client, "call.mute",
	                           g_steal_pointer(&node), NULL, on_mute_told,
	                           NULL);
	g_print("%s\n", muted ? "Muted." : "Microphone on.");
}

static gboolean
on_key(gint fd, GIOCondition condition, gpointer user_data)
{
	Talk *talk = user_data;
	gchar key = 0;

	(void)condition;
	/* The end of the input is not a wish to stop talking. */
	if (read(fd, &key, 1) != 1)
		return G_SOURCE_REMOVE;
	if (key == 'm')
		toggle_mute(talk);
	else if (key == 'q')
		clawt_call_phone_hang_up(talk->phone, NULL);
	return G_SOURCE_CONTINUE;
}

static gboolean
on_interrupt(gpointer user_data)
{
	clawt_call_phone_hang_up(((Talk *)user_data)->phone, NULL);
	return G_SOURCE_CONTINUE;
}

/* One key at a time, without a line to end. */
static void
terminal_raw(Talk *talk)
{
	struct termios raw;

	if (!isatty(STDIN_FILENO) ||
	    tcgetattr(STDIN_FILENO, &talk->terminal) != 0)
		return;
	raw = talk->terminal;
	raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
	talk->raw = tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0;
}

static gboolean
on_goodbye(gpointer user_data)
{
	*(gboolean *)user_data = TRUE;
	return G_SOURCE_REMOVE;
}

/*
 * Calls @agent; or, with %NULL, answers the one that is calling: @ring, or
 * whichever it is.
 */
static gint
talk_to(ClawtClient *client, const gchar *agent, const gchar *ring,
        const gchar *input, const gchar *output, gboolean echo)
{
	g_autoptr(JsonObject) answer = NULL;
	g_autoptr(AiLocalAudioTransport) devices = NULL;
	JsonObject *payload = json_object_new();
	Talk talk = { 0 };
	guint interrupt;
	guint terminate;
	guint keys = 0;
	gboolean over = FALSE;

	if (agent != NULL)
		json_object_set_string_member(payload, "agent", agent);
	else if (ring != NULL)
		json_object_set_string_member(payload, "ring", ring);
	answer = ask(client, agent != NULL ? "call.start" : "call.answer",
	             payload);
	if (answer == NULL)
		return EXIT_FAILURE;

	talk.client = client;
	talk.agent = text_of(answer, "agent");
	talk.call = g_strdup(text_of(answer, "call"));
	talk.loop = g_main_loop_new(NULL, FALSE);
	devices = g_object_new(AI_TYPE_LOCAL_AUDIO_TRANSPORT, "input", input,
	                       "output", output, "echo-cancel", !echo, NULL);
	talk.phone = clawt_call_phone_new(client, G_OBJECT(devices));
	g_signal_connect(talk.phone, "connected", G_CALLBACK(on_connected), &talk);
	g_signal_connect(talk.phone, "ended", G_CALLBACK(on_ended), &talk);
	g_signal_connect(client, "event", G_CALLBACK(on_event), &talk);
	g_signal_connect(client, "disconnected", G_CALLBACK(on_disconnected),
	                 &talk);
	clawt_client_subscribe(client, (guint64)G_MAXINT64, NULL, NULL);

	if (*text_of(answer, "leaves") != '\0')
		g_print("The sound of this call is sent to %s.\n",
		        text_of(answer, "leaves"));
	g_print(agent != NULL ? "Calling %s...\n" : "Answering %s...\n",
	        talk.agent);
	interrupt = g_unix_signal_add(SIGINT, on_interrupt, &talk);
	terminate = g_unix_signal_add(SIGTERM, on_interrupt, &talk);
	terminal_raw(&talk);
	if (talk.raw)
		keys = g_unix_fd_add(STDIN_FILENO, G_IO_IN | G_IO_HUP, on_key, &talk);

	clawt_call_phone_pick_up(talk.phone, talk.call, text_of(answer, "token"));
	if (talk.ended == NULL)
		g_main_loop_run(talk.loop);

	if (talk.raw) {
		/* A key pressed after the last one has removed its own source. */
		GSource *source = g_main_context_find_source_by_id(NULL, keys);

		if (source != NULL)
			g_source_destroy(source);
		tcsetattr(STDIN_FILENO, TCSANOW, &talk.terminal);
	}
	g_source_remove(interrupt);
	g_source_remove(terminate);
	g_signal_handlers_disconnect_by_data(client, &talk);

	/* The goodbye goes out, and the speaker is let go of. */
	g_timeout_add(200, on_goodbye, &over);
	while (!over)
		g_main_context_iteration(NULL, TRUE);
	g_print("The call is over: %s.\n", talk.ended);

	g_signal_handlers_disconnect_by_data(talk.phone, &talk);
	g_object_unref(talk.phone);
	g_main_loop_unref(talk.loop);
	g_free(talk.call);
	g_free(talk.ended);
	g_free(talk.activity);
	g_free(talk.trouble);
	return talk.connected ? EXIT_SUCCESS : EXIT_FAILURE;
}

/* ── The rest ────────────────────────────────────────────────────── */

static gint
show_status(ClawtClient *client)
{
	g_autoptr(JsonObject) answer = ask(client, "call.status",
	                                   json_object_new());
	JsonArray *calls;
	JsonArray *rings;
	guint i;

	if (answer == NULL)
		return EXIT_FAILURE;
	calls = json_object_get_array_member(answer, "calls");
	if (!json_object_get_boolean_member_with_default(answer, "enabled", TRUE))
		g_print("Calls are switched off (calls.enabled).\n");
	else if (json_array_get_length(calls) == 0)
		g_print("Nobody is on a call.\n");
	/* A daemon before 0.110.0 says nothing of who is calling. */
	rings = json_object_has_member(answer, "ringing")
		? json_object_get_array_member(answer, "ringing") : NULL;
	for (i = 0; rings != NULL && i < json_array_get_length(rings); i++) {
		JsonObject *ring = json_array_get_object_element(rings, i);
		g_autofree gchar *line = clawt_call_ring_line(ring);

		if (line != NULL)
			g_print("%s  %s\n          clawtilla call answer, or decline\n",
			        text_of(ring, "ring"), line);
	}
	for (i = 0; i < json_array_get_length(calls); i++) {
		JsonObject *call = json_array_get_object_element(calls, i);
		gint64 started = json_object_get_int_member_with_default(call,
			"started_at", 0);
		gint64 seconds = started > 0
			? (g_get_real_time() - started) / G_USEC_PER_SEC : 0;

		g_print("%s  %-16s %s  %" G_GINT64_FORMAT ":%02" G_GINT64_FORMAT
		        "%s\n", text_of(call, "call"), text_of(call, "agent"),
		        text_of(call, "state"), seconds / 60, seconds % 60,
		        json_object_get_boolean_member_with_default(call, "muted",
		        	FALSE) ? "  muted" : "");
		if (*text_of(call, "with") != '\0')
			g_print("          with %s, over %s\n", text_of(call, "with"),
			        text_of(call, "over"));
		if (*text_of(call, "trouble") != '\0')
			g_print("          %s\n", text_of(call, "trouble"));
	}
	return EXIT_SUCCESS;
}

static gint
hang_up(ClawtClient *client, const gchar *id)
{
	g_autoptr(JsonObject) answer = NULL;
	g_autoptr(JsonObject) status = NULL;
	JsonObject *payload;

	/* This client is on none; with one call there is no doubt which. */
	if (id == NULL) {
		JsonArray *calls;

		status = ask(client, "call.status", json_object_new());
		if (status == NULL)
			return EXIT_FAILURE;
		calls = json_object_get_array_member(status, "calls");
		if (json_array_get_length(calls) != 1) {
			g_printerr("clawtilla: %s\n", json_array_get_length(calls) == 0
				? "nobody is on a call"
				: "there is more than one call; say which (clawtilla call "
				  "status)");
			return EXIT_FAILURE;
		}
		id = text_of(json_array_get_object_element(calls, 0), "call");
	}
	payload = json_object_new();
	json_object_set_string_member(payload, "call", id);
	answer = ask(client, "call.hangup", payload);
	if (answer == NULL)
		return EXIT_FAILURE;
	g_print("Hung up.\n");
	return EXIT_SUCCESS;
}

static gint
decline(ClawtClient *client, const gchar *ring)
{
	g_autoptr(JsonObject) answer = NULL;
	JsonObject *payload = json_object_new();

	if (ring != NULL)
		json_object_set_string_member(payload, "ring", ring);
	answer = ask(client, "call.decline", payload);
	if (answer == NULL)
		return EXIT_FAILURE;
	g_print("Declined. Its reason is in your chat with it.\n");
	return EXIT_SUCCESS;
}

/* One half of a check; %FALSE when it does not work. */
static gboolean
print_half(JsonObject *report, const gchar *member, const gchar *title)
{
	JsonObject *half = json_object_has_member(report, member)
		? json_object_get_object_member(report, member) : NULL;
	const gchar *leaves;

	if (half == NULL) {
		g_print("%-9s not tried\n", title);
		return FALSE;
	}
	if (!json_object_get_boolean_member_with_default(half, "ok", FALSE)) {
		g_print("%-9s no: %s\n", title, text_of(half, "error"));
		return FALSE;
	}
	leaves = text_of(half, "leaves");
	g_print("%-9s ok, %" G_GINT64_FORMAT " ms%s%s%s\n", title,
	        json_object_get_int_member_with_default(half, "ms", 0),
	        *leaves != '\0' ? "; sound goes to " : "", leaves,
	        *leaves != '\0' ? "" : "; no sound leaves the daemon's machine");
	if (*text_of(half, "text") != '\0')
		g_print("          it heard: %s\n", text_of(half, "text"));
	if (*text_of(half, "advice") != '\0')
		g_print("          too slow to talk with: %s\n",
		        text_of(half, "advice"));
	return TRUE;
}

static gint
check(ClawtClient *client, const gchar *agent)
{
	g_autoptr(JsonObject) report = NULL;
	JsonObject *payload = json_object_new();
	gboolean fine = TRUE;

	if (agent != NULL)
		json_object_set_string_member(payload, "agent", agent);
	report = ask(client, "call.check", payload);
	if (report == NULL)
		return EXIT_FAILURE;
	if (json_object_has_member(report, "speak"))
		fine = print_half(report, "speak", "Speaking");
	if (json_object_has_member(report, "hear"))
		fine = print_half(report, "hear", "Hearing") && fine;
	if (json_object_has_member(report, "realtime"))
		fine = print_half(report, "realtime", "Talking") && fine;
	return fine ? EXIT_SUCCESS : EXIT_FAILURE;
}

static gint
check_matrix(ClawtClient *client, const gchar *agent)
{
	g_autoptr(JsonObject) report = NULL;
	JsonObject *payload = json_object_new();
	JsonArray *agents;
	gboolean fine = TRUE;
	guint i;
	guint j;

	json_object_set_boolean_member(payload, "matrix", TRUE);
	if (agent != NULL)
		json_object_set_string_member(payload, "agent", agent);
	report = ask(client, "call.check", payload);
	if (report == NULL)
		return EXIT_FAILURE;
	agents = json_object_has_member(report, "agents")
		? json_object_get_array_member(report, "agents") : NULL;
	if (agents == NULL) {
		g_printerr("clawtilla: this daemon is too old to say\n");
		return EXIT_FAILURE;
	}
	if (json_array_get_length(agents) == 0) {
		g_print("No agent is on Matrix.\n");
		return EXIT_FAILURE;
	}
	for (i = 0; i < json_array_get_length(agents); i++) {
		JsonObject *one = json_array_get_object_element(agents, i);
		JsonArray *problems = json_object_get_array_member(one, "problems");

		if (json_array_get_length(problems) == 0) {
			g_print("%s: ready; calls go through %s\n",
			        text_of(one, "agent"), text_of(one, "service"));
			continue;
		}
		fine = FALSE;
		g_print("%s: not yet\n", text_of(one, "agent"));
		for (j = 0; j < json_array_get_length(problems); j++)
			g_print("  - %s\n", json_array_get_string_element(problems, j));
	}
	if (fine)
		g_print("\nA call is silent, or not answered at all, until you and the "
		        "agent have verified each other's devices:\n"
		        "  clawtilla matrix verify AGENT @you:SERVER\n");
	return fine ? EXIT_SUCCESS : EXIT_FAILURE;
}

typedef struct {
	const ClawtCallModel *model;
	guint                 percent;
} Fetching;

static void
on_progress(guint64 done, gpointer user_data)
{
	Fetching *fetching = user_data;
	guint percent = (guint)(done * 100 / fetching->model->size);

	if (percent == fetching->percent)
		return;
	fetching->percent = percent;
	if (isatty(STDERR_FILENO))
		g_printerr("\r%3u%% of %" G_GUINT64_FORMAT " MB", percent,
		           fetching->model->size / 1000000);
}

static gint
show_models(const gchar *verb, const gchar *name, const gchar *config_path)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtConfig) config = clawt_config_load(config_path, &error);
	g_autofree gchar *directory = NULL;
	Fetching fetching = { NULL, G_MAXUINT };
	guint i;

	if (config == NULL) {
		g_printerr("clawtilla: %s\n", error->message);
		return EXIT_FAILURE;
	}
	directory = clawt_config_call_models_dir(config);
	if (verb == NULL) {
		for (i = 0; i < clawt_call_model_count(); i++) {
			const ClawtCallModel *model = clawt_call_model_nth(i);

			g_print("%s\n    %s; %s; %" G_GUINT64_FORMAT " MB to fetch; %s\n"
			        "    %s\n", model->name,
			        model->hears ? "hears (calls.hear.model)"
			                     : "speaks (calls.speak.model)",
			        model->languages, model->size / 1000000, model->license,
			        model->about);
			g_print("    %s\n", clawt_call_model_is_there(model, directory)
			        ? "is here" : "not fetched");
		}
		g_print("\nThey are kept in %s.\n", directory);
		return EXIT_SUCCESS;
	}
	if (g_strcmp0(verb, "download") != 0 || name == NULL) {
		g_printerr("clawtilla: call models download needs the name of a "
		           "model (clawtilla call models)\n");
		return EXIT_FAILURE;
	}
	fetching.model = clawt_call_model_find(name);
	if (fetching.model == NULL) {
		g_printerr("clawtilla: there is no model %s to fetch (clawtilla call "
		           "models); one of your own goes in %s\n", name, directory);
		return EXIT_FAILURE;
	}
	if (clawt_call_model_is_there(fetching.model, directory)) {
		g_print("%s is here already.\n", name);
		return EXIT_SUCCESS;
	}
	if (!clawt_call_model_download(fetching.model, directory, on_progress,
	                               &fetching, NULL, &error)) {
		g_printerr("%sclawtilla: %s\n", isatty(STDERR_FILENO) ? "\r" : "",
		           error->message);
		return EXIT_FAILURE;
	}
	g_print("%s%s is in %s.\nUse it with:\n"
	        "  calls:\n    %s:\n      service: local\n      model: %s\n",
	        isatty(STDERR_FILENO) ? "\r" : "", name, directory,
	        fetching.model->hears ? "hear" : "speak", name);
	return EXIT_SUCCESS;
}

gint
clawt_cli_call(gint argc, gchar **argv, ClawtClient *(*connect)(void),
               gboolean (*local)(const gchar *what), const gchar *config_path)
{
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(GPtrArray) words = g_ptr_array_new();
	const gchar *input = "autoaudiosrc";
	const gchar *output = "autoaudiosink";
	const gchar *verb;
	const gchar *one;
	gboolean echo = FALSE;
	gboolean options = FALSE;
	gboolean matrix = FALSE;
	guint most = 1;
	gint i;

	for (i = 0; i < argc; i++) {
		if (g_str_equal(argv[i], "--help") || g_str_equal(argv[i], "-h")) {
			g_print("%s", usage);
			return EXIT_SUCCESS;
		}
		if (g_str_equal(argv[i], "--echo")) {
			echo = options = TRUE;
		} else if (g_str_equal(argv[i], "--matrix")) {
			matrix = TRUE;
		} else if ((g_str_equal(argv[i], "--input") ||
		            g_str_equal(argv[i], "--output")) && i + 1 < argc) {
			options = TRUE;
			*(g_str_equal(argv[i], "--input") ? &input : &output) =
				argv[i + 1];
			i++;
		} else if (argv[i][0] == '-') {
			g_printerr("clawtilla: call: %s is not an option, or needs a "
			           "value (clawtilla call --help)\n", argv[i]);
			return EXIT_FAILURE;
		} else {
			g_ptr_array_add(words, argv[i]);
		}
	}
	if (words->len == 0) {
		g_printerr("%s", usage);
		return EXIT_FAILURE;
	}
	verb = g_ptr_array_index(words, 0);
	one = words->len > 1 ? g_ptr_array_index(words, 1) : NULL;

	if (g_str_equal(verb, "help")) {
		g_print("%s", usage);
		return EXIT_SUCCESS;
	}
	if (g_str_equal(verb, "models"))
		most = 3;
	else if (g_str_equal(verb, "start") || g_str_equal(verb, "hangup") ||
	         g_str_equal(verb, "check") || g_str_equal(verb, "answer") ||
	         g_str_equal(verb, "decline"))
		most = 2;
	if (words->len > most ||
	    (options && one != NULL && !g_str_equal(verb, "start") &&
	     !g_str_equal(verb, "answer")) ||
	    (matrix && !g_str_equal(verb, "check"))) {
		g_printerr("clawtilla: call %s does not take that (clawtilla call "
		           "--help)\n", verb);
		return EXIT_FAILURE;
	}
	if (g_str_equal(verb, "models")) {
		if (!local("call models"))
			return EXIT_FAILURE;
		return show_models(one, words->len > 2
		                        ? g_ptr_array_index(words, 2) : NULL,
		                   config_path);
	}
	if (g_str_equal(verb, "start") && one == NULL) {
		g_printerr("clawtilla: call start needs an agent\n");
		return EXIT_FAILURE;
	}

	client = connect();
	if (client == NULL)
		return EXIT_FAILURE;
	if (g_str_equal(verb, "status"))
		return show_status(client);
	if (g_str_equal(verb, "hangup"))
		return hang_up(client, one);
	if (g_str_equal(verb, "check"))
		return matrix ? check_matrix(client, one) : check(client, one);
	if (g_str_equal(verb, "decline"))
		return decline(client, one);
	if (g_str_equal(verb, "answer"))
		return talk_to(client, NULL, one, input, output, echo);
	return talk_to(client, g_str_equal(verb, "start") ? one : verb, NULL,
	               input, output, echo);
}
