/*
 * clawt-computer.h - What an agent can run commands on
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Four backends behind one interface: nothing at all, the real host, a
 * container, or a virtual machine.  Desktop control is not a backend -- it
 * is an add-on that works alongside any of them.
 *
 * The interface is deliberately small.  Everything an agent does with a
 * computer is "run this and tell me what happened", "put this file there",
 * "fetch that one" -- and the backends differ enormously in how they do
 * that while agreeing completely on what it means.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>

#include "clawt-enums.h"
#include "clawt-types.h"
#include "computer/clawt-exec-result.h"
#include "computer/clawt-mount.h"

G_BEGIN_DECLS

/**
 * CLAWT_WORKSPACE_MOUNT_POINT:
 *
 * Where an agent's own workspace appears inside its computer.
 *
 * Beside the exchange rather than anywhere more natural, so everything
 * clawtilla puts in a computer is under one directory an agent can be
 * told about once.
 */
#define CLAWT_WORKSPACE_MOUNT_POINT "/mnt/clawtilla/workspace"

/**
 * CLAWT_SHARED_WORKSPACES_ROOT:
 *
 * Where each agent's workspace is mounted on a shared computer, one
 * directory per agent: a single CLAWT_WORKSPACE_MOUNT_POINT could name only
 * one of them.
 */
#define CLAWT_SHARED_WORKSPACES_ROOT "/mnt/clawtilla/workspaces"

#define CLAWT_TYPE_COMPUTER (clawt_computer_get_type())

G_DECLARE_DERIVABLE_TYPE(ClawtComputer, clawt_computer,
                         CLAWT, COMPUTER, GObject)

/**
 * ClawtComputerClass:
 * @provision: create it if it does not exist
 * @start: make it ready for commands
 * @stop: take it down
 * @teardown: destroy it entirely
 * @exec: run a command and wait for it
 * @put_file: copy a file in
 * @get_file: copy a file out
 * @describe: a sentence for the agent's prompt
 * @get_computer_type: which backend this is
 * @reconcile: make the remembered state agree with the backend
 * @exec_input: run a command with text on its standard input and wait
 *   for it; %NULL for a backend that cannot (Since: 0.89.0)
 *
 * The vtable a backend implements.
 */
struct _ClawtComputerClass {
    GObjectClass parent_class;

    gboolean          (*provision)  (ClawtComputer        *self,
                                     GError              **error);
    gboolean          (*start)      (ClawtComputer        *self,
                                     GError              **error);
    gboolean          (*stop)       (ClawtComputer        *self,
                                     GError              **error);
    gboolean          (*teardown)   (ClawtComputer        *self,
                                     GError              **error);

    ClawtExecResult * (*exec)       (ClawtComputer        *self,
                                     const gchar * const  *argv,
                                     const gchar          *working_dir,
                                     guint                 timeout_seconds,
                                     GCancellable         *cancellable,
                                     GError              **error);

    gboolean          (*put_file)   (ClawtComputer        *self,
                                     const gchar          *local_path,
                                     const gchar          *remote_path,
                                     GError              **error);
    gboolean          (*get_file)   (ClawtComputer        *self,
                                     const gchar          *remote_path,
                                     const gchar          *local_path,
                                     GError              **error);

    gchar *           (*describe)   (ClawtComputer        *self);

    ClawtComputerType (*get_computer_type)(ClawtComputer   *self);

    gboolean          (*reconcile)  (ClawtComputer        *self,
                                     GError              **error);

    ClawtExecResult * (*exec_input) (ClawtComputer        *self,
                                     const gchar * const  *argv,
                                     const gchar          *working_dir,
                                     const gchar          *input,
                                     guint                 timeout_seconds,
                                     GCancellable         *cancellable,
                                     GError              **error);

    /*< private >*/
    gpointer _padding[6];
};

/**
 * clawt_computer_provision:
 * @self: a #ClawtComputer
 * @error: (out) (optional): return location for a #GError
 *
 * The lifecycle, in order: provision creates whatever does not exist
 * yet, start makes it usable, stop makes it unusable but keeps it, and
 * teardown destroys it.
 *
 * start() provisions first if it has to, so a caller that only ever
 * calls start() is correct.  teardown() is never called automatically:
 * destroying an agent's container because the daemon restarted would
 * lose whatever was in it.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_computer_provision(ClawtComputer *self, GError **error);
gboolean clawt_computer_start(ClawtComputer *self, GError **error);

/**
 * clawt_computer_reconcile:
 * @self: a #ClawtComputer
 * @error: (out) (optional): return location for a #GError
 *
 * Asks the backend what it actually has, and makes the remembered state
 * agree with the answer.
 *
 * The state was only ever written, never read back: whatever the last
 * operation set is what every surface reported until the daemon exited.
 * Remove an agent's container behind the daemon's back and it stayed
 * `running` for the life of the process, with the one honest surface
 * being an exec that failed by naming a container id nobody could
 * correlate with anything.
 *
 * A backend with nothing to ask answers %TRUE and changes nothing, so a
 * caller never has to know which kind of computer it holds.
 *
 * Called by clawt_computer_start(), which is the one path that has to
 * talk to the backend anyway, so the round trip costs nothing new there.
 *
 * Deliberately *not* called by `computer status`, which is a memory read
 * today: making it a round trip would put a blocking network call back
 * on the daemon's main context and, against a wedged backend, an
 * unbounded one. The consequence is worth stating plainly -- a status
 * read reports the remembered state until something starts the agent,
 * and it is the start that corrects it.
 *
 * Returns: %FALSE only when the backend could not be asked
 */
gboolean clawt_computer_reconcile(ClawtComputer *self, GError **error);

/**
 * clawt_computer_stop:
 * @self: a #ClawtComputer
 * @error: return location for a #GError
 *
 * Stops the machine, leaving it there to be started again.
 *
 * A backend that has not implemented one is **refused**, not answered
 * %TRUE -- the same rule as clawt_computer_teardown(), and for the same
 * reason: a Stop that reports success and leaves the machine running is
 * worse than one that is missing, because the person watching for it to
 * go has been told it went.
 *
 * Returns: %TRUE if the machine is stopped
 */
gboolean clawt_computer_stop(ClawtComputer *self, GError **error);
gboolean clawt_computer_teardown(ClawtComputer *self, GError **error);

/**
 * clawt_computer_restart:
 * @self: a #ClawtComputer
 * @error: return location for a #GError
 *
 * Stops the machine and starts it again.
 *
 * Composed here rather than in each caller: two clients sequencing a
 * stop and a start of their own would be two answers to what a restart
 * is, and they would differ on the case nobody drives -- what to do when
 * the stop fails. Here that is: give up, because every backend's stop
 * already answers %TRUE for a machine that is not running, so a failure
 * is a real one.
 *
 * Returns: %TRUE if the machine is running again
 */
gboolean clawt_computer_restart(ClawtComputer *self, GError **error);

/**
 * clawt_computer_set_start_on_first_use:
 * @self: a #ClawtComputer
 * @first_use: %TRUE for `computer.start: on_first_use`
 *
 * Whether the machine waits for its first use instead of starting with
 * its agent. The daemon reads it to skip the start at agent start; every
 * command then goes through clawt_computer_ensure_started().
 */
void clawt_computer_set_start_on_first_use(ClawtComputer *self,
                                           gboolean       first_use);

/**
 * clawt_computer_get_start_on_first_use:
 * @self: a #ClawtComputer
 *
 * Returns: %TRUE if the machine starts on first use
 */
gboolean clawt_computer_get_start_on_first_use(ClawtComputer *self);

/**
 * clawt_computer_ensure_started:
 * @self: a #ClawtComputer
 * @error: return location for a #GError
 *
 * Starts a machine that starts on first use, if it is not running.
 *
 * One start per wave: callers that arrive while a start is under way wait
 * for it and share its answer, so five commands sent at once to a
 * sleeping VM boot it once. A machine that started with its agent is left
 * alone -- a stopped one stays stopped, as it always has, and its command
 * fails saying so.
 *
 * Called by clawt_computer_exec() before every command, so every way into
 * the machine -- the agent's tool, `computer exec`, a wait condition --
 * starts it, and the time the start takes is not the command's: the
 * command's timeout begins when the machine is up.
 *
 * Blocking. Reached from a main loop only through
 * clawt_computer_lifecycle_async() with
 * %CLAWT_COMPUTER_LIFECYCLE_FIRST_USE, or clawt_computer_exec_async().
 *
 * Returns: %TRUE if the machine is ready for commands, or was never
 *   waiting for its first use
 */
gboolean clawt_computer_ensure_started(ClawtComputer *self, GError **error);

/**
 * ClawtComputerLifecycle:
 * @CLAWT_COMPUTER_LIFECYCLE_START: bring the machine up
 * @CLAWT_COMPUTER_LIFECYCLE_STOP: take it down, leaving it there
 * @CLAWT_COMPUTER_LIFECYCLE_RESTART: both, in that order
 * @CLAWT_COMPUTER_LIFECYCLE_FIRST_USE: clawt_computer_ensure_started():
 *   bring up a machine that starts on first use, sharing a start already
 *   under way; nothing for one that started with its agent
 * @CLAWT_COMPUTER_LIFECYCLE_TEARDOWN: clawt_computer_teardown(): destroy
 *   the machine and what is in it
 *
 * Which verb clawt_computer_lifecycle_async() should run.
 */
typedef enum {
    CLAWT_COMPUTER_LIFECYCLE_START = 0,
    CLAWT_COMPUTER_LIFECYCLE_STOP,
    CLAWT_COMPUTER_LIFECYCLE_RESTART,
    CLAWT_COMPUTER_LIFECYCLE_FIRST_USE,
    CLAWT_COMPUTER_LIFECYCLE_TEARDOWN
} ClawtComputerLifecycle;

/**
 * clawt_computer_lifecycle_async:
 * @self: a #ClawtComputer
 * @op: which verb to run
 * @context: (nullable): the context to answer on, or %NULL for the
 *   thread-default at the time of the call
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it is done
 * @user_data: data for @callback
 *
 * Runs a lifecycle verb on a worker thread.
 *
 * The wait lives here rather than in each caller, for the reason
 * clawt_computer_exec_async() does. Starting a container is a blocking
 * request to podman that can take a minute against a socket that has
 * gone quiet, and an IPC handler that waits on it stalls every agent's
 * messages, every task delivery and every timer with it -- a rule this
 * tree has now had to apply at four separate call sites, each time
 * because it had been applied to a call site rather than to the
 * function.
 *
 * @context must be named. g_task_new() captures whatever is
 * thread-default on the calling thread, and dispatching a source does
 * not make that source's context thread-default -- so a task created
 * inside a handler completes on a loop the daemon never runs.
 */
void clawt_computer_lifecycle_async(ClawtComputer          *self,
                                    ClawtComputerLifecycle  op,
                                    GMainContext           *context,
                                    GCancellable           *cancellable,
                                    GAsyncReadyCallback     callback,
                                    gpointer                user_data);

/**
 * clawt_computer_lifecycle_finish:
 * @self: a #ClawtComputer
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE if the verb succeeded
 */
gboolean clawt_computer_lifecycle_finish(ClawtComputer  *self,
                                         GAsyncResult   *result,
                                         GError        **error);

/**
 * clawt_computer_exec:
 * @self: a #ClawtComputer
 * @argv: (array zero-terminated=1): the command
 * @working_dir: (nullable): where to run it
 * @timeout_seconds: give up after this long, or 0 for no limit
 * @cancellable: (nullable): a #GCancellable
 * @error: (out) (optional): return location for a #GError
 *
 * Runs a command and waits for it.
 *
 * A timeout is strongly advised: an agent that runs an interactive command
 * by mistake would otherwise wait for input that never comes, and the turn
 * never ends.
 *
 * Returns: (transfer full) (nullable): what happened, or %NULL if it could
 *   not be run at all
 */
ClawtExecResult *clawt_computer_exec(ClawtComputer        *self,
                                     const gchar * const  *argv,
                                     const gchar          *working_dir,
                                     guint                 timeout_seconds,
                                     GCancellable         *cancellable,
                                     GError              **error);

/**
 * clawt_computer_exec_input:
 * @self: a #ClawtComputer
 * @argv: (array zero-terminated=1): the command
 * @working_dir: (nullable): where to run it
 * @input: (nullable): UTF-8 text for the command's standard input; %NULL
 *   is an empty one
 * @timeout_seconds: give up after this long, or 0 for no limit
 * @cancellable: (nullable): a #GCancellable
 * @error: (out) (optional): return location for a #GError
 *
 * As clawt_computer_exec(), with @input on the command's standard input.
 *
 * The route a file's contents take into the computer: on stdin, never in
 * an argument -- an argv is readable by every process on the machine and
 * bounded by MAX_ARG_STRLEN, and a file is neither.  The command is
 * checked and confined exactly as clawt_computer_exec() checks and
 * confines one, by the same backend code.
 *
 * Blocking; call it on a worker thread.  A backend that cannot pass
 * input refuses with %CLAWT_ERROR_NOT_SUPPORTED rather than running the
 * command with none.
 *
 * Returns: (transfer full) (nullable): what happened, or %NULL if it could
 *   not be run at all
 *
 * Since: 0.89.0
 */
ClawtExecResult *clawt_computer_exec_input(ClawtComputer        *self,
                                           const gchar * const  *argv,
                                           const gchar          *working_dir,
                                           const gchar          *input,
                                           guint                 timeout_seconds,
                                           GCancellable         *cancellable,
                                           GError              **error);

/**
 * clawt_computer_exec_async:
 * @self: a #ClawtComputer
 * @argv: (array zero-terminated=1): the command
 * @working_dir: (nullable): where to run it
 * @timeout_seconds: give up after this long, or 0 for no limit
 * @context: (nullable): the main context to answer on
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when the command has finished
 * @user_data: for @callback
 *
 * The same command, run on a worker thread.
 *
 * clawt_computer_exec() holds whichever thread it is called on for the
 * length of the command, which is right for a caller with somebody
 * waiting on the answer and wrong for anything running a main loop.
 * Both of the places that had to wait -- the agent's tool call and the
 * operator's `computer exec` -- ran on the daemon's main context, so one
 * command blocked every other agent's messages, task delivery and timer
 * for as long as it took, up to the advertised 120 second default. The
 * operator's is the worse of the two: a person at a terminal is the
 * caller most likely to run something long on purpose, and a fleet that
 * appears to hang while a command they can see running is still going
 * reads as the fleet being broken.
 *
 * @context is named rather than taken from the thread-default, because
 * g_task_new() captures whatever is thread-default on the calling
 * thread and dispatching a source pushes nothing -- so a caller reached
 * from an idle of its own would have its answer delivered on a loop
 * nobody runs. That trap has now appeared behind four APIs in this tree.
 * %NULL means the thread-default, which is correct only for a caller
 * that knows it is on the loop it wants.
 *
 * The backend is held for the length of the call, so an agent stopped
 * mid-command does not leave the worker holding a computer the manager
 * has dropped.
 */
void clawt_computer_exec_async(ClawtComputer        *self,
                               const gchar * const  *argv,
                               const gchar          *working_dir,
                               guint                 timeout_seconds,
                               GMainContext         *context,
                               GCancellable         *cancellable,
                               GAsyncReadyCallback   callback,
                               gpointer              user_data);

/**
 * clawt_computer_exec_finish:
 * @self: a #ClawtComputer
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): what happened, or %NULL if it
 *   could not be run at all
 */
ClawtExecResult *clawt_computer_exec_finish(ClawtComputer  *self,
                                            GAsyncResult   *result,
                                            GError        **error);

gboolean clawt_computer_put_file(ClawtComputer  *self,
                                 const gchar    *local_path,
                                 const gchar    *remote_path,
                                 GError        **error);
gboolean clawt_computer_get_file(ClawtComputer  *self,
                                 const gchar    *remote_path,
                                 const gchar    *local_path,
                                 GError        **error);

/**
 * clawt_computer_describe:
 * @self: a #ClawtComputer
 *
 * A description for the agent's prompt: what it has and what it cannot
 * reach, so it does not discover the limits by trial.
 *
 * Returns: (transfer full): the description
 */
gchar *clawt_computer_describe(ClawtComputer *self);

ClawtComputerType  clawt_computer_get_computer_type(ClawtComputer *self);
ClawtComputerState clawt_computer_get_state(ClawtComputer *self);

/**
 * clawt_computer_get_agent_id:
 * @self: a #ClawtComputer
 *
 * Returns: (transfer none): the agent this belongs to
 */
const gchar *clawt_computer_get_agent_id(ClawtComputer *self);

/**
 * CLAWT_SHARED_OWNER_PREFIX:
 *
 * What a shared machine's owner name starts with: `c.`, then the
 * `computers:` id. No agent id can contain a dot, so it never names an
 * agent's own machine.
 */
#define CLAWT_SHARED_OWNER_PREFIX "c."

/**
 * clawt_computer_is_shared:
 * @self: a #ClawtComputer
 *
 * Whether this machine was built for a `computers:` entry several agents
 * use, rather than for one agent -- which decides whether a backend may
 * call it "your own".
 *
 * Returns: %TRUE for a shared machine
 */
gboolean clawt_computer_is_shared(ClawtComputer *self);

/**
 * clawt_computer_shared_owner:
 * @computer_id: an entry under `computers:`
 *
 * The name a shared machine is built under, `c.<id>`, which backends turn
 * into `clawt-c.<id>`. Agent ids cannot hold a dot, so no agent's own
 * machine can ever have the same name.
 *
 * Returns: (transfer full): the owner name
 */
gchar *clawt_computer_shared_owner(const gchar *computer_id);

/**
 * clawt_computer_shared_workspace_path:
 * @agent_id: an agent on a shared computer
 *
 * Returns: (transfer full): where that agent's workspace is on the machine
 */
gchar *clawt_computer_shared_workspace_path(const gchar *agent_id);

/**
 * clawt_computer_add_mount:
 * @self: a #ClawtComputer
 * @mount: (transfer none): a host path to share
 *
 * Adds a mount.  Applied when the computer is provisioned, so calling this
 * afterwards has no effect until it is provisioned again.
 */
/**
 * clawt_computer_describe_mounts:
 * @self: a #ClawtComputer
 * @out: the description being built
 *
 * Appends every share as `host path = path inside`, and says which of
 * the two an agent's own tools can open.  Shared by the backends so the
 * wording cannot drift between them.
 */
void clawt_computer_describe_mounts(ClawtComputer *self, GString *out);

/**
 * clawt_computer_set_described_sources:
 * @self: a #ClawtComputer
 * @sources: (nullable) (element-type utf8 utf8): mount source as written
 *   -> its clawt_mount_resolve_path(), or %NULL to clear
 *
 * What clawt_computer_describe_mounts() says a mount's host path is,
 * instead of resolving it there: an agent start resolves its mount
 * sources on a worker (a realpath() under a hung network mount does not
 * return) and describes the computer on the main context between this
 * and a call with %NULL.  For the description only; nothing that checks
 * or provisions a mount reads it.
 */
void clawt_computer_set_described_sources(ClawtComputer *self,
                                          GHashTable    *sources);

void clawt_computer_add_mount(ClawtComputer *self, ClawtMount *mount);

/**
 * clawt_computer_get_mounts:
 * @self: a #ClawtComputer
 *
 * Returns: (transfer none) (element-type ClawtMount): the mounts
 */
GPtrArray *clawt_computer_get_mounts(ClawtComputer *self);

/**
 * clawt_computer_get_last_error:
 * @self: a #ClawtComputer
 *
 * Returns: (transfer none) (nullable): why it last failed
 */
const gchar *clawt_computer_get_last_error(ClawtComputer *self);

/*< protected >*/

void clawt_computer_set_state(ClawtComputer      *self,
                              ClawtComputerState  state,
                              const gchar        *detail);

void clawt_computer_bind_agent(ClawtComputer *self,
                               const gchar   *agent_id);

/**
 * CLAWT_COMPUTER_COPY_TIMEOUT_SECONDS:
 *
 * How long one `computer.copy` may take.  Under the CLI's own ten-minute
 * wait, so the daemon's answer arrives before the CLI gives up; the ssh
 * backend used its 20-second probe bound, which failed any file that
 * took longer to send while the CLI waited on (VENTURE #876).
 */
#define CLAWT_COMPUTER_COPY_TIMEOUT_SECONDS (570)

/**
 * CLAWT_COMPUTER_MAX_OUTPUT_BYTES:
 *
 * How much of a command's output any backend passes back, per stream.
 *
 * Named once, here, beside the function that applies it. Each backend
 * used to define its own copy of the same number, and the copies are
 * what a reader is really being told about: docs/computers.org states
 * one figure for the whole of clawtilla, so a backend that had drifted
 * -- or, as distrobox had, never applied it at all -- was documented as
 * doing something it did not.
 */
#define CLAWT_COMPUTER_MAX_OUTPUT_BYTES (256 * 1024)

/**
 * clawt_computer_truncate_output:
 * @text: (nullable): output to bound
 * @limit: maximum bytes
 * @out_truncated: (out) (optional): whether anything was removed
 *
 * Bounds command output.
 *
 * Unbounded output is a real failure mode: an agent that runs `find /` gets
 * a reply too large to send and too large to reason about, and the turn is
 * wasted either way.  Truncation is reported rather than hidden, because an
 * agent treating a cut-short listing as complete reaches confident wrong
 * conclusions.
 *
 * Returns: (transfer full): the bounded text
 */
gchar *clawt_computer_truncate_output(const gchar *text,
                                      gsize        limit,
                                      gboolean    *out_truncated);

G_END_DECLS
