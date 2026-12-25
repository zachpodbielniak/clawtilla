/*
 * clawt-mcp-relay.h - stdio MCP, with a tool filter in the middle
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An AI CLI is given MCP servers by naming a command in `.mcp.json`, and
 * it speaks to that command over stdin and stdout.  That leaves room for
 * something in the middle, and clawtilla has two reasons to want one.
 *
 * The first is that a grant clawtilla makes is not a grant the server
 * knows about.  gnome-desktop-mcp offers every tool it has to whoever
 * connects; so does most of what is on the other end of one of these.  A
 * bare pass-through would hand an observe-only agent the ability to type
 * and click, which is precisely the silent widening of a grant this
 * codebase refuses everywhere else.  So the relay reads the JSON-RPC
 * going past: it removes tools the agent may not use from `tools/list`,
 * and answers a call to one of them with an error rather than forwarding
 * it.
 *
 * The second is credentials.  A connector's token belongs to the server
 * process and nowhere else -- not in the agent's `.mcp.json`, not in its
 * environment, not in the process table.  Handing it to the child here
 * is the only place it exists outside the file clawtilla wrote it to.
 *
 * Everything else is copied through untouched.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>
#include <json-glib/json-glib.h>

#include "mcp/clawt-mcp-directory.h"
#include "mcp/clawt-mcp-result.h"
#include "mcp/clawt-mcp-app.h"

G_BEGIN_DECLS

/**
 * clawt_mcp_relay_run:
 * @argv: (array zero-terminated=1): the command that reaches the guest's
 *   MCP server
 * @envp: (array zero-terminated=1) (nullable): `NAME=value` pairs added
 *   to the server's environment, which is where a brokered credential goes
 * @permitted: (array zero-terminated=1) (nullable): the tools this agent
 *   may use; %NULL permits none
 *
 * Runs the relay until either end closes, filtering as it goes.
 *
 * Returns: the exit status for the process
 */
gint clawt_mcp_relay_run(GStrv argv, GStrv envp, GStrv permitted,
                         const gchar *hint);

/**
 * ClawtMcpRelayGate: (skip)
 * @tool: the tool about to be called
 * @arguments: (nullable): the call's arguments, for a gate that records
 *   what was asked as well as deciding whether it may happen
 * @refusal: (out) (transfer full) (nullable): what to tell the agent
 *   instead, when the answer is no
 * @user_data: whatever was handed to clawt_mcp_relay_run_gated()
 *
 * A second opinion, asked per call, on a tool the agent is otherwise
 * allowed.
 *
 * The permitted list answers "may this agent ever do this", which is
 * fixed for the life of the relay. This answers "may it do it right
 * now", which is not: somebody can take the screen while the relay is
 * running, and the relay has no way to hear about it.
 *
 * **It must fail open.** A gate that cannot reach whoever knows the
 * answer has to allow the call. This is cooperation between an operator
 * and their own agent, not a boundary against a hostile one -- nothing
 * here confines a program or protects a secret -- and a daemon hiccup
 * that bricked every desktop tool mid-turn would cost far more than the
 * race it prevented. Every real permission gate in clawtilla fails
 * closed; this is not one of them, and the difference is the point.
 *
 * One that waits for a person watches g_cancellable_get_current(): the
 * relay cancels it once the client has been gone for long enough that no
 * answer can matter, and the gate then returns, whatever it answers.
 *
 * Returns: %TRUE if the call may go through
 */
typedef gboolean (*ClawtMcpRelayGate)(const gchar  *tool,
                                      JsonObject   *arguments,
                                      gchar       **refusal,
                                      gpointer      user_data);

/**
 * clawt_mcp_relay_run_gated:
 * @argv: (array zero-terminated=1): the server to run
 * @envp: (array zero-terminated=1) (nullable): added to its environment
 * @permitted: (array zero-terminated=1) (nullable): the tools this agent
 *   may use
 * @hint: (nullable): one sentence on why, for a refusal from @permitted
 * @gate: (scope call) (nullable): asked once per permitted tool call
 * @gate_data: data for @gate
 *
 * The relay, with a per-call gate in front of it.
 *
 * Returns: the exit status for the process
 */
gint clawt_mcp_relay_run_gated(GStrv              argv,
                               GStrv              envp,
                               GStrv              permitted,
                               const gchar       *hint,
                               ClawtMcpRelayGate  gate,
                               gpointer           gate_data);

/**
 * clawt_mcp_relay_run_unfiltered_gated:
 * @argv: (array zero-terminated=1): the server to run
 * @envp: (array zero-terminated=1) (nullable): added to its environment
 * @gate: (scope call) (nullable): asked once per tool call
 * @gate_data: data for @gate
 *
 * The unfiltered relay with a per-call gate: every tool is listed, and
 * each call is still asked about -- what an action rule on a connector
 * nobody narrowed needs.
 *
 * Returns: the exit status for the process
 */
gint clawt_mcp_relay_run_unfiltered_gated(GStrv              argv,
                                          GStrv              envp,
                                          ClawtMcpRelayGate  gate,
                                          gpointer           gate_data);

/**
 * clawt_mcp_relay_call_arguments:
 * @line: one JSON-RPC message
 *
 * The arguments of a `tools/call`, for the gate.
 *
 * Returns: (transfer full) (nullable): the arguments object, or %NULL
 *   when @line is not a call or carries none
 */
JsonObject *clawt_mcp_relay_call_arguments(const gchar *line);

/**
 * clawt_mcp_relay_call_name:
 * @line: one JSON-RPC message from the agent's MCP client
 *
 * The tool a `tools/call` message names, or %NULL for anything else.
 *
 * Exposed because a gate has to know what it is being asked about, and
 * a second JSON parse in the caller would be a second answer to "is
 * this a tool call" -- which would differ on a notification, the shape
 * that has no id and therefore no way to be refused.
 *
 * Returns: (transfer full) (nullable): the tool name
 */
gchar *clawt_mcp_relay_call_name(const gchar *line);

/**
 * clawt_mcp_relay_build_refusal:
 * @line: the `tools/call` message being refused
 * @message: what to tell the agent
 *
 * A JSON-RPC error carrying the caller's own id.
 *
 * Returns: (transfer full) (nullable): the reply, or %NULL when @line is
 *   a notification and there is nothing to answer into
 */
gchar *clawt_mcp_relay_build_refusal(const gchar *line,
                                     const gchar *message);

/**
 * CLAWT_MCP_RELAY_STUB_MARK:
 *
 * The key a rehearsal's stub carries in its result's `_meta`, set to
 * true (security review of VENTURE #148).  Only the relay sets it: a
 * rehearsal's relay removes it from every answer the server sends, so a
 * server cannot make a real answer read as a stub, and the daemon tells
 * a stub from a call that ran by this key and not by the answer's text.
 */
#define CLAWT_MCP_RELAY_STUB_MARK "clawtilla/rehearsal-stub"

/**
 * clawt_mcp_relay_build_stub:
 * @line: a `tools/call` request
 * @tool: the tool it calls, as the server names it
 * @label: what the call would have done
 * @rehearsal_id: (nullable): the rehearsal it was made in
 *
 * A rehearsal's answer to a call it does not make (VENTURE #148): a
 * successful `tools/call` result whose text is the call as it would have
 * been sent, marked `"rehearsal": true`, and a sentence telling the
 * model to carry on as if it had succeeded.  Its `_meta` carries
 * %CLAWT_MCP_RELAY_STUB_MARK.
 *
 * Returns: (transfer full) (nullable): the response, or %NULL for a
 *   notification, which takes none
 */
gchar *clawt_mcp_relay_build_stub(const gchar *line,
                                  const gchar *tool,
                                  const gchar *label,
                                  const gchar *rehearsal_id);


/**
 * clawt_mcp_relay_run_unfiltered:
 * @argv: (array zero-terminated=1): the server to run
 * @envp: (array zero-terminated=1) (nullable): `NAME=value` pairs added to
 *   its environment
 *
 * Runs the relay passing every message through untouched.
 *
 * Wanted when the relay is there for the credential rather than for the
 * grant -- a connector with no tool list restricts nothing, and it needs
 * saying out loud: clawt_mcp_relay_run() with a %NULL @permitted allows
 * *no* tool, which is the right default for a grant and precisely the
 * wrong one here.  An agent handed an empty tool list looks exactly like
 * an agent whose server failed to start.
 *
 * Returns: the exit status for the process
 */
gint clawt_mcp_relay_run_unfiltered(GStrv argv, GStrv envp);

/**
 * clawt_mcp_relay_filter_outbound:
 * @line: one JSON-RPC message from the agent's MCP client
 * @permitted: (array zero-terminated=1) (nullable): the tools it may use
 * @hint: (nullable): one sentence on why, in the words of whoever imposed
 *   the restriction
 * @refusal: (out) (transfer full) (nullable): a JSON-RPC error to answer
 *   with instead, when the call is refused and expects an answer
 *
 * Decides whether a message may be forwarded to the guest.
 *
 * Separated from the plumbing so the policy can be asserted on without a
 * VM, an SSH connection or a GNOME session -- which is otherwise the only
 * way to find out that a refused tool was being forwarded.
 *
 * A line that is not one readable JSON object is refused too, with a
 * JSON-RPC parse error (a blank line is dropped with no answer): the
 * server on the other side may read it differently, and a call it finds
 * there would have passed no check at all.
 *
 * Returns: %TRUE if @line should be sent on
 */
gboolean clawt_mcp_relay_filter_outbound(const gchar  *line,
                                         GStrv         permitted,
                                         const gchar  *hint,
                                         gchar       **refusal);

/**
 * clawt_mcp_relay_filter_inbound:
 * @line: one JSON-RPC message from the guest's MCP server
 * @permitted: (array zero-terminated=1) (nullable): the tools the agent
 *   may use
 *
 * Removes tools the agent may not use from a `tools/list` result.
 *
 * A tool that is refused when called but still advertised is worse than
 * one that is absent: the agent plans around it, calls it, and has to work
 * out from an error that it never had it.
 *
 * Returns: (transfer full): the message to pass on, which is @line
 *   unchanged when there was nothing to remove
 */
gchar *clawt_mcp_relay_filter_inbound(const gchar *line,
                                          GStrv        permitted);

/**
 * ClawtMcpRelayPolicy: (skip)
 * @permitted: (array zero-terminated=1) (nullable): the tools the agent
 *   may use, when @filter is set; %NULL then permits none
 * @filter: whether @permitted applies at all -- %FALSE for a connector
 *   nobody narrowed, which offers every tool
 * @hint: (nullable): one sentence on why, for a refusal from @permitted
 * @gate: (nullable): asked once per tool call that is otherwise allowed
 * @gate_data: data for @gate
 * @directory: (nullable): presents a big server as three tools
 * @accounts: whether this server is one of several accounts the agent
 *   holds on one service, so its tools carry the account's prefix
 * @account_prefix: (nullable): that prefix, or %NULL when @accounts is
 *   set and two accounts' labels collide -- every call is then refused
 * @account_siblings: (array zero-terminated=1) (nullable): every prefix
 *   on the service, for a refusal to name
 * @account_conflict: (nullable): why the labels collide
 * @results: (nullable): the result budget -- a tool call's answer past
 *   it is trimmed and kept whole for clawtilla_mcp_result_query
 * @apps: (nullable): MCP apps, when the connector shows them in chat
 * @rehearsal_id: (nullable): the rehearsal this relay serves (VENTURE
 *   #148).  Set, every tool call clawt_mcp_tools_relay_outward_label()
 *   calls outward is answered here with a synthetic success and never
 *   reaches the server -- judged in this process, with nobody to ask,
 *   so it cannot fail open the way @gate must
 * @credential: (nullable): the variable a stdio server is given its secret
 *   in.  What the server leaves in a session of its own ends with the
 *   relay when it still has that secret, and is left alone otherwise
 * @gone_timeout_ms: how long a stdio server that owes an answer, or a gate
 *   still asking, has once the client has closed; 0 for
 *   %CLAWT_MCP_RELAY_GONE_BUSY_SECONDS
 *
 * Everything the relay decides about a message, in one place, so the
 * stdio relay and the HTTP bridge decide it the same way.
 *
 * The HTTP bridge used to filter by @permitted and skip @gate entirely,
 * so an action rule on a connector reached over HTTP was never asked;
 * two copies of "what happens to a tool call" had drifted.  There is one
 * now, and both transports call it.
 */
typedef struct {
    GStrv              permitted;
    gboolean           filter;
    const gchar       *hint;
    ClawtMcpRelayGate  gate;
    gpointer           gate_data;
    ClawtMcpDirectory *directory;
    gboolean           accounts;
    const gchar       *account_prefix;
    GStrv              account_siblings;
    const gchar       *account_conflict;
    ClawtMcpResults   *results;
    ClawtMcpApps      *apps;
    const gchar       *rehearsal_id;
    const gchar       *credential;
    guint              gone_timeout_ms;
} ClawtMcpRelayPolicy;

/**
 * clawt_mcp_relay_policy_outbound: (skip)
 * @policy: what to enforce
 * @line: one JSON-RPC message from the agent's MCP client
 * @to_server: (out) (transfer full) (nullable): what to send the server
 * @to_client: (out) (transfer full) (nullable): what to answer the client
 *   with instead
 *
 * Decides what becomes of a message on its way to the server.
 *
 * In order: the account prefix comes off (several accounts on one
 * service; the directory's own three tools already carry it); the
 * directory answers its own search and describe and turns
 * its call into a call of the inner tool; the permitted list is checked
 * against *that*, and so is the gate.  An action rule, an approval card
 * or a refusal therefore always names the tool that would run, never the
 * directory in front of it.  Then apps, last, because they judge the
 * server's own tool names: `initialize` advertises the extension, and a
 * call of a tool that belongs to an app's view is refused.  What goes to
 * the server is noted by the result budget, so the answer to a tool call
 * can be told apart.  Whenever any of that applies, a batch and a line
 * that is not one readable JSON object are refused before anything else
 * (VENTURE #739).  Both outs %NULL means the message is dropped -- a
 * refused notification, which has nothing to answer into.
 */
void clawt_mcp_relay_policy_outbound(const ClawtMcpRelayPolicy  *policy,
                                     const gchar                *line,
                                     gchar                     **to_server,
                                     gchar                     **to_client);

/**
 * clawt_mcp_relay_policy_inbound: (skip)
 * @policy: what to enforce
 * @line: one JSON-RPC message from the server
 * @to_client: (out) (transfer full) (nullable): what to send the client
 * @to_server: (out) (transfer full) (nullable): a request of the relay's
 *   own for the server -- the next page of a tool list the directory is
 *   gathering
 *
 * Decides what becomes of a message on its way to the client.  Apps
 * first, because a view is handed the whole result and the relay's own
 * `resources/read` answer stops here; then the result budget, which trims
 * a tool call's answer and keeps the whole of it; then the permitted
 * list, then the directory, so the directory is built from exactly the
 * tools the list allows; the account prefix last.
 *
 * One message.  A transport hands what it read to
 * clawt_mcp_relay_policy_receive(), which takes a batch apart and drops
 * answers nobody asked for; a batch that comes here is dropped whole.
 */
void clawt_mcp_relay_policy_inbound(const ClawtMcpRelayPolicy  *policy,
                                    const gchar                *line,
                                    gchar                     **to_client,
                                    gchar                     **to_server);

/**
 * clawt_mcp_relay_run_policy: (skip)
 * @argv: (array zero-terminated=1): the server to run
 * @envp: (array zero-terminated=1) (nullable): added to its environment
 * @policy: what to enforce
 *
 * The relay, deciding every message through @policy.
 *
 * Returns: the exit status for the process
 */
gint clawt_mcp_relay_run_policy(GStrv                      argv,
                                GStrv                      envp,
                                const ClawtMcpRelayPolicy *policy);

/**
 * clawt_mcp_relay_request_id: (skip)
 * @line: one JSON-RPC message
 *
 * The id @line expects an answer under, as text.  A string id and the
 * number it spells are the same one: some servers answer `"id":"1"` to
 * `"id":1`.
 *
 * Returns: (transfer full) (nullable): the id, or %NULL when nothing is
 *   owed for @line -- a notification, or an answer to the server
 */
gchar *clawt_mcp_relay_request_id(const gchar *line);

/**
 * clawt_mcp_relay_cancelled_id: (skip)
 * @line: one JSON-RPC message, no newline
 *
 * The request a `notifications/cancelled` names, spelled as
 * clawt_mcp_relay_request_id() spells the request's own id.
 *
 * Returns: (transfer full) (nullable): the id, or %NULL when @line is no
 *   cancellation
 */
gchar *clawt_mcp_relay_cancelled_id(const gchar *line);

/**
 * clawt_mcp_relay_line_answers: (skip)
 * @line: one message from the server, or a batch of them
 * @id: from clawt_mcp_relay_request_id()
 *
 * Whether @line is the result or the error of the request @id.
 *
 * Returns: %TRUE when the request is answered by it
 */
gboolean clawt_mcp_relay_line_answers(const gchar *line, const gchar *id);

/**
 * clawt_mcp_relay_oversized_line: (skip)
 * @policy: what is being enforced
 * @oversized: what a #ClawtMcpReader saw of a message too big to hold
 *
 * The line to hand the client instead of a message too big to hold: the
 * budget's reply when there is one, the bare reply otherwise.  It is
 * clawtilla's own and within the budget, so it goes on through
 * clawt_mcp_relay_policy_inbound_own().
 *
 * Returns: (transfer full) (nullable): one JSON-RPC line, or %NULL when
 *   the message had no id to answer
 */
gchar *clawt_mcp_relay_oversized_line(const ClawtMcpRelayPolicy *policy,
                                      const ClawtMcpOversized   *oversized);

/**
 * clawt_mcp_relay_policy_inbound_own: (skip)
 * @policy: what to enforce
 * @line: from clawt_mcp_relay_oversized_line()
 * @to_client: (out) (transfer full) (nullable): what to send the client
 * @to_server: (out) (transfer full) (nullable): a request of the relay's
 *   own for the server
 *
 * As clawt_mcp_relay_policy_inbound(), without the result budget.  The
 * line is already the budget's answer: budgeted again, its two notes
 * count against it, the head is held as though it were the whole result,
 * and the real size and id are escaped as something the server wrote.
 */
void clawt_mcp_relay_policy_inbound_own(const ClawtMcpRelayPolicy  *policy,
                                        const gchar                *line,
                                        gchar                     **to_client,
                                        gchar                     **to_server);

/**
 * CLAWT_MCP_RELAY_GONE_BUSY_SECONDS: (skip)
 *
 * How long a server that still owes an answer has for it once the client
 * has closed its end, whichever way the server is reached.
 */
#define CLAWT_MCP_RELAY_GONE_BUSY_SECONDS 120

/**
 * ClawtMcpRelayAskedFunc: (skip)
 * @id: an id, spelled as clawt_mcp_relay_request_id() spells it
 * @user_data: the caller's
 *
 * Whether a request with @id is with the server and unanswered.  Asked
 * once for each answer, which from here has been given.
 *
 * Returns: %TRUE when it is
 */
typedef gboolean (*ClawtMcpRelayAskedFunc)(const gchar *id,
                                           gpointer     user_data);

/**
 * ClawtMcpRelayJudgedFunc: (skip)
 * @to_client: (nullable): what to send the client
 * @to_server: (nullable): a request of the relay's own for the server
 * @user_data: the caller's
 *
 * Takes what is left of one message from the server.
 */
typedef void (*ClawtMcpRelayJudgedFunc)(const gchar *to_client,
                                        const gchar *to_server,
                                        gpointer     user_data);

/**
 * clawt_mcp_relay_policy_receive: (skip)
 * @policy: what to enforce
 * @line: one line from the server
 * @own: whether it came from clawt_mcp_relay_oversized_line()
 * @asked: which answers are wanted
 * @judged: takes what is left
 * @user_data: for both
 *
 * Everything that is decided about a line from the server, for either
 * transport.  A batch is taken apart and each member judged as
 * clawt_mcp_relay_policy_inbound() judges one message, and an answer to
 * something nobody asked is dropped.  @judged may be called many times or
 * not at all.
 */
void clawt_mcp_relay_policy_receive(const ClawtMcpRelayPolicy *policy,
                                    const gchar               *line,
                                    gboolean                   own,
                                    ClawtMcpRelayAskedFunc     asked,
                                    ClawtMcpRelayJudgedFunc    judged,
                                    gpointer                   user_data);

/**
 * clawt_mcp_relay_held_past_end: (skip)
 * @began: when a line was given to clawt_mcp_relay_policy_outbound()
 * @ended: when the client closed its end, or 0
 *
 * Whether the policy held a line for so long after the client had gone
 * that it must not be sent any more: a person was asked, and nobody is
 * left to be told what came of it.  Both times are monotonic.
 *
 * Returns: %TRUE when it is too late
 */
gboolean clawt_mcp_relay_held_past_end(gint64 began, gint64 ended);

/**
 * clawt_mcp_relay_gone_reply: (skip)
 * @line: a line clawt_mcp_relay_held_past_end() was true of
 *
 * Returns: (transfer full) (nullable): what is said of it, or %NULL when
 *   it wants no answer
 */
gchar *clawt_mcp_relay_gone_reply(const gchar *line);

G_END_DECLS
