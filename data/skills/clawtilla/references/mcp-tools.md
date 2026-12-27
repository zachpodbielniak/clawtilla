# clawtilla MCP tools (1/2): how tools reach an agent, messaging, tasks, decisions

Every `clawtilla_*` orchestration tool registered in the `tools[]` table of
src/mcp/clawt-mcp-tools.c (121 names). This file covers the mechanics, the
permission gates, messaging, rooms, mailbox, delegation and tasks, and
decisions. [mcp-tools-2.md](mcp-tools-2.md) covers fleet management,
ephemeral helpers, routines and waits, memories, skills, computers, the
browser, web research, connectors, Grok and the office.

`scripts/list-mcp-tools.sh [REPO_ROOT]` prints the registered names, sorted;
diff it against these two files when a tool is added.

## How a tool reaches an agent

- The daemon writes `<workspace>/.mcp.json` with a `clawtilla` server entry:
  `clawtilla-mcp-server --agent ID --socket SOCK --token-file STATE/token`
  (src/agent/clawt-workspace.c). The agent's CLI discovers it the way it finds
  `CLAUDE.md`; libreclaw translates it for codex, grok and opencode.
  clawtilla owns the `clawtilla` key and every `clawtilla-*` key in that file;
  other entries are the operator's.
- `clawtilla-mcp-server` forwards each call to the daemon as a `tool.rpc`
  frame. The daemon decides the list (`clawt_mcp_tools_is_permitted()`) and
  runs the call. A tool the agent cannot use is **not offered at all** rather
  than offered and refused.
- The managed region `# BEGIN clawtilla tools` in the agent's `TOOLS.org` is
  generated from the same gate (`clawt_mcp_tools_describe_for_agent()`) and is
  the authoritative list for that agent. Anything else in TOOLS.org that
  names tools is advice, not an enumeration. `clawtilla_skill_list` and
  `tools/list` reflect live state.
- Plugins can add tools of their own (see [plugins.md](plugins.md)); they need
  no capability but still pass `tools.allow` / `tools.deny`, and are classed
  `external` for action rules.
- A list argument (`after`, `tags`, `members`, `options`, `settings`, `to`)
  is one string, comma-separated or one item a line, or an array of strings.
  Anything else in it is refused by name and nothing is done.
- `null` for an argument means it was not given, for every tool: an update
  leaves that field alone. An empty string clears a field that can be cleared.

## The gates

Checked in this order: capability (below), then the hop gate, then
`tools.deny` (always wins), then `tools.allow` (unset = everything that
passed). Agent-relative keys are written as an agent sees them; the schema
spells them `agents.<key>` (see [config-keys.md](config-keys.md)).

| Gate | Offered when |
|---|---|
| none | always (the daemon is present) |
| peer | the agent has peer comms -- every fleet agent does |
| assign | `chief_of_staff` is true, or `team_role` is lead (plus peer) |
| handoff | assign, and the daemon's handoff queue exists |
| retry | assign, and the incident desk exists |
| decision-answer | assign, and the daemon can take an answer |
| decision-inbox | the daemon has a decision inbox |
| fleet-admin | `tools.manage_fleet` true (default false, DANGEROUS) |
| ephemeral-spawn | `tools.ephemeral` true and the agent is not itself a helper |
| ephemeral-parent | `tools.ephemeral` true, or the agent still has helpers |
| office | `tools.office` true and not a helper |
| schedule | `tools.schedule` true (default true) and the routine store exists |
| routine-runner | the routine runner exists (a read; not withheld by `tools.schedule: false`) |
| waits | the wait manager exists |
| memory | the agent has a memory store (`memories.enabled`) |
| recall | `memories.recall` true and the transcript index exists |
| skills | at least one skill binding is active for the agent |
| skill-proposal | a skill library exists and `skills.max_proposals_per_day` > 0 |
| computer | the agent's computer object is not `none` (`computer.type`) |
| display | `computer.type` is `display` |
| display-input | display, and `computer.display.allow_input` |
| display-spawn | display, and `computer.display.allow_spawn` |
| screen | a screen: `computer.type: display` or `computer.desktop.enabled` |
| rebuild | `computer.type` is a machine clawtilla builds (container, vm, ...) |
| browser | `browser.mode` is not `none` (needs a `GSURF=1` build) |
| browser-scripts | browser, and `browser.allow_scripts` |
| browser-secrets | browser, and `browser.secrets` names at least one entry |
| web | a `libresearch` integration resolves for the agent |
| grok | a `grokbot` integration is shared with the agent |
| connector | a `connector` integration is bound to the agent |
| inbox | an `agentmail` or `stalwart` inbox is working for the agent |
| matrix | Matrix integration on `backend: matrix-glib`, its `tools_enabled` on (default), and the agent's hello listed `matrix_tools` (libreclaw >= 0.44.0 built `MATRIX_GLIB=1`); a rehearsal copy is judged as its live agent |
| never | never offered to an agent (the Grok bot's side) |

**Hop tools** (marked *hop* below) are also withheld when the turn's hop depth
is already `>= orchestration.max_hops`, or the root task's
`orchestration.tree_message_budget` is spent. The router still refuses a call
that arrives anyway.

**Action class** (`read`, `write`, `delete`, `message`, `exec`, `external`,
`desktop_input`, `fleet_admin`) is what `policy.rules` (`MATCH=MODE`, first
match wins; defaults from `defaults.policy.rules`) can name instead of a tool.
See [security.md](security.md).

## Per-turn rules

- **One message, one answer.** Between agents it is a request and a single
  reply; the exchange ends there. Say everything in one message. Use
  `reply: none` for a notice so the recipient's sign-off does not wake you.
  `orchestration.pair_message_budget` caps rounds per pair. See
  [orchestration.md](orchestration.md).
- **`clawtilla_message_user` is refused during a peer-started turn.** Work
  handed down a chain comes back up it; answer whoever asked.
- **Consultations withhold acting tools.** In a turn started by
  `clawtilla_ask_agent consult: true` or `clawtilla_delegate mode: consult`,
  every tool whose class is not `read` is denied, except
  `clawtilla_task_complete` (how the answer is reported) and
  `clawtilla_rank_candidates` (how a best-of reviewer answers).
- **Read-only routine runs** deny every non-`read` tool; report with
  `clawtilla_ask_decision` instead.
- **Conditional routines.** `clawtilla_routine_add` and `_update` take
  `kind` (`simple` or `conditional`), `every`, `when` (a condition object:
  a leaf, or `all` / `any` / `not`), `fire` (`on_change` or `while_true`),
  `cooldown`, `max_runs_per_day`, `once`, `expires`, `error_limit` and
  `notify_result` (`full`, `summary` or `none`, since 0.83.6). A
  conditional routine is checked by code and wakes you only when `when`
  holds: if you will only check something and usually find nothing, make it
  conditional, because it costs no turn until the condition holds. Passing
  `when` alone makes the routine conditional; a simple routine with `when`
  is refused, with the path of the bad field. `clawtilla_routine_test`
  (`id`, or `when` for a tree that is not saved) evaluates once and wakes
  nobody; `clawtilla_routine_history` (`id`, `limit`) reads the log of
  checks and the suppress reason (`expired`, `once`, `locked`, `cap`,
  `cooldown`, `edge`) and does not evaluate. Both are `read` class, gated
  by *routine-runner* (offered even with `tools.schedule: false`), and only
  for your own routines. The same tree is what `clawtilla_wait_until` takes
  as `kind: condition`. Trees and a cookbook: [routines-and-triggers.md](routines-and-triggers.md).
- **`turn_room`**: an agent can have a turn running in several rooms at once.
  Tools that depend on turn state accept `turn_room`, copied from the
  `[clawtilla]` line of the message being handled. Only needed with more than
  one conversation going; it is not where the tool acts, and is believed only
  while a turn is running in that room.
- Outward calls (`clawtilla_message_user`, `exec` on a host or distrobox,
  `external`, `desktop_input`) mark the turn, so a restart does not rerun it.

## Granting a permission

```bash
clawtilla agent set ID tools.manage_fleet true
clawtilla agent set ID tools.office true
clawtilla agent restart ID
```

- `agent.set` re-renders TOOLS.org at once and replies `restart_required`
  for any `tools.*` key (also `chief_of_staff`, `team_role`) when the agent is
  running: the CLI reads its tool list at session start, so restart it.
- A `computer.*` change marks the kept computer stale; it is rebuilt at the
  next start, never while the machine runs. Until then the computer gates
  answer from the old one; see [computers.md](computers.md). Integrations (web, grok, connector) are
  granted by scoping the integration to the agent; see
  [integrations.md](integrations.md).
- `tools.deny` / `tools.allow` hold tool names. Check the result in the
  agent's TOOLS.org region, not in the config.

## Messaging and rooms

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_message_agent` *hop* | queue a message to an agent (works if stopped); `agent_id` may be `AGENT@ALIAS` in a linked fleet, with `tools.federation`. For that or a Grok bot, `reply: none`, `consult` and a `priority` are refused (for a linked fleet `task_id` too): put it in the text. `grok:<name>`, or a configured Grok bot's name, creates a job instead and the report comes back from `grok:<name>` in that room; `clawtilla_grok_dispatch` is the old name for one release | agent_id*, body*, task_id (a task you gave them: reaches the session doing it, refused when there is none), reply (answer/none), priority (low..urgent), turn_room | peer | message |
| `clawtilla_ask_agent` *hop* | ask a question; answer arrives as a later message | agent_id*, message*, consult, turn_room | peer | message |
| `clawtilla_message_user` | say something to the human operator | body*, attachments, turn_room | none | message |
| `clawtilla_post_room` | post to a room; delivered only to @named members | room_id*, body*, reply, turn_room | peer | message |
| `clawtilla_create_room` | create a room you are a member of | room_id*, members* (comma-separated), name | peer | fleet_admin |
| `clawtilla_room_history` | recent messages of a room, or your DM with an agent id; each line leads with the message's `[id]`, reactions follow (0.83.0) | room_id*, limit | none | read |
| `clawtilla_react` | put an emoji reaction on a message; default the message that started the turn (0.83.0) | emoji*, message_id, room_id, turn_room | none | message |
| `clawtilla_unreact` | take back a reaction you put on | emoji*, message_id, room_id, turn_room | none | message |
| `clawtilla_list_teams` | teams, leads, members, running counts | -- | peer | read |
| `clawtilla_federation_peers` | the linked fleets: alias, name, owner, tier, health | -- | `tools.federation` | read |
| `clawtilla_federation_invite` | one-use invite at limited/untrusted (more trusted is the operator's) | tier, note, endpoint | `tools.federation` + `tools.manage_fleet` | fleet_admin |
| `clawtilla_federation_set_tier` | lower a linked fleet's tier at once; a raise becomes a `fed-tier-*` decision for the operator | alias*, tier* | `tools.federation` + `tools.manage_fleet` | fleet_admin |
| `clawtilla_federation_tag` | add/remove a linked fleet's tags | alias*, add, remove | `tools.federation` + `tools.manage_fleet` | fleet_admin |
| `clawtilla_federation_revoke` | end a link (the fleet is told) | alias* | `tools.federation` + `tools.manage_fleet` | fleet_admin |
| `clawtilla_mailbox_list` | messages waiting (empty while running: delivery acks) | limit | none | read |
| `clawtilla_mailbox_read` | read one mailbox message | message_id* | none | read |
| `clawtilla_mailbox_ack` | mark a message dealt with | message_id* | none | write |
| `clawtilla_mailbox_reply` | reply and acknowledge in one step | message_id*, body*, turn_room | peer | message |

See [mailboxes-and-rooms.md](mailboxes-and-rooms.md).

## Delegation and tasks

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_delegate` *hop* | hand work to an agent, get a task id; `agent_id` may be `AGENT@ALIAS` in a linked fleet (a proxy task here, with `tools.federation`; only task, title, reason and tags apply, and any other option is refused by name with nothing sent). `candidates` (`[{agent_id, model?}]`) or `n` plus `agent_id` (cycles `models`) opens a best-of: one brief, N attempts, one settle. Refuses `mode: consult`, `after`, both shapes at once, N above `orchestration.best_of_max` (4), a reviewer who is an attempt, `auto_pick` when the delegator would rank their own fan-out, and N × `orchestration.task_budget_usd` over a hard-stop project (named or inferred from `repo`) before any task exists, counting in-memory reservations for groups still open (not on the ledger; a restart starts them at zero). Omitted `review` uses the project's `review_by` when that person is not an attempt (a lead resolved to an attempt is discarded; with `auto_pick` the fall-through is the operator, never the delegator), else an attempt's. Thread is forced to `new`. Attempts are not told they are one of N. A model the assignee's provider does not run (the list `clawtilla_agent_options` prints; a provider with no list is accepted) refuses the call before any task exists and names the assignee, the provider, the name, and the names that provider runs. One bad name in `models` or `candidates` refuses the whole call. `title` names the task, and a best-of group and each of its attempts; without it the title is the first line of `task`. `ticket` (a VENTURE ticket number, `1691` or `"#1691"`) makes the task that existing ticket's work: the mirror reads it and takes it over (reference, status, assignee) instead of filing a second ticket; refused when an open task already holds it, with `candidates`/`n`, or for a non-number; a ticket that is gone or carries another reference is left alone and nothing is filed (mirror state `skipped`) | agent_id*, task*, title, reason, model, models, candidates, n, deadline_seconds, auto_pick, thread (standing/new), mode (work/consult), tags, after, ticket, review, repo, base, project, turn_room | assign | message |
| `clawtilla_rank_candidates` | the reviewer's verdict on a best-of group while it is `ranking` or `awaiting-pick`. `pick` is a completed candidate id, `accept` or `reject`. A pick that is not a completed candidate is refused and the group stays. Without `auto_pick` this records the recommendation and the operator's card (`best-of-<group>`) decides; with it the pick stands. If the reviewer is an attempt's current assignee the rank is refused and the card decides, even with `auto_pick`, and the pick is not recorded. `accept` uses the recorded recommendation | group_id* (or task_id), pick*, ranking, reasons, merge_suggestion | none | message |
| `clawtilla_handoff` *hop* | give a task you own to another agent, at turn end. Refuses a best-of group or candidate (cancel it and delegate again); the same refusal runs again when the queue drains | task_id*, agent_id*, reason*, turn_room | handoff | message |
| `clawtilla_task_retry` *hop* | re-queue a failed or stalled run (two retries per incident); not a best-of group | incident_id or task_id, reason, turn_room | retry | message |
| `clawtilla_task_link` | change what a waiting task is held `after` | task_id*, after*, remove | assign | message |
| `clawtilla_task_backlog` | write work on the operator's backlog without starting it (unassigned; origin is the caller) -- how a Point and Chat work item is logged when VENTURE is not | title*, details* | always | write |
| `clawtilla_task_review` | accept a result or send it back with notes; accepting a `stalled` task closes it as done, with the notes as its result | task_id*, accept*, notes | none | message |
| `clawtilla_task_list` | every task you delegated or hold, and their subtrees; a `stalled` one stays listed until somebody decides | agent_id, include_finished | none | read |
| `clawtilla_task_status` | how one delegated task is going; only tasks you gave, were given or review -- a scope, not a permission (any agent's `clawtilla task show` reads any task, decision ba0011f1) | task_id* | none | read |
| `clawtilla_task_result` | result of a finished task; same scope; a result in review is withheld from its delegator until accepted | task_id* | none | read |
| `clawtilla_why` | who wrote a line and why: commit, task, turn, agent, edit step, delegation chain, request (only your own tasks' checkouts or `provenance.agent_repos`; tasks, steps and request text from rooms you are not in are withheld) | path*, line*, line_end, repo, task | none | read |
| `clawtilla_rehearse` | run work against throwaway copies: reads real, outward calls stubbed, delegation reaches copies; returns the id, the report arrives as a message ([rehearsals.md](rehearsals.md)) | agent_id, brief, routine_id, trigger_id, payload, task_id, agents, budget_usd, max_turns | fleet admin | fleet_admin, **asks by default** |
| `clawtilla_task_cancel` | cancel a task you delegated and all it spawned, stalled ones too; an error naming the state when there is nothing to cancel | task_id* | none | delete |
| `clawtilla_task_complete` | report your assigned task done, with its result. Refused on a best-of group: ranking finishes it. While an inferred result of yours waits in `review` (0.95.1) it completes the task -- or, with a reviewer of the task's own, puts your report in front of them. On a `stalled` task you delegated or review (never your own) it closes it as done: say in result what was done and where | task_id*, result* | none | message |
| `clawtilla_task_progress` | keep your task open one more turn, with a note. Refused on a best-of group; report it on an attempt | task_id*, note* | none | message |
| `clawtilla_fleet_cost` | spend per agent and in total, and the per-task cap | -- | none | read |

- Ending a turn is otherwise taken as finishing the task; call
  `clawtilla_task_progress` when stopping for now.
- `delegate` assigns within your own team; cross-team work goes to the chief.
- See [tasks-and-projects.md](tasks-and-projects.md) and
  [spending-and-usage.md](spending-and-usage.md).

## Decisions

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_ask_decision` | file a choice for the operator without waiting | question*, options, default*, default_reason, reversible_hours, task_id | decision-inbox | read |
| `clawtilla_decision_answer` | answer a decision routed to you as delegator | decision_id*, answer* | decision-answer | message |

The asker states its default and carries on; the answer arrives later as a
message. File one only when the branches give materially different work or
the choice is not cheaply reversible.
