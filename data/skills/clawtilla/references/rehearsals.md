# Rehearsals: run it for real, stub only what leaves

A rehearsal (since 0.82.0, VENTURE #148) runs a piece of work against
throwaway **copies** of the agents it involves. Reads run for real. Every
call that would reach outside the fleet is recorded and answered with a
stub. What comes back is a report of what *would* have happened.
Full detail: `docs/rehearsals.org`.

## Start one

| Source | CLI | Tool (`clawtilla_rehearse`) |
|--------|-----|-----------------------------|
| a brief | `clawtilla rehearse --agent chief "Plan next week"` | `agent_id`, `brief` |
| a routine, now | `clawtilla rehearse --routine daily-brief` | `routine_id` |
| a trigger, with a sample payload | `clawtilla rehearse --trigger forge-push --payload push.json [--event push]` | `trigger_id`, `payload` |
| a past task (one from another fleet stays fenced as its words) | `clawtilla rehearse --task task-01m8...` | `task_id` |

- Options: `--agents a,b` (which agents' copies delegation may reach),
  `--budget USD`, `--max-turns N`, `--json`.
- `clawtilla_rehearse` is `fleet_admin` and is asked of the operator by
  default. It returns the id at once, and the report arrives later as a
  message. Finish your turn rather than waiting.
- In the clients: the **Rehearsals** page under Automation, and a
  **Rehearse** action on a routine, a trigger, a task and an agent.

## Read it

| CLI | |
|-----|--|
| `clawtilla rehearsal list` | every rehearsal kept, newest first |
| `clawtilla rehearsal show <id> [--json]` | the report: what would have left, every call, what each copy concluded, workspace changes, notes |
| `clawtilla rehearsal cancel <id>` | end a running one; its report is written |
| `clawtilla rehearsal rm <id>` | remove a finished one |

The report lives at `<state_dir>/rehearsals/<id>/report.json`, with a
transcript per room under `transcripts/`. IPC: `rehearsal.start`,
`rehearsal.list`, `rehearsal.get`, `rehearsal.cancel`, `rehearsal.delete`.
Events: `rehearsal.started`, `rehearsal.step`, `rehearsal.finished`,
`rehearsal.deleted`.

## What happens to each call

| Disposition | Meaning |
|-------------|---------|
| `run` | run for real: a read, or a write to the copy's own memory, mailbox or tasks |
| `route` | a message, question or delegation to an agent, sent to that agent's **copy** instead (made on first use, up to `rehearsal.max_agents`; the call waits while the copy is cloned off the daemon's loop) |
| `stub` | would reach outside the fleet; answered `{"rehearsal": true, "would_have": ...}` and never made |
| `contained` | inward but would touch the live fleet (a decision card, a live room, a routine, a new agent, an agent outside the rehearsal); answered like a stub and never made |
| `denied` | refused, as it would have been for real |

- **Stub equals outward.** Exactly the calls the outward mark marks are
  stubbed, by the same classifier, at all three doors: clawtilla's
  tools, the CLI's policy hook, and a connector's relay. That covers
  `clawtilla_message_user`, `clawtilla_computer_exec` on the host, desktop
  input, external tools, and a connector tool whose name is not a read
  verb (`get_`, `list_`, `search_`...) or has a writing word after one
  (`get_or_create_user`, `find_and_replace`, `fetch_and_store`,
  `read_reply`), or a joint (`or`, `and`, `then`, `with`, `plus`).
  A bare verb (`search`, `fetch`, `get`) is a write. `query`, `export`,
  `download`, `check`, `preview` and `status` are not read verbs.
- An unknown connector tool is stubbed. Every connector call in the report
  is marked `judged: "by name"`.
- Which clawtilla tools *run* is an allowlist; every other registered
  tool is contained.
- **Reviews stay inside.** `review` on a copy's delegation is mapped like
  `agent_id`: an agent becomes its copy, `lead` the live assignee's
  lead's copy, and `operator` (or anyone the rehearsal may not copy) is
  contained -- no review. A live delegation cannot name a copy as
  reviewer, and a reviewer set any other way is contained when the
  review is asked for.
- **Waits stay inside.** `clawtilla_task_progress` with `waiting_on` an
  agent on the other side of the rehearsal is refused (and recorded as
  contained), both ways: the daemon would ask that agent from the copy,
  and its answer would resume the copy's task.
- **The daemon's own sends stay inside.** Every message goes through the
  router's fence: a live agent is never handed a copy's message or one
  about a rehearsal's task, and a copy never gets a live agent's. The
  incident desk raises nothing for a copy, so no failure report reaches
  the live lead or the chief. Cross-talk summaries skip a rehearsal's
  events.
- A stub is told from a real answer by `result._meta["clawtilla/rehearsal-stub"]`,
  which only the relay sets; never by the answer's text.

## What a copy is

- It keeps the agent's runtime, model, roles, team and skills, so a
  lead's copy delegates under the same rule. No walk of the live teams
  counts it: it is never a second lead, and `clawtilla_list_teams`,
  `team.list`, the board, the office and the routine calendar leave it
  out. The agent id `rehearsal` is reserved.
- Its workspace is cloned (reflink, never a hard link; `tasks/` and
  `.mcp.json` are left out), and its memories are copied.
- It gets no integrations, channels, notifiers, broker server, browser
  or federation reach.
- It always runs under `runtime.confine: bwrap` and `runtime.network:
  gated`, and its egress reaches **only its model provider**.
- Its mounts are rebound read-only (a volume stays a volume), except one
  that holds the CLI's login (the home directory, `~/.claude` or below,
  however spelled: `~`, `$HOME`, `$XDG_*`), which is left out. It gets
  no exchange directory and no fleet default mounts.
- Its connectors are shims: a relay the daemon runs outside the box stubs
  their writes, and no credential enters the box. At most four relays
  run per copy and connector; a new session stops the oldest idle one.
- Its **CLI login is a private copy** (`<state>/logins/<copy>/`),
  bound where the CLI looks; the live `~/.claude` and `~/.claude.json`
  are never bound. MCP servers and history are left out of it. The copy
  can still read its credential; the report redacts it.
- A checkout for a copy's delegation is a `--no-hardlinks` clone.
- Its messages are rehearsal events (by sender, room and task): no
  plugin, automation, linked fleet or Grok bot sees them. Its tasks
  never reach the VENTURE mirror. A live agent cannot put a copy in a
  room; in a room the operator made with a live agent in it, the copy's
  posts are refused and recorded nowhere. A live room a copy was in is
  kept at teardown, and every open task of the rehearsal is cancelled
  then, not only the root.
- Its `memories.scope` is always `agent`: it never writes into a team's
  or the fleet's shared memories. It has no `crosstalk_summary`.
- Computers: `none`/`host` become a confined host computer; `container`
  becomes a fresh container (made on first use, where `computer_exec`
  is contained, because it cannot be taken off the network yet).

### Refused, naming why

- a VM;
- a shared machine;
- a distrobox or ssh computer;
- a CLI clawtilla cannot hook (anything but Claude Code);
- a machine without bubblewrap.

A copy is never run unconfined.

## Limits

| Key | Default | |
|-----|---------|--|
| `rehearsal.budget_usd` | 2.0 | the watchdog ends it here (`over_budget`) |
| `rehearsal.max_turns` | 40 | across every copy (`over_turns`) |
| `rehearsal.max_agents` | 4 | copies, the first included |
| `rehearsal.keep_days` | 14 | how long a finished report is kept |

A rehearsal's own `budget_usd` and `max_turns` must be numbers above
zero: `"nan"`, `"inf"`, `0` or a negative is refused, not replaced.

Spend is charged to the origin `rehearsal:<id>`
(`clawtilla cost --by origin`), never to a real task's budget. At start
the daemon sweeps what a crashed daemon left behind, and prunes old
reports hourly.
