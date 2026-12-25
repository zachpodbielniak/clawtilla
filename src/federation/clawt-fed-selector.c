/*
 * clawt-fed-selector.c - One grammar for naming peers and agents
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "federation/clawt-fed-selector.h"

#include <string.h>

typedef enum {
    SUBJECT_PEER,
    SUBJECT_AGENT
} Subject;

/*
 * Who is believed about a peer's name and owner.  SHOWN takes them as they
 * stand.  Under PROVEN a term that rests on the other fleet's word fails,
 * negated or not, so what matches matches whatever the truth is.  Under
 * CONFIRMED an unconfirmed name is no name: a plain term fails and a
 * negated one holds.
 */
typedef enum {
    BELIEVE_SHOWN,
    BELIEVE_PROVEN,
    BELIEVE_CONFIRMED
} Belief;

typedef struct {
    const gchar  *agent_id;
    const gchar  *team;
    gchar       **tags;
} AgentFacts;

static gboolean
glob_matches(
    const gchar *pattern,
    const gchar *value
){
    g_autofree gchar *p = NULL;
    g_autofree gchar *v = NULL;

    if (value == NULL)
        return FALSE;
    p = g_utf8_casefold(pattern, -1);
    v = g_utf8_casefold(value, -1);
    return g_pattern_match_simple(p, v);
}

static const gchar *
peer_string(
    JsonObject  *peer,
    const gchar *name
){
    JsonNode *node;

    if (peer == NULL)
        return NULL;
    node = json_object_get_member(peer, name);
    if (node == NULL || !JSON_NODE_HOLDS_VALUE(node)
        || json_node_get_value_type(node) != G_TYPE_STRING)
        return NULL;
    return json_node_get_string(node);
}

static gboolean
peer_confirmed(
    JsonObject  *peer,
    const gchar *name
){
    JsonNode *node = peer != NULL ? json_object_get_member(peer, name) : NULL;

    return node != NULL && JSON_NODE_HOLDS_VALUE(node)
        && json_node_get_value_type(node) == G_TYPE_BOOLEAN
        && json_node_get_boolean(node);
}

/*
 * `name:`.  Once the operator has named the fleet, by alias or by label,
 * only what they named it counts, and it is known.  @out_known is FALSE
 * while every name it has is its own word.
 */
static gboolean
name_matches(
    const gchar *pattern,
    JsonObject  *peer,
    Belief       belief,
    gboolean    *out_known
){
    gboolean alias = peer_confirmed(peer, "alias_confirmed");
    gboolean label = peer_confirmed(peer, "label_confirmed");

    *out_known = alias || label;
    if (belief == BELIEVE_SHOWN)
        return glob_matches(pattern, peer_string(peer, "alias"))
            || glob_matches(pattern, peer_string(peer, "label"));
    return (alias && glob_matches(pattern, peer_string(peer, "alias")))
        || (label && glob_matches(pattern, peer_string(peer, "label")));
}

static gboolean
peer_has_tag(
    JsonObject  *peer,
    const gchar *tag
){
    JsonNode *node;
    JsonArray *tags;
    guint i;

    if (peer == NULL)
        return FALSE;
    node = json_object_get_member(peer, "tags");
    if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node))
        return FALSE;
    tags = json_node_get_array(node);
    for (i = 0; tags != NULL && i < json_array_get_length(tags); i++) {
        JsonNode *item = json_array_get_element(tags, i);
        if (JSON_NODE_HOLDS_VALUE(item)
            && json_node_get_value_type(item) == G_TYPE_STRING
            && g_ascii_strcasecmp(json_node_get_string(item), tag) == 0)
            return TRUE;
    }
    return FALSE;
}

/*
 * One term, with its `!` already stripped.  Returns FALSE and sets
 * @error for a term that is not well formed; otherwise sets @out, and
 * @out_known to whether it rests on anything but the peer's own word.
 */
static gboolean
term_eval(
    Subject           subject,
    const gchar      *term,
    JsonObject       *peer,
    const AgentFacts *agent,
    Belief            belief,
    gboolean         *out,
    gboolean         *out_known,
    GError          **error
){
    const gchar *colon;
    g_autofree gchar *key = NULL;
    const gchar *value;

    *out = FALSE;
    *out_known = TRUE;
    if (*term == '\0') {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "empty term");
        return FALSE;
    }
    if (strcmp(term, "*") == 0) {
        *out = TRUE;
        return TRUE;
    }

    colon = strchr(term, ':');
    if (colon == NULL) {
        if (subject == SUBJECT_PEER) {
            if (g_ascii_strcasecmp(term, "online") == 0) {
                const gchar *h = peer_string(peer, "health");
                *out = g_strcmp0(h, "live") == 0 || g_strcmp0(h, "degraded") == 0;
                return TRUE;
            }
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "\"%s\": a peer term is key:value (name, tier, owner, "
                        "tag, health), `online` or `*`", term);
            return FALSE;
        }
        /* A bare word names an agent id, glob allowed. */
        *out = agent != NULL && glob_matches(term, agent->agent_id);
        return TRUE;
    }

    key = g_ascii_strdown(term, colon - term);
    value = colon + 1;
    if (*value == '\0') {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "\"%s\" has no value after the colon", term);
        return FALSE;
    }

    if (subject == SUBJECT_AGENT) {
        if (strcmp(key, "team") == 0) {
            *out = agent != NULL && agent->team != NULL
                && glob_matches(value, agent->team);
            return TRUE;
        }
        if (strcmp(key, "tag") == 0) {
            guint i;
            for (i = 0; agent != NULL && agent->tags != NULL && agent->tags[i] != NULL; i++)
                if (g_ascii_strcasecmp(agent->tags[i], value) == 0)
                    *out = TRUE;
            return TRUE;
        }
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "\"%s\": an agent term is an id, team:NAME, tag:TAG or `*`",
                    term);
        return FALSE;
    }

    if (strcmp(key, "name") == 0) {
        *out = name_matches(value, peer, belief, out_known);
        return TRUE;
    }
    if (strcmp(key, "owner") == 0) {
        *out_known = peer_confirmed(peer, "owner_confirmed");
        *out = (belief == BELIEVE_SHOWN || *out_known)
            && glob_matches(value, peer_string(peer, "owner"));
        return TRUE;
    }
    if (strcmp(key, "tag") == 0) {
        *out = peer_has_tag(peer, value);
        return TRUE;
    }
    if (strcmp(key, "tier") == 0) {
        ClawtFedTier tier;
        if (!clawt_fed_tier_from_nick(value, &tier)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "\"%s\": the tiers are owned, trusted, limited and "
                        "untrusted", term);
            return FALSE;
        }
        *out = g_strcmp0(peer_string(peer, "tier"), clawt_fed_tier_nick(tier)) == 0;
        return TRUE;
    }
    if (strcmp(key, "health") == 0) {
        ClawtFedHealth health;
        if (!clawt_fed_health_from_nick(value, &health)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "\"%s\" names no link state", term);
            return FALSE;
        }
        *out = g_strcmp0(peer_string(peer, "health"), clawt_fed_health_nick(health)) == 0;
        return TRUE;
    }
    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                "\"%s\": unknown key \"%s\" (name, tier, owner, tag, health)",
                term, key);
    return FALSE;
}

/* Alternatives by `,`, each a conjunction by `+` of possibly negated terms. */
static gboolean
selector_eval(
    Subject           subject,
    const gchar      *selector,
    JsonObject       *peer,
    const AgentFacts *agent,
    Belief            belief,
    gboolean         *out,
    GError          **error
){
    g_auto(GStrv) alternatives = NULL;
    gboolean any = FALSE;
    guint i;

    *out = FALSE;
    if (selector == NULL || *selector == '\0') {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "empty selector");
        return FALSE;
    }
    alternatives = g_strsplit(selector, ",", -1);
    for (i = 0; alternatives[i] != NULL; i++) {
        g_auto(GStrv) terms = NULL;
        gboolean all = TRUE;
        guint j;

        g_strstrip(alternatives[i]);
        terms = g_strsplit(alternatives[i], "+", -1);
        for (j = 0; terms[j] != NULL; j++) {
            const gchar *term = g_strstrip(terms[j]);
            gboolean negate = FALSE;
            gboolean hit;
            gboolean known;

            if (*term == '!') {
                negate = TRUE;
                term++;
            }
            if (!term_eval(subject, term, peer, agent, belief, &hit, &known, error))
                return FALSE;
            if (negate)
                hit = !hit;
            /* After the `!`: not knowing who it is, is not knowing who it is not. */
            if (!known && belief == BELIEVE_PROVEN)
                hit = FALSE;
            if (!hit)
                all = FALSE;
        }
        if (all)
            any = TRUE;
    }
    *out = any;
    return TRUE;
}

gboolean
clawt_fed_selector_check(
    const gchar  *selector,
    GError      **error
){
    gboolean ignored;

    return selector_eval(SUBJECT_PEER, selector, NULL, NULL, BELIEVE_SHOWN, &ignored, error);
}

gboolean
clawt_fed_selector_matches(
    const gchar *selector,
    JsonObject  *peer
){
    gboolean hit = FALSE;

    if (!selector_eval(SUBJECT_PEER, selector, peer, NULL, BELIEVE_SHOWN, &hit, NULL))
        return FALSE;
    return hit;
}

ClawtFedMatch
clawt_fed_selector_judge(
    const gchar *selector,
    JsonObject  *peer
){
    gboolean hit = FALSE;

    if (!selector_eval(SUBJECT_PEER, selector, peer, NULL, BELIEVE_PROVEN, &hit, NULL))
        return CLAWT_FED_MATCH_NONE;
    if (hit)
        return CLAWT_FED_MATCH_CERTAIN;
    /*
     * By what it says, or by what is left when its word is not taken at
     * all: `!owner:friend` is still about a stranger that calls itself one.
     */
    if (selector_eval(SUBJECT_PEER, selector, peer, NULL, BELIEVE_SHOWN, &hit, NULL) && hit)
        return CLAWT_FED_MATCH_CLAIMED;
    if (selector_eval(SUBJECT_PEER, selector, peer, NULL, BELIEVE_CONFIRMED, &hit, NULL) && hit)
        return CLAWT_FED_MATCH_CLAIMED;
    return CLAWT_FED_MATCH_NONE;
}

gboolean
clawt_fed_agent_selector_check(
    const gchar  *selector,
    GError      **error
){
    AgentFacts none = { "", NULL, NULL };
    gboolean ignored;

    return selector_eval(SUBJECT_AGENT, selector, NULL, &none, BELIEVE_SHOWN, &ignored, error);
}

gboolean
clawt_fed_agent_selector_matches(
    const gchar *selector,
    const gchar *agent_id,
    const gchar *team,
    gchar      **tags
){
    AgentFacts facts;
    gboolean hit = FALSE;

    facts.agent_id = agent_id;
    facts.team = team;
    facts.tags = tags;
    if (!selector_eval(SUBJECT_AGENT, selector, NULL, &facts, BELIEVE_SHOWN, &hit, NULL))
        return FALSE;
    return hit;
}

gchar *
clawt_fed_agent_selector_rename_agent(
    const gchar *selector,
    const gchar *from,
    const gchar *to
){
    /* What separates one bare term from the next. */
    static const gchar *const between = ",+! \t";
    g_autoptr(GString) out = g_string_new(NULL);
    gboolean changed = FALSE;
    const gchar *p = selector;

    g_return_val_if_fail(from != NULL && to != NULL, NULL);

    while (p != NULL && *p != '\0') {
        gsize gap = strspn(p, between);
        gsize length;
        g_autofree gchar *term = NULL;

        g_string_append_len(out, p, (gssize)gap);
        p += gap;
        length = strcspn(p, between);
        term = g_strndup(p, length);
        p += length;

        /* As it is matched: whatever case it was typed in. */
        if (length > 0 && g_ascii_strcasecmp(term, from) == 0) {
            g_string_append(out, to);
            changed = TRUE;
        } else {
            g_string_append(out, term);
        }
    }

    return changed ? g_string_free(g_steal_pointer(&out), FALSE) : NULL;
}

gchar *
clawt_fed_rule_rename_agent(
    const gchar *rule,
    const gchar *from,
    const gchar *to
){
    g_autoptr(GString) out = NULL;
    g_auto(GStrv) fields = NULL;
    gboolean changed = FALSE;
    const gchar *split;
    guint i;

    /* Split where clawt_fed_grant_resolve() splits it. */
    split = rule != NULL ? strstr(rule, ": ") : NULL;
    if (split == NULL)
        return NULL;

    out = g_string_new_len(rule, split + 2 - rule);
    fields = g_strsplit(split + 2, ";", -1);
    for (i = 0; fields[i] != NULL; i++) {
        const gchar *value = strchr(fields[i], '=');
        g_autofree gchar *name = NULL;
        g_autofree gchar *renamed = NULL;

        if (i > 0)
            g_string_append_c(out, ';');
        if (value != NULL) {
            name = g_strstrip(g_strndup(fields[i], value - fields[i]));
            if (g_ascii_strcasecmp(name, "agents") == 0)
                renamed = clawt_fed_agent_selector_rename_agent(value + 1,
                                                                from, to);
        }
        if (renamed == NULL) {
            g_string_append(out, fields[i]);
            continue;
        }
        g_string_append_len(out, fields[i], value + 1 - fields[i]);
        g_string_append(out, renamed);
        changed = TRUE;
    }

    return changed ? g_string_free(g_steal_pointer(&out), FALSE) : NULL;
}

gboolean
clawt_fed_rule_names(
    const gchar *rule,
    const gchar *id,
    gboolean     team
){
    g_auto(GStrv) fields = NULL;
    const gchar *split;
    guint i;
    guint t;

    g_return_val_if_fail(id != NULL, FALSE);

    split = rule != NULL ? strstr(rule, ": ") : NULL;
    if (split == NULL)
        return FALSE;

    fields = g_strsplit(split + 2, ";", -1);
    for (i = 0; fields[i] != NULL; i++) {
        const gchar *value = strchr(fields[i], '=');
        g_autofree gchar *name = NULL;
        g_auto(GStrv) terms = NULL;

        if (value == NULL)
            continue;
        name = g_strstrip(g_strndup(fields[i], value - fields[i]));
        if (g_ascii_strcasecmp(name, "agents") != 0)
            continue;

        terms = g_strsplit_set(value + 1, ",+! \t", -1);
        for (t = 0; terms[t] != NULL; t++) {
            const gchar *term = terms[t];

            if (team && g_ascii_strncasecmp(term, "team:", 5) == 0)
                term += 5;
            else if (team || strchr(term, ':') != NULL)
                continue;
            if (*term != '\0' && strcmp(term, "*") != 0 &&
                glob_matches(term, id))
                return TRUE;
        }
    }

    return FALSE;
}
