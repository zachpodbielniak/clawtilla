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
	ClawtConfig               *config;       /* unowned */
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

const gchar *clawt_condition_result_nick(ClawtConditionResult result);

gboolean clawt_condition_result_from_nick(const gchar           *nick,
                                          ClawtConditionResult  *out);

G_END_DECLS
