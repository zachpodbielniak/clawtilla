/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once

#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * CLAWT_CLI_ROUTINE_OK:
 *
 * clawt_cli_routine_change_payload() built an IPC object.
 */
#define CLAWT_CLI_ROUTINE_OK (0)

/**
 * CLAWT_CLI_ROUTINE_HELP:
 *
 * The arguments asked for --help or -h. Nothing was built.
 */
#define CLAWT_CLI_ROUTINE_HELP (1)

/**
 * CLAWT_CLI_ROUTINE_LICENSE:
 *
 * The arguments asked for --license. Nothing was built.
 */
#define CLAWT_CLI_ROUTINE_LICENSE (2)

/**
 * clawt_cli_scalar_node:
 * @type: %CLAWT_SCHEMA_BOOLEAN or %CLAWT_SCHEMA_INT
 * @key: the setting, for the message
 * @text: what was typed after the `=`
 * @error: (out) (optional): why it was refused
 *
 * One value of a `key=value` argument, for the routine, trigger and
 * integration verbs alike.  Refused when it is not one: each verb read
 * `enabled=on` as false and `jitter_seconds=abc` as 0, and saved that
 * (VENTURE #1002).
 *
 * Returns: (transfer full) (nullable): the value, or %NULL with @error set
 */
JsonNode *clawt_cli_scalar_node(ClawtSchemaType   type,
                                const gchar      *key,
                                const gchar      *text,
                                GError          **error);

/**
 * clawt_cli_routine_change_help:
 *
 * The --help text for `routine add` and `routine set`, including the
 * conditional flags and examples.
 *
 * Returns: (transfer full): the help text
 */
gchar *clawt_cli_routine_change_help(void);

/**
 * clawt_cli_routine_change_payload:
 * @argc: count, including the program name
 * @argv: `clawtilla routine add|set ...`
 * @out_payload: (out) (transfer full): the routine.add or routine.update
 *   object
 * @out_method: (out) (transfer none): "routine.add" or "routine.update"
 * @error: (out) (optional): why the arguments were refused
 *
 * Turns the operator's flags, a routine file and key=value pairs into
 * the IPC object. Flags override key=value, which override the file.
 * The positional id overrides the file. --agent overrides a positional
 * agent. A condition is checked here, so a bad tree is refused before
 * the daemon sees it and the message starts with the field path.
 *
 * Returns: %CLAWT_CLI_ROUTINE_OK, %CLAWT_CLI_ROUTINE_HELP,
 *   %CLAWT_CLI_ROUTINE_LICENSE, or -1 with @error set
 */
gint clawt_cli_routine_change_payload(gint          argc,
                                      gchar       **argv,
                                      JsonNode    **out_payload,
                                      const gchar **out_method,
                                      GError      **error);

/**
 * clawt_cli_routine_history_payload:
 * @argc: count, including the program name
 * @argv: `clawtilla routine history ID [--limit N]`
 * @out_payload: (out) (transfer full): the routine.history object
 * @error: (out) (optional): why the arguments were refused
 *
 * --limit 0 is omitted: the daemon then returns the checks it keeps.
 *
 * Returns: %TRUE when @out_payload is set
 */
gboolean clawt_cli_routine_history_payload(gint       argc,
                                           gchar    **argv,
                                           JsonNode **out_payload,
                                           GError   **error);

/**
 * clawt_cli_routine_format_test:
 * @reply: a routine.test object
 *
 * One line for the result, whether it fired, and one line per leaf
 * (kind, result, value). "woke nobody" is printed only when fired is
 * false.
 *
 * Returns: (transfer full): the text
 */
gchar *clawt_cli_routine_format_test(JsonObject *reply);

/**
 * clawt_cli_routine_format_history:
 * @reply: a routine.history object
 *
 * Each check, oldest first, with its leaves and the suppress reason
 * when a true check did not fire.
 *
 * Returns: (transfer full): the text
 */
gchar *clawt_cli_routine_format_history(JsonObject *reply);

/**
 * clawt_cli_routine_format_list_check:
 * @history: a routine.history object, or %NULL
 *
 * The extra `routine list` line for a conditional routine: the newest
 * check, its result, and the last time a check fired.
 *
 * Returns: (transfer full): the line, including its newline
 */
gchar *clawt_cli_routine_format_list_check(JsonObject *history);

G_END_DECLS
