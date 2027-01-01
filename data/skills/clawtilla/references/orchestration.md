# Orchestration: how agents work together

Source docs: docs/orchestration.org (the long version), AGENTS.md "Orchestration", src/config/clawt-config-schema.c. Every key's type and default is in [config-keys.md](config-keys.md). Sections: roles, choosing the verb, one message one answer, reaching the operator, sessions, rooms, merges, loop safety, turn hygiene, steering, consultations, ack check, cross-talk summaries, decisions, waits, handoffs, incidents, changing settings. Tasks themselves: [tasks-and-projects.md](tasks-and-projects.md). Teams and helpers: [teams-and-ephemeral.md](teams-and-ephemeral.md).

## Roles and who may assign

| Role | Set by | May assign (`clawtilla_delegate`, `_handoff`, `_task_retry`) | Default `session.routing_mode` |
|---|---|---|---|
| chief of staff | `agents.chief_of_staff: true` or `orchestration.chief_of_staff: <id>` (at most one; two claims refuse daemon start) | anybody | `agent` |
| lead | `agents.team: <team>` + `agents.team_role: lead` | members of its own team only | `agent` |
| member | `agents.team_role: member` (default) | nobody (may still message, ask, share rooms with anyone) | `sender-room` (`room` in a group room) |
| helper's parent | spawned it with `clawtilla_ephemeral_spawn` | its own helpers | unchanged |

- Assigning is gated; talking is not. A lead delegating outside its team is refused with "send it to the chief of staff".
- No `tools.delegate` key exists. To stop one agent delegating: `agents.tools.deny: [clawtilla_delegate]`.
- `chief_of_staff` does not grant agent creation; that is `agents.tools.manage_fleet` (dangerous, off). `agents.tools.ephemeral` is on for the chief by default.
- Tools an agent cannot use are not offered at all. Tool list is read at session start: after changing `tools.*` or a role, `clawtilla agent restart <id>`.

## Choosing the verb (for a chief or lead)

| Need | Tool | Notes |
|---|---|---|
| tell somebody something, no answer wanted | `clawtilla_message_agent` with `reply: "none"` | receiver's closing text goes nowhere; you are not woken |
| one answer to a question | `clawtilla_message_agent` (`agent_id`, `body`) or `clawtilla_ask_agent` (`agent_id`, `message`) | answer arrives as a new turn; END YOUR TURN, do not sleep/poll the room |
| an opinion that must not turn into work | `clawtilla_ask_agent` `consult: true`, or `clawtilla_delegate` `mode: "consult"` | consulted turn gets no tool that acts |
| work that takes a while | `clawtilla_delegate` (`agent_id`, `task`, optional `reason`, `model`, `thread`, `mode`, `tags`, `after`, `review`, `repo`, `base`, `project`) | returns a task id now; settle notice comes back to the room you delegated from |
| the same brief, N attempts, one pick | `clawtilla_delegate` with `candidates` or `n` (not both; not with `consult` or `after`) | one group, N checkouts from one base, one settle notice; see Best-of below |
| work you own that belongs to someone else | `clawtilla_handoff` (`task_id`, `agent_id`, `reason` required) | runs at your turn end; ownership moves |
| separable work, nobody suitable/free | `clawtilla_ephemeral_spawn` then `clawtilla_delegate` | reap when done |
| a human choice that changes the work | `clawtilla_ask_decision` (with a `default`) | keep going on the default |
| "tell me when X" | `clawtilla_wait_until` | costs no turns while pending |
| reach the operator | `clawtilla_message_user` | replying in a peer room does not reach them |
| who is here / free | `clawtilla_list_agents` (shows mid-turn), `clawtilla_list_teams` (read descriptions), `clawtilla_get_agent` | `running` is not `available` |
| what is my work doing | `clawtilla_task_list` (Delegated by you / Assigned to you / Handed on further; `include_finished`) | `agent_id` narrows to counterparties, does not search the fleet |
| is fan-out affordable | `clawtilla_fleet_cost` | all-time only |

Rules for delegation text: the assignee shares none of your context, under any routing mode. Put every constraint, scope limit and "do not" into `task`. Write team descriptions (`teams[].description`) and agent descriptions for the chief: what a team handles and does not.

`model`, each entry of `models`, and each `candidates[].model` must be a name that assignee's provider runs. The list is the catalogue `clawtilla_agent_options` prints. A provider with no list accepts the name. A bad name refuses the call before any task exists and names the assignee, the provider, the name, and the names that provider runs.

## One message, one answer

An AI CLI cannot end a turn without writing text, so routing decides whether that closing text goes anywhere:

| Turn started by | Its closing text |
|---|---|
| a person, routine, webhook/trigger | delivered |
| a peer's `clawtilla_message_agent` / `ask_agent` | delivered once, closes the exchange (unless the turn already messaged them: that message *was* the answer) |
| a message sent with `reply: none` | sent nowhere |
| `clawtilla_delegate` | the assignee's text becomes the task result |
| a notice about an open task to its assignee (a wait ending in the task's `task:` room, a resume, a delegator's decision answer) | becomes the task result, unless `clawtilla_task_progress` was called in that turn |
| another agent's answer, a settle notice, any other wait/decision notice | sent nowhere; act with tools |

- `invites_reply` rides the stored mailbox item, so it survives a restart. Anything past one answer must be a new deliberate tool call (counted by `max_hops` and the budgets).
- The first message an agent sends the asker from the turn their request started IS the answer; its closing text is then dropped. Sending more afterwards is a new request.
- A reply the CLI writes in several parts (text, tool calls, text) is one answer: the last part. Earlier parts are recorded in the pair's room, wake nobody and do not cross to another fleet (0.110.6). When the daemon cannot tell which is the last (the turn ended on a tool call, or `runtime.stream_steps` is off) the answer waits `orchestration.turn_reply_settle_ms`. A person still gets every part.
- `orchestration.answer_in_request_room` (default true): the answer wakes the asker in the conversation it asked FROM (your chat, a group, its Matrix room with libreclaw >= 0.30.4), as a clawtilla notice; the answer itself is recorded in the pair's `dm:` room. Off: the answer wakes the asker in the pair room (separate session, none of your context). "finished without an answer because its Stop hook refused every draft" arrives the same way (0.101.0): no answer is coming; ask again or do without.
- When woken in your chat by an answer: the closing text reaches the operator; do not also call `clawtilla_message_user` (one of the two is dropped).
- Operator's room is exempt: a reply there is always delivered.

## Reaching the operator

- `clawtilla_message_user` posts into the agent's room with the user (supports `attachments`: paths in the agent's workspace, absolute or relative, 32 MiB each, links out refused; bytes copied at send time on a worker, VENTURE #860). Agent-to-agent verbs have no attachments: put files in the exchange and name the path.
- Refused during a turn a PEER started (work came down a chain: report to whoever asked, the refusal names them). Allowed after an answer to the chief's own question to a worker, and in any turn a clawtilla notice started (settle notice, wait end) — that is how a chief relays a finished task.
- Text other than the daemon's is escaped: a line beginning `[clawtilla]` from a peer/webhook/tool result reads `[not from clawtilla]`. Only trust genuine notices.

## Sessions (routing mode)

`agents.session.routing_mode` (libreclaw's values): `sender-room` = one context per (room, sender); `room` = one per room; `agent` = one context for everything (serialised turns, nothing lost). Orchestrators default to `agent` so an instruction given in the operator's room is known when a peer's answer arrives. Changing it re-keys every session (fresh contexts once). An explicit `sender-room` on a group-room member is reported and replaced with `room`. Set: `clawtilla agent set <id> session.routing_mode agent`.

## Rooms

- Direct rooms: `dm:<a>:<b>` (pair sorted), made on demand, re-created at start from `<state_dir>/transcripts/*.ndjson`. Read a pair's talk with `clawtilla room history dm:a:b`, or as an agent `clawtilla_room_history` with an agent id. Naming a room is not permission: room history/post/recall/message all check membership.
- An agent's mailbox is EMPTY while it runs (delivery acks at the socket). Never conclude "no reply" from `clawtilla_mailbox_list`; use `clawtilla_room_history`.
- Group rooms (more than two members): `rooms.require_mention` defaults on. A message is always recorded, delivered only to members named (`@id`, case-insensitive; bare word exact; single-word display name counts). `@all` works only from a person/routine/trigger/daemon; from an agent it reaches nobody (refused loudly via `clawtilla_post_room`). Naming nobody is the normal way to take part.
- Rounds: a round starts at a message from a person, routine or trigger (depth reset to 0). Each answering member starts a thread; an `@mention` carries it on. A member answers once per thread; `rooms.max_chain` (default 3, 0 = no cap) caps thread length. Withheld mentions are recorded with `skip_reason` ("Not delivered to @x ..."). `rooms.max_hops` overrides the fleet hop limit for that room (may loosen) and is the backstop behind `max_chain`.
- `rooms.catchup_messages` (20): each delivery carries what the member missed. Pass `turn_room` on clawtilla tool calls when the preamble asks.
- Turn ownership per room: `rooms.turn_timeout_seconds` (0 = off, floor 60, counted in work, pauses on an open decision). Stalls a two-member room; in a group only yields that member.
- One `@all` in a five-member room is four model turns.

## Bursts, merges and held results

- libreclaw runs one turn per delivered message; five messages = five turns. Turn state (depth, origin, replies, task) is per delivery, per room.
- Results (peer answers, settle notices) waiting in one room are merged into one sectioned item (up to 16) and one turn; folded safely (deepest depth, replies if any, task only if all agree, any peer origin). Never merged: a person's message, a question, a one-way notice, a mention room's items, a per-turn model.
- Results for a room where the agent is mid-turn are HELD and handed over together when that room's turn ends ("one wake per parent"). Different rooms are never folded together.
- What is said to an assignee about its task (the task, comments, review notes, messages naming it) and cannot be steered into the turn running in that room -- it is on another task, or `steer: never` -- is HELD too, and everything waiting about one task is handed over as one turn, in the order written, the newest marked (up to 16 parts and `orchestration.max_message_bytes` of text; the rest is counted as "N newer" and follows). Each task gets its own turn. Not for a consultation, operator-typed chat, or a message about no task (clawtilla#149).

## Loop safety (all `orchestration.*`, 0 = disabled)

| Limit | Default | Counts | Renews | At the limit |
|---|---|---|---|---|
| `max_hops` | 8 | depth per turn (a turn is one depth; drops at a turn no delivery preceded) | new chain | hop tools (`message_agent`, `ask_agent`, `delegate`, `handoff`) NOT OFFERED; room/post/history tools stay; also caps task depth |
| `rate_limit_per_minute` | 30 | messages per sender, sliding 60 s | time | send refused |
| `max_message_bytes` | 1048576 | one message body's size (0.92.2) | -- | a client's or tool's message refused with the size; an agent's own answer cut with a note, never refused |
| `task_budget_usd` | 5.0 | provider-reported spend booked on the task and every ancestor, so one budget covers a fan-out. A best-of candidate's dollars are booked on that candidate and also walk up to the group (0.82.0). The group's own guard figure is that sum | never | messages on that task, or on any task in its tree once the root is over, refused: "Stop and report what you have" |
| `tree_message_budget` | 60 | deliberate requests per root task tree (one per call) | a task in the tree settling, except a best-of candidate; the group's finish renews once (before the settle notice) | hop tools withheld from that tree; alert `task.tree_budget` |
| `pair_message_budget` | 12 | rounds of requests between two agents (one per sender turn); groups not counted | a person/routine/trigger writing to either, or `pair_quiet_minutes` (30) of silence | request refused (not withheld; may ask others); alert `crosstalk.pair_budget`; in memory, restart resets |
| `cycle_window` / `cycle_seconds` | 10 / 300 | byte-identical (sender, room, task, body), except a handoff's notice, which is new each time the task moves; also the 6th near-identical (numbers stripped) | window expiry | refused, nothing stopped; an agent repeating it AGAIN after that refusal STALLS the room |
| `daily_fleet_budget_micros` / `daily_agent_budget_micros` | 0 / 0 | spend since local midnight | midnight or raised cap | new deliveries wait; see [spending-and-usage.md](spending-and-usage.md) |

- Answers are never counted and never refused by tree or pair budgets. Settle notices and daemon notices pass unmeasured. A stopped agent's tasks handed back in the delegator's name are not counted against the delegator (tree, rate, cycle, pair); stall, hops and task budget still apply.
- Every refusal publishes `message.refused`, a full mailbox's too (asked first). Check order: hops, budget, tree, rate, cycle; nothing counted for a refused message.
- `max_hops` refusal in a room says it is a room (long talk reaches it on its own); raise `rooms.max_hops` for that room rather than the fleet value.
- Change a fleet limit: edit `clawtilla.yaml` (`clawtilla config edit`, or by hand then `clawtilla config reload`); a reload reaches the loop guard. `orchestration.set` (IPC, clients' Orchestration page) sets `tree_message_budget` and `ack_check_model` live.

## Turn hygiene: what ends a stuck exchange

| Loop | What clawtilla does |
|---|---|
| two agents sending the same thing | first repeat refused, nothing stopped; the next one stalls the room, the tasks that run in it go `stalled` (`stopped_by` clawtilla), one alert. See below to restart |
| a turn producing nothing | watchdog interrupts it (only if `agents.runtime.turn_timeout_seconds` > 0) |
| a member holding a room | yielded (`rooms.turn_timeout_seconds` > 0) |
| one turn calling the same tool repeatedly | lives inside the CLI: counted and noted in the thread at `orchestration.repeat_thresholds` (default `5,10,20`, exact hits only; key = tool name + args), interrupted at the highest; `repeat_max_keys` 256 bounds the table. Empty list disables |
| a task not moving across turns | progress guard: 2 continuations in a row with no successful tool call, or 3 ending in the same error (failures that say nothing are not compared), end the task `stalled` (fixed numbers) |

Restarting an ended exchange:
- Only tasks that run in that room stop: a task's own room (`task:<id>`) if it has one, else the direct room of its delegator and assignee. Not other work either agent holds.
- Operator: `clawtilla send dm:a:b "..."` (that room, not your own chat with one of them) or `clawtilla task retry <task-id>` of any one of them. Either reopens the room and resumes every task stopped with it, once. Tasks stopped more than about a day ago need a retry each.
- Agent (delegator, lead): `clawtilla_task_retry`. The conversation stays ended; the task goes on in a room of its own. Do not delegate the same work again.
- A turn a person started on Matrix or another channel of the agent's counts from zero, whatever else the agent runs (0.110.4 with libreclaw 0.51.0; older ones take the deepest running turn).
- `max_hops` never refuses a `waiting_on` question or its one answer; the pair and tree budgets end a chain of them.

Watchdog details (`agents.runtime.*`, all off or permissive by default):
- `turn_timeout_seconds` (0 = off) counts ACTIVITY, not duration: a message, a `clawtilla_*` call, or a streamed step. A turn parked on an open decision is exempt. It is also rendered into libreclaw as `session.watchdog_timeout_seconds`, which caps total duration (budget + `busy_max_seconds` while the busy check is on).
- `busy_cpu_percent` (default 5, 0 = off): a process tree using that much of a core counts as alive (long builds/tests). `busy_max_seconds` (7200, 0 = no ceiling) bounds how long CPU alone keeps a silent turn alive. Does nothing for `runtime.type: embedded`.
- `process_timeout_ms` (0 = off): total CLI subprocess limit, rendered as libreclaw `ai.process_timeout_ms`.
- `first_reply_seconds` (20, 0 = never): not a stop. After that long with nothing shown, clients offer Stop or "Try <model> instead" (only `model.fallbacks` on the same provider and login). Needs `runtime.stream_steps` (default from `defaults.stream_steps`).
- A turn timeout fires: repeat counters dropped, turn interrupted, reason in the thread, waiting work `stalled`, grace timer force-releases.

Typing frames are a level re-sent every 25 s; the daemon derives turn edges from a per-room set (`clawt_agent_note_typing()`). Anything new that settles a turn must clear that set (see AGENTS.md).

## Steering into a running turn (`agents.steer`)

| Level | Steers into the running turn |
|---|---|
| `never` | nothing |
| `delegator` (default) | a message from whoever handed out the running turn's work |
| `peers` | as delegator + any other agent's message in the same room |
| `all` | as peers + the operator's own message in their chat with the agent |

Never steered, at any level: into another room's turn; anything in a group room; a held result or a daemon notice (exception: an answer handed back to an asker still mid-turn, at every level but `never`); a delivery naming another task or its own model; a consultation into an acting turn or vice versa (only the consulting agent may steer into a consultation). Engines: Claude Code, claude-tmux, codex on `ai.codex.transport: app-server`; libreclaw >= 0.30.0 advertising `steer`. Otherwise the message waits and becomes the next turn. A steered message is still a hop and passes the loop guard; it earns no separate answer. Without steering, operator messages typed mid-turn are held and delivered as one follow-up turn when the turn settles, and survive an interrupt (press stop after typing the correction).
Set: `clawtilla agent set <id> steer peers`.

A person's message held while their conversation's turn runs (not steered) is released when *that conversation's* turn ends, outside `routing_mode: agent` -- even while the agent works in another room -- and a later message is held behind one still held (0.96.0).

## Reactions (0.83.0)

- **Emoji-only answer to a person = reaction.** When the final words of a turn the operator started (sender `user`, no task) are 1-3 emoji and nothing else, they go on the message that started the turn as reactions, not a message. Grapheme clusters: a ZWJ family, skin tone, flag or keycap counts once; `:shortcode:` counts. "👍 done" is a message. Never for agent-to-agent messages, notices, or anything a task carries -- a task result is never a bare reaction.
- **Switches** (fleet `orchestration.*`, per agent without the prefix): `reactions` (default true; off = the emoji is a message), `reaction_wakes` (default true; off = a person's reaction is only recorded).
- **Tools**: `clawtilla_react` / `clawtilla_unreact` (emoji or `:shortcode:`; default target is the message that started the turn). `clawtilla_room_history` lines lead with `[message-id]` and list reactions.
- **Wake**: the operator reacting to an agent's message hands it `[user reacted 👍 (thumbs up) to your message: "..."]` from `user` (not recorded in the room).
- **Model told**: human-facing deliveries carry `reactions: true` on `chat.message_in` to a libreclaw >= 0.32.0 (hello feature `reactions`), which sends `LC_REACTION_TURN_SUFFIX` as that turn's ai-glib `turn-suffix`; TOOLS.org gets a short "Reactions" section while on.
- **Stored** as transcript annotation lines `{"annotates": id, "reaction": {...}}`; IPC `message.react`/`message.unreact`, `room.history` `reactions`, event `message.reaction`; federated shared rooms use `room.react`.

## Consultations

`clawtilla_ask_agent` `consult: true` or `clawtilla_delegate` `mode: "consult"`. The consulted turn is offered only `read`-class tools plus `clawtilla_task_complete` and `clawtilla_rank_candidates`; calls to acting tools (and the CLI's own Bash/edit via the `policy.check` hook, on claude-code/claude-tmux) are refused. Per turn, stored on the delivery, survives restart. Only the question is a consultation; the answer never makes the asker's next turn one. `consult` with `reply: none`, or an unknown `mode`, is refused. `consult` together with `candidates` or `n` is refused: a best-of is acting work.

## Acknowledgement check

`orchestration.ack_check_model` (empty = off; `provider/model`, an HTTP provider ai-glib reaches, e.g. a small Claude or ollama model). Considered only when the answering turn made no tool calls, its steps were streamed, the answer is <= 600 chars, it answers a peer's deliberate non-task message, not a mention room, not the operator's room. Verdict ACK skips waking the asker (answer recorded as "acknowledged (no wake)", noted in the asker's next delivery); NEEDS or any failure/timeout (8 s) wakes as normal. Set live: clients' Orchestration page (`orchestration.set`), or the file + reload. Worth turning on with `answer_in_request_room` and chatty agents.

## Cross-talk summaries (`orchestration.crosstalk_summary`)

- `chief` (default: only the chief's chat with you), `on`, `off`; per agent `crosstalk_summary`. `crosstalk_summary_to`: `source` (default: back where the request came from, incl. a Matrix room as `m.notice`) or `chat`.
- Covers pair `dm:` rooms, Grok-bot rooms, `task:` rooms, group rounds. Not routines, triggers, incident rooms, your own rooms.
- Ends when no turn runs in the room, nothing waits in a mailbox for it, no carried task is unfinished, and 15 s quiet; stale after an hour. Built from the record, no model call; recorded with `clawt_mailbox_router_record()` so it never reaches an agent, starts no turn, counts toward no limit. Optional rewrite: `orchestration.crosstalk_summary_model` (10 s, falls back).
- Not posted for an exchange whose answer was already handed back into your chat.
- Per-agent: `clawtilla agent set <id> crosstalk_summary on`.

## Decision inbox

- Agent: `clawtilla_ask_decision` (`question`, `options`, `default` required, `default_reason`, `reversible_hours`, `task_id`). The agent KEEPS WORKING on the default; an answer arrives later as a message and redirects. Bar: file only when branches produce materially different work or the choice is not cheaply reversible.
- Inside delegated work the decision is routed to the delegating agent first (`routed_to`); it answers with `clawtilla_decision_answer` (`decision_id`, `answer`). The operator sees it too and the first answer wins.
- Operator: `clawtilla decision list [--all [--limit N] [--before NEXT]]` (`--all`: settled ones too, 200 a page, kept `orchestration.task_retention_days`), `clawtilla decision answer <id> "<text>"` (free text), `clawtilla decision dismiss <id>`, `clawtilla decision delete <id>`; Decisions page; inline in the chat it was asked from. Outcomes stay distinct: answered, defaulted, dismissed. Answering twice is refused, and so is dismissing one already settled (0.96.0). Never your own: an agent answering what it asked, from its shell, is refused and told who can (0.101.0).
- Policy asks (action rules, see [security.md](security.md)) and review verdicts (`review-<task>`) land in the same inbox. A best-of that is waiting for a pick files `best-of-<group>` in the same inbox (accept the recorded pick, choose another completed candidate, or reject all). `auto_pick` still files that card, after the pick, as information.

## Best-of (since 0.82.0)

One brief, N attempts, one reasoned pick. `clawtilla_delegate` takes `candidates` (agent ids, duplicates allowed) or `n` plus `agent_id` (not both). `models` cycles with `n`; otherwise every attempt uses `model`. Cap `orchestration.best_of_max` (default 4). Each attempt is its own task and checkout from one pinned base, on a fresh thread, and is not told it is one of N. The group is assigned to the delegator. Exactly one settle notice comes back, folded like a merged delivery, when the pick stands or every attempt is rejected. Cancelling the group cancels every attempt; cancelling one attempt does not cancel the group. The reviewer is never one of the attempts. Omitted `review` uses the project's `review_by` when that person is not an attempt, else an attempt's `agents.review_by` when that person is not an attempt, else the delegator, or the operator when the delegator is an attempt. A project `review_by` that names an attempt, including a lead resolved to one, is discarded; with `auto_pick` the fall-through is the operator, never the delegator. `clawtilla_task_complete`, progress and fail are refused on the group, and a finished group cancels attempts still running. A candidate settling does not renew the tree budget; the group's finish does. The consult goes to the group's room only when the reviewer is a member and no other agent is, else the reviewer's direct room, else the card. A spilled diff is the fenced body plus the candidate id list. `review: "delegator"` names the delegator only when they are not an attempt. `auto_pick` is refused before any task exists when the delegator would be ranking their own fan-out. The reviewer calls `clawtilla_rank_candidates` while the group is ranking; the operator picks from the `best-of-<group>` card, `clawtilla task pick`, or IPC `task.rank`. A pick that is not a completed candidate is `INVALID_ARGUMENT` and the group stays. `orchestration.best_of_auto_pick` (or the call's `auto_pick`) lets the reviewer's verdict stand without a second card wait. If the reviewer is the current assignee of any attempt, the pick is not applied and not recorded, even with `auto_pick`; the operator's card decides. A handoff of the group or of a candidate is refused (cancel it and delegate again). A restart cancels attempts still running under a group that has already finished. `orchestration.best_of_deadline_seconds` (or the call's `deadline_seconds`, 0 = none) cancels attempts still open when the clock passes, then ranks what finished. If none completed, the group fails and the reason names each attempt. `orchestration.best_of_rank_seconds` (600) posts the card and moves the group to `awaiting-pick`. The card defaults after a day. Opening a best-of checks N times `orchestration.task_budget_usd` against a hard-stop project, including one inferred from the repository, subtracts in-memory reservations for groups still open, and refuses before any task exists; the refusal names the product. The reservation is not written to the ledger. Each candidate's share is released on its first charge or when it settles, the rest when the group finishes, and a restart starts the holds at zero. Candidate spend walks up to the group, so the attempts share one cap. `chosen` releases `after:`. The group's checkout keeps the winner's repository, branch and base, not the path. The long form is [tasks-and-projects.md](tasks-and-projects.md).

## Waits (`clawtilla_wait_until` / `_list` / `_cancel`)

| `kind` | Condition | Polled |
|---|---|---|
| `url` | `url` answers `status` (2xx default), optional `contains`; public addresses only (not one this machine or a neighbour on its network has), no credentials; not offered to `runtime.network` gated/none agents | 60 s, backing off to 15 min |
| `file` | `path` in workspace exists, or `changed: true` | 15 s |
| `task` | `task_id` settles | 15 s |
| `computer` | the agent's computer runs `true` | 60 s |
| `command` | `command` on its computer exits `exit_status` (no shell syntax) | 60 s |
| `condition` | `when` is a condition tree, the same one a conditional routine stores; or `kind` is a leaf name and the other arguments are that leaf's fields | 60 s |

`label` in the operator's words, `hours` default 24, max 168, optional `note`. A pending wait costs nothing; the agent is woken once with a closed-exchange notice into the room it set it from -- except in the `task:` room of an open task it is assigned, where the woken turn is a turn of the task: its closing text is the result unless it calls `clawtilla_task_progress`. A wait the assignee sets from a turn on an open task records that task (0.85.0): while it is pending, the end of the assignee's turn does not complete the task, whatever room the wait was set from, and the notice carries the task id. Limit `orchestration.max_waits_per_agent` (10; per agent `max_waits`). Files: `<state_dir>/waits/<id>.json`; a `condition` wait keeps its last look's observations there (`prior`), so `changed`, `for: N`, `minutes`, `event` and `git` compare across looks and restarts (0.96.0). A path that is a FIFO, socket or device is an error, never opened. Renaming the agent moves its waits (0.96.0). Operator: `clawtilla wait list [agent]`, `clawtilla wait cancel <id>`. Prefer a wait over a routine that polls.

## Handoffs (`clawtilla_handoff`)

Moves an existing task and its responsibility; delegation creates new work and keeps you responsible. Offered like assignment. Queued; runs at the caller's turn end (`clawt_daemon_turn_settle()`), everything re-read first; an interrupt drops the queue (`dropped`). Handing the same task to somebody else before the first has run replaces the first handoff (`dropped`), and one that runs after the task has already moved is `dropped`. The notice closes with the task's whole assignment text -- project brief, checkout paragraph, contract (0.96.0). A task held by `after` moves without starting: its new owner is told only when it is released, and the receipt says so. A task's own room (`thread: new`, a checkout) goes with it: the new owner is told and answers there, the giver is no longer in it. Refused: to the agent reviewing the result of a task in `review`, and past the hop limit (`max_hops`, the room's own if it has one) -- the task stays where it was. A task blocked with `waiting_on` moves still waiting; the new owner is told the question, then the answer (kept as a comment). Handed to the party it waits on, the wait ends. Receipts in `<state_dir>/handoffs.db`, read via `clawtilla_task_status`: `done`, `busy_gave_up` (still yours), `denied` (team rule, its reviewer, or a best-of group or candidate: cancel it and delegate again), `dropped`, `failed` (usually hop limit), `error`. Limits: `orchestration.handoff_max_per_turn` (4 waiting), `handoff_busy_retries` (3 turn boundaries, not seconds), `handoff_receipt_days` (2). The giver's undelivered mail follows the task: its brief is withdrawn (dead letter), other mail from the task's room is forwarded to the new owner marked "This was for GIVER" (kept back, undelivered, while the new owner cannot take mail). Handed back to an agent that had it before, the notice says so: an earlier brief that still arrives is the same work, done once. A brief already delivered costs the giver one turn, which does not start the task. A handoff that comes to nothing after its notice went out withdraws the notice; an agent that had read it is told the task "is not yours after all" -- stop there.

## Incidents: broken runs reach the lead

- Opened for a task that `failed` or `stalled`, an `unstartable` agent with work waiting, a `routine-failed` run. One per run (repeat failures count up: "broke 3 times"); resolved when the task completes or is cancelled. An agent crash fails its `running` tasks (pending stay queued). Cancels and `agent stop` are not incidents (delegators still get settle notices).
- `orchestration.incidents.enabled` (true); `orchestration.incidents.to`: `lead` (default; chief if no/two leads or no team), `chief`, `none` (recorded only). Never the failing agent, never the delegator.
- Filed in room `incidents:<team>` (or `incidents:+fleet`), "Problems to look at". Report is from clawtilla, depth 0, invites no reply, no task id; held while the lead is mid-turn. Log lines fenced as untrusted data.
- Retry: agent `clawtilla_task_retry` (`incident_id` or `task_id`, optional `reason`), only for runs it could assign, at most twice per incident; then tell the operator. Operator: `clawtilla task incidents`, `clawtilla task retry <task-id|incident-id> [reason]` (not counted; also reopens the ended room the task stopped with). Only `failed`/`stalled` are retryable; same task id is reopened, and a first delivery still waiting in the mailbox is replaced, not doubled. A best-of group is refused: delegate the work again.

## Changing orchestration settings: what each needs

| Change | How | Takes effect |
|---|---|---|
| fleet `orchestration.*` limits | edit `clawtilla.yaml` (`clawtilla config edit`) or the clients' Orchestration page | `clawtilla config reload` (edit reloads itself); `tree_message_budget` and `ack_check_model` via `orchestration.set` at once |
| per-agent override (`crosstalk_summary`, `crosstalk_summary_to`, `max_waits`, `daily_agent_budget_micros`, `mailbox.*`) | `clawtilla agent set <id> <key> <value>` | `agent set` replies `restart_required` when a restart is needed |
| `tools.*`, role (`chief_of_staff`, `team_role`), `tools.ephemeral` | `clawtilla agent set` | `clawtilla agent restart <id>` (tool list read at session start) |
| identity/persona text | edit persona files | `clawtilla agent reset <id>` (a resumed CLI is not re-handed its system prompt) |
| `session.routing_mode` | `clawtilla agent set <id> session.routing_mode agent` | re-keys sessions; each conversation starts fresh once |
| `rooms.max_chain`, `rooms.max_hops` | file or clients' Orchestration page | reload |

Diagnose with `clawtilla event list` (`message.refused`, `task.tree_budget`, `crosstalk.pair_budget`, `turn.timed_out`, `turn.untaken`, `task.stuck`), `clawtilla room history <room>`, `clawtilla activity`, `clawtilla task list`.
