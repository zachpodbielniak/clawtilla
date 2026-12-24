/*
 * clawt-condition.h - A condition tree a routine or a wait can check
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * One tree, used by a conditional routine and by a wait.  Checking it
 * costs no model turn: code evaluates it and wakes the agent only when
 * the firing policy says so.
 *
 * A tree is `all`, `any`, `not`, or a leaf.  A leaf has `kind` and that
 * kind's fields, and may carry `for` (it must hold this many checks in
 * a row).  The same tree parses from YAML (the config, and a GTK builder
 * round-trip) and from JSON (the MCP tools and the IPC verbs).
 *
 * ERROR is not FALSE.  A timeout, a crash, or a command that exits
 * non-zero when no expect_* was given is ERROR.  Combinators evaluate
 * every child, so the log is complete, and then combine:
 *
 *   all: any FALSE is FALSE; otherwise any ERROR is ERROR; otherwise TRUE
 *   any: any TRUE is TRUE; otherwise any ERROR is ERROR; otherwise FALSE
 *   not: TRUE and FALSE invert; ERROR stays ERROR
 *
 * A leaf whose kind is not built yet (crispy, venture, usage,
 * integration) is accepted by the schema and evaluates to ERROR
 * "not available yet".  clawt_condition_register_leaf() replaces a stub.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

#include "clawt-types.h"

G_BEGIN_DECLS

/**
 * ClawtRoutineKind:
 * @CLAWT_ROUTINE_KIND_SIMPLE: the schedule wakes the agent every time
 * @CLAWT_ROUTINE_KIND_CONDITIONAL: the schedule checks a condition, and
 *   the agent is woken only when that condition holds
 *
 * `routines.kind`.  Absent means simple, which is every routine that
 * existed before the key did.
 */
typedef enum {
	CLAWT_ROUTINE_KIND_SIMPLE = 0,
	CLAWT_ROUTINE_KIND_CONDITIONAL
} ClawtRoutineKind;

/**
 * ClawtRoutineFire:
 * @CLAWT_ROUTINE_FIRE_ON_CHANGE: wake on the false-to-true edge
 * @CLAWT_ROUTINE_FIRE_WHILE_TRUE: wake on every check that is true,
 *   subject to the cooldown and the daily cap
 *
 * `routines.fire`.  Absent means on_change.
 */
typedef enum {
	CLAWT_ROUTINE_FIRE_ON_CHANGE = 0,
	CLAWT_ROUTINE_FIRE_WHILE_TRUE
} ClawtRoutineFire;

/**
 * ClawtConditionResult:
 * @CLAWT_CONDITION_TRUE: the tree holds
 * @CLAWT_CONDITION_FALSE: the tree does not hold
 * @CLAWT_CONDITION_ERROR: the tree could not be judged
 *
 * ERROR is a third answer.  It never wakes the agent.
 */
typedef enum {
	CLAWT_CONDITION_TRUE = 0,
	CLAWT_CONDITION_FALSE,
	CLAWT_CONDITION_ERROR
} ClawtConditionResult;

#define CLAWT_TYPE_ROUTINE_KIND (clawt_routine_kind_get_type())
GType clawt_routine_kind_get_type(void) G_GNUC_CONST;

#define CLAWT_TYPE_ROUTINE_FIRE (clawt_routine_fire_get_type())
GType clawt_routine_fire_get_type(void) G_GNUC_CONST;

/**
 * ClawtRoutineNotify:
 * @CLAWT_ROUTINE_NOTIFY_FULL: the gist as the title, the whole result as
 *   the body
 * @CLAWT_ROUTINE_NOTIFY_SUMMARY: the gist alone
 * @CLAWT_ROUTINE_NOTIFY_NONE: no notification for its result
 *
 * `routines.notify_result` (since 0.83.6, VENTURE #246).  Absent means
 * full.
 */
typedef enum {
	CLAWT_ROUTINE_NOTIFY_FULL = 0,
	CLAWT_ROUTINE_NOTIFY_SUMMARY,
	CLAWT_ROUTINE_NOTIFY_NONE
} ClawtRoutineNotify;

#define CLAWT_TYPE_ROUTINE_NOTIFY (clawt_routine_notify_get_type())
GType clawt_routine_notify_get_type(void) G_GNUC_CONST;

#define CLAWT_TYPE_CONDITION_RESULT (clawt_condition_result_get_type())
GType clawt_condition_result_get_type(void) G_GNUC_CONST;

/**
 * CLAWT_CONDITION_STDOUT_CAP:
 *
 * How much of a command's stdout a leaf keeps, in bytes.
 */
#define CLAWT_CONDITION_STDOUT_CAP (64 * 1024)

/**
 * CLAWT_CONDITION_PROMPT_CAP:
 *
 * How much of the evaluated values a wake's prompt carries, in bytes,
 * before the fence is wrapped around it.
 */
#define CLAWT_CONDITION_PROMPT_CAP (8 * 1024)

/**
 * CLAWT_CONDITION_TIMEOUT_DEFAULT:
 *
 * A command or URL leaf's timeout, in seconds, when the leaf does not
 * name one.
 */
#define CLAWT_CONDITION_TIMEOUT_DEFAULT (30)

/**
 * CLAWT_CONDITION_TIMEOUT_MAX:
 *
 * The longest a command, script_file or git leaf may run, in seconds.
 * An hour or more is refused.  A URL leaf does not use this ceiling:
 * an hour or more there is the default.
 */
#define CLAWT_CONDITION_TIMEOUT_MAX (3599)

/**
 * CLAWT_CONDITION_MAX_DEPTH:
 *
 * How deep a condition tree may be.  The root counts as 1.  A deeper
 * tree is refused while it is parsed and again while it is evaluated.
 */
#define CLAWT_CONDITION_MAX_DEPTH (12)

/**
 * CLAWT_CONDITION_WHEN_MAX:
 *
 * How large a `when` document may be, in bytes, before it is parsed.
 * A larger document is refused and the parser is not asked.
 */
#define CLAWT_CONDITION_WHEN_MAX (64 * 1024)

/**
 * CLAWT_CONDITION_FOR_MAX:
 *
 * The largest `for` a leaf may name.  The streak is a #gint, and a
 * larger count would wrap negative when it is stored, so the leaf
 * would report TRUE on the first check.  A larger count is refused
 * while the tree is parsed.
 */
#define CLAWT_CONDITION_FOR_MAX (G_MAXINT)

/**
 * CLAWT_CONDITION_LOG_KEEP:
 *
 * How many checks one routine's evaluation log keeps.
 */
#define CLAWT_CONDITION_LOG_KEEP (200)

#define CLAWT_TYPE_CONDITION (clawt_condition_get_type())

GType clawt_condition_get_type(void) G_GNUC_CONST;

/**
 * clawt_condition_ref:
 * @self: a #ClawtCondition
 *
 * Returns: (transfer full): @self
 */
ClawtCondition *clawt_condition_ref(ClawtCondition *self);

/**
 * clawt_condition_unref:
 * @self: (transfer full) (nullable): a #ClawtCondition
 */
void clawt_condition_unref(ClawtCondition *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtCondition, clawt_condition_unref)

/**
 * clawt_condition_parse_json:
 * @node: a JSON object: `all`, `any`, `not`, or a leaf
 * @path: the path this node sits at, used in errors (`when`, `when.any[1]`)
 * @error: (out) (optional): return location for a #GError
 *
 * Parses a tree.  The path of a bad field is the start of the message,
 * for example `when.any[1].stdout_matches: bad regex`.
 *
 * Returns: (transfer full) (nullable): the tree, or %NULL
 */
ClawtCondition *clawt_condition_parse_json(JsonNode     *node,
                                           const gchar  *path,
                                           GError      **error);

/**
 * clawt_condition_to_json:
 * @self: a #ClawtCondition
 *
 * Returns: (transfer full): the tree as a JSON object
 */
JsonNode *clawt_condition_to_json(ClawtCondition *self);

/**
 * clawt_condition_parse_yaml:
 * @yaml: a YAML mapping of one tree
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the tree, or %NULL
 */
ClawtCondition *clawt_condition_parse_yaml(const gchar  *yaml,
                                           GError      **error);

/**
 * clawt_condition_to_yaml:
 * @self: a #ClawtCondition
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the tree as YAML
 */
gchar *clawt_condition_to_yaml(ClawtCondition  *self,
                               GError         **error);

/**
 * clawt_condition_text_rename_agent:
 * @text: (nullable): a tree as JSON text, as a wait keeps it
 * @from: an agent's id before a rename
 * @to: its id after
 *
 * @text with every leaf about @from made about @to.
 *
 * Returns: (transfer full) (nullable): the new text, or %NULL when no
 *   leaf names @from
 *
 * Since: 0.104.0
 */
gchar *clawt_condition_text_rename_agent(const gchar *text,
                                         const gchar *from,
                                         const gchar *to);

/**
 * clawt_condition_mapping_to_yaml:
 * @node: a JSON object
 * @error: (out) (optional): return location for a #GError
 *
 * Writes one mapping with the same YAML generator a condition tree
 * uses, and the same quoting: a string YAML would read back as a
 * boolean or a number (`true`, `no`, `42`, `1.0`) is written quoted.
 * A client editing a routine as YAML calls this rather than keeping a
 * writer of its own, so the document and the tree cannot drift into
 * two dialects.
 *
 * Returns: (transfer full) (nullable): the YAML text
 */
gchar *clawt_condition_mapping_to_yaml(JsonNode  *node,
                                       GError   **error);

/**
 * clawt_condition_mapping_from_yaml:
 * @yaml: a YAML mapping
 * @error: (out) (optional): return location for a #GError
 *
 * Reads one mapping with the same parser a condition tree uses. A
 * quoted or block scalar stays a string; a plain scalar is what YAML
 * says it is. The `when` member is not judged here: the caller parses
 * that with clawt_condition_parse_json().
 *
 * Returns: (transfer full) (nullable): a JSON object
 */
JsonNode *clawt_condition_mapping_from_yaml(const gchar  *yaml,
                                            GError      **error);

/**
 * clawt_condition_validate:
 * @self: a #ClawtCondition
 * @path: the path of the root, usually `when`
 * @error: (out) (optional): return location for a #GError
 *
 * Checks every leaf's fields.  A bad regex, a bad duration, an unknown
 * kind or a missing required field fails here, with the path of the field.
 * So does a leaf under an odd number of `not`s that can never be false,
 * such as a command with no expect_exit: that `not` could never be true.
 *
 * Returns: %TRUE when the tree can be evaluated
 */
gboolean clawt_condition_validate(ClawtCondition  *self,
                                  const gchar     *path,
                                  GError         **error);

/**
 * CLAWT_CONDITION_DURATION_MAX:
 *
 * The longest duration clawt_condition_parse_duration() accepts, in
 * seconds.  Far past anything meant, and small enough that the same
 * length in microseconds, added to a time, still fits a #gint64.
 */
#define CLAWT_CONDITION_DURATION_MAX (G_GINT64_CONSTANT(1000000000000))

/**
 * CLAWT_ROUTINE_TICK_SLACK_US:
 *
 * How early, in microseconds, a routine tick may be and still count as
 * the one an interval was waiting for.  The scheduler's timer is not
 * exact: a tick a few milliseconds short of `every` or `cooldown` was
 * told to wait, and the check slipped a whole tick.
 */
#define CLAWT_ROUTINE_TICK_SLACK_US (G_USEC_PER_SEC)

/**
 * clawt_condition_parse_duration:
 * @text: `30`, `30s`, `5m`, `1h` or `2d`
 * @out_seconds: (out): the length in seconds
 * @error: (out) (optional): return location for a #GError
 *
 * At most %CLAWT_CONDITION_DURATION_MAX, so a caller may turn the answer
 * into microseconds and add it to a time.
 *
 * Returns: %TRUE when @text is a duration
 */
gboolean clawt_condition_parse_duration(const gchar  *text,
                                        gint64       *out_seconds,
                                        GError      **error);

/**
 * clawt_condition_parse_date:
 * @text: `YYYY-MM-DD`
 * @out_year: (out): the year
 * @out_month: (out): the month, 1 to 12
 * @out_day: (out): the day
 * @error: (out) (optional): return location for a #GError
 *
 * A calendar date, the form `routines.expires` takes.  The routine is
 * valid through that local day and expired at the next local midnight.
 *
 * Returns: %TRUE when @text is a date
 */
gboolean clawt_condition_parse_date(const gchar  *text,
                                    gint         *out_year,
                                    gint         *out_month,
                                    gint         *out_day,
                                    GError      **error);

/**
 * clawt_condition_decide_fire:
 * @result: what the tree evaluated to
 * @fire: the routine's firing policy
 * @was_true: the previous check's tree was true
 * @now_us: the clock, in microseconds
 * @last_fire_us: when it last woke the agent, or 0
 * @cooldown_us: the cooldown, or 0 for none
 * @fires_today: wakes already counted on the local day of @now_us
 * @max_per_day: the daily cap, or 0 for none
 * @expired: the expires date has passed
 * @locked_once: the operator locked it and it has already fired once
 * @out_suppress: (out) (optional) (transfer none) (nullable): why it did
 *   not wake, a static string `expired`, `locked`, `cap`, `cooldown` or
 *   `edge`, or %NULL when nothing was suppressed
 *
 * ERROR and FALSE never wake, and they are not a suppression: the
 * condition did not hold.  A true result is suppressed in this order:
 * expired, locked-after-once, the daily cap, the cooldown, then the
 * on_change edge.
 *
 * Returns: %TRUE when the agent should be woken
 */
gboolean clawt_condition_decide_fire(ClawtConditionResult  result,
                                     ClawtRoutineFire      fire,
                                     gboolean              was_true,
                                     gint64                now_us,
                                     gint64                last_fire_us,
                                     gint64                cooldown_us,
                                     gint                  fires_today,
                                     gint                  max_per_day,
                                     gboolean              expired,
                                     gboolean              locked_once,
                                     const gchar         **out_suppress);

/**
 * clawt_condition_may_read_fleet:
 * @config: the fleet configuration
 * @agent_id: the routine's agent, the one doing the reading
 * @error: (out) (optional): return location for a #GError
 *
 * Whether @agent_id may read another agent's tasks, mailbox, state or
 * computer, or the operator's decisions.
 *
 * The chief of staff (the agent's own `chief_of_staff`, or
 * `orchestration.chief_of_staff`) and a team lead may.  Anybody else may
 * only when one of their policy rules is exactly `condition.fleet=allow`.
 * No matching rule is a refusal.  This does not use the policy default,
 * which is to allow: a fleet read is not something silence grants.
 *
 * wildebuild's leaves call this rather than growing a second check.
 *
 * Returns: %TRUE when the read is allowed
 */
gboolean clawt_condition_may_read_fleet(ClawtConfig  *config,
                                        const gchar  *agent_id,
                                        GError      **error);

/* ── Leaf registration ───────────────────────────────────────────── */

/**
 * ClawtConditionCommandFunc: (skip)
 * @agent_id: the routine's own agent; never another, never the host
 * @argv: (array zero-terminated=1): the command
 * @timeout_seconds: give up after this long
 * @already_wrapped: %TRUE when @argv already starts with its own
 *   `timeout --kill-after`.  The crispy leaf passes %TRUE.  A command,
 *   script_file or git leaf passes %FALSE, and a container or a
 *   distrobox then wraps it.  The argv is not sniffed: a command that
 *   is itself `timeout` is still wrapped.
 * @cancellable: (nullable): a #GCancellable
 * @out_exit: (out): the exit status, when it ran
 * @out_stdout: (out) (transfer full): the stdout, when it ran
 * @user_data: what was passed to the setter
 * @error: (out): why it did not run
 *
 * Runs a command on that agent's computer.
 *
 * Returns: %TRUE when the command ran, whatever it exited.  %FALSE when
 *   it did not run: no computer, a timeout, a crash.
 */
typedef gboolean (*ClawtConditionCommandFunc)(const gchar         *agent_id,
                                              const gchar *const  *argv,
                                              guint                timeout_seconds,
                                              gboolean             already_wrapped,
                                              GCancellable        *cancellable,
                                              gint                *out_exit,
                                              gchar              **out_stdout,
                                              gpointer             user_data,
                                              GError             **error);

/**
 * ClawtConditionQueryFunc: (skip)
 * @ctx: the evaluation
 * @kind: which fact: `url`, `file`, `agent`, `computer`, `task`,
 *   `decision`, `mailbox`, `event`, `routine` or `git`
 * @fields: the leaf's fields, plus anything the leaf added
 * @user_data: what was passed to the setter
 * @error: (out): why the fact could not be gathered
 *
 * Gathers one fact.  The leaf compares it.  A test injects the fact;
 * the daemon gathers the real one.
 *
 * Returns: (transfer full) (nullable): the fact, or %NULL with @error
 */
typedef JsonObject *(*ClawtConditionQueryFunc)(ClawtConditionContext *ctx,
                                               const gchar           *kind,
                                               JsonObject            *fields,
                                               gpointer               user_data,
                                               GError               **error);

/**
 * ClawtLeafOps: (skip)
 * @kind: the leaf's name, `command`, `url`, `crispy`, ...
 * @available: %FALSE for a stub that evaluates to ERROR
 * @validate: checks the leaf's fields; a failure names @path
 * @evaluate: writes `result` on @out_leaf and the observation on @out_prior
 *
 * One row of the leaf table.  Builtins are registered when the type is
 * first used.  clawt_condition_register_leaf() replaces the row of the
 * same kind, which is how a stub becomes a real leaf without a second
 * engine.
 */
typedef struct {
	const gchar *kind;
	gboolean     available;
	gboolean   (*validate)(JsonObject    *fields,
	                       const gchar   *path,
	                       GError       **error);
	void       (*evaluate)(ClawtConditionContext *ctx,
	                       JsonObject            *fields,
	                       const gchar           *path,
	                       JsonObject            *prior,
	                       JsonObject            *out_leaf,
	                       JsonObject            *out_prior);
} ClawtLeafOps;

/**
 * clawt_condition_register_leaf: (skip)
 * @ops: the row; @kind is copied, the function pointers are not
 *
 * Replaces any row of the same kind, including a builtin stub.
 */
void clawt_condition_register_leaf(const ClawtLeafOps *ops);

/**
 * clawt_condition_leaf_lookup: (skip)
 * @kind: a leaf name
 *
 * Returns: (transfer none) (nullable): the row, or %NULL
 */
const ClawtLeafOps *clawt_condition_leaf_lookup(const gchar *kind);

/**
 * clawt_condition_leaf_kinds: (skip)
 *
 * The registered leaf kinds, in registration order, separated by ", ".
 * Builtins are registered on the first call.
 *
 * Returns: (transfer full): the list
 */
gchar *clawt_condition_leaf_kinds(void);

/* ── The services an evaluation runs against ─────────────────────── */

#define CLAWT_TYPE_CONDITION_CONTEXT (clawt_condition_context_get_type())

GType clawt_condition_context_get_type(void) G_GNUC_CONST;

/**
 * clawt_condition_context_new:
 * @agent_id: the routine's agent, whose computer a command runs on
 *
 * Returns: (transfer full): a context with no services yet
 */
ClawtConditionContext *clawt_condition_context_new(const gchar *agent_id);

/**
 * clawt_condition_context_ref:
 * @self: a #ClawtConditionContext
 *
 * Returns: (transfer full): @self
 */
ClawtConditionContext *clawt_condition_context_ref(ClawtConditionContext *self);

/**
 * clawt_condition_context_unref:
 * @self: (transfer full) (nullable): a #ClawtConditionContext
 */
void clawt_condition_context_unref(ClawtConditionContext *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtConditionContext,
                              clawt_condition_context_unref)

/**
 * clawt_condition_context_set_command: (skip)
 * @self: a #ClawtConditionContext
 * @func: (scope forever): how a command leaf runs
 * @user_data: for @func
 */
void clawt_condition_context_set_command(ClawtConditionContext    *self,
                                         ClawtConditionCommandFunc func,
                                         gpointer                  user_data);

/**
 * clawt_condition_context_set_query: (skip)
 * @self: a #ClawtConditionContext
 * @func: (scope forever): how a leaf gathers a fact
 * @user_data: for @func
 */
void clawt_condition_context_set_query(ClawtConditionContext  *self,
                                       ClawtConditionQueryFunc func,
                                       gpointer                user_data);

/**
 * clawt_condition_context_set_allow_fleet:
 * @self: a #ClawtConditionContext
 * @allow: whether fleet-wide reads are allowed
 *
 * Overrides clawt_condition_may_read_fleet() for this evaluation.  A
 * test sets it so a leaf can be judged without a fleet.  Left unset,
 * the check reads the context's config.
 */
void clawt_condition_context_set_allow_fleet(ClawtConditionContext *self,
                                             gboolean               allow);

/**
 * clawt_condition_context_set_config:
 * @self: a #ClawtConditionContext
 * @config: (nullable): the fleet configuration
 *
 * Takes from @config what the check may need of it: whether this agent
 * may read the fleet, and whose each routine is.  Neither @config nor a
 * reference to it is kept, so it may be edited or freed while the check
 * runs on another thread.  Call it on the thread that owns @config.
 */
void clawt_condition_context_set_config(ClawtConditionContext *self,
                                        ClawtConfig           *config);

/**
 * clawt_condition_context_set_now:
 * @self: a #ClawtConditionContext
 * @now_us: the clock, in microseconds since the epoch
 *
 * What `for`, `mtime_within`, idle and busy measure against.  The
 * runner sets it from its injected clock.
 */
void clawt_condition_context_set_now(ClawtConditionContext *self,
                                     gint64                 now_us);

/**
 * clawt_condition_context_set_cancellable:
 * @self: a #ClawtConditionContext
 * @cancellable: (nullable): cancelled when the check should stop
 */
void clawt_condition_context_set_cancellable(ClawtConditionContext *self,
                                             GCancellable          *cancellable);

/**
 * clawt_condition_context_get_agent:
 * @self: a #ClawtConditionContext
 *
 * Returns: (transfer none): the agent a command runs as
 */
const gchar *clawt_condition_context_get_agent(ClawtConditionContext *self);

/**
 * clawt_condition_context_get_now:
 * @self: a #ClawtConditionContext
 *
 * Returns: the clock, in microseconds
 */
gint64 clawt_condition_context_get_now(ClawtConditionContext *self);

/**
 * clawt_condition_evaluate:
 * @self: a #ClawtCondition
 * @ctx: the services and the clock
 * @prior: (nullable): the previous leaf observations, keyed by path
 * @error: (out) (optional): set only when the tree could not be walked
 *
 * Evaluates the tree.  A leaf's ERROR is in the returned object, not
 * in @error.  That argument means the call itself could not be made.
 *
 * The object is `result` (`true`, `false` or `error`), `error` when the
 * tree is an error, `leaves` (one object per leaf: `path`, `kind`,
 * `result`, `value`, `consecutive`) and `prior` (the observations the
 * next check must be given).
 *
 * Blocking leaves run here.  A caller on a main loop uses
 * clawt_condition_evaluate_async().
 *
 * Returns: (transfer full) (nullable): the result object
 */
JsonNode *clawt_condition_evaluate(ClawtCondition        *self,
                                   ClawtConditionContext *ctx,
                                   JsonObject            *prior,
                                   GError               **error);

/**
 * clawt_condition_evaluate_async:
 * @self: a #ClawtCondition
 * @ctx: the services and the clock
 * @prior: (nullable): the previous leaf observations
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called on the thread-default context
 * @user_data: for @callback
 *
 * clawt_condition_evaluate() on a worker thread.
 */
void clawt_condition_evaluate_async(ClawtCondition        *self,
                                    ClawtConditionContext *ctx,
                                    JsonObject            *prior,
                                    GCancellable          *cancellable,
                                    GAsyncReadyCallback    callback,
                                    gpointer               user_data);

/**
 * clawt_condition_evaluate_finish:
 * @self: a #ClawtCondition
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the same object the synchronous
 *   call returns
 */
JsonNode *clawt_condition_evaluate_finish(ClawtCondition  *self,
                                          GAsyncResult    *result,
                                          GError         **error);

/**
 * clawt_condition_from_routine:
 * @routine: a routine
 * @error: (out) (optional): return location for a #GError
 *
 * The routine's `when` tree.  Absent is %NULL and no error.  Present and
 * unreadable is %NULL and @error.
 *
 * Returns: (transfer full) (nullable): the tree
 */
ClawtCondition *clawt_condition_from_routine(ClawtRoutine  *routine,
                                             GError       **error);

G_END_DECLS
