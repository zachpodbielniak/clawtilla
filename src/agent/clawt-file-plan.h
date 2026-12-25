/*
 * clawt-file-plan.h - The writes to an agent's rendered files, as data
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>
#include <json-glib/json-glib.h>

#include "config/clawt-secret-ref.h"
#include "agent/clawt-workspace.h"
#include "agent/clawt-agent-login.h"

G_BEGIN_DECLS

/**
 * ClawtFilePlan: (skip)
 *
 * Everything one render of one agent will do to its files, written down
 * before any of it is done (VENTURE #358).
 *
 * A render has two halves that want different threads.  Working out
 * what a region of TOOLS.org should say reads the daemon's config, the
 * tool gate and the skill library -- state that lives on the main
 * context and is not safe to read from anywhere else.  Reading the file,
 * splicing the region in and writing it back is I/O, which must not run
 * on the main context at all.  A plan is the hand-over between them:
 * built on the main context from nothing but strings and owned copies,
 * and applied on a worker that touches nothing else.
 *
 * Ops are grouped.  A group stops at its first failure, which is how
 * clawt_config_write_agent_files() always behaved (a scaffold that could
 * not be written meant no config.yaml either); separate groups carry on
 * regardless, which is how each region of the persona behaved.
 */
typedef struct _ClawtFilePlan ClawtFilePlan;

/**
 * ClawtFilePlanReport:
 * @CLAWT_FILE_PLAN_REPORT_REFUSE: a failure the render reports as a
 *   refusal of the agent, and warns about
 * @CLAWT_FILE_PLAN_REPORT_WARN: a failure that is warned about only
 * @CLAWT_FILE_PLAN_REPORT_NOTE: a failure said as an ordinary message
 * @CLAWT_FILE_PLAN_REPORT_RETURN: a failure not logged at all: whoever
 *   queued the plan reads it from the outcome and reports it as its own
 *
 * How a group's failure is reported once it is back on the main context.
 */
typedef enum {
    CLAWT_FILE_PLAN_REPORT_REFUSE,
    CLAWT_FILE_PLAN_REPORT_WARN,
    CLAWT_FILE_PLAN_REPORT_NOTE,
    CLAWT_FILE_PLAN_REPORT_RETURN
} ClawtFilePlanReport;

/**
 * ClawtFilePlanRegion:
 * @CLAWT_FILE_PLAN_REGION_APPEND: replace the marked region, or append it
 *   at the end of the file when the markers are not there
 * @CLAWT_FILE_PLAN_REGION_PROJECTS: the PROJECTS.org rule: insert after
 *   the `#+` header lines, and drop an emptied region's blank line
 *
 * Where a region goes when its markers are missing.
 */
typedef enum {
    CLAWT_FILE_PLAN_REGION_APPEND,
    CLAWT_FILE_PLAN_REGION_PROJECTS
} ClawtFilePlanRegion;

/**
 * ClawtFilePlanFailure: (skip)
 * @report: how it is to be reported
 * @prefix: (nullable): what the log line puts before the message
 * @error: what went wrong
 *
 * One group that did not finish.
 */
typedef struct {
    ClawtFilePlanReport  report;
    gchar               *prefix;
    GError              *error;
} ClawtFilePlanFailure;

/**
 * ClawtFilePlanOutcome: (skip)
 * @mission_written: a scaffold op marked as the mission wrote its file
 * @identity: (nullable): what a measure op found, owned
 * @failures: (element-type ClawtFilePlanFailure): one per failed group
 * @writes: how many files were written or removed
 * @present: (nullable): path -> path, for each probed file that exists
 * @token: (nullable): the link token a token op found or created, owned;
 *   read on the worker so the daemon can check agents against memory
 *   (VENTURE #421).  Zeroed when cleared.
 * @skipped: the plan was not applied at all -- its agent was being
 *   renamed or removed -- so nothing it names was written (VENTURE #906)
 *
 * What applying a plan did.
 */
typedef struct {
    gboolean           mission_written;
    ClawtIdentitySize *identity;
    GPtrArray         *failures;
    guint              writes;
    GHashTable        *present;
    gchar             *token;
    gboolean           skipped;
} ClawtFilePlanOutcome;

/**
 * clawt_file_plan_new: (skip)
 * @agent_id: (nullable): whose files these are
 *
 * Returns: (transfer full): an empty plan
 */
ClawtFilePlan *clawt_file_plan_new(const gchar *agent_id);

/**
 * clawt_file_plan_add_root: (skip)
 * @self: a plan
 * @path: a directory the agent can write: its workspace or its state
 *   directory
 * @follow: clawt_agent_config_follows_links() for the agent
 *
 * Says how the ops at and below @path treat what they find there: every
 * file of a plan is read and written with the clawt_beneath_ calls, from
 * the root it is under.  An op under no root is judged from its own
 * directory, without following a link.
 */
void clawt_file_plan_add_root(ClawtFilePlan *self,
                              const gchar   *path,
                              gboolean       follow);

/**
 * clawt_file_plan_has_root: (skip)
 * @self: a plan
 * @path: a directory
 *
 * Returns: whether clawt_file_plan_add_root() has said how @path is treated
 */
gboolean clawt_file_plan_has_root(ClawtFilePlan *self,
                                  const gchar   *path);

/**
 * clawt_file_plan_free: (skip)
 * @self: (nullable) (transfer full): a plan
 */
void clawt_file_plan_free(ClawtFilePlan *self);

/**
 * clawt_file_plan_get_agent_id: (skip)
 * @self: a plan
 *
 * Returns: (transfer none) (nullable): whose files these are
 */
const gchar *clawt_file_plan_get_agent_id(ClawtFilePlan *self);

/**
 * clawt_file_plan_is_empty: (skip)
 * @self: a plan
 *
 * Returns: %TRUE when it has no op at all
 */
gboolean clawt_file_plan_is_empty(ClawtFilePlan *self);

/**
 * clawt_file_plan_begin_group: (skip)
 * @self: a plan
 * @report: how a failure in the group is reported
 * @prefix: (nullable): put before its message in the log line
 *
 * Starts a group; every op added after it belongs to it.  A plan with no
 * group started puts its ops in a %CLAWT_FILE_PLAN_REPORT_WARN group.
 */
void clawt_file_plan_begin_group(ClawtFilePlan        *self,
                                 ClawtFilePlanReport   report,
                                 const gchar          *prefix);

/**
 * clawt_file_plan_retarget: (skip)
 * @self: a plan
 * @from: a report kind
 * @to: what groups reporting @from report instead
 *
 * For a caller that reports a builder's failures its own way: an agent
 * start turns the agent files' refusal into the start's error.
 */
void clawt_file_plan_retarget(ClawtFilePlan       *self,
                              ClawtFilePlanReport  from,
                              ClawtFilePlanReport  to);

/**
 * clawt_file_plan_ensure_dir: (skip)
 * @self: a plan
 * @path: a directory
 * @mode: its permissions, if it has to be made
 */
void clawt_file_plan_ensure_dir(ClawtFilePlan *self,
                                const gchar   *path,
                                gint           mode);

/**
 * clawt_file_plan_scaffold: (skip)
 * @self: a plan
 * @path: the file
 * @content: what it is created with
 * @rewrite_if: (nullable): rewrite an existing file when this says so
 * @rewrite_note: (nullable): said with g_message() when it does
 * @mission: whether writing it counts as the mission landing
 *
 * Writes @path only if it does not exist yet.  Never overwrites somebody's
 * file, except one @rewrite_if recognises as clawtilla's own stale copy.
 */
void clawt_file_plan_scaffold(ClawtFilePlan *self,
                              const gchar   *path,
                              const gchar   *content,
                              gboolean     (*rewrite_if)(const gchar *existing),
                              const gchar   *rewrite_note,
                              gboolean       mission);

/**
 * clawt_file_plan_region: (skip)
 * @self: a plan
 * @path: the file
 * @begin_marker: the region's first line
 * @end_marker: its last
 * @section: the whole region, markers included; "" removes it
 * @flavour: where it goes when the markers are not there
 *
 * Splices @section into @path.  A file that does not exist is left alone,
 * as replace_region() always did: the scaffold runs first on every path
 * that matters.  Nothing is written when nothing changed.
 */
void clawt_file_plan_region(ClawtFilePlan       *self,
                            const gchar         *path,
                            const gchar         *begin_marker,
                            const gchar         *end_marker,
                            const gchar         *section,
                            ClawtFilePlanRegion  flavour);

/**
 * ClawtFilePlanSectionFunc: (skip)
 * @data: what the op was given
 *
 * Works out a region's section on the render worker.
 *
 * Returns: (transfer full) (nullable): the whole region, markers
 *   included; %NULL or "" removes it
 */
typedef gchar *(*ClawtFilePlanSectionFunc)(gpointer data);

/**
 * clawt_file_plan_region_deferred: (skip)
 * @self: a plan
 * @path: the file
 * @begin_marker: the region's first line
 * @end_marker: its last
 * @func: works the section out, on the worker
 * @data: (transfer full): for @func
 * @destroy: (nullable): frees @data, wherever the plan is freed
 * @flavour: where it goes when the markers are not there
 *
 * clawt_file_plan_region() for a section that takes I/O to work out: the
 * operator profile reads OPERATOR.org and the fleet's memory store, and
 * reading them while planning held the daemon's main context for every
 * agent start (and every agent of a fleet render).  @func runs where the
 * plan is applied -- the render worker -- and must touch only what @data
 * holds, which must be safe to read from that thread.
 */
void clawt_file_plan_region_deferred(ClawtFilePlan            *self,
                                     const gchar              *path,
                                     const gchar              *begin_marker,
                                     const gchar              *end_marker,
                                     ClawtFilePlanSectionFunc  func,
                                     gpointer                  data,
                                     GDestroyNotify            destroy,
                                     ClawtFilePlanRegion       flavour);

/**
 * clawt_file_plan_region_slot: (skip)
 * @self: a plan
 * @token: text in the last region's section to replace
 * @source: a file whose stripped first contents fill the slot
 * @before: what goes before the value
 * @after: what goes after it
 *
 * Fills a hole in the region added last from a file the worker reads:
 * the VENTURE user an agent's TOOLS.org names lives in its state
 * directory, and reading it is I/O.  An absent or empty file leaves the
 * slot empty.
 */
void clawt_file_plan_region_slot(ClawtFilePlan *self,
                                 const gchar   *token,
                                 const gchar   *source,
                                 const gchar   *before,
                                 const gchar   *after);

/**
 * clawt_file_plan_write: (skip)
 * @self: a plan
 * @path: the file
 * @content: its whole contents
 * @mode: permissions
 * @only_if_changed: leave a file that already says this alone
 * @parent_mode: when not 0, create the parent directory with this mode
 *   before writing (and only then)
 *
 * Writes a whole file, atomically.
 */
void clawt_file_plan_write(ClawtFilePlan *self,
                           const gchar   *path,
                           const gchar   *content,
                           gint           mode,
                           gboolean       only_if_changed,
                           gint           parent_mode);

/**
 * clawt_file_plan_remove: (skip)
 * @self: a plan
 * @path: a file to remove, if it is there
 */
void clawt_file_plan_remove(ClawtFilePlan *self, const gchar *path);

/**
 * clawt_file_plan_token: (skip)
 * @self: a plan
 * @path: the token file
 *
 * Creates a link token at @path unless there is one already.
 */
void clawt_file_plan_token(ClawtFilePlan *self, const gchar *path);

/**
 * clawt_file_plan_secret: (skip)
 * @self: a plan
 * @path: the credential file
 * @ref: (transfer none): the secret, copied
 * @base_dir: (nullable): what a bare file reference resolves against
 * @timeout_seconds: for a command reference
 * @what: names the credential in an error: "what: could not resolve ..."
 * @json_member: (nullable): write `{json_member: value}` rather than the
 *   bare value
 * @username: (nullable): write `{username, password: value}` instead
 *
 * Resolves a secret -- which may read a file or run a command -- and
 * writes it 0600.
 */
void clawt_file_plan_secret(ClawtFilePlan  *self,
                            const gchar    *path,
                            ClawtSecretRef *ref,
                            const gchar    *base_dir,
                            guint           timeout_seconds,
                            const gchar    *what,
                            const gchar    *json_member,
                            const gchar    *username);

/**
 * clawt_file_plan_mcp: (skip)
 * @self: a plan
 * @path: the .mcp.json
 * @clawtilla: (transfer full): clawtilla's own server entry
 * @desktop: (transfer full) (nullable): the guest desktop's entry
 * @wanted: (transfer full): `clawtilla-NAME` -> #JsonObject, the
 *   integrations' entries
 *
 * Merges clawtilla's servers into the agent's .mcp.json, keeping
 * everything else in it, as clawt_workspace_write_mcp_config() did.
 */
void clawt_file_plan_mcp(ClawtFilePlan *self,
                         const gchar   *path,
                         JsonObject    *clawtilla,
                         JsonObject    *desktop,
                         GHashTable    *wanted);

/**
 * clawt_file_plan_mcp_own: (skip)
 * @self: a #ClawtFilePlan
 * @path: where to write them
 *
 * Has the .mcp.json op added last also write clawtilla's servers, and no
 * others, to @path: what a CLI is given that must not start what the
 * agent's computer leaves in the workspace.
 */
void clawt_file_plan_mcp_own(ClawtFilePlan *self, const gchar *path);

/**
 * clawt_file_plan_prune: (skip)
 * @self: a #ClawtFilePlan
 * @dir: a directory the plan keeps files in
 * @keep: (array zero-terminated=1): the names it still wants there
 *
 * Removes from @dir each file a plan before this one kept there and this
 * one does not.  Files clawtilla did not list are left alone.
 */
void clawt_file_plan_prune(ClawtFilePlan       *self,
                           const gchar         *dir,
                           const gchar * const *keep);

/**
 * clawt_file_plan_mcp_env: (skip)
 * @self: a plan
 * @server: the `clawtilla-NAME` key of an entry given to the last mcp op
 * @literals: (transfer full): variable -> value
 * @refs: (transfer full): variable -> #ClawtSecretRef, resolved by the
 *   worker
 * @base_dir: (nullable): what a bare file reference resolves against
 * @timeout_seconds: for a command reference
 * @what: names the block in an error, e.g. "integration 'x': env"
 *
 * The `env` of one integration's entry, resolved where the file is
 * written rather than on the main context.  A secret that cannot be
 * resolved fails the whole .mcp.json write, before the file is read.
 */
void clawt_file_plan_mcp_env(ClawtFilePlan *self,
                             const gchar   *server,
                             GHashTable    *literals,
                             GHashTable    *refs,
                             const gchar   *base_dir,
                             guint          timeout_seconds,
                             const gchar   *what);

/**
 * clawt_file_plan_measure: (skip)
 * @self: a plan
 * @workspace: (nullable): the agent's workspace
 * @names: the identity files, in load order
 *
 * Measures the persona once everything before it is written; the result
 * is the outcome's @identity.
 */
void clawt_file_plan_measure(ClawtFilePlan       *self,
                             const gchar         *workspace,
                             const gchar * const *names);

/**
 * clawt_file_plan_probe: (skip)
 * @self: a plan
 * @path: a file
 *
 * Asks, once everything before it is done, whether @path exists; the
 * answer is in the outcome's @present.  A stat, kept off the main context
 * with the writes it follows.
 */
void clawt_file_plan_probe(ClawtFilePlan *self, const gchar *path);

/**
 * clawt_file_plan_login:
 * @self: the plan
 * @login: the agent's private login
 *
 * Brings the confined agent's own copy of its CLI's login up to date
 * (clawt_login_plan_prepare()).  For a start's plan only.
 *
 * Since: 0.100.0
 */
void clawt_file_plan_login(ClawtFilePlan  *self,
                           ClawtLoginPlan *login);

/**
 * clawt_file_plan_dup_mcp_servers:
 * @self: the plan
 *
 * The servers clawtilla itself puts in the agent's `.mcp.json`, by name,
 * as planned: what the box builder trusts, where the file is the agent's.
 * An `env` that is resolved when the file is written is not in it.
 *
 * Returns: (transfer full) (nullable): the servers, or %NULL when the plan
 *   writes no `.mcp.json`
 *
 * Since: 0.100.0
 */
JsonObject *clawt_file_plan_dup_mcp_servers(ClawtFilePlan *self);

/**
 * clawt_file_plan_absorb: (skip)
 * @self: the plan queued first
 * @newer: (transfer full): a plan for the same agent made after it
 *
 * Folds @newer into @self so that applying the result once leaves the
 * files as applying the two in turn would, with one write per file.
 *
 * Every op has a key -- a region by its file and marker, a whole file by
 * its path.  For a write the newer op wins and the older is dropped; for
 * an op that only creates what is missing (a directory, a scaffolded
 * file, a token) the older one is kept, since it runs first and the
 * newer would find the file there.
 */
void clawt_file_plan_absorb(ClawtFilePlan *self, ClawtFilePlan *newer);

/**
 * clawt_file_plan_apply: (skip)
 * @self: a plan
 * @outcome: (out caller-allocates): what it did; clear it with
 *   clawt_file_plan_outcome_clear()
 *
 * Does the I/O.  Safe on any thread, and touches nothing but the files
 * the plan names.
 */
void clawt_file_plan_apply(ClawtFilePlan        *self,
                           ClawtFilePlanOutcome *outcome);

/**
 * clawt_file_plan_outcome_clear: (skip)
 * @outcome: (nullable): what clawt_file_plan_apply() filled in
 *
 * Frees what it holds, not the struct itself.
 */
void clawt_file_plan_outcome_clear(ClawtFilePlanOutcome *outcome);

/**
 * clawt_file_plan_run: (skip)
 * @self: (transfer full): a plan
 * @mission_written: (out) (optional): the outcome's @mission_written
 * @error: (out) (optional): the first group's failure
 *
 * Applies @self on the calling thread and frees it: the synchronous form
 * the old clawt_workspace_update_*() functions keep for their callers
 * outside the daemon (the CLI, tests).  The daemon queues its plans.
 *
 * Returns: %TRUE when every group finished
 */
gboolean clawt_file_plan_run(ClawtFilePlan  *self,
                             gboolean       *mission_written,
                             GError        **error);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtFilePlan, clawt_file_plan_free)

G_END_DECLS
