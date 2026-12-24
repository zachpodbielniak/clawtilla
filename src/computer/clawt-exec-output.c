/*
 * clawt-exec-output.c - A command's output, bounded while it is read
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "computer/clawt-exec-output.h"

#include <signal.h>
#include <string.h>

/* How long the pipes of a process that has exited are still read. */
#define DRAIN_AFTER_EXIT_MS (2000)

/* One read's worth; not a limit on anything. */
#define READ_CHUNK_BYTES (16 * 1024)

struct _ClawtExecOutput {
    GString *kept;
    gsize    limit;
    guint64  produced;
};

ClawtExecOutput *
clawt_exec_output_new(gsize limit)
{
    ClawtExecOutput *self = g_new0(ClawtExecOutput, 1);

    self->kept = g_string_new(NULL);
    self->limit = limit;

    return self;
}

void
clawt_exec_output_free(ClawtExecOutput *self)
{
    if (self == NULL)
        return;

    g_string_free(self->kept, TRUE);
    g_free(self);
}

void
clawt_exec_output_append(ClawtExecOutput *self,
                         const void      *data,
                         gsize            length)
{
    gsize room;

    g_return_if_fail(self != NULL);

    self->produced += length;

    if (self->limit == 0) {
        g_string_append_len(self->kept, data, (gssize)length);
        return;
    }

    /*
     * Only what fits.  The rest is counted for the marker and dropped
     * here, as it arrives -- the whole point: cutting after the read
     * had already held all of it.
     */
    room = (self->kept->len < self->limit) ? self->limit - self->kept->len
                                           : 0;

    if (room > 0)
        g_string_append_len(self->kept, data, (gssize)MIN(room, length));
}

guint64
clawt_exec_output_get_produced(ClawtExecOutput *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return self->produced;
}

gchar *
clawt_exec_output_finish(ClawtExecOutput *self,
                         gboolean        *out_truncated)
{
    g_autoptr(ClawtExecOutput) owned = self;
    g_autofree gchar *text = NULL;
    gboolean truncated;
    const gchar *bad = NULL;
    gsize kept;

    if (out_truncated != NULL)
        *out_truncated = FALSE;

    g_return_val_if_fail(self != NULL, NULL);

    truncated = self->produced > (guint64)self->kept->len;
    kept = self->kept->len;

    if (!g_utf8_validate_len(self->kept->str, kept, &bad)) {
        gsize at = (gsize)(bad - self->kept->str);

        /*
         * A cut that went through a character leaves the start of a
         * sequence at the end: that is the cut's doing, not the
         * command's, so the character goes with the rest.  Anything
         * else is what the command wrote.
         */
        if (truncated && kept - at < 4 &&
            g_utf8_get_char_validated(bad, (gssize)(kept - at)) ==
                (gunichar)-2) {
            kept = at;
        }
    }

    /*
     * Anything else that is not UTF-8 -- a NUL included, which the length
     * makes it look at -- becomes U+FFFD.  Refusing the text instead threw
     * away the exit status and the other stream of a command that had run,
     * and left the caller thinking it had not.
     */
    text = g_utf8_make_valid(self->kept->str, (gssize)kept);

    if (!truncated)
        return g_steal_pointer(&text);

    if (out_truncated != NULL)
        *out_truncated = TRUE;

    /*
     * The marker matters as much as the cut.  An agent handed a silently
     * shortened directory listing treats it as the whole thing and
     * reaches a confident wrong conclusion; one told it was cut short
     * asks a narrower question instead.
     */
    return g_strdup_printf(
        "%s\n\n[... output truncated at %" G_GSIZE_FORMAT " bytes; "
        "%" G_GUINT64_FORMAT " bytes were produced. Narrow the command to "
        "see the rest.]",
        text, self->limit, self->produced);
}

/* ── Running one command ─────────────────────────────────────────── */

typedef struct _Run Run;

typedef struct {
    Run             *run;
    GInputStream    *stream;
    ClawtExecOutput *output;
    gboolean         done;
    guint8           buffer[READ_CHUNK_BYTES];
} RunStream;

struct _Run {
    GSubprocess  *process;
    GMainContext *context;
    GCancellable *io_cancel;     /* ends the reads and the write */
    RunStream     out;
    RunStream     err;
    guint         pending;       /* async calls still out */
    gboolean      exited;
    gboolean      timed_out;
    gboolean      cancelled;
    gboolean      killing;
    guint         grace_seconds;
    GSource      *kill_source;
    GSource      *drain_source;
    GError       *error;
};

static void run_read_next(RunStream *stream);

static gboolean
run_streams_done(Run *run)
{
    return run->out.done && run->err.done;
}

static void
on_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
    RunStream *stream = user_data;
    Run *run = stream->run;
    g_autoptr(GError) error = NULL;
    gssize got;

    run->pending--;

    got = g_input_stream_read_finish(G_INPUT_STREAM(source), result, &error);

    if (got > 0) {
        clawt_exec_output_append(stream->output, stream->buffer, (gsize)got);
        run_read_next(stream);
        return;
    }

    /* EOF, a cancel at the end, or a pipe that broke: this stream is over. */
    stream->done = TRUE;
}

static void
run_read_next(RunStream *stream)
{
    stream->run->pending++;
    g_input_stream_read_async(stream->stream, stream->buffer,
                              sizeof stream->buffer, G_PRIORITY_DEFAULT,
                              stream->run->io_cancel, on_read, stream);
}

static void
on_input_written(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Run *run = user_data;

    run->pending--;

    /*
     * A command that exits without reading all of its input breaks the
     * pipe; that is the command's choice, not a failure of this one.
     */
    g_output_stream_write_all_finish(G_OUTPUT_STREAM(source), result, NULL,
                                     NULL);
    g_output_stream_close(G_OUTPUT_STREAM(source), NULL, NULL);
}

static gboolean
on_drain_deadline(gpointer user_data)
{
    Run *run = user_data;

    g_clear_pointer(&run->drain_source, g_source_unref);

    /*
     * The process is gone and its pipes are still open: a grandchild
     * holds them.  What it writes from here is not this command's
     * answer, and waiting for it would hold the turn as long as it
     * lives.
     */
    g_cancellable_cancel(run->io_cancel);

    return G_SOURCE_REMOVE;
}

static void
on_exited(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Run *run = user_data;

    run->pending--;
    g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
    run->exited = TRUE;

    if (!run_streams_done(run)) {
        run->drain_source = g_timeout_source_new(DRAIN_AFTER_EXIT_MS);
        g_source_set_callback(run->drain_source, on_drain_deadline, run,
                              NULL);
        g_source_attach(run->drain_source, run->context);
    }
}

/* The second stage: SIGTERM asked, this insists. */
static gboolean
on_kill_deadline(gpointer user_data)
{
    Run *run = user_data;

    g_clear_pointer(&run->kill_source, g_source_unref);

    if (!run->exited)
        g_subprocess_force_exit(run->process);

    return G_SOURCE_REMOVE;
}

/*
 * The first stage.  SIGTERM rather than SIGKILL, because a killed ssh
 * never gets to close its channel and a multiplexing master is left
 * holding one -- which the next command inherits.
 */
static void
run_begin_kill(Run *run)
{
    if (run->killing || run->exited)
        return;

    run->killing = TRUE;
    g_subprocess_send_signal(run->process, SIGTERM);

    run->kill_source = g_timeout_source_new_seconds(
        run->grace_seconds > 0 ? run->grace_seconds : 1);
    g_source_set_callback(run->kill_source, on_kill_deadline, run, NULL);
    g_source_attach(run->kill_source, run->context);
}

static gboolean
on_timeout(gpointer user_data)
{
    Run *run = user_data;

    /*
     * A command that has exited finished in time (VENTURE #906 item 3).
     * The loop can still be running for the drain after exit -- a
     * grandchild holding the pipes keeps it up to DRAIN_AFTER_EXIT_MS --
     * and a deadline falling in that window turned a finished run into
     * a timeout with its exit status and output thrown away.  The drain
     * deadline ends that wait on its own.
     */
    if (run->exited)
        return G_SOURCE_REMOVE;

    run->timed_out = TRUE;
    run_begin_kill(run);

    return G_SOURCE_REMOVE;
}

static gboolean
on_cancelled(GCancellable *cancellable, gpointer user_data)
{
    Run *run = user_data;

    (void)cancellable;

    run->cancelled = TRUE;
    run_begin_kill(run);

    return G_SOURCE_REMOVE;
}

static void
destroy_source(GSource **source)
{
    if (*source == NULL)
        return;

    g_source_destroy(*source);
    g_clear_pointer(source, g_source_unref);
}

gboolean
clawt_exec_run(const gchar * const  *argv,
               const gchar * const  *envp,
               const gchar          *input,
               guint                 timeout_seconds,
               guint                 grace_seconds,
               GCancellable         *cancellable,
               gint                 *exit_status,
               gchar               **stdout_text,
               gchar               **stderr_text,
               gboolean             *out_truncated,
               GError              **error)
{
    return clawt_exec_run_limited(argv, envp, input,
                                  CLAWT_COMPUTER_MAX_OUTPUT_BYTES,
                                  timeout_seconds, grace_seconds, cancellable,
                                  exit_status, stdout_text, stderr_text,
                                  out_truncated, error);
}

gboolean
clawt_exec_run_limited(const gchar * const  *argv,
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
                       GError              **error)
{
    g_autoptr(GSubprocessLauncher) launcher = NULL;
    g_autoptr(GMainContext) context = NULL;
    g_autofree gchar *out_text = NULL;
    g_autofree gchar *err_text = NULL;
    GSource *timeout_source = NULL;
    GSource *cancel_source = NULL;
    GSubprocessFlags flags;
    gboolean out_cut = FALSE;
    gboolean err_cut = FALSE;
    Run run;

    g_return_val_if_fail(argv != NULL && argv[0] != NULL, FALSE);

    if (out_truncated != NULL)
        *out_truncated = FALSE;

    if (cancellable != NULL && g_cancellable_is_cancelled(cancellable)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "the command was cancelled before it started");
        return FALSE;
    }

    flags = G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE;

    if (input != NULL)
        flags |= G_SUBPROCESS_FLAGS_STDIN_PIPE;

    launcher = g_subprocess_launcher_new(flags);

    if (envp != NULL)
        g_subprocess_launcher_set_environ(launcher, (gchar **)envp);

    memset(&run, 0, sizeof run);
    run.grace_seconds = grace_seconds;

    run.process = g_subprocess_launcher_spawnv(launcher, argv, error);

    if (run.process == NULL)
        return FALSE;

    /*
     * Its own context, pushed for the whole wait: every async call below
     * attaches to the thread-default, and this may run on a worker that
     * has none -- or on the daemon's thread, whose loop must not be
     * turned from in here.
     */
    context = g_main_context_new();
    g_main_context_push_thread_default(context);
    run.context = context;
    run.io_cancel = g_cancellable_new();

    run.out.run = &run;
    run.out.stream = g_subprocess_get_stdout_pipe(run.process);
    run.out.output = clawt_exec_output_new(stdout_limit);
    run.err.run = &run;
    run.err.stream = g_subprocess_get_stderr_pipe(run.process);
    run.err.output = clawt_exec_output_new(CLAWT_COMPUTER_MAX_OUTPUT_BYTES);

    run_read_next(&run.out);
    run_read_next(&run.err);

    if (input != NULL) {
        run.pending++;
        g_output_stream_write_all_async(g_subprocess_get_stdin_pipe(run.process),
                                        input, strlen(input),
                                        G_PRIORITY_DEFAULT, run.io_cancel,
                                        on_input_written, &run);
    }

    run.pending++;
    g_subprocess_wait_async(run.process, NULL, on_exited, &run);

    if (timeout_seconds > 0) {
        timeout_source = g_timeout_source_new_seconds(timeout_seconds);
        g_source_set_callback(timeout_source, on_timeout, &run, NULL);
        g_source_attach(timeout_source, context);
    }

    if (cancellable != NULL) {
        cancel_source = g_cancellable_source_new(cancellable);
        g_source_set_callback(cancel_source, G_SOURCE_FUNC(on_cancelled),
                              &run, NULL);
        g_source_attach(cancel_source, context);
    }

    /* Until it has exited and both pipes are done with. */
    while (!(run.exited && run_streams_done(&run)))
        g_main_context_iteration(context, TRUE);

    /* Then everything still out is called in, so nothing outlives @run. */
    g_cancellable_cancel(run.io_cancel);
    destroy_source(&timeout_source);
    destroy_source(&cancel_source);
    destroy_source(&run.kill_source);
    destroy_source(&run.drain_source);

    while (run.pending > 0)
        g_main_context_iteration(context, TRUE);

    g_main_context_pop_thread_default(context);

    out_text = clawt_exec_output_finish(g_steal_pointer(&run.out.output),
                                        &out_cut);
    err_text = clawt_exec_output_finish(g_steal_pointer(&run.err.output),
                                        &err_cut);

    g_clear_object(&run.io_cancel);

    if (run.timed_out) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
                    "'%s' did not finish within %u seconds and was stopped",
                    argv[0], timeout_seconds);
        g_clear_object(&run.process);
        return FALSE;
    }

    if (run.cancelled) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "Operation was cancelled");
        g_clear_object(&run.process);
        return FALSE;
    }

    if (exit_status != NULL) {
        if (g_subprocess_get_if_exited(run.process))
            *exit_status = g_subprocess_get_exit_status(run.process);
        else if (g_subprocess_get_if_signaled(run.process))
            *exit_status = 128 + g_subprocess_get_term_sig(run.process);
        else
            *exit_status = -1;
    }

    if (stdout_text != NULL)
        *stdout_text = g_steal_pointer(&out_text);

    if (stderr_text != NULL)
        *stderr_text = g_steal_pointer(&err_text);

    if (out_truncated != NULL)
        *out_truncated = out_cut || err_cut;

    g_clear_object(&run.process);

    return TRUE;
}
