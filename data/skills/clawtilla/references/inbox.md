# Agent inboxes (AgentMail, Stalwart) and the fleet's mail server

An agent's own email address, read and sent through clawtilla's tools.
Source: src/inbox/, src/core/daemon-inbox.c, daemon-mailserver.c; full
text in docs/inbox.org. Config: `integrations.*` (types `agentmail`,
`stalwart`) and `mailserver.*` in [config-keys.md](config-keys.md).

## Concepts

- **An inbox is an integration**, `agentmail` (hosted, closed) or `stalwart`
  (self-hosted, AGPL). Not `one_per_agent`: several per agent, told apart by
  `account` (the **label**). `address` is the identity key. One instance
  covers several agents through `per_agent` (provisioning fills it).
- **Never a libreclaw channel.** A channel starts a turn per message; an
  inbox wakes only as `wake` says.
- **`wake`**: `off` (default; recorded, wakes nobody), `delayed` (wakes if
  still unread `wake_delay_minutes` after arrival), `immediate`.
  `priority_senders` wake **at once even with `wake: off`**;
  `ignore_senders` never wake (both lists: ignored). Patterns: exact
  address, `@domain` (no subdomains), glob. Matched on the parsed address,
  never the display name. `max_wakes_per_hour` (6) folds a flood into one
  later notice.
- **The delayed wake asks the mail service at the deadline** whether the
  message is still unread. Read anywhere first (tool, webmail) = no turn.
  No answer: retried twice, then woken anyway with "may have been read".
  State is in `<state_dir>/inbox.db` and survives restarts.
- **A wake** is one message in room `inbox:<agent>:<label>` from `inbox`,
  `invites_reply` false; metadata and a fenced preview, never a body.
- **Waiting for one mail** (activation link): `clawtilla_wait_until` with
  `{"kind": "inbox", "from": "...", "subject": "...", "within": "1h"}`. It
  reads the store, not the service; when the wait ends its match is claimed,
  so the delayed wake for it is skipped (a check that wakes nobody claims
  nothing). Matches sender/subject only, never bodies.
- **Mail is a stranger's words.** Everything reaches the model fenced
  (`untrusted-email*`). Credentials never leave the daemon.

## Tools (gate `inbox`: the agent has at least one working inbox)

`clawtilla_inbox_list`, `_messages` (unread, from, subject, since_minutes,
limit, cursor), `_search` (query*), `_read` (id*, mark_read default true),
`_mark` (id*, read), `_send` (to*, cc, subject*, text*), `_reply` (id*,
text*, all). All take `inbox` (the label), required only with several.
Send/reply are `external` (outward; action rules can ask). See
[mcp-tools-2.md](mcp-tools-2.md).

## Commands

| Command | What it does |
|---|---|
| `clawtilla inbox list [agent]` | every inbox: address, wake, live, problem |
| `clawtilla inbox messages <agent> [label]` | arrivals and what each did (from inbox.db) |
| `clawtilla inbox check <agent> <label>` | poll now |
| `clawtilla inbox provision <agent> <integration> [--username NAME]` | make the inbox and its own credential (0600 file; reply gives the path) |
| `clawtilla mailserver status` / `start` / `stop` / `restart` / `logs` / `dns` | the fleet's Stalwart |

## AgentMail

`admin_token` (org/pod key) is used only by `inbox provision`, which makes
the inbox and an **inbox-scoped** key (read, label, send) stored at
`secrets.dir/inbox/<agent>-<label>/key`. Remove `admin_token` afterwards.
`region: eu` for agentmail.eu. Read = labels `+read -unread`.

## Stalwart and `mailserver.*`

- `stalwart` integration: `url` (JMAP base) or none = the fleet's server.
  `username` + `token` = Basic login (password); `token` alone = Bearer key.
- `mailserver.mode`: `off`, `managed` (clawtilla runs
  `docker.io/stalwartlabs/stalwart:v1.2.1` in rootless podman through the
  broker's lifecycle; ports `http_port` 47480 / `smtp_port` 47425 on `bind`;
  state in `<state_dir>/mailserver/`), `external` (`url`, `admin_user`,
  `admin`).
- Managed first start: Stalwart is in bootstrap mode; clawtilla finishes the
  setup (needs `mailserver.domain`) and **restarts it** -- expected, not a
  crash. Later starts make the domain and the `clawtilla-relay` route
  (`relay_host/port/username/password`; the password is an env var, never
  in Stalwart's store). Changing the password, `bind` or a port replaces the
  container at the reload (what a `command:` password answers is read again
  only at `clawtilla config reload`); removing `relay_host` takes the route
  back out.
- **No public MX on a home machine**: a public server must be the MX and
  relay in over the tailnet; outbound needs `relay_host`. `mailserver dns`
  prints the records. Often simplest: `mode: external` on a public Stalwart.
- Plain http only to loopback or tailnet addresses.

## Gotchas

- `wake: off` is the default: "it never woke" is usually that.
- A priority sender is a fast lane, not a permission: From can be forged.
- An inbox not `live` in `inbox list` has a problem column saying why
  (not provisioned, a secret that does not resolve, mode off with no url).
- Changing any inbox key rebuilds just that account at the next reload;
  its schedule and cursor survive. A label that now names another service or
  another `address` starts afresh from now; the old mailbox's rows are dropped.
- The cursor moves only when every arrival of a poll is stored; one the
  store refused is polled again (0.96.0).
- Remove a managed server's state with `podman unshare rm -rf`.
