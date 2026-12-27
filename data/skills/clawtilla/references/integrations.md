# Integrations

How an agent reaches, or is reached from, the world outside the fleet. Accounts whose credential clawtilla holds (`type: connector`) are in [connectors.md](connectors.md); Grok bots (`type: grokbot`) in [grok-and-venture.md](grok-and-venture.md). Every key: [config-keys.md](config-keys.md) (`integrations.*`, `connectors.*`, `broker.*`).

Source docs: docs/integrations.org, docs/research.org, docs/connectors.org (broker section). Code: src/integration/clawt-integration.c (the type table), src/integration/clawt-integration-field.c (the form both clients draw).

## Three directions

| Kind | Types | What it is |
|---|---|---|
| channel | `matrix`, `email`, `webhook`, `local`, `cmacs` | a person on the other end; a message arrives as a turn and costs a turn |
| tools | `mcp`, `connector`, `libresearch`, `grokbot`, `meshy`, `pixellab` | tools beside the agent's own; free until called (`meshy`/`pixellab` are paid per call: see [media-generation.md](media-generation.md)) |
| notify | `notify` | the daemon telling a person about an agent; the agent never sees it |

`clawtilla integration types` prints the table the build has. An unknown `type` disables that instance only (config from a newer clawtilla still loads).

## Where one lives

- **Inline**, inside one agent: `agents[].integrations.<type>: {enabled: true, ...}`. For a connection only that agent uses.
- **Named instance** at top level, `integrations: [{name, type, scope, ...}]`, for several agents or the fleet.

Both go through one resolver (`clawt_integration_resolve_for_agent()`); inline blocks resolve first, then instances in file order. Nothing downstream (rendered libreclaw config, `.mcp.json`, the `TOOLS.org` region, health) cares which form it came from.

### Scope

| `scope` | Reaches |
|---|---|
| `all` | every agent, including later ones |
| `selected` | ids in `agents:` plus everyone on a team in `teams:` |
| `none` | nobody; parked with settings and credentials intact |

- Omitted `scope:` means `selected` -- with no `agents:` that reaches nobody. `connector add` without `--scope` is `none`.
- An unparseable scope (`evryone`) reaches **nobody**, with a warning. Never assume a typo widened access; never assume it worked either -- read `integration list`.
- `agents:` survives switching to `all` and back.

### one_per_agent and identity_keys

Channel types are `one_per_agent`: libreclaw renders one `channels.<type>` block per agent. When an inline block and a shared instance of the same channel type both apply, the inline one wins and the instance is dropped with a warning. `libresearch`, `meshy` and `pixellab` are also one per agent. `mcp`, `connector`, `notify`, `grokbot` may repeat.

Identity keys must differ between agents sharing one instance; put them under `per_agent:`:

| Type | Must differ per agent |
|---|---|
| `matrix` | `user_id`, `access_token` |
| `email` | `username` |
| `webhook` | `port` |
| `connector` | whatever the catalogue entry declares (`venture` declares `token_file`) |
| `local` | only one agent in the whole fleet may have it |
| `mcp`, `notify`, `cmacs`, `grokbot` | nothing |

```yaml
integrations:
  - name: home
    type: matrix
    scope: selected
    agents: [researcher, scribe]
    homeserver: "https://matrix.example.org"
    per_agent:
      researcher: {user_id: "@researcher:example.org", access_token: {file: "home-researcher-matrix-token"}}
      scribe:     {user_id: "@scribe:example.org",     access_token: {file: "home-scribe-matrix-token"}}
```

`integration list` reports two agents sharing an identity key on a shared instance (empty values are not counted). Any key may be overridden per agent, not only identity ones.

## CLI (`clawtilla integration help`)

| Verb | IPC | Does |
|---|---|---|
| `types` | `integration.types` | the type table |
| `list [agent]` | `integration.list` | instances, warnings; with an agent, what it has (inline and shared) |
| `show <name>` | `integration.list` | one instance, every member |
| `add <name> <type> [key=value ...] [--agent ID]` | `integration.add` | create |
| `set <name> [--agent ID] key=value ...` | `integration.update` | change; `--agent` writes into that agent's `per_agent` |
| `scope <name> all\|none\|a,b` | `integration.update` | who gets it (a list means `selected`) |
| `rm <name>` | `integration.remove` | remove; credential files it wrote stay on disk |
| `test <name>` | `integration.notify_test` | send a test notification (ignores events and quiet hours); says so when the credential could not be read again and the older one was used |
| `matrix-flows <name> [homeserver] [--agent ID]` | `integration.matrix_flows` | the login flows that server offers |
| `matrix-login <name> <homeserver> <user> [--agent ID]` | `integration.matrix_login` | password sign-in; password read echo-off |
| `matrix-login <name> <homeserver> --flow sso\|oidc [--idp ID] [--agent ID]` | `integration.matrix_login` then `integration.matrix_login_await` | print the URL to open; the token stays on the daemon |
| `matrix-rooms <name> [--agent ID]` | `integration.matrix_rooms` | the account's joined rooms, by id and name |
| `health <agent> [integration]` | `integration.health` | connectivity checks; non-zero exit on any failure |

`key=value` follows the schema (`integrations.<key>` must exist or it is refused): lists comma-separated, and a secret key takes a **reference only** -- `token=file:PATH`, `access_token=env:NAME`, `password=command:"pass show x"`. A literal is refused. A `command:` runs beside the daemon's loop when it is needed, at most once a minute, and not for 15 s after a failure. If it cannot be read, the value that last worked is used for up to a day (the log warns); with none the request is refused. **To stop a credential's use: take its reference out of the config** -- that works for every kind, at once (with a reload when you edited the file by hand). Removing the file and then `clawtilla config reload` does too (an inbox running on it stops, and so does a device sign-in under way). A reload is not enough for `env:`, which is read from the daemon's own environment (take the reference out, or restart the daemon without the variable), nor for a deleted `pass` entry: a `command:` that exits with an error counts as a locked store, not as removed, and the old value goes on for up to a day from the reload. A running inbox whose `command:` fails runs it again after 1, 2, 5, then every 15 minutes; a reload runs it at once. An empty file is no secret; 64 KiB is the most one may be (all since 0.106.0). An empty secret field in a client means "keep what is set"; an empty number means the default (JSON null in the payload, never 0).

Health is `integration health <agent>`.

## Matrix

```bash
clawtilla integration add home matrix
clawtilla integration matrix-login home matrix.example.org researcher   # prompts for the password
clawtilla integration matrix-rooms home
clawtilla integration set home rooms='!abc:example.org,!def:example.org'
clawtilla integration scope home researcher
```

- The daemon uses the password once and never stores it; there is no `--password` flag. The access token goes to a 0600 file under `secrets.dir`; the reply carries only its path. The device appears as `clawtilla (<agent>)` on the account; sign it out there to revoke.
- `matrix-flows` lists password, SSO (one row per identity provider) and OIDC. `--flow sso` or `--flow oidc` prints a URL and does not read a password. The daemon runs the loopback redirect (`http://127.0.0.1` on a random port), checks `state`, and for OIDC checks the PKCE verifier. GTK, web and lrg list the same flows and open or print that URL. An OIDC refresh token is a sibling 0600 file and is refreshed by the daemon, off the main loop, before expiry. Neither token is logged or returned.
- `user_id` written is the server's answer (`@researcher:example.org`), not what was typed.
- Token file name: `<integration>[-<agent>]-matrix-token`, each part escaped (only `a-z 0-9 . _` kept, the rest `%XX`), so `ops`+`team-a` is `ops-team%2Da-matrix-token` and never meets `ops-team`+`a`. Plain names (`home-researcher-matrix-token`) are unchanged. An old-scheme file is not renamed at start; the next sign-in writes the escaped name and forgets the old pair unless something still names it.
- Remove (integration or agent) deletes a store-made token file only when nothing remaining names it -- compared by path, then by device and inode, so a symlinked or case-folded spelling still keeps it. Removing the agent or integration while its sign-in is being written fails that sign-in and deletes what it wrote. An existing but unreadable access file fails a new sign-in before anything is written.
- Empty `rooms` = every joined room, including future invites. `require_mention` defaults **on**.
- Bridged rooms (Discord, Signal) are just rooms.
- Channel (0.94.0, VENTURE #717): `integration add ... matrix` (CLI, GTK, web, lrg, the designer's `add_integration`) writes `backend: matrix-glib` unless the request names `backend`. Encryption stays off until `encryption: true`. An integration with no `backend` (made before 0.94.0) is unchanged and runs on libsoup. `backend=libsoup` keeps the old channel.
- matrix-glib needs `runtime.type: process` and a libreclaw built with `MATRIX_GLIB=1` (the default build; `make MATRIX_GLIB=0` leaves it out). Refused where it arrives: `integration add`/`set` that would put it on an embedded agent (only when the change newly does; names the agent, `runtime.type: process`, `backend=libsoup`; nothing saved); `agent set <id> runtime.type embedded` on an agent already on matrix-glib (the render's refusal, nothing saved); creating an embedded agent such an integration would reach, by any door (`agent create`, `clawtilla_create_agent` with `runtime.type: embedded` in `settings`; a `scope: all` integration reaches every new agent) -- the render's refusal naming the agent, nothing created (0.95.0); `fleet import` and `history restore` of a config that would leave such an agent (the render's refusal per agent, nothing saved, 0.95.0); a hand edit + `config reload` is not refused, its `refused` list names the agent; an embedded agent's render; and a process agent's start when its libreclaw binary lacks the channel (read from the file: no `matrix-forget` in it; an unreadable binary only warns).
- Encryption defaults (0.96.0, VENTURE #806): `encryption_share` defaults to `verified` (it was `all`, from before libreclaw could verify devices), `encryption_accept` to `unverified` (answered, never given commands). Both are rendered whenever the channel is matrix-glib. After the upgrade an encrypted agent writes only to devices it has verified: a person on another device sees undecryptable messages until that device is verified (a Decisions card, or `clawtilla matrix verify`). `integration set <name> encryption_share=all` keeps the old behaviour.
- Matrix tools (0.95.0, VENTURE #735; matrix-glib only): `tools_enabled` (bool, default true; named so because `tools` is the connector's list in the same flat key space) and `tools_targets` (list). Six `clawtilla_matrix_*` tools ([mcp-tools-2.md](mcp-tools-2.md) "Matrix") reach only `rooms` + `tools_targets`; files only in the agent's workspace. The user ids in the channel's `accept_invites_from` (agent `libreclaw:` passthrough, `channels.matrix`) are default targets by user id -- the operator's DM needs no `tools_targets` entry when the operator is listed there; the DM's room id is still refused (name the user). Server-name entries grant nothing. The DM the operator opened is found by user id (libreclaw 0.44.2, VENTURE #738, records a DM joined on an `is_direct` invite in `m.direct`); only on a homeserver that sends no `unsigned.prev_content` on the join does it answer `no_dm`, and then that DM's room id goes in `tools_targets`. `clawtilla integration set home tools_targets=@zach:example.org` / `clawtilla integration set home --agent scribe tools_enabled=false`. Editors show both only for backend matrix-glib.
- Threads (0.95.0, libreclaw 0.44.0, VENTURE #723; matrix-glib only): a message in a thread is always answered in that thread. `thread_sessions` (default false) says whether the thread is also its own session: off shares the room's session; on keys each thread on room + root. Rendered as `channels.matrix.thread_sessions` only when written; no effect on libsoup or under `routing_mode: agent`; libreclaw rereads it on `config reload`, no restart. Editors show it only for backend matrix-glib.
- An encrypted message still unsent when the agent stops is dropped at its next start (0.110.7), with a warning naming the room in the agent's log: `a message to !room was not sent before the last stop, and is dropped`. Send it again if it mattered.
- Moving an old integration: `clawtilla integration set home backend=matrix-glib` (a hand edit of clawtilla.yaml also needs `clawtilla config reload`), then `clawtilla agent restart <id>` -- a restart alone does not pick up a hand edit. The agent becomes a new device: `store.db` under `<state_dir>/agents/<id>/sessions/agents/<name>/matrix/`. Then `clawtilla matrix bootstrap <id>` so a person verifies it once for all their devices.
- Loop safety: every agent's Matrix channel lists the fleet's other Matrix accounts as `bot_users`; libreclaw answers at most three bot messages in a row per room until a person writes, and never answers `m.notice`. Add outside bots via the agent's `libreclaw:` passthrough.

### Device verification and cross-signing (0.94.0, libreclaw 0.42.0)

Only for an encrypted agent (`encryption: true`, libreclaw built `MATRIX_GLIB=1` -- the default build since 0.94.0; its hello lists `matrix_verify`).

```bash
clawtilla matrix verify chief @zach:example.org [DEVICE] [--wait|--no-wait]  # matrix.verify.start; in-room without DEVICE; waits on a TTY
clawtilla decision list                                    # the card: 7 emoji + names, 3 numbers, hint
clawtilla decision answer mxv-... match                    # Accept / Match / Does not match / Cancel
clawtilla matrix bootstrap chief [--reset --yes] [--abandon-late]  # matrix.verify.bootstrap; password echo-off or stdin
clawtilla matrix status chief                              # matrix.verify.status; key PATH only
```

- Each flow is a Decisions card (`kind: matrix_verification`, id `mxv-<uuid>`), in daemon memory only; it closes when the flow ends or the agent stops, never by default. Answers go to that agent only; agents cannot answer it; dismiss/delete are refused.
- Every client also prompts the card over whatever page is open (VENTURE #716): GTK dialog, lrg modal, web `<dialog>` via the SSE `verify` event, CLI `matrix verify --wait`. One prompt per flow; no prompt for a card already answered (`sent`) or one the person closed; it closes by itself on `decision.settled` saying Verified / Cancelled / did not match / Timed out. Rules live in libclawt `ClawtVerifyPrompt`/`ClawtVerifyPrompts` (src/decision/clawt-verify-prompt.c) -- change them there, not per client.
- A timed-out bootstrap may still finish: a second one is refused for 15 min unless `--abandon-late`; a late key is written, noticed (notification list, path only) and shown by `matrix status` (late_key_saved, cleared once a later bootstrap answers in time); an abandoned one's late key is not written. A late refusal is noticed once and the wait continues (a valid key in any late frame is taken). The wait is in memory only: after a daemon restart a late answer is dropped silently -- the agent's own copy under its state dir is then the only one.
- The password is used once, wiped, never stored or logged. The recovery key is returned once by bootstrap and written 0600 to `<secrets.dir>/matrix/<agent>/recovery-key`; afterwards only its path is given.
- A named DEVICE still verifies in the room under the default (a to-device SAS is plaintext, which the agent refuses); only that device's answer is taken. Truly to-device -- Element's "Verify this session" -- and *anything verified from Element Web or Desktop, also in an encrypted chat* (1.12.38 sends its half in plaintext; the CLI prints `Note: ... is verifying in plaintext` and Element waits for ever) needs `encryption_verify_allow_plaintext: true` under the agent's `libreclaw:` passthrough `channels.matrix`, read when the channel is built: `config reload`, then `agent restart`.
- Live test (VENTURE #730): `CLAWT_TEST_INTEGRATION=1 bash tests/test-matrix-live-integration.sh` (also under `make test-integration`; skips under `make test`). Rootless podman tuwunel 2.1.1 pinned by digest on 127.0.0.1, two throwaway accounts, an agent signed in with `integration matrix-login`, the peer `build/<type>/integration/clawt-matrix-peer` (`make matrix-peer`; `make` builds it with MATRIX_GLIB=1). Verifies three ways through `matrix verify --wait` (in-room, one device in-room, to-device after a reload + restart), comparing the CLI's emoji and numbers with the peer's, then checks an encrypted ping gets an encrypted pong, and that `clawtilla_matrix_send` (called through the agent's own clawtilla-mcp-server, nothing in `tools_targets`) by the peer's user id, allowed by `accept_invites_from` alone, reaches the DM the peer opened encrypted with an event id and `matrix.sent` (`no_dm` fails it), and a user nobody listed is refused (VENTURE #735, #738). `CLAWT_MATRIX_LIVE_SABOTAGE=wrong-sas|mismatch|no-invite-grant` must make it FAIL (the last drops the peer from `accept_invites_from` before the tool step). Skips with a reason when podman, the pull or the MATRIX_GLIB=1 build is missing; never touches the operator's account or state.
- The Element check is manual: the checklist is in docs/integrations.org, "Checking it with Element (manual)" -- DM, verify from Element and from clawtilla, "Verify this session" (refused under the default with the plaintext hint), a mismatch, an encrypted exchange, and a thread reply once libreclaw v0.44.0 is pinned (VENTURE #723).

## email, webhook, local, cmacs

- `email`: `imap_host`, `imap_port`, `smtp_host`, `smtp_port`, `username`, `password` (secret ref), `folders`. Health checks IMAP then SMTP.
- `email` sender trust (0.95.0, libreclaw 0.44.0, VENTURE #714): `require_dmarc` (default true) and `trusted_authserv_id` (unset). An allowed sender gets commands, `$OVERRIDE` and the guardian allowlist only on a DMARC pass in the `Authentication-Results` header that names `trusted_authserv_id` (the operator's own MTA's id, e.g. `mx.example.org`). **With require_dmarc on and no authserv id, no email sender gets commands or `$OVERRIDE`** -- every mail is still answered, untrusted; that is every email integration that sets neither key. Fix: `clawtilla integration set <name> trusted_authserv_id=mx.example.org`. `require_dmarc=false` trusts every allowed sender (pre-0.44.0 behaviour; only for a mailbox nothing unauthenticated reaches). Both rendered into `channels.email` only when written.
- `webhook`: `port` (give each agent its own). Inline `agents.integrations.webhook.bind_address` defaults to loopback; widen deliberately (`0.0.0.0` or an interface address); a non-IP is refused. `max_body_bytes` (0.96.0, libreclaw 0.45.0; default 1 MiB, 0 = no cap): a larger body is answered 413 unread, before its token is checked. A `shell_command` endpoint reads the body from stdin or `"$LC_WEBHOOK_BODY"`; `{{body}}` in its command becomes that quoted variable. Endpoints/routing go in the agent's `libreclaw: channels.webhook.endpoints`, merged key by key; keys clawtilla writes (`listen_port`, `max_body_bytes`) are refused by name, and the sections `agent`, `ai`, `session`, `database`, `skills` are refused whole. Health binds the port and closes it. This is libreclaw's per-agent listener, not clawtilla's trigger receiver (routines-and-triggers.md).
- `local`: stdin/stdout, only for an agent run by hand; one in the fleet.
- `cmacs`: libreclaw's in-process Emacs channel.

## mcp: any MCP server, no brokered credential

```yaml
integrations:
  - name: github
    type: mcp
    scope: all
    description: "GitHub issues and pull requests"
    command: npx
    args: ["-y", "@modelcontextprotocol/server-github"]
    env: {GITHUB_TOKEN: {env: GH_TOKEN}}
  - name: remote-tools
    type: mcp
    scope: all
    url: "https://mcp.example.com/v1"
```

- `command` or `url`, never both (refused). `env` values may be secret refs, resolved **into the agent's 0600 `.mcp.json`** -- so the agent can read them. Use a `connector` instead for any credential an agent must not read.
- The server appears as `clawtilla-<name>` in `.mcp.json`. clawtilla owns `clawtilla` and every `clawtilla-*` key there (rewrites and removes them each start); never name your own server `clawtilla-*`.
- Health: `command` on the daemon's PATH, or `url` accepts a connection. The server is never started by a check.

## libresearch: web search, LQL, cited research

```bash
clawtilla integration add search libresearch url=http://127.0.0.1:8087 scope=all
# only if the server sets api.require_token:
clawtilla integration set search token=file:~/.clawtilla/secrets/libresearch.token
```

- Gives agents in scope `clawtilla_web_search`, `clawtilla_web_fetch`, `clawtilla_web_query` (LQL), `clawtilla_web_research` (cited answer, minutes), `clawtilla_web_query_environment`, plus the bundled `web-research` skill (needs `skills.enabled` and a `skills.dir`; a `web-research` in `skills.dir` wins). Codex gets the LQL reference inline in `TOOLS.org`.
- Tools are clawtilla's own on the deferred path (`tool.rpc` via `clawtilla-mcp-server`), never an MCP server. The server is reached over REST, never linked.
- Health: `GET /api/v1/query/environment`; a 401 counts as reachable (token not resolved for health).
- Errors are the server's own: 401 needs `token`; 403 wrong token or `lql.enabled: false`; 404 from research = `modules.research` off; 429 wait; 400 read the caret; 503 research busy.
- Server limits: `lql.timeout_ms` (30 s), `lql.max_model_rows` (20), `rate_limit.query_per_minute` (10). `clawtilla_web_query` shows 50 rows unless `max_rows`.

## notify: tell a person, not an agent

```bash
clawtilla integration add phone notify scope=all backend=ntfy url=https://ntfy.sh/your-topic
clawtilla integration test phone
clawtilla integration add desk notify scope=all backend=command command=receipt-print
```

No `events` key means the defaults below; `events: []` means none at all. An empty value (`url: ''`) is a key that is not set; blank under `per_agent`, it is the instance's value.

| Event (`events`) | Default |
|---|---|
| `question` (agent waiting on you) | on |
| `error` (stopped unasked) | on |
| `done` (task finished) | off |
| `routine` (run failed / routine turned off) | off |

| `backend` | Needs |
|---|---|
| `desktop` | nothing (session bus on the daemon's machine) |
| `ntfy` | `url`, optional `token` |
| `gotify` | `url`, `token` |
| `matrix` | `homeserver`, `room`, `token` |
| `command` | `command`, optional `args` with `{{title}}`, `{{body}}`, `{{agent}}` (none = title and body as two args) |
| `apprise` | `apprise_url` (a **secret ref**: the URL is the credential), optional `command` |

- `quiet_hours: "23:00-07:00"` (local, wraps midnight) silences that instance fully; an unparseable range is refused when set (0.105.0+, as is any `events`, `priority`, `backend` or other choice the type does not have); one already in the file silences nothing. Two instances with different `events`/quiet hours = buzz for errors at night but not questions.
- Muted agents (`clawtilla mute <agent> [--for 2h]`) are skipped by every notifier.
- Credentials resolve at config load and on reload, off the main loop (0.106.0). A failed resolve keeps the credential that worked (a warning says so); with none, sends are refused with "could not be resolved" and it is retried at a later notification or at once by `integration test` -- no reload needed.
- `integration health` says nothing useful about a notifier (always "ok"); `integration test` is the check.
- Apprise URL is never on argv: written to a fresh 0600 temp file per send.

## agentmail and stalwart: an agent's own inbox

Read and sent through `clawtilla_inbox_*`, never a channel. `wake` off/delayed/immediate, `priority_senders` always wake, `ignore_senders` never; several inboxes per agent by `account`; `clawtilla inbox provision` makes the inbox and its credential. The fleet's own Stalwart is `mailserver.*`. Everything is in [inbox.md](inbox.md).

## Health and validation

`clawtilla integration health <agent> [name]`: matrix TCP to homeserver; email IMAP+SMTP; webhook binds the port; mcp PATH/url; connector from disk (provider, token loads, unexpired or renewable); notify nothing. Checks are connectivity, not login; they run async and one at a time.

Load-time validation names: a missing required key, a credential with no secret reference, mcp with neither/both of command and url, shared identity keys, two `local`, `selected` naming a missing agent, an unreadable instance (`integration 'x' is disabled: <why>`).

## What the agent is told

A `# BEGIN clawtilla integrations` region in the agent's `TOOLS.org`, rewritten on start when changed; text outside the markers is never touched. Write a good `description:` on every integration: it is the sentence the model reads when choosing a tool.

## The integration broker (AnythingMCP / Jentic One)

Optional SaaS gateway clawtilla runs in rootless podman. Distinct from the provider-key broker of `runtime.network: gated` (security.md).

| `broker.type` | What | Licence |
|---|---|---|
| `anythingmcp` | MCP gateway: JSON adapters turn REST/SOAP/GraphQL/OData/SQL into tools, OAuth2 with your own clients | AGPL-3.0 |
| `jentic` | Jentic One (beta): credential broker with per-agent rules and call logs | Apache-2.0 |

Turn on: edit clawtilla.yaml (`broker: {enabled: true, type: anythingmcp, port: 47400, dashboard_port: 47300}`), then `clawtilla config reload`. There is **no** `clawtilla config set`: use `clawtilla config edit` or edit the file and reload.

| Verb | IPC | Does |
|---|---|---|
| `broker status` | `broker.status` | state, dashboard + MCP URLs, every gateway server and whether its key is stored |
| `broker start` / `stop` / `restart` | `broker.start` / `.stop` / `.restart` | start answers at once (state `starting` until healthy); stop keeps `<state_dir>/broker/` |
| `broker logs` | `broker.logs` | last 100 lines per container, credential-shaped text redacted |
| `broker key <agent\|team:ID>` | `broker.key` | store a gateway server's key from stdin, echo off |
| `broker serve [on\|off]` | `broker.serve` | dashboard over https on the tailnet (Tailscale Serve, never Funnel); answers once settled; no arg = check now |
| `broker open` | `broker.status` | open the dashboard in *this* machine's browser (prints it without one) |

AnythingMCP setup (the human does steps 1-4 in the dashboard; clawtilla never accepts terms or registers for them):
1. Open the dashboard, register (first account is admin, accepts AnythingMCP's terms).
2. Sign in to apps with your own OAuth clients, install their connectors.
3. Make an MCP server per agent or team, assign connectors (that assignment *is* the permission).
4. Make an MCP API key on that server's page (works for that server only, 403 elsewhere).
5. `clawtilla agent set scout broker_server <server-id>` (or `clawtilla team set research broker_server <id>`), then `clawtilla broker key scout` / `clawtilla broker key team:research`.

Each agent reaches one gateway server: its own `broker_server`, else its team's. clawtilla synthesises a connector `broker-agent-<id>` / `broker-team-<id>`; editing it with `integration set`/`connector key` is refused (change `broker.*` / `broker_server`).

Ports are published on `broker.bind` (loopback) **and** this machine's tailnet address when there is one (`broker.tailscale`, default on), like the daemon; only beside a loopback bind and a local podman (no `broker.connection`). No Tailscale: loopback only. Read at each broker start, so a tailnet that appears later needs `clawtilla broker restart`. `broker status` then shows a `tailnet:` dashboard URL (`tailnet_dashboard_url` in `broker.status`), which the clients open. Without `broker.serve`, SaaS OAuth redirects name loopback: sign in from a browser on the daemon's machine.

**First to register is admin:** AnythingMCP makes whoever registers first its administrator, and by default any tailnet device can. Have the human register as soon as the broker first runs, or set `broker.tailscale: false` and leave `broker.serve` off until then.

**HTTPS on the tailnet (`broker.serve`, 0.80.0).** `clawtilla broker serve on` (or the switch in any client's Broker row, from any machine) makes the daemon add a Tailscale Serve handler `https://<machine>.<tailnet>.ts.net:47443` (`broker.serve_port`) -> the dashboard port, via tailscaled's LocalAPI (`daemon.tailscale_socket`). AnythingMCP then gets `SERVER_URL`/`FRONTEND_URL`/`NEXT_PUBLIC_API_URL` = that URL (and it joins `CORS_ORIGIN`), so SaaS sign-ins work from any tailnet device; `broker.status` carries `public_url` and every client opens it first. Toggling restarts the broker. Two human steps the status names when missing: enable HTTPS certificates in the Tailscale admin console (DNS page); `sudo tailscale set --operator=$USER` on the daemon host. Never Funnel: a funnelled port is refused, and a recheck every 5 s takes the handler down (state `refused`) if Funnel appears later. A port serving something else is refused, never taken over; other handlers and Funnel flags are untouched. States: `off`/`pending`/`on`/`error`/`refused`. `broker.public_url` overrides with your own https origin (no path; http only on loopback/tailnet; a `ts.net` name must be this machine's, another is refused). Register the URL's callbacks with each SaaS app once. The machine name is public via CT logs; restrict further with a tailnet policy grant.

Gotchas: not given to agents with `runtime.network` `gated` or `none` (its loopback is not the host's). Jentic One is refused while any agent naming a gateway server lacks `runtime.confine: bwrap`. Images must be pinned (no tag / `latest` refused). `broker.restart` `always` (default) / `on-failure` / `never`; five restarts in ten minutes leaves it `failed`. Back up `<state_dir>/broker/` whole -- it is a second credential store (gateway's own encrypted DB plus key); a new encryption key makes every stored SaaS token unreadable. AnythingMCP has no working arm64 image (Asahi: use `jentic`).
