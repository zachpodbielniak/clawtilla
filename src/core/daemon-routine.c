/*
 * daemon-routine.c - The client surface: routine.*
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "wait/clawt-condition-private.h"
#include "config/clawt-config-private.h"
#include "config/clawt-yaml-json.h"

/* Read the proposed effective value without changing the live YAML mapping.
 * Explicit null removes an override, so validate the schema default in that
 * case, exactly as the routine getter will after applying the update. */
static const gchar *
requested_routine_string(ClawtRoutine *routine, JsonObject *payload,
						 const gchar *key)
{
	const gchar *value;
	g_autofree gchar *schema_key = NULL;
	const ClawtSchemaEntry *entry;

	if (!json_object_has_member(payload, key))
		return clawt_routine_get_string(routine, key);
	value = clawt_ipc_payload_string(payload, key);
	if (value != NULL)
		return value;
	schema_key = g_strconcat("routines.", key, NULL);
	entry = clawt_config_schema_lookup(schema_key);
	return entry != NULL ? entry->default_value : NULL;
}

/*
 * command, script_file, git and crispy leaves already committed for
 * @agent_id.  Other routines on that agent, the operator's included,
 * and the exec leaves of its pending condition waits.  A legacy
 * command wait has no condition tree and is not part of the sum.
 * @exclude_routine_id is a routine whose tree this check replaces.
 */
guint
clawt_committed_exec_leaves(ClawtConfig *config, ClawtWaitManager *waits,
                           const gchar *agent_id,
                           const gchar *exclude_routine_id)
{
    GPtrArray *routines;
    g_autoptr(GPtrArray) pending = NULL;
    guint count = 0;
    guint i;

    if (agent_id == NULL)
        return 0;

    routines = (config != NULL) ? clawt_config_get_routines(config) : NULL;

    for (i = 0; routines != NULL && i < routines->len; i++) {
        ClawtRoutine *other = g_ptr_array_index(routines, i);
        g_autoptr(ClawtCondition) theirs = NULL;

        if (g_strcmp0(clawt_routine_get_id(other), exclude_routine_id) == 0 ||
            g_strcmp0(clawt_routine_get_string(other, "agent"),
                      agent_id) != 0)
            continue;

        theirs = clawt_condition_from_routine(other, NULL);
        count += clawt_condition_count_exec_leaves(theirs);
    }

    if (waits == NULL)
        return count;

    pending = clawt_wait_manager_list(waits, agent_id);

    for (i = 0; pending != NULL && i < pending->len; i++) {
        ClawtWait *wait = g_ptr_array_index(pending, i);
        g_autoptr(JsonParser) parser = NULL;
        g_autoptr(ClawtCondition) tree = NULL;

        if (wait->kind != CLAWT_WAIT_CONDITION ||
            wait->state != CLAWT_WAIT_PENDING ||
            wait->condition == NULL)
            continue;

        parser = json_parser_new();

        if (!json_parser_load_from_data(parser, wait->condition, -1, NULL))
            continue;

        tree = clawt_condition_parse_json(json_parser_get_root(parser),
                                         "when", NULL);
        count += clawt_condition_count_exec_leaves(tree);
    }

    return count;
}

/*
 * tools.condition_exec_limit, for a routine about to be added or to
 * change its `when` or its `agent`.  The count is the new tree's
 * command, script_file, git and crispy leaves plus those already
 * committed on the same agent: its other routines and its pending
 * condition waits.  The bound is on what checking costs that computer,
 * not on who wrote the check.  A change to anything else is not
 * refused, so an operator's file that is already over the limit does
 * not stop a cooldown edit.
 */
static gboolean
exec_leaves_allowed(ClawtDaemon *self, ClawtRoutine *routine,
                    const gchar *id, JsonObject *payload, gboolean adding,
                    GError **error)
{
    g_autoptr(ClawtCondition) tree = NULL;
    const gchar *agent_id;
    ClawtAgentConfig *agent;
    JsonNode *when;
    gint64 limit;
    guint mine;
    guint others = 0;

    if (!adding && !json_object_has_member(payload, "when") &&
        !json_object_has_member(payload, "agent"))
        return TRUE;

    agent_id = requested_routine_string(routine, payload, "agent");
    agent = (agent_id != NULL) ? clawt_config_get_agent(self->config,
                                                         agent_id)
                               : NULL;

    /* no such agent is the config's validation to refuse, not this */
    if (agent == NULL)
        return TRUE;

    limit = clawt_agent_config_get_int(agent, "tools.condition_exec_limit");

    if (limit < 0)
        return TRUE;

    when = json_object_has_member(payload, "when")
           ? json_object_get_member(payload, "when") : NULL;

    if (when != NULL && JSON_NODE_HOLDS_OBJECT(when))
        tree = clawt_condition_parse_json(when, "when", NULL);
    else if (!adding)
        tree = clawt_condition_from_routine(routine, NULL);

    /* an unreadable tree is refused by validation, with its path */
    mine = clawt_condition_count_exec_leaves(tree);

    if (mine == 0)
        return TRUE;

    others = clawt_committed_exec_leaves(self->config, self->waits,
                                        agent_id, id);

    if ((gint64)(mine + others) <= limit)
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                "routine %s would give %s %u command, script_file, git and crispy "
                "leaves (%u here, %u in its other routines and pending "
                "condition waits), and "
                "tools.condition_exec_limit allows %" G_GINT64_FORMAT
                ". Each starts a process on the agent's computer at every "
                "check: fold checks into fewer leaves, or raise the limit.",
                id != NULL ? id : "(new)", agent_id, mine + others, mine,
                others, limit);
    return FALSE;
}

/*
 * A routine removed, or a new one under an id that may have been used
 * before: nothing the runner kept is about it.  Kept, a routine added
 * under a removed one's id ran at once as one that had missed its time,
 * or never, because `once` was spent.  @data is the id; a refused save
 * changed nothing.
 */
static void
on_routine_replaced(ClawtDaemon *self, const GError *refused, gpointer data)
{
    if (refused == NULL && self->routines != NULL)
        clawt_routine_runner_forget(self->routines, data);
}

/*
 * Whether each member of @payload is of its key's kind.  A string sent as
 * a number was read as nothing and took the key away; a `when` that is no
 * object was dropped and the save reported as done (VENTURE #1023).  Null
 * and blank clear a key, except one a routine cannot be without.
 */
static gboolean
fields_shaped(const gchar *id, JsonObject *payload, GError **error)
{
    const ClawtSchemaEntry *entries;
    gsize n_entries = 0;
    gsize i;

    entries = clawt_config_schema_get(&n_entries);

    for (i = 0; i < n_entries; i++) {
        const gchar *leaf;
        JsonNode *node;

        if (!g_str_has_prefix(entries[i].key, "routines."))
            continue;

        leaf = entries[i].key + strlen("routines.");

        if (strchr(leaf, '.') != NULL || g_strcmp0(leaf, "id") == 0 ||
            entries[i].type == CLAWT_SCHEMA_BOOLEAN ||
            entries[i].type == CLAWT_SCHEMA_INT ||
            !json_object_has_member(payload, leaf))
            continue;

        if (clawt_daemon_field_cleared(payload, leaf)) {
            if ((entries[i].flags & CLAWT_SCHEMA_FLAG_REQUIRED) == 0)
                continue;

            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "routine %s: %s cannot be empty",
                        id != NULL ? id : "(new)", leaf);
            return FALSE;
        }

        node = json_object_get_member(payload, leaf);

        if (entries[i].type == CLAWT_SCHEMA_MAPPING
                ? JSON_NODE_HOLDS_OBJECT(node)
                : (JSON_NODE_HOLDS_VALUE(node) &&
                   json_node_get_value_type(node) == G_TYPE_STRING))
            continue;

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "routine %s: %s must be %s", id != NULL ? id : "(new)",
                    leaf, entries[i].type == CLAWT_SCHEMA_MAPPING
                              ? "a condition: an object" : "text");
        return FALSE;
    }

    return TRUE;
}

/*
 * Writes a payload's fields into @routine: the real one, or the draft the
 * edit is judged on first, so what is judged is what is saved.
 */
static void
apply_fields(ClawtRoutine *routine, JsonObject *payload)
{
    const ClawtSchemaEntry *entries;
    gsize n_entries = 0;
    gsize i;

    entries = clawt_config_schema_get(&n_entries);

    for (i = 0; i < n_entries; i++) {
        const gchar *leaf;

        if (!g_str_has_prefix(entries[i].key, "routines."))
            continue;

        leaf = entries[i].key + strlen("routines.");

        if (strchr(leaf, '.') != NULL || g_strcmp0(leaf, "id") == 0 ||
            !json_object_has_member(payload, leaf))
            continue;

        /* Not set: the key goes, and its default is what is read again. */
        if (clawt_daemon_field_cleared(payload, leaf)) {
            clawt_routine_set_string(routine, leaf, NULL);
            continue;
        }

        switch (entries[i].type) {
        case CLAWT_SCHEMA_BOOLEAN:
            clawt_routine_set_boolean(
                routine, leaf, clawt_ipc_payload_boolean(payload, leaf, FALSE));
            break;

        case CLAWT_SCHEMA_INT:
            clawt_routine_set_int(routine, leaf,
                                  clawt_ipc_payload_int(payload, leaf, 0));
            break;

        case CLAWT_SCHEMA_MAPPING:
            /*
             * `when` is a tree.  The string path would drop a mapping,
             * and the clients (YAML config, JSON IPC, the GTK builder)
             * all round-trip it as an object.
             */
            if (g_strcmp0(leaf, "when") == 0) {
                JsonNode *node = json_object_get_member(payload, leaf);

                if (node != NULL && JSON_NODE_HOLDS_OBJECT(node))
                    clawt_routine_set_json(routine, leaf, node);
            }
            break;

        default:
            clawt_routine_set_string(routine, leaf,
                                     clawt_ipc_payload_string(payload, leaf));
            break;
        }
    }

    /*
     * A routine made simple has no use for its condition, and a simple
     * one that keeps `when` is one `config validate` calls broken.
     */
    if (g_strcmp0(clawt_ipc_payload_string(payload, "kind"), "simple") == 0 &&
        !json_object_has_member(payload, "when"))
        clawt_routine_set_json(routine, "when", NULL);
}

/*
 * A value that must be one of a fixed set is refused before anything
 * is set, naming the set, rather than saved and found wrong on the
 * next load (VENTURE #246).
 */
static gboolean
enums_known(const gchar *id, JsonObject *payload, GError **error)
{
    const ClawtSchemaEntry *entries;
    gsize n_entries = 0;
    gsize i;

    entries = clawt_config_schema_get(&n_entries);

    for (i = 0; i < n_entries; i++) {
        const gchar *leaf;
        const gchar *value;
        gint parsed;

        if (!g_str_has_prefix(entries[i].key, "routines.") ||
            entries[i].type != CLAWT_SCHEMA_ENUM ||
            entries[i].enum_type == NULL)
            continue;

        leaf = entries[i].key + strlen("routines.");
        value = clawt_ipc_payload_string(payload, leaf);

        if (strchr(leaf, '.') != NULL || value == NULL ||
            clawt_enum_from_nick(entries[i].enum_type(), value, &parsed))
            continue;

        {
            g_autofree gchar *allowed = clawt_enum_nick_list(
                entries[i].enum_type());

            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "routine %s: %s must be one of %s",
                        id != NULL ? id : "(new)", leaf, allowed);
            return FALSE;
        }
    }

    return TRUE;
}

/* The keys clawt_routine_check() and the schedule check read. */
static const gchar *const judged_keys[] = {
    "kind", "schedule", "at", "weekday", "cron", "every", "cooldown",
    "expires", "fire", "notify_result", "max_runs_per_day", "error_limit",
    NULL
};

/* A judged value, where blank is not set and not set is the default. */
static const gchar *
judged_value(ClawtRoutine *routine, const gchar *key)
{
    const gchar *value = clawt_routine_get_string(routine, key);
    g_autofree gchar *schema_key = NULL;
    const ClawtSchemaEntry *entry;

    if (value != NULL && *value != '\0')
        return value;

    schema_key = g_strconcat("routines.", key, NULL);
    entry = clawt_config_schema_lookup(schema_key);

    return (entry != NULL && entry->default_value != NULL)
        ? entry->default_value : "";
}

/* Whether an edit from @before to @after touches nothing that is judged. */
static gboolean
judged_the_same(ClawtRoutine *before, ClawtRoutine *after)
{
    g_autoptr(JsonNode) old_when = clawt_routine_get_json(before, "when");
    g_autoptr(JsonNode) new_when = clawt_routine_get_json(after, "when");
    gsize i;

    for (i = 0; judged_keys[i] != NULL; i++)
        if (g_strcmp0(judged_value(before, judged_keys[i]),
                      judged_value(after, judged_keys[i])) != 0)
            return FALSE;

    if (old_when == NULL || new_when == NULL)
        return old_when == new_when;

    return json_node_equal(old_when, new_when);
}

/*
 * Whether the routine this edit would leave is one that can run.
 *
 * One that was already broken may still be switched off, renamed or given
 * other instructions: the edit does not make it worse, and refusing it
 * would leave the start-failure guard unable to turn it off.  Switching it
 * back on is refused.
 */
static gboolean
edit_allowed(ClawtRoutine *routine, ClawtRoutine *draft, gboolean adding,
             GError **error)
{
    g_autoptr(ClawtRoutine) before = clawt_routine_draft(routine);
    g_autoptr(JsonNode) old_when = clawt_routine_get_json(before, "when");
    g_autoptr(JsonNode) new_when = clawt_routine_get_json(draft, "when");
    g_autoptr(GError) why = NULL;

    /*
     * A simple routine that already holds a `when` runs on its schedule:
     * one was left behind whenever a conditional routine was made simple.
     * It is not this edit's to be refused for, and it is not removed
     * either -- a file that only forgot `kind` would lose its condition.
     */
    if (old_when != NULL && new_when != NULL &&
        json_node_equal(old_when, new_when) &&
        g_strcmp0(judged_value(before, "kind"), "simple") == 0 &&
        g_strcmp0(judged_value(draft, "kind"), "simple") == 0) {
        /* judged without it; both of these are copies */
        clawt_routine_set_json(before, "when", NULL);
        clawt_routine_set_json(draft, "when", NULL);
    }

    if ((clawt_routine_get_interval(draft) > 0 ||
         clawt_routine_check_schedule(draft, &why)) &&
        clawt_routine_check(draft, &why))
        return TRUE;

    if (!adding && judged_the_same(before, draft) &&
        (clawt_routine_get_boolean(before, "enabled") ||
         !clawt_routine_get_boolean(draft, "enabled")))
        return TRUE;

    g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        why->message);
    return FALSE;
}

/*
 * Adds or changes a routine from a payload of its schema fields, saves
 * the config and reloads, so the scheduler sees it at once.
 *
 * One function for the routine.add/update frames and for an agent
 * scheduling its own (clawtilla_routine_add/_update): two copies of
 * "validate, apply, save, reload, announce" would differ the first time
 * one of them learned something.  The whole schedule is validated before
 * any field changes, so a refused edit leaves the routine -- and the
 * file's comments -- as they were.
 */
gboolean
clawt_daemon_routine_save(ClawtDaemon *self, const gchar *id,
                          JsonObject *payload, gboolean adding,
                          GError **error)
{
    ClawtRoutine *routine;
    g_autoptr(ClawtRoutine) draft = NULL;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    /*
     * An error, not a g_return_val_if_fail(): a request with no payload,
     * or one that is not an object, reaches here from any client, and
     * the precondition returned FALSE without setting @error -- which
     * the handler then read and crashed on (VENTURE #446).
     */
    if (payload == NULL || json_object_get_size(payload) == 0) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "a routine needs an object with its fields: "
                            "id, agent and instructions, and a schedule");
        return FALSE;
    }

    if (!clawt_daemon_text_ok(payload, error) ||
        !clawt_daemon_fields_typed(payload, "routines.", error) ||
        !fields_shaped(id, payload, error))
        return FALSE;

    /*
     * The agent it runs on is one this fleet has, asked before anything
     * is written.  An unknown one was saved, listed with a next run, and
     * failed every time it fired; routine.run already refused it, in
     * these words (VENTURE #452).  A routine whose agent is removed
     * later stays: removing an agent is reversible.
     */
    {
        const gchar *agent = clawt_ipc_payload_string(payload, "agent");

        if (agent != NULL && *agent != '\0' &&
            (self->agents == NULL ||
             clawt_agent_manager_get(self->agents, agent) == NULL)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                        "routine '%s' names '%s', which is not an agent",
                        id != NULL ? id : "?", agent);
            return FALSE;
        }
    }

    if (adding) {
        routine = clawt_config_add_routine(self->config, id, error);

        if (routine == NULL)
            return FALSE;
    } else {
        routine = (id != NULL) ? clawt_config_get_routine(self->config, id)
                               : NULL;

        if (routine == NULL) {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                                "there is no routine called that");
            return FALSE;
        }
    }

    draft = clawt_routine_draft(routine);
    apply_fields(draft, payload);

    /*
     * The draft is judged: the whole routine the edit would leave, and not
     * only the fields it names.
     */
    if (!enums_known(id, payload, error) ||
        !edit_allowed(routine, draft, adding, error) ||
        !exec_leaves_allowed(self, routine, id, payload, adding, error)) {
        if (adding)
            clawt_config_remove_routine(self->config, id);

        return FALSE;
    }

    /*
     * Every string in `when` survives the save and a reload, an empty
     * one, ~ and null included: clawt_config_yaml_from_json() quotes
     * whatever YAML would otherwise read as something else, and a quoted
     * scalar is the string it spells.  The three used to be refused here
     * on the claim that no quoting kept them, which yaml-glib had stopped
     * making true (VENTURE #906 item 13).
     */

    apply_fields(routine, payload);

    if (!clawt_config_save(self->config, error)) {
        if (adding)
            clawt_config_remove_routine(self->config, id);

        return FALSE;
    }

    /* one deleted from the file by hand left its record behind */
    if (adding)
        clawt_daemon_after_save(self, on_routine_replaced, g_strdup(id),
                                g_free);

    /* Reloaded once the save lands (VENTURE #249), then announced. */
    return clawt_daemon_reload_after_save_emit(self, "routine.changed", id,
                                               error);
}

/* Removes a routine, saves and reloads; shared like the function above. */
gboolean
clawt_daemon_routine_delete(ClawtDaemon *self, const gchar *id,
                            GError **error)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    if (id == NULL || !clawt_config_remove_routine(self->config, id)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            "there is no routine called that");
        return FALSE;
    }

    if (!clawt_config_save(self->config, error))
        return FALSE;

    clawt_daemon_after_save(self, on_routine_replaced, g_strdup(id), g_free);

    /* Reloaded once the save lands (VENTURE #249), then announced. */
    return clawt_daemon_reload_after_save_emit(self, "routine.changed", id,
                                               error);
}

/*
 * An agent's change to its own routines, already checked by the tools
 * (ownership, lock, limit, frequency); persisted through the same two
 * functions the client frames use.
 */
gboolean
clawt_daemon_routine_for_tools(const gchar *verb, const gchar *id,
                               JsonObject *payload, gpointer user_data,
                               GError **error)
{
    ClawtDaemon *self = user_data;

    if (g_strcmp0(verb, "remove") == 0)
        return clawt_daemon_routine_delete(self, id, error);

    if (payload == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "nothing to save");
        return FALSE;
    }

    return clawt_daemon_routine_save(self, id, payload,
                                     g_strcmp0(verb, "add") == 0, error);
}

/* ── Runs whose computer did not start ───────────────────────────── */

static void
ensure_start_tables(
	ClawtDaemon *self
){
	if (self->routine_starts == NULL)
		self->routine_starts = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free,
			(GDestroyNotify)g_hash_table_unref);

	if (self->routine_computer_down == NULL)
		self->routine_computer_down = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, g_free);

	if (self->routine_waking == NULL)
		self->routine_waking = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, NULL);
}

void
clawt_daemon_routine_start_watch(
	ClawtDaemon *self,
	const gchar *routine_id,
	const gchar *agent_id,
	gint64       run_at_us
){
	ClawtAgent *agent;
	ClawtAgentState state;
	GHashTable *pending;
	gint64 *when;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (routine_id == NULL || agent_id == NULL || self->routines == NULL)
		return;

	agent = clawt_agent_manager_get(self->agents, agent_id);

	if (agent == NULL)
		return;

	/*
	 * Already up is a computer that started.  Said now rather than
	 * waited for: there is no start coming to settle it.
	 */
	state = clawt_agent_get_state(agent);

	if (state == CLAWT_AGENT_STATE_RUNNING ||
	    state == CLAWT_AGENT_STATE_DEGRADED) {
		clawt_routine_runner_note_start(self->routines, routine_id,
		                                run_at_us, NULL);
		return;
	}

	ensure_start_tables(self);

	/*
	 * One entry per routine, holding its latest run.  Several runs
	 * queued behind one start are one start, and counting each of them
	 * would turn a routine off on the first refusal of a computer that
	 * had been down for an afternoon.
	 */
	pending = g_hash_table_lookup(self->routine_starts, agent_id);

	if (pending == NULL) {
		pending = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
		                                g_free);
		g_hash_table_insert(self->routine_starts, g_strdup(agent_id),
		                    pending);
	}

	when = g_new(gint64, 1);
	*when = run_at_us;
	g_hash_table_replace(pending, g_strdup(routine_id), when);

	/*
	 * An agent whose computer refused to start sits in ERROR until
	 * somebody starts it, so without this the run would wait in its
	 * mailbox for good and the routine would report a run that never
	 * happened, every tick.  Each run is another attempt -- which is
	 * also what lets a computer that has been fixed come back on its
	 * own.  In the background, because a VM can take minutes and this
	 * is the scheduler's tick.
	 *
	 * Only that ERROR.  A stopped agent was stopped by somebody, and one
	 * in ERROR for any other reason is not this guard's to restart; the
	 * run waits for whoever starts it next, as it always has, and that
	 * start settles it.
	 */
	if (state == CLAWT_AGENT_STATE_ERROR &&
	    g_hash_table_contains(self->routine_computer_down, agent_id) &&
	    !g_hash_table_contains(self->routine_waking, agent_id)) {
		g_hash_table_add(self->routine_waking, g_strdup(agent_id));
		clawt_daemon_start_agent_background(self, agent_id);
	}
}

typedef struct {
	ClawtDaemon *daemon;    /* ref */
	gchar       *routine_id;
	gchar       *agent_id;
	guint        failures;
	gchar       *error;
} TurnOff;

static void
turn_off_free(
	gpointer data
){
	TurnOff *job = data;

	g_object_unref(job->daemon);
	g_free(job->routine_id);
	g_free(job->agent_id);
	g_free(job->error);
	g_free(job);
}

/*
 * Turns the routine off and says so.
 *
 * Through clawt_daemon_routine_save(), the function every client's edit
 * goes through, so the change is saved, reloaded, announced as
 * `routine.changed` and visible as `enabled: false` everywhere -- and
 * turned back on the same way.  A routine that was off by some private
 * flag would read as on in every editor while never running, which is a
 * wrong answer that looks like a working configuration.
 *
 * On an idle rather than where the failure was noticed: that is inside
 * an agent start, and a save reloads the fleet, which reconciles the
 * very agent whose start is still on the stack.
 */
static gboolean
on_turn_off(
	gpointer user_data
){
	TurnOff *job = user_data;
	ClawtDaemon *self = job->daemon;
	g_autoptr(JsonObject) payload = json_object_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtEvent) event = NULL;
	g_autofree gchar *alert = NULL;

	json_object_set_string_member(payload, "id", job->routine_id);
	json_object_set_boolean_member(payload, "enabled", FALSE);

	if (!clawt_daemon_routine_save(self, job->routine_id, payload, FALSE,
	                               &error)) {
		g_warning("routine '%s' reached routines.max_start_failures but could "
		          "not be turned off: %s", job->routine_id, error->message);
		return G_SOURCE_REMOVE;
	}

	alert = clawt_routine_turned_off_alert(job->routine_id, job->failures,
	                                       job->error);
	/* A message, not a warning: it is reported, not a fault in the daemon. */
	g_message("%s", alert);

	/*
	 * An alert, because it arrived on its own: nobody was looking at
	 * the routine when its computer refused for the third time.
	 */
	event = clawt_event_new("routine.turned_off", job->routine_id);
	clawt_event_set_detail(event, "agent", job->agent_id);
	clawt_event_set_detail_int(event, "failures", (gint64)job->failures);

	if (job->error != NULL)
		clawt_event_set_detail(event, "error", job->error);

	clawt_event_bus_publish(self->bus, event);

	/*
	 * And to a notifier, as an error as well as a routine event: the
	 * default subscription is questions and errors, and a routine that
	 * has stopped running is the second.
	 */
	if (self->notifier != NULL) {
		ClawtAgentConfig *config = clawt_config_get_agent(self->config,
		                                                  job->agent_id);
		g_autoptr(ClawtNotification) notification = NULL;
		g_autofree gchar *title = g_strdup_printf("routine %s turned off",
		                                          job->routine_id);

		notification = clawt_notification_new(
			(ClawtNotifyEvents)(CLAWT_NOTIFY_EVENTS_ERROR |
			                    CLAWT_NOTIFY_EVENTS_ROUTINE),
			job->agent_id,
			(config != NULL) ? clawt_agent_config_get_string(config, "name")
			                 : NULL,
			title, alert);
		clawt_daemon_notify(self, notification);
	}

	return G_SOURCE_REMOVE;
}

void
clawt_daemon_routine_starts_settle(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *computer_error
){
	g_autoptr(GHashTable) pending = NULL;
	g_autofree gchar *stolen_key = NULL;
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (agent_id == NULL)
		return;

	ensure_start_tables(self);
	g_hash_table_remove(self->routine_waking, agent_id);

	/* Remembered for every agent, so the first routine run can act on it. */
	if (computer_error != NULL)
		g_hash_table_replace(self->routine_computer_down, g_strdup(agent_id),
		                     g_strdup(computer_error));
	else
		g_hash_table_remove(self->routine_computer_down, agent_id);

	/*
	 * Taken out before it is walked: a note can turn a routine off, and
	 * nothing here may be reached again for this agent while the table
	 * is being read.
	 */
	if (!g_hash_table_steal_extended(self->routine_starts, agent_id,
	                                 (gpointer *)&stolen_key,
	                                 (gpointer *)&pending))
		return;

	if (self->routines == NULL)
		return;

	g_hash_table_iter_init(&iter, pending);

	while (g_hash_table_iter_next(&iter, &key, &value)) {
		const gchar *routine_id = key;
		TurnOff *job;
		GSource *source;
		guint failures = 0;

		if (!clawt_routine_runner_note_start(self->routines, routine_id,
		                                     *(gint64 *)value,
		                                     computer_error))
			continue;

		clawt_routine_runner_get_turned_off(self->routines, routine_id,
		                                    &failures, NULL);

		job = g_new0(TurnOff, 1);
		job->daemon = g_object_ref(self);
		job->routine_id = g_strdup(routine_id);
		job->agent_id = g_strdup(agent_id);
		job->failures = failures;
		job->error = g_strdup(computer_error);

		source = g_idle_source_new();
		g_source_set_callback(source, on_turn_off, job, turn_off_free);
		g_source_attach(source, self->main_context);
		g_source_unref(source);
	}
}

void
clawt_daemon_routine_wake_done(
	ClawtDaemon *self,
	const gchar *agent_id
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->routine_waking != NULL && agent_id != NULL)
		g_hash_table_remove(self->routine_waking, agent_id);
}

void
clawt_daemon_routine_starts_teardown(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	g_clear_pointer(&self->routine_starts, g_hash_table_unref);
	g_clear_pointer(&self->routine_computer_down, g_hash_table_unref);
	g_clear_pointer(&self->routine_waking, g_hash_table_unref);
}

/* ── The calendar: routine.occurrences, routine.upcoming ─────────── */

/* A run's task, for the calendar's past-run join. */
static gboolean
calendar_task(
	const gchar     *task_id,
	ClawtTaskState  *out_state,
	gchar          **out_room,
	gchar          **out_reason,
	gpointer         user_data
){
	ClawtDaemon *self = user_data;
	ClawtTask *task = (self->tasks != NULL && task_id != NULL)
		? clawt_task_manager_get(self->tasks, task_id) : NULL;

	if (task == NULL)
		return FALSE;

	*out_state = clawt_task_get_state(task);
	*out_room = g_strdup(clawt_task_get_room(task));
	*out_reason = g_strdup(clawt_task_get_reason(task));

	return TRUE;
}

/*
 * Whether an agent is working through its mailbox: starting counts, so a
 * run waiting for an agent that is on its way up is not "skipped".
 */
static gboolean
calendar_agent_up(
	const gchar *agent_id,
	gpointer     user_data
){
	ClawtDaemon *self = user_data;
	ClawtAgent *agent = (self->agents != NULL)
		? clawt_agent_manager_get(self->agents, agent_id) : NULL;
	ClawtAgentState state;

	if (agent == NULL)
		return FALSE;

	state = clawt_agent_get_state(agent);

	return state == CLAWT_AGENT_STATE_STARTING ||
	       state == CLAWT_AGENT_STATE_RUNNING ||
	       state == CLAWT_AGENT_STATE_DEGRADED;
}

/* A calendar over this daemon's config, runner, tasks and agents. */
static ClawtRoutineCalendar *
daemon_calendar(
	ClawtDaemon *self
){
	ClawtRoutineCalendar *calendar;

	calendar = clawt_routine_calendar_new(self->config, self->routines);

	/* Not reffed: the calendar lives only as long as the request. */
	clawt_routine_calendar_set_task_func(calendar, calendar_task, self, NULL);
	clawt_routine_calendar_set_agent_func(calendar, calendar_agent_up, self,
	                                      NULL);

	return calendar;
}

/*
 * A time from a payload: ISO 8601 with an offset (one without is UTC),
 * or a bare `YYYY-MM-DD` meaning the start of that day in the daemon's
 * zone -- what a client sending "this week" most likely has.
 *
 * Returns: (transfer full) (nullable): the time; %NULL with no error
 *   when the key is absent
 */
static GDateTime *
payload_time(
	JsonObject   *payload,
	const gchar  *key,
	GError      **error
){
	const gchar *text = clawt_ipc_payload_string(payload, key);
	g_autoptr(GTimeZone) utc = NULL;
	GDateTime *parsed;
	guint year = 0;
	guint month = 0;
	guint day = 0;
	gchar tail = '\0';

	if (text == NULL || *text == '\0')
		return NULL;

	utc = g_time_zone_new_utc();
	parsed = g_date_time_new_from_iso8601(text, utc);

	if (parsed != NULL)
		return parsed;

	if (sscanf(text, "%4u-%2u-%2u%c", &year, &month, &day, &tail) == 3) {
		parsed = g_date_time_new_local((gint)year, (gint)month, (gint)day,
		                               0, 0, 0.0);
		if (parsed != NULL)
			return parsed;
	}

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
	            "'%s' is not a time: give ISO 8601, such as "
	            "2026-11-24T09:00:00-05:00, or a date, 2026-11-24", key);
	return NULL;
}

/* An integer that may have arrived as a string, as CLI payloads do. */
static gint64
payload_count(
	JsonObject  *payload,
	const gchar *key,
	gint64       fallback
){
	const gchar *text = clawt_ipc_payload_string(payload, key);
	gchar *end = NULL;
	gint64 value;

	if (text == NULL)
		return clawt_ipc_payload_int(payload, key, fallback);

	value = g_ascii_strtoll(text, &end, 10);

	return (end != text && *end == '\0') ? value : -1;
}

/*
 * routine.occurrences: the window's occurrences, built by
 * #ClawtRoutineCalendar.  `from` defaults to the start of today and `to`
 * to a week after `from`, both in the daemon's zone.
 */
static JsonNode *
handle_occurrences(
	ClawtDaemon *self,
	JsonNode    *request,
	JsonObject  *payload
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(GDateTime) from = NULL;
	g_autoptr(GDateTime) to = NULL;
	g_autoptr(ClawtRoutineCalendar) calendar = NULL;
	JsonNode *reply;

	from = payload_time(payload, "from", &error);
	if (error == NULL)
		to = payload_time(payload, "to", &error);

	if (error != NULL)
		return clawt_ipc_error_new(request, error->code, error->message);

	if (from == NULL)
		from = g_date_time_new_local(g_date_time_get_year(now),
		                             g_date_time_get_month(now),
		                             g_date_time_get_day_of_month(now),
		                             0, 0, 0.0);

	/* NULL past year 9999, which the calendar refuses in words. */
	if (to == NULL && from != NULL)
		to = g_date_time_add_days(from, 7);

	calendar = daemon_calendar(self);
	reply = clawt_routine_calendar_occurrences(
		calendar, from, to, now,
		clawt_ipc_payload_string(payload, "agent"),
		clawt_ipc_payload_string(payload, "team"),
		clawt_ipc_payload_boolean(payload, "include_disabled", FALSE),
		clawt_ipc_payload_boolean(payload, "collapse", FALSE), &error);

	if (reply == NULL)
		return clawt_ipc_error_new(
			request, error != NULL ? error->code : CLAWT_ERROR_FAILED,
			error != NULL ? error->message
			              : "the schedule could not be worked out");

	return clawt_ipc_response_new(request, reply);
}

/* routine.upcoming: the next `limit` runs, fleet-wide. */
static JsonNode *
handle_upcoming(
	ClawtDaemon *self,
	JsonNode    *request,
	JsonObject  *payload
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(ClawtRoutineCalendar) calendar = NULL;
	gint64 limit = payload_count(payload, "limit", 0);
	JsonNode *reply;

	if (limit < 0)
		return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
		                           "'limit' is a number of runs");

	calendar = daemon_calendar(self);
	reply = clawt_routine_calendar_upcoming(
		calendar, now, (guint)MIN(limit, (gint64)G_MAXUINT),
		clawt_ipc_payload_string(payload, "agent"),
		clawt_ipc_payload_string(payload, "team"), &error);

	if (reply == NULL)
		return clawt_ipc_error_new(
			request, error != NULL ? error->code : CLAWT_ERROR_FAILED,
			error != NULL ? error->message
			              : "the schedule could not be worked out");

	return clawt_ipc_response_new(request, reply);
}

/*
 * routine.test's answer, on the daemon's main context.  Only the pending
 * reply is held -- it holds the client -- so an answer that arrives
 * after the daemon stopped touches nothing of it; the runner, the source
 * of the task, is kept alive by the task itself.
 */
static void
on_routine_test_answered(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
)
{
    ClawtIpcPending *pending = user_data;
    JsonNode *request = clawt_ipc_pending_get_request(pending);
    g_autoptr(GError) error = NULL;
    JsonNode *node;

    node = clawt_routine_runner_test_finish(CLAWT_ROUTINE_RUNNER(source),
                                            result, &error);

    if (node == NULL)
        clawt_ipc_pending_respond(
            pending,
            clawt_ipc_error_new(request,
                                error != NULL ? error->code
                                              : CLAWT_ERROR_FAILED,
                                error != NULL ? error->message
                                              : "the check did not run"));
    else
        clawt_ipc_pending_respond(pending,
                                  clawt_ipc_response_new(request, node));
}

JsonNode *
clawt_daemon_handle_routine(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
)
{
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(GError) error = NULL;

    builder = json_builder_new();
    *handled = TRUE;

    /* ── routines ── */
    if (g_strcmp0(kind, "routine.list") == 0) {
        GPtrArray *routines = clawt_config_get_routines(self->config);
        guint i;

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "routines");
        json_builder_begin_array(builder);

        for (i = 0; routines != NULL && i < routines->len; i++) {
            ClawtRoutine *routine = g_ptr_array_index(routines, i);
            const gchar *id = clawt_routine_get_id(routine);
            g_autofree gchar *expression = NULL;
            g_autoptr(GDateTime) next = NULL;
            g_autoptr(GError) cron_error = NULL;
            const ClawtSchemaEntry *entries;
            ClawtRunState state = CLAWT_RUN_NEVER;
            const gchar *detail = NULL;
            gint64 last;
            gsize n_entries = 0;
            gsize k;

            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "id");
            json_builder_add_string_value(builder, id);

            /*
             * The fields come from the schema rather than a list here,
             * for the reason the integration ones now do: a list in the
             * daemon and a list in the schema drift, and the drift is
             * silent.
             */
            entries = clawt_config_schema_get(&n_entries);

            for (k = 0; k < n_entries; k++) {
                const gchar *leaf;

                if (!g_str_has_prefix(entries[k].key, "routines."))
                    continue;

                leaf = entries[k].key + strlen("routines.");

                if (strchr(leaf, '.') != NULL || g_strcmp0(leaf, "id") == 0)
                    continue;

                switch (entries[k].type) {
                case CLAWT_SCHEMA_BOOLEAN:
                    json_builder_set_member_name(builder, leaf);
                    json_builder_add_boolean_value(
                        builder, clawt_routine_get_boolean(routine, leaf));
                    break;

                case CLAWT_SCHEMA_INT:
                    json_builder_set_member_name(builder, leaf);
                    json_builder_add_int_value(
                        builder, clawt_routine_get_int(routine, leaf));
                    break;

                case CLAWT_SCHEMA_MAPPING:
                    if (g_strcmp0(leaf, "when") == 0) {
                        const gchar *caller = NULL;
                        const gchar *owner =
                            clawt_routine_get_string(routine, "agent");
                        g_autoptr(JsonNode) when = NULL;

                        /*
                         * The roster and the schedule are fleet state.
                         * The tree is the command, the script, the
                         * crispy source and the URL, so an agent socket
                         * gets its own and not anybody else's.  No
                         * current agent is the operator socket, which
                         * keeps every tree.
                         */
                        if (self->ipc_server != NULL)
                            caller = clawt_ipc_server_get_current_agent(
                                self->ipc_server);

                        if (caller != NULL && g_strcmp0(caller, owner) != 0)
                            break;

                        when = clawt_routine_get_json(routine, leaf);

                        if (when != NULL && JSON_NODE_HOLDS_OBJECT(when)) {
                            json_builder_set_member_name(builder, leaf);
                            json_builder_add_value(builder,
                                                   json_node_copy(when));
                        }
                    }
                    break;

                default: {
                    const gchar *value =
                        clawt_routine_get_string(routine, leaf);

                    if (value == NULL)
                        break;

                    json_builder_set_member_name(builder, leaf);
                    json_builder_add_string_value(builder, value);
                    break;
                }
                }
            }

            /*
             * What it actually means, worked out here.  A client that
             * had to turn "weekdays at 09:00" into an expression itself
             * would be a second implementation of the schedule.
             */
            if (g_strcmp0(clawt_routine_get_string(routine, "kind"),
                          "conditional") == 0)
                clawt_routine_check(routine, &cron_error);

            /*
             * One checked by `every` has no expression: it is not cron's.
             * One with a problem the runner reads past keeps its own.
             */
            if (clawt_routine_get_interval(routine) == 0)
                expression = clawt_routine_get_cron(
                    routine, cron_error == NULL ? &cron_error : NULL);

            if (expression != NULL) {
                json_builder_set_member_name(builder, "expression");
                json_builder_add_string_value(builder, expression);
            }

            if (cron_error != NULL) {
                json_builder_set_member_name(builder, "problem");
                json_builder_add_string_value(builder, cron_error->message);
            }

            next = (self->routines != NULL)
                ? clawt_routine_runner_next_run(self->routines, id) : NULL;

            if (next != NULL) {
                g_autofree gchar *formatted =
                    g_date_time_format_iso8601(next);

                json_builder_set_member_name(builder, "next_run");
                json_builder_add_string_value(builder, formatted);
            }

            last = (self->routines != NULL)
                ? clawt_routine_runner_last_run(self->routines, id, &state,
                                                &detail) : 0;

            json_builder_set_member_name(builder, "last_run");
            json_builder_add_int_value(builder, last);
            json_builder_set_member_name(builder, "last_state");
            json_builder_add_string_value(
                builder, clawt_enum_to_nick(CLAWT_TYPE_RUN_STATE,
                                            (gint)state));

            if (detail != NULL) {
                json_builder_set_member_name(builder, "last_detail");
                json_builder_add_string_value(builder, detail);
            }

            /*
             * The start-failure guard: the count so far, and -- while the
             * routine is off for it -- how many failures and which error
             * turned it off.  Numbers and the raw error rather than a
             * sentence, so each client words it with
             * clawt_routine_turned_off_note() and none of them parses it.
             */
            if (self->routines != NULL) {
                guint off_after = 0;
                const gchar *off_error = NULL;

                json_builder_set_member_name(builder, "start_failures");
                json_builder_add_int_value(
                    builder, (gint64)clawt_routine_runner_get_start_failures(
                        self->routines, id));

                if (clawt_routine_runner_get_turned_off(self->routines, id,
                                                        &off_after,
                                                        &off_error)) {
                    json_builder_set_member_name(builder, "turned_off_after");
                    json_builder_add_int_value(builder, (gint64)off_after);

                    if (off_error != NULL) {
                        json_builder_set_member_name(builder,
                                                     "turned_off_error");
                        json_builder_add_string_value(builder, off_error);
                    }
                }
            }

            json_builder_end_object(builder);
        }

        json_builder_end_array(builder);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "routine.add") == 0 ||
        g_strcmp0(kind, "routine.update") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "id");

        if (!clawt_daemon_routine_save(self, id, payload,
                                       g_strcmp0(kind, "routine.add") == 0,
                                       &error))
            return clawt_ipc_error_new(
                request, error != NULL ? error->code : CLAWT_ERROR_FAILED,
                error != NULL ? error->message : "the routine was not saved");

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "id");
        json_builder_add_string_value(builder, id);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "routine.remove") == 0) {
        if (!clawt_daemon_routine_delete(
                self, clawt_ipc_payload_string(payload, "id"), &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        return clawt_ipc_response_new(request, NULL);
    }

    if (g_strcmp0(kind, "routine.occurrences") == 0)
        return handle_occurrences(self, request, payload);

    if (g_strcmp0(kind, "routine.upcoming") == 0)
        return handle_upcoming(self, request, payload);

    if (g_strcmp0(kind, "routine.run") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "id");
        const gchar *task_id;

        if (self->routines == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                       "this daemon has no scheduler");

        task_id = clawt_routine_runner_run_now(self->routines, id, &error);

        if (task_id == NULL)
            return clawt_ipc_error_new(request, error->code, error->message);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "task");
        json_builder_add_string_value(builder, task_id);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "routine.history") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "id");
        gint64 limit = clawt_ipc_payload_int(payload, "limit", 0);
        JsonNode *history;

        if (self->routines == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                       "this daemon has no scheduler");

        if (id == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "routine.history needs an id");

        history = clawt_routine_runner_history(
            self->routines, id, limit > 0 ? (guint)limit : 0);

        if (history == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       "the check history could not be read");

        /*
         * "No checks yet" is about a routine there is.  One removed since
         * keeps its history until it is pruned, and that is still shown.
         */
        if (clawt_config_get_routine(self->config, id) == NULL &&
            json_array_get_length(json_object_get_array_member(
                json_node_get_object(history), "checks")) == 0) {
            json_node_unref(history);
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no routine called that");
        }

        return clawt_ipc_response_new(request, history);
    }

    /*
     * Evaluates once.  Never calls the run function, never writes the
     * edge, and the reply's fired is false.  `when` overrides the
     * routine's tree; `agent` overrides the routine's agent.
     */
    if (g_strcmp0(kind, "routine.test") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "id");
        const gchar *agent = clawt_ipc_payload_string(payload, "agent");
        JsonNode *when = NULL;
        ClawtIpcPending *pending;

        if (self->routines == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                       "this daemon has no scheduler");

        if (payload != NULL && json_object_has_member(payload, "when"))
            when = json_object_get_member(payload, "when");

        /*
         * Answered later.  A leaf can wait on a command for its whole
         * timeout, and this handler runs on the daemon's main context:
         * evaluating here held every client, every agent link and the
         * routine tick for that long.  The reply is the same frame.
         */
        pending = clawt_ipc_server_defer(self->ipc_server, request);

        if (pending == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       "this request cannot be answered "
                                       "later");

        if (self->main_context != NULL)
            g_main_context_push_thread_default(self->main_context);

        clawt_routine_runner_test_async(self->routines, id, when, agent, NULL,
                                        on_routine_test_answered, pending);

        if (self->main_context != NULL)
            g_main_context_pop_thread_default(self->main_context);

        return NULL;
    }

    *handled = FALSE;
    return NULL;
}
