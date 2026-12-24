/*
 * clawt-usage-trace.c - From a tag to a task, a turn and the lines it wrote
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <sqlite3.h>
#include <string.h>

#include "usage/clawt-usage-ledger.h"
#include "usage/clawt-agent-db.h"

static gboolean
one_of(const gchar *name, const gchar *const *set)
{
	guint i;

	for (i = 0; set[i] != NULL; i++)
		if (g_strcmp0(name, set[i]) == 0)
			return TRUE;

	return FALSE;
}

static gchar *
strip_parens(const gchar *text)
{
	GString *out = g_string_new(NULL);
	gint depth = 0;

	for (; text != NULL && *text != '\0'; text++) {
		if (*text == '(') {
			depth++;
			continue;
		}
		if (*text == ')' && depth > 0) {
			depth--;
			continue;
		}
		if (depth == 0)
			g_string_append_c(out, *text);
	}

	return g_string_free(out, FALSE);
}

static gboolean
title_is_worker_preamble(const gchar *title)
{
	return title != NULL && g_str_has_prefix(title, "Read ") &&
	       strstr(title, "worker.md") != NULL;
}

static gchar *
work_text(const gchar *title, const gchar *prompt)
{
	const gchar *goal;
	const gchar *end;
	const gchar *done;
	g_autofree gchar *joined = NULL;

	if (title_is_worker_preamble(title))
		title = NULL;

	goal = prompt != NULL ? strstr(prompt, "Goal:") : NULL;
	if (goal != NULL) {
		g_autofree gchar *body = NULL;

		end = strstr(goal, "\nSteps:");
		done = strstr(goal, "\nDone when");
		if (done != NULL && (end == NULL || done < end))
			end = done;
		body = end != NULL ? g_strndup(goal, (gsize)(end - goal))
				   : g_strdup(goal);
		if (title != NULL && title[0] != '\0' && body[0] != '\0')
			joined = g_strdup_printf("%s\n%s", title, body);
		else if (title != NULL && title[0] != '\0')
			joined = g_strdup(title);
		else
			joined = g_strdup(body);
	} else if (title != NULL && title[0] != '\0' &&
		   prompt != NULL && prompt[0] != '\0') {
		joined = g_strdup_printf("%s\n%s", title, prompt);
	} else if (title != NULL && title[0] != '\0') {
		joined = g_strdup(title);
	} else {
		joined = g_strdup(prompt != NULL ? prompt : "");
	}

	return strip_parens(joined);
}

static void
prefix_at(const gchar *text, gchar *buf, gsize buflen)
{
	const gchar *start = text;
	const gchar *colon;
	const gchar *p;
	gsize n;

	buf[0] = '\0';
	if (start == NULL)
		return;

	while (*start == ' ' || *start == '\t' || *start == '\n')
		start++;

	colon = strchr(start, ':');
	if (colon == NULL || colon == start)
		return;

	for (p = start; p < colon; p++)
		if (!g_ascii_isalnum(*p) && *p != '-')
			return;

	n = (gsize)(colon - start);
	if (n >= buflen)
		return;

	memcpy(buf, start, n);
	buf[n] = '\0';
	for (n = 0; buf[n] != '\0'; n++)
		buf[n] = g_ascii_tolower(buf[n]);
}

static void
prefix_of(const gchar *text, gchar *buf, gsize buflen)
{
	const gchar *pull;
	const gchar *quote;

	prefix_at(text, buf, buflen);
	if (buf[0] != '\0')
		return;

	pull = text != NULL ? strstr(text, "pull request") : NULL;
	quote = pull != NULL ? strchr(pull, '"') : NULL;
	if (quote != NULL)
		prefix_at(quote + 1, buf, buflen);
}

static gboolean
has_row_n(const gchar *head)
{
	const gchar *p = head != NULL ? strstr(head, "row ") : NULL;

	return p != NULL && g_ascii_isdigit(p[4]);
}

static gboolean
dm_with_user(const gchar *room)
{
	g_auto(GStrv) parts = NULL;
	guint i;

	if (room == NULL || !g_str_has_prefix(room, "dm:"))
		return FALSE;

	parts = g_strsplit(room, ":", -1);
	for (i = 1; parts[i] != NULL; i++)
		if (g_strcmp0(parts[i], "user") == 0)
			return TRUE;

	return FALSE;
}

static void
split_origin(const gchar *label, gchar **kind, gchar **id)
{
	const gchar *colon = label != NULL ? strchr(label, ':') : NULL;

	if (label == NULL || label[0] == '\0') {
		*kind = g_strdup("");
		*id = NULL;
		return;
	}

	if (colon == NULL) {
		*kind = g_strdup(label);
		*id = NULL;
		return;
	}

	*kind = g_strndup(label, (gsize)(colon - label));
	*id = g_strdup(colon + 1);
}

static void
add_name(GPtrArray *names, const gchar *name)
{
	guint i;

	for (i = 0; i < names->len; i++)
		if (g_strcmp0(g_ptr_array_index(names, i), name) == 0)
			return;

	g_ptr_array_add(names, g_strdup(name));
}

static gboolean
has_name(GPtrArray *names, const gchar *name)
{
	guint i;

	for (i = 0; i < names->len; i++)
		if (g_strcmp0(g_ptr_array_index(names, i), name) == 0)
			return TRUE;

	return FALSE;
}

static void
tag_text(GPtrArray *names, const gchar *text, const gchar *assignee,
	 const gchar *agent)
{
	g_autofree gchar *lower = g_ascii_strdown(text != NULL ? text : "", -1);
	g_autofree gchar *head = g_strndup(lower, 500);
	g_autofree gchar *h240 = g_strndup(lower, 240);
	gchar prefix[64];
	static const gchar *const reviewers[] = {
		"pr-steward", "ls-review-2", NULL
	};
	static const gchar *const checkers[] = {
		"pstack-ship", "slop-gate", NULL
	};
	static const gchar *const readers[] = {
		"neurite-rd", "neurite-lit", NULL
	};

	prefix_of(lower, prefix, sizeof prefix);

	/*
	 * Fallback when a turn stored no tags, its task stored none, and
	 * no cost.tag_rules entry matched.  The phrases and the agent
	 * names are this fleet's own kinds of work (docs/spend-trace.org).
	 * They are not a general classifier.  An operator's cost.tag_rules
	 * still wins, and a stored tag is never replaced.
	 */
	if (g_strcmp0(prefix, "feat") == 0 ||
	    g_strcmp0(prefix, "feature") == 0 ||
	    g_strcmp0(prefix, "perf") == 0 ||
	    g_strcmp0(prefix, "refactor") == 0)
		add_name(names, "feature");
	if (strstr(lower, "transplant") != NULL ||
	    strstr(lower, "/ct/") != NULL ||
	    strstr(lower, "core-transplant") != NULL ||
	    strstr(lower, "ct/t") != NULL)
		add_name(names, "feature");
	if (has_row_n(h240) &&
	    (strstr(lower, "lightsite") != NULL ||
	     strstr(lower, "daemon") != NULL ||
	     strstr(lower, "transplant") != NULL))
		add_name(names, "feature");

	if (g_strcmp0(prefix, "fix") == 0 ||
	    g_strcmp0(prefix, "bug") == 0 ||
	    g_strcmp0(prefix, "hotfix") == 0)
		add_name(names, "fix");
	if (strstr(head, "ship blocker") != NULL ||
	    strstr(head, "regression") != NULL ||
	    strstr(head, "bugfix") != NULL ||
	    strstr(head, "fix/") != NULL)
		add_name(names, "fix");
	if ((assignee != NULL && g_str_has_suffix(assignee, "-fix")) ||
	    (agent != NULL && g_str_has_suffix(agent, "-fix")))
		add_name(names, "fix");

	if (g_strcmp0(prefix, "test") == 0 || g_strcmp0(prefix, "tests") == 0)
		add_name(names, "verification");
	if (strstr(h240, "coverage") != NULL ||
	    strstr(h240, "verify") != NULL ||
	    strstr(h240, "make check") != NULL ||
	    strstr(h240, "mutation test") != NULL ||
	    strstr(head, "tattletale") != NULL)
		add_name(names, "verification");
	if (one_of(agent, checkers) || one_of(assignee, checkers))
		add_name(names, "verification");

	if (strstr(lower, "pull request") != NULL ||
	    strstr(lower, "review it") != NULL)
		add_name(names, "review");
	if (one_of(agent, reviewers) || one_of(assignee, reviewers))
		add_name(names, "review");

	if (g_strcmp0(prefix, "build") == 0 ||
	    g_strcmp0(prefix, "ci") == 0 ||
	    g_strcmp0(prefix, "chore") == 0 ||
	    g_strcmp0(prefix, "ops") == 0)
		add_name(names, "ops");
	if (g_str_has_prefix(head, "restart") ||
	    g_str_has_prefix(head, "deploy") ||
	    strstr(head, "restart lightsite") != NULL ||
	    strstr(head, "restart the fleet") != NULL ||
	    strstr(head, "restart clawtilla") != NULL ||
	    strstr(head, "incident") != NULL ||
	    strstr(head, "outage") != NULL)
		add_name(names, "ops");

	if (strstr(h240, "research") != NULL ||
	    strstr(h240, "literature") != NULL ||
	    strstr(h240, "investigat") != NULL)
		add_name(names, "research");
	if (one_of(agent, readers) || one_of(assignee, readers))
		add_name(names, "research");

	if (strstr(h240, "check-in") != NULL ||
	    strstr(h240, "good morning") != NULL)
		add_name(names, "chat");

	if (strstr(lower, "morning brief") != NULL ||
	    (strstr(lower, "every ") != NULL &&
	     (strstr(lower, "minute") != NULL || strstr(lower, "hour") != NULL)))
		add_name(names, "routine");
}

static void
tag_origin(GPtrArray *names, const gchar *origin_label, const gchar *room,
	   const gchar *agent, const gchar *task_origin)
{
	g_autofree gchar *kind = NULL;
	g_autofree gchar *id = NULL;
	static const gchar *const reviewers[] = {
		"pr-steward", "ls-review-2", NULL
	};
	static const gchar *const checkers[] = {
		"pstack-ship", "slop-gate", NULL
	};
	static const gchar *const readers[] = {
		"neurite-rd", "neurite-lit", NULL
	};

	split_origin(origin_label, &kind, &id);

	if (g_strcmp0(task_origin, "routine") == 0 ||
	    g_strcmp0(kind, "routine") == 0)
		add_name(names, "routine");

	if (g_strcmp0(kind, "trigger") == 0 && id != NULL &&
	    (g_str_has_suffix(id, "pr-opened") ||
	     g_str_has_suffix(id, "pr-sync")))
		add_name(names, "review");

	if (g_strcmp0(kind, "operator") == 0 ||
	    g_strcmp0(kind, "channel") == 0)
		add_name(names, "chat");

	if ((g_strcmp0(kind, "other") == 0 ||
	     g_strcmp0(kind, "agent") == 0 ||
	     g_strcmp0(kind, "untagged") == 0) &&
	    dm_with_user(room))
		add_name(names, "chat");

	if (one_of(agent, reviewers))
		add_name(names, "review");
	if (one_of(agent, checkers))
		add_name(names, "verification");
	if (one_of(agent, readers))
		add_name(names, "research");
}

static gboolean
kind_of_work(GPtrArray *names)
{
	static const gchar *const kinds[] = {
		"feature", "fix", "verification", "ops", "research", NULL
	};
	guint i;

	for (i = 0; kinds[i] != NULL; i++)
		if (has_name(names, kinds[i]))
			return TRUE;

	return FALSE;
}

static gchar **
finish_names(GPtrArray *names)
{
	gchar **tags;

	if (names->len == 0)
		return NULL;

	g_ptr_array_add(names, NULL);
	tags = clawt_usage_tag_set_new((const gchar *const *)names->pdata);
	return tags;
}

gchar **
clawt_usage_work_tags(const ClawtUsageWork *work)
{
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *text = NULL;

	g_return_val_if_fail(work != NULL, NULL);

	if (work->has_task) {
		text = work_text(work->title, work->prompt);
		tag_text(names, text, work->assignee, work->agent_id);
		if (g_strcmp0(work->task_origin, "routine") == 0)
			add_name(names, "routine");

		{
		g_autofree gchar *parent_lower = work->parent_title != NULL
			? g_ascii_strdown(work->parent_title, -1) : NULL;
		gboolean parent_dev =
			(parent_lower != NULL &&
			 strstr(parent_lower, "transplant") != NULL) ||
			(work->parent_assignee != NULL &&
			 g_str_has_prefix(work->parent_assignee, "ls-dev"));

		if (!kind_of_work(names) && parent_dev) {
			ClawtUsageWork parent = *work;
			g_auto(GStrv) inherited = NULL;
			guint i;

			parent.title = work->parent_title;
			parent.prompt = work->parent_prompt;
			parent.assignee = work->parent_assignee;
			parent.task_origin = work->parent_task_origin;
			parent.has_task = TRUE;
			parent.parent_title = NULL;
			parent.parent_prompt = NULL;
			parent.parent_assignee = NULL;
			parent.parent_task_origin = NULL;
			inherited = clawt_usage_work_tags(&parent);
			for (i = 0; inherited != NULL && inherited[i] != NULL; i++)
				if (g_strcmp0(inherited[i], "feature") == 0 ||
				    g_strcmp0(inherited[i], "fix") == 0 ||
				    g_strcmp0(inherited[i], "verification") == 0 ||
				    g_strcmp0(inherited[i], "ops") == 0 ||
				    g_strcmp0(inherited[i], "research") == 0)
					add_name(names, inherited[i]);
		}
		}
	} else {
		tag_origin(names, work->origin_label, work->room, work->agent_id,
			   work->task_origin);
	}

	return finish_names(names);
}

static gboolean
origin_column(sqlite3 *db, const gchar *path, const gchar *name, gboolean *has,
	      GError **error)
{
	sqlite3_stmt *stmt = NULL;
	gint rc;

	if (sqlite3_prepare_v2(db,
			       "SELECT 1 FROM pragma_table_info('turn_origin') "
			       "WHERE name = ?",
			       -1, &stmt, NULL) != SQLITE_OK) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", path, sqlite3_errmsg(db));
		return FALSE;
	}

	sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
	rc = sqlite3_step(stmt);
	if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", path, sqlite3_errmsg(db));
		sqlite3_finalize(stmt);
		return FALSE;
	}

	*has = rc == SQLITE_ROW;
	sqlite3_finalize(stmt);
	return TRUE;
}

static gboolean
open_ro(const gchar *path, sqlite3 **db, GError **error)
{
	if (path == NULL || !g_file_test(path, G_FILE_TEST_EXISTS)) {
		*db = NULL;
		return TRUE;
	}

	if (sqlite3_open_v2(path, db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", path,
			    *db != NULL ? sqlite3_errmsg(*db) : "cannot open");
		if (*db != NULL)
			sqlite3_close(*db);
		*db = NULL;
		return FALSE;
	}

	sqlite3_busy_timeout(*db, 2000);
	return TRUE;
}

/* The agent's own database, as clawt-agent-db.h opens one. */
static gboolean
open_agent_ro(const gchar *path, sqlite3 **db, GError **error)
{
	g_autoptr(GError) local = NULL;

	*db = path != NULL ? clawt_agent_db_open(path, FALSE, &local) : NULL;

	if (local != NULL) {
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	return TRUE;
}

gchar *
clawt_usage_provenance_task(const gchar  *provenance_path,
			    const gchar  *turn_id,
			    gboolean     *ambiguous,
			    GError      **error)
{
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;
	g_autofree gchar *task = NULL;
	gboolean several = FALSE;
	gint rc;

	if (ambiguous != NULL)
		*ambiguous = FALSE;

	g_return_val_if_fail(turn_id != NULL, NULL);

	if (!open_ro(provenance_path, &db, error))
		return NULL;
	if (db == NULL)
		return NULL;

	if (sqlite3_prepare_v2(db,
			       "SELECT DISTINCT task FROM steps "
			       "WHERE turn = ? AND task IS NOT NULL AND task != ''",
			       -1, &stmt, NULL) != SQLITE_OK) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", provenance_path, sqlite3_errmsg(db));
		sqlite3_close(db);
		return NULL;
	}

	sqlite3_bind_text(stmt, 1, turn_id, -1, SQLITE_TRANSIENT);
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		if (task != NULL)
			several = TRUE;
		else
			task = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));
	}

	if (rc != SQLITE_DONE) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", provenance_path, sqlite3_errmsg(db));
		sqlite3_finalize(stmt);
		sqlite3_close(db);
		return NULL;
	}

	sqlite3_finalize(stmt);
	sqlite3_close(db);

	if (several) {
		if (ambiguous != NULL)
			*ambiguous = TRUE;
		return NULL;
	}

	return g_steal_pointer(&task);
}

gchar **
clawt_usage_provenance_paths(const gchar  *provenance_path,
			     const gchar  *task_id,
			     GError      **error)
{
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;
	g_autoptr(GPtrArray) paths = g_ptr_array_new_with_free_func(g_free);
	gint rc;

	g_return_val_if_fail(task_id != NULL, NULL);

	if (!open_ro(provenance_path, &db, error))
		return NULL;
	if (db == NULL) {
		g_ptr_array_add(paths, NULL);
		return (gchar **)g_ptr_array_free(g_steal_pointer(&paths), FALSE);
	}

	if (sqlite3_prepare_v2(db,
			       "SELECT path FROM steps "
			       "WHERE task = ? AND path IS NOT NULL AND path != '' "
			       "ORDER BY id",
			       -1, &stmt, NULL) != SQLITE_OK) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", provenance_path, sqlite3_errmsg(db));
		sqlite3_close(db);
		return NULL;
	}

	sqlite3_bind_text(stmt, 1, task_id, -1, SQLITE_TRANSIENT);
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		const gchar *path = (const gchar *)sqlite3_column_text(stmt, 0);
		guint i;
		gboolean seen = FALSE;

		for (i = 0; i < paths->len; i++)
			if (g_strcmp0(g_ptr_array_index(paths, i), path) == 0)
				seen = TRUE;
		if (!seen)
			g_ptr_array_add(paths, g_strdup(path));
	}

	if (rc != SQLITE_DONE) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", provenance_path, sqlite3_errmsg(db));
		sqlite3_finalize(stmt);
		sqlite3_close(db);
		return NULL;
	}

	sqlite3_finalize(stmt);
	sqlite3_close(db);
	g_ptr_array_add(paths, NULL);
	return (gchar **)g_ptr_array_free(g_steal_pointer(&paths), FALSE);
}

static gboolean
priced(gint64 cost, gint64 in_tokens, gint64 out_tokens)
{
	return clawt_usage_turn_is_priced(cost, in_tokens, out_tokens);
}

gboolean
clawt_usage_turn_cost(const gchar  *ledger_path,
		      const gchar  *db_path,
		      const gchar  *turn_id,
		      gint64       *cost_micros,
		      gboolean     *found,
		      gboolean     *unpriced,
		      GError      **error)
{
	sqlite3 *ledger = NULL;
	sqlite3 *usage = NULL;
	sqlite3_stmt *stmt = NULL;
	gboolean have_turn = FALSE;
	gboolean saw_unpriced = FALSE;
	gint rc;

	g_return_val_if_fail(turn_id != NULL, FALSE);
	g_return_val_if_fail(cost_micros != NULL, FALSE);
	g_return_val_if_fail(found != NULL, FALSE);

	*cost_micros = 0;
	*found = FALSE;
	if (unpriced != NULL)
		*unpriced = FALSE;

	if (!open_ro(ledger_path, &ledger, error))
		return FALSE;
	if (ledger == NULL)
		return TRUE;

	if (!origin_column(ledger, ledger_path, "turn_id", &have_turn, error)) {
		sqlite3_close(ledger);
		return FALSE;
	}

	if (!have_turn) {
		sqlite3_close(ledger);
		return TRUE;
	}

	if (sqlite3_prepare_v2(ledger,
			       "SELECT usage_id FROM turn_origin WHERE turn_id = ?",
			       -1, &stmt, NULL) != SQLITE_OK) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", ledger_path, sqlite3_errmsg(ledger));
		sqlite3_close(ledger);
		return FALSE;
	}
	sqlite3_bind_text(stmt, 1, turn_id, -1, SQLITE_TRANSIENT);

	if (!open_agent_ro(db_path, &usage, error)) {
		sqlite3_finalize(stmt);
		sqlite3_close(ledger);
		return FALSE;
	}

	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		sqlite3_stmt *row = NULL;
		gint64 id = sqlite3_column_int64(stmt, 0);

		if (usage == NULL)
			continue;

		if (sqlite3_prepare_v2(usage,
				       "SELECT cost_usd_micros, input_tokens, "
				       "output_tokens FROM token_usage WHERE id = ?",
				       -1, &row, NULL) != SQLITE_OK) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
				    "reading %s: %s", db_path, sqlite3_errmsg(usage));
			sqlite3_finalize(stmt);
			sqlite3_close(ledger);
			sqlite3_close(usage);
			return FALSE;
		}
		sqlite3_bind_int64(row, 1, id);
		{
			gint step = sqlite3_step(row);

			if (step == SQLITE_ROW) {
				gint64 cost = sqlite3_column_int64(row, 0);
				gint64 in_tokens = sqlite3_column_int64(row, 1);
				gint64 out_tokens = sqlite3_column_int64(row, 2);

				if (priced(cost, in_tokens, out_tokens)) {
					*cost_micros += cost;
					*found = TRUE;
				} else {
					saw_unpriced = TRUE;
				}
			} else if (step != SQLITE_DONE) {
				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
					    "reading %s: %s", db_path,
					    sqlite3_errmsg(usage));
				sqlite3_finalize(row);
				sqlite3_finalize(stmt);
				sqlite3_close(ledger);
				sqlite3_close(usage);
				return FALSE;
			}
		}
		sqlite3_finalize(row);
	}

	if (rc != SQLITE_DONE) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", ledger_path, sqlite3_errmsg(ledger));
		sqlite3_finalize(stmt);
		sqlite3_close(ledger);
		if (usage != NULL)
			sqlite3_close(usage);
		return FALSE;
	}

	sqlite3_finalize(stmt);
	sqlite3_close(ledger);
	if (usage != NULL)
		sqlite3_close(usage);
	if (unpriced != NULL)
		*unpriced = !*found && saw_unpriced;
	return TRUE;
}

gchar *
clawt_usage_why_cost_line(gint64 cost_micros, gboolean found, gboolean unpriced)
{
	if (found) {
		g_autofree gchar *money = clawt_usage_format_cost(cost_micros);

		return g_strdup_printf("This turn cost %s.", money);
	}

	if (unpriced)
		return g_strdup("This turn has no price.");

	return NULL;
}

static gboolean
provenance_turns(const gchar *provenance_path, GHashTable **out, GError **error)
{
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;
	g_autoptr(GHashTable) turns = g_hash_table_new_full(g_str_hash, g_str_equal,
							    g_free, g_free);
	g_autoptr(GHashTable) several = g_hash_table_new_full(g_str_hash,
							      g_str_equal,
							      g_free, NULL);
	gint rc;

	*out = NULL;

	if (!open_ro(provenance_path, &db, error))
		return FALSE;
	if (db == NULL) {
		*out = g_steal_pointer(&turns);
		return TRUE;
	}

	if (sqlite3_prepare_v2(db,
			       "SELECT turn, task FROM steps "
			       "WHERE turn IS NOT NULL AND turn != '' "
			       "AND task IS NOT NULL AND task != ''",
			       -1, &stmt, NULL) != SQLITE_OK) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", provenance_path, sqlite3_errmsg(db));
		sqlite3_close(db);
		return FALSE;
	}

	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		const gchar *turn = (const gchar *)sqlite3_column_text(stmt, 0);
		const gchar *task = (const gchar *)sqlite3_column_text(stmt, 1);
		const gchar *have;

		if (turn == NULL || task == NULL)
			continue;
		if (g_hash_table_contains(several, turn))
			continue;

		have = g_hash_table_lookup(turns, turn);
		if (have == NULL)
			g_hash_table_insert(turns, g_strdup(turn), g_strdup(task));
		else if (g_strcmp0(have, task) != 0) {
			g_hash_table_remove(turns, turn);
			g_hash_table_insert(several, g_strdup(turn),
					    GINT_TO_POINTER(1));
		}
	}

	if (rc != SQLITE_DONE) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", provenance_path, sqlite3_errmsg(db));
		sqlite3_finalize(stmt);
		sqlite3_close(db);
		return FALSE;
	}

	sqlite3_finalize(stmt);
	sqlite3_close(db);
	*out = g_steal_pointer(&turns);
	return TRUE;
}

static gboolean
row_belongs_to_task(const gchar *stored, const gchar *turn, GHashTable *prov,
		    const gchar *task_id)
{
	const gchar *named;

	if (stored != NULL && stored[0] != '\0')
		return g_strcmp0(stored, task_id) == 0;

	if (turn == NULL || prov == NULL)
		return FALSE;

	named = g_hash_table_lookup(prov, turn);
	return named != NULL && g_strcmp0(named, task_id) == 0;
}

gboolean
clawt_usage_task_totals(const gchar  *ledger_path,
			const gchar  *db_path,
			const gchar  *provenance_path,
			const gchar  *task_id,
			gint64       *cost_micros,
			gint64       *turns,
			GError      **error)
{
	sqlite3 *ledger = NULL;
	sqlite3 *usage = NULL;
	sqlite3_stmt *stmt = NULL;
	g_autoptr(GHashTable) prov = NULL;
	gboolean have_task = FALSE;
	gboolean have_turn = FALSE;
	const gchar *sql;
	gint rc;

	g_return_val_if_fail(task_id != NULL, FALSE);
	g_return_val_if_fail(cost_micros != NULL, FALSE);
	g_return_val_if_fail(turns != NULL, FALSE);

	*cost_micros = 0;
	*turns = 0;

	if (provenance_path != NULL &&
	    !provenance_turns(provenance_path, &prov, error))
		return FALSE;

	if (!open_ro(ledger_path, &ledger, error))
		return FALSE;
	if (ledger == NULL)
		return TRUE;

	if (!origin_column(ledger, ledger_path, "task_id", &have_task, error) ||
	    !origin_column(ledger, ledger_path, "turn_id", &have_turn, error)) {
		sqlite3_close(ledger);
		return FALSE;
	}

	if (!have_task) {
		sqlite3_close(ledger);
		return TRUE;
	}

	sql = have_turn ? "SELECT usage_id, task_id, turn_id FROM turn_origin"
			: "SELECT usage_id, task_id, NULL FROM turn_origin";
	if (sqlite3_prepare_v2(ledger, sql, -1, &stmt, NULL) != SQLITE_OK) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", ledger_path, sqlite3_errmsg(ledger));
		sqlite3_close(ledger);
		return FALSE;
	}

	if (!open_agent_ro(db_path, &usage, error)) {
		sqlite3_finalize(stmt);
		sqlite3_close(ledger);
		return FALSE;
	}

	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		sqlite3_stmt *row = NULL;
		const gchar *stored = (const gchar *)sqlite3_column_text(stmt, 1);
		const gchar *turn = (const gchar *)sqlite3_column_text(stmt, 2);
		gint64 id = sqlite3_column_int64(stmt, 0);

		if (!row_belongs_to_task(stored, turn, prov, task_id))
			continue;

		if (usage == NULL)
			continue;

		if (sqlite3_prepare_v2(usage,
				       "SELECT cost_usd_micros, input_tokens, "
				       "output_tokens FROM token_usage WHERE id = ?",
				       -1, &row, NULL) != SQLITE_OK) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
				    "reading %s: %s", db_path, sqlite3_errmsg(usage));
			sqlite3_finalize(stmt);
			sqlite3_close(ledger);
			sqlite3_close(usage);
			return FALSE;
		}
		sqlite3_bind_int64(row, 1, id);
		{
			gint step = sqlite3_step(row);

			if (step == SQLITE_ROW) {
				gint64 cost = sqlite3_column_int64(row, 0);
				gint64 in_tokens = sqlite3_column_int64(row, 1);
				gint64 out_tokens = sqlite3_column_int64(row, 2);

				if (priced(cost, in_tokens, out_tokens)) {
					*cost_micros += cost;
					*turns += 1;
				}
			} else if (step != SQLITE_DONE) {
				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
					    "reading %s: %s", db_path,
					    sqlite3_errmsg(usage));
				sqlite3_finalize(row);
				sqlite3_finalize(stmt);
				sqlite3_close(ledger);
				sqlite3_close(usage);
				return FALSE;
			}
		}
		sqlite3_finalize(row);
	}

	if (rc != SQLITE_DONE) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", ledger_path, sqlite3_errmsg(ledger));
		sqlite3_finalize(stmt);
		sqlite3_close(ledger);
		if (usage != NULL)
			sqlite3_close(usage);
		return FALSE;
	}

	sqlite3_finalize(stmt);
	sqlite3_close(ledger);
	if (usage != NULL)
		sqlite3_close(usage);
	return TRUE;
}

static JsonArray *
array_member(JsonObject *object, const gchar *name)
{
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, name))
		return NULL;

	node = json_object_get_member(object, name);
	if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node))
		return NULL;

	return json_node_get_array(node);
}

static void
bar_line(GString *out, const gchar *key, gint64 cost, gint64 total)
{
	g_autofree gchar *money = clawt_usage_format_cost(cost);
	gdouble share = total > 0 ? (100.0 * (gdouble)cost / (gdouble)total) : 0.0;
	gint filled = total > 0 ? (gint)((24.0 * (gdouble)cost / (gdouble)total) + 0.5)
				: 0;
	gint i;

	if (filled > 24)
		filled = 24;

	g_string_append_printf(out, "%-16s ", key);
	for (i = 0; i < filled; i++)
		g_string_append_unichar(out, 0x2588);
	for (; i < 24; i++)
		g_string_append_c(out, ' ');
	g_string_append_printf(out, " %10s %5.1f%%\n", money, share);
}

static gboolean
set_has(const gchar *key, const gchar *tag)
{
	g_auto(GStrv) parts = g_strsplit(key, "+", -1);
	guint i;

	for (i = 0; parts[i] != NULL; i++)
		if (g_strcmp0(parts[i], tag) == 0)
			return TRUE;

	return FALSE;
}

gchar *
clawt_usage_ledger_chart(JsonObject *reply)
{
	JsonArray *tags = array_member(reply, "tags");
	JsonArray *groups = array_member(reply, "groups");
	JsonObject *total = NULL;
	gint64 total_cost = 0;
	GString *out = g_string_new(NULL);
	g_autoptr(GPtrArray) names = g_ptr_array_new();
	guint i;
	guint t;

	if (reply != NULL && json_object_has_member(reply, "total"))
		total = json_object_get_object_member(reply, "total");
	if (total != NULL)
		total_cost = clawt_ipc_payload_int(total, "cost_micros", 0);

	g_string_append(out, "kind of work (a turn counts under every tag it has)\n");

	for (i = 0; tags != NULL && i < json_array_get_length(tags); i++) {
		JsonObject *row = json_array_get_object_element(tags, i);
		const gchar *key = clawt_ipc_payload_string(row, "key");

		if (key == NULL)
			continue;
		g_ptr_array_add(names, (gpointer)key);
		bar_line(out, key, clawt_ipc_payload_int(row, "cost_micros", 0),
			 total_cost);
	}

	if (groups != NULL) {
		for (i = 0; i < json_array_get_length(groups); i++) {
			JsonObject *row = json_array_get_object_element(groups, i);

			if (g_strcmp0(clawt_ipc_payload_string(row, "key"),
				      CLAWT_USAGE_UNTAGGED) == 0)
				bar_line(out, CLAWT_USAGE_UNTAGGED,
					 clawt_ipc_payload_int(row, "cost_micros", 0),
					 total_cost);
		}
	}

	g_string_append(out, "\nsets (these add up)\n");
	g_string_append_printf(out, "%*s", (gint)(names->len * 2), "");
	for (t = 0; t < names->len; t++)
		g_string_append_printf(out, " %s",
				       (const gchar *)g_ptr_array_index(names, t));
	g_string_append_c(out, '\n');

	for (i = 0; groups != NULL && i < json_array_get_length(groups); i++) {
		JsonObject *row = json_array_get_object_element(groups, i);
		const gchar *key = clawt_ipc_payload_string(row, "key");
		g_autofree gchar *money = NULL;
		gboolean untagged;

		if (key == NULL)
			continue;

		untagged = g_strcmp0(key, CLAWT_USAGE_UNTAGGED) == 0;
		money = clawt_usage_format_cost(
			clawt_ipc_payload_int(row, "cost_micros", 0));

		for (t = 0; t < names->len; t++) {
			gboolean on = !untagged &&
				set_has(key, g_ptr_array_index(names, t));

			g_string_append(out, on ? "● " : "  ");
		}
		g_string_append_printf(out, "%s  %s\n", money,
				       untagged ? CLAWT_USAGE_UNTAGGED : key);
	}

	{
		JsonArray *agents = array_member(reply, "agents");

		if (agents != NULL && json_array_get_length(agents) > 0) {
			g_string_append(out, "\nbots (each bot once; a tag line "
					"counts the whole turn)\n");
			for (i = 0; i < json_array_get_length(agents); i++) {
				JsonObject *agent = json_array_get_object_element(
					agents, i);
				JsonArray *rows = array_member(agent, "tags");
				const gchar *key = clawt_ipc_payload_string(agent,
									    "key");
				guint r;

				bar_line(out, key != NULL ? key : "?",
					 clawt_ipc_payload_int(agent, "cost_micros", 0),
					 total_cost);
				for (r = 0; rows != NULL &&
				     r < json_array_get_length(rows); r++) {
					JsonObject *tag = json_array_get_object_element(
						rows, r);
					const gchar *name = clawt_ipc_payload_string(
						tag, "key");
					g_autofree gchar *line = g_strdup_printf(
						"  %s", name != NULL ? name : "?");

					bar_line(out, line,
						 clawt_ipc_payload_int(tag,
							"cost_micros", 0),
						 total_cost);
				}
			}
		}
	}

	return g_string_free(out, FALSE);
}
