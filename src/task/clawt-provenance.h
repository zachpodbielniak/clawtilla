/*
 * clawt-provenance.h - From a line of code back to the request (VENTURE #149)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Two halves.
 *
 * The *ledger* (`<state_dir>/provenance.db`) is one row per step a turn
 * took that can change a file or the outside world: a Write or an Edit
 * with its path, a Bash command (no path -- a shell can touch anything,
 * and the ledger does not pretend to know what), a command on a computer,
 * a clawtilla tool call.  It is the one step store: rehearsals (#148)
 * write their steps here too, marked with a rehearsal id.  Rows are
 * queued in memory and written by a thread of the ledger's own, in
 * batches, so a slow disk never stretches a turn.
 *
 * The *git half* puts provenance into the repository: a checkout gets a
 * `prepare-commit-msg` hook that appends `Clawtilla-*` trailers read
 * from a file the daemon rewrites at every turn start, and an author
 * identity of its own -- all in the checkout's own configuration, never
 * the operator's.  And it reads it back out: `git blame` to a commit,
 * the commit's trailers, and the `clawtilla/<id>` branch when there are
 * none.
 *
 * What joins the two -- the task tree, the request message, the room --
 * is the daemon's (daemon-provenance.c), because only it holds them.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "clawt-enums.h"
#include "chat/clawt-turn-step.h"

G_BEGIN_DECLS

/* ── Step classes ────────────────────────────────────────────────── */

/**
 * CLAWT_PROVENANCE_CLASS_FILE:
 *
 * A tool that writes a file it names: Write, Edit, MultiEdit,
 * NotebookEdit.  The row's path is the file.
 */
#define CLAWT_PROVENANCE_CLASS_FILE "file"

/**
 * CLAWT_PROVENANCE_CLASS_FILE_FAILED:
 *
 * One of the file tools reporting that it failed.  The runtime sends no
 * arguments with a failure, so the row has no path of its own; it
 * follows the started step it belongs to.
 */
#define CLAWT_PROVENANCE_CLASS_FILE_FAILED "file_failed"

/**
 * CLAWT_PROVENANCE_CLASS_SHELL:
 *
 * A shell command the agent's CLI ran itself (Bash).  The command is the
 * detail and the row has no path: a shell can change any file, so a
 * turn that ran one can only be said to have *possibly* changed a line.
 */
#define CLAWT_PROVENANCE_CLASS_SHELL "shell"

/**
 * CLAWT_PROVENANCE_CLASS_EXEC:
 *
 * A command run on a computer (`computer.exec`): the agent's
 * clawtilla_computer_exec, or the operator's own from a client.  No path,
 * for the same reason as %CLAWT_PROVENANCE_CLASS_SHELL.
 */
#define CLAWT_PROVENANCE_CLASS_EXEC "exec"

/**
 * CLAWT_PROVENANCE_CLASS_CLAWTILLA:
 *
 * A `clawtilla_*` tool call, as `tool.rpc` served it.
 */
#define CLAWT_PROVENANCE_CLASS_CLAWTILLA "clawtilla"

/**
 * CLAWT_PROVENANCE_DETAIL_MAX:
 *
 * The longest detail a row keeps, in characters.  A detail is a preview
 * -- the runtime already clips a tool's argument to 160 -- and a cap here
 * keeps a command line pasted into a clawtilla tool from making one row
 * the size of a file.
 */
#define CLAWT_PROVENANCE_DETAIL_MAX (512)

/* ── One step ────────────────────────────────────────────────────── */

/**
 * ClawtProvenanceStep:
 * @id: the row's id in the ledger, increasing in the order rows were
 *   recorded; 0 for a step not written yet
 * @turn: (nullable): the turn it belongs to (clawt_agent_get_turn_id_in())
 * @agent: (nullable): the agent that took it
 * @task: (nullable): the task the turn was working on
 * @room: (nullable): the room the turn ran in
 * @at: when, in microseconds since the epoch
 * @tool: (nullable): the tool's name as its caller spelled it
 * @step_class: one of the `CLAWT_PROVENANCE_CLASS_*` names, or a class
 *   of the writer's own (a rehearsal's)
 * @path: (nullable): the file a file step names; %NULL for every other
 *   class
 * @detail: (nullable): what it was asked to do, one line, redacted
 * @rehearsal_id: (nullable): the rehearsal it was taken in (#148);
 *   %NULL for a real turn
 *
 * One row of the ledger.  Plain fields, because #148 builds these too.
 */
typedef struct _ClawtProvenanceStep ClawtProvenanceStep;

struct _ClawtProvenanceStep {
    gint64  id;
    gchar  *turn;
    gchar  *agent;
    gchar  *task;
    gchar  *room;
    gint64  at;
    gchar  *tool;
    gchar  *step_class;
    gchar  *path;
    gchar  *detail;
    gchar  *rehearsal_id;
};

GType clawt_provenance_step_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_PROVENANCE_STEP (clawt_provenance_step_get_type())

/**
 * clawt_provenance_step_new:
 * @step_class: the step's class
 *
 * An empty step of @step_class, stamped now.
 *
 * Returns: (transfer full): a new #ClawtProvenanceStep
 */
ClawtProvenanceStep *clawt_provenance_step_new(const gchar *step_class);

/**
 * clawt_provenance_step_copy:
 * @self: a #ClawtProvenanceStep
 *
 * Returns: (transfer full): a deep copy
 */
ClawtProvenanceStep *clawt_provenance_step_copy(const ClawtProvenanceStep *self);

/**
 * clawt_provenance_step_free:
 * @self: (nullable): a #ClawtProvenanceStep
 */
void clawt_provenance_step_free(ClawtProvenanceStep *self);

/**
 * clawt_provenance_step_to_json:
 * @self: a #ClawtProvenanceStep
 * @builder: a builder positioned where a value goes
 *
 * Adds the step as an object, with the member names `provenance.steps`
 * documents: `id`, `turn`, `agent`, `task`, `room`, `at` (Unix seconds),
 * `at_us`, `tool`, `class`, `path`, `detail`, `rehearsal_id`.  A %NULL
 * field is left out.
 */
void clawt_provenance_step_to_json(const ClawtProvenanceStep *self,
                                   JsonBuilder               *builder);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtProvenanceStep, clawt_provenance_step_free)

/* ── What gets recorded ──────────────────────────────────────────── */

/**
 * clawt_provenance_classify_tool:
 * @tool: (nullable): a tool's name, possibly with an MCP prefix
 *   (`mcp__server__name`)
 *
 * Which class a *streamed* step of @tool is recorded under: the file
 * tools and the shell.  Everything else a CLI does in a turn -- reading,
 * searching, thinking -- changes nothing and is not kept, and a
 * clawtilla tool is recorded from `tool.rpc` instead, where its
 * arguments and room are known.
 *
 * Matched on the name after the last `__`, ignoring case.
 *
 * Returns: (nullable): %CLAWT_PROVENANCE_CLASS_FILE,
 *   %CLAWT_PROVENANCE_CLASS_SHELL, or %NULL for a step that is not kept
 */
const gchar *clawt_provenance_classify_tool(const gchar *tool);

/**
 * clawt_provenance_step_from_turn:
 * @step: a streamed step, its text and detail as the runtime sent them
 * @turn: (nullable): the turn it belongs to
 * @task: (nullable): the task that turn is working on
 *
 * The ledger row for one streamed step, or %NULL when the step is not
 * kept (see clawt_provenance_classify_tool()).  A file tool's detail is
 * its path -- the runtime previews `file_path`/`path` first -- unless
 * the runtime clipped it, when the row keeps the detail and no path
 * rather than a path that names a different file.  The detail is
 * redacted.
 *
 * Returns: (transfer full) (nullable): the row
 */
ClawtProvenanceStep *clawt_provenance_step_from_turn(ClawtTurnStep *step,
                                                     const gchar   *turn,
                                                     const gchar   *task);

/**
 * clawt_provenance_tool_detail:
 * @tool: a clawtilla tool's name
 * @arguments: (nullable): what it was called with
 *
 * A one-line preview of a clawtilla tool call for the ledger: the first
 * of a few telling arguments (`command`, `agent_id`, `task`, `path`,
 * `url`, `name`, ...), clipped and redacted.
 *
 * Nothing at all for a tool that handles a secret -- any whose name
 * names one (clawtilla_browser_fill_secret, clawtilla_secret_ref) -- or
 * for an argument that does: what such a call carries is a one-shot
 * reference or worse, and the ledger is kept for a year.
 *
 * Returns: (transfer full) (nullable): the preview
 */
gchar *clawt_provenance_tool_detail(const gchar *tool, JsonObject *arguments);

/* ── The ledger ──────────────────────────────────────────────────── */

#define CLAWT_TYPE_PROVENANCE (clawt_provenance_get_type())
G_DECLARE_FINAL_TYPE(ClawtProvenance, clawt_provenance, CLAWT, PROVENANCE,
                     GObject)

/**
 * clawt_provenance_new:
 * @path: the database file, made if missing
 * @error: (out) (optional): return location for a #GError
 *
 * Opens the ledger and starts its writer thread.  The schema is applied
 * here, on the caller's thread, so a file that cannot be opened is an
 * error now rather than a silent thread later.
 *
 * Returns: (transfer full) (nullable): the ledger, or %NULL with @error
 */
ClawtProvenance *clawt_provenance_new(const gchar *path, GError **error);

/**
 * clawt_provenance_get_path:
 * @self: a #ClawtProvenance
 *
 * Returns: (transfer none): the database file
 */
const gchar *clawt_provenance_get_path(ClawtProvenance *self);

/**
 * clawt_provenance_set_flush_interval:
 * @self: a #ClawtProvenance
 * @milliseconds: how long a queued row may wait for its batch; at least 1
 *
 * The batching timer.  A batch is also written early once
 * 256 rows are waiting.
 */
void clawt_provenance_set_flush_interval(ClawtProvenance *self,
                                         guint            milliseconds);

/**
 * clawt_provenance_set_pending_max:
 * @self: a #ClawtProvenance
 * @rows: how many rows may wait for the database; at least 1
 *
 * What clawt_provenance_record() gives a new step up at, with a warning, so
 * that a lock that never ends does not take the memory.  20000 unless set.
 *
 * Since: 0.110.4
 */
void clawt_provenance_set_pending_max(ClawtProvenance *self,
                                      guint            rows);

/**
 * clawt_provenance_record:
 * @self: a #ClawtProvenance
 * @step: the row; copied
 *
 * Queues a row and returns.  Never touches the disk: the writer thread
 * does, on its own connection, in batches.  The detail is redacted
 * (clawt_redact_secrets()) and clipped to %CLAWT_PROVENANCE_DETAIL_MAX
 * before it is queued, so nothing unredacted is held even in memory.
 * A step with no `at` is stamped now.
 *
 * This is the whole write API, for real turns and rehearsals alike: a
 * rehearsal sets @step's `rehearsal_id`.
 */
void clawt_provenance_record(ClawtProvenance           *self,
                             const ClawtProvenanceStep *step);

/**
 * clawt_provenance_flush:
 * @self: a #ClawtProvenance
 *
 * Waits until every row queued before the call is on disk, for as long as
 * two attempts at a locked database take.  Blocks: for tests, never for a
 * turn.
 *
 * Returns: %TRUE when they are, %FALSE when some still wait (0.110.4; it
 *   returned nothing before, and waited without a limit)
 */
gboolean clawt_provenance_flush(ClawtProvenance *self);

/**
 * clawt_provenance_close:
 * @self: a #ClawtProvenance
 *
 * Writes every row that is queued and ends the writer, for shutdown.  A
 * database that is still locked is given one whole attempt, some ten
 * seconds at most; what it did not take is given up and counted in a
 * warning (VENTURE #1061).
 * Letting go of the ledger does the same, but only with the last
 * reference: a job that was still reading a turn's commits held one, and
 * the last rows waited for it (VENTURE #1058).
 *
 * Reads and clawt_provenance_record_commits() still answer afterwards; a
 * step recorded afterwards is dropped.  Closing twice does nothing.
 * Blocks.
 */
void clawt_provenance_close(ClawtProvenance *self);

/**
 * clawt_provenance_get_pending:
 * @self: a #ClawtProvenance
 *
 * Counts a row until it is on disk, one the database refused included: it
 * is kept and tried again.
 *
 * Returns: how many rows are queued and not yet written
 */
guint clawt_provenance_get_pending(ClawtProvenance *self);

/**
 * clawt_provenance_steps_for_turn:
 * @self: a #ClawtProvenance
 * @turn: a turn id
 * @error: (out) (optional): return location for a #GError
 *
 * Every row of @turn, oldest first -- including rows still queued, so a
 * reader never misses a step because the batch had not gone out.
 *
 * Returns: (transfer full) (element-type ClawtProvenanceStep) (nullable):
 *   the rows, or %NULL with @error
 */
GPtrArray *clawt_provenance_steps_for_turn(ClawtProvenance  *self,
                                           const gchar      *turn,
                                           GError          **error);

/**
 * clawt_provenance_steps_for_task:
 * @self: a #ClawtProvenance
 * @task: a task id
 * @error: (out) (optional): return location for a #GError
 *
 * As clawt_provenance_steps_for_turn(), for every turn on @task.
 *
 * Returns: (transfer full) (element-type ClawtProvenanceStep) (nullable):
 *   the rows, or %NULL with @error
 */
GPtrArray *clawt_provenance_steps_for_task(ClawtProvenance  *self,
                                           const gchar      *task,
                                           GError          **error);

/**
 * clawt_provenance_steps_for_rehearsal:
 * @self: a #ClawtProvenance
 * @rehearsal_id: a rehearsal's id
 * @error: (out) (optional): return location for a #GError
 *
 * As clawt_provenance_steps_for_turn(), for every row #148 recorded
 * under @rehearsal_id.
 *
 * Returns: (transfer full) (element-type ClawtProvenanceStep) (nullable):
 *   the rows, or %NULL with @error
 */
GPtrArray *clawt_provenance_steps_for_rehearsal(ClawtProvenance  *self,
                                                const gchar      *rehearsal_id,
                                                GError          **error);

/**
 * clawt_provenance_prune:
 * @self: a #ClawtProvenance
 * @keep_days: rows older than this many days go; 0 keeps every row
 *
 * Queues the prune for the writer thread and returns.
 */
void clawt_provenance_prune(ClawtProvenance *self, guint keep_days);

/* ── Commits the daemon saw a turn make (VENTURE #366) ───────────── */

/**
 * ClawtProvenanceCommit:
 * @sha: the commit's full object name
 * @task: (nullable): the task whose checkout it was made in
 * @agent: (nullable): the task's assignee, whose turn it was
 * @turn: (nullable): the turn that made it
 * @request: (nullable): the room message that asked for the task
 * @at: when it was committed, in seconds since the epoch (the commit's
 *   committer time)
 *
 * One commit the daemon found in a task's checkout when a turn ended
 * (clawt_provenance_record_commits()).  What a commit with no
 * Clawtilla-* trailers is answered from -- the checkout.provenance:
 * false case, where git uses the host's hooks and identity and no
 * trailer is written.
 */
typedef struct _ClawtProvenanceCommit ClawtProvenanceCommit;

struct _ClawtProvenanceCommit {
    gchar  *sha;
    gchar  *task;
    gchar  *agent;
    gchar  *turn;
    gchar  *request;
    gint64  at;
};

GType clawt_provenance_commit_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_PROVENANCE_COMMIT (clawt_provenance_commit_get_type())

/**
 * clawt_provenance_commit_new:
 * @sha: the commit's full object name
 *
 * Returns: (transfer full): a commit record naming nothing else yet
 */
ClawtProvenanceCommit *clawt_provenance_commit_new(const gchar *sha);

/**
 * clawt_provenance_commit_copy:
 * @self: a #ClawtProvenanceCommit
 *
 * Returns: (transfer full): a deep copy
 */
ClawtProvenanceCommit *clawt_provenance_commit_copy(
    const ClawtProvenanceCommit *self);

/**
 * clawt_provenance_commit_free:
 * @self: (nullable): a #ClawtProvenanceCommit
 */
void clawt_provenance_commit_free(ClawtProvenanceCommit *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtProvenanceCommit,
                              clawt_provenance_commit_free)

/**
 * clawt_provenance_record_commits:
 * @self: a #ClawtProvenance
 * @commits: (element-type ClawtProvenanceCommit): the commits to keep
 * @out_new: (out) (optional) (transfer full) (element-type utf8): the
 *   shas that were not recorded before this call, in @commits' order
 * @error: (out) (optional): return location for a #GError
 *
 * Keeps each commit's task, agent, turn and request, in one
 * transaction.  A sha recorded already keeps its first record: a later
 * turn's end sees every commit since the checkout's base again, and the
 * turn that made a commit is the first one to see it.  Pruned with the
 * steps, by provenance.keep_days, from when it was recorded.
 *
 * Blocks on the disk: call it from a worker, never from a loop.
 *
 * Returns: %TRUE when written; %FALSE with @error
 */
gboolean clawt_provenance_record_commits(ClawtProvenance  *self,
                                         GPtrArray        *commits,
                                         GPtrArray       **out_new,
                                         GError          **error);

/**
 * clawt_provenance_commit_lookup:
 * @self: a #ClawtProvenance
 * @sha: a commit's full object name
 * @error: (out) (optional): return location for a #GError
 *
 * The record clawt_provenance_record_commits() kept for @sha.  Blocks on
 * the disk: call it from a worker.
 *
 * Returns: (transfer full) (nullable): the record, or %NULL when there is
 *   none (@error unset) or it could not be read (@error set)
 */
ClawtProvenanceCommit *clawt_provenance_commit_lookup(ClawtProvenance  *self,
                                                      const gchar      *sha,
                                                      GError          **error);

/* ── The git half ────────────────────────────────────────────────── */

/**
 * CLAWT_PROVENANCE_TRAILER_TASK:
 *
 * The commit trailer naming the task (`Clawtilla-Task: task-...`).
 */
#define CLAWT_PROVENANCE_TRAILER_TASK "Clawtilla-Task"

/**
 * CLAWT_PROVENANCE_TRAILER_AGENT:
 *
 * The commit trailer naming the agent.
 */
#define CLAWT_PROVENANCE_TRAILER_AGENT "Clawtilla-Agent"

/**
 * CLAWT_PROVENANCE_TRAILER_TURN:
 *
 * The commit trailer naming the turn.
 */
#define CLAWT_PROVENANCE_TRAILER_TURN "Clawtilla-Turn"

/**
 * CLAWT_PROVENANCE_TRAILER_REQUEST:
 *
 * The commit trailer naming the message that asked for the work.
 */
#define CLAWT_PROVENANCE_TRAILER_REQUEST "Clawtilla-Request"

/**
 * clawt_provenance_git_dir:
 * @checkout: a checkout's top directory
 *
 * The checkout's own git directory, read from `.git` without running
 * git: the directory itself, or what a worktree's `.git` file points at.
 *
 * Returns: (transfer full) (nullable): the directory, or %NULL when
 *   @checkout has no `.git`
 */
gchar *clawt_provenance_git_dir(const gchar *checkout);

/**
 * clawt_provenance_install:
 * @checkout: the checkout's top directory
 * @worktree: whether it is a `git worktree` of the operator's repository
 *   (%TRUE) or a clone of its own (%FALSE)
 * @author_name: (nullable): the name to commit as, or %NULL to set no
 *   identity, so git takes the repository's or the global one
 * @author_email: (nullable): the e-mail address to commit as; %NULL
 *   exactly when @author_name is
 * @trailers: whether commits carry the four `Clawtilla-*` trailers
 * @error: (out) (optional): return location for a #GError
 *
 * Makes the checkout record provenance, touching nothing but the
 * checkout's own configuration and git directory:
 *
 * - `core.hooksPath` names `<git dir>/clawtilla/hooks`, holding a
 *   `prepare-commit-msg` that appends the four trailers from
 *   `<git dir>/clawtilla/provenance` (with @trailers), and a shim for
 *   every other client hook (and for `prepare-commit-msg` without
 *   @trailers) that runs the repository's own one when it has one -- so
 *   the operator's hooks still run in the checkout, unmodified.
 * - `user.name` is @author_name and `user.email` @author_email, when
 *   given.
 *
 * For a worktree both go in its per-worktree configuration
 * (`git config --worktree`), which needs `extensions.worktreeConfig` in
 * the repository: set when missing, and the only key this ever writes
 * outside the checkout.  Without it the worktree's `core.hooksPath` and
 * `user.*` would land in the shared configuration -- the operator's.
 * A clone's are in the clone, with a relative hooks path, so the hook
 * is found at the same place inside a container or VM as on the host.
 *
 * Returns: %TRUE when the checkout records provenance
 */
gboolean clawt_provenance_install(const gchar  *checkout,
                                  gboolean      worktree,
                                  const gchar  *author_name,
                                  const gchar  *author_email,
                                  gboolean      trailers,
                                  GError      **error);

/**
 * clawt_provenance_write_turn:
 * @checkout: the checkout's top directory
 * @task: (nullable): the task
 * @agent: (nullable): the agent
 * @turn: (nullable): the turn now starting
 * @request: (nullable): the message that asked for the work
 * @error: (out) (optional): return location for a #GError
 *
 * Rewrites `<git dir>/clawtilla/provenance`, which the hook reads at
 * every commit.  One `Key: value` line per trailer.  Written without an
 * fsync: it is rewritten every turn and losing it to a crash costs one
 * commit its trailers, which `why` then says.
 *
 * Returns: %TRUE when written
 */
gboolean clawt_provenance_write_turn(const gchar  *checkout,
                                     const gchar  *task,
                                     const gchar  *agent,
                                     const gchar  *turn,
                                     const gchar  *request,
                                     GError      **error);

/**
 * clawt_provenance_blame:
 * @path: the file, absolute, or relative to @repo
 * @repo: (nullable): a directory inside the repository; %NULL to take
 *   the repository @path is in
 * @rev: (nullable): the revision to blame, e.g. a branch; %NULL for the
 *   work tree as it stands
 * @first: the first line, from 1
 * @last: the last line; 0 or below @first for @first alone
 * @error: (out) (optional): return location for a #GError
 *
 * The git half of `why`, run to completion: `git blame -w -M -C
 * --porcelain` over the lines, then for each commit its subject, author,
 * trailers, and -- only when it has no trailers -- the `clawtilla/<id>`
 * branches that contain it.  Blocks on git, so run it off the main loop.
 *
 * No git command reads a file of the work tree: once the repository is
 * found, git runs with GIT_DIR set and an empty GIT_WORK_TREE, so no
 * filter, .gitattributes or .mailmap of the work tree applies.  With @rev
 * %NULL the file is read here and compared with HEAD's copy of it line
 * by line (whitespace ignored, as `-w` does), and only the lines HEAD
 * still has are blamed -- in HEAD.  The others are uncommitted, as is
 * every line of a file HEAD does not have.
 *
 * Refused (%CLAWT_ERROR_INVALID_ARGUMENT) for a path outside a git
 * repository, and for one outside @repo.
 *
 * The answer is an object: `repo` (the top directory), `path` (relative
 * to it), `line`, `line_end`, and `commits`, an array of objects each
 * with `lines` (the line numbers it answers for), `uncommitted`, and,
 * when committed, `sha`, `short`, `summary`, `author`, `email`, `at`
 * (Unix seconds, the author date), `committed_at`, `trailers` (object
 * of arrays, keyed by the trailer names above, from at most the first 64
 * trailer lines; `trailers_capped`, the 64, is set when there were more)
 * and `branch_tasks` (array of task ids whose `clawtilla/` branch
 * contains the commit).  @rev must name a commit, and never starts with
 * '-': it is resolved before blame sees it.
 *
 * Returns: (transfer full) (nullable): the answer, or %NULL with @error
 */
JsonNode *clawt_provenance_blame(const gchar  *path,
                                 const gchar  *repo,
                                 const gchar  *rev,
                                 guint         first,
                                 guint         last,
                                 GError      **error);

/**
 * CLAWT_PROVENANCE_NOT_YOURS:
 *
 * What an agent is told when it asks `why` about a repository it may not
 * read: the same words whether or not the path exists, so the refusal
 * says nothing about the operator's disk.
 */
#define CLAWT_PROVENANCE_NOT_YOURS \
    "you may ask why only about the checkouts of your own tasks (or a " \
    "repository the operator lists in provenance.agent_repos)"

/**
 * clawt_provenance_blame_within:
 * @path: the file, absolute, or relative to @repo
 * @repo: (nullable): a directory inside the repository
 * @rev: (nullable): the revision to blame; %NULL for the work tree
 * @first: the first line, from 1
 * @last: the last line
 * @roots: (nullable) (array zero-terminated=1): directories the file and
 *   the repository must lie in; %NULL for anywhere
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_provenance_blame(), confined.  @path, @repo and the top level git
 * reports for them must each be one of @roots or under one, after
 * symbolic links are resolved; the first two are checked before git runs
 * at all.  Anything else is refused with %CLAWT_ERROR_PERMISSION_DENIED
 * and %CLAWT_PROVENANCE_NOT_YOURS.
 *
 * Every git command either function runs is hardened against the
 * repository's own configuration (docs/provenance.org, "Reading a
 * repository nobody vouches for"): an agent writes its checkout's
 * configuration, and git would run what it names as the daemon.
 *
 * Returns: (transfer full) (nullable): the answer, or %NULL with @error
 */
JsonNode *clawt_provenance_blame_within(const gchar         *path,
                                        const gchar         *repo,
                                        const gchar         *rev,
                                        guint                first,
                                        guint                last,
                                        const gchar * const *roots,
                                        GError             **error);

/**
 * clawt_provenance_blame_confined:
 * @path: the file, absolute, or relative to @repo
 * @repo: (nullable): a directory inside the repository
 * @rev: (nullable): the revision to blame; %NULL for the work tree
 * @first: the first line, from 1
 * @last: the last line
 * @roots: (nullable) (array zero-terminated=1): directories the file, the
 *   repository and its work tree's top must lie in; %NULL for anywhere
 * @git_roots: (nullable) (array zero-terminated=1): directories the
 *   repository's git directory, common directory and object stores
 *   (alternates included) must lie in; %NULL for @roots
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_provenance_blame_within(), with the repository's history held to
 * @git_roots as well: a worktree's git directory lives in the repository
 * it was added from, outside the checkout.  A work tree whose top is
 * below a root must have a `.git` directory, never a `.git` file.  With
 * @roots set, every git command runs confined to @roots and @git_roots
 * (Landlock); a kernel that cannot confine it refuses the question with
 * %CLAWT_ERROR_NOT_SUPPORTED.  A refusal is
 * %CLAWT_ERROR_PERMISSION_DENIED with %CLAWT_PROVENANCE_NOT_YOURS.
 *
 * Returns: (transfer full) (nullable): the answer, or %NULL with @error
 */
JsonNode *clawt_provenance_blame_confined(const gchar         *path,
                                          const gchar         *repo,
                                          const gchar         *rev,
                                          guint                first,
                                          guint                last,
                                          const gchar * const *roots,
                                          const gchar * const *git_roots,
                                          GError             **error);

/**
 * clawt_provenance_error_for_agent:
 * @error: (nullable): an error from clawt_provenance_blame()
 *
 * @error's message without what git printed on stderr, which is never an
 * agent's to read: git can be made to print a line of a file it was
 * pointed at.  The operator's doors show the whole message.
 *
 * Returns: (transfer full): the message to give an agent
 */
gchar *clawt_provenance_error_for_agent(const GError *error);

/**
 * clawt_provenance_is_ancestor:
 * @repo: a directory inside the repository
 * @commit: a commit
 * @of: another commit
 *
 * Whether @commit is @of or one of its ancestors (`git merge-base
 * --is-ancestor`).  What tells a commit a task's branch *made* from one
 * it started from: the branch contains both, and only the second is an
 * ancestor of the task's base.  Blocks on git.
 *
 * Returns: %TRUE when it is; %FALSE when it is not or git could not say
 */
gboolean clawt_provenance_is_ancestor(const gchar *repo,
                                      const gchar *commit,
                                      const gchar *of);

/**
 * clawt_provenance_is_ancestor_within:
 * @repo: a directory inside the repository
 * @commit: a commit
 * @of: another commit
 * @read_roots: (nullable) (array zero-terminated=1): the only directories
 *   git may read beneath (with the system's); %NULL for anywhere
 *
 * clawt_provenance_is_ancestor(), for an agent's question: git runs
 * confined to @read_roots, and a kernel that cannot confine it answers
 * no.
 *
 * Returns: %TRUE when it is; %FALSE when it is not or git could not say
 */
gboolean clawt_provenance_is_ancestor_within(const gchar         *repo,
                                             const gchar         *commit,
                                             const gchar         *of,
                                             const gchar * const *read_roots);

/**
 * clawt_provenance_commits_between:
 * @checkout: a task's checkout
 * @base: the full object name the checkout started from
 * @branch: (nullable): the checkout's own branch (`clawtilla/<id>`);
 *   commits any *other* local branch holds are left out
 * @read_roots: (nullable) (array zero-terminated=1): the only directories
 *   git may read beneath (with the system's); %NULL for anywhere
 * @max: at most this many commits, newest first
 * @error: (out) (optional): return location for a #GError
 *
 * The commits on @checkout's HEAD that @base does not have (`git
 * rev-list --timestamp <base>..HEAD`, less what another local branch
 * holds), each with only its sha and its
 * committer time (@at) filled in.  The same hardened, confined reading
 * run as blame: the checkout is the agent's to write, so its
 * configuration must not reach a git the daemon runs.  A @base that is
 * not a full object name is refused.  Blocks on git: a worker's call.
 *
 * Returns: (transfer full) (element-type ClawtProvenanceCommit) (nullable):
 *   the commits, or %NULL with @error
 */
GPtrArray *clawt_provenance_commits_between(const gchar         *checkout,
                                            const gchar         *base,
                                            const gchar         *branch,
                                            const gchar * const *read_roots,
                                            guint                max,
                                            GError             **error);

/**
 * clawt_provenance_set_state_dir:
 * @state_dir: (nullable): the daemon's state directory; %NULL to forget it
 *
 * Process-wide: where a `why` question's empty work tree is made when the
 * session has no `XDG_RUNTIME_DIR` -- `<state_dir>/why`, a 0700 directory.
 * With `XDG_RUNTIME_DIR` it is `$XDG_RUNTIME_DIR/clawtilla/why`; with
 * neither, the user's state directory's `clawtilla/why`.  Never the
 * temporary directory, where a process of the daemon's user could swap
 * the tree for a symlink (#149 round 4).  The daemon calls it as it opens
 * the ledger.
 */
void clawt_provenance_set_state_dir(const gchar *state_dir);

/**
 * clawt_provenance_diff_locate:
 * @diff: a unified diff (`git diff` output)
 * @index: a line of @diff, from 0
 * @out_path: (out) (transfer full) (optional): the file, as the diff
 *   names it on its `+++ b/` side
 * @out_line: (out) (optional): the line number in the new file
 *
 * What a click on a line of a task's diff asks about: the file and line
 * number of an added or unchanged line.  A removed line, a header or a
 * line outside a hunk is in no current file and has no answer.
 *
 * Returns: %TRUE when @index is a line of a current file
 */
gboolean clawt_provenance_diff_locate(const gchar  *diff,
                                      guint         index,
                                      gchar       **out_path,
                                      guint        *out_line);

/**
 * clawt_provenance_render_text:
 * @answer: a `provenance.why` reply
 * @tree: print every hop of the delegation chain rather than only the
 *   root's request
 *
 * The answer as `clawtilla why` prints it: a heading per commit, then
 * one line per hop, label first.  Reads exactly the members
 * docs/ipc-protocol.org documents, so every client that shows text
 * shows the same words.
 *
 * Returns: (transfer full): the text
 */
gchar *clawt_provenance_render_text(JsonObject *answer, gboolean tree);

G_END_DECLS
