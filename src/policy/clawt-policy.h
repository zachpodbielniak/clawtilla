/*
 * clawt-policy.h - Action rules: what an agent may do without asking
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

#include "clawt-enums.h"
#include "config/clawt-config.h"

G_BEGIN_DECLS

/**
 * clawt_policy_parse_rule:
 * @rule: one rule, `MATCH=MODE`
 * @out_match: (out) (optional) (transfer full): the match: an action class
 *   nickname or a tool-name glob
 * @out_mode: (out) (optional): the mode
 * @error: return location for why the rule is not one
 *
 * Returns: %TRUE when @rule is a rule
 */
gboolean clawt_policy_parse_rule(const gchar      *rule,
                                 gchar           **out_match,
                                 ClawtPolicyMode  *out_mode,
                                 GError          **error);

/**
 * clawt_policy_validate_rules:
 * @rules: (nullable) (array zero-terminated=1): the rules
 * @error: return location for the first rule that is not one
 *
 * Returns: %TRUE when every rule parses
 */
gboolean clawt_policy_validate_rules(const gchar * const  *rules,
                                     GError              **error);

/**
 * clawt_policy_mode_for:
 * @agent: the agent making the call
 * @tool: the tool's name as the agent called it
 * @action: what kind of thing the call does
 * @out_rule: (out) (optional) (transfer full) (nullable): the rule that
 *   decided, or %NULL when none matched
 *
 * The agent's rules (or the fleet's, when the agent has none), first match
 * wins. A rule matches when its MATCH is @action's nickname or a glob that
 * matches @tool. No match is %CLAWT_POLICY_ALLOW: rules are for what a
 * fleet wants to stop, and a fleet with none behaves as before there were
 * any.
 *
 * Returns: the mode
 */
ClawtPolicyMode clawt_policy_mode_for(ClawtAgentConfig  *agent,
                                      const gchar       *tool,
                                      ClawtActionClass   action,
                                      gchar            **out_rule);

/**
 * clawt_policy_agent_has_rules:
 * @agent: an agent
 *
 * Whether any rule applies to @agent at all -- what decides whether its
 * CLI is handed the PreToolUse hook, so an agent with no rules pays
 * nothing.
 *
 * Returns: %TRUE when the agent or the fleet has rules
 */
gboolean clawt_policy_agent_has_rules(ClawtAgentConfig *agent);

/**
 * clawt_policy_agent_needs_hook:
 * @agent: an agent
 *
 * Whether the agent's CLI must be handed the PreToolUse hook: it has
 * action rules, or a read-only routine runs on it. Either is a promise
 * about the CLI's own tools that only the hook can keep.
 *
 * Returns: %TRUE when the hook is needed
 */
gboolean clawt_policy_agent_needs_hook(ClawtAgentConfig *agent);

/**
 * clawt_policy_routine_is_read_only:
 * @routine: a routine
 *
 * Returns: %TRUE for a read-only or proactive routine
 */
gboolean clawt_policy_routine_is_read_only(ClawtRoutine *routine);

/**
 * clawt_policy_class_for_native_tool:
 * @tool: a tool name as an agent CLI reports it (Claude Code's `Bash`,
 *   `Write`, `mcp__server__tool`, ...)
 *
 * The class of one of the CLI's own tools. A name this does not know is
 * %CLAWT_ACTION_EXEC, and a third party's MCP tool %CLAWT_ACTION_EXTERNAL:
 * never read, because a guess must fall on the side that asks.
 *
 * Returns: the class
 */
ClawtActionClass clawt_policy_class_for_native_tool(const gchar *tool);

/**
 * clawt_policy_provider_gates_native_tools:
 * @provider: an agent's provider, as configured
 *
 * Whether the action rules reach the CLI's own tools on @provider: true
 * only for Claude Code and its tmux variant, which take the PreToolUse
 * hook. Every other CLI runs its own tools where nothing can intercept
 * them, and a feature that relies on refusing them must refuse itself.
 *
 * Returns: %TRUE when the CLI's own tools are gated
 */
gboolean clawt_policy_provider_gates_native_tools(const gchar *provider);

/**
 * clawt_policy_native_rule:
 * @agent: an agent
 *
 * The first rule of @agent's (or the fleet's, when it has none) that keeps
 * one of a CLI's own tools from running unasked.  What such a rule holds
 * back is loose on a CLI for which
 * clawt_policy_provider_gates_native_tools() is %FALSE.
 *
 * Returns: (transfer full) (nullable): the rule as written, or %NULL
 */
gchar *clawt_policy_native_rule(ClawtAgentConfig *agent);

/**
 * clawt_policy_native_is_clawtilla:
 * @tool: a tool name as an agent CLI reports it
 *
 * Whether @tool is one of clawtilla's own, reached through the CLI's MCP
 * client (`mcp__clawtilla__clawtilla_*`). The daemon gates those itself
 * when they arrive, so the CLI hook lets them through rather than asking
 * twice.
 *
 * Returns: %TRUE for clawtilla's own tools
 */
gboolean clawt_policy_native_is_clawtilla(const gchar *tool);

/**
 * clawt_policy_confined_native_tools:
 *
 * The CLI's own tool names `computer.confine_tools` refuses: its shell,
 * its file tools, its subagents and its web fetch.  Claude Code's
 * spelling, since only Claude Code has a hook and a settings file to
 * write them into.  The one list, read by clawt_policy_mode_for() and by
 * the settings writer, so the two layers cannot disagree.
 *
 * Returns: (transfer none) (array zero-terminated=1): the names
 *
 * Since: 0.89.0
 */
const gchar * const *clawt_policy_confined_native_tools(void);

/**
 * clawt_policy_tool_is_confined:
 * @agent: (nullable): the agent asking
 * @tool: (nullable): a tool name as the CLI reports it
 *
 * Whether @tool is one of the CLI's own that @agent may not use because
 * it has `computer.confine_tools` on.  clawt_policy_mode_for() answers
 * such a call with a refusal ahead of every rule of the agent's own.
 *
 * Returns: %TRUE when the tool is taken away from @agent
 *
 * Since: 0.89.0
 */
gboolean clawt_policy_tool_is_confined(ClawtAgentConfig *agent,
                                       const gchar      *tool);

/**
 * clawt_policy_tool_reads_locally:
 * @tool: a tool name as Claude Code reports it
 *
 * Whether @tool only reads this machine's files: Read, Glob, Grep and
 * LS.  Not WebFetch or WebSearch, which are classed as reads but reach
 * the network, and not Bash, which can do anything.
 *
 * Returns: %TRUE for a local read
 */
gboolean clawt_policy_tool_reads_locally(const gchar *tool);

/**
 * clawt_policy_agent_reads_without_daemon:
 * @agent: the agent the hook is written for
 *
 * Whether the policy hook may let @agent's local reads
 * (clawt_policy_tool_reads_locally()) run when it cannot reach the
 * daemon to ask.
 *
 * Only when the answer is already known: every one of those tools is
 * allowed by @agent's rules, so the daemon would have said yes anyway.
 * A rule that asks about or refuses any of them, or a fleet with
 * federation on -- where a linked fleet's grant can cap a turn by
 * something only the daemon knows -- keeps them failing closed.
 *
 * Returns: %TRUE when an unreachable daemon may be answered locally
 */
gboolean clawt_policy_agent_reads_without_daemon(ClawtAgentConfig *agent);

/**
 * clawt_policy_relay_verdict:
 * @reply: (nullable): the payload of the daemon's `policy.check` reply, or
 *   %NULL when the request failed
 * @error: (nullable): why the request failed, when it did
 * @tool: the tool the relay asked about, for the refusal's wording
 * @refusal: (out) (transfer full) (nullable): why the call is refused
 *
 * What a connector or desktop relay does with the daemon's answer to
 * `policy.check`, once it has reached the daemon (VENTURE #861).  Only an
 * object whose `allowed` member is a boolean %TRUE lets the call run: an
 * error frame, a dropped connection, a timeout, a reply that is not an
 * object and one with no `allowed` member all refuse, as the CLI's own
 * policy hook does.  A daemon that answered with an error is one that
 * could not judge the call, not one that was away; only a relay that
 * could not connect at all lets the call through, and that is its
 * caller's decision, not this function's.
 *
 * Returns: %TRUE when the call may run
 *
 * Since: 0.96.2
 */
gboolean clawt_policy_relay_verdict(JsonNode      *reply,
                                    const GError  *error,
                                    const gchar   *tool,
                                    gchar        **refusal);

/* ── The policy hook's clocks ─────────────────────────────────────── */

/**
 * CLAWT_POLICY_ASK_TIMEOUT_DEFAULT_SECONDS:
 *
 * How long an `ask` waits for a person when the agent's
 * `policy.ask_timeout_seconds` is unset or not positive.
 */
#define CLAWT_POLICY_ASK_TIMEOUT_DEFAULT_SECONDS (600)

/**
 * CLAWT_POLICY_DEFAULT_TICK_SECONDS:
 *
 * How often the daemon settles the decisions whose deadline has passed,
 * so the longest an unanswered `ask` can outlive its deadline.
 */
#define CLAWT_POLICY_DEFAULT_TICK_SECONDS (15)

/**
 * CLAWT_POLICY_HOOK_CONNECT_BUDGET_MS:
 *
 * How long the policy hook keeps retrying a connect that fails the way a
 * full listen backlog or a restarting daemon fails.
 */
#define CLAWT_POLICY_HOOK_CONNECT_BUDGET_MS (5000)

/**
 * CLAWT_POLICY_CALL_MAX_BYTES:
 *
 * The most of a call's arguments clawt_policy_describe_call() shows.
 */
#define CLAWT_POLICY_CALL_MAX_BYTES (2400)

/**
 * CLAWT_POLICY_MASKED_NOTICE:
 *
 * How the line begins that says something in a described call is masked;
 * the kinds follow it.
 */
#define CLAWT_POLICY_MASKED_NOTICE "A value is masked here:"

/**
 * clawt_policy_describe_call:
 * @label: what the call is, normally the tool's name
 * @arguments: (nullable): the call's arguments
 *
 * A call as the person asked to approve it is shown it: @label and the
 * arguments as JSON.  Every door that asks uses this, so what an
 * approval shows does not depend on which way the call arrived.
 *
 * The value of an argument whose name says it holds a credential, and any
 * credential inside another value, is `[REDACTED]`, and a last line says
 * so, with the kind of each: %CLAWT_POLICY_MASKED_NOTICE.  What could be a
 * program or run as one is never masked
 * (clawt_redact_for_approval_kinds()).  A long value is cut
 * where it stands, so what follows it is still shown, and the whole is
 * kept under %CLAWT_POLICY_CALL_MAX_BYTES; each cut says how much is not
 * shown.  A character that would change how the text around it is drawn
 * is written as `\\uXXXX`.
 *
 * Returns: (transfer full): the text, valid UTF-8
 */
gchar *clawt_policy_describe_call(const gchar *label,
                                  JsonObject  *arguments);

/**
 * clawt_policy_describe_call_full:
 * @label: what the call is, normally the tool's name
 * @arguments: (nullable): the call's arguments
 * @out_plain: (out) (optional) (nullable) (transfer full): the same text
 *   with nothing masked, or %NULL when nothing is
 *
 * As clawt_policy_describe_call(), with what the masked text hides.
 *
 * @out_plain holds a credential.  It is for the operator who is asked and
 * for nobody else: the daemon keeps it in memory while the ask is open and
 * hands it out by `decision.reveal`.  Never store it, log it, put it in an
 * event, or send it to a model or another agent (#1031).
 *
 * Returns: (transfer full): the text to show, valid UTF-8
 */
gchar *clawt_policy_describe_call_full(const gchar *label,
                                       JsonObject  *arguments,
                                       gchar      **out_plain);

/**
 * clawt_policy_text_is_masked:
 * @text: (nullable): a described call, or a question that holds one
 *
 * Whether something in @text is masked, so whoever draws it says so and
 * nothing but a person settles it.
 *
 * Returns: %TRUE when it is
 */
gboolean clawt_policy_text_is_masked(const gchar *text);

/**
 * clawt_policy_call_is_exact:
 * @json: a call as JSON text
 * @error: return location for what about it has more than one reading
 *
 * Whether every reader of @json reads what this one does.  A member given
 * twice, a NUL inside a string and a number this process cannot hold are
 * each read one way here and possibly another by the program the text is
 * passed on to, so an approval of what was read would not be an approval
 * of what runs.
 *
 * Returns: %TRUE when it is; %FALSE also when @json is not JSON
 */
gboolean clawt_policy_call_is_exact(const gchar  *json,
                                    GError      **error);

/**
 * CLAWT_POLICY_HOOK_DEADLINE_MARGIN_SECONDS:
 *
 * What the policy hook's own deadline adds to the ask timeout: room for
 * the connect budget and one settling tick, so an `ask` nobody answers is
 * normally refused by the daemon, with its reason, before the hook gives
 * up on its own.
 */
#define CLAWT_POLICY_HOOK_DEADLINE_MARGIN_SECONDS (30)

/**
 * CLAWT_POLICY_HOOK_TIMEOUT_MARGIN_SECONDS:
 *
 * What the `timeout` written into the Claude Code settings adds to the
 * ask timeout.  Larger than %CLAWT_POLICY_HOOK_DEADLINE_MARGIN_SECONDS,
 * so the hook always refuses before Claude Code kills it: a killed hook
 * is a failure, not a refusal, and Claude Code runs the tool after one
 * unless the hook is marked to block on failure.
 */
#define CLAWT_POLICY_HOOK_TIMEOUT_MARGIN_SECONDS (60)

/**
 * clawt_policy_ask_timeout_seconds:
 * @configured: the agent's `policy.ask_timeout_seconds`, or 0 when unset
 *
 * How long an `ask` waits for a person: @configured when it is positive,
 * %CLAWT_POLICY_ASK_TIMEOUT_DEFAULT_SECONDS otherwise.  Kept below
 * %G_MAXINT less the hook's margins, so the two numbers derived from it
 * cannot overflow.
 *
 * Returns: the ask timeout, in seconds
 */
gint clawt_policy_ask_timeout_seconds(gint configured);

/**
 * clawt_policy_hook_deadline_seconds:
 * @configured: the agent's `policy.ask_timeout_seconds`, or 0 when unset
 *
 * The policy hook's own deadline: the longest `clawtilla policy-hook` waits,
 * from its start, for the daemon to say whether a call may run before it
 * refuses the call itself.  Always below
 * clawt_policy_hook_timeout_seconds() for the same @configured.
 *
 * Returns: the deadline, in seconds
 */
gint clawt_policy_hook_deadline_seconds(gint configured);

/**
 * clawt_policy_hook_timeout_seconds:
 * @configured: the agent's `policy.ask_timeout_seconds`, or 0 when unset
 *
 * The `timeout` written into the Claude Code settings for the policy hook:
 * when Claude Code kills the hook.  Always above
 * clawt_policy_hook_deadline_seconds() for the same @configured.
 *
 * Returns: the timeout, in seconds
 */
gint clawt_policy_hook_timeout_seconds(gint configured);

G_END_DECLS
