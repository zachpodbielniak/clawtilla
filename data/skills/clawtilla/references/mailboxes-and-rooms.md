# Mailboxes, rooms and messages

Sources: `docs/mailboxes.org`, `docs/sessions.org`, `docs/orchestration.org` ("Rooms", "Group rooms", "Waits", "The decision inbox", "Sending a file"), `docs/clients.org` ("Notifications"), `clients/cli/main.c`. Loop limits, peer-messaging rules and consultations: [orchestration.md](orchestration.md). Tasks: [tasks-and-projects.md](tasks-and-projects.md). Keys: [config-keys.md](config-keys.md).

## Message flow in one line

client or agent -> `ClawtIpcServer` -> `ClawtMailboxRouter` (loop safety **before** enqueue) -> each recipient's `ClawtMailbox` -> drained into its `ClawtLink` when the agent is running -> libreclaw's clawtilla channel -> one turn per message.

## Mailboxes

Durable SQLite queue per agent at `<state_dir>/stores/<id>/mailbox.db` (WAL, 0600, daemon-only writer). You can message a stopped agent; a killed daemon loses at most the turn in flight.

**A running agent's mailbox is almost always empty.** Delivery acknowledges at the socket and arrives as a turn; the queue holds only what piled up while the agent was stopped, paused or backing off. Depth 0 is not "nothing was sent". What was said is in the room transcript (`clawtilla room history`, agent tool `clawtilla_room_history` with a room id *or* a peer agent id) and the event log (`clawtilla event list`). Agents must not look in `clawtilla_mailbox_list` for a peer's reply.

Deliberate exceptions (since 0.82.0 for the last two): results held behind a running turn in their room; **notices held for a digest** (`mailbox.digest_seconds`, 600 s by default for a coordinator) -- the daemon's no-answer notices and `reply: none` messages at low/normal priority wait until the oldest has waited the window (plus up to one sweep), then go as one turn; ask/decision answers, fired waits, a settle notice a person may be waiting on, a request to review a task and a review that asks for changes are sent `high` and never held (a review request still queued once the verdict is given is dropped, not delivered); **a new task held for a fresh session** (`session.fresh_on_task`), also held while the agent is busy so its running turn is not cut (both this and the next one also wait for a turn on Matrix or another channel of the agent's, and, with libreclaw 0.52.0 or newer, for a message there whose turn has not begun; since 0.111.0; after about ten minutes of that the mail goes to the old session, and a drop for age stays due); **everything held for an old session's reset** (`session.max_age_minutes`, since 0.86.0, 1440 by default for a coordinator in routing_mode agent): the session is dropped at the next turn boundary, before the next delivery (`session.aged_out` then `mailbox.fresh_session`). See `docs/mailboxes.org` "Notices held for a digest".

Item fields that matter: `from`, `to`, `room`, `task_id`, `reply_to`, `priority` (`low`/`normal`/`high`/`urgent`; urgent jumps everything; FIFO within a band; an unknown nickname is refused, not defaulted), `depth` (hops), `not_before` (set only by retry backoff), `expires_at`, `state`, `attempts`, `last_error`, `invites_reply`, `one_way`, `room_round`, `chain`, `model`, `consult`. States actually reached: `pending` -> `leased` -> `acked` or `dead` (`delivered`/`failed` are never written; seeing one is a bug).

| Behaviour | Rule |
|---|---|
| Lease | `attempts` counts at lease time, so a crash-looping message dead-letters instead of looping. Lease expiry returns it to `pending`. |
| Retry | backoff `backoff_seconds` << attempts (cap 6 shifts, ~32 min at default 30) + up to 25% jitter. `backoff_seconds: 0` means zero. An item made pending again (nack, reclaimed lease, requeue) is delivered when due by a mailbox timer (`items-due`), not left for the next drain (0.96.0). A held item whose lease ran out (`lease_seconds` < 60) is let go, not delivered twice. |
| Dead letters | after `max_attempts` (5; 0 = never dead-letter). Never swept. |
| TTL | `default_ttl_seconds` (604800 = a week) applied to every item; 0 = live until delivered/dead. Leased items never expire mid-turn. |
| Sweep | once a minute: expire, reclaim abandoned leases, reap `acked` rows older than 24 h. |
| Backpressure | depth = pending + leased vs `max_depth` (1000). `overflow`: `reject` (`mailbox-full`, do not retry), `drop-oldest` (lowest band first, logged), `block-sender` (`mailbox-busy`, retry later; never blocks a thread). Asked before anything is recorded: all recipients full = the send is refused, not in the history and not counted as a repeat (a turn's closing text, a held line and a task's settle notice are kept in the room, marked not delivered); some full = the others get it and the message is marked not delivered to the rest ("their mailbox is full"). |
| Idempotency | supported by the store, unused by the router: duplicate sends are duplicate items. |
| Corruption | a `mailbox.db` SQLite calls damaged (NOTADB/CORRUPT) is renamed `mailbox.db.corrupt-<unix-time>` and recreated (its messages are lost to the queue, not the agent). Any other open failure (disk full, busy, read-only) is refused with the reason and the file left alone (0.96.0). If it still cannot be opened the agent becomes a shadow ("its mailbox could not be opened: <why>"), and a message or task for it alone is refused with `agent-state` instead of counting as sent. |
| Paused account | an agent out of session allowance is deliberately not drained (draining would consume the queue unanswered). |
| Ended task | a pending/leased message to a finished task's assignee is dead-lettered (`the task has ended`) at the drain -- except `clawtilla`'s own notices, and (0.94.0) the operator's (`user`) messages that are not the task's brief, such as a decision answer: those are re-queued without the task, opening with "Task X has already ended". Every drop is logged with the item id. |

Fleet keys `orchestration.mailbox.{max_depth,overflow,max_attempts,lease_seconds,default_ttl_seconds,backoff_seconds}`; per agent the same without `orchestration.` (`mailbox.max_depth: 50` inside the agent).

```bash
clawtilla mailbox list AGENT          # pending items + queued follow-ups, "N waiting for delivery"
clawtilla mailbox dead AGENT          # dead letters with last_error
clawtilla mailbox requeue AGENT ITEM  # resets attempts, not_before, last_error, and the expiry
clawtilla mailbox ack AGENT ITEM      # discard a waiting or dead item; refused once handed over
clawtilla mailbox purge AGENT         # drop expired items now
clawtilla pause [AGENT] ; clawtilla resume [AGENT]   # hold delivery fleet-wide or per agent; turns in flight finish
```

Stuck-queue checklist (in order): anything queued? (`mailbox list`; 0 usually means delivered) -> connected? (`agent list` LINK up; else `config render AGENT`, `agent logs AGENT`) -> account out of allowance? (`agent logs`) -> deferred? (future `not_before`, read `attempts`/`last_error`) -> leased forever? (sweep returns it after `lease_seconds`, 300) -> dead? (`mailbox dead`) -> full? (symptom is at the sender). A stopped agent with QUEUE > 0 under `restart: on-failure` is stalled, not idle: start it, or set `runtime.restart: always` / `runtime.idle_stop_hours`.

**Queued follow-ups** are different: a message you send to an agent that is mid-turn in your conversation (for `routing_mode: agent`, mid-turn anywhere, since every room is one session; otherwise a turn in another room does not hold it) is held in daemon memory and delivered as one follow-up turn when that turn settles (unless `agents.steer: all` lets it join the running turn). `send` prints `Held: ... is mid-turn`. They appear in `mailbox list` (`follow_ups`), survive an interrupt, **not** a daemon restart, and have no ack/requeue.

**Held for a checkout turn:** while the agent is typing in a running task's own room and that task has a checkout, a mailbox item with no task id for a room that turn is not in stays queued (durable, in `mailbox list`) until the turn ends, so a third agent's DM never starts a second turn in that checkout. A checkout left running does not hold a later turn in another room. Items carrying a task id, and anything for the turn's own room, go on as usual.

**Turn records** (`mailbox.db`): every delivery is recorded until its turn ends. After a crash or daemon restart, `clawt_daemon_turns_recover()` reruns a cut turn **once** if nothing outward is known of it (prefixed with a `[clawtilla]` rerun line), otherwise posts an *interrupted* notice. Outward = `clawtilla_message_user`, exec on host/distrobox, external/desktop-input/exec-class tools, connector writes. Peer messages are inward. `agent stop` (and an approved rebuild) ends turns as interrupted with no rerun; `agent restart` reruns.

**Untaken deliveries** (since 0.88.0): a delivery is acked when it reaches the socket, and libreclaw says nothing until the turn's typing indicator rises. If the agent's link drops or is replaced while the agent has no turn running, every delivery no turn took goes back to `pending` (same message, no rerun line, per-turn model kept) and the next link's drain hands it over. Mid-turn nothing goes back, because libreclaw may already have it queued. If the link stays up and no turn takes a delivery within `orchestration.untaken_delivery_seconds` (120, 0 = off), the daemon publishes `turn.untaken` once (an error in every client's notifications, with the room) and does not resend. Remedy: `clawtilla agent restart AGENT`, or send the message again. An agent shown "working" with nothing in `agent logs` and no `turn.untaken` is not this case.

## Rooms

Agents are managed as chats; every conversation is a room. Transcripts persist per message to `<state_dir>/transcripts/<room>.ndjson` and are kept when a room is removed.

| Kind | Id | Notes |
|---|---|---|
| direct | `dm:<a>:<b>`, pair sorted (`dm:chief:user` is the operator's chat with `chief`) | made on demand, recreated at start from transcript files. Agent-to-agent chats do not appear in your chat with either; read them in Flow or `clawtilla room history dm:a:b`. Naming a room is not permission: tools refuse non-members. |
| session | `session:<agent>:<sid>` | one named conversation with one agent; not written into `rooms:`; see below |
| group | configured `rooms:` or `room create` | >2 members; mention rules and rounds below |

```yaml
rooms:
  - id: standup
    name: Standup
    members: [chief-of-staff, researcher, writer]   # the human is always implicitly a member
    require_mention: true      # default by shape: off for 2 members, on for 3+
    max_hops: 12               # overrides orchestration.max_hops (8) for this room, up or down
    max_chain: 3               # replies per thread per round; 0 = no cap
    turn_timeout_seconds: 0    # per-member budget; 0 = off
    catchup_messages: 20       # missed lines included when a member is named
    team: research             # sidebar placement only
    order: 10
```

```bash
clawtilla room list                     # id, message count, members
clawtilla room create ROOM [--members a,b]
clawtilla room add ROOM AGENT
clawtilla room history ROOM             # or dm:a:b; the last 50, --all for the whole of it
clawtilla room read AGENT|ROOM ; clawtilla room read --all     # clear unread in every client
```

Group rules (`docs/orchestration.org`, "Group rooms"):
- Every message is recorded; it is **delivered only to the members it names**. Naming nobody is the ordinary case and costs nothing.
- `@id` (case-insensitive, at a word boundary) or the exact bare id; a one-word display name counts. `zach@bob.com` does not mention `bob`. No markdown awareness (code fences still match).
- `@all` from a person, routine, trigger or the daemon reaches everyone; from an agent it reaches nobody (`clawtilla_post_room` refuses it). One `@all` in a 5-member room = 4 model turns.
- A **round** starts at each message from a person/routine/trigger (depth reset to 0, "Round N" divider). Within a thread a member answers once; a thread runs at most `max_chain` replies. A withheld mention is recorded with `skipped`/`skip_reason`, drawn under the message. `max_hops` remains the backstop.
- Group members default to `session.routing_mode: room` (an explicit `sender-room` is replaced); orchestrators keep `agent`.
- `turn_timeout_seconds` stops a member's turn and notes it; only a two-member room is *stalled* (needs a person to speak to clear it).
- Each delivery's preamble names the room, members and round, and asks the agent to pass `turn_room` on clawtilla tool calls.

## Named sessions

Several conversations with one agent. The main `dm:` room stays the main session and its routing does not change. Each extra conversation is a daemon-owned room `session:<agent>:<sid>` (the sid has no colon) plus a row in `<state_dir>/sessions.db`. Persona, managed regions, memories, skills and tasks are shared. The transcript (`transcripts/session:<agent>:<sid>.ndjson`) and the libreclaw conversation are per session. `forked_from` is a column and is always JSON null. Full text: `docs/sessions.org`.

Deliveries into a session room carry `session_key` `clawtilla:session:<agent>:<sid>:user`, and only when that agent's `control.hello` lists `session_key`. The main `dm:` room never gets one. libreclaw reads the channel up to the first colon, the sender after the last, and the room as everything between, so the sender stays `user` and the sid is not parsed as the sender. An agent whose hello does not list `session_key` or `session_drop` is never sent either.

`agents.sessions.max_open` (default 8) is enforced on `session.new`. A transcript for an agent that is not in the config is not restored. Transcripts past the cap come back archived, newest sid kept open; a row that already exists is not re-capped. 0 refuses a new session and restores every extra transcript archived. If the agent's link is up and its hello did not list `session_key`, `session.new` is refused: this agent's libreclaw needs 0.30.18 or later for a separate session. No link yet still creates the session. Archive hides the session, keeps the transcript, and drops the libreclaw conversation after `sessions.archive_drop_days` (default 7; 0 drops immediately). The sweep runs when that agent's link finishes hello, once an hour, and on archive, not on every list. A startup sweep finds no link yet and does not send the drop. Delete removes the room and the transcript and asks libreclaw to drop the session; it does not wait. The row stays hidden from `session.list` and is not given `dropped_at`. The sweep retries while the link is down, and after `busy`. A definitive refusal (`invalid`, `unsupported`, `absent`, `failed`), a room with no session key, an agent gone from the config, or a link that cannot drop, removes the row without a drop. A drop that lands removes it too. `session.reset` and `/reset` in that room drop that key only and wait for `chat.session_dropped` from that same agent. Another agent's answer is ignored. The link closing first, or 30 seconds with no answer, fails the reset and does not mark the row dropped. `agent.reset` still wipes every stored session. `/reset` in the main room keeps today's behaviour.

A drop that is `busy` tells the operator the session is mid-turn and nothing was cleared. `absent` is success. `invalid`, `unsupported` and `failed` are errors. IPC: `session.list`, `session.new`, `session.rename`, `session.archive`, `session.delete`, `session.reset`, and events `session.created`, `session.changed`, `session.deleted`. A list object has `agent`, `sid`, `name`, `room`, `last_ts`, `unread`, `archived` and `forked_from` (JSON null). CLI verbs are in [cli.md](cli.md). GTK, web and lrg show the same list in the header, with `last_ts` as a relative time on each row. Any `session.*` event for the agent on screen reloads that list, and a deleted session that is the one on screen switches back to the agent's main `dm:` room. GTK `Ctrl+Shift+S` cycles Main and the open sessions. `Ctrl+Shift+N` opens a new one.

## Sending

```bash
clawtilla send AGENT-OR-ROOM message words...     # IPC msg.send; quoting optional
clawtilla chat AGENT                              # interactive; Ctrl-D leaves
```

`send` reports where it went: `Queued for N recipient(s)`; `Queued: X is stopped, so it is held in the mailbox until the agent starts`; `Posted, and nobody was interrupted` (room message naming no member -- write `@id` or `@all`); `Held: X is mid-turn` (follow-up). Agents send with `clawtilla_message_agent` (optional `priority`, `reply: none` for one-way), `clawtilla_ask_agent`, `clawtilla_post_room`, `clawtilla_mailbox_reply`, and reach you with `clawtilla_message_user` (refused during a peer-started turn). A deliberate message earns one answer; the answer earns none (`invites_reply`). Details and budgets: [orchestration.md](orchestration.md).

## Attachments

- Agent -> person: `clawtilla_message_user` takes `attachments` (paths in the agent's own workspace, absolute or relative to it, 32 MiB each; anything outside, missing, or a link leading out is refused in one wording -- VENTURE #860). The daemon copies the bytes at send time into its state dir (not the exchange); an unreadable file is reported, not dropped.
- Agent -> agent: **no attachments argument**. Put the file in the exchange (`/mnt/clawtilla/exchange/shared/` or the sender's own dir) and name the path. See [computers.md](computers.md).
- Person -> agent: an attached file lands in the agent's exchange directory under a free name (a second `image.png` is `image-2.png`, 0.106.0); the message names the path to open, never guess it from the name.
- Person -> agent: every client refuses a file over 32 MiB when it is picked; put a larger one in a shared folder. A file listed `(could not be saved)` in a message did not arrive.
- One IPC frame holds about 5.95 MiB of file. Larger ones go in pieces since 0.101.0: `attachment.begin` {agent, name, bytes} -> `upload`; `attachment.piece` {upload, offset, data} until whole (the last answers like `attachment.put`); `attachment.abort`. To read one, `attachment.get` {id, offset} repeatedly until `bytes` are read; without `offset` a file over a frame is refused. At most 4 unfinished uploads and 64 MiB per connection, dropped when it closes. A daemon older than 0.101.0 has none of this, and the client says so: upgrade the daemon.
- The daemon's copy lasts as long as a transcript names it: a day's sweep removes unnamed ones over a week old, and a person's "Delete permanently" removes copy and exchange file together.
- Clients fetch with IPC `attachment.get`; the CLI (any size up to the limit):

```bash
clawtilla attachment list AGENT|ROOM
clawtilla attachment get ID [-o FILE|-]
```

## Notices (the bell) and mute

The daemon turns error/notice-tier events into rows in `<state_dir>/notices.db`, worded once for every client. Bell = unread conversations + decisions waiting + Grok jobs needing attention + unread alerts, minus muted agents. Pruned by `notices.keep` (500) and `notices.keep_days` (30). "X is degraded" is a notice and a push once per agent per `notices.degraded_cooldown_seconds` (600) and never in the stop drain; a repeat still publishes `agent.state` (with `repeat: true`), so clients redraw the state. An agent leaving the fleet by any route (a reload of a hand-edited config included) dismisses its open notices and publishes `agent.removed` once. To change an id use `clawtilla agent rename` (it moves everything); changing it in the config is remove + add, and the old id's rooms, tasks and sessions keep the old id.

```bash
clawtilla notices [--agent A] [--all]       # --all includes dismissed
clawtilla notices read ID|--all ; clawtilla notices dismiss ID ; clawtilla notices clear [--agent A]
clawtilla mute AGENT [--for 90s|30m|2h|3d] ; clawtilla unmute AGENT
```

Writes to `notices.db` run on the daemon's store writer. A `notice` verb answers, and `notice.changed` fires, only after the write is committed.

Mute: alerts arrive already read, the agent leaves every count, push/desktop notifiers skip it. It does not stop the agent or hold its messages. Stored in `notices.db` (survives restart).

## Daemon notices in a room

Messages from sender `clawtilla` (settled tasks, wait endings, interrupted turns, rebuild outcomes, incident reports) are the daemon's voice: depth 0, `invites_reply` false, quoted text escaped with `clawt_preamble_escape()` so nothing quoted can pose as `[clawtilla]`. A turn started by one sends no closing text anywhere.

## Change notes: a change to an agent is said in its chat

Since 0.74.0, when an agent changes another agent's configuration (or its own) -- a setting, a routine or trigger that runs as it, a mount, an integration, its skills or team -- the daemon records one compact note in the operator's chat with the agent that was changed: "Disabled routine Bass Pro watch / by oxpecker". It is found by comparing `clawtilla.yaml` before and after every save, so every writer is covered; fleet-wide keys (`defaults.*`, `orchestration.*`) are not about one agent and are not noted.

- **Who**: a tool call is its agent; an IPC request is the operator, unless the `clawtilla` CLI runs in an agent's shell (`CLAWTILLA_AGENT_ID` is set there), which is attributed to that agent "via the CLI" -- a label, never a permission. The same holds for a message, a reaction, a decision answer and a task made there (0.101.0): they are the agent's, not the operator's. A hand edit names nobody and is never noted.
- **Which**: `orchestration.config_notes`: `agents` (default: changes by agents and other fleets), `all` (the operator's too), `off`.
- **It is not a message to the agent.** Recorded, never delivered: no turn, no reply, no mailbox, never unread. **If the agent you changed must act on the change, tell it yourself** with `clawtilla_message_agent`; the note does not.
- Credentials and anything in `env:`/`credentials:` are never shown, only that they changed.
- Wire: message members `change` (a `ClawtChangeKind` nick) and `change_actor`; `clawtilla room history` prints the kind's icon in the sender column.

## Reactions (0.83.0)

- A reaction is an emoji on a message: `clawtilla room react ROOM MESSAGE-ID 👍` (or `:+1:`; `--remove` takes it back), IPC `message.react` / `message.unreact` `{room, message, emoji}`. One per sender and emoji; stored fully qualified.
- `clawtilla room history` prints each message's id and its reactions under it (`👍 2 (user, kudu)`). `room.history` entries carry `reactions: [{from, name?, emoji, ts}]`; the `message.reaction` event (`room`, `message`, `from`, `emoji`, `added`) is what clients redraw on.
- Kept as transcript annotation lines, not messages: a restart keeps them and they never count as unread.
- Rules for agents (emoji-only answers, the wake, the switches): orchestration.md "Reactions".

## Decisions and waits (overview)

- **Decisions**: `clawtilla_ask_decision` files a choice with a required default and optional reversibility window (hours) and the agent keeps going. Inside delegated work it goes to the delegating agent first (`clawtilla_decision_answer`). Lapsed ones settle as *defaulted* every 15 s (`decision.settled`). Policy asks have ids `policy-...`; rebuild requests `rebuild-...`.

```bash
clawtilla decision list [--all [--limit N] [--before NEXT]] ; clawtilla decision answer ID ANSWER
clawtilla decision dismiss ID ; clawtilla decision delete ID
```

- **Waits**: `clawtilla_wait_until` (kinds `url`, `file`, `task`, `computer`, `command`, `condition`; `condition` takes a `when` object, the same tree a conditional routine stores; `hours` default 24, max 168; optional `job`), `clawtilla_wait_list`, `clawtilla_wait_cancel`. The daemon looks, not the model; the ending is exactly one mailbox item into the room it was set from, or, for a wait set from a Matrix room on the agent's own channel, a turn in that Matrix conversation (since 0.82.0; falls back to the operator's chat, saying so, when the runtime cannot take it). Limit `orchestration.max_waits_per_agent` (10; `max_waits` per agent). URL waits refuse private addresses and are not offered to `gated`/`none` agents. Stored in `<state_dir>/waits/<id>.json`.

```bash
clawtilla wait list [AGENT] ; clawtilla wait cancel ID
```
