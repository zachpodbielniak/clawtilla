/*
 * clawt-ai-run.c - One tool-use conversation, with a turn cap
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "ai/clawt-ai-run-private.h"

typedef struct {
    gboolean  done;
    gchar    *reply;
    GError   *error;
} RunWait;

static void
on_run_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    RunWait *wait = user_data;

    wait->reply = ai_tool_executor_run_finish(AI_TOOL_EXECUTOR(source),
                                              result, &wait->error);
    wait->done = TRUE;
}

gchar *
clawt_ai_run_tools(AiToolExecutor *executor, AiProvider *provider,
                   GList *messages, const gchar *system_prompt,
                   guint max_turns, GCancellable *cancellable,
                   GError **error)
{
    g_autoptr(GMainContext) context = g_main_context_ref_thread_default();
    RunWait wait = { FALSE, NULL, NULL };

    g_return_val_if_fail(AI_IS_TOOL_EXECUTOR(executor), NULL);
    g_return_val_if_fail(AI_IS_PROVIDER(provider), NULL);

    /*
     * 0 for max_tokens: ai-glib's default reply length.  The turn cap
     * goes where it is a turn cap.
     */
    ai_tool_executor_run_async(executor, provider, messages, system_prompt,
                               0, (gint)max_turns, cancellable, on_run_done,
                               &wait);

    /*
     * The run captured this same context as its own, so every callback
     * it schedules arrives here; nothing else is waited on.  Cancelling
     * ends the run through the executor, which still calls back.
     */
    while (!wait.done)
        g_main_context_iteration(context, TRUE);

    if (wait.reply == NULL) {
        if (wait.error != NULL)
            g_propagate_error(error, wait.error);
        else
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_AI,
                                "the model's conversation ended with no "
                                "answer");
        return NULL;
    }

    g_clear_error(&wait.error);

    return wait.reply;
}
