/*
 * clawt-ai-run-private.h - One tool-use conversation, with a turn cap
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Deliberately absent from <clawtilla.h> and from PUBLIC_HEADERS: the
 * summariser, the skill synthesizer and the agent designer share it, and
 * nothing outside the library calls it.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <ai-glib.h>

G_BEGIN_DECLS

/**
 * clawt_ai_run_tools: (skip)
 * @executor: the executor holding the tools
 * @provider: the provider to talk to
 * @messages: (element-type AiMessage): the opening messages
 * @system_prompt: (nullable): the system prompt
 * @max_turns: the most tool-use turns, or 0 for ai-glib's default
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Runs one conversation to the end on the calling thread's thread-default
 * context, iterating it until the answer arrives.
 *
 * ai_tool_executor_run() looks like the same call and is not: its fifth
 * argument is max_tokens, and it has no turn cap at all.  A turn cap
 * passed there capped every reply at that many tokens -- two for the
 * summariser, twenty for the synthesizer -- so a real model was cut off
 * before it could call a tool.  The asynchronous form is the one that
 * takes both, and this drives it.
 *
 * A caller on a worker must push a context of its own first: with none
 * pushed this is the global default, which is the daemon's loop.
 *
 * Returns: (transfer full) (nullable): the final text, or %NULL with
 *   @error set
 */
gchar *clawt_ai_run_tools(AiToolExecutor *executor, AiProvider *provider,
                          GList *messages, const gchar *system_prompt,
                          guint max_turns, GCancellable *cancellable,
                          GError **error);

G_END_DECLS
