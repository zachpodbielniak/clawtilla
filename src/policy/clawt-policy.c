/*
 * clawt-policy.c - Action rules: what an agent may do without asking
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Rules are strings, MATCH=MODE, in a list: the order of one list is the
 * whole answer, and a list of strings is something both clients and the
 * CLI already edit. The values are checked against the enums' own
 * nicknames, never a list kept here.
 */

#include "clawtilla.h"
#include "policy/clawt-policy.h"

#include <errno.h>
#include <math.h>
#include <string.h>
#include <libreclaw.h>

gboolean
clawt_policy_parse_rule(const gchar      *rule,
                        gchar           **out_match,
                        ClawtPolicyMode  *out_mode,
                        GError          **error)
{
    const gchar *equals;
    g_autofree gchar *match = NULL;
    g_autofree gchar *mode_text = NULL;
    gint mode = 0;

    if (rule == NULL || (equals = strchr(rule, '=')) == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not a rule: write MATCH=MODE, such as exec=ask",
                    rule != NULL ? rule : "");
        return FALSE;
    }

    match = g_strstrip(g_strndup(rule, (gsize)(equals - rule)));
    mode_text = g_strstrip(g_strdup(equals + 1));

    if (*match == '\0') {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' matches nothing: name an action class or a tool", rule);
        return FALSE;
    }

    if (!clawt_enum_from_nick(CLAWT_TYPE_POLICY_MODE, mode_text, &mode)) {
        g_autofree gchar *allowed = clawt_enum_nick_list(CLAWT_TYPE_POLICY_MODE);

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s': '%s' is not a mode; it takes one of %s",
                    rule, mode_text, allowed);
        return FALSE;
    }

    if (out_match != NULL)
        *out_match = g_steal_pointer(&match);
    if (out_mode != NULL)
        *out_mode = (ClawtPolicyMode)mode;
    return TRUE;
}

gboolean
clawt_policy_validate_rules(const gchar * const *rules, GError **error)
{
    guint i;

    for (i = 0; rules != NULL && rules[i] != NULL; i++)
        if (!clawt_policy_parse_rule(rules[i], NULL, NULL, error))
            return FALSE;

    return TRUE;
}

/* A class nickname matches its class; anything else is a glob on the tool. */
static gboolean
rule_matches(const gchar *match, const gchar *tool, ClawtActionClass action)
{
    gint klass = 0;

    if (clawt_enum_from_nick(CLAWT_TYPE_ACTION_CLASS, match, &klass))
        return (ClawtActionClass)klass == action;

    return tool != NULL && g_pattern_match_simple(match, tool);
}

/* The answer of @agent's own rules. */
static ClawtPolicyMode
own_mode_for(ClawtAgentConfig  *agent,
             const gchar       *tool,
             ClawtActionClass   action,
             gchar            **out_rule)
{
    g_auto(GStrv) rules = NULL;
    guint i;

    if (out_rule != NULL)
        *out_rule = NULL;
    if (agent == NULL)
        return CLAWT_POLICY_ALLOW;

    /*
     * Ahead of every rule of the agent's own (VENTURE #431): a confined
     * agent's CLI was started without these tools, so a call to one is
     * the CLI's own flags failing, and no `Bash=allow` may answer it.
     */
    if (clawt_policy_tool_is_confined(agent, tool)) {
        if (out_rule != NULL)
            *out_rule = g_strdup("computer.confine_tools");
        return CLAWT_POLICY_DENY;
    }

    rules = clawt_agent_config_get_string_list(agent, "policy.rules");

    for (i = 0; rules != NULL && rules[i] != NULL; i++) {
        g_autofree gchar *match = NULL;
        ClawtPolicyMode mode = CLAWT_POLICY_ALLOW;

        /*
         * An unparsable rule is skipped here because validation has
         * already shadowed the agent that holds it; a shadow runs no
         * tools, so this is only ever reached for a rule a hand edit
         * broke after load -- and skipping one is safer than refusing
         * every call over a typo nobody can see from the agent's side.
         */
        if (!clawt_policy_parse_rule(rules[i], &match, &mode, NULL))
            continue;

        if (rule_matches(match, tool, action)) {
            if (out_rule != NULL)
                *out_rule = g_strdup(rules[i]);
            return mode;
        }
    }

    return CLAWT_POLICY_ALLOW;
}

/*
 * The agent @agent is a helper of, or %NULL.  Its rules hold for the helper
 * as they are now: the helper's are a copy from when it was made, and a
 * `deny` added since stopped only the parent (#1030).
 */
static ClawtAgentConfig *
parent_of(ClawtAgentConfig *agent)
{
    ClawtConfig *config = clawt_agent_config_get_config(agent);
    const gchar *parent = clawt_agent_config_get_ephemeral_string(agent,
                                                                  "parent");

    return (config != NULL && parent != NULL)
        ? clawt_config_get_agent(config, parent) : NULL;
}

ClawtPolicyMode
clawt_policy_mode_for(ClawtAgentConfig  *agent,
                      const gchar       *tool,
                      ClawtActionClass   action,
                      gchar            **out_rule)
{
    g_autofree gchar *parents_rule = NULL;
    ClawtAgentConfig *parent;
    ClawtPolicyMode mode;
    ClawtPolicyMode parents;

    mode = own_mode_for(agent, tool, action, out_rule);
    parent = (agent != NULL) ? parent_of(agent) : NULL;
    if (parent == NULL)
        return mode;

    parents = own_mode_for(parent, tool, action, &parents_rule);
    if (parents == mode || clawt_fed_policy_stricter(mode, parents) == mode)
        return mode;

    if (out_rule != NULL) {
        g_free(*out_rule);
        *out_rule = g_steal_pointer(&parents_rule);
    }
    return parents;
}

gboolean
clawt_policy_agent_has_rules(ClawtAgentConfig *agent)
{
    ClawtAgentConfig *parent;
    g_auto(GStrv) rules = NULL;

    if (agent == NULL)
        return FALSE;

    rules = clawt_agent_config_get_string_list(agent, "policy.rules");
    if (rules != NULL && rules[0] != NULL)
        return TRUE;

    parent = parent_of(agent);
    if (parent == NULL)
        return FALSE;
    g_clear_pointer(&rules, g_strfreev);
    rules = clawt_agent_config_get_string_list(parent, "policy.rules");
    return rules != NULL && rules[0] != NULL;
}

gboolean
clawt_policy_routine_is_read_only(ClawtRoutine *routine)
{
    return routine != NULL &&
           (clawt_routine_get_boolean(routine, "read_only") ||
            clawt_routine_get_boolean(routine, "proactive"));
}

/*
 * The CLI's own tools a confined agent loses.  Longer than ai-glib's
 * settings deny list on purpose: this one is matched by name in the hook
 * and the policy, where an unknown name costs nothing.
 */
static const gchar *const CONFINED_NATIVE_TOOLS[] = {
    "Bash", "BashOutput", "KillShell", "PowerShell", "Read", "Write", "Edit",
    "MultiEdit", "NotebookEdit", "Glob", "Grep", "LS", "Task", "Agent",
    "WebFetch", NULL
};

const gchar * const *
clawt_policy_confined_native_tools(void)
{
    return CONFINED_NATIVE_TOOLS;
}

gboolean
clawt_policy_tool_is_confined(ClawtAgentConfig *agent, const gchar *tool)
{
    if (agent == NULL || tool == NULL ||
        !g_strv_contains(CONFINED_NATIVE_TOOLS, tool))
        return FALSE;

    return clawt_agent_confine_tools_wanted(agent);
}

gboolean
clawt_policy_agent_needs_hook(ClawtAgentConfig *agent)
{
    ClawtConfig *fleet;
    GPtrArray *routines;
    guint i;

    if (clawt_policy_agent_has_rules(agent))
        return TRUE;

    /*
     * A confined agent: the hook is the second layer behind the CLI's own
     * flags (VENTURE #431), and refuses its shell and file tools.
     */
    if (agent != NULL && clawt_agent_confine_tools_wanted(agent))
        return TRUE;

    fleet = agent != NULL ? clawt_agent_config_get_config(agent) : NULL;

    /*
     * A federated fleet's agents may work for another fleet, and a
     * grant's cap must reach the agent's own tools too (0.69.0): which
     * turns do is only known per call, so every agent asks.
     */
    if (fleet != NULL && clawt_config_get_boolean(fleet, "federation.enabled"))
        return TRUE;

    routines = fleet != NULL ? clawt_config_get_routines(fleet) : NULL;
    for (i = 0; routines != NULL && i < routines->len; i++) {
        ClawtRoutine *routine = g_ptr_array_index(routines, i);

        if (clawt_policy_routine_is_read_only(routine) &&
            g_strcmp0(clawt_routine_get_string(routine, "agent"),
                      clawt_agent_config_get_id(agent)) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * Claude Code's own tool names. This is the one list here, because the
 * names are the CLI's and nothing in clawtilla can enumerate them; an
 * unknown name falls to EXEC, so a tool added to the CLI later is asked
 * about rather than waved through.
 */
static const struct {
    const gchar      *name;
    ClawtActionClass  action;
} NATIVE_TOOLS[] = {
    { "Read",         CLAWT_ACTION_READ },
    { "Glob",         CLAWT_ACTION_READ },
    { "Grep",         CLAWT_ACTION_READ },
    { "LS",           CLAWT_ACTION_READ },
    { "WebFetch",     CLAWT_ACTION_READ },
    { "WebSearch",    CLAWT_ACTION_READ },
    { "TodoRead",     CLAWT_ACTION_READ },
    { "TodoWrite",    CLAWT_ACTION_READ },
    { "Write",        CLAWT_ACTION_WRITE },
    { "Edit",         CLAWT_ACTION_WRITE },
    { "MultiEdit",    CLAWT_ACTION_WRITE },
    { "NotebookEdit", CLAWT_ACTION_WRITE },
    { "Bash",         CLAWT_ACTION_EXEC },
    { "Task",         CLAWT_ACTION_EXEC }
};

ClawtActionClass
clawt_policy_class_for_native_tool(const gchar *tool)
{
    gsize i;

    if (tool == NULL)
        return CLAWT_ACTION_EXEC;

    for (i = 0; i < G_N_ELEMENTS(NATIVE_TOOLS); i++)
        if (g_strcmp0(NATIVE_TOOLS[i].name, tool) == 0)
            return NATIVE_TOOLS[i].action;

    if (g_str_has_prefix(tool, "mcp__"))
        return CLAWT_ACTION_EXTERNAL;

    return CLAWT_ACTION_EXEC;
}

gboolean
clawt_policy_provider_gates_native_tools(const gchar *provider)
{
    /* Normalised as libreclaw does, since that decides which CLI runs. */
    const gchar *cli = lc_provider_type_normalize(provider, "agent");

    return g_strcmp0(cli, "claude-code") == 0 || g_strcmp0(cli, "claude-tmux") == 0;
}

gchar *
clawt_policy_native_rule(ClawtAgentConfig *agent)
{
    guint i;

    g_return_val_if_fail(agent != NULL, NULL);

    for (i = 0; i < G_N_ELEMENTS(NATIVE_TOOLS); i++) {
        g_autofree gchar *rule = NULL;

        if (clawt_policy_mode_for(agent, NATIVE_TOOLS[i].name,
                                  NATIVE_TOOLS[i].action, &rule) !=
                CLAWT_POLICY_ALLOW && rule != NULL)
            return g_steal_pointer(&rule);
    }

    return NULL;
}

gboolean
clawt_policy_native_is_clawtilla(const gchar *tool)
{
    return tool != NULL && g_str_has_prefix(tool, "mcp__clawtilla__");
}

/*
 * The tools that read this machine and nothing else.  Kept apart from
 * NATIVE_TOOLS on purpose: that table says what class a tool is, this
 * one says which of a class may be answered without the daemon, and
 * WebFetch is a read that is not on it.
 */
static const gchar *const LOCAL_READS[] = { "Read", "Glob", "Grep", "LS" };

gboolean
clawt_policy_tool_reads_locally(const gchar *tool)
{
    gsize i;

    for (i = 0; tool != NULL && i < G_N_ELEMENTS(LOCAL_READS); i++)
        if (g_strcmp0(LOCAL_READS[i], tool) == 0)
            return TRUE;

    return FALSE;
}

gboolean
clawt_policy_relay_verdict(JsonNode      *reply,
                           const GError  *error,
                           const gchar   *tool,
                           gchar        **refusal)
{
    JsonObject *result;
    JsonNode *allowed;

    if (refusal != NULL)
        *refusal = NULL;

    /*
     * The relay used to treat every failure but a timeout as "the daemon
     * is away" and let the call through.  The agent socket refuses
     * policy.check with AUTH when the turn's room is one the agent has
     * since left, so an agent removed from a room mid-turn had every
     * connector call allowed: deny and ask rules, a consultation, a
     * read-only routine and the federation cap all skipped.
     */
    if (reply == NULL || !JSON_NODE_HOLDS_OBJECT(reply) ||
        json_node_get_object(reply) == NULL) {
        if (refusal != NULL)
            *refusal = g_strdup_printf(
                "Refused: the clawtilla daemon did not say whether %s is "
                "allowed (%s).", tool != NULL ? tool : "this call",
                (error != NULL) ? error->message : "no answer");
        return FALSE;
    }

    result = json_node_get_object(reply);
    allowed = json_object_get_member(result, "allowed");

    if (allowed != NULL && JSON_NODE_HOLDS_VALUE(allowed) &&
        json_node_get_value_type(allowed) == G_TYPE_BOOLEAN &&
        json_node_get_boolean(allowed))
        return TRUE;

    if (refusal != NULL)
        *refusal = g_strdup((allowed == NULL)
            ? "Refused: the clawtilla daemon's answer did not say whether "
              "this call is allowed."
            : json_object_get_string_member_with_default(
                  result, "reason", "Refused by an action rule."));

    return FALSE;
}

gboolean
clawt_policy_agent_reads_without_daemon(ClawtAgentConfig *agent)
{
    ClawtConfig *fleet;
    gsize i;

    if (agent == NULL)
        return FALSE;

    fleet = clawt_agent_config_get_config(agent);
    if (fleet != NULL && clawt_config_get_boolean(fleet, "federation.enabled"))
        return FALSE;

    for (i = 0; i < G_N_ELEMENTS(LOCAL_READS); i++)
        if (clawt_policy_mode_for(agent, LOCAL_READS[i], CLAWT_ACTION_READ,
                                  NULL) != CLAWT_POLICY_ALLOW)
            return FALSE;

    return TRUE;
}

/* ── The policy hook's clocks ─────────────────────────────────────── */

/*
 * The order the numbers must keep, checked where they are defined rather
 * than trusted to a comment: the daemon refuses an unanswered ask (after
 * the connect and up to one tick late) before the hook's own deadline,
 * and the hook's deadline comes before Claude Code's kill.
 */
G_STATIC_ASSERT(CLAWT_POLICY_HOOK_DEADLINE_MARGIN_SECONDS >
                CLAWT_POLICY_DEFAULT_TICK_SECONDS +
                CLAWT_POLICY_HOOK_CONNECT_BUDGET_MS / 1000);
G_STATIC_ASSERT(CLAWT_POLICY_HOOK_TIMEOUT_MARGIN_SECONDS >
                CLAWT_POLICY_HOOK_DEADLINE_MARGIN_SECONDS);

gint
clawt_policy_ask_timeout_seconds(gint configured)
{
    if (configured <= 0)
        return CLAWT_POLICY_ASK_TIMEOUT_DEFAULT_SECONDS;

    return MIN(configured, G_MAXINT - CLAWT_POLICY_HOOK_TIMEOUT_MARGIN_SECONDS);
}

gint
clawt_policy_hook_deadline_seconds(gint configured)
{
    return clawt_policy_ask_timeout_seconds(configured) +
           CLAWT_POLICY_HOOK_DEADLINE_MARGIN_SECONDS;
}

gint
clawt_policy_hook_timeout_seconds(gint configured)
{
    return clawt_policy_ask_timeout_seconds(configured) +
           CLAWT_POLICY_HOOK_TIMEOUT_MARGIN_SECONDS;
}

/* ── What an approval shows ───────────────────────────────────────── */

#define REDACTED "[REDACTED]"

/*
 * How much of one value is shown, tried in turn until the whole fits: the
 * first is all there is room for, so nothing is cut that need not be.
 */
static const gsize value_caps[] = {
    CLAWT_POLICY_CALL_MAX_BYTES, 1200, 600, 200, 60
};

/* Nothing a tool takes nests this far; a text that does is not read down. */
#define DESCRIBE_MAX_DEPTH (24)

/*
 * Whether an argument called @name holds a credential, whatever its value.
 * The rule notes on a changed setting use, and the few names that are
 * credentials on their own in a request.
 */
static gboolean
argument_is_credential(const gchar *name, const gchar *value)
{
    static const gchar * const alone[] = {
        "auth", "authorization", "proxy_authorization", "bearer", "cookie",
        "set_cookie", "credential", "credentials", "pass", "pwd", "pw", NULL
    };
    static const gchar * const keys[] = {
        "api_key", "apikey", "access_key", "private_key", "secret_key",
        "signing_key", "encryption_key", NULL
    };
    g_autofree gchar *folded = NULL;
    guint i;

    while (*name == '-')
        name++;
    folded = g_ascii_strdown(name, -1);
    g_strdelimit(folded, "-", '_');

    if (g_strv_contains(alone, folded))
        return TRUE;
    if (!clawt_change_key_is_credential(folded, folded))
        return FALSE;
    if (!g_str_has_suffix(folded, "_key"))
        return TRUE;

    for (i = 0; keys[i] != NULL; i++)
        if (g_str_has_suffix(folded, keys[i]))
            return TRUE;

    /*
     * `issue_key`, `project_key`: what is being acted on, which is the
     * one thing the reader must see.  Hidden only when it looks random.
     */
    return value != NULL && strlen(value) >= 16 && strchr(value, ' ') == NULL;
}

/* @text as the inside of a JSON string, nothing in it able to redraw the rest. */
static void
append_quoted(GString *out, const gchar *text)
{
    const gchar *p;

    g_string_append_c(out, '"');

    for (p = text; *p != '\0'; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);

        switch (c) {
        case '"':  g_string_append(out, "\\\""); continue;
        case '\\': g_string_append(out, "\\\\"); continue;
        case '\n': g_string_append(out, "\\n"); continue;
        case '\r': g_string_append(out, "\\r"); continue;
        case '\t': g_string_append(out, "\\t"); continue;
        default: break;
        }

        /*
         * Controls, and the format characters: a direction override shows
         * an address backwards and a zero-width one hides in it.
         */
        if (g_unichar_iscntrl(c) || g_unichar_type(c) == G_UNICODE_FORMAT ||
            g_unichar_type(c) == G_UNICODE_LINE_SEPARATOR ||
            g_unichar_type(c) == G_UNICODE_PARAGRAPH_SEPARATOR) {
            if (c > 0xFFFF)
                g_string_append_printf(out, "\\u%04X\\u%04X",
                                       (guint)(0xD800 + ((c - 0x10000) >> 10)),
                                       (guint)(0xDC00 + ((c - 0x10000) & 0x3FF)));
            else
                g_string_append_printf(out, "\\u%04X", (guint)c);
        } else {
            g_string_append_unichar(out, c);
        }
    }

    g_string_append_c(out, '"');
}

/*
 * Whether the text of an argument called @name is for a person or a file:
 * a line of it is not a command line, so a word after `password: ` in it is
 * a password.  A name nobody listed is taken for a command, which shows
 * more.
 */
static gboolean
argument_is_prose(const gchar *name)
{
    static const gchar * const names[] = {
        "message", "text", "body", "content", "contents", "title", "subject",
        "prompt", "question", "summary", "description", "note", "notes",
        "reason", "comment", "query", "details", "header", "headers", "value",
        "old_string", "new_string", NULL
    };

    return g_strv_contains(names, name);
}

/* One way of writing a call out. */
typedef struct {
    gboolean   plain;   /* nothing is masked */
    gsize      cap;     /* the most of one value */
    GPtrArray *kinds;   /* what was masked, each once */
} Describe;

static void
append_text_value(GString *out, const gchar *text, gboolean prose,
                  const Describe *how)
{
    g_autofree gchar *head = NULL;
    g_autofree gchar *clean = NULL;
    g_autofree gchar *shown = NULL;
    gsize whole = strlen(text);

    /*
     * Redacted before it is cut, since half a key is not recognised as
     * one; and only as much of it as could be shown, since redacting a
     * file somebody is writing would hold the caller for nothing.  And
     * redacted for an approval: what could run is never hidden (#1031).
     */
    head = clawt_utf8_cap(text, 8192);
    clean = how->plain
        ? g_strdup(head)
        : clawt_redact_for_approval_kinds(head, prose, how->kinds);
    shown = clawt_utf8_cap(clean, how->cap);
    append_quoted(out, shown);

    if (strlen(shown) < strlen(clean) || strlen(head) < whole)
        g_string_append_printf(out, "[... %" G_GSIZE_FORMAT " more bytes not "
                               "shown]", (strlen(clean) - strlen(shown)) +
                               (whole - MIN(strlen(head), whole)));
}

static gboolean
holds_shell_syntax(const gchar *text)
{
    return strpbrk(text, "`;|&<>\n") != NULL || strstr(text, "$(") != NULL ||
           strstr(text, "${") != NULL;
}

static void
append_node(GString *out, JsonNode *node, gboolean secret, gboolean prose,
            const Describe *how, guint depth)
{
    if (node == NULL || JSON_NODE_HOLDS_NULL(node)) {
        g_string_append(out, "null");
        return;
    }

    if (depth > DESCRIBE_MAX_DEPTH) {
        g_string_append(out, "[... nested too deep to show]");
        return;
    }

    if (JSON_NODE_HOLDS_OBJECT(node)) {
        JsonObject *object = json_node_get_object(node);
        g_autoptr(GList) members = json_object_get_members(object);
        const gchar *named = NULL;
        GList *l;

        /* A header or a variable, as {"name": ..., "value": ...}. */
        if (json_object_has_member(object, "value")) {
            JsonNode *name = json_object_get_member(object, "name");

            if (name == NULL)
                name = json_object_get_member(object, "key");
            if (name != NULL && JSON_NODE_HOLDS_VALUE(name) &&
                json_node_get_value_type(name) == G_TYPE_STRING)
                named = json_node_get_string(name);
        }

        g_string_append_c(out, '{');
        for (l = members; l != NULL; l = l->next) {
            JsonNode *value = json_object_get_member(object, l->data);
            const gchar *text = (value != NULL && JSON_NODE_HOLDS_VALUE(value) &&
                                 json_node_get_value_type(value) == G_TYPE_STRING)
                ? json_node_get_string(value) : NULL;

            if (l != members)
                g_string_append_c(out, ',');
            append_quoted(out, l->data);
            g_string_append_c(out, ':');
            append_node(out, value,
                        secret || argument_is_credential(l->data, text) ||
                        (named != NULL && g_strcmp0(l->data, "value") == 0 &&
                         argument_is_credential(named, text)),
                        prose || argument_is_prose(l->data), how, depth + 1);

            /* No more is shown however many there are. */
            if (out->len > CLAWT_POLICY_CALL_MAX_BYTES * 8) {
                g_string_append_printf(out, ",[... %u more members]",
                                       g_list_length(l) - 1);
                break;
            }
        }
        g_string_append_c(out, '}');
        return;
    }

    if (JSON_NODE_HOLDS_ARRAY(node)) {
        JsonArray *array = json_node_get_array(node);
        gboolean next_is_secret = FALSE;
        guint i;

        g_string_append_c(out, '[');
        for (i = 0; i < json_array_get_length(array); i++) {
            JsonNode *item = json_array_get_element(array, i);
            const gchar *text = (JSON_NODE_HOLDS_VALUE(item) &&
                                 json_node_get_value_type(item) == G_TYPE_STRING)
                ? json_node_get_string(item) : NULL;

            if (i > 0)
                g_string_append_c(out, ',');
            append_node(out, item, secret || next_is_secret, prose, how,
                        depth + 1);

            /* A command line: `--password` and then its value. */
            next_is_secret = text != NULL && text[0] == '-' &&
                strpbrk(text, " =") == NULL &&
                argument_is_credential(text, NULL);

            /* No more is shown however many there are. */
            if (out->len > CLAWT_POLICY_CALL_MAX_BYTES * 8) {
                g_string_append_printf(out, ",[... %u more items]",
                                       json_array_get_length(array) - i - 1);
                break;
            }
        }
        g_string_append_c(out, ']');
        return;
    }

    /* A switch says nothing secret by itself, whatever it is called. */
    if (secret && !how->plain &&
        json_node_get_value_type(node) != G_TYPE_BOOLEAN) {
        g_string_append(out, REDACTED);
        if (!g_ptr_array_find_with_equal_func(how->kinds, "credential",
                                              g_str_equal, NULL))
            g_ptr_array_add(how->kinds, (gpointer)"credential");
        /*
         * Hidden for its name, not its shape, so nothing has looked at
         * it: somebody who approves it is told it could be more than a
         * password.
         */
        if (json_node_get_value_type(node) == G_TYPE_STRING &&
            holds_shell_syntax(json_node_get_string(node)))
            g_string_append(out, "[what is hidden holds shell syntax]");
        return;
    }

    if (json_node_get_value_type(node) == G_TYPE_STRING) {
        append_text_value(out, json_node_get_string(node), prose, how);
    } else {
        g_autofree gchar *scalar = json_to_string(node, FALSE);

        g_string_append(out, scalar);
    }
}

static gchar *
describe_call(const gchar *label, JsonObject *arguments, gboolean plain,
              GPtrArray *kinds)
{
    g_autoptr(GString) shown = g_string_new(NULL);
    g_autoptr(JsonNode) node = NULL;
    Describe how = { 0 };
    guint i;

    if (arguments == NULL || json_object_get_size(arguments) == 0)
        return g_utf8_make_valid(label, -1);

    node = json_node_init_object(json_node_alloc(), arguments);
    how.plain = plain;
    how.kinds = kinds;

    for (i = 0; i < G_N_ELEMENTS(value_caps); i++) {
        g_string_truncate(shown, 0);
        how.cap = value_caps[i];
        append_node(shown, node, FALSE, FALSE, &how, 0);
        if (shown->len <= CLAWT_POLICY_CALL_MAX_BYTES)
            break;
    }

    if (shown->len > CLAWT_POLICY_CALL_MAX_BYTES) {
        g_autofree gchar *cut = clawt_utf8_cap(shown->str,
                                               CLAWT_POLICY_CALL_MAX_BYTES);

        /* First, so it is read before a list that looks complete. */
        return g_strdup_printf("%s [cut: at least %" G_GSIZE_FORMAT " more "
                               "bytes of this call are not shown] %s [...]",
                               label, shown->len - strlen(cut), cut);
    }

    return g_strdup_printf("%s %s", label, shown->str);
}

gchar *
clawt_policy_describe_call_full(const gchar *label, JsonObject *arguments,
                                gchar **out_plain)
{
    g_autoptr(GPtrArray) kinds = g_ptr_array_new();
    g_autoptr(GString) named = NULL;
    g_autofree gchar *shown = NULL;
    gboolean could_run = FALSE;
    guint i;

    g_return_val_if_fail(label != NULL, NULL);

    if (out_plain != NULL)
        *out_plain = NULL;

    shown = describe_call(label, arguments, FALSE, kinds);
    if (kinds->len == 0)
        return g_steal_pointer(&shown);

    named = g_string_new(NULL);
    for (i = 0; i < kinds->len; i++) {
        const gchar *kind = g_ptr_array_index(kinds, i);

        if (g_strcmp0(kind, CLAWT_REDACT_COULD_RUN) == 0)
            could_run = TRUE;
        else
            g_string_append_printf(named, "%s%s", named->len > 0 ? ", " : "",
                                   kind);
    }

    if (out_plain != NULL)
        *out_plain = describe_call(label, arguments, TRUE, kinds);

    return g_strdup_printf("%s\n\n" CLAWT_POLICY_MASKED_NOTICE " %s.%s", shown,
                           named->str, could_run
                               ? " The command may run what is hidden: look at "
                                 "it before you approve." : "");
}

gchar *
clawt_policy_describe_call(const gchar *label, JsonObject *arguments)
{
    return clawt_policy_describe_call_full(label, arguments, NULL);
}

gboolean
clawt_policy_text_is_masked(const gchar *text)
{
    return text != NULL && strstr(text, REDACTED) != NULL;
}

typedef struct {
    GHashTable *objects;    /* JsonObject* -> set of its member names */
    gchar      *twice;
} MemberCheck;

static void
on_object_member(JsonParser *parser, JsonObject *object, const gchar *name,
                 gpointer user_data)
{
    MemberCheck *check = user_data;
    GHashTable *names = g_hash_table_lookup(check->objects, object);

    (void)parser;

    if (names == NULL) {
        names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        /* Held, so another object cannot turn up at this address. */
        g_hash_table_insert(check->objects, json_object_ref(object), names);
    }

    if (!g_hash_table_add(names, g_strdup(name)) && check->twice == NULL)
        check->twice = g_strdup(name);
}

/* What in @json, known to parse, is not held as it is written; or NULL. */
static const gchar *
inexact_value(const gchar *json)
{
    const gchar *p = json;
    gboolean quoted = FALSE;

    while (*p != '\0') {
        if (quoted) {
            if (*p == '\\' && p[1] != '\0') {
                if (strncmp(p, "\\u0000", 6) == 0)
                    return "a NUL inside a string";
                p += 2;
                continue;
            }
            quoted = *p != '"';
            p++;
        } else if (*p == '"') {
            quoted = TRUE;
            p++;
        } else if (*p == '-' || g_ascii_isdigit(*p)) {
            gsize length = strspn(p, "+-.0123456789eE");
            g_autofree gchar *number = g_strndup(p, length);

            errno = 0;
            if (strpbrk(number, ".eE") != NULL) {
                if (!isfinite(g_ascii_strtod(number, NULL)))
                    return "a number too large to read";
            } else {
                g_ascii_strtoll(number, NULL, 10);
                if (errno == ERANGE)
                    return "a number too large to read";
            }
            p += MAX(length, 1);
        } else {
            p++;
        }
    }

    return NULL;
}

gboolean
clawt_policy_call_is_exact(const gchar *json, GError **error)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    MemberCheck check = { 0 };
    const gchar *what;
    gboolean read;

    g_return_val_if_fail(json != NULL, FALSE);

    check.objects = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                          (GDestroyNotify)json_object_unref,
                                          (GDestroyNotify)g_hash_table_unref);
    g_signal_connect(parser, "object-member", G_CALLBACK(on_object_member),
                     &check);
    read = json_parser_load_from_data(parser, json, -1, error);
    g_hash_table_unref(check.objects);

    if (!read) {
        g_free(check.twice);
        return FALSE;
    }

    if (check.twice != NULL) {
        g_autoptr(GString) name = g_string_new(NULL);
        g_autofree gchar *head = clawt_utf8_cap(check.twice, 80);

        /* The caller's own words, in a sentence of clawtilla's. */
        append_quoted(name, head);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "it gives %s twice", name->str);
        g_free(check.twice);
        return FALSE;
    }

    what = inexact_value(json);
    if (what != NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "it holds %s", what);
        return FALSE;
    }

    return TRUE;
}
