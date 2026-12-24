/*
 * clawt-exec-output.h - A command's output, bounded while it is read
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Private: not in <clawtilla.h>, not scanned into the GIR.  Used by the
 * host, ssh and VM backends' exec, and by clawt_computer_truncate_output().
 *
 * Every backend used to read a command's whole output and cut it to
 * CLAWT_COMPUTER_MAX_OUTPUT_BYTES afterwards, so `yes` or `cat
 * /dev/zero` grew a buffer in the daemon until it ran out of memory
 * (VENTURE #786).  A ClawtExecOutput keeps the first @limit bytes, counts
 * the rest and drops them, and says how much was produced in the marker
 * the agent reads.  clawt_exec_run() is the one spawn-and-wait the ssh
 * and VM backends share: the output bounded as it arrives, a deadline
 * with a two-stage kill (VENTURE #752), and a cancellable honoured.
 */

#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

typedef struct _ClawtExecOutput ClawtExecOutput;

/*
 * clawt_exec_output_new:
 * @limit: the bytes kept; 0 keeps everything
 *
 * Returns: (transfer full): an empty accumulator
 *
 * Since: 0.96.0
 */
ClawtExecOutput *clawt_exec_output_new(gsize limit);

/*
 * clawt_exec_output_free:
 * @self: (nullable): the accumulator
 *
 * Since: 0.96.0
 */
void clawt_exec_output_free(ClawtExecOutput *self);

/*
 * clawt_exec_output_append:
 * @self: the accumulator
 * @data: (array length=length): bytes the command wrote
 * @length: how many
 *
 * Keeps what fits under the limit, counts all of it.
 *
 * Since: 0.96.0
 */
void clawt_exec_output_append(ClawtExecOutput *self,
                              const void      *data,
                              gsize            length);

/*
 * clawt_exec_output_get_produced:
 * @self: the accumulator
 *
 * Returns: every byte appended, kept or not
 *
 * Since: 0.96.0
 */
guint64 clawt_exec_output_get_produced(ClawtExecOutput *self);

/*
 * clawt_exec_output_finish:
 * @self: (transfer full): the accumulator, freed
 * @out_truncated: (out) (optional): whether anything was dropped
 *
 * The kept text, with the truncation marker when anything was dropped.
 * A cut never splits a UTF-8 sequence, and a byte that is not UTF-8 is
 * U+FFFD in the text.
 *
 * Returns: (transfer full): the text, always valid UTF-8
 *
 * Since: 0.96.0
 */
gchar *clawt_exec_output_finish(ClawtExecOutput *self,
                                gboolean        *out_truncated);

/*
 * clawt_exec_run:
 * @argv: (array zero-terminated=1): the program and its arguments
 * @envp: (array zero-terminated=1) (nullable): its environment, or %NULL
 *   for the daemon's
 * @input: (nullable): text for its stdin, which is then closed; %NULL for
 *   none (stdin is /dev/null)
 * @timeout_seconds: SIGTERM after this long, SIGKILL @grace_seconds later;
 *   0 for no deadline
 * @grace_seconds: between the two signals
 * @cancellable: (nullable): stops the command the same way
 * @exit_status: (out) (optional): its exit status, or 128 plus the signal
 *   that ended it
 * @stdout_text: (out) (optional) (transfer full): bounded stdout
 * @stderr_text: (out) (optional) (transfer full): bounded stderr
 * @out_truncated: (out) (optional): whether either was cut
 * @error: return location for a #GError
 *
 * Runs @argv and waits for it on a private main context, so it can be
 * called from any worker thread.  Each stream is bounded at
 * %CLAWT_COMPUTER_MAX_OUTPUT_BYTES as it is read.  A process that has
 * exited is waited on for its pipes for two more seconds at most: a
 * grandchild that inherited them does not hold the caller.
 *
 * Returns: %TRUE if it ran and exited; %FALSE with %CLAWT_ERROR_TIMEOUT
 *   at the deadline, %G_IO_ERROR_CANCELLED when cancelled, or another
 *   error if it could not be started
 *
 * Since: 0.96.0
 */
gboolean clawt_exec_run(const gchar * const  *argv,
                        const gchar * const  *envp,
                        const gchar          *input,
                        guint                 timeout_seconds,
                        guint                 grace_seconds,
                        GCancellable         *cancellable,
                        gint                 *exit_status,
                        gchar               **stdout_text,
                        gchar               **stderr_text,
                        gboolean             *out_truncated,
                        GError              **error);

/*
 * clawt_exec_run_limited:
 * @stdout_limit: the bytes of stdout kept, in place of
 *   %CLAWT_COMPUTER_MAX_OUTPUT_BYTES
 *
 * clawt_exec_run() for output an agent never reads, which may be larger
 * than what one is shown: a picture in base64.  stderr keeps the usual
 * limit.
 *
 * Returns: as clawt_exec_run()
 *
 * Since: 0.102.0
 */
gboolean clawt_exec_run_limited(const gchar * const  *argv,
                                const gchar * const  *envp,
                                const gchar          *input,
                                gsize                 stdout_limit,
                                guint                 timeout_seconds,
                                guint                 grace_seconds,
                                GCancellable         *cancellable,
                                gint                 *exit_status,
                                gchar               **stdout_text,
                                gchar               **stderr_text,
                                gboolean             *out_truncated,
                                GError              **error);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtExecOutput, clawt_exec_output_free)

G_END_DECLS
