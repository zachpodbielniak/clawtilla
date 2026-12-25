/*
 * clawt-condition-private.h - The condition tree, inside the library
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Not scanned and not installed.  YamlNode stays out of the public
 * header because yaml-glib is not a GIR dependency.
 */

#pragma once

#include "wait/clawt-condition.h"

G_BEGIN_DECLS

typedef enum {
	CLAWT_CONDITION_OP_ALL = 0,
	CLAWT_CONDITION_OP_ANY,
	CLAWT_CONDITION_OP_NOT,
	CLAWT_CONDITION_OP_LEAF
} ClawtConditionOp;

struct _ClawtCondition {
	gint            ref_count;
	ClawtConditionOp op;
	gchar          *kind;
	gint            for_n;
	gboolean        for_set;
	JsonObject     *fields;
	GPtrArray      *children;   /* ClawtCondition*, all/any/not */
};

struct _ClawtConditionContext {
	gint                       ref_count;
	gchar                     *agent_id;
	/*
	 * What the evaluation needs of the config, taken when the config was
	 * given and on that thread.  The config itself is not kept: it is the
	 * main loop's, which edits it in place and replaces it on a reload,
	 * while a tree is evaluated on a worker (#999).
	 */
	GError                    *fleet_refusal;  /* why no fleet read */
	GHashTable                *routine_agents; /* id -> agent, nullable */
	gint64                     now_us;
	gboolean                   fleet_set;
	gboolean                   allow_fleet;
	GCancellable              *cancellable;
	ClawtConditionCommandFunc  command;
	gpointer                   command_data;
	ClawtConditionQueryFunc    query;
	gpointer                   query_data;
};

void clawt_condition_ensure_leaves(void);

gboolean clawt_condition_leaf_ops(const gchar *kind, ClawtLeafOps *out);

gboolean clawt_condition_context_may_fleet(ClawtConditionContext  *self,
                                           GError                **error);

/*
 * Whether @routine_id is a saved routine of an agent other than the one
 * this check runs as, which makes reading it a fleet read.  FALSE for a
 * routine that is not saved, and for a context given no config.
 */
gboolean clawt_condition_context_is_others_routine(ClawtConditionContext *self,
                                                   const gchar *routine_id);

const gchar *clawt_condition_result_nick(ClawtConditionResult result);

gboolean clawt_condition_result_from_nick(const gchar           *nick,
                                          ClawtConditionResult  *out);

/*
 * The leaves in clawt-condition-leaves.c: crispy, venture, usage,
 * integration and connector.  Called by clawt_condition_register_builtins()
 * after the stubs, so these rows replace them.
 */
void clawt_condition_register_service_leaves(void);

/*
 * For a leaf under an odd number of nots.  Refuses a leaf of @kind at
 * @path that can never read false, as judge_output() judges it, since
 * that not could never read true; TRUE for every other leaf.
 */
gboolean clawt_condition_leaf_valid_negated(const gchar  *kind,
                                            JsonObject   *fields,
                                            const gchar  *path,
                                            GError      **error);

/* Whether a leaf of @kind starts a process on the agent's computer. */
gboolean clawt_condition_kind_starts_process(const gchar *kind);

/*
 * How many command, script_file, git and crispy leaves @self holds:
 * the leaves that start a process on the agent's computer at every
 * check.  tools.condition_exec_limit caps them per agent, at
 * routine.add and routine.update (daemon-routine.c).
 */
guint clawt_condition_count_exec_leaves(ClawtCondition *self);

/*
 * The same four kinds.  A condition wait and an unsaved routine.test
 * count these against the same tools.condition_exec_limit, summed with
 * the agent's saved routines.
 */
guint clawt_condition_count_process_leaves(ClawtCondition *self);

/*
 * The supervisor under timeout --kill-after for a command, script_file,
 * git or crispy leaf.  It enters a new pid namespace when this process
 * can make one, and the kernel kills that namespace when its pid 1
 * exits.  Otherwise it is a child subreaper and SIGKILLs every
 * descendant, bounded.  Without python3 the script exits 127 and names
 * it.  One script: the pod wrap and crispy both run it, so the two
 * cannot drift.
 */
const gchar *clawt_condition_reap_script(void);

/*
 * The argv a crispy leaf runs.  NULL-terminated; free with
 * g_ptr_array_unref().  @timeout is the leaf's timeout, already
 * clamped to CRISPY_TIMEOUT_MAX by the caller.  The argv carries
 * clawt_condition_reap_script() under its own timeout --kill-after,
 * then crispy.
 */
GPtrArray *clawt_condition_crispy_argv(JsonObject *fields, guint timeout);

/*
 * The readers clawt-condition-eval.c judges its own leaves with, for a
 * leaf defined in another file.  Each behaves exactly as the static one
 * of the same purpose there: a failure is CLAWT_ERROR_CONFIG_INVALID and
 * starts with "@path.@field: ".
 */
void clawt_condition_leaf_fail(GError      **error,
                               const gchar  *path,
                               const gchar  *field,
                               const gchar  *what);

gboolean clawt_condition_leaf_known(JsonObject         *fields,
                                    const gchar        *path,
                                    const gchar *const *allowed,
                                    GError            **error);

const gchar *clawt_condition_leaf_need_string(JsonObject   *fields,
                                              const gchar  *key,
                                              const gchar  *path,
                                              GError      **error);

const gchar *clawt_condition_leaf_opt_string(JsonObject   *fields,
                                             const gchar  *key,
                                             const gchar  *path,
                                             GError      **error);

gboolean clawt_condition_leaf_opt_int(JsonObject   *fields,
                                      const gchar  *key,
                                      const gchar  *path,
                                      gboolean     *out_set,
                                      gint64       *out_value,
                                      GError      **error);

gboolean clawt_condition_leaf_opt_bool(JsonObject   *fields,
                                       const gchar  *key,
                                       const gchar  *path,
                                       gboolean     *out_set,
                                       gboolean     *out_value,
                                       GError      **error);

gboolean clawt_condition_leaf_check_timeout(JsonObject   *fields,
                                            const gchar  *path,
                                            GError      **error);

guint clawt_condition_leaf_timeout(JsonObject *fields);

gboolean clawt_condition_leaf_op_is_known(const gchar *op);

gboolean clawt_condition_leaf_compare(JsonNode    *actual,
                                      const gchar *op,
                                      JsonNode    *expect);

gchar *clawt_condition_leaf_cap_text(const gchar *text,
                                     gsize        cap);

void clawt_condition_leaf_set(JsonObject           *out,
                              ClawtConditionResult  result,
                              const gchar          *why,
                              JsonObject           *value);

JsonObject *clawt_condition_leaf_ask(ClawtConditionContext  *ctx,
                                     const gchar            *kind,
                                     JsonObject             *fields,
                                     GError                **error);

gboolean clawt_condition_leaf_run(ClawtConditionContext  *ctx,
                                  const gchar *const     *argv,
                                  guint                   timeout,
                                  gboolean                already_wrapped,
                                  gint                   *out_exit,
                                  gchar                 **out_stdout,
                                  GError                **error);

gboolean clawt_condition_leaf_same_agent(JsonObject            *fields,
                                         ClawtConditionContext *ctx);

G_END_DECLS
