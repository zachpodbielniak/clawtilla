/*
 * clawt-connector-relay.h - Using a credential without holding it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The reason the broker is worth building at all.
 *
 * An `mcp` integration's environment is resolved into the agent's
 * `.mcp.json`, which is fine for a key somebody chose to give it and not
 * fine for an OAuth grant on their Google account: the agent can read
 * that file, and anything it reads can end up quoted into a message or
 * an exported transcript.  So a connector's `.mcp.json` entry names
 * `clawtilla connector relay <name>` and carries no secret at all.  The
 * relay reads the credential from a 0600 file, starts the real server
 * with it, and copies MCP back and forth in between.
 *
 * What that is worth depends on where the agent runs, and it is worth
 * saying plainly rather than overstating.  For a container or VM agent
 * the boundary is real: the token file and the relay are on the host and
 * the agent cannot reach either.  For an unconfined host agent it
 * prevents the credential being leaked by accident -- which is the
 * failure that actually happens -- but not one that goes looking, since
 * it runs as the same user.  Confinement is what makes it airtight;
 * this makes it airtight *there* and much harder to spill everywhere
 * else.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <libsoup/soup.h>

#include "integration/clawt-connector.h"
#include "integration/clawt-integration.h"
#include "mcp/clawt-mcp-relay.h"

G_BEGIN_DECLS

/**
 * ClawtConnectorPlan: (skip)
 * @argv: (array zero-terminated=1) (nullable): a stdio server to start
 * @url: (nullable): an HTTP server to forward to
 * @envp: (array zero-terminated=1) (nullable): what to add to the
 *   server's environment, which is where the credential goes
 * @credential_var: (nullable): the variable in @envp that is the credential
 * @header_name: (nullable): the header the credential goes in instead
 * @header_value: (nullable): its value, already formatted
 * @permitted: (array zero-terminated=1) (nullable): the only tools the
 *   agent may use, or %NULL for all of them
 * @name: the connector's integration name, for what the agent is told
 * @accounts: whether the agent holds several accounts on this service,
 *   so this one's tools are renamed for it
 * @account_prefix: (nullable): the account's slug, or %NULL when
 *   @accounts is set and two labels collide -- every call is refused
 * @account_siblings: (array zero-terminated=1) (nullable): every slug on
 *   the service, for a refusal to name
 * @account_conflict: (nullable): why the labels collide
 * @unauthorized: (nullable): told when a remote server answers 401, so
 *   the daemon can offer a sign-in
 * @unauthorized_data: data for @unauthorized
 * @results: (nullable): the result budget, owned by the plan; filled by
 *   the caller, which knows the agent and its state directory
 * @apps: (nullable): MCP apps, owned by the plan; set only when the
 *   connector shows its apps in chat
 * @gateway: (nullable): the integration broker answering for this
 *   connector -- "AnythingMCP", "Jentic One" -- so a refusal it sends is
 *   named as its, never as clawtilla's
 * @credential_info: (nullable): the catalogue entry that formats the
 *   credential, owned by the plan; set with @credential_binding when the
 *   credential is read again before each request
 * @credential_binding: (nullable): the binding the credential is for
 * @credential_dir: (nullable): where the daemon keeps credentials
 * @connect_timeout_ms: how long an HTTP request may take to be under way,
 *   0 for the default
 * @reply_timeout_ms: how long an HTTP server may then say nothing, 0 for
 *   the default; far longer, because it may be doing the work
 * @notice_timeout_ms: the same for what is not the client's request -- a
 *   notification, the bridge's own messages -- 0 for the default
 * @gone_timeout_ms: how long the unanswered requests of a client that has
 *   closed still have, and an approval still being waited for, 0 for the
 *   default
 *
 * Everything needed to reach one connector's tools, worked out before
 * anything is started.
 *
 * Separated from the running so it can be asserted on without a token, a
 * provider or a subprocess -- and the assertion that matters is a
 * negative one: that the credential appears in @envp or @header_value
 * and nowhere in @argv.  An argument vector is visible in the process
 * table to every process on the machine, so a credential that reached it
 * would be readable by exactly the thing this file exists to keep it
 * from.  That is not visible by reading the code that builds the argv;
 * it is visible by looking for the value in the result.
 *
 * Exactly one of @argv and @url is set.  A @url plan may carry no
 * credential at all (@header_value %NULL): a remote server that has not
 * been signed in to yet still lists its tools to some clients, and its
 * 401 is what tells the operator a sign-in is wanted.
 *
 * The account fields are filled by the caller, which is the one that
 * knows every connector the agent holds;
 * clawt_connector_account_prefix() decides them.
 *
 * Deliberately not introspectable.  Its entire purpose is to hold a live
 * credential in this process's memory for as long as a server is
 * running, and handing that to a language binding -- where its lifetime
 * would belong to somebody else's garbage collector -- is the opposite
 * of what the rest of this file is for.
 */
/**
 * ClawtConnectorUnauthorized: (skip)
 * @name: the connector
 * @challenge: (nullable): the 401's `WWW-Authenticate` header
 * @sent_credential: whether the refused request carried a credential
 * @user_data: the plan's @unauthorized_data
 *
 * Told when a remote tool server refuses a request with a 401.
 */
typedef void (*ClawtConnectorUnauthorized)(const gchar *name,
                                           const gchar *challenge,
                                           gboolean     sent_credential,
                                           gpointer     user_data);

typedef struct {
    GStrv   argv;
    gchar  *url;
    GStrv   envp;
    gchar  *credential_var;
    gchar  *header_name;
    gchar  *header_value;
    GStrv   permitted;

    gchar   *name;
    gboolean accounts;
    gchar   *account_prefix;
    GStrv    account_siblings;
    gchar   *account_conflict;

    ClawtConnectorUnauthorized unauthorized;
    gpointer                   unauthorized_data;

    ClawtMcpResults           *results;
    ClawtMcpApps              *apps;
    gchar   *gateway;

    /* the rehearsal this relay serves (VENTURE #148), or %NULL */
    gchar   *rehearsal_id;

    /*
     * Repository allowlist (VENTURE #222).  %NULL or an empty list means
     * the grant was not narrowed by repository, and the relay's gate is
     * the caller's gate exactly.  @provider is the catalogue id the
     * allowlist is classified against.  The two gate fields remember the
     * caller's gate while a repos gate is wrapped in front of it; the
     * plan is not shared across relays.
     */
    GStrv              repos;
    gchar             *provider;
    ClawtMcpRelayGate  repos_inner;
    gpointer           repos_inner_data;

    ClawtConnectorInfo      *credential_info;
    ClawtIntegrationBinding *credential_binding;
    gchar                   *credential_dir;

    guint                    connect_timeout_ms;
    guint                    reply_timeout_ms;
    guint                    notice_timeout_ms;
    guint                    gone_timeout_ms;
} ClawtConnectorPlan;

/**
 * clawt_connector_resolve_command:
 * @command: a bare name or path, from a connector's `server_command`
 * @error: (out) (optional): return location for a #GError
 *
 * Where a connector's own tool server actually is, checked in the same
 * order and reported the same way `sibling_binary_path()` resolves
 * clawtilla's own CLI: beside the running binary, then the install
 * location, then `PATH`.
 *
 * An already-absolute or explicitly relative @command (one containing a
 * directory separator) is trusted as written and only checked for
 * existing.  A bare name that resolves nowhere is refused naming all
 * three places that were tried, rather than left to fail later as a
 * bare "No such file or directory" from the subprocess that tried to
 * start it -- which points at nothing an operator can act on.
 *
 * Returns: (transfer full) (nullable): an executable path, or %NULL if
 *   @command is nowhere to be found
 */
gchar *clawt_connector_resolve_command(const gchar *command, GError **error);

/**
 * clawt_connector_apply_writes:
 * @binding: a `connector` integration
 *
 * The binding's `apply_writes`, read the one way every caller reads it:
 * a missing or unknown spelling is %CLAWT_APPLY_WRITES_OFF, so a typo
 * never lets an agent's writes through unreviewed.
 *
 * Returns: the level
 */
ClawtApplyWrites
clawt_connector_apply_writes(ClawtIntegrationBinding *binding);

/**
 * clawt_connector_venturectl_has_low_risk:
 * @command: a path to `venturectl`, or a bare name to resolve
 *
 * Whether that `venturectl` understands `--apply-writes=low-risk`
 * (VENTURE 0.10.0 and later), read from its `--help`.  Remembered per
 * path, size and modification time, so asking again is cheap and an
 * upgrade is noticed.
 *
 * Returns: %TRUE when it does; %FALSE when it does not, or cannot be
 *   found or run
 */
gboolean
clawt_connector_venturectl_has_low_risk(const gchar *command);

/**
 * clawt_connector_venture_apply_writes:
 * @binding: a `venture` `connector` integration
 *
 * The level that actually reaches the server: the binding's
 * `apply_writes`, except that `low_risk` against a `venturectl` too old
 * to classify writes is %CLAWT_APPLY_WRITES_OFF -- never
 * %CLAWT_APPLY_WRITES_ALL, so an old server only ever asks more often.
 *
 * Returns: the effective level
 */
ClawtApplyWrites
clawt_connector_venture_apply_writes(ClawtIntegrationBinding *binding);

/**
 * clawt_connector_plan_new: (skip)
 * @info: the connector from the catalogue
 * @binding: the integration as this agent has it
 * @credential: (nullable): the secret, already loaded from its file;
 *   %NULL only for a server reached by URL that nobody has signed in to
 * @error: (out) (optional): return location for a #GError
 *
 * Works out how to reach @info's tools with @credential.
 *
 * The server comes from the integration when it names one and from the
 * catalogue otherwise, so a connector for a service with a well-known
 * server is a provider and a client id and nothing else.
 *
 * Returns: (transfer full) (nullable): the plan, or %NULL on error
 */
ClawtConnectorPlan *
clawt_connector_plan_new(const ClawtConnectorInfo *info,
                         ClawtIntegrationBinding  *binding,
                         const gchar              *credential,
                         GError                  **error);

/**
 * clawt_connector_plan_for_name: (skip)
 * @config: the fleet's configuration
 * @name: a connector's name, as `clawtilla connector add` gave it
 * @out_binding: (out) (optional) (transfer full): the connector's binding
 * @error: (out) (optional): return location for a #GError
 *
 * Works out how to reach connector @name with its stored credential:
 * the configured instance, its provider in the catalogue, and the token
 * file where the daemon keeps it now.  The relay (`clawtilla connector
 * relay`) and the daemon's own calls (the office's character generator)
 * both come through here, so they reach the same server the same way.
 * A server reached by URL that nobody has signed in to yet still has a
 * plan, with no credential; its 401 is what asks for the sign-in.
 * A credential issued for a different server than the one @name is now
 * configured for counts as none.
 *
 * The plan for a remote server reads its credential again before each
 * request, so a relay that outlives a renewal sends the renewed one and
 * one that outlives a revocation sends none.
 *
 * Returns: (transfer full) (nullable): the plan, or %NULL on error
 */
ClawtConnectorPlan *clawt_connector_plan_for_name(ClawtConfig              *config,
                                                  const gchar              *name,
                                                  ClawtIntegrationBinding **out_binding,
                                                  GError                  **error);

/**
 * clawt_connector_plan_free: (skip)
 * @self: (transfer full) (nullable): a plan
 *
 * Frees a plan, wiping the credential wherever it was placed.
 */
void clawt_connector_plan_free(ClawtConnectorPlan *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtConnectorPlan, clawt_connector_plan_free)

/**
 * clawt_connector_relay_run: (skip)
 * @plan: what to reach and how
 *
 * Relays MCP between this process's stdio and @plan's server until
 * either end closes.
 *
 * Returns: the exit status for the process
 */
gint clawt_connector_relay_run(ClawtConnectorPlan *plan);

/**
 * clawt_connector_relay_run_gated: (skip)
 * @plan: what to run
 * @gate: (scope call) (nullable): asked once per tool call -- the agent's
 *   action rules, from the CLI
 * @gate_data: data for @gate
 *
 * As clawt_connector_relay_run(), asking @gate about every call, over
 * stdio and over HTTP alike.
 *
 * Returns: the exit status for the process
 */
gint clawt_connector_relay_run_gated(ClawtConnectorPlan *plan,
                                     ClawtMcpRelayGate   gate,
                                     gpointer            gate_data);

/**
 * clawt_connector_relay_run_full: (skip)
 * @plan: what to run
 * @gate: (scope call) (nullable): asked once per tool call, naming the
 *   tool that would run -- never the directory in front of it
 * @gate_data: data for @gate
 * @directory: (nullable): counts the server's tools, and presents a big
 *   one as three tools that search, describe and call the rest
 *
 * As clawt_connector_relay_run_gated(), with the directory in the path.
 *
 * Returns: the exit status for the process
 */
gint clawt_connector_relay_run_full(ClawtConnectorPlan *plan,
                                    ClawtMcpRelayGate   gate,
                                    gpointer            gate_data,
                                    ClawtMcpDirectory  *directory);

/**
 * clawt_connector_relay_run_http_on: (skip)
 * @plan: an HTTP plan (@plan's url set)
 * @gate: (scope call) (nullable): asked once per tool call
 * @gate_data: data for @gate
 * @directory: (nullable): the tool directory, as for
 *   clawt_connector_relay_run_full()
 * @session: the session requests go out on
 * @in: the client's messages, one per line
 * @out: where the answers are written, one per line
 *
 * The HTTP bridge on streams and a session the caller supplies, with the
 * policy clawt_connector_relay_run_full() builds from @plan.  The relay
 * process uses stdin, stdout and a session of its own; this is for
 * tests, which point @session's `remote-connectable` at a server on a
 * unix socket so a successful reply runs the whole forwarding path with
 * no network.  Runs a loop on the thread-default context until @in ends and
 * everything asked is answered: run it off the thread whose context serves
 * the server, with the context @session was made under pushed.
 *
 * Returns: the exit status the relay process would have
 */
gint clawt_connector_relay_run_http_on(ClawtConnectorPlan *plan,
                                       ClawtMcpRelayGate   gate,
                                       gpointer            gate_data,
                                       ClawtMcpDirectory  *directory,
                                       SoupSession        *session,
                                       GInputStream       *in,
                                       GOutputStream      *out);

/**
 * clawt_connector_relay_body_text:
 * @body: (nullable): a reply body as libsoup read it
 *
 * The body as a string, whole.  Its own function so the copy can be
 * tested without a socket: the one it replaced read the length before
 * the call that sets it, and every successful reply from every remote
 * connector arrived empty.
 *
 * Returns: (transfer full): the text, empty for a %NULL @body
 */
gchar *clawt_connector_relay_body_text(GBytes *body);

/**
 * clawt_connector_relay_failure_reply:
 * @line: the request the relay was forwarding
 * @text: what to tell the agent
 *
 * The answer to a request whose server could not be reached or refused
 * it with something that is not JSON-RPC: a failed tool result for a
 * `tools/call`, a JSON-RPC error for anything else, carrying @line's id.
 * Without one the client waits for ever on an id nothing will answer.
 *
 * Returns: (transfer full) (nullable): the reply, or %NULL when @line is
 *   a notification or not JSON-RPC at all
 */
gchar *clawt_connector_relay_failure_reply(const gchar *line,
                                           const gchar *text);

/**
 * clawt_connector_directory_new:
 * @config: the fleet's configuration
 * @binding: the connector, as this agent has it
 * @agent_id: (nullable): the agent the relay serves
 *
 * The directory for one connector relay, from the connector's
 * `directory`, the fleet's `connectors.directory_min_tools` and
 * `connectors.directory_min_chars`, and whether the agent's CLI searches
 * tools by itself (clawt_mcp_directory_cli_searches_tools()).
 *
 * Always returns one, even for `never`: a directory that may not present
 * itself still counts what goes past, which is how the Connectors page
 * learns a server's size.
 *
 * Returns: (transfer full): the directory
 */
ClawtMcpDirectory *clawt_connector_directory_new(ClawtConfig             *config,
                                                 ClawtIntegrationBinding *binding,
                                                 const gchar             *agent_id);

/**
 * clawt_connector_repos_admit: (skip)
 * @provider: (nullable): the catalogue id (`github`, `gitlab`, `gitea`,
 *   `forgejo`)
 * @repos: (array zero-terminated=1) (nullable): the grant's `repos:`
 *   allowlist; %NULL or empty means the allowlist is not set
 * @tool: (nullable): the tool about to be called, after the account
 *   prefix has been removed
 * @arguments: (nullable): that call's arguments
 * @refusal: (out) (transfer full) (nullable): the sentence told to the
 *   agent when the answer is no; names the allowlist
 *
 * Whether this call may run under a repository allowlist.
 *
 * Pure in-memory matching against @repos, which the caller already
 * loaded.  No file, socket, forge or DNS lookup: a numeric project id
 * matches only an allowlist entry that is that exact id.  Unset, the
 * answer is yes and @refusal is left alone, so a grant with no `repos:`
 * behaves as it did before the key existed.
 *
 * Returns: %TRUE if the call may go on to the action-rule gate
 */
gboolean clawt_connector_repos_admit(const gchar *provider,
                                     GStrv        repos,
                                     const gchar *tool,
                                     JsonObject  *arguments,
                                     gchar      **refusal);

/**
 * clawt_connector_repos_catalogue_ok: (skip)
 *
 * Whether each forge pack's tool table names every tool once.  The
 * catalogue test calls this; the relay does not.
 *
 * Returns: %TRUE when the tables are well formed
 */
gboolean clawt_connector_repos_catalogue_ok(void);

/**
 * clawt_connector_relay_policy_from_plan: (skip)
 * @plan: the plan
 * @gate: (nullable): the action-rule gate, asked only after `repos:`
 *   has allowed the call
 * @gate_data: data for @gate
 * @directory: (nullable): the tool directory
 * @policy: (out): the policy both transports apply
 *
 * The policy clawt_connector_relay_run_full() installs.  Exposed so a
 * test can drive one call through it without a subprocess.  When @plan
 * has a repository allowlist, @policy's gate is the allowlist and @gate
 * is reached only for a call the allowlist allows.  Otherwise @policy's
 * gate is @gate itself.
 */
void clawt_connector_relay_policy_from_plan(ClawtConnectorPlan  *plan,
                                            ClawtMcpRelayGate    gate,
                                            gpointer             gate_data,
                                            ClawtMcpDirectory   *directory,
                                            ClawtMcpRelayPolicy *policy);

G_END_DECLS
