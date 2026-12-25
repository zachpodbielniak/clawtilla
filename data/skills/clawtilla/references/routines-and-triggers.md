# Routines and triggers

A **routine** is a clock: a prompt, an agent, a schedule. A **trigger** is an event: a webhook delivery builds a prompt and hands it to the same runner. Both become a *delegated task* (visible in `clawtilla task list`, with a result). Podomation pods (reacting to fleet events) are in [routines-and-triggers-2.md](routines-and-triggers-2.md). Every key: [config-keys.md](config-keys.md). Sources: docs/routines.org, docs/triggers.org.

## Routines

```bash
clawtilla routine list                         # NEXT / LAST columns, problems
clawtilla routine add <id> <agent> [key=value ...]
clawtilla routine add <id> --agent A --conditional --every 10m \
    --when '<yaml or json>' --instructions '...' \
    [--fire on_change|while_true] [--cooldown D] [--max-runs-per-day N] \
    [--once] [--expires DATE] [--file routine.yaml]
clawtilla routine set <id> [key=value ...]     # keys are routines.* schema keys
clawtilla routine test <id>                    # one evaluation; wakes nobody
clawtilla routine history <id> [--limit N]     # checks, fires, suppress reason
clawtilla routine rm <id>
clawtilla routine run <id>                     # now; ignores schedule AND enabled
clawtilla routine calendar [--from D] [--to D] [--agent A] [--team T] [--disabled] [--expand]
clawtilla routine calendar --ics -o routines.ics   # RFC 5545, one VEVENT per run, stable UIDs
```

```yaml
routines:
  - id: morning-brief
    agent: scribe                # never the chief of staff unless isolate: true
    description: "Yesterday's commits"
    instructions: "Summarise the last 24 hours of commits; flag risky ones."
    schedule: weekdays           # manual|hourly|daily|weekdays|weekly|custom
    at: "09:00"                  # quoted or not, same value
    # weekday: monday            # for weekly
    # cron: "0 */6 * * *"        # for custom
    model: haiku                 # this run's turn only; not checked against the catalogue
    isolate: true                # room routine:<id> + own sender = own session (made at run; remade when a reply lands after a restart)
    catch_up: false
    jitter_seconds: 0            # random 0..N s delay, clamped at 3600
    max_start_failures: 3        # 0 = never turn off
    locked: false                # true = agent cannot change it
    directory: /work/repo        # a SENTENCE in the prompt, no chdir
    worktree: true               # machinery: per-run checkout (see below)
    read_only: false
    proactive: false
```

### Schedules

| Preset | Cron | Note |
|---|---|---|
| `manual` | none | only `routine run` |
| `hourly` | `0 * * * *` | `at: "00:20"` gives minute 20 |
| `daily` | `0 9 * * *` | `at` |
| `weekdays` | `0 9 * * 1-5` | |
| `weekly` | `0 9 * * 1` | `weekday` |
| `custom` | `cron` | five fields |

- Five fields only (min hour dom month dow); 4 or 6 fields refused at `add`/`set`. Ranges, lists, steps, names (`jan`, `mon`), Sunday = `0` and `7`, wrapping ranges (`22-2`, `fri-mon`) all work. A wrap with a step restarts at the field bottom: `23-4/2` = 23,0,2,4.
- **Day-of-month OR day-of-week**: when *both* are restricted either matches. `0 0 13 * 5` = the 13th *and* every Friday, not Friday the 13th. A day field starting with `*` stays a wildcard even with a step (`0 9 */2 * mon` = odd-dated Mondays).
- `add`/`set` judge the whole routine as the edit leaves it (0.105.0+): `kind: conditional` needs a `when`, `every`/`cooldown` must be durations, `expires` a date, `at` a time and nothing after it (`11:30pm` is refused). Blank = not set (`at` back to 09:00). A routine already broken can be renamed or disabled, not enabled, until it is mended. `kind=simple` drops `when`. A conditional one whose `when` or `every` cannot be read lists `never` and the reason.
- Local time: spring-gap minutes are skipped, autumn-fold minutes fire twice.
- "Next" searches 1464 days, so `0 0 29 2 *` works; `-` under NEXT for a `custom` schedule means it can never fire (`0 0 30 2 *`).
- A hand-edited bad schedule is **not refused or deleted**: one fleet warning at load (`clawtilla config validate` shows it), NEXT shows `never` with the reason, `routine.list` carries `problem`.

### What a run shares

Without `isolate`, the prompt goes from `user` into the operator's room: same libreclaw session (shared context), queued behind the conversation, visible in the operator's chat (libreclaw keys sessions on channel+room+sender, never thread). Point routines at an agent nobody chats with, or set `isolate: true` (output then lives in the task result / Flow tab). If the `routine:<id>` room cannot be made, the run silently falls back to the shared path; check `clawtilla room list`.

The agent's prompt is the instructions plus a note that nobody is waiting: do the work, and use `clawtilla_message_user` only if blocked. Notify integrations' `quiet_hours` still hold those messages; there is no per-routine exemption (use a second notify instance). See [integrations.md](integrations.md).

### Read-only and proactive

- `read_only: true`: always runs in `routine:<id>`, which offers only `read`-class tools (listing, search, recall, `clawtilla_web_*`, `clawtilla_ask_decision`); the CLI's own Write/Bash refused by the Claude Code PreToolUse hook. Only on `claude-code` / `claude-tmux`; on other backends the run fails with that reason.
- `proactive: true` implies read-only and, with no instructions, sweeps integrations, connectors, mailbox and tasks, filing each finding as a decision. See [security.md](security.md).

### catch_up and run state

- Routines fire only while the daemon runs. A missed slot shows `missed: due ..., but the daemon was not running`; missed is not failed.
- A `last_run` (or a conditional routine's last check) more than five minutes in the future means the clock was set back: the schedule counts from now, nothing is owed, and the daemon's log says so once (VENTURE #1024). Older daemons stay silent until the clock reaches it.
- `catch_up: true` runs **once** at daemon start however many were missed. A schedule counts from when the routine came to be on it: adding one, or moving its time, never runs it for a time already past. Off by default.
- Run state: `<state_dir>/routines.yaml` (0600), never `clawtilla.yaml`: `last_run`, outcome (`ok|failed|missed|never`), detail, task id, start-failure count/error, edit fingerprint, and (0.78.0+) the per-time `history` the calendar reads. Unparseable file = warning + empty slate (nothing catches up).

### The Schedule calendar (0.78.0+)

"What happens at 09:00 tomorrow, and how did Tuesday go", fleet-wide. IPC `routine.occurrences {from, to, agent?, team?, include_disabled?, collapse?}` and `routine.upcoming {limit?, agent?, team?}`; fields in docs/ipc-protocol.org, meaning in docs/routines.org "The Schedule calendar".

- Times on the wire are UTC; every reply has `time_zone` (the daemon's zone). Show times in *that* zone: schedules fire in daemon-local time.
- Expansion is `clawt_cron_next()` repeated, so DST matches the scheduler: Detroit hourly = 23 runs on the March change day, 25 on the November one; a 02:30 daily skips the spring day, a 01:30 one fires twice in autumn.
- Past `status` comes from the runner's history in `routines.yaml` (`history:` per routine, kept `daemon.routine_history_days`, max 2000 lines) joined with the run's task: `ok` (task completed), `failed` (could not start, or task failed/stalled), `running`, `skipped` with `reason` `daemon_down` / `catch_up` / `agent_stopped` (+`queued: true`) / `refused` / `cancelled`, `due` (`next_tick` for 2 minutes, or `jitter`), `unknown` (`no_record`, or `not_tracked` for libreclaw crons). Future = `upcoming`. Jitter is `earliest`..`latest`.
- A late tick or a restart still runs once, against the *latest* due time; the earlier times are kept as missed (or `caught-up` for `catch_up` routines). Times before the routine's last edit are not counted as missed.
- Run now and old-schedule runs appear as they happened (`kind: manual` for Run now).
- `collapse: true` folds 3+ runs of one routine on one local day into a `groups` entry: `label` ("every hour, 08:00-18:00"), worst `status`, `statuses` counts, member `occurrences`.
- libreclaw `cron:` jobs from an agent's `libreclaw:` block are laid out as `source: libreclaw-cron` (read-only; past ones `unknown`); `interval_seconds` jobs, and routines checked by `every` (`source: routine`), go to `unscheduled`. Runtime-added libreclaw jobs are not seen. Triggers never appear.
- Bounds: `daemon.calendar_max_days` (62), `daemon.calendar_max_occurrences` (5000); past either the request is refused, naming the bound (and the busiest routine).
- `routine.upcoming`'s first run of each routine == `routine.list` `next_run` (same function).

### Model, worktree, jitter

- `model`: rides the mailbox item, applied by libreclaw when the turn starts, agent's own model restored after. Unknown names fail the run, not the save.
- `worktree: true` (0.39.0+): `directory` must be a git repo on the host; each run gets `tasks/<task>` in the agent workspace on branch `clawtilla/<task>` (git worktree when unconfined on host, hard-linked clone for bwrap/container/VM/distrobox). Checkout failure fails the run. Not for ssh hosts or remote podman. Removed after `orchestration.checkout_keep_days` unless dirty; branch kept. `clawtilla task diff` shows the changes. See [tasks-and-projects.md](tasks-and-projects.md).
- A routine's or trigger's prompt is never the operator's typed words: it goes with `overrides: false`, so a `$OVERRIDE(...)` in it stays text and (libreclaw 0.45.0, clawtilla 0.96.0) no libreclaw command runs from it -- no `!mark`, no config `commands:` entry; `!help` lists only what may run. Use `model` for a per-run model; run commands by typing them.
- `jitter_seconds`: delays scheduled runs only; `routine run` and catch-up start at once; survives a reload (holds the id).

### Conditional routines

A **simple** routine wakes the agent on every tick (a model turn each time). A **conditional** one (`kind: conditional`) is *checked by code* on `every` (`30s`, `5m`, `1h`, `2d`) or on the cron schedule, and wakes the agent only when `when` holds. If you will only check something and usually find nothing, make it conditional: it costs no turn until the condition holds. Keep it simple when the run is the point (a 09:00 digest) whatever changed. `kind: conditional` needs `when`; a simple routine with `when` is refused. Catch-up does not apply.

```yaml
routines:
  - id: price-watch
    agent: hornbill
    kind: conditional
    every: 15m                  # agents: floor is tools.schedule_min_minutes
    fire: on_change             # default; or while_true
    cooldown: 1h                # min gap between wakes
    max_runs_per_day: 3         # 0 = no cap
    once: false                 # true = switch off after the first wake (locked keeps it on)
    expires: 2026-12-31         # last local day it may wake
    error_limit: 3              # ERROR checks in a row before the incident; 0 = never
    when:
      kind: script_file         # one tree: a leaf, or all / any / not
      path: scripts/price-watch.sh
      args: ["150"]
      stdout_matches: "^HIT"
    instructions: "A target was hit; say which."
```

- **Tree**: `all: [..]`, `any: [..]`, `not: {..}`, or a leaf (`kind` plus its fields, `for: N` = true on N checks in a row). Results are TRUE, FALSE or ERROR. **ERROR is not FALSE** and never wakes: a timeout, a crash, a missing service, a refusal. It keeps the baseline a leaf compares against (commit, checksum, event cursor), so nothing that changes meanwhile is missed; only `for:` starts again. An unknown field is refused with its path (`when.any[1].stdout_matches: bad regex`). A `command` or `script_file` with no `expect_exit`, `stdout_matches` or `stdout_json` is never FALSE (exit 0 TRUE, else ERROR), so under an odd number of `not`s it is refused (`when.not: ...`): write `expect_exit: 1` to mean "grep found nothing".
- **Leaves**: `command` (argv, on the agent's computer; `expect_exit`, `stdout_matches` (a regex that does not compile, or that PCRE2 aborts, is ERROR, and `not` does not invert it), `stdout_json {path, op, value}`; a boolean equals the word `true` or `false`), `script_file` (workspace file + `args`), `url`, `file` (`path` or `glob`, `exists`, `changed`, `mtime_within`, `count` + `count_op` words or `>=` `>` `==` `<=` `<`; content, daemon-read, `path` only: `contains` + `ignore_case`, `matches`, `lines_matching` + count, `table: org|markdown|csv` + count; 1 MiB UTF-8, CRLF to LF, missing file is FALSE, oversized or non-UTF-8 is ERROR; regex is per line, 2048 bytes and 100000 lines or ERROR, because GRegex has no PCRE2 match limit; `json_path` and `yaml_path` are the `stdout_json` probe (`path op value`, dotted path and `[index]`, not jq; `length` after a list is its element count; for example `json_path: "items.length >= 1"`, or `path: items.length` with `op: ">="`); a missing path is FALSE, malformed text or a step through the wrong type is ERROR, an invalid path is refused at save naming the field, and the two cannot both be set; **relative to the agent's workspace**, no absolute, `~`, `..` or symlink out; a FIFO, socket or device is ERROR, never opened for a read), `time_window` (an overnight window belongs to the day it opens on), `agent` (`state` running/stopped/idle/busy/error, `minutes` for idle/busy, `queue`), `computer`, `task` (`assignee`, `state`, `project`, `age` is a *minimum* age, `count`, `op` as a word or a symbol), `decision`, `mailbox`, `event` (`agent` = the subject or the `agent` detail), `routine` (`last: succeeded|failed` is how the run's task ended; still running is false for both), `git`, `crispy` (`code` or `path`; last stdout line starts `true` or `false`), `venture` (`type`, `filter`, `q`, `older_than`, `count`), `usage` (`measure` plan/cost/project), `integration`, `connector` (`state`, `expires_within`), `inbox` (`from` and/or `subject` -- text each contains --, `inbox` label, `within` default 1h; reads the store; the match is claimed, so its delayed wake is skipped, only when the check wakes you). Fleet-wide reads need chief of staff, a team lead, or a policy rule.
- **Firing**: `on_change` wakes on the false-to-true edge only (ERROR leaves the edge alone); `while_true` wakes on every true check. A true check is suppressed, in this order, by `expired`, `once`, `locked`, `cap`, `cooldown`, `edge`; the reason is logged. The wake carries the evaluation as fenced `untrusted-condition-output` data (8 KiB): data, not instructions.
- **Try it first**: `clawtilla routine test <id>` (or `clawtilla_routine_test`) evaluates once, prints each leaf, wakes nobody, saves nothing; `clawtilla routine history <id> [--limit N]` (or `clawtilla_routine_history`) reads the log (newest 200) and does not evaluate. `agents.tools.condition_exec_limit` (10) caps `command`/`script_file`/`crispy` leaves per agent.

#### Cookbook (short form; full YAML and CLI in docs/routines.org "Cookbook")

| Agent | Wants | Tree |
|---|---|---|
| hornbill | price-watch script says hit | `script_file` + `stdout_matches: "^HIT"`, `every: 15m`, `on_change` |
| hornbill | watchlist.org gained a data row, no computer | `file {path: watchlist.org, table: org, count: 1, count_op: ">="}`, `every: 15m`, `on_change`; header+separator alone is 0 rows |
| oxpecker | a forge task failed, or a coder idle 30 min with a backlog | `any: [task {state: failed, count: 1}, all: [agent {agent: springbok, state: idle, minutes: 30}, task {assignee: oxpecker, state: pending, count: 1}]]`, `cooldown: 1h` (`task.age` has no upper bound, so no "in the last hour") |
| gnuisaince | VENTURE token expires within 14 days | `connector {connector: venture, expires_within: 14d}`, `every: 6h`, `cooldown: 1d` or `once: true` |
| elephant | more than 5 files in the notes inbox | `file {glob: notes/00_inbox/*, count: 5, count_op: gt}`; the path must be inside the workspace, else a `command` leaf with `find ... \| wc -l` |
| chief-of-staff | nag while spend stays high | `usage {measure: cost, usd_above: 20}`, `fire: while_true`, `cooldown: 6h`, `max_runs_per_day: 3` |
| elephant | a test no leaf expresses | `crispy {timeout: 20, code: \|...}` printing `true: msg` / `false: msg` on its last line |

CLI: `clawtilla routine add <id> --agent A --conditional --every D --when '<yaml or json>' --instructions '...' [--fire ..] [--cooldown D] [--max-runs-per-day N] [--once] [--expires DATE]`, or `--file routine.yaml`.

### Agents scheduling themselves

Tools: `clawtilla_routine_list` (always offered), `clawtilla_routine_add`, `clawtilla_routine_update`, `clawtilla_routine_remove` (unless `tools.schedule: false`), plus `clawtilla_routine_test` and `clawtilla_routine_history` when the runner exists (still offered with `tools.schedule: false`; no new agent IPC verb, they arrive on `tool.rpc`). If you will only check something and usually find nothing, make it conditional: it costs no turn until the condition holds. Enforced: only routines whose `agent` is itself; not `locked` ones for a change (test and history may read a locked one); settable fields are instructions, description, schedule/at/weekday/cron, enabled, isolate, read_only, catch_up, jitter_seconds, model, and kind, every, when, fire, cooldown, max_runs_per_day, once, expires, error_limit -- never agent, locked, directory, worktree. Caps: `tools.schedule_limit` (8 routines on the agent, operator's included) and `tools.schedule_min_minutes` (15, checked over the next 200 runs, and the floor for `every`). Agents cannot create triggers.

### Failure handling

**Unstartable computer**: a run to an agent in `error` because its computer refused retries the start in the background; after `max_start_failures` consecutive refusals the routine sets `enabled: false` (written to `clawtilla.yaml`), raises an alert, publishes `routine.turned_off`. Re-enable: `clawtilla routine set <id> enabled=true` (any edit, including a hand edit, resets the count).

**Incidents** (`orchestration.incidents.enabled`, `orchestration.incidents.to`: `lead|chief|none`): one per *routine*, reported to the team lead (or chief of staff) in the team's "Problems to look at" room:

| Cause | Kind |
|---|---|
| refused before becoming a task (agent gone, read-only on ungated CLI, room failed) | `routine-failed` |
| task failed (delivery refused, agent crashed) | `failed` |
| stopped by turn watchdog or room budget | `stalled` |
| computer would not start | `unstartable` |

Retry with `clawtilla task retry <incident-id>`, the `clawtilla_task_retry` tool, or Retry in a client (same path as Run now; refused while the last run is going; refused for `unstartable` -- fix the computer). A completed run resolves it. Run now is marked by hand, so the loop guard's cycle detector (`orchestration.cycle_seconds`) skips it; a refused Run now is returned as an error and its task cancelled, not an incident. See [orchestration.md](orchestration.md).

Events: `routine.ran` (a run *started*; never a failure), `routine.changed`, `routine.turned_off`, `task.changed` (success/failure shows here).

## Triggers

Receiver is off by default and binds loopback + tailnet address only (never `0.0.0.0`). Paths: `GET /health`, `POST /hooks/<endpoint>`. Listener binds at daemon start: restart after enabling. A port over 65535 is refused when set, reported by `config validate`, and never listened on.

```yaml
daemon:
  webhook_enabled: true
  webhook_port: 8788
```

```bash
clawtilla trigger list                       # state: NO KEY > unverified > off > on
clawtilla trigger add <id> <agent> [key=value ...]   # prints endpoint + secret ONCE
clawtilla trigger set <id> [key=value ...]
clawtilla trigger rm <id>
clawtilla trigger rotate <id>                # new secret AND new endpoint; switched off, back to pending
clawtilla trigger capture <id>               # the handshake body
clawtilla trigger test <id> [--run]          # preview expanded prompt / send synthetic
clawtilla trigger check <id> [path=value ...]  # try a match filter on newest body, list fields
clawtilla trigger deliveries [id]            # receipts
clawtilla trigger replay <id> [receipt] [--run]  # explain; --run needs explicit receipt
```

### Setup sequence (every trigger)

1. `trigger add` (secret cannot be supplied: `secret=` is refused). 2. Register `http://<host>:8788/hooks/<endpoint>` (endpoint, **not** id) with the secret at the sender. 3. Send a test delivery; first authenticated one is `captured`, not run. 4. `trigger capture <id>`, read it. 5. `trigger set <id> enabled=true` (refused before a capture). A hand-written entry with no `secret:` block shows `NO KEY` and refuses everything: run `trigger rotate <id>` to mint one into `secrets.dir`.

### Providers (`triggers.provider`)

| Provider | Auth |
|---|---|
| `forgejo` | `X-Forgejo-Signature` HMAC-SHA256 hex, no prefix (also accepts Gitea/GitHub headers) |
| `gitea` | `X-Gitea-Signature` |
| `github` | `X-Hub-Signature-256: sha256=<hex>` |
| `gitlab` | `X-Gitlab-Token` verbatim, or Standard Webhooks headers (a `whsec_` secret is base64 of the key; stamped within 5 minutes) |
| `venture` | `X-Venture-Signature: sha256=<hex>`; unsigned refused |
| `generic` | `Authorization: Bearer`, `X-Clawtilla-Token`, `X-Clawtilla-Signature`, or `?token=<secret>` (generic only) |

Any other name is refused at `add`/`set` (0.105.0+). Key absent = header sniffing (Forgejo, Gitea, GitHub, GitLab order). `provider: generic` is taken literally: a forge delivery to it gets 401. Generic reads only `repo ref actor title url number`; `triggers.header` names an extra event header.

### Filters (all 200 + `ignored` when they decline)

- `events: [push, pull_request]`: empty = all; case and `- _ space` folded, vocabularies are not (GitLab sends `Merge Request Hook`).
- `repo`, `branch` (`refs/heads/` stripped). A body naming no repo fails a repo filter.
- `ignore_actors`: break agent-writes-back loops (bot accounts).
- `match`: up to 10 `path`/`value` pairs, all must hold, case-folded *containment*; dotted paths, numeric array index, a name across an array matches any element. CLI: repeat `match=path=value`; `match=` clears. Invalid filter = trigger answers 503 to everything.

### Prompt, mode, placement

- Template placeholders: `{{event}} {{repo}} {{ref}} {{actor}} {{title}} {{url}} {{number}} {{kind}}`; known-but-empty expands to nothing, unknown (`{{repoo}}`) left as typed. Expanded by hand, never printf.
- The payload follows in an `untrusted-event-payload` fence (nine backticks, more when the body has nine) telling the agent it is data and not to memorise it. It is a prompt, not a control: point triggers at agents whose confinement you would trust with attacker input ([security.md](security.md)).
- `mode: post` + `room: <room-or-agent-id>`: records the delivery into the room, runs nothing (no task, no cost); post without a room is refused.
- `directory` / `worktree` / `isolate` as routines (room `trigger:<id>`); `room` overrides. `agents: [a, b]` fans out to extra recipients (`agent` still required); the batch must fit `max_pending` (default 4, 1..50); more agents than `max_pending` is a config error (503, `config check`; 0.96.0). Reservations a stopped daemon left mid-fan-out are settled when the store opens: a batch that got no task is let go (the sender's retry runs once); one where any agent got a task keeps its id (retry is a duplicate).
- VENTURE: `replay_connector` + `organization_id` catch up the business-event feed; see [grok-and-venture.md](grok-and-venture.md).

### Receipts and limits

`<state_dir>/triggers.db`, 7-day retention (also the dedup window). Outcomes: `ran`, `duplicate`, `ignored`, `captured`, `refused` (auth or 60/min rate; refusals do not count toward the rate, are kept to 60/min, and the 429 is unkeyed so a retry is judged again -- 0.96.0), `failed` (503 config problem), `dropped` (429, over `max_pending`; replayable), `posted`. Body cap 1 MiB (413, no receipt). Unknown endpoint and disabled-and-verified both 404 (no receipt). Agents see only `clawtilla_trigger_list` (their own; no endpoint, no secret).

Troubleshooting: 404 = wrong URL (id instead of endpoint) or disabled; 401 = wrong secret or wrong provider, or a secret that cannot be read (the log warns): a removed file refuses within a minute, at once after `clawtilla config reload`; an `env:` one is read from the daemon's own environment, so to withdraw it take its reference out or restart the daemon without the variable (a reload is not enough); a `command:` that fails or times out is bridged for 5 minutes since it last answered, never past a reload, so unlock the password manager before reloading; 200 and nothing ran = read the receipt (`captured`, `ignored`, `posted`, `duplicate`); stuck after N deliveries = unfinished tasks holding `max_pending` slots. 503 `busy; try again` = more than eight deliveries waiting on that trigger's secret resolve (a `command:` secret is resolved once per trigger and kept a minute; a changed reference is re-resolved at once, a rotated value behind the same reference within the minute).

Events: `trigger.fired`, `trigger.posted`, `trigger.changed`, `trigger.refused` (worth alerting on), `trigger.verified`.
