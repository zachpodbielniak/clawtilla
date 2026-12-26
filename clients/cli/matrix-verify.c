/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * matrix-verify.c - `clawtilla matrix`: Matrix device verification
 *
 * Copyright (C) 2026
 *
 * This file is part of clawtilla.
 *
 * VENTURE #476.  The CLI's half of what the clients' Matrix integration
 * page does:
 *
 *   clawtilla matrix verify <agent> <@user:server> [DEVICE] [--wait|--no-wait]
 *   clawtilla matrix bootstrap <agent> [--reset --yes]
 *   clawtilla matrix status <agent>
 *
 * The comparison itself is a decision.  `verify` follows the flow over
 * the event stream when waiting (the default on a terminal, VENTURE
 * #716): it prints the seven emoji and the numbers when they arrive,
 * asks "Do they match? [y/n/c]", answers the card and says how it
 * ended.  Without waiting, `clawtilla decision list` shows the emoji and
 * `clawtilla decision answer <id> match` answers it.
 *
 * The password is read from a terminal with echo off, or from stdin --
 * never from the command line, which would put it in the shell history
 * and the process table.  It is wiped once sent.  The recovery key is
 * printed once, to stdout, with where its 0600 copy is kept.
 */

#include "matrix-verify.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * How long a start or a bootstrap may take: the daemon gives the agent
 * and its homeserver three minutes (CLAWT_MATRIX_VERIFY_REQUEST_SECONDS)
 * and answers either way, so the CLI waits a little longer than that.
 */
#define CLI_MATRIX_WAIT_SECONDS (200)

/*
 * How long `verify --wait` follows a flow.  A short authentication
 * string times out on the other side after ten minutes of nobody
 * comparing it, so waiting longer than that waits for nothing.
 */
#define CLI_MATRIX_FOLLOW_SECONDS (660)

static void
print_help(void)
{
	g_print(
		"Usage: clawtilla matrix <verb> ...\n"
		"\n"
		"Matrix device verification for an agent with an encrypted Matrix\n"
		"channel (libreclaw 0.42.0 built with MATRIX_GLIB=1).\n"
		"\n"
		"  verify <agent> <@user:server> [DEVICE] [--wait|--no-wait]\n"
		"      Ask somebody to verify the agent's device.  With DEVICE, that\n"
		"      device is asked directly; without, an encrypted room you\n"
		"      share is.  --wait (the default on a terminal) follows it:\n"
		"      the seven emoji and the numbers are printed when they\n"
		"      arrive, \"Do they match? [y/n/c]\" answers the card, and the\n"
		"      exit status is 0 only when the device was verified (1 on a\n"
		"      mismatch, a cancel or a timeout).  --no-wait returns at once;\n"
		"      the comparison is then a decision: see\n"
		"      `clawtilla decision list`.\n"
		"  bootstrap <agent> [--reset --yes] [--abandon-late]\n"
		"      Make the account's cross-signing keys and recovery key.  The\n"
		"      account password is read from the terminal (echo off) or\n"
		"      stdin, used once and never stored.  The recovery key is\n"
		"      printed once and kept 0600 under secrets.dir.  --reset\n"
		"      replaces existing keys: everyone who verified the agent sees\n"
		"      its identity reset, so it needs --yes as well.\n"
		"      --abandon-late bootstraps although the last one timed out and\n"
		"      may still finish; a key it sends afterwards is not written.\n"
		"  status <agent>\n"
		"      Whether the agent can verify, how many verifications are\n"
		"      open, and where its recovery key is kept (never the key).\n"
		"\n"
		"Examples:\n"
		"  clawtilla matrix verify chief @zach:example.org\n"
		"  clawtilla matrix verify chief @zach:example.org ABCDEFGHIJ\n"
		"  clawtilla matrix verify chief @zach:example.org --wait\n"
		"  clawtilla matrix verify chief @zach:example.org --no-wait\n"
		"  clawtilla decision list\n"
		"  clawtilla decision answer mxv-0f3c... match\n"
		"  clawtilla matrix bootstrap chief\n"
		"  printf '%%s\\n' \"$PASSWORD\" | clawtilla matrix bootstrap chief\n"
		"  clawtilla matrix status chief\n");
}

static JsonNode *
call(ClawtClient *client, const gchar *kind, JsonNode *payload)
{
	g_autoptr(GError) error = NULL;
	JsonNode *reply;

	reply = clawt_client_request_full(client, kind, payload,
	                                  CLI_MATRIX_WAIT_SECONDS, &error);
	if (reply == NULL)
		g_printerr("clawtilla: %s\n", error->message);

	return reply;
}

static const gchar *
member(JsonObject *object, const gchar *name, const gchar *fallback)
{
	const gchar *value = (object != NULL)
		? json_object_get_string_member_with_default(object, name, NULL)
		: NULL;

	return value != NULL ? value : fallback;
}

/* ── Following a flow ────────────────────────────────────────────── */

/*
 * What the event handler and the terminal leave for the loop.  The
 * event stream is read on the client's context, and so is the terminal:
 * a cancel from the other side must close the prompt while the person is
 * still looking at it, so the answer is never read with a blocking
 * fgets() that would hold the events back until somebody typed.
 */
typedef struct {
	gboolean   relist;      /* a card was asked or moved on */
	GPtrArray *settled;     /* "id\x1fanswer", in arrival order */
	GQueue     lines;       /* what was typed, oldest first */
	gboolean   eof;         /* nothing more will be typed */
} FollowInbox;

static void
on_follow_event(ClawtClient *client, ClawtEvent *event, gpointer user_data)
{
	FollowInbox *inbox = user_data;
	const gchar *kind = clawt_event_get_kind(event);
	const gchar *id = clawt_event_get_detail(event, "decision");

	(void)client;

	if (!clawt_verify_decision_id_is_one(id))
		return;

	if (g_strcmp0(kind, "decision.asked") == 0)
		inbox->relist = TRUE;
	else if (g_strcmp0(kind, "decision.settled") == 0) {
		const gchar *answer = clawt_event_get_detail(event, "answer");

		g_ptr_array_add(inbox->settled,
		                g_strconcat(id, "\x1f", answer != NULL ? answer : "",
		                            NULL));
	}
}

/* A line typed: queued until a question takes it. */
static gboolean
on_follow_input(GIOChannel *channel, GIOCondition condition,
                gpointer user_data)
{
	FollowInbox *inbox = user_data;
	gchar *line = NULL;
	GIOStatus status;

	(void)condition;

	status = g_io_channel_read_line(channel, &line, NULL, NULL, NULL);

	if (status == G_IO_STATUS_NORMAL && line != NULL) {
		g_queue_push_tail(&inbox->lines, line);
		return G_SOURCE_CONTINUE;
	}

	g_free(line);

	if (status == G_IO_STATUS_AGAIN)
		return G_SOURCE_CONTINUE;

	inbox->eof = TRUE;

	return G_SOURCE_REMOVE;
}

/* Whether @prompt is the flow this command follows. */
static gboolean
follow_is_ours(ClawtVerifyPrompt *prompt, const gchar *flow_id)
{
	return flow_id == NULL ||
	       g_strcmp0(clawt_verify_prompt_get_flow_id(prompt), flow_id) == 0;
}

/* The question a stage asks, or %NULL when it asks nothing. */
static const gchar *
follow_question(ClawtVerifyPrompt *prompt)
{
	if (clawt_verify_prompt_get_sent(prompt) != NULL)
		return NULL;

	switch (clawt_verify_prompt_get_stage(prompt)) {
	case CLAWT_VERIFY_STAGE_COMPARE:
		return "Do they match? [y/n/c] ";
	case CLAWT_VERIFY_STAGE_REQUESTED:
		return "Accept? [a/c] ";
	case CLAWT_VERIFY_STAGE_INCOMPLETE:
		return "Cancel it? [c] ";
	case CLAWT_VERIFY_STAGE_WAITING:
		return NULL;
	}

	return NULL;
}

/* Prints where the flow is: the emoji and numbers when there are some. */
static void
follow_show(ClawtVerifyPrompt *prompt, FILE *out)
{
	g_autofree gchar *emoji = clawt_verify_prompt_emoji_line(prompt);
	g_autofree gchar *numbers = clawt_verify_prompt_decimals_line(prompt);

	fprintf(out, "%s\n", clawt_verify_prompt_status(prompt));
	/* Why it will not go on, which "waiting" does not say: Element Web
	 * verifies in plaintext, and that waited here for ever. */
	if (clawt_verify_prompt_get_hint(prompt) != NULL)
		fprintf(out, "Note: %s\n", clawt_verify_prompt_get_hint(prompt));

	if (clawt_verify_prompt_get_stage(prompt) == CLAWT_VERIFY_STAGE_COMPARE &&
	    clawt_verify_prompt_get_sent(prompt) == NULL) {
		fprintf(out, "\n  %s\n", emoji);
		if (numbers != NULL)
			fprintf(out, "  %s\n", numbers);
		fprintf(out, "\n");
	}

	if (follow_question(prompt) != NULL)
		fputs(follow_question(prompt), out);

	fflush(out);
}

static gboolean
on_follow_wake(gpointer data)
{
	(void)data;

	return G_SOURCE_CONTINUE;
}

int
clawt_cli_matrix_follow(ClawtClient *client,
                        const gchar *agent,
                        const gchar *flow_id,
                        gint         in_fd,
                        FILE        *out,
                        guint        timeout_seconds)
{
	g_autoptr(ClawtVerifyPrompts) prompts = clawt_verify_prompts_new();
	g_autoptr(GMainContext) context = g_main_context_ref_thread_default();
	g_autoptr(ClawtVerifyPrompt) asking = NULL;
	g_autofree gchar *ours = NULL;
	g_autoptr(GIOChannel) channel = NULL;
	FollowInbox inbox;
	GSource *input;
	GSource *wake;
	gint64 deadline;
	gulong handler;
	int status = EXIT_FAILURE;
	gboolean done = FALSE;

	memset(&inbox, 0, sizeof(inbox));
	inbox.relist = TRUE;
	inbox.settled = g_ptr_array_new_with_free_func(g_free);
	g_queue_init(&inbox.lines);
	handler = g_signal_connect(client, "event", G_CALLBACK(on_follow_event),
	                           &inbox);

	/* Subscribed first, then listed, so a flow that already moved on is seen. */
	if (!clawt_client_subscribe(client, 0, NULL, NULL)) {
		fprintf(out, "clawtilla: could not follow the event stream; the "
		        "verification is in `clawtilla decision list`.\n");
		g_signal_handler_disconnect(client, handler);
		g_ptr_array_unref(inbox.settled);
		return EXIT_FAILURE;
	}

	channel = g_io_channel_unix_new(in_fd);
	g_io_channel_set_close_on_unref(channel, FALSE);
	g_io_channel_set_encoding(channel, NULL, NULL);
	input = g_io_create_watch(channel, G_IO_IN | G_IO_HUP | G_IO_ERR);
	g_source_set_callback(input, (GSourceFunc)(void (*)(void))on_follow_input,
	                      &inbox, NULL);
	g_source_attach(input, context);

	/* A ceiling on each wait, so the deadline is looked at. */
	wake = g_timeout_source_new_seconds(1);
	g_source_set_callback(wake, on_follow_wake, NULL, NULL);
	g_source_attach(wake, context);
	deadline = g_get_monotonic_time() +
	           (gint64)timeout_seconds * G_USEC_PER_SEC;

	while (!done) {
		guint i;

		/* Settled first: a close says how it ended, a listing cannot. */
		for (i = 0; i < inbox.settled->len && !done; i++) {
			g_auto(GStrv) parts = g_strsplit(
				g_ptr_array_index(inbox.settled, i), "\x1f", 2);
			ClawtVerifyChange *change = clawt_verify_prompts_take_settled(
				prompts, parts[0], parts[1]);

			if (change != NULL && ours != NULL &&
			    g_strcmp0(parts[0], ours) == 0) {
				fprintf(out, "\n%s\n", change->outcome_text);
				status = (change->outcome == CLAWT_VERIFY_OUTCOME_VERIFIED)
					? EXIT_SUCCESS : EXIT_FAILURE;
				done = TRUE;
			}

			clawt_verify_change_free(change);
		}
		g_ptr_array_set_size(inbox.settled, 0);

		if (!done && inbox.relist) {
			g_autoptr(GError) error = NULL;
			g_autoptr(JsonNode) reply = NULL;
			g_autoptr(GPtrArray) changes = NULL;
			JsonObject *root;

			inbox.relist = FALSE;
			reply = clawt_client_request(client, "decision.list", NULL,
			                             &error);
			root = (reply != NULL && JSON_NODE_HOLDS_OBJECT(reply))
				? json_node_get_object(reply) : NULL;
			changes = clawt_verify_prompts_take_list(prompts,
				(root != NULL && json_object_has_member(root, "decisions"))
					? json_object_get_array_member(root, "decisions")
					: NULL,
				agent);

			for (i = 0; i < changes->len && !done; i++) {
				ClawtVerifyChange *change = g_ptr_array_index(changes, i);
				const gchar *id =
					clawt_verify_prompt_get_decision_id(change->prompt);

				if (!follow_is_ours(change->prompt, flow_id))
					continue;

				if (ours == NULL)
					ours = g_strdup(id);

				if (g_strcmp0(id, ours) != 0)
					continue;

				if (change->kind == CLAWT_VERIFY_CHANGE_CLOSE) {
					fprintf(out, "\n%s\n", change->outcome_text);
					done = TRUE;
					break;
				}

				g_clear_pointer(&asking, clawt_verify_prompt_unref);
				if (follow_question(change->prompt) != NULL)
					asking = clawt_verify_prompt_ref(change->prompt);
				follow_show(change->prompt, out);
			}
		}

		/* A typed answer, taken only while a question is open. */
		while (!done && asking != NULL && !g_queue_is_empty(&inbox.lines)) {
			g_autofree gchar *line = g_queue_pop_head(&inbox.lines);
			const gchar *wire = clawt_verify_answer_from_reply(line);
			g_autoptr(GError) error = NULL;
			g_autoptr(JsonNode) answered = NULL;

			if (wire == NULL || !clawt_verify_prompt_offers(asking, wire)) {
				fprintf(out, "Answer one of the letters shown. %s",
				        follow_question(asking));
				fflush(out);
				continue;
			}

			answered = clawt_client_request(client, "decision.answer",
				clawt_ipc_payload_new("decision", ours, "answer", wire,
				                      "via", CLAWT_DECISION_VIA_CLI, NULL),
				&error);

			if (answered == NULL) {
				fprintf(out, "clawtilla: %s\n%s", error != NULL
				        ? error->message : "the answer was not taken",
				        follow_question(asking));
				fflush(out);
				continue;
			}

			fprintf(out, "Sent \"%s\".\n", clawt_verify_answer_label(wire));
			fflush(out);
			g_clear_pointer(&asking, clawt_verify_prompt_unref);
		}

		if (!done && asking != NULL && inbox.eof &&
		    g_queue_is_empty(&inbox.lines)) {
			fprintf(out, "\nNo answer read; the verification stays in "
			        "`clawtilla decision list`.\n");
			break;
		}

		if (done)
			break;

		if (g_get_monotonic_time() >= deadline) {
			fprintf(out, "\nTimed out waiting; the verification stays in "
			        "`clawtilla decision list`.\n");
			break;
		}

		/* Waits inside GLib: an event or a line wakes it. */
		g_main_context_iteration(context, TRUE);
	}

	g_source_destroy(wake);
	g_source_unref(wake);
	g_source_destroy(input);
	g_source_unref(input);
	g_signal_handler_disconnect(client, handler);
	g_ptr_array_unref(inbox.settled);
	g_queue_clear_full(&inbox.lines, g_free);
	fflush(out);

	return status;
}

static int
do_verify(int argc, char *argv[], ClawtCliConnectFunc connect)
{
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(GPtrArray) words = g_ptr_array_new();
	JsonObject *flow;
	gboolean wait;
	int i;

	/*
	 * Waiting is the default only on a terminal at both ends: a script
	 * piping the output keeps the command it always had, one that
	 * returns at once.
	 */
	wait = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);

	for (i = 3; i < argc; i++) {
		if (g_strcmp0(argv[i], "--wait") == 0)
			wait = TRUE;
		else if (g_strcmp0(argv[i], "--no-wait") == 0)
			wait = FALSE;
		else
			g_ptr_array_add(words, argv[i]);
	}

	if (words->len < 2 || words->len > 3) {
		g_printerr("Usage: clawtilla matrix verify <agent> <@user:server> "
		           "[DEVICE] [--wait|--no-wait]\n");
		return EXIT_FAILURE;
	}

	client = connect();
	if (client == NULL)
		return EXIT_FAILURE;

	reply = call(client, "matrix.verify.start",
		words->len == 3
			? clawt_ipc_payload_new("agent", g_ptr_array_index(words, 0),
			                        "user", g_ptr_array_index(words, 1),
			                        "device", g_ptr_array_index(words, 2),
			                        NULL)
			: clawt_ipc_payload_new("agent", g_ptr_array_index(words, 0),
			                        "user", g_ptr_array_index(words, 1),
			                        NULL));
	if (reply == NULL)
		return EXIT_FAILURE;

	flow = json_object_has_member(json_node_get_object(reply), "verification")
		? json_object_get_object_member(json_node_get_object(reply),
		                                "verification")
		: NULL;

	if (!wait) {
		g_print("Asked %s to verify %s's device (flow %s, %s).\n"
		        "Compare the emoji with `clawtilla decision list`, and "
		        "answer with `clawtilla decision answer <id> match`.\n",
		        (const gchar *)g_ptr_array_index(words, 1),
		        (const gchar *)g_ptr_array_index(words, 0),
		        member(flow, "id", "?"), member(flow, "state", "requested"));
		return EXIT_SUCCESS;
	}

	g_print("Asked %s to verify %s's device; waiting for them.\n",
	        (const gchar *)g_ptr_array_index(words, 1),
	        (const gchar *)g_ptr_array_index(words, 0));

	return clawt_cli_matrix_follow(client, g_ptr_array_index(words, 0),
	                               member(flow, "id", NULL), STDIN_FILENO,
	                               stdout, CLI_MATRIX_FOLLOW_SECONDS);
}

static int
do_bootstrap(int argc, char *argv[], ClawtCliConnectFunc connect,
             ClawtCliSecretFunc read_secret)
{
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(JsonBuilder) builder = NULL;
	g_autofree gchar *prompt = NULL;
	gboolean reset = FALSE;
	gboolean yes = FALSE;
	gboolean abandon = FALSE;
	gchar *password;
	JsonObject *root;
	const gchar *key;
	int i;

	if (argc < 4) {
		g_printerr("Usage: clawtilla matrix bootstrap <agent> "
		           "[--reset --yes] [--abandon-late]\n");
		return EXIT_FAILURE;
	}

	for (i = 4; i < argc; i++) {
		if (g_strcmp0(argv[i], "--reset") == 0)
			reset = TRUE;
		else if (g_strcmp0(argv[i], "--yes") == 0)
			yes = TRUE;
		else if (g_strcmp0(argv[i], "--abandon-late") == 0)
			abandon = TRUE;
		else {
			g_printerr("clawtilla: unknown option %s\n", argv[i]);
			return EXIT_FAILURE;
		}
	}

	if (reset && !yes) {
		g_printerr("clawtilla: --reset gives %s new cross-signing keys: "
		           "everyone who verified it sees its identity reset.  "
		           "Add --yes to do it.\n", argv[3]);
		return EXIT_FAILURE;
	}

	client = connect();
	if (client == NULL)
		return EXIT_FAILURE;

	prompt = g_strdup_printf("Matrix account password for %s: ", argv[3]);
	password = read_secret(prompt);
	if (password == NULL || *password == '\0') {
		g_printerr("clawtilla: no password given\n");
		free(password);
		return EXIT_FAILURE;
	}

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "agent");
	json_builder_add_string_value(builder, argv[3]);
	json_builder_set_member_name(builder, "password");
	json_builder_add_string_value(builder, password);
	if (reset) {
		json_builder_set_member_name(builder, "reset");
		json_builder_add_boolean_value(builder, TRUE);
	}
	if (abandon) {
		json_builder_set_member_name(builder, "abandon_late");
		json_builder_add_boolean_value(builder, TRUE);
	}
	json_builder_end_object(builder);

	/*
	 * Read once, sent once.  This copy is wiped, and so is the request
	 * line ClawtClient writes; the JSON builder's own copy is freed
	 * unwiped.
	 */
	explicit_bzero(password, strlen(password));
	free(password);

	reply = call(client, "matrix.verify.bootstrap",
	             json_builder_get_root(builder));
	if (reply == NULL)
		return EXIT_FAILURE;

	root = json_node_get_object(reply);
	key = member(root, "recovery_key", NULL);

	g_print("Cross-signing is set up for %s.\n"
	        "Recovery key (shown this once; write it down):\n\n  %s\n\n",
	        argv[3], key != NULL ? key : "?");
	if (member(root, "recovery_key_file", NULL) != NULL)
		g_print("A copy is kept, 0600, at %s\n",
		        member(root, "recovery_key_file", "?"));
	else
		g_print("No copy could be kept: %s\n",
		        member(root, "recovery_key_file_error", "not said"));

	if (key != NULL)
		explicit_bzero((gchar *)key, strlen(key));

	return EXIT_SUCCESS;
}

static int
do_status(int argc, char *argv[], ClawtCliConnectFunc connect)
{
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonNode) reply = NULL;
	JsonObject *root;

	if (argc != 4) {
		g_printerr("Usage: clawtilla matrix status <agent>\n");
		return EXIT_FAILURE;
	}

	client = connect();
	if (client == NULL)
		return EXIT_FAILURE;

	reply = call(client, "matrix.verify.status",
	             clawt_ipc_payload_new("agent", argv[3], NULL));
	if (reply == NULL)
		return EXIT_FAILURE;

	root = json_node_get_object(reply);
	g_print("agent:         %s\n"
	        "linked:        %s\n"
	        "can verify:    %s\n"
	        "open:          %" G_GINT64_FORMAT "\n"
	        "recovery key:  %s%s\n",
	        argv[3],
	        json_object_get_boolean_member_with_default(root, "linked",
	                                                    FALSE) ? "yes" : "no",
	        json_object_get_boolean_member_with_default(root, "can_verify",
	                                                    FALSE) ? "yes" : "no",
	        json_object_get_int_member_with_default(root, "open", 0),
	        json_object_get_boolean_member_with_default(root,
	                "recovery_key_saved", FALSE)
	            ? "kept at " : "none kept yet",
	        json_object_get_boolean_member_with_default(root,
	                "recovery_key_saved", FALSE)
	            ? member(root, "recovery_key_file", "?") : "");

	return EXIT_SUCCESS;
}

int
clawt_cli_matrix(int                  argc,
                 char                *argv[],
                 ClawtCliConnectFunc  connect,
                 ClawtCliSecretFunc   read_secret)
{
	const gchar *verb = (argc > 2) ? argv[2] : NULL;

	if (verb == NULL || g_strcmp0(verb, "-h") == 0 ||
	    g_strcmp0(verb, "--help") == 0 || g_strcmp0(verb, "help") == 0) {
		print_help();
		return verb == NULL ? EXIT_FAILURE : EXIT_SUCCESS;
	}

	if (g_strcmp0(verb, "verify") == 0)
		return do_verify(argc, argv, connect);

	if (g_strcmp0(verb, "bootstrap") == 0)
		return do_bootstrap(argc, argv, connect, read_secret);

	if (g_strcmp0(verb, "status") == 0)
		return do_status(argc, argv, connect);

	g_printerr("clawtilla: unknown matrix verb '%s'\n", verb);
	print_help();
	return EXIT_FAILURE;
}
