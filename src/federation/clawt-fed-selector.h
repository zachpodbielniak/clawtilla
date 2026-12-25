/*
 * clawt-fed-selector.h - One grammar for naming peers and agents
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * `federation.rules`, the sidebar's filter, `clawtilla federation list
 * --filter` and an agent's `federation_reach` all say "these peers" or
 * "these agents".  They say it one way, so a rule and a filter that look
 * the same match the same things.
 *
 * A peer selector is terms joined by `+` (all must match), with `,`
 * between alternatives (any may match):
 *
 *   *               every peer
 *   name:GLOB       the alias or the label
 *   tier:TIER       owned, trusted, limited, untrusted
 *   owner:GLOB      the owner's display name
 *   tag:TAG         carries this tag
 *   health:HEALTH   live, offline, ...
 *   online          live or degraded
 *   !TERM           not TERM
 *
 * e.g. `tag:client-acme`, `tier:trusted+online`, `owner:alice*,tag:lab`.
 *
 * An agent selector names our own agents: `*`, an id glob, `team:NAME`,
 * `tag:TAG` (a tag on the agent's team), with `!` and `+` as above.
 *
 * Globs are g_pattern_match_simple(): `*` and `?`.  Matching is
 * case-insensitive, like every other name a person types here.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * clawt_fed_selector_check:
 * @selector: a peer selector
 * @error: (out) (optional): return location for a #GError
 *
 * Refuses an empty term, an unknown key and an unknown tier or health,
 * naming the term -- a typo in a rule must not quietly match nothing.
 *
 * Returns: %TRUE if @selector is well formed
 */
gboolean clawt_fed_selector_check(const gchar  *selector,
                                  GError      **error);

/**
 * clawt_fed_selector_matches:
 * @selector: a peer selector
 * @peer: the peer: `alias`, `label`, `tier`, `owner`, `tags` (array of
 *   strings) and `health`, each optional
 *
 * A malformed selector matches nothing.  The names are compared as they
 * are shown, whoever wrote them, so this is for a listing's filter; what
 * decides a permission asks clawt_fed_selector_judge().
 *
 * Returns: %TRUE if @peer matches
 */
gboolean clawt_fed_selector_matches(const gchar *selector,
                                    JsonObject  *peer);

/**
 * ClawtFedMatch:
 * @CLAWT_FED_MATCH_NONE: it does not match
 * @CLAWT_FED_MATCH_CLAIMED: whether it matches rests on a name or an
 *   owner that only the other fleet has given
 * @CLAWT_FED_MATCH_CERTAIN: it matches by what this fleet's operator set
 *
 * How far a selector's match can be relied on.
 *
 * Since: 0.106.0
 */
typedef enum {
    CLAWT_FED_MATCH_NONE = 0,
    CLAWT_FED_MATCH_CLAIMED,
    CLAWT_FED_MATCH_CERTAIN
} ClawtFedMatch;

/**
 * clawt_fed_selector_judge:
 * @selector: a peer selector
 * @peer: the peer, as clawt_fed_selector_matches() takes it, with
 *   `alias_confirmed`, `label_confirmed` and `owner_confirmed` (booleans;
 *   absent is not confirmed)
 *
 * What a permission may rest on.  `owner:` and `name:` are unknown until
 * the operator has said who the fleet is, in a negated term as in a plain
 * one: a fleet can no more talk its way out of `!owner:x` than into
 * `owner:x`.
 *
 * Returns: a #ClawtFedMatch; %CLAWT_FED_MATCH_NONE for a malformed
 *   selector
 *
 * Since: 0.106.0
 */
ClawtFedMatch clawt_fed_selector_judge(const gchar *selector,
                                       JsonObject  *peer);

/**
 * clawt_fed_agent_selector_check:
 * @selector: an agent selector
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE if @selector is well formed
 */
gboolean clawt_fed_agent_selector_check(const gchar  *selector,
                                        GError      **error);

/**
 * clawt_fed_agent_selector_matches:
 * @selector: an agent selector
 * @agent_id: the agent
 * @team: (nullable): its team
 * @tags: (array zero-terminated=1) (nullable): its team's tags
 *
 * Returns: %TRUE if the agent matches
 */
gboolean clawt_fed_agent_selector_matches(const gchar *selector,
                                          const gchar *agent_id,
                                          const gchar *team,
                                          gchar      **tags);

/**
 * clawt_fed_agent_selector_rename_agent:
 * @selector: one agent selector, or several with commas between them
 * @from: the agent's old id
 * @to: its new id
 *
 * @selector with every bare term that is exactly @from naming @to.  A
 * glob is left alone: it says which names it is for, and the agent has a
 * new one.
 *
 * Returns: (transfer full) (nullable): the new selector, or %NULL when
 *   @selector does not name @from
 *
 * Since: 0.104.0
 */
gchar *clawt_fed_agent_selector_rename_agent(const gchar *selector,
                                             const gchar *from,
                                             const gchar *to);

/**
 * clawt_fed_rule_rename_agent:
 * @rule: a `federation.rules` entry, `SELECTOR: field=value; field=value`
 * @from: the agent's old id
 * @to: its new id
 *
 * @rule with its `agents` field renamed as
 * clawt_fed_agent_selector_rename_agent() does.  The rule's own selector
 * names other fleets, never an agent, and is left alone.
 *
 * Returns: (transfer full) (nullable): the new rule, or %NULL when @rule
 *   does not name @from
 *
 * Since: 0.104.0
 */
gchar *clawt_fed_rule_rename_agent(const gchar *rule,
                                   const gchar *from,
                                   const gchar *to);

/**
 * clawt_fed_rule_names:
 * @rule: a `federation.rules` entry, `SELECTOR: field=value; field=value`
 * @id: an agent's id, or a team's
 * @team: whether @id is a team's
 *
 * Whether a term of @rule's `agents` field is for @id, a glob that takes it
 * in and a `!` that keeps it out among them.  `*` is for everybody, and so
 * names nobody.
 *
 * Returns: %TRUE when it does
 *
 * Since: 0.106.0
 */
gboolean clawt_fed_rule_names(const gchar *rule, const gchar *id,
                              gboolean team);

G_END_DECLS
