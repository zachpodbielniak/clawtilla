/*
 * clawt-condition-leaves.c - The condition leaves that need a service
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * clawt-condition-eval.c registers a stub for each kind here, and
 * clawt_condition_register_service_leaves() replaces those stubs
 * through the same leaf table.  Nothing here walks a tree, keeps state
 * or decides a wake: each leaf validates its fields, asks the context
 * for one fact (or runs one command on the routine agent's own
 * computer), and compares.
 *
 * crispy runs a C snippet with crispy on the routine agent's own
 * computer, never in the daemon.  See eval_crispy() for why, and for
 * how a snippet that never returns is stopped.
 */

#include "clawtilla.h"
#include "wait/clawt-condition-private.h"
#include "wait/clawt-wait.h"

#include <string.h>

/* ── crispy ──────────────────────────────────────────────────────── */

/*
 * The largest inline snippet, in bytes.  It travels as one argv element
 * (`--inline=CODE`), and a check that needs more than this belongs in a
 * file in the workspace.
 */
#define CRISPY_CODE_MAX (16 * 1024)

/*
 * The longest a crispy check may be given, in seconds.  A worker thread
 * is held for the length of the check; this bounds how long one
 * routine can hold it, whatever its timeout says.
 */
#define CRISPY_TIMEOUT_MAX (300)

/*
 * How long after the TERM at the timeout the snippet is sent KILL, and
 * how much longer than that the daemon waits for the computer to say
 * so.  The second is only a backstop: the kill happens on the computer.
 */
#define CRISPY_KILL_AFTER_SECONDS (2)
#define CRISPY_EXEC_SLACK_SECONDS (10)

/* The message a snippet may add after true or false, in bytes. */
#define CRISPY_MESSAGE_MAX (1024)

static const gchar *const CRISPY_FIELDS[] = {
	"kind", "for", "code", "path", "args", "timeout", NULL
};

/*
 * A crispy leaf is `code` (an inline snippet, crispy -i) or `path` (a
 * file in the agent's workspace), never both.  `args` are the snippet's
 * argv.  The timeout is the one every leaf has, capped at
 * CRISPY_TIMEOUT_MAX.
 */
static gboolean
valid_crispy(
	JsonObject   *fields,
	const gchar  *path,
	GError      **error
){
	g_autoptr(GError) local = NULL;
	const gchar *code;
	const gchar *file;
	gboolean has_code;
	gboolean has_file;

	if (!clawt_condition_leaf_known(fields, path, CRISPY_FIELDS, error))
		return FALSE;

	has_code = json_object_has_member(fields, "code");
	has_file = json_object_has_member(fields, "path");

	if (has_code == has_file) {
		clawt_condition_leaf_fail(error, path, "code",
		                          "give exactly one of code and path");
		return FALSE;
	}

	if (has_code) {
		code = clawt_condition_leaf_need_string(fields, "code", path,
		                                        error);

		if (code == NULL)
			return FALSE;

		if (strlen(code) > CRISPY_CODE_MAX) {
			clawt_condition_leaf_fail(error, path, "code",
			                          "is longer than 16 KiB; put it in a "
			                          "file in the workspace and use path");
			return FALSE;
		}
	} else {
		g_autofree gchar *refusal = NULL;

		file = clawt_condition_leaf_need_string(fields, "path", path, error);

		if (file == NULL)
			return FALSE;

		refusal = clawt_wait_path_refusal(file);

		if (refusal != NULL) {
			clawt_condition_leaf_fail(error, path, "path", refusal);
			return FALSE;
		}
	}

	if (json_object_has_member(fields, "args")) {
		JsonNode *args = json_object_get_member(fields, "args");
		JsonArray *array;
		guint i;

		if (args == NULL || !JSON_NODE_HOLDS_ARRAY(args)) {
			clawt_condition_leaf_fail(error, path, "args",
			                          "must be a list of strings");
			return FALSE;
		}

		array = json_node_get_array(args);

		for (i = 0; i < json_array_get_length(array); i++) {
			JsonNode *element = json_array_get_element(array, i);

			if (element == NULL || !JSON_NODE_HOLDS_VALUE(element) ||
			    json_node_get_value_type(element) != G_TYPE_STRING) {
				clawt_condition_leaf_fail(error, path, "args",
				                          "must be a list of strings");
				return FALSE;
			}
		}
	}

	if (!clawt_condition_leaf_check_timeout(fields, path, &local)) {
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	if (clawt_condition_leaf_timeout(fields) > CRISPY_TIMEOUT_MAX) {
		clawt_condition_leaf_fail(error, path, "timeout",
		                          "must be at most 300 seconds for crispy");
		return FALSE;
	}

	return TRUE;
}

/*
 * The argv a crispy leaf runs, on the agent's computer:
 *
 *   timeout --kill-after=2 N crispy --no-config --inline=CODE -- ARGS...
 *   timeout --kill-after=2 N crispy --no-config -- PATH ARGS...
 *
 * `timeout` is there because the kill has to happen on the computer.
 * A container's or a distrobox's exec is a pod-bridge call that runs to
 * completion; the daemon's deadline only stops *waiting* for it, so a
 * snippet that loops would keep running in the container, and keep a
 * bridge thread, for ever.  coreutils' timeout signals the whole
 * process group: TERM at N seconds, KILL two seconds later.
 *
 * `--inline=CODE` is one argument, and `--` ends crispy's options, so
 * neither a snippet nor an argument nor a path that starts with `-` is
 * read as one of crispy's flags.  `--no-config` keeps the check from
 * depending on whatever crispy config the computer happens to have.
 */
static GPtrArray *
crispy_argv(
	JsonObject *fields,
	guint       timeout
){
	GPtrArray *argv = g_ptr_array_new_with_free_func(g_free);

	g_ptr_array_add(argv, g_strdup("timeout"));
	g_ptr_array_add(argv, g_strdup_printf("--kill-after=%u",
	                                      (guint)CRISPY_KILL_AFTER_SECONDS));
	g_ptr_array_add(argv, g_strdup_printf("%u", timeout));
	g_ptr_array_add(argv, g_strdup("crispy"));
	g_ptr_array_add(argv, g_strdup("--no-config"));

	if (json_object_has_member(fields, "code")) {
		g_ptr_array_add(argv, g_strconcat(
			"--inline=", json_object_get_string_member(fields, "code"),
			NULL));
		g_ptr_array_add(argv, g_strdup("--"));
	} else {
		g_ptr_array_add(argv, g_strdup("--"));
		g_ptr_array_add(argv, g_strdup(
			json_object_get_string_member(fields, "path")));
	}

	if (json_object_has_member(fields, "args")) {
		JsonArray *args = json_node_get_array(
			json_object_get_member(fields, "args"));
		guint i;

		for (i = 0; i < json_array_get_length(args); i++)
			g_ptr_array_add(argv, g_strdup(
				json_array_get_string_element(args, i)));
	}

	g_ptr_array_add(argv, NULL);

	return argv;
}

/*
 * What the snippet answered.  Its last non-empty line of stdout starts
 * with `true` or `false`; anything after that word, trimmed, is the
 * message.  Nothing else is an answer: a snippet that printed neither
 * has not said whether the condition holds.
 */
static gboolean
crispy_answer(
	const gchar           *stdout_text,
	ClawtConditionResult  *out_result,
	gchar                **out_message
){
	g_auto(GStrv) lines = NULL;
	const gchar *last = NULL;
	const gchar *rest;
	gint i;

	*out_message = NULL;

	if (stdout_text == NULL)
		return FALSE;

	lines = g_strsplit(stdout_text, "\n", -1);

	for (i = (gint)g_strv_length(lines) - 1; i >= 0; i--) {
		g_strstrip(lines[i]);

		if (lines[i][0] != '\0') {
			last = lines[i];
			break;
		}
	}

	if (last == NULL)
		return FALSE;

	if (g_str_has_prefix(last, "true")) {
		*out_result = CLAWT_CONDITION_TRUE;
		rest = last + strlen("true");
	} else if (g_str_has_prefix(last, "false")) {
		*out_result = CLAWT_CONDITION_FALSE;
		rest = last + strlen("false");
	} else {
		return FALSE;
	}

	/* `trueish` is not true: the word has to end there. */
	if (*rest != '\0' && !g_ascii_isspace(*rest) && *rest != ':')
		return FALSE;

	if (*rest == ':')
		rest++;

	while (*rest != '\0' && g_ascii_isspace(*rest))
		rest++;

	if (*rest != '\0')
		*out_message = clawt_condition_leaf_cap_text(rest,
		                                             CRISPY_MESSAGE_MAX);

	return TRUE;
}

/*
 * A crispy check, on the routine agent's own computer.
 *
 * Why a child process there and not crispy in the daemon: crispy
 * compiles the snippet to a shared object and runs its main() in the
 * process that loaded it.  In the daemon that is the agent's code in
 * the daemon's address space, beside every agent's credentials, with
 * no way to stop a loop short of killing the daemon.  On the agent's
 * computer it is a process the computer's own confinement holds, the
 * same as the agent's own commands and the command leaf, and a process
 * can be killed.
 *
 * The computer has to be one that does not share the daemon's files.
 * A snippet is native code, which argument checks cannot see into, so
 * a host computer counts only under bwrap, and a distrobox (which
 * shares the operator's home) not at all.  The daemon answers which
 * computers count (the `crispy_host` fact); no computer is ERROR.
 *
 * ERROR, never FALSE, for: a computer that does not count, crispy or
 * timeout missing (127), a snippet that does not compile or returns
 * non-zero (crispy exits with main()'s value, and 1 for its own
 * failures, so the two cannot be told apart), the timeout (124, or 137
 * after the KILL), and stdout that is not an answer.
 */
static void
eval_crispy(
	ClawtConditionContext *ctx,
	JsonObject            *fields,
	const gchar           *path,
	JsonObject            *prior,
	JsonObject            *out_leaf,
	JsonObject            *out_prior
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) host = NULL;
	g_autoptr(GPtrArray) argv = NULL;
	g_autoptr(JsonObject) value = NULL;
	g_autofree gchar *stdout_text = NULL;
	g_autofree gchar *capped = NULL;
	g_autofree gchar *message = NULL;
	ClawtConditionResult answer = CLAWT_CONDITION_ERROR;
	gint exit_status = -1;
	guint timeout;

	(void)path;
	(void)prior;
	(void)out_prior;

	host = clawt_condition_leaf_ask(ctx, "crispy_host", fields, &error);

	if (host == NULL) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         error != NULL ? error->message
		                                       : "the computer was not read",
		                         NULL);
		return;
	}

	if (!json_object_has_member(host, "isolated") ||
	    !json_object_get_boolean_member(host, "isolated")) {
		const gchar *why = json_object_has_member(host, "reason")
		                   ? json_object_get_string_member(host, "reason")
		                   : NULL;

		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         why != NULL ? why
		                                     : "crispy needs a computer that "
		                                       "does not share the daemon's "
		                                       "files",
		                         NULL);
		return;
	}

	timeout = clawt_condition_leaf_timeout(fields);

	if (timeout > CRISPY_TIMEOUT_MAX)
		timeout = CRISPY_TIMEOUT_MAX;

	argv = crispy_argv(fields, timeout);

	if (!clawt_condition_leaf_run(ctx, (const gchar *const *)argv->pdata,
	                              timeout + CRISPY_KILL_AFTER_SECONDS +
	                                  CRISPY_EXEC_SLACK_SECONDS,
	                              &exit_status, &stdout_text, &error)) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         error != NULL ? error->message
		                                       : "crispy did not run",
		                         NULL);
		return;
	}

	value = json_object_new();
	capped = clawt_condition_leaf_cap_text(stdout_text,
	                                       CLAWT_CONDITION_STDOUT_CAP);
	json_object_set_int_member(value, "exit", exit_status);
	json_object_set_string_member(value, "stdout", capped);

	if (exit_status == 124 || exit_status == 128 + 9) {
		g_autofree gchar *why = g_strdup_printf(
			"the snippet ran past its %u-second timeout and was killed",
			timeout);

		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR, why,
		                         g_steal_pointer(&value));
		return;
	}

	if (exit_status == 127) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         "crispy (or timeout) is not installed on "
		                         "this computer",
		                         g_steal_pointer(&value));
		return;
	}

	if (exit_status != 0) {
		g_autofree gchar *why = g_strdup_printf(
			"crispy exited %d: the snippet did not compile, or it returned "
			"non-zero", exit_status);

		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR, why,
		                         g_steal_pointer(&value));
		return;
	}

	if (!crispy_answer(stdout_text, &answer, &message)) {
		clawt_condition_leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		                         "the snippet's last line of output did not "
		                         "start with true or false",
		                         g_steal_pointer(&value));
		return;
	}

	if (message != NULL)
		json_object_set_string_member(value, "message", message);

	clawt_condition_leaf_set(out_leaf, answer, NULL, g_steal_pointer(&value));
}

/* ── Registration ────────────────────────────────────────────────── */

void
clawt_condition_register_service_leaves(void)
{
	static const ClawtLeafOps rows[] = {
		{ "crispy", TRUE, valid_crispy, eval_crispy }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++)
		clawt_condition_register_leaf(&rows[i]);
}
