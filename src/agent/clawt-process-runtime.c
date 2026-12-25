/*
 * clawt-process-runtime.c - Supervising a libreclaw child process
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <signal.h>
#include "agent/clawt-process-runtime.h"
#include "agent/clawt-matrix-state.h"

#include <string.h>
#include <libreclaw.h>

/* A stop that answers later (process_runtime_stop_async()). */
typedef struct {
    GPtrArray   *tasks;    /* GTask, owned: everybody who asked */
    GSubprocess *child;    /* owned; NULL while a start is still landing */
    GSource     *timer;    /* the grace, then the wait for the kill */
    gboolean     killed;
} ProcessStop;

struct _ClawtProcessRuntime {
    ClawtAgentRuntime parent_instance;

    gchar        *binary;
    gchar        *config_path;

    /*
     * Whether the agent's Matrix channel is libreclaw's matrix-glib one,
     * set by the daemon before each start: a libreclaw built without it
     * is then refused rather than started without its rooms.
     */
    gboolean      wants_matrix_glib;
    GHashTable   *environment;
    GHashTable   *display;      /* a display computer's variables, on top */
    GStrv         display_binds; /* its sockets, for the next start */
    GStrv         display_bound; /* those in the box now */

    /*
     * `runtime.confine: bwrap`.  NULL runs the child as it always ran.
     * Set before each start by the daemon, from the configuration as it
     * stands then.
     */
    ClawtSandbox *sandbox;

    /*
     * Whether the child that is running was started in the sandbox.
     * Kept apart from `sandbox`, which may be replaced for the *next*
     * start while this child is still the one bwrap is holding -- and
     * what stop() and interrupt() must do depends on how this one was
     * started, not on how the next one will be.
     */
    gboolean      confined;

    /*
     * The libreclaw process inside the box, once found.  bwrap is the
     * child GSubprocess knows about; libreclaw is one or two levels below
     * it, depending on whether bwrap made itself an init.  Cached and
     * rechecked against the tree before each use, because a pid is only
     * an answer for as long as the process that held it is still there.
     */
    GPid          payload;

    /*
     * `runtime.network`.  Set before each start, with the sandbox:
     * anything but open is only given inside one.  `gate_socket` is the
     * agent's own egress-gate socket (gated only), `broker` the daemon's
     * provider-key broker, and `broker_agent` the id a token is
     * registered under for the child that is running, so its exit
     * revokes it.
     */
    ClawtRuntimeNetwork  network;
    gchar               *gate_socket;
    ClawtEgressBroker   *broker;
    gchar               *broker_agent;
    gchar               *relay;

    GSubprocess      *process;
    GCancellable     *cancellable;
    GDataInputStream *log_stream;
    gboolean          running;

    /*
     * Set only when the child has genuinely gone, which is not the same
     * as `running` -- that one was cleared the instant a SIGTERM was
     * *sent*, so a stop reported success while the process was still
     * there and the next start spawned a second one alongside it.
     */
    gboolean          exited;

    /*
     * When this child was sent SIGTERM (monotonic), or 0.  Every stop of
     * it shares the one grace: see ask_to_go().
     */
    gint64            term_sent_at;

    /* The stop somebody is waiting to be told of, or NULL. */
    ProcessStop      *stop_run;

    /*
     * Guards `exited` for a stop that cannot iterate the context the exit
     * arrives on, because another thread owns it: that stop waits on
     * @exit_cond, which on_process_exited() broadcasts.  See
     * wait_for_exit().
     */
    GMutex            exit_lock;
    GCond             exit_cond;

    /*
     * The context the child's exit will arrive on.
     *
     * g_subprocess_wait_async() completes on whatever was thread-default
     * when it was called, and stop() has to iterate *that* one -- it used
     * to ask for the thread-default again from a different call stack and
     * get a different answer.  On clawtillad both are the process default
     * and it worked by luck; under an embedded daemon, or from a GTask
     * callback (which pushes its own context), the exit arrived somewhere
     * stop() was not looking, so every clean shutdown waited out the full
     * grace period and then SIGKILLed a child that had already gone.
     */
    GMainContext     *context;

    /*
     * Exits seen for a child this runtime had already let go of.  See
     * on_process_exited(); it is a diagnostic, not a control.
     */
    guint superseded_exits;

    /*
     * The asynchronous start on its way (VENTURE #599), and whether a
     * stop that could not wait for it asked for it to be undone when it
     * lands.  A stop waits for it first: a start that forked after the
     * stop returned would leave a child nobody was asked to keep.
     */
    GTask            *start_task;
    gboolean          start_abandoned;

    /* Or by process_runtime_stop_begin(), whose stop does wait for it. */
    gboolean          go_when_started;
};

/*
 * How long a child gets to act on SIGTERM before it is killed: 5
 * seconds.  Long enough for libreclaw to close its channels, short enough
 * that stopping an agent is not something you wait on.
 */
#define STOP_GRACE_USEC  (5 * G_USEC_PER_SEC)

/*
 * How long to wait for a SIGKILLed child to be reaped.  Short, because
 * SIGKILL cannot be caught: anything that outlasts this is in
 * uninterruptible sleep and is not going to be helped by waiting longer.
 */
#define KILL_REAP_USEC   (2 * G_USEC_PER_SEC)

G_DEFINE_FINAL_TYPE(ClawtProcessRuntime, clawt_process_runtime,
                    CLAWT_TYPE_AGENT_RUNTIME)

static GPid spawned_pid(ClawtProcessRuntime *self);
static GPid confined_payload(ClawtProcessRuntime *self);
static void send_term(ClawtProcessRuntime *self);
static void ask_to_go(ClawtProcessRuntime *self);
static void stop_run_advance(ClawtProcessRuntime *self);
static void stop_run_wait(ClawtProcessRuntime *self, gint64 usec);
static void stop_run_finish(ClawtProcessRuntime *self);

ClawtProcessRuntime *
clawt_process_runtime_new(ClawtAgentConfig *config, const gchar *config_path)
{
    ClawtProcessRuntime *self;

    g_return_val_if_fail(config != NULL, NULL);
    g_return_val_if_fail(config_path != NULL, NULL);

    self = g_object_new(CLAWT_TYPE_PROCESS_RUNTIME, NULL);
    self->config_path = g_strdup(config_path);

    clawt_agent_runtime_bind_config(CLAWT_AGENT_RUNTIME(self), config);

    return self;
}

void
clawt_process_runtime_set_binary(ClawtProcessRuntime *self, const gchar *path)
{
    g_return_if_fail(CLAWT_IS_PROCESS_RUNTIME(self));

    g_free(self->binary);
    self->binary = g_strdup(path);
}

void
clawt_process_runtime_set_config_path(ClawtProcessRuntime *self,
                                      const gchar         *path)
{
    g_autofree gchar *copy = g_strdup(path);

    g_return_if_fail(CLAWT_IS_PROCESS_RUNTIME(self));
    g_return_if_fail(path != NULL);

    g_free(self->config_path);
    self->config_path = g_steal_pointer(&copy);
}

void
clawt_process_runtime_set_wants_matrix_glib(ClawtProcessRuntime *self,
                                            gboolean             wants)
{
    g_return_if_fail(CLAWT_IS_PROCESS_RUNTIME(self));

    self->wants_matrix_glib = wants;
}

/*
 * Refuses a libreclaw built without the matrix-glib channel for an agent
 * whose Matrix integration asks for it (VENTURE #717).
 *
 * Such a libreclaw refuses the channel and runs on, so the agent came up
 * looking configured and never heard its rooms -- and with new Matrix
 * integrations on matrix-glib by default, a `make MATRIX_GLIB=0` build or
 * a distribution's libreclaw made that the ordinary result.  A binary we
 * cannot read is let through with a warning: "it did not say" is not
 * "it said no", and refusing every start on a permissions problem would
 * be the wrong way round to be wrong.
 */
static gboolean
check_matrix_glib_binary(gboolean wants, const gchar *binary,
                         GError **error)
{
    g_autoptr(GError) local = NULL;
    gboolean has = FALSE;

    if (!wants)
        return TRUE;

    if (!clawt_libreclaw_has_matrix_glib(binary, &has, &local)) {
        g_warning("starting an agent on the matrix-glib channel without "
                  "knowing whether its libreclaw has it: %s",
                  local->message);
        return TRUE;
    }

    if (has)
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                "its Matrix channel is libreclaw's matrix-glib one "
                "(backend: matrix-glib or encryption: true), and %s was "
                "built without it, so the agent would run without its "
                "rooms. Rebuild libreclaw with `make` (MATRIX_GLIB=1 is "
                "the default; MATRIX_GLIB=0 leaves the channel out), set "
                "defaults.libreclaw_binary to one that has it, or set the "
                "integration's backend: libsoup (plain rooms only)",
                binary);
    return FALSE;
}

void
clawt_process_runtime_set_environment(ClawtProcessRuntime *self,
                                      GHashTable          *env)
{
    g_return_if_fail(CLAWT_IS_PROCESS_RUNTIME(self));

    g_clear_pointer(&self->environment, g_hash_table_unref);

    if (env != NULL)
        self->environment = g_hash_table_ref(env);
}

void
clawt_process_runtime_set_display_environment(ClawtProcessRuntime *self,
                                              GHashTable          *env)
{
    g_return_if_fail(CLAWT_IS_PROCESS_RUNTIME(self));

    g_clear_pointer(&self->display, g_hash_table_unref);

    if (env != NULL && g_hash_table_size(env) > 0)
        self->display = g_hash_table_ref(env);
}

void
clawt_process_runtime_set_display_binds(ClawtProcessRuntime *self,
                                        const gchar * const *paths)
{
    g_return_if_fail(CLAWT_IS_PROCESS_RUNTIME(self));

    g_clear_pointer(&self->display_binds, g_strfreev);
    if (paths != NULL && paths[0] != NULL)
        self->display_binds = g_strdupv((gchar **)paths);
}

void
clawt_process_runtime_set_sandbox(ClawtProcessRuntime *self,
                                  ClawtSandbox        *sandbox)
{
    g_return_if_fail(CLAWT_IS_PROCESS_RUNTIME(self));

    g_clear_object(&self->sandbox);

    if (sandbox != NULL)
        self->sandbox = g_object_ref(sandbox);
}

void
clawt_process_runtime_set_egress(ClawtProcessRuntime *self,
                                 ClawtRuntimeNetwork  network,
                                 const gchar         *gate_socket,
                                 ClawtEgressBroker   *broker)
{
    g_return_if_fail(CLAWT_IS_PROCESS_RUNTIME(self));

    self->network = network;
    g_free(self->gate_socket);
    self->gate_socket = g_strdup(gate_socket);
    g_clear_object(&self->broker);

    if (broker != NULL)
        self->broker = g_object_ref(broker);
}

void
clawt_process_runtime_set_relay_binary(ClawtProcessRuntime *self,
                                       const gchar         *path)
{
    g_return_if_fail(CLAWT_IS_PROCESS_RUNTIME(self));

    g_free(self->relay);
    self->relay = g_strdup(path);
}

/*
 * Stops the broker accepting the token minted for the child that was
 * running.  A token lives exactly as long as its process: one that
 * outlived it would be a key anybody who had read the old environment
 * could still spend.
 */
static void
revoke_broker_token(ClawtProcessRuntime *self)
{
    if (self->broker != NULL && self->broker_agent != NULL)
        clawt_egress_broker_revoke(self->broker, self->broker_agent);

    g_clear_pointer(&self->broker_agent, g_free);
}

/* ── Reading the child's output ──────────────────────────────────── */

static void read_next_line(ClawtProcessRuntime *self,
                           GDataInputStream    *stream);

static void
on_log_line(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ClawtProcessRuntime) self = user_data;
    g_autofree gchar *line = NULL;
    g_autoptr(GError) error = NULL;
    gsize length = 0;

    line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(source),
                                                result, &length, &error);

    if (line == NULL)
        return;

    clawt_agent_runtime_record_log_line(CLAWT_AGENT_RUNTIME(self), line);
    read_next_line(self, G_DATA_INPUT_STREAM(source));
}

static void
read_next_line(ClawtProcessRuntime *self, GDataInputStream *stream)
{
    /*
     * Deliberately not gated on `running`.  A short-lived agent exits
     * before its output has been drained, and stopping there loses exactly
     * the last thing it said -- which, when it died complaining about its
     * config, is the only line anybody wanted.  Reading continues until EOF
     * or cancellation.
     */
    if (stream == NULL || g_cancellable_is_cancelled(self->cancellable))
        return;

    /*
     * The read holds a reference, so a runtime released while its child is
     * still writing is not finalized under the callback.
     */
    g_data_input_stream_read_line_async(stream, G_PRIORITY_LOW,
                                        self->cancellable, on_log_line,
                                        g_object_ref(self));
}

static void
on_process_exited(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ClawtProcessRuntime) self = user_data;
    g_autoptr(GError) error = NULL;
    GSubprocess *process = G_SUBPROCESS(source);
    g_autofree gchar *detail = NULL;
    gboolean clean;

    /*
     * Finished first, and for whichever child this turns out to be: an
     * async operation is completed by its own callback, not only on the
     * paths that turn out to be interesting.
     *
     * It reads like zombie avoidance and is not.  A GSubprocess reaps
     * through its own child watch whether or not anything ever waits on
     * it -- checked by letting one exit with no wait outstanding at all
     * and finding no entry left in /proc -- so the early return below
     * strands no process.  Ordering this first is about the operation,
     * not about the child, and a later edit that moves it on the belief
     * that a zombie depends on it will be reasoning from the wrong fact.
     */
    g_subprocess_wait_finish(process, result, &error);

    /*
     * And it is only *our* exit if it is the child we are still holding.
     *
     * One runtime object serves an agent for its whole life and replaces
     * its child underneath itself: process_runtime_start() clears
     * `process` and spawns another, and dispose() drops it while the
     * wait started for it is still outstanding.  So this callback can
     * arrive for a child that stopped being the current one some time
     * ago -- and it took `source` on trust, set `running` and `exited`
     * from it, and reported the exit as though the live child had died.
     *
     * clawt_agent's handler for that signal clears the link and moves
     * the agent to STOPPED.  The result was an agent that was running,
     * connected and idle while every surface said "stopped - exited with
     * status 0": it answered nothing, and work delegated to it failed
     * with "the agent handling this stopped before finishing" while ps
     * showed its process perfectly healthy.
     *
     * The way there in production is a child that will not die promptly.
     * process_runtime_stop() waits KILL_REAP_USEC for the kill to be
     * observed, warns that the child is "probably in uninterruptible
     * sleep", and returns with `running` cleared -- leaving this wait
     * outstanding while the next start() installs a replacement.  When
     * the kernel finally lets the old one go, this runs.
     *
     * Counted rather than only dropped, because an exit arriving for a
     * child nobody is waiting on is worth being able to see: it is the
     * signature of the stop path giving up, and there was no way to
     * observe it from outside while it was corrupting an agent's state.
     */
    if (process != self->process) {
        self->superseded_exits++;

        g_debug("agent runtime: ignoring the exit of a child this runtime "
                "no longer holds (%u so far)", self->superseded_exits);

        return;
    }

    self->running = FALSE;
    g_mutex_lock(&self->exit_lock);
    self->exited = TRUE;
    g_cond_broadcast(&self->exit_cond);
    g_mutex_unlock(&self->exit_lock);
    revoke_broker_token(self);

    clean = g_subprocess_get_successful(process);

    if (g_subprocess_get_if_signaled(process))
        detail = g_strdup_printf("killed by signal %d",
                                 g_subprocess_get_term_sig(process));
    else
        detail = g_strdup_printf("exited with status %d",
                                 g_subprocess_get_exit_status(process));

    clawt_agent_runtime_record_exit(CLAWT_AGENT_RUNTIME(self), clean, detail);

    /* Told after the exit was: what asked for the stop reads its state. */
    if (self->stop_run != NULL && self->stop_run->child == process)
        stop_run_finish(self);
}

/*
 * The rest of a child's setup, after clawt_display_spawn_lasting_full()
 * has asked for the death signal: for a confined agent, the Landlock
 * scope bwrap cannot apply (clawt_sandbox_enter()) -- the box keeps the
 * host's network, and with it every abstract unix socket on the
 * machine.  Runs in the child between fork and exec, so it must be
 * async-signal-safe.
 */
static void
enter_sandbox(gpointer user_data)
{
    clawt_sandbox_enter((ClawtSandbox *)user_data);
}

/*
 * Where clawtillad is, so the things built beside it can be found.
 *
 * NULL when /proc is not available, which only costs those entries.
 */
static gchar *
executable_dir(void)
{
    g_autofree gchar *exe = g_file_read_link("/proc/self/exe", NULL);

    if (exe == NULL)
        return NULL;

    return g_path_get_dirname(exe);
}

/*
 * The libreclaw to run, best first.
 *
 * PATH used to be the only answer, which meant a fresh clone failed at
 * the first agent start with "not on PATH" -- while the binary sat in
 * deps/libreclaw/build/release, built minutes earlier by the same `make`
 * that produced the daemon doing the complaining. Anybody who had ever
 * installed libreclaw, or set defaults.libreclaw_binary once and
 * forgotten, never saw it.
 *
 * The same fix pod modules already have, and for the same reason: a
 * normal build and a normal install should both work without being
 * configured. `deps/libreclaw/build/release` is where clawtilla's own
 * config.mk points LIBRECLAW_OUTDIR, whatever build type the daemon
 * itself was built as.
 */
static gchar *
resolve_libreclaw(void)
{
    g_autofree gchar *exe_dir = executable_dir();

    if (exe_dir != NULL) {
        /* Installed: /usr/local/bin/clawtillad beside libreclaw. */
        g_autofree gchar *beside = g_build_filename(exe_dir, "libreclaw",
                                                    NULL);

        if (g_file_test(beside, G_FILE_TEST_IS_EXECUTABLE))
            return g_steal_pointer(&beside);

        /* A checkout: build/<type>/clawtillad, two levels under the root. */
        {
            g_autofree gchar *in_tree = g_build_filename(
                exe_dir, "..", "..", "deps", "libreclaw", "build", "release",
                "libreclaw", NULL);

            if (g_file_test(in_tree, G_FILE_TEST_IS_EXECUTABLE))
                return g_canonicalize_filename(in_tree, NULL);
        }
    }

    return g_find_program_in_path("libreclaw");
}

gchar *
clawt_process_runtime_find_libreclaw(const gchar *configured)
{
    if (configured != NULL && *configured != '\0')
        return g_strdup(configured);

    return resolve_libreclaw();
}

/*
 * clawtilla-relay, the in-box end of a gated network: beside the
 * running binary (installed, or build/<type>/ for the daemon), one level
 * up (build/<type>/tests/ for a test), then PATH.  NULL when none of
 * them has it, which refuses the start -- never a gated agent quietly
 * given the open network instead.
 */
gchar *
clawt_process_runtime_resolve_relay(const gchar *configured)
{
    g_autofree gchar *exe_dir = executable_dir();

    if (configured != NULL)
        return g_file_test(configured, G_FILE_TEST_IS_EXECUTABLE)
               ? g_strdup(configured) : NULL;

    if (exe_dir != NULL) {
        g_autofree gchar *beside = g_build_filename(exe_dir,
                                                    "clawtilla-relay", NULL);
        g_autofree gchar *above = g_build_filename(exe_dir, "..",
                                                   "clawtilla-relay", NULL);

        if (g_file_test(beside, G_FILE_TEST_IS_EXECUTABLE))
            return g_steal_pointer(&beside);

        if (g_file_test(above, G_FILE_TEST_IS_EXECUTABLE))
            return g_canonicalize_filename(above, NULL);
    }

    return g_find_program_in_path("clawtilla-relay");
}

/*
 * Grants a file the box needs that the sandbox builder could not know
 * about, unless the box already reaches it.  /usr is in every box.
 */
static void
grant_file(ClawtSandbox *sandbox, const gchar *path, gboolean writable)
{
    g_autofree gchar *real = clawt_canonicalize_missing(path);

    if (real != NULL && clawt_path_is_within(real, "/usr"))
        return;

    if (!clawt_sandbox_path_is_allowed(sandbox, path))
        clawt_sandbox_add_mount_path(sandbox, path, writable);

    if (!writable && real != NULL && g_strcmp0(real, path) != 0) {
        if (!clawt_sandbox_path_is_allowed(sandbox, real))
            clawt_sandbox_add_mount_path(sandbox, real, FALSE);

        clawt_sandbox_add_symlink(sandbox, path);
    }
}

/*
 * Everything a start reads from the runtime, copied on the calling
 * thread, and everything it works out, for that thread to commit.
 *
 * The working-out reads files -- libreclaw's location and its text, the
 * relay's, bwrap on PATH, the realpath of each and the link count of
 * every bind -- and on a slow disk that is seconds a call.  It used to
 * happen on the daemon's loop, inside an agent start (VENTURE #599).
 * Now it happens on a worker against this copy, so nothing the loop
 * changes meanwhile (a configure for the next start, a stop) is read
 * half-way, and the two things that belong to the loop -- the broker's
 * table of tokens and the record of which display sockets are in the box
 * -- are written back by plan_commit() on it.
 *
 * The sandbox is shared rather than copied: the plan holds a reference,
 * and nothing but the plan touches it until the start lands.  The daemon
 * builds a new one for each start, so a configure that replaces the
 * runtime's while this one is in flight replaces the pointer, not the
 * object being worked on.
 */
typedef struct {
    /* inputs */
    gchar               *binary;          /* the override, or NULL */
    gchar               *config_path;
    gboolean             wants_matrix_glib;
    gboolean             confine_tools;
    gboolean             shares_tmux;     /* a CLI in tmux, and no box */
    ClawtRuntimeNetwork  network;
    gchar               *gate_socket;
    gchar               *relay;           /* the override, or NULL */
    gchar               *broker_socket;   /* NULL: no broker listening */
    gchar               *agent_id;
    gchar               *provider;
    GHashTable          *environment;
    GHashTable          *display;
    GStrv                display_binds;
    GStrv                display_bound;
    ClawtSandbox        *sandbox;

    /* outputs */
    GStrv                argv;
    GStrv                envp;
    gchar               *token;           /* minted, to register */
    GPtrArray           *grants;          /* what the token may reach */
} StartPlan;

static void
start_plan_free(gpointer data)
{
    StartPlan *plan = data;

    if (plan == NULL)
        return;

    g_free(plan->binary);
    g_free(plan->config_path);
    g_free(plan->gate_socket);
    g_free(plan->relay);
    g_free(plan->broker_socket);
    g_free(plan->agent_id);
    g_free(plan->provider);
    g_clear_pointer(&plan->environment, g_hash_table_unref);
    g_clear_pointer(&plan->display, g_hash_table_unref);
    g_strfreev(plan->display_binds);
    g_strfreev(plan->display_bound);
    g_clear_object(&plan->sandbox);
    g_strfreev(plan->argv);
    g_strfreev(plan->envp);
    if (plan->token != NULL)
        memset(plan->token, 0, strlen(plan->token));
    g_free(plan->token);
    g_clear_pointer(&plan->grants, g_ptr_array_unref);
    g_free(plan);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(StartPlan, start_plan_free)

/* Whether any CLI the agent may be on is driven through tmux. */
static gboolean
runs_in_tmux(ClawtAgentConfig *config)
{
    g_autoptr(GPtrArray) fallbacks = clawt_agent_config_get_fallbacks(config);
    guint i;

    if (g_strcmp0(lc_provider_type_normalize(
                      clawt_agent_config_get_string(config, "model.provider"),
                      "agent"), "claude-tmux") == 0)
        return TRUE;

    for (i = 0; i < fallbacks->len; i++) {
        const ClawtModelFallback *entry = g_ptr_array_index(fallbacks, i);

        if (g_strcmp0(lc_provider_type_normalize(entry->provider, "agent"),
                      "claude-tmux") == 0)
            return TRUE;
    }

    return FALSE;
}

/* The copy, on the thread that owns the runtime.  Reads no file. */
static StartPlan *
start_plan_new(ClawtProcessRuntime *self)
{
    ClawtAgentConfig *config =
        clawt_agent_runtime_get_config(CLAWT_AGENT_RUNTIME(self));
    StartPlan *plan = g_new0(StartPlan, 1);

    plan->binary = g_strdup(self->binary);
    plan->config_path = g_strdup(self->config_path);
    plan->wants_matrix_glib = self->wants_matrix_glib;
    plan->network = self->network;
    plan->gate_socket = g_strdup(self->gate_socket);
    plan->relay = g_strdup(self->relay);
    if (self->broker != NULL)
        plan->broker_socket = g_strdup(
            clawt_egress_broker_get_socket_path(self->broker));
    if (config != NULL) {
        plan->agent_id = g_strdup(clawt_agent_config_get_id(config));
        plan->provider = g_strdup(
            clawt_agent_config_get_string(config, "model.provider"));
        plan->confine_tools = clawt_agent_confine_tools_wanted(config);
        plan->shares_tmux = self->sandbox == NULL && runs_in_tmux(config);
    }
    if (self->environment != NULL)
        plan->environment = g_hash_table_ref(self->environment);
    if (self->display != NULL)
        plan->display = g_hash_table_ref(self->display);
    plan->display_binds = g_strdupv(self->display_binds);
    plan->display_bound = g_strdupv(self->display_bound);
    if (self->sandbox != NULL)
        plan->sandbox = g_object_ref(self->sandbox);

    return plan;
}

/*
 * The network a gated or closed agent is given: the broker's token in
 * place of each key its CLI can be pointed away from, the proxy
 * variables for the gate, and the relay that makes both reachable from
 * inside a namespace with nothing but loopback in it.
 *
 * Fills @extra (the environment the child will get) and @relay_argv
 * (what goes before libreclaw's own argv), and leaves the token and its
 * grants on @plan for plan_commit() to register.  Fails rather than give
 * the agent an open network: a missing relay, a broker that is not
 * listening while there are keys to broker, or a token that cannot be
 * minted are all refusals.
 */
static gboolean
prepare_network(StartPlan   *plan,
                GHashTable **extra,
                GPtrArray   *relay_argv,
                GError     **error)
{
    g_autoptr(ClawtEgressBrokerPlan) broker_plan = NULL;
    g_autofree gchar *relay = NULL;
    g_autofree gchar *proxy = NULL;
    GHashTable *environment;
    gboolean brokering;

    relay = clawt_process_runtime_resolve_relay(plan->relay);

    /*
     * Absolute, because the box starts in the workspace: a relative
     * path that named the relay from here names nothing from there.
     */
    if (relay != NULL && !g_path_is_absolute(relay)) {
        gchar *absolute = g_canonicalize_filename(relay, NULL);

        g_free(relay);
        relay = absolute;
    }

    if (relay == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                            "runtime.network: gated and none need "
                            "clawtilla-relay, which was not found beside "
                            "clawtillad, one directory above it, or on "
                            "PATH; build or install it, or set "
                            "runtime.network: open. The agent is not "
                            "given an open network instead");
        return FALSE;
    }

    if (plan->network == CLAWT_RUNTIME_NETWORK_GATED &&
        plan->gate_socket == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                            "runtime.network: gated, and the daemon has no "
                            "egress gate for this agent");
        return FALSE;
    }

    /*
     * The plan is made by name first, to learn whether there is
     * anything to broker at all; a token is minted only when there is,
     * and only then must the broker be listening.
     */
    broker_plan = clawt_egress_broker_plan(plan->environment, plan->provider,
                                           plan->network, NULL);
    brokering = broker_plan->grants->len > 0;
    g_clear_pointer(&broker_plan, clawt_egress_broker_plan_free);

    if (brokering) {
        if (plan->broker_socket == NULL || plan->agent_id == NULL) {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                                "this agent has a provider key to broker, "
                                "and the daemon's broker is not listening; "
                                "the key is not handed to the agent "
                                "instead");
            return FALSE;
        }

        plan->token = clawt_egress_broker_mint_token(error);

        if (plan->token == NULL)
            return FALSE;
    }

    broker_plan = clawt_egress_broker_plan(plan->environment, plan->provider,
                                           plan->network, plan->token);
    environment = g_hash_table_ref(broker_plan->environment);

    if (brokering)
        plan->grants = g_ptr_array_ref(broker_plan->grants);

    /*
     * Both spellings of each variable, because CLIs disagree about
     * which they read; ours replace whatever an agent's env: said, since
     * the gate is the only route there is.  NO_PROXY keeps the broker,
     * on loopback, from being sent through the proxy -- which would
     * refuse it as this machine.
     */
    if (plan->network == CLAWT_RUNTIME_NETWORK_GATED) {
        static const gchar *const names[] = {
            "HTTPS_PROXY", "https_proxy", "HTTP_PROXY", "http_proxy", NULL
        };
        guint i;

        proxy = g_strdup_printf("http://127.0.0.1:%d",
                                CLAWT_EGRESS_PROXY_PORT);

        for (i = 0; names[i] != NULL; i++)
            g_hash_table_insert(environment, g_strdup(names[i]),
                                g_strdup(proxy));

        /*
         * And the route for the connector relays the CLI starts, which
         * must not take NO_PROXY's word for 127.0.0.1 (clawt-egress-gate.h).
         */
        g_hash_table_insert(environment, g_strdup(CLAWT_EGRESS_PROXY_ENV),
                            g_strdup(proxy));
    }

    g_hash_table_insert(environment, g_strdup("NO_PROXY"),
                        g_strdup("127.0.0.1,localhost,::1"));
    g_hash_table_insert(environment, g_strdup("no_proxy"),
                        g_strdup("127.0.0.1,localhost,::1"));

    /* The relay, and what it bridges. */
    grant_file(plan->sandbox, relay, FALSE);
    g_ptr_array_add(relay_argv, g_strdup(relay));

    if (plan->network == CLAWT_RUNTIME_NETWORK_GATED) {
        grant_file(plan->sandbox, plan->gate_socket, TRUE);
        g_ptr_array_add(relay_argv, g_strdup("--forward"));
        g_ptr_array_add(relay_argv, g_strdup_printf(
            "127.0.0.1:%d=%s", CLAWT_EGRESS_PROXY_PORT, plan->gate_socket));
    }

    if (brokering) {
        grant_file(plan->sandbox, plan->broker_socket, TRUE);
        g_ptr_array_add(relay_argv, g_strdup("--forward"));
        g_ptr_array_add(relay_argv, g_strdup_printf(
            "127.0.0.1:%d=%s", CLAWT_EGRESS_BROKER_PORT,
            plan->broker_socket));
    }

    g_ptr_array_add(relay_argv, g_strdup("--"));

    *extra = environment;
    return TRUE;
}

/*
 * Works the plan out: the command and its environment, into @plan's
 * outputs.  Safe on any thread -- it reads only @plan, and the files.
 */
static gboolean
start_plan_run(StartPlan *plan, GError **error)
{
    g_autofree gchar *binary = NULL;
    g_auto(GStrv) environment = NULL;
    g_autoptr(GHashTable) network_environment = NULL;
    g_autoptr(GPtrArray) relay_argv = NULL;
    const gchar *argv[4];

    binary = (plan->binary != NULL)
             ? g_strdup(plan->binary)
             : resolve_libreclaw();

    if (binary == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_RUNTIME_SPAWN,
                            "cannot find the libreclaw binary. It was not "
                            "beside clawtillad, not in deps/libreclaw's "
                            "build, and not on PATH. Build it with `make -C "
                            "deps/libreclaw`, install it, or set "
                            "defaults.libreclaw_binary to where it is.");
        return FALSE;
    }

    if (!check_matrix_glib_binary(plan->wants_matrix_glib, binary, error) ||
        !clawt_agent_launch_check_libreclaw(plan->confine_tools, binary,
                                            error))
        return FALSE;

    argv[0] = binary;
    argv[1] = "-c";
    argv[2] = plan->config_path;
    argv[3] = NULL;

    /*
     * The network comes first, because it decides the environment: under
     * a gated or closed network the keys the broker holds are replaced
     * before anything is built from them.  Only inside a sandbox -- the
     * validator shadows an agent that asks for one without the other,
     * and this refuses rather than trusting that it did.
     */
    if (plan->network != CLAWT_RUNTIME_NETWORK_OPEN) {
        if (plan->sandbox == NULL) {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                                "runtime.network is not open, and only the "
                                "sandbox (runtime.confine: bwrap) can "
                                "enforce that; the agent is not given an "
                                "open network instead");
            return FALSE;
        }

        relay_argv = g_ptr_array_new_with_free_func(g_free);

        if (!prepare_network(plan, &network_environment, relay_argv, error))
            return FALSE;
    }

    /*
     * The shared allowlist plus whatever the agent's own `env:` block
     * names -- never the daemon's environment wholesale.
     */
    /*
     * A display computer's DISPLAY or WAYLAND_DISPLAY over the agent's own
     * env: (0.51.0), so a GUI app the agent starts from its own shell
     * lands on its private screen rather than on the operator's.
     */
    {
        GHashTable *base = network_environment != NULL ? network_environment
                                                       : plan->environment;
        GHashTable *from[] = { base, plan->display };
        g_autoptr(GHashTable) merged =
            g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
        guint n;

        for (n = 0; n < G_N_ELEMENTS(from); n++) {
            GHashTableIter iter;
            gpointer key;
            gpointer value;

            if (from[n] == NULL)
                continue;
            g_hash_table_iter_init(&iter, from[n]);
            while (g_hash_table_iter_next(&iter, &key, &value))
                g_hash_table_replace(merged, g_strdup(key), g_strdup(value));
        }

        /*
         * Every tool of this agent runs in its computer, but its CLI runs
         * here, in a workspace that computer writes, and asks git about
         * it.  Last, so that neither env: nor anything above undoes it.
         */
        if (plan->confine_tools) {
            g_autofree gchar *state_dir =
                clawt_agent_launch_state_dir(plan->config_path);
            g_autofree gchar *git_dir = clawt_agent_launch_git_dir(state_dir);
            guint dropped;

            if (!clawt_agent_launch_make_git_dir(git_dir, error))
                return FALSE;

            /*
             * Not where a CLI runs in tmux: the server is one for every
             * agent and keeps the environment of whichever started it, so
             * the others would lose their repositories.  There it is
             * ai.environment in the rendered configuration alone.
             */
            dropped = plan->shares_tmux
                ? 0 : clawt_agent_launch_git_environment(merged, git_dir);
            if (dropped > 0)
                g_message("agent %s: %u GIT_* variable%s of its env: %s not "
                          "used: with computer.confine_tools its CLI has no "
                          "repository on the host", plan->agent_id, dropped,
                          dropped == 1 ? "" : "s",
                          dropped == 1 ? "is" : "are");

            /* The rest of that directory is libreclaw's to write. */
            if (plan->sandbox != NULL)
                clawt_sandbox_add_mount_path(plan->sandbox, git_dir, FALSE);
        }

        environment = clawt_build_child_environment(merged);
    }

    if (plan->sandbox == NULL) {
        plan->argv = g_strdupv((gchar **)argv);
        plan->envp = g_steal_pointer(&environment);
        return TRUE;
    }

    {
        g_autofree gchar *bwrap = g_find_program_in_path("bwrap");
        g_autofree gchar *real = clawt_canonicalize_missing(binary);
        GStrv wrapped;

        /*
         * Gone since the configuration was validated.  Refused, not run
         * bare: an agent somebody asked to have confined that comes up
         * unconfined is the worst outcome available, and nothing on any
         * surface would say it had happened.
         */
        if (bwrap == NULL) {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                                "runtime.confine: bwrap needs bubblewrap, "
                                "which is not installed where the daemon "
                                "runs; install it (Fedora: bubblewrap) or "
                                "set runtime.confine: none. The agent is "
                                "not run unconfined instead");
            return FALSE;
        }

        /*
         * The display's sockets, exactly (0.51.4): last start's out,
         * this start's in.  Done on the sandbox here because only this
         * start knows which screen is up now; plan_commit() records
         * which are in the box.
         */
        {
            guint d;

            for (d = 0; plan->display_bound != NULL &&
                        plan->display_bound[d] != NULL; d++)
                clawt_sandbox_remove_mount_path(plan->sandbox,
                                                plan->display_bound[d]);
            for (d = 0; plan->display_binds != NULL &&
                        plan->display_binds[d] != NULL; d++)
                clawt_sandbox_add_mount_path(plan->sandbox,
                                             plan->display_binds[d], TRUE);
        }

        /*
         * libreclaw itself, which in a checkout lives in a build tree
         * under $HOME that the box would otherwise not contain.  Bound
         * here rather than by whoever built the sandbox, because only
         * this function knows which binary it settled on.  Asked of the
         * sandbox's own predicate first, so a second start does not bind
         * it twice; one installed under /usr is already there.
         */
        if (real != NULL && !clawt_path_is_within(real, "/usr")) {
            if (!clawt_sandbox_path_is_allowed(plan->sandbox, binary))
                clawt_sandbox_add_mount_path(plan->sandbox, binary, FALSE);

            if (!clawt_sandbox_path_is_allowed(plan->sandbox, real))
                clawt_sandbox_add_mount_path(plan->sandbox, real, FALSE);

            /* The name it is run by, when that is a symlink. */
            clawt_sandbox_add_symlink(plan->sandbox, binary);
        }

        if (!clawt_sandbox_check_links(plan->sandbox, error))
            return FALSE;

        /*
         * Under a gated or closed network the box runs the relay, which
         * runs libreclaw: the relay owns the loopback ports the proxy
         * variables and the broker's base URL name.
         */
        if (relay_argv != NULL) {
            guint i;

            for (i = 0; argv[i] != NULL; i++)
                g_ptr_array_add(relay_argv, g_strdup(argv[i]));

            g_ptr_array_add(relay_argv, NULL);
            wrapped = clawt_sandbox_wrap_argv(
                plan->sandbox, (const gchar * const *)relay_argv->pdata);
        } else {
            wrapped = clawt_sandbox_wrap_argv(plan->sandbox, argv);
        }

        /*
         * The resolved bubblewrap, not the bare name: the launcher's
         * PATH is the agent's environment, which is not this process's,
         * and which bwrap that finds is not a question worth leaving
         * open.
         */
        g_free(wrapped[0]);
        wrapped[0] = g_steal_pointer(&bwrap);

        plan->argv = wrapped;
        plan->envp = clawt_sandbox_wrap_environment(
            plan->sandbox, (const gchar * const *)environment);
    }

    return TRUE;
}

/*
 * What a worked-out plan changes on the runtime, on the thread that
 * owns it: the token registered with the broker (whose tables are the
 * loop's), and the display sockets the box now holds.
 */
static void
start_plan_commit(ClawtProcessRuntime *self, StartPlan *plan)
{
    if (plan->sandbox != NULL) {
        g_clear_pointer(&self->display_bound, g_strfreev);
        if (plan->display_binds != NULL)
            self->display_bound = g_strdupv(plan->display_binds);
    }

    if (plan->token != NULL && self->broker != NULL &&
        plan->agent_id != NULL) {
        revoke_broker_token(self);
        clawt_egress_broker_register(self->broker, plan->agent_id,
                                     plan->token, plan->grants);
        self->broker_agent = g_strdup(plan->agent_id);
    }
}

gboolean
clawt_process_runtime_prepare(ClawtProcessRuntime  *self,
                              GStrv                *out_argv,
                              GStrv                *out_environment,
                              GError              **error)
{
    g_autoptr(StartPlan) plan = NULL;

    g_return_val_if_fail(CLAWT_IS_PROCESS_RUNTIME(self), FALSE);
    g_return_val_if_fail(out_argv != NULL, FALSE);
    g_return_val_if_fail(out_environment != NULL, FALSE);

    *out_argv = NULL;
    *out_environment = NULL;

    plan = start_plan_new(self);

    if (!start_plan_run(plan, error))
        return FALSE;

    start_plan_commit(self, plan);

    *out_argv = g_steal_pointer(&plan->argv);
    *out_environment = g_steal_pointer(&plan->envp);

    return TRUE;
}

/*
 * The launcher for a worked-out plan.  The daemon's own environment is
 * discarded rather than extended: the launcher gets exactly what the plan
 * built, which is the allowlist, the agent's own variables, and under a
 * sandbox the TMPDIR, HOME and XDG_* the sandbox owns.  The death signal
 * is asked for by clawt_display_spawn_lasting_full(), which forks.
 */
static GSubprocessLauncher *
plan_launcher(StartPlan *plan)
{
    GSubprocessLauncher *launcher =
        g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                  G_SUBPROCESS_FLAGS_STDERR_MERGE);

    g_subprocess_launcher_set_environ(launcher, plan->envp);

    return launcher;
}

/*
 * The child is ours: read it, wait for it.  On the context the runtime
 * reads its children on, which a stop iterates.
 */
static void
adopt_child(ClawtProcessRuntime *self, GSubprocess *process,
            gboolean confined)
{
    g_clear_object(&self->process);
    self->process = process;
    self->confined = confined;
    self->payload = 0;
    self->running = TRUE;
    g_clear_object(&self->cancellable);
    self->cancellable = g_cancellable_new();

    {
        GInputStream *stdout_pipe =
            g_subprocess_get_stdout_pipe(self->process);

        g_clear_object(&self->log_stream);

        if (stdout_pipe != NULL) {
            /*
             * Held on the runtime rather than scoped to this function: the
             * reads outlive the call, and a stream freed when the block ends
             * takes the child's remaining output with it.
             */
            self->log_stream = g_data_input_stream_new(stdout_pipe);
            g_data_input_stream_set_newline_type(
                self->log_stream, G_DATA_STREAM_NEWLINE_TYPE_ANY);
            read_next_line(self, self->log_stream);
        }
    }

    g_subprocess_wait_async(self->process, NULL, on_process_exited,
                            g_object_ref(self));
}

/* Clears the record of the last child before a new one is made. */
static void
forget_last_child(ClawtProcessRuntime *self)
{
    /*
     * The previous one is released first.  Every restart overwrote this
     * field while it still held the last run's GSubprocess, so a
     * long-lived agent that occasionally crashes leaked one per cycle.
     */
    g_mutex_lock(&self->exit_lock);
    g_clear_object(&self->process);
    self->exited = FALSE;
    g_mutex_unlock(&self->exit_lock);
    self->term_sent_at = 0;
}

static gboolean
process_runtime_start(ClawtAgentRuntime *runtime, GError **error)
{
    ClawtProcessRuntime *self = CLAWT_PROCESS_RUNTIME(runtime);
    g_autoptr(StartPlan) plan = NULL;
    g_autoptr(GSubprocessLauncher) launcher = NULL;
    GSubprocess *process;

    if (self->running) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                            "the agent is already running");
        return FALSE;
    }

    /*
     * The waiting form, for a caller that has nothing else to serve
     * (clawt_daemon_start_agent() in-process, a test).  The daemon's own
     * starts and the restart policy use start_async, below.
     */
    plan = start_plan_new(self);

    if (!start_plan_run(plan, error))
        return FALSE;

    start_plan_commit(self, plan);
    launcher = plan_launcher(plan);

    g_clear_pointer(&self->context, g_main_context_unref);
    self->context = g_main_context_ref_thread_default();
    forget_last_child(self);

    process = clawt_display_spawn_lasting_full(
        launcher, (const gchar * const *)plan->argv, enter_sandbox,
        plan->sandbox, error);
    if (process == NULL) {
        revoke_broker_token(self);
        g_prefix_error(error, "starting %s: ", plan->argv[0]);
        return FALSE;
    }

    adopt_child(self, process, plan->sandbox != NULL);

    return TRUE;
}

/* ── Starting without holding the loop (VENTURE #599) ────────────── */

/* The plan, worked out on a pool thread. */
static void
start_plan_thread(GTask *task, gpointer source, gpointer data,
                  GCancellable *cancellable)
{
    GError *error = NULL;

    (void)source;
    (void)cancellable;

    if (start_plan_run(data, &error))
        g_task_return_boolean(task, TRUE);
    else
        g_task_return_error(task, error);
}

/* Ends the start, whichever way, and lets a waiting stop go on. */
static void
start_landed(ClawtProcessRuntime *self, GTask *task, GError *error)
{
    g_clear_object(&self->start_task);

    if (error != NULL)
        g_task_return_error(task, error);
    else
        g_task_return_boolean(task, TRUE);

    /* A stop that was waiting for it goes on, after whoever started it. */
    if (self->stop_run != NULL && self->stop_run->child == NULL)
        stop_run_advance(self);
}

/* Forked, on the spawn thread; back here on the runtime's context. */
static void
on_child_spawned(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    ClawtProcessRuntime *self = g_task_get_source_object(task);
    StartPlan *plan = g_task_get_task_data(task);
    GError *error = NULL;
    GSubprocess *process;

    (void)source;

    process = clawt_display_spawn_lasting_finish(result, &error);

    if (process == NULL) {
        revoke_broker_token(self);
        g_prefix_error(&error, "starting %s: ", plan->argv[0]);
        start_landed(self, task, error);
        return;
    }

    adopt_child(self, process, plan->sandbox != NULL);

    /*
     * A stop that could not wait for this start asked for it to be
     * undone.  The child is adopted first so its exit is seen and
     * reported -- the stop is what made it, so not as a crash -- and
     * then told to go.
     */
    if (self->start_abandoned) {
        ask_to_go(self);
        start_landed(self, task, g_error_new_literal(
            CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
            "the agent was stopped while it was starting"));
        return;
    }

    if (self->go_when_started)
        ask_to_go(self);
    start_landed(self, task, NULL);
}

/* The plan is worked out: committed here, then forked over there. */
static void
on_plan_ready(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    ClawtProcessRuntime *self = CLAWT_PROCESS_RUNTIME(source);
    StartPlan *plan = g_task_get_task_data(task);
    g_autoptr(GSubprocessLauncher) launcher = NULL;
    GCancellable *cancellable;
    GError *error = NULL;

    if (!g_task_propagate_boolean(G_TASK(result), &error)) {
        start_landed(self, task, error);
        return;
    }

    if (self->start_abandoned) {
        start_landed(self, task, g_error_new_literal(
            CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
            "the agent was stopped while it was starting"));
        return;
    }

    start_plan_commit(self, plan);
    launcher = plan_launcher(plan);
    forget_last_child(self);

    /*
     * Forked on the thread that lasts as long as the process: the
     * death signal follows the forking *thread*, and one from the pool
     * would SIGTERM libreclaw when that thread was retired.
     */
    /*
     * The cancellable read before the task is handed over: the order a
     * call's arguments are evaluated in is unspecified, and gcc steals
     * the pointer first.
     */
    cancellable = g_task_get_cancellable(task);
    clawt_display_spawn_lasting_async(launcher,
                                      (const gchar * const *)plan->argv,
                                      enter_sandbox, plan->sandbox,
                                      cancellable, on_child_spawned,
                                      g_steal_pointer(&task));
}

static void
process_runtime_start_async(ClawtAgentRuntime   *runtime,
                            GCancellable        *cancellable,
                            GAsyncReadyCallback  callback,
                            gpointer             user_data)
{
    ClawtProcessRuntime *self = CLAWT_PROCESS_RUNTIME(runtime);
    g_autoptr(GTask) task = g_task_new(self, cancellable, callback,
                                       user_data);
    g_autoptr(GTask) planning = NULL;

    g_task_set_source_tag(task, process_runtime_start_async);

    if (self->running || self->start_task != NULL) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                                "the agent is already running");
        return;
    }

    g_task_set_task_data(task, start_plan_new(self), start_plan_free);

    /*
     * The context the child is read on and a stop iterates: this one,
     * the caller's, which is the one the task completes on.
     */
    g_clear_pointer(&self->context, g_main_context_unref);
    self->context = g_main_context_ref_thread_default();
    self->start_abandoned = FALSE;
    self->go_when_started = FALSE;
    self->start_task = g_object_ref(task);

    /*
     * The plan is worked out on a pool thread: it ends there, and
     * nothing is forked from it.  The plan is the start's, lent.
     */
    planning = g_task_new(self, cancellable, on_plan_ready,
                          g_steal_pointer(&task));
    g_task_set_task_data(planning, g_task_get_task_data(self->start_task),
                         NULL);
    g_task_run_in_thread(planning, start_plan_thread);
}

static gboolean
process_runtime_start_finish(ClawtAgentRuntime  *runtime,
                             GAsyncResult       *result,
                             GError            **error)
{
    g_return_val_if_fail(g_task_is_valid(result, runtime), FALSE);

    return g_task_propagate_boolean(G_TASK(result), error);
}

gboolean
clawt_process_runtime_get_confined(ClawtProcessRuntime *self)
{
    g_return_val_if_fail(CLAWT_IS_PROCESS_RUNTIME(self), FALSE);

    return self->confined;
}

guint
clawt_process_runtime_get_superseded_exits(ClawtProcessRuntime *self)
{
    g_return_val_if_fail(CLAWT_IS_PROCESS_RUNTIME(self), 0);

    return self->superseded_exits;
}

/* Whether @child has exited: another in its place is only started then. */
static gboolean
child_is_gone(ClawtProcessRuntime *self, GSubprocess *child)
{
    return self->process != child || self->exited;
}

/* The ceiling below fired: the iteration it woke has returned. */
static gboolean
on_wait_ceiling(gpointer user_data)
{
    gboolean *fired = user_data;

    *fired = TRUE;

    return G_SOURCE_REMOVE;
}

/*
 * Waits up to @budget_usec for the child's exit to be observed, without
 * sleeping.
 *
 * This used to be a poll: one non-blocking iteration of the context, then
 * g_usleep() for 50 ms, a hundred times.  A stop is reached from an IPC
 * handler on the daemon's main context, so every one of those sleeps was
 * the daemon's loop standing still -- a timer due during one fired up to
 * 50 ms late, and a frame arriving waited for the next poll.  Waiting
 * *inside* GLib instead keeps everything on the loop running at its own
 * time: a blocking iteration returns as soon as anything is dispatched,
 * the exit included, and a timeout source is the ceiling so the
 * iteration cannot outlast the budget.
 *
 * The ceiling is remade if it fires early, because an iteration that
 * blocks with no ceiling attached would wait for ever on a child that
 * never goes.
 *
 * A stop on a thread that cannot own the context -- another thread is
 * running it -- cannot dispatch the exit itself.  That thread will, and
 * on_process_exited() broadcasts @exit_cond, so the wait is on the
 * condition rather than on a context this thread may not iterate.
 *
 * @child is the process being waited for, and the wait is over when the
 * runtime holds another: something dispatched in here can start the agent
 * again, which it may only once @child is gone.  Reading `exited` alone
 * took that new process for the old one still running, and killed it
 * (VENTURE #1023).
 *
 * Returns: whether the child has exited.
 */
static gboolean
wait_for_exit(ClawtProcessRuntime *self, GSubprocess *child,
              gint64 budget_usec)
{
    GMainContext *context = self->context;
    gint64 deadline = g_get_monotonic_time() + budget_usec;
    gboolean exited;

    if (context == NULL)
        context = g_main_context_default();

    if (g_main_context_acquire(context)) {
        GSource *ceiling = NULL;
        gboolean fired = FALSE;

        while (!child_is_gone(self, child)) {
            gint64 left = deadline - g_get_monotonic_time();

            if (left <= 0)
                break;

            if (ceiling == NULL || fired) {
                if (ceiling != NULL) {
                    g_source_destroy(ceiling);
                    g_source_unref(ceiling);
                }
                fired = FALSE;
                ceiling = g_timeout_source_new(
                    (guint)MAX((left + 999) / 1000, 1));
                g_source_set_callback(ceiling, on_wait_ceiling, &fired,
                                      NULL);
                g_source_attach(ceiling, context);
            }

            g_main_context_iteration(context, TRUE);
        }

        if (ceiling != NULL) {
            g_source_destroy(ceiling);
            g_source_unref(ceiling);
        }
        g_main_context_release(context);

        return child_is_gone(self, child);
    }

    g_mutex_lock(&self->exit_lock);
    while (!child_is_gone(self, child) &&
           g_cond_wait_until(&self->exit_cond, &self->exit_lock, deadline))
        ;
    exited = child_is_gone(self, child);
    g_mutex_unlock(&self->exit_lock);

    return exited;
}

/*
 * Waits up to @budget_usec for an asynchronous start to land, inside
 * GLib like wait_for_exit(): its last two steps are dispatched on the
 * runtime's context.  Returns whether it landed.  A thread that cannot
 * own that context cannot dispatch them, and does not wait.
 */
static gboolean
wait_for_start(ClawtProcessRuntime *self, gint64 budget_usec)
{
    GMainContext *context = self->context;
    gint64 deadline = g_get_monotonic_time() + budget_usec;
    GSource *ceiling = NULL;
    gboolean fired = FALSE;
    g_autoptr(GTask) start = NULL;

    if (self->start_task == NULL)
        return TRUE;

    /* This start: one made from in here is somebody else's. */
    start = g_object_ref(self->start_task);

    if (context == NULL)
        context = g_main_context_default();

    if (!g_main_context_acquire(context))
        return FALSE;

    while (self->start_task == start) {
        gint64 left = deadline - g_get_monotonic_time();

        if (left <= 0)
            break;

        if (ceiling == NULL || fired) {
            if (ceiling != NULL) {
                g_source_destroy(ceiling);
                g_source_unref(ceiling);
            }
            fired = FALSE;
            ceiling = g_timeout_source_new((guint)MAX((left + 999) / 1000, 1));
            g_source_set_callback(ceiling, on_wait_ceiling, &fired, NULL);
            g_source_attach(ceiling, context);
        }

        g_main_context_iteration(context, TRUE);
    }

    if (ceiling != NULL) {
        g_source_destroy(ceiling);
        g_source_unref(ceiling);
    }
    g_main_context_release(context);

    return self->start_task != start;
}

/*
 * SIGTERM, not SIGKILL.  libreclaw closes its channels and says goodbye
 * on SIGTERM, which lets Matrix and the clawtilla daemon see a clean
 * shutdown rather than a dropped connection to time out.
 *
 * Under a sandbox it goes to libreclaw inside, not to bwrap: bwrap
 * forwards nothing, and killing it takes libreclaw down with SIGKILL
 * through --die-with-parent.  bwrap exits when its child does, so a wait
 * still sees the exit it is waiting for.
 *
 * Said once to each child, and the time kept: every stop of it, however
 * many arrive and in whichever form, waits out the one grace.
 */
static void
ask_to_go(ClawtProcessRuntime *self)
{
    if (self->process == NULL || self->exited || self->term_sent_at != 0)
        return;

    send_term(self);
    self->term_sent_at = g_get_monotonic_time();
}

/* What is left of the grace the child was given. */
static gint64
grace_left(ClawtProcessRuntime *self)
{
    if (self->term_sent_at == 0)
        return STOP_GRACE_USEC;

    return MAX(self->term_sent_at + STOP_GRACE_USEC - g_get_monotonic_time(),
               0);
}

static void
process_runtime_stop_begin(ClawtAgentRuntime *runtime)
{
    ClawtProcessRuntime *self = CLAWT_PROCESS_RUNTIME(runtime);

    /* A start on its way is asked as it lands; it did start, so whoever
     * made it is not told of a failure. */
    if (self->start_task != NULL)
        self->go_when_started = TRUE;
    else if (self->running)
        ask_to_go(self);
}

static void
warn_not_stopping(GSubprocess *child)
{
    const gchar *pid = g_subprocess_get_identifier(child);

    g_warning("agent runtime: pid %s did not stop within %d seconds of "
              "SIGTERM; killing it", pid != NULL ? pid : "?",
              (gint)(STOP_GRACE_USEC / G_USEC_PER_SEC));
}

static void
warn_not_reaped(GSubprocess *child)
{
    const gchar *pid = g_subprocess_get_identifier(child);

    g_warning("agent runtime: pid %s has not been reaped after SIGKILL; it "
              "is probably in uninterruptible sleep",
              pid != NULL ? pid : "?");
}

static void
warn_start_still_coming(void)
{
    g_warning("agent runtime: a start was still on its way after %d "
              "seconds; it will be stopped when it lands",
              (gint)(STOP_GRACE_USEC / G_USEC_PER_SEC));
}

/* ── Stopping without waiting on the caller's stack ──────────────── */

/* Over: everybody who asked is told, and the next stop is a new one. */
static void
stop_run_finish(ClawtProcessRuntime *self)
{
    ProcessStop *run = g_steal_pointer(&self->stop_run);
    guint i;

    if (run->timer != NULL) {
        g_source_destroy(run->timer);
        g_clear_pointer(&run->timer, g_source_unref);
    }

    /* Unreaped or not, as in process_runtime_stop(). */
    if (run->child != NULL && self->process == run->child)
        self->running = FALSE;

    for (i = 0; i < run->tasks->len; i++)
        g_task_return_boolean(g_ptr_array_index(run->tasks, i), TRUE);

    /* The tasks last: they are what holds the runtime. */
    g_clear_object(&run->child);
    g_ptr_array_unref(run->tasks);
    g_free(run);
}

static gboolean
on_stop_run_timeout(gpointer user_data)
{
    ClawtProcessRuntime *self = user_data;
    ProcessStop *run = self->stop_run;

    g_clear_pointer(&run->timer, g_source_unref);

    if (run->child == NULL) {
        warn_start_still_coming();
        self->start_abandoned = TRUE;
        stop_run_finish(self);
    } else if (!run->killed) {
        warn_not_stopping(run->child);
        run->killed = TRUE;
        g_subprocess_force_exit(run->child);
        stop_run_wait(self, KILL_REAP_USEC);
    } else {
        warn_not_reaped(run->child);
        stop_run_finish(self);
    }

    return G_SOURCE_REMOVE;
}

/* The next step, in @usec, unless the exit or the start comes first. */
static void
stop_run_wait(ClawtProcessRuntime *self, gint64 usec)
{
    ProcessStop *run = self->stop_run;

    if (run->timer != NULL) {
        g_source_destroy(run->timer);
        g_source_unref(run->timer);
    }

    /* Borrowed: the run's tasks hold the runtime for as long as it lasts. */
    run->timer = g_timeout_source_new((guint)((usec + 999) / 1000));
    g_source_set_callback(run->timer, on_stop_run_timeout, self, NULL);
    g_source_attach(run->timer, self->context);
}

/* No start is on its way any more: the child, if there is one. */
static void
stop_run_advance(ClawtProcessRuntime *self)
{
    if (self->process == NULL || self->exited || !self->running) {
        stop_run_finish(self);
        return;
    }

    self->stop_run->child = g_object_ref(self->process);
    ask_to_go(self);
    stop_run_wait(self, grace_left(self));
}

/*
 * What process_runtime_stop() does, from callbacks: the same grace, the
 * same kill, and on_process_exited() where the wait would have ended.
 */
static void
process_runtime_stop_async(ClawtAgentRuntime *runtime, GTask *task)
{
    ClawtProcessRuntime *self = CLAWT_PROCESS_RUNTIME(runtime);

    if (self->stop_run != NULL) {
        g_ptr_array_add(self->stop_run->tasks, task);
        return;
    }

    self->stop_run = g_new0(ProcessStop, 1);
    self->stop_run->tasks = g_ptr_array_new_with_free_func(g_object_unref);
    g_ptr_array_add(self->stop_run->tasks, task);

    /* As there: a start on its way is waited for, then stopped. */
    if (self->start_task != NULL)
        stop_run_wait(self, STOP_GRACE_USEC);
    else
        stop_run_advance(self);
}

static void
process_runtime_stop(ClawtAgentRuntime *runtime)
{
    ClawtProcessRuntime *self = CLAWT_PROCESS_RUNTIME(runtime);
    g_autoptr(GSubprocess) child = NULL;

    /*
     * A start still on its way is waited for, then stopped like any
     * other child (VENTURE #599).  Returning at once would let it land
     * afterwards and fork a libreclaw for an agent somebody had just
     * stopped -- and `agent restart`, a stop and then a start, would
     * have the second start refused as already running.  Bounded by the
     * same grace as the child's exit: a plan stuck on a sick disk is
     * told to undo itself when it lands, and its exit, under `stopping`,
     * is not taken for a crash.
     */
    if (self->start_task != NULL && !wait_for_start(self, STOP_GRACE_USEC)) {
        warn_start_still_coming();
        self->start_abandoned = TRUE;
        return;
    }

    /*
     * The reads are NOT cancelled here.  Whatever the child says on its way
     * out -- the reason it is refusing to run, usually -- is the part worth
     * keeping, and cancelling now discards it.  They end on their own at
     * EOF when the process goes.
     */
    if (self->process == NULL)
        return;

    /* The one this stop is about, whatever is started while it waits. */
    child = g_object_ref(self->process);
    ask_to_go(self);

    /*
     * ...and then wait for it, which this did not do.
     *
     * `running` used to be cleared here, the instant the signal was
     * *sent*. So a restart -- which is a stop immediately followed by a
     * start -- found the runtime claiming to be stopped while the child
     * was still shutting down, and spawned a second libreclaw against the
     * same config: same ports, same session directory, same database.
     * The new one exited straight away and the daemon reported the agent
     * "stopped - exited with status 0" while the original went on running,
     * now tracked by nothing.
     *
     * The context is waited on rather than slept through, because the
     * exit arrives on it -- a plain sleep would wait the full grace
     * period every time and then kill a child that had gone in
     * milliseconds.  And waited on inside GLib, not polled between
     * sleeps: the poll held the daemon's loop still for 50 ms at a time
     * (wait_for_exit()).
     */
    /*
     * A child that will not go is killed rather than left.  Leaving it is
     * how the orphans happened, and an agent that ignores SIGTERM is
     * exactly the one that most needs stopping.
     */
    if (!wait_for_exit(self, child, grace_left(self))) {
        warn_not_stopping(child);
        g_subprocess_force_exit(child);

        /*
         * And then wait for the kill to be *observed*, not merely sent.
         *
         * SIGKILL ends the process, but until someone reaps it the pid is
         * still there -- kill(pid, 0) succeeds on a zombie -- and
         * `exited` is only set by the wait callback, which runs on this
         * context.  Returning before that is the same shape of lie the
         * SIGTERM path above was fixed for: stop() reporting a child gone
         * while the kernel still has an entry for it.
         *
         * Bounded anyway.  SIGKILL cannot be caught, so this ends almost
         * at once; a child stuck in uninterruptible sleep is the kernel's
         * problem and must not become a hung daemon.
         */
        if (!wait_for_exit(self, child, KILL_REAP_USEC))
            warn_not_reaped(child);
    }

    if (self->process == child)
        self->running = FALSE;
}

static gboolean
process_runtime_is_alive(ClawtAgentRuntime *runtime)
{
    ClawtProcessRuntime *self = CLAWT_PROCESS_RUNTIME(runtime);

    /*
     * Asked of our own record rather than of GSubprocess.
     * g_subprocess_get_if_exited() may only be called once the wait has
     * returned, so asking it about a child that is still running is not
     * merely wrong, it is undefined.
     */
    return self->running && self->process != NULL && !self->exited;
}

/* The pid GSubprocess started, which under a sandbox is bwrap. */
static GPid
spawned_pid(ClawtProcessRuntime *self)
{
    const gchar *identifier;

    if (self->process == NULL)
        return 0;

    identifier = g_subprocess_get_identifier(self->process);

    return (identifier != NULL) ? (GPid)g_ascii_strtoll(identifier, NULL, 10)
                                : 0;
}

/* Whether @pid is a bwrap, by the name the kernel has for it. */
static gboolean
is_bwrap(GPid pid)
{
    g_autofree gchar *path = g_strdup_printf("/proc/%d/comm", (gint)pid);
    g_autofree gchar *comm = NULL;

    if (!g_file_get_contents(path, &comm, NULL, NULL))
        return FALSE;

    /*
     * clawtilla-relay too: under a gated network it is the process
     * between bwrap and libreclaw, and a stop aimed at it would end the
     * agent without libreclaw's clean shutdown.  Its name is exactly the
     * fifteen characters the kernel keeps.
     */
    return g_strcmp0(g_strstrip(comm), "bwrap") == 0 ||
           g_strcmp0(comm, "clawtilla-relay") == 0;
}

/*
 * The libreclaw process inside a sandbox, or 0 when it cannot be found
 * yet.
 *
 * bwrap does not forward signals.  SIGTERM sent to it kills bwrap, and
 * --die-with-parent then SIGKILLs libreclaw -- so a stop aimed at the
 * pid GSubprocess knows ended every confined agent without the clean
 * shutdown libreclaw gives its channels, and an interrupt walked the
 * tree below bwrap and killed libreclaw itself along with the turn.
 * Both now aim here, at the first process below bwrap that is not
 * another bwrap (the init it makes for --unshare-pid).
 */
static GPid
confined_payload(ClawtProcessRuntime *self)
{
    GPid root = spawned_pid(self);
    g_autoptr(GArray) below = NULL;
    guint i;

    if (root <= 0)
        return 0;

    if (self->payload > 0 &&
        clawt_process_is_descendant_of(self->payload, root))
        return self->payload;

    self->payload = 0;

    /*
     * Pre-order, which clawt_process_descendants() gives reversed: the
     * first non-bwrap in walking order is the shallowest, and that is
     * libreclaw rather than the CLI it spawned.
     */
    below = clawt_process_descendants(root);

    for (i = below->len; i > 0; i--) {
        GPid pid = g_array_index(below, GPid, i - 1);

        if (!is_bwrap(pid)) {
            self->payload = pid;
            break;
        }
    }

    return self->payload;
}

/*
 * SIGTERM to the agent's process: libreclaw inside a sandbox, not bwrap.
 *
 * One function for every path that ends a child, because stop() had the
 * rule and an abandoned start and dispose did not (VENTURE #829): each
 * sent SIGTERM to the pid GSubprocess knows, which under a sandbox is
 * bwrap, so libreclaw died by --die-with-parent's SIGKILL without closing
 * its channels.  Before libreclaw has been exec'd there is only bwrap to
 * signal, and that is what gets it.
 */
static void
send_term(ClawtProcessRuntime *self)
{
    GPid payload;

    if (self->process == NULL)
        return;

    payload = self->confined ? confined_payload(self) : 0;

    if (payload > 0 &&
        clawt_process_is_descendant_of(payload, spawned_pid(self)))
        kill(payload, SIGTERM);
    else
        g_subprocess_send_signal(self->process, SIGTERM);
}

static GPid
process_runtime_get_pid(ClawtAgentRuntime *runtime)
{
    ClawtProcessRuntime *self = CLAWT_PROCESS_RUNTIME(runtime);

    /*
     * The agent's process is libreclaw, wherever it runs.  Reporting
     * bwrap's pid would aim interrupt() at bwrap's tree -- which holds
     * libreclaw -- and point anyone reading /proc/<pid>/environ at the
     * wrong environment.  Until libreclaw has been exec'd there is only
     * bwrap to report.
     */
    if (self->confined && self->running && !self->exited) {
        GPid payload = confined_payload(self);

        if (payload > 0)
            return payload;
    }

    return spawned_pid(self);
}

/*
 * Kills what the agent's libreclaw spawned, and nothing above it.
 *
 * The agent's turn is carried out by an AI CLI that libreclaw spawned,
 * and that CLI spawns whatever the model asked for. All of it is below
 * our own child in the process tree, and none of it is our child -- so
 * this walks /proc rather than using GSubprocess, which only knows about
 * the one process it started.
 *
 * Killing the CLI does not cancel libreclaw's wait on it: GLib's
 * g_subprocess_communicate_*_async() abandons the read when its
 * cancellable fires but leaves the process running, which is exactly why
 * `!stop` was never enough. Coming at it from the process side is the
 * half that actually ends the work; libreclaw then sees its child exit
 * and finishes the turn on its own.
 *
 * SIGTERM first and SIGKILL after a grace period, both re-checking that
 * the pid still descends from our child. A pid read a moment ago may
 * have exited and been reused by then, and what inherits a recycled pid
 * belongs to somebody else -- on a busy machine that is the difference
 * between stopping an agent and killing the operator's editor.
 */
static gboolean
process_runtime_interrupt(ClawtAgentRuntime *runtime, guint *out_killed,
                          GError **error)
{
    ClawtProcessRuntime *self = CLAWT_PROCESS_RUNTIME(runtime);
    g_autoptr(GArray) descendants = NULL;
    GPid root;
    guint signalled = 0;
    guint i;

    root = process_runtime_get_pid(runtime);

    if (root <= 0 || !self->running) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                            "the agent is not running, so it has nothing "
                            "in flight to stop");
        return FALSE;
    }

    descendants = clawt_process_descendants(root);

    /*
     * Nothing to kill is a success, not a failure.
     *
     * An agent between turns has no CLI running, and pressing stop then
     * is a person confirming what they wanted rather than a mistake to
     * report. The count says what happened, so a caller that cares can
     * tell the two apart.
     */
    for (i = 0; i < descendants->len; i++) {
        GPid pid = g_array_index(descendants, GPid, i);

        if (!clawt_process_is_descendant_of(pid, root))
            continue;

        /*
         * A zombie is not work in flight.  The CLI that has just exited
         * stays in /proc until libreclaw reaps it, and kill() on it
         * succeeds while doing nothing -- so counting it reported an
         * agent that was already between turns as one that had
         * something stopped, and a second press of the button as a
         * first.  On a loaded machine libreclaw's wait can trail the
         * exit by long enough for an operator to see it.
         */
        if (clawt_process_has_exited(pid))
            continue;

        if (kill(pid, SIGTERM) == 0)
            signalled++;
    }

    if (out_killed != NULL)
        *out_killed = signalled;

    if (signalled > 0) {
        /*
         * A short grace period, then SIGKILL whatever ignored the first
         * signal. Blocking here at all is a deliberate exception: this
         * is the one IPC handler whose whole promise is that the work
         * has stopped by the time it answers, and 200ms is under the
         * threshold at which a button feels unresponsive. An AI CLI that
         * needs longer than that to die is one that is not going to.
         */
        g_usleep(200 * 1000);

        for (i = 0; i < descendants->len; i++) {
            GPid pid = g_array_index(descendants, GPid, i);

            if (clawt_process_is_descendant_of(pid, root))
                kill(pid, SIGKILL);
        }
    }

    g_info("runtime: interrupted %s, signalling %u process(es) below pid %d",
           clawt_agent_runtime_get_agent_id(runtime) != NULL
               ? clawt_agent_runtime_get_agent_id(runtime) : "an agent",
           signalled, (gint)root);

    return TRUE;
}

/*
 * What a separate process adds over and above what every agent has: a turn
 * that can be interrupted, because there is a process to signal.
 *
 * Tools and peer messaging are not listed here -- they come from the link
 * the daemon serves, which does not depend on the runtime.
 */
static ClawtAgentCaps
process_runtime_get_caps(ClawtAgentRuntime *runtime)
{
    (void)runtime;

    return CLAWT_AGENT_CAPS_INTERRUPT | CLAWT_AGENT_CAPS_STREAMING;
}

static void
clawt_process_runtime_dispose(GObject *object)
{
    ClawtProcessRuntime *self = CLAWT_PROCESS_RUNTIME(object);

    self->running = FALSE;

    if (self->cancellable != NULL)
        g_cancellable_cancel(self->cancellable);

    if (self->process != NULL) {
        send_term(self);
        g_clear_object(&self->process);
    }

    g_clear_object(&self->cancellable);
    g_clear_object(&self->log_stream);
    g_clear_pointer(&self->environment, g_hash_table_unref);
    g_clear_pointer(&self->display_binds, g_strfreev);
    g_clear_pointer(&self->display_bound, g_strfreev);
    g_clear_pointer(&self->display, g_hash_table_unref);
    g_clear_object(&self->sandbox);
    revoke_broker_token(self);
    g_clear_object(&self->broker);

    G_OBJECT_CLASS(clawt_process_runtime_parent_class)->dispose(object);
}

static void
clawt_process_runtime_finalize(GObject *object)
{
    ClawtProcessRuntime *self = CLAWT_PROCESS_RUNTIME(object);

    g_clear_pointer(&self->binary, g_free);
    g_clear_pointer(&self->config_path, g_free);
    g_clear_pointer(&self->gate_socket, g_free);
    g_clear_pointer(&self->relay, g_free);
    g_clear_pointer(&self->context, g_main_context_unref);
    g_mutex_clear(&self->exit_lock);
    g_cond_clear(&self->exit_cond);

    G_OBJECT_CLASS(clawt_process_runtime_parent_class)->finalize(object);
}

static void
clawt_process_runtime_class_init(ClawtProcessRuntimeClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    ClawtAgentRuntimeClass *runtime_class = CLAWT_AGENT_RUNTIME_CLASS(klass);

    object_class->dispose = clawt_process_runtime_dispose;
    object_class->finalize = clawt_process_runtime_finalize;

    runtime_class->start = process_runtime_start;
    runtime_class->stop = process_runtime_stop;
    runtime_class->stop_begin = process_runtime_stop_begin;
    runtime_class->stop_async = process_runtime_stop_async;
    runtime_class->is_alive = process_runtime_is_alive;
    runtime_class->get_pid = process_runtime_get_pid;
    runtime_class->get_caps = process_runtime_get_caps;
    runtime_class->interrupt = process_runtime_interrupt;
    runtime_class->start_async = process_runtime_start_async;
    runtime_class->start_finish = process_runtime_start_finish;
}

static void
clawt_process_runtime_init(ClawtProcessRuntime *self)
{
    self->running = FALSE;
    g_mutex_init(&self->exit_lock);
    g_cond_init(&self->exit_cond);
}
