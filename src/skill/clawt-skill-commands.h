/*
 * clawt-skill-commands.h - `/name` in clawtilla's own chat
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The expansion happens **here, in the daemon**, and never in a client.
 * Both clients then send byte-identical text for the same `/name args`,
 * which is the only way the two can be said to have the same feature --
 * and there is one implementation of argument substitution rather than
 * two that agree until somebody types a `$`.
 *
 * ai-glib's #AiCommandSet already does all of this over a registry: it
 * turns a skill into a command, knows its description and argument hint,
 * and substitutes `$ARGUMENTS` and `$1`..`$9`.  clawtilla points it at
 * an agent's workspace and asks.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>

#include "clawt-types.h"
#include "config/clawt-config.h"

G_BEGIN_DECLS

/**
 * ClawtSkillCommand:
 * @name: what to type after the slash
 * @description: one line, for the completion popup
 * @argument_hint: (nullable): what to type after the name
 * @origin: which harness's directory it was found in
 *
 * One `/name` an agent's workspace offers.
 */
typedef struct {
    gchar *name;
    gchar *description;
    gchar *argument_hint;
    gchar *origin;
} ClawtSkillCommand;

void clawt_skill_command_free(ClawtSkillCommand *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtSkillCommand, clawt_skill_command_free)

/**
 * clawt_skill_commands_list:
 * @agent: the agent whose workspace to look in
 *
 * Every `/name` this agent's workspace offers, sorted by name.
 *
 * Read from the workspace rather than from the bindings, deliberately:
 * a skill somebody put in the workspace by hand is a command that
 * genuinely works, and a listing that only knew about clawtilla's own
 * links would offer a smaller set than the harness actually has.
 *
 * Returns: (transfer full) (element-type ClawtSkillCommand): the
 *   commands
 */
GPtrArray *clawt_skill_commands_list(ClawtAgentConfig *agent);

/**
 * clawt_skill_commands_expand:
 * @agent: the agent whose workspace to look in
 * @name: the command, with or without its leading slash
 * @arguments: (nullable): everything typed after it
 * @error: (out) (optional): return location for a #GError
 *
 * The text to send.  A skill is named rather than pasted
 * (clawt_skill_commands_invocation(), since 0.51.1); a command file is
 * expanded, with @arguments substituted.
 *
 * Substitution is ai-glib's, which walks the body and replaces the
 * placeholders it knows.  Nothing here reaches `printf`: a skill body is
 * a file somebody else wrote, and a `%s` in it is a percent and an ess.
 *
 * Returns: (transfer full) (nullable): the prompt, or %NULL with @error
 */
gchar *clawt_skill_commands_expand(ClawtAgentConfig  *agent,
                                   const gchar       *name,
                                   const gchar       *arguments,
                                   GError           **error);

/**
 * clawt_skill_commands_list_async:
 * @agent: the agent whose workspace to look in
 * @callback: (scope async): called on the caller's thread-default context
 * @user_data: data for @callback
 *
 * clawt_skill_commands_list() on a worker thread: what is read is a
 * directory the agent fills, and the daemon's loop is not to wait for it.
 * @agent is only used before this returns.
 *
 * Since: 0.106.0
 */
void clawt_skill_commands_list_async(ClawtAgentConfig    *agent,
                                     GAsyncReadyCallback  callback,
                                     gpointer             user_data);

/**
 * clawt_skill_commands_list_finish:
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (element-type ClawtSkillCommand): the
 *   commands
 *
 * Since: 0.106.0
 */
GPtrArray *clawt_skill_commands_list_finish(GAsyncResult  *result,
                                            GError       **error);

/**
 * clawt_skill_commands_expand_async:
 * @agent: the agent whose workspace to look in
 * @name: the command, with or without its leading slash
 * @arguments: (nullable): everything typed after it
 * @callback: (scope async): called on the caller's thread-default context
 * @user_data: data for @callback
 *
 * clawt_skill_commands_expand() on a worker thread.
 *
 * Since: 0.106.0
 */
void clawt_skill_commands_expand_async(ClawtAgentConfig    *agent,
                                       const gchar         *name,
                                       const gchar         *arguments,
                                       GAsyncReadyCallback  callback,
                                       gpointer             user_data);

/**
 * clawt_skill_commands_expand_finish:
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the prompt, or %NULL with @error
 *
 * Since: 0.106.0
 */
gchar *clawt_skill_commands_expand_finish(GAsyncResult  *result,
                                          GError       **error);

/**
 * clawt_skill_commands_invocation:
 * @name: the skill, with or without its leading slash
 * @arguments: (nullable): everything typed after it
 *
 * What `/name args` sends when @name is a skill (since 0.51.1): the line
 * `Use skill: <name>`, then the arguments on their own -- never the
 * skill's body.  The agent's harness has the skill installed and loads
 * it whole, scripts and reference files included; the transcript keeps
 * one line instead of the procedure.
 *
 * Returns: (transfer full): the message
 */
gchar *clawt_skill_commands_invocation(const gchar *name,
                                       const gchar *arguments);

/**
 * clawt_skill_command_line_is_command:
 * @line: (nullable): what somebody typed
 *
 * Whether @line looks like `/something` rather than a message.
 *
 * Returns: %TRUE when it should be resolved as a command
 */
gboolean clawt_skill_command_line_is_command(const gchar *line);

G_END_DECLS
