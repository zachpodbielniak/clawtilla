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
 *   clawtilla matrix verify <agent> <@user:server> [DEVICE]
 *   clawtilla matrix bootstrap <agent> [--reset --yes]
 *   clawtilla matrix status <agent>
 *
 * The comparison itself is a decision: `clawtilla decision list` shows
 * the emoji, and `clawtilla decision answer <id> match` answers it.
 *
 * The password is read from a terminal with echo off, or from stdin --
 * never from the command line, which would put it in the shell history
 * and the process table.  It is wiped once sent.  The recovery key is
 * printed once, to stdout, with where its 0600 copy is kept.
 */

#include "matrix-verify.h"

#include <stdlib.h>
#include <string.h>

/*
 * How long a start or a bootstrap may take: the daemon gives the agent
 * and its homeserver three minutes (CLAWT_MATRIX_VERIFY_REQUEST_SECONDS)
 * and answers either way, so the CLI waits a little longer than that.
 */
#define CLI_MATRIX_WAIT_SECONDS (200)

static void
print_help(void)
{
	g_print(
		"Usage: clawtilla matrix <verb> ...\n"
		"\n"
		"Matrix device verification for an agent with an encrypted Matrix\n"
		"channel (libreclaw 0.42.0 built with MATRIX_GLIB=1).\n"
		"\n"
		"  verify <agent> <@user:server> [DEVICE]\n"
		"      Ask somebody to verify the agent's device.  With DEVICE, that\n"
		"      device is asked directly; without, an encrypted room you\n"
		"      share is.  The comparison is a decision: see\n"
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

static int
do_verify(int argc, char *argv[], ClawtCliConnectFunc connect)
{
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonNode) reply = NULL;
	JsonObject *flow;

	if (argc < 5 || argc > 6) {
		g_printerr("Usage: clawtilla matrix verify <agent> <@user:server> "
		           "[DEVICE]\n");
		return EXIT_FAILURE;
	}

	client = connect();
	if (client == NULL)
		return EXIT_FAILURE;

	reply = call(client, "matrix.verify.start",
		argc == 6
			? clawt_ipc_payload_new("agent", argv[3], "user", argv[4],
			                        "device", argv[5], NULL)
			: clawt_ipc_payload_new("agent", argv[3], "user", argv[4],
			                        NULL));
	if (reply == NULL)
		return EXIT_FAILURE;

	flow = json_object_get_object_member(json_node_get_object(reply),
	                                     "verification");
	g_print("Asked %s to verify %s's device (flow %s, %s).\n"
	        "Compare the emoji with `clawtilla decision list`, and answer "
	        "with `clawtilla decision answer <id> match`.\n",
	        argv[4], argv[3], member(flow, "id", "?"),
	        member(flow, "state", "requested"));

	return EXIT_SUCCESS;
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
