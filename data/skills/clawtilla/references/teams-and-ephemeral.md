# Teams, team tags and ephemeral helpers

Source docs: docs/orchestration.org ("Teams", "Incidents"), docs/team-tags.org, docs/ephemeral-agents.org, src/agent/clawt-team.c, src/config/clawt-config-schema.c. Key defaults: [config-keys.md](config-keys.md). Delegation rules: [orchestration.md](orchestration.md).

## Teams

Optional. A fleet with no `teams:` is one group where only the chief of staff assigns.

```yaml
teams:
  - id: research
    name: Research
    description: Reads sources and answers questions about them. Not for anything that writes code.
    color: "#7aa2f7"
    order: 10                       # lowest first; ties keep file order
    tags: [night-shift]             # see below
    skills: [lit-review]            # every member gets these
    broker_server: research-gw      # only with broker.enabled
agents:
  - id: chief
    chief_of_staff: true
  - id: lead-r
    team: research
    team_role: lead
  - id: reader
    team: research                  # team_role defaults to member
```

- Membership lives on the AGENT (`agents.team`, `agents.team_role`: `lead` | `member`), not in the team entry.
- `description` is what the chief reads (`clawtilla_list_teams` leads with it): say what the team handles and what it does not, not who is on it.
- `teams.skills` is additive with `defaults.skills` and the agent's own `skills` ([skills-and-teach.md](skills-and-teach.md)).
- Integrations can be scoped to a team ([integrations.md](integrations.md)). Incidents route to the failing agent's team lead ([orchestration.md](orchestration.md)).
- Being a lead or chief makes `session.routing_mode` default to `agent`.

### Who may assign

`clawt_team_may_assign()` is the one rule:

| From | May assign to |
|---|---|
| chief of staff | anybody (it leads every team) |
| lead | members of its own team only; a lead with no team assigns to nobody |
| member | nobody |
| an ephemeral helper's parent | that helper (whatever either one's team role) |
| anyone | never itself ("do the work rather than delegating it to yourself") |

Talking is never restricted: everyone may `clawtilla_message_agent`, `clawtilla_ask_agent`, share rooms. `clawtilla_delegate` is offered only to agents that can assign to somebody; the target is checked at call time; a cross-team refusal says to send it to the chief.

### Fleet warnings (not errors)

`clawtilla team list` prints them to stderr; the Teams page shows them:
- an agent on a team nobody declared (usually a typo);
- a team with two leads ("Only one may assign work; make the other a member");
- a team with members and no lead (only the chief can assign into it; not reported for the `ephemeral`-tagged team);
- a malformed tag, or a unique tag on two teams.

### Team CLI

```
clawtilla team list                              # leads, running/total, then warnings on stderr
clawtilla team create research "Reads sources ..."
clawtilla team set research description "..."    # keys: name, description, color, order
clawtilla team assign reader research            # member
clawtilla team assign lead-r research lead       # lead (sets agents.team and agents.team_role)
clawtilla team assign worker@lab research        # another fleet's agent (owned link only, never lead)
clawtilla team unassign worker@lab [research]    # off again
clawtilla team rm research                       # its agents become teamless; reassign them
clawtilla team tag list [--well-known]
clawtilla team tag add|remove <team> <tag>
```

### Members in another fleet (0.86.0, VENTURE #232)

- `teams[].remote_members: [AGENT@ALIAS]`. Only over an **active link at tier owned**; refused otherwise, with the tier named. A remote agent is **never a lead**. Checked against that fleet's last roster (a name it does not list, or no roster yet, is refused). One team per ref.
- The team's lead and the chief `clawtilla_delegate agent_id=worker@lab` like a local member -- no `tools.federation` needed (`federation_may_reach` still applies). It goes as a federation proxy task; spend is charged on the fleet that runs it.
- **Stale** (listed, with `stale_reason`, not assignable by anyone): link revoked/pending/gone/not owned, or the agent is off that fleet's roster. Computed on read, never written; comes back by itself. Remove with `team unassign`.
- Shown in `team.list` `remote_members` (`ref`, `fleet`, `tier`, `name`, `state`, `busy`, `stale`, `stale_reason`; not in `members`/`total`), `clawtilla team list`, the clients' team rows (`clawt_team_remote_members_label()`), `clawtilla_list_teams` ("From other fleets"), and TOOLS.org "Who is here" for the chief and the lead -- re-rendered as soon as a member is added or removed, or goes stale or comes back (link revoked, re-tiered, approved; the peer's roster changed); the reply to `team member add`/`remove` waits for the file. See docs/federation.org "One team across two fleets".

IPC: `team.list` (with `tags`, `warnings`, `remote_members`), `team.member.add` (`team`, `ref`, `lead`), `team.member.remove` (`ref`, `team`?), `team.create` (takes `tags`), `team.set` (`key`, `value`, or `values` array for lists; dispatches on schema type, so `tags` and `skills` are lists), `team.remove`. A role change needs `clawtilla agent restart <id>` (tool list read at session start).

## Team tags

A tag gives a team a job in the software, independent of its id/name: features look for the team *tagged* X, never *called* X.

- Syntax: lowercase letters, digits, hyphens; starts with a letter, does not end in a hyphen, at most 64 chars. Plugin tags: one `vendor:` prefix (`acme:night-shift`).
- Malformed tags in the file are kept and warned about; clients and `team.set` refuse them before writing.
- Unique tags: if two teams carry one, the FIRST in team order (`teams.order`, then file order) keeps it and the warning names both (`clawt_team_find_by_tag()`). Fix by removing it from the other.
- Any other valid tag is yours (shown as "(yours)"), acted on by nothing.

| Well-known tag | Unique | Used by |
|---|---|---|
| `ephemeral` | yes | where ephemeral helpers join. If no team has it, the first spawn adds `id: ephemeral`, name *Ephemeral*, to `clawtilla.yaml` |
| `office-custodial` | yes | the team that keeps the drawn office; never auto-created (`clawtilla office custodians install`, the Office page, or the chief). See [office-custodial.md](office-custodial.md) |

To put helpers on your own team: `clawtilla team tag add interns ephemeral` (and remove it from the auto-made team).

## Ephemeral helpers (since 0.55.0)

A temporary agent an agent makes for one separable piece of work, then reaps. For anything ongoing, create a real agent (`clawtilla_create_agent`, needs `tools.manage_fleet`).

### Lifecycle (agent side)

1. `clawtilla_ephemeral_spawn`: `description` (required, one line), optional `purpose` (its instructions), `name`, `provider`, `model`, `computer`, `container_image`. Returns its id; it is started.
2. `clawtilla_delegate` to it as to any agent. Its task is a child of the parent's turn task, so cancel cascades and tree budgets count it.
3. It answers; the task settles back as usual.
4. `clawtilla_ephemeral_reap` (`agent_id`, optional `force`): stopped, its own container destroyed, workspace and state removed, removed from rooms, `agent.removed` published.
`clawtilla_ephemeral_list`: each helper's purpose, running, open work.

### Gates and limits

| Key | Default | Effect |
|---|---|---|
| `agents.tools.ephemeral` | on for the chief (either spelling of the role), off for others; explicit `false` turns the chief off | may spawn; DANGEROUS flag (fleet import needs `allow_dangerous`) |
| `orchestration.ephemeral_max_per_parent` | 5 | helpers one agent may have (refusal lists them); 0 = none |
| `orchestration.ephemeral_max_fleet` | 20 | helpers fleet-wide; 0 = none |
| `orchestration.ephemeral_reap_reminder_hours` | 24 | one reminder to the parent after work is finished and nothing open; 0 = never |

- List and reap need only having helpers, so a parent whose `tools.ephemeral` was turned off can still clean up. Spawn and reap are action class `fleet_admin` (can be put behind approval: [security.md](security.md)).
- Enable for a lead: `clawtilla agent set research-lead tools.ephemeral true` then `clawtilla agent restart research-lead`.

### What a helper gets

- Copied from the parent: `runtime` (incl. `confine`, `network`), `model`, `tools`, `skills`, limits, `prompt_suffix`, `env`, `credentials`, the `libreclaw` passthrough (minus the parts below), a computer per the table below.
- Not copied: id, name, description, workspace, team/role, `chief_of_staff`, reviewer, `integrations`, `channels`, routines, face/colour, persona, projects, `computer.use` (a helper never runs on its parent's shared machine), `computer.container.name` (its container is its own), and from `libreclaw:` the parent's startup steps (`hooks.session_start`), `cron`, `heartbeat` and `channels`. Other `libreclaw.hooks` (e.g. `guardian`) are kept: they may be restrictions. It still gets integrations scoped to its team.
- Forced off: `tools.ephemeral` (no helpers of helpers), `tools.manage_fleet` (checked at offer and at call), and `runtime.autostart` (written `false`, so `defaults.autostart` cannot turn it back on). Since 0.94.0 the daemon's start starts a helper with open work (or one the hold says was running) anyway, and a failed helper start is retried 6 times in all before its open tasks are failed; the parent is told the first failure and the outcome (VENTURE #721).
- The same strip is applied to helpers restored from `<state_dir>/ephemeral.yaml`, so ones saved before 0.82.0 are corrected on the next start.

| Parent's computer | Helper default | Helper may ask for |
|---|---|---|
| none | none | none |
| host | host (same confinement) | none, host, container |
| display | none | none, container |
| container, distrobox | none | none, container |
| vm | none | none (a VM is never spawned) |

- `container` is refused to a parent on `host` or `display` whose `runtime.network` is `gated`/`none`, or whose commands have no network (`computer.host.confine: bwrap`, `allow_network: false`): a container is on podman's own network. Leave `computer` out instead.
- `provider` other than `claude-code`/`claude-tmux` is refused to a parent on one of those with an action rule that holds back a CLI's own tools (`Bash=deny`, `exec=ask`, ...): the rules do not reach other CLIs' own tools. The refusal names the rule; leave `provider` out.
- Both limits (provider, container network) are asked again at every start and after every config change: a helper that has become more than its parent is stopped or refused, its open tasks failed, the parent told, and `agent set` names it (`helpers_stopped`). The parent's current action rules also bind its helpers (the stricter of the two answers).

- Names: random `adjective-noun` (`turbo-narwhal`) unless `name` given (must be a valid, unused agent id; taken = refused).
- Team: the `ephemeral`-tagged team; for assignment its parent counts as its lead (the chief may also assign to it).

### Reaping rules

- Only the parent or the operator may reap. Open work (any unfinished assigned task) refuses the reap, naming the tasks, unless `force` (drops it).
- Nothing reaps automatically (not on a timer, not when a task finishes). One reminder notice per idle stretch (from the daemon, invites no reply); clients badge the helper amber ("done").
- Operator: `clawtilla agent reap <id> [--force]`, the inspector's *Reap this helper*; `clawtilla agent rm <id>` reaps with open work dropped.
- A removed parent's helpers are re-parented to the chief of staff, who is told.

### Persistence

Never written to `clawtilla.yaml` (no save, revision, export or fleet pack). Stored in `<state_dir>/ephemeral.yaml` (0600), restored at start and carried over in memory by every reload (the store's write is queued, so a reload never reads it back); an unrestorable entry is skipped with a warning. `clawtilla agent list` marks them `[ephemeral, <parent>'s]`, plus `done` when awaiting reap.

### Troubleshooting

| Symptom | Cause / fix |
|---|---|
| chief lacks `clawtilla_ephemeral_spawn` | restart it after upgrade; check `tools.ephemeral` not false and `tools.deny` |
| "you already have 5 ephemeral agents" | reap one, or raise `ephemeral_max_per_parent` |
| "a helper cannot have a 'host' computer when you have 'none'" | by design: give the parent the computer or create a real agent |
| helper still there after restart | by design until reaped |
| `ephemeral agent X (for P) did not start (attempt N of 6)` | start failed; retried after 5, 10, 20, 40, 80 s; fix the cause in the error (image, podman socket) and the next try picks it up. After the 6th its open tasks are failed (settling back to the delegator) and the parent is told; reap it or spawn another |
| two teams tagged `ephemeral` | remove the tag from one; the first keeps it meanwhile |
