# clawtilla clients and the IPC protocol

The front ends, their flags and pages, saved connections, and enough of the wire protocol to script against the daemon socket directly. Source docs: `docs/clients.org`, `docs/web-client.org`, `docs/lrg-client.org`, `docs/office.org`, `docs/sessions.org`, `docs/ipc-protocol.org` (the full kind list).

All clients are thin: none holds state, a transport or a credential of its own; each sends typed requests and folds the daemon's event stream. Two clients open at once therefore agree. None of them needs a local daemon: each opens, shows a "not connected" banner, keeps retrying, and can switch to a saved connection.

## The five front ends

| Binary | What | Build |
|---|---|---|
| `clawtilla` | CLI, every verb; see [cli.md](cli.md) | always |
| `clawtilla-gtk` | GTK4 + libadwaita desktop app, single-instance | always (skipped, loudly, without libadwaita) |
| `clawtilla-web` | htmx web app over HTTP, separate process | always |
| `clawtilla-lrg` | same app drawn with libregnum on OpenGL | `make LRG_BACKEND=1` |
| `clawtilla-office` | the fleet drawn as people in a building | `make OFFICE=1` |

### Flags

| Client | Options |
|---|---|
| `clawtilla` | `-c/--config FILE`, `-s/--socket FILE`, `-p/--profile NAME`, `-H/--host HOST`, `--port PORT` (8792), `--token TOKEN` (visible in `ps`), `--token-file FILE`, `-V`, `--license`, `--generate-config`, `--generate-systemd-service`. Globals go before the verb |
| `clawtilla-gtk` | `-s/--socket`, `-p/--profile`, `-H/--host`, `--port`, `--token`, `-o/--open ROOM` (goes to the running window), `--office`, `-V`, `--license` |
| `clawtilla-lrg` | as gtk, plus `--self-test PAGE[:TARGET]` (lay out one page headless, print JSON); `--open` always opens a new window |
| `clawtilla-web` | `-p/--port` (8790), `-b/--bind ADDR` (repeatable, replaces defaults, must bind), `--no-tailscale`, `--allow-host NAME` (repeatable), `--office` (send `/` to the Office page), `-s/--socket`, `--profile`, `-H/--host`, `--daemon-port` (8792), `--token`, `-V`, `--license` |
| `clawtilla-office` | `-s`, `-p`, `-H`, `--daemon-port`, `--token-file FILE`, `--token` (deprecated), `-w/--world ID`, `--2d`, `--3d`, `--simulate`, `--screenshot FILE` (+ `--frames N`, default 90), `--embed FD`, `--width` (1280), `--height` (720), `-f/--focus ID`, `--adapter-dir DIR` |

`--open` accepts an agent id (its chat), a group room, a direct room `dm:<a>:<b>`, or `clawtilla:<room>` (what an org-mode link hands over). An unknown name is reported in the window, not opened.

GTK and lrg pick the daemon in this order: `--host`, `--profile`, `--socket`, the connection last switched to in Settings (remembered in `$XDG_STATE_HOME/clawtilla/last-connection`), then the local socket.

`clawtilla-office` run bare follows the clients instead: `--host`/`--profile`/`--socket` if given; else the daemon a running GTK or lrg client is on now; else the last-switched connection; else the local socket. It prints which and why on stderr. Running GTK/lrg processes publish their connection in `$XDG_RUNTIME_DIR/clawtilla/clients/current-connection-PID` (0600; removed on clean exit; a dead pid's file is ignored; newest wins). The file never holds a token: a remote daemon's token comes from the matching saved profile or the token file the client named, so a client started with `--host --token` on an unsaved daemon is not followed. `--token` on `clawtilla-office` warns (argv is world-readable); use `--token-file FILE` with `--host`, or `--profile`.

### `clawtilla-web` specifics

- Listens on loopback **and** the tailnet address when there is one; never falls back to all interfaces. **It has no login**: anything that reaches a bound address drives the whole fleet. Do not bind it on an unauthenticated network.
- Answers only to its own names: an IP address, `localhost`, this machine's host name (also `NAME.local` and its `ts.net` name). Any other `Host` gets a 403 "does not answer to this name"; behind a reverse proxy or a DNS name of your own, start it with `--allow-host NAME`. Its pages cannot be framed. A write (any POST) is taken from its own pages or from a program that sends no `Origin` and no `Referer` (curl, a script); a foreign or opaque (`null`) `Origin` gets a 403, so a proxy in front must not set `Referrer-Policy: no-referrer`.
- Works without JavaScript (every action is a form post); htmx and SSE (`/events`, every daemon event republished as `fleet`) make it live. Scripts are vendored under `data/web`; nothing is fetched at page load.
- Routes: `/` and `/fleet`, `/a/<id>/<view>` (agent pages, nick from the page table), `/r/<room>` (group room; also the open-room link), `/settings/<page>`, `/alerts`, `/decisions`, `/tasks/<task>`, `/office/...`, `/new`, `/import`, `/design`. `/a/:id/:view` is registered last and must stay last.
- Check routing against a running instance: `make web-smoke WEB_SMOKE_URL=http://127.0.0.1:8790 WEB_SMOKE_AGENT=chief`.
- Installable as an app (manifest, no service worker). Pair a phone from its Settings > Devices page or `clawtilla device pair --qr`.

### `clawtilla-office`

Needs `office.enabled: true` (`clawtilla office on`). `clawtilla office open` starts it; GTK embeds it (`--embed`); web draws its own office at `/office`. GTK and lrg also have **Open office** (Office page button beside 2D / 3D, and main menu -> Open office -> 2D / 3D): a separate window on the client's own connection -- `--socket`, `--profile`, or for a typed `--host` `--host`/`--daemon-port` with the token via a pipe as `--token-file /dev/fd/3`, never `--token`; not waited for; logged and toasted with the daemon (never the token). Not in the web client (a server would open it on its own display). Window keys: Tab switches 2D/3D, arrows or right-drag turn the camera, wheel zooms, Escape quits. See [office.md](office.md).

## Pages and sections (gtk, web, lrg)

The page list is the library's `ClawtPage` / `ClawtSection` table (`clawt_section_count()`, `clawt_section_page_count()`), walked by every client; never hard-code it.

| Section | Pages (nick) |
|---|---|
| Chat | Chat (`chat`) |
| Agent | Overview (`agent`), Mailbox (`mailbox`) |
| Computer | Computer (`computer`): Shell / Screen / Mounts / Exchange / Browser sub-views |
| Automation | Routines (`routines`), Triggers (`triggers`) |
| Work | Tasks, Decisions, Flow, Activity, Fleet, Grok, Office |
| Library | Skills (`skills`), Memory (`memory`) |

A section's tab shows the sum of its pages' badges (Decisions waiting surface on Work). Settings (connections, appearance, integrations, connectors, teams, history, fleet hold, devices...) sit behind the app menu / `/settings`. Slash commands in the composer are the same set in every client.

An agent's page in GTK and lrg keeps what the operator changed and did not save when it is read again; settings nobody touched follow the daemon. So after changing an agent for the operator, tell them if they have that page open with edits of their own: their Save sends their edits over yours. `clawtilla config reload` (`daemon.reloaded`) redraws the fleet in every client and the page in front in GTK and lrg; no client needs restarting. An integration with `scope: all` cannot be switched off for one agent from its page: change the scope (`clawtilla integration scope NAME a,b`).

GTK, web and lrg put named sessions in the chat header: the open list, new, rename, archive, delete and reset. The room is `session:<agent>:<sid>`. `/session` and `/reset` in that room act on it; `/reset` in the main `dm:` room does not. `clawtilla-lrg --open` of a peer conversation clears a named session that was open on that agent. The contract is `docs/sessions.org`; the room and the libreclaw key are in [mailboxes-and-rooms.md](mailboxes-and-rooms.md).

Appearance is per client machine, not in the fleet config: `$XDG_CONFIG_HOME/clawtilla/appearance.yaml`, shared by gtk and lrg (lrg also reads its own `lrg_*` keys: motion, material, background, accent, scale).

App zoom (GTK and lrg) is a second client file, `$XDG_CONFIG_HOME/clawtilla/ui-zoom.yaml`, steps 50–300%, restored at start. Keys: Ctrl+Shift+= / Ctrl+= / Ctrl+keypad plus zoom in, Ctrl+- / Ctrl+keypad minus zoom out, Ctrl+0 resets. Ctrl+scroll zooms the app, except over the office canvas, where it zooms the office. The web client adds no handler: browser zoom is the app zoom, including over the office. A change toasts the percent. Preferences > Appearance has the slider and Reset.

## Conditional routines (GTK and lrg)

New routine asks Simple or Conditional. Simple is the existing editor. Conditional is `clients/gtk/gtk-routine-builder.c` and `clients/lrg/lrg-routine-builder.c`. Rows, YAML and the validation line are `clients/lrg/lrg-condition-model.c` (`tests/test-lrg-models-condition.c`). The web builder is separate (`clients/web/web-routine-builder.c`) and its YAML is the `when` tree only; GTK and lrg round-trip the whole routine through `clawt_condition_mapping_to_yaml()` / `clawt_condition_mapping_from_yaml()`.

- Cadence: schedule keys plus `every`. A non-empty `every` is the check clock.
- Rows: all / any / not, nested, a not toggle, for-N on a leaf, and a kind picker that shows that kind's fields.
- Firing: `on_change` or `while_true`, cooldown, max runs a day, once, expires.
- Test now calls `routine.test` on the unsaved tree and shows each leaf. It never wakes anyone.
- The routine list shows kind, last check, result, value and last fire from `routine.history`. Editing a conditional routine opens this builder.
- The Schedule page draws check ticks and fire markers from `routine.history`, including days with no occurrence card.

lrg leaves out live agent and connector pickers (plain entries) and GTK's form/YAML stack (two convert buttons). GTK uses a monospace `GtkTextView`, not GtkSourceView. lrg uses `clawt_lrg_editor()`.

## Reactions and emoji entry (0.83.0)

- Every chat client draws reactions as chips under a message (gtk tooltip / web title / lrg caption name who) and redraws on `message.reaction`; add with gtk *Add reaction...* (GtkEmojiChooser), the web hover picker (`POST /react`), lrg's *React* menu; click your own chip to take it back. Office shows the reacting agent's emoji in a bubble. CLI: `room react`, `room history --ids`.
- Composers: `:` plus 2+ characters (`:jo`) completes emoji (shortcode, then name words); a complete `:code:` is expanded on send, unknown ones left alone. Rule and table shared: `clawt_emoji_prefix_at()`, `clawt_emoji_complete()`, `clawt_emoji_expand()`. Web rows come from `GET /f/emoji?q=`.
- Colour: gtk/web use the system colour emoji face; lrg/Office draw it through libregnum >= 0.14.1 (cairo + HarfBuzz + `google-noto-color-emoji-fonts` at run time).

## Parity rule

A capability added to one graphical client must exist in all three (gtk, web, lrg). `make parity` (also run by `make docs-check` and `make test`) compares five layers: IPC frame kinds sent, slash commands answered, library enumerations walked, library vocabulary spelled out, and declared affordances (a marker per client). It cannot see a frame kind built with `g_strconcat()` (write kinds as literals) nor a feature nobody declared. Deliberate exceptions live in the map in `tools/clawt-client-parity.sh`, each with a reason. Rules both clients apply belong in libclawt (e.g. `clawt_unread_should_count()`, `clawt_ipc_reply_refusal_text()`), not in a client.

## Saved connections

`$XDG_CONFIG_HOME/clawtilla/connections.yaml`, mode 0600, read and written by every client and by `clawtilla remote`. Top-level `connections:` list; each entry has `name` and either `socket` (local) or `host`, `port`, `token`, `tls`, `accept_unknown_certificate`. Manage with `clawtilla remote list|add|pair|rm`; see [operating.md](operating.md) for pairing. `remote list` never prints a token. A file that cannot be read whole (bad YAML, or a `host` with no usable `port`) is never written over: add, pair and rm are refused, naming the file, until it is corrected or moved aside.

## IPC protocol primer

Same protocol on the unix socket (`daemon.socket`, default `$XDG_RUNTIME_DIR/clawtilla/daemon.sock`) and on the TCP/tailnet listener (port `daemon.tcp_port`, 8792).

**Framing.** Newline-delimited JSON, UTF-8, one object per line, at most 8 MiB per frame (a larger one from a client closes the connection). The daemon never sends a larger one: `task.list` and `decision.list` are cut to what fits and carry `next` (and `omitted` on `task.list`); any other request gets an error naming the limit -- ask for less. A malformed frame gets an error reply and the connection stays open. A client that stops reading is disconnected once ~17 MiB is queued for it.

**Envelope.** Request: `{"v":1,"kind":"agent.list","id":"r1","payload":{}}`. `v` must equal `CLAWT_IPC_VERSION` (1); `id` is echoed back. Reply adds `ok`; on failure `code` (a `ClawtErrorCode`: 0 FAILED, 1 INVALID_ARGUMENT, 2 NOT_FOUND, 3 ALREADY_EXISTS, 4 NOT_SUPPORTED, 5 PERMISSION_DENIED, ...) and `error` (readable, secrets redacted). A reply with nothing to say carries an empty object, never a missing one. An unknown kind is refused naming the kind. A whole-number option may be a JSON number or a decimal string (`"limit":"5000"`); anything else in the string means the option's default.

```json
{"v":1,"kind":"agent.list","id":"r1","ok":true,"payload":{"agents":[...]}}
{"v":1,"kind":"agent.start","id":"r2","ok":false,"code":2,"error":"there is no agent called 'ghost'"}
```

**Authentication.** Unix socket: none (0600 is the access control). TCP: the first frame must be `control.hello` with `payload.token` (owner token or a paired device's); anything else is refused with AUTH. The only exception is `device.redeem` (`code`, optional `name`), which is itself the handshake and returns the device's `token` once.

**Request/response.** Handlers run on the daemon's single main loop. Kinds that wait on the network or a command (`computer.exec`, `integration.health`, `integration.matrix_login`, `integration.matrix_flows`, `integration.matrix_login_await`, `connector.begin`/`await`/`discover`/`refresh`/`revoke`, ...) are **deferred**: the reply arrives later with the same `id`, and other requests are answered meanwhile. Match replies by `id`, not by order. A password `integration.matrix_login` (no `flow`, or `flow` `password`) is the exception that still answers from the handler only after its own POST, and it does not discover flows. SSO returns at once with `authorize_url`; OIDC `integration.matrix_login` and `integration.matrix_login_await` are deferred. Handlers that re-render agents answer with `refused` (array of `{agent, message}`), present even when empty, once the re-render has been planned and written -- the daemon does that a slice at a time and answers other requests meanwhile, so on a large fleet the reply takes a while and the daemon does not stall; `agent.set` also answers `restart_required`.

**Events.** Send `control.subscribe` with `payload.cursor` (the last cursor seen; 0 replays the whole ring). Reply: `cursor` (current) and `resumed` (false means the cursor fell off the 1024-event ring: re-fetch state, do not trust a partial replay). Then replayed and live frames:

```json
{"v":1,"kind":"event","payload":{"kind":"agent.started","subject":"researcher","ts":1755792000000000,"cursor":42,"detail":{"from":"chief-of-staff"}}}
```

`ts` is microseconds. `subject` is what the event is about: `message` and `message.refused` name the **room** (match transcripts on the room, deduplicate on `detail.id`); `task.changed` names the task; `agent.state` fires for every state (an agent that crashed raises only this). `turn.step` is live-only (not in the ring or the log); catch up with `room.steps`. To start from now: read `cursor` from `control.status`, subscribe with it. Event history beyond the ring: `event.list` (`subject`, `limit`) reads the on-disk log.

**Useful kinds** (all verified in the daemon; full payloads in `docs/ipc-protocol.org`):

| Kind | Payload -> reply |
|---|---|
| `control.status` | -> `version`, `commit`, `config`, `agents`, `connected`, `clients`, `cursor`, `hold` |
| `control.reload`, `control.pause`/`control.resume` (`agent`), `control.shutdown` | reload answers `refused`; pause/resume answer `hold` (`held`, `draining`, ...) |
| `agent.list`, `agent.show` (`agent`), `agent.start`/`stop`/`restart`/`interrupt`/`reset` | lifecycle; each agent carries `activity` (`working`, `waiting` or `idle` -- a turn beats a pending wait or an open task beats nothing; #198 #306), `waiting` (bool, never with `busy`), `waiting_reason` (`wait: <label>` or `task: <id>`), `waiting_task`, `waits_pending`, and while one is pending `wait_label` (newest wait's `job`, else label) and `waiting_since` (Unix s) (0.78.0; event `agent.activity`; CLI `clawtilla agent list [--json]`) |
| `agent.set` (`agent`, `key`, `value`) | `refused`, `restart_required`, `shadow` |
| `msg.send` (`target`, `body`, `from`) | `queued`, `target_state` |
| `room.list`, `room.history`, `room.steps`, `room.read` | rooms and transcripts; `room.history` pages back with `before` (a message id), its reply's `next` is the next `before`, absent at the beginning (0.102.0) |
| `message.react`, `message.unreact` | emoji reactions on a message (0.83.0) |
| `task.list`, `decision.list`, `decision.answer`, `activity.list`, `notice.list`, `mailbox.list` | work in flight |
| `task.board` (`agent` or `team`, `window`, `timeline`) | one agent's work by column: `header`, seven `columns` of cards with worker `chips`, `lanes`, `totals` (0.78.0; CLI `clawtilla task board --agent A [--json]`; GTK and lrg Tasks views List / Board / Timeline, plus an Agent-page status card that opens Board filtered to that agent; rows in `clients/lrg/lrg-board-model.c`) |
| `provenance.why` (`path`, `line`, `line_end`, `repo` or `task`, `blame`), `provenance.steps` (`turn`, `task` or `rehearsal_id`) | from a line to the request: `answers` of `hops` (`task`, `agent`, `step`, `asked_by`, `request`, `cost`) with `checks`; the ledger's rows (0.82.0; CLI `clawtilla why`; the *Why?* view on a task's Changes in GTK, web and lrg; refused on the agent socket -- agents use `clawtilla_why`) |
| `rehearsal.start` (`agent_id`+`brief`, `routine_id`, `trigger_id`+`payload`, or `task_id`; `agents`, `budget_usd`, `max_turns`), `rehearsal.list`, `rehearsal.get` (`id`), `rehearsal.cancel`, `rehearsal.delete` | rehearsals: a summary per rehearsal; the report (`calls` with `disposition` run/route/stub/contained/denied and `would_have`, `conclusions`, `workspace_diffs`, `steps`, `notes`) (0.82.0; CLI `clawtilla rehearse`, `clawtilla rehearsal`; the Rehearsals page and Rehearse actions in GTK, web and lrg; [rehearsals.md](rehearsals.md)) |
| `config.show`, `config.render` (`agent`), `config.validate` | YAML text, validation |
| `event.list` (`subject`, `limit`: default 200, at most 5000), `sentinel.scan`, `sentinel.report` | history, oldest first, and issues; `event.list` is read off the loop, and refused with `loop-limit` while 32 are already held: ask again |

Over a raw socket (bash, `socat`):

```bash
sock="${XDG_RUNTIME_DIR}/clawtilla/daemon.sock"
printf '%s\n' '{"v":1,"kind":"control.status","id":"1","payload":{}}' \
	| socat -t 2 - "UNIX-CONNECT:${sock}"
```

Keep one connection open for a subscription and send requests on the same line-oriented stream; events (no `id`) interleave with replies. TCP connections are armed with keepalive (30 s idle, 10 s interval, 3 probes) and `TCP_USER_TIMEOUT` (60 s of unacknowledged data ends the connection). The C client never blocks its loop on a write: a frame that makes no progress for 30 s (`clawt_client_set_write_timeout()`) drops the connection and fails the waiting requests as not connected. The daemon does the same to a client or federated fleet that stops reading (`clawt_ipc_server_set_write_timeout()`), and closes the socket before the TLS stream so a vanished peer can never block its loop. Prefer the CLI for anything it covers; use the socket for event-driven automation.

From C, the library does all of this: `clawt_client_new()`, `clawt_client_connect()`, `clawt_client_set_auto_reconnect()`, `clawt_client_subscribe()`, the `event` signal, `clawt_client_request()` (sync; iterates the caller's context) or `clawt_client_request_async()`. Auto-reconnect re-subscribes from the last cursor but does not report `resumed`, so re-fetch on reconnect. The same API is reachable through GObject Introspection (`Clawt-1.0`), and a host with its own main loop can embed the whole daemon with `clawt_daemon_new(config_path, context)` instead of using a socket.

Adding a frame kind (developers): `docs/development.org` "Adding an IPC frame kind"; every graphical client must use it (parity), and a new optional member does not bump `CLAWT_IPC_VERSION`, a changed meaning does.

## The sidebar's waiting mark (#198 #306)

Every sidebar row is one of: taking a turn (GTK spinner, web `working` badge, libregnum shimmer), **waiting** (bold animated dots `''` `.` `..` `...` `....`, 300 ms a frame, tooltip `waiting 12m: wait: gate int6` or `waiting 12m: task: <id>`), or idle (nothing). Waiting means no turn and a clawtilla wait pending or a task open (running, or blocked on its own `waiting_on`). Team headings show the dots too and count both: `2 working, 3 waiting · 5/7`. The rule and the words are libclawt's `clawt_roster_*()` (`src/task/clawt-roster.c`); each client runs one `ClawtRosterTicker` (a single GLib timeout, only while someone is waiting); the web client animates with CSS. `clawtilla agent list` and `clawtilla task board` say `waiting` by the same rule; the office seats a waiting agent at its desk and its hovered nameplate says why. To make an agent read as busy while a gate runs, end the turn with a `clawtilla_wait_until` (give it a `job`) or keep the task open with `clawtilla_task_progress`.

## Remote view

clawtilla-gtk and clawtilla-lrg have an eye beside the message box. While it is on, the selected conversation's agent may see this machine's screen, and with Drive act on it. The composer is painted orange (observe) or dashed dark red (drive), and a banner says which. `clawtilla view off` is the kill switch. The web client has none. See [remote-view.md](remote-view.md).

## Point and Chat

clawtilla-gtk and clawtilla-lrg have a Point and Chat bubble: the key (Super+Ctrl+period, through the GlobalShortcuts portal) or `clawtilla point` captures what the pointer is on and opens it; Enter asks an agent, Ctrl+Enter logs a work item. The web client has none (a server cannot see the operator's screen). See [point.md](point.md).
