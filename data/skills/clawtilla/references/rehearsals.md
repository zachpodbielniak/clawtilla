# Rehearsals: run it for real, stub only what leaves

A rehearsal (since 0.83.0, VENTURE #148) runs a piece of work against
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
| a past task | `clawtilla rehearse --task task-01m8...` | `task_id` |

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
| `route` | a message, question or delegation to an agent, sent to that agent's **copy** instead (made on first use, up to `rehearsal.max_agents`) |
| `stub` | would reach outside the fleet; answered `{"rehearsal": true, "would_have": ...}` and never made |
| `contained` | inward but would touch the live fleet (a decision card, a live room, a routine, a new agent, an agent outside the rehearsal); answered like a stub and never made |
| `denied` | refused, as it would have been for real |

- **Stub equals outward.** Exactly the calls the outward mark marks are
  stubbed, by the same classifier, at all three doors: clawtilla's
  tools, the CLI's policy hook, and a connector's relay. That covers
  `clawtilla_message_user`, `clawtilla_computer_exec` on the host, desktop
  input, external tools, and a connector tool whose name is not a read
  verb (`get_`, `list_`, `search_`...).
- An unknown connector tool is stubbed. Every connector call in the report
  is marked `judged: "by name"`.
- Which clawtilla tools *run* is an allowlist; every other registered
  tool is contained.

## What a copy is

- It keeps the agent's runtime, model, roles, team and skills.
- Its workspace is cloned (reflink, never a hard link; `tasks/` and
  `.mcp.json` are left out), and its memories are copied.
- It gets no integrations, channels, notifiers, broker server, browser
  or federation reach.
- It always runs under `runtime.confine: bwrap` and `runtime.network:
  gated`, and its egress reaches **only its model provider**.
- Its mounts are rebound read-only. It gets no exchange directory and no
  fleet default mounts.
- Its connectors are shims: a relay the daemon runs outside the box stubs
  their writes, and no credential enters the box.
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

Spend is charged to the origin `rehearsal:<id>`
(`clawtilla cost --by origin`), never to a real task's budget. At start
the daemon sweeps what a crashed daemon left behind, and prunes old
reports hourly.
