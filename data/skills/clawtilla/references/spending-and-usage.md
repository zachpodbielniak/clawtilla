# Spending, budgets and provider plan limits

Source docs: docs/spending.org, docs/spend-trace.org (the phrase rules used when a turn has no stored tag and no `cost.tag_rules` match), docs/provider-usage.org, docs/tasks.org (project budgets), src/core/clawt-daemon.c (`charge_turn_to_task()`). Key defaults: [config-keys.md](config-keys.md). Two different questions: *what did it cost* (spend, below) and *how long can it keep going* (plan allowances, further down). On a subscription CLI the second is what stops the fleet.

## Where the cost figure comes from

- libreclaw writes one `token_usage` row per AI turn into `<state_dir>/agents/<id>/sessions/libreclaw.db` (inside `sessions/`: libreclaw ignores `database.path`). Path helper: `clawt_usage_database_path()`.
- Cost is the provider's own per-turn figure (`total_cost_usd` from Claude Code, claude-tmux, Grok build), stored as integer micro-dollars. Only a value >= 0 is believed.
- `model` is the model that answered (0.110.8): an agent set to `opus` is recorded as e.g. `claude-opus-5-6`. Only claude-code and claude-tmux report it; other CLIs, and rows from before the upgrade, hold the configured name.
- `-1` = unknown, never free. A turn that moved tokens and recorded `0` (libreclaw had no price table) is *unpriced*: counted in TURNS and UNPRICED, kept out of every cost sum, shown as `unpriced` (empty cell in CSV).
- IN counts only NEW input tokens; cached context is billed but not reported as tokens. Trust the cost column, not the token columns.
- Origin tags live in `<state_dir>/stores/<id>/ledger/sessions.db` (`turn_origin`). `/reset` in the main room (`clawtilla agent reset`) moves `sessions/` aside as `sessions.reset-<timestamp>`, so per-agent history appears to reset (rows still on disk). `session.reset` (`clawtilla session reset`) drops one named libreclaw conversation and does not move that directory.
- A never-run agent costs nothing and no database is created to say so.

## `clawtilla cost`

```
clawtilla cost                       # all time, per agent, most expensive first, LAST TURN, IDLE
clawtilla cost --today               # since local midnight
clawtilla cost --days 7
clawtilla cost --agent chief         # one agent, fleet line still printed for scale
clawtilla cost --by-day              # + fleet cost for each of the last 14 days (or --days N)
clawtilla cost --by agent|model|origin|day|tag|agent,tag|day,tag|day,agent [--csv] [--today | --days N] [--agent ID]
clawtilla cost --by tag --chart          # bars, UpSet, then each bot
clawtilla cost --by agent,tag            # one row per bot, then its tags (the chart calls an agent a bot)
clawtilla cost --by day --csv > spending.csv
clawtilla cost --by day,tag --days 7     # each day once, then its tags (they overlap); day,agent likewise
clawtilla cost --task ID            # priced turns stored for that task, plus a turn with no stored task whose provenance steps all name it
clawtilla why FILE --cost           # priced total; an unpriced turn is left out and the line says it has no price. A free turn stays $0.00
```

- `--chart`, `--by agent,tag` and `--task` open the session database read-only and do not create tables. A file with no `token_usage` table is no history. The ledger (`<state_dir>/stores/<id>/ledger/sessions.db`) uses WAL, so that read does not make a tag write fail with `database is locked`.
- Origins (`clawt_usage_origin_classify()`): `routine:<id>` and `trigger:<id>` (including work they delegated on), `operator`, `agent:<id>`, `task:<id>`, `channel:<name>` (the agent's own Matrix/email channel), `other:<sender>` (e.g. a Grok bot), `untagged`. Run-to-task mapping survives restarts in `<state_dir>/task-sources.tsv`.
- CSV: RFC 4180, CRLF, exact six-place dollars, no total line, formula-looking cells prefixed with `'`.
- Sub-cent non-zero costs keep four decimals.
- IDLE uses `orchestration.idle_hours` (72; a label only). `agents.runtime.idle_stop_hours` (0 = off) actually stops an agent with no turn for that long; the next queued message wakes it (`agent.idle_stopped` event).
- IPC: `usage.summary`, `usage.ledger`. Clients: Settings → Spending (period, Group by, Export CSV) and Work → Fleet (ranked cost, 14-day strip, idle agents with Stop, the fleet cap beside today's spend).
- Work → Spend (0.86.0, after Fleet): charts of the ledger by tag, agent, agent × tag, model and origin over Today/7/30/90 days/All time, with a daily trend from `usage.ledger` `by: "day,tag"` / `"day,agent"` (each day's rows; a day with no turns is absent from the reply). Every client draws `clawt_usage_chart_model()` (libclawt), so colours (`clawt_usage_tag_color()`), shares and folding to 8 + Other are the same everywhere. GTK, the web client and the libregnum client draw it (headline cards, a stacked daily trend with hover, breakdown bars, the UpSet list of exact tag sets on Tags, per-agent tag bars on Agents × tags; clicking an agent narrows to its tags) and re-read on `turn.cost`, `usage.*` and `spending.*`; a daemon before 0.86.0 refuses the day,* groupings with INVALID_ARGUMENT.
- Agents: `clawtilla_fleet_cost` (per agent + the task budget). ALL-TIME only; will not match a windowed CLI figure. A chief should check it before a wide fan-out.
- Hand query: `sqlite3 <state_dir>/agents/<id>/sessions/libreclaw.db "SELECT date(recorded_at, 'unixepoch') AS day, count(*), sum(cost_usd_micros)/1000000.0 FROM token_usage GROUP BY day ORDER BY day DESC;"` (single quotes inside, double outside). Read-only; never write to it.

## Budgets: three independent guards

| Guard | Key | Default | Unit | Scope | At the limit |
|---|---|---|---|---|---|
| task budget | `orchestration.task_budget_usd` | 5.0 | USD (double) | a task and everything under it; a best-of candidate is booked on itself and the dollars walk up to the group, so N attempts share one cap and the group's own guard figure is that sum | messages on that task, or on any task in its tree once the root is over, refused (`CLAWT_ERROR_LOOP_LIMIT`): "this task has spent $X ..." or "the work this task is part of (task ROOT and everything under it) has spent $X ...", both ending "Stop and report what you have." A best-of open is also refused up front when N × this figure would pass a project's hard stop, including a project inferred from the checkout repository, naming N, the unit, the product, spent and the cap. The refusal happens before any task exists. Admission also subtracts in-memory reservations of N times this unit for best-of groups still open, recorded only when the group is admitted, and never written to the ledger. Each candidate's share is released on its first real charge or when it settles or is cancelled; the rest is released when the group finishes. A restart starts the holds at zero, so a crash can admit another wave until the ledgers catch up. Writing the guess onto the task is still refused, because that would corrupt the hard-stop month figure and the spend a restart reseeds |
| best-of cap | `orchestration.best_of_max` | 4 | count | one best-of delegation | the call is refused and nothing is delegated |
| best-of auto pick | `orchestration.best_of_auto_pick` | false | bool | whether the reviewer's pick stands | off: the operator's `best-of-<group>` card decides |
| best-of deadline | `orchestration.best_of_deadline_seconds` | 0 | seconds | how long the group waits | 0 waits; otherwise stragglers are cancelled and ranking starts |
| best-of rank wait | `orchestration.best_of_rank_seconds` | 600 | seconds | how long ranking waits for the reviewer | below 1 is read as 600; then the operator's card is posted and the group moves to `awaiting-pick` |
| daily fleet cap | `orchestration.daily_fleet_budget_micros` | 0 (off) | integer micro-USD (1000000 = $1) | the fleet, agents since removed included, since local midnight | router refuses to queue/lease new deliveries until midnight or a raised cap |
| daily agent cap | `orchestration.daily_agent_budget_micros`; per agent `daily_agent_budget_micros` (0 disables that agent's cap) | 0 (off) | integer micro-USD | one agent | same, for that agent; the fleet cap still applies |
| project budget | `projects[].monthly_budget_usd` + `budget_warn_percent` (80) + `budget_hard_stop` (false) | 0 (no budget) | USD | tasks made this calendar month in the project | warn once a month (`budget` notification); with hard stop, NEW work in the project refused `LOOP_LIMIT` ([tasks-and-projects.md](tasks-and-projects.md)) |

Task budget facts:
- Each usage row is charged to the turn that spent it (room and time), so a row libreclaw writes after its reply still lands on its own task (never on a turn that began after the row was recorded); it is looked for again 1, 3 and 10 s after the reply.
- Test is spend >= budget (fires AT the figure). 0 disables it. `config show` prints the file as written: no `task_budget_usd` line means the $5 default applies.
- Charged when the agent answers (each reply drains what that agent spent since its previous turn), on the task and on every task above it (since 0.65.2). One budget covers a whole fan-out: a chief's assignment that grows into ten subtasks has $5 between all of them, so a fleet doing large delegated work should raise it. A restart reseeds every figure the same way, finished subtasks included. `orchestration.tree_message_budget` bounds the same tree in messages ([orchestration.md](orchestration.md)).
- Ordinary chat has no task id and is outside the task budget; the daily caps cover it.
- First drain on an agent after daemon start sets a watermark and charges nothing; restored tasks' spend is reseeded from the ledgers, so the budget keeps counting across restarts. Row ids prevent double charging.

Daily cap facts:
- Admission limits, not billing ceilings: no reservation for in-flight work, a running turn can overshoot, internal model/tool iterations are not interrupted. Checked when work is queued and again before leasing each pending delivery; queued work waits and drains after midnight or a raised cap. Transcript-only notes still work.
- Uses persisted usage since local midnight (DST-aware), including `sessions.reset-*` archives, so resetting a conversation does not restore today's allowance. Restart does not reset it. Unreadable existing databases refuse admission; missing ones count as zero. A removed agent, reaped helper or forgotten (`.discarded`) one stays in the fleet total, its project's month and its task (`<state_dir>/spent/<id>.<time>/`, figures only): removing one does not free any budget. `clawtilla cost` shows them as one `(removed)` line, `clawtilla_fleet_cost` as "(agents since removed)", the graphical Fleet pages beside the total ("$0.80 of it by agents since removed"); `usage.summary` as `removed`.
- First block per scope per day publishes `spending.limit-reached` (subject `fleet` or `agent:<id>`, `cost_micros`, `limit_micros`): an alerts-drawer notice in every client and a `budget` event for notify integrations. See `clawtilla event list`.
- Do not add a second daily budget key: `daily_fleet_budget_micros` is the cap (AGENTS.md "Grep the schema for the concept").

Set them:
```
$EDITOR clawtilla.yaml   # or: clawtilla config edit (reloads itself)
#   orchestration: { task_budget_usd: 2.0, daily_fleet_budget_micros: 20000000, daily_agent_budget_micros: 5000000 }
clawtilla config reload
clawtilla agent set researcher daily_agent_budget_micros 8000000
clawtilla project set shop monthly_budget_usd 40
clawtilla project set shop budget_hard_stop true
```

## Plan allowances: `clawtilla limits`

A *login* is one CLI signed in one way: each `accounts:` entry, plus the default login (`<cli>:default`, under the daemon's `$HOME`) of every CLI some agent uses without `agents.model.account`. Agents sharing a login share one allowance, so rows are logins (`claude-code:work`), never agents. Do not add rows together.

| CLI | Read through | Windows |
|---|---|---|
| Claude Code (`claude-code`, `claude-tmux`) | stream-json `get_usage` (older CLIs fall back to the `/usage` panel, needs `tmux` and a trusted workspace) | Session (5h), Weekly, per-model weekly caps |
| Codex (`codex-cli`) | app-server `account/rateLimits/read` | every named pool |
| Grok CLI (`grok-build`) | ACP `_x.ai/billing` | allowance %, dollar amounts/balances when present |
| Antigravity | its `/usage` panel in a private tmux; marked *partial* | as shown |
| OpenCode, Cursor, ACP | nothing | "Reports no plan limits" |

```
clawtilla limits             # asks for a refresh, waits up to a minute, prints meters
clawtilla limits --cached    # what the daemon already knows, no new read
clawtilla limits --json      # the usage.providers reply verbatim (has `source`, `partial`)
```

- Reads send no prompt and spend no allowance, but spawn a CLI: never at daemon start, at most once a minute per login (`usage.providers` with `refresh: true`), results announced as `usage.providers_changed`. Last good reading persisted in `<state_dir>/usage/providers.json` (0600) and restored on restart with its original time; failures are not stored.
- Meters always show what is LEFT (full bar = good). Used-percent sources are converted (`clawt_provider_usage_normalize()`); a percentage with no stated direction is shown as "40% (direction not reported)" with no meter and no colour.
- Levels (`clawt_usage_window_level()`, colour via `clawt_allowance_level_tone()`): >25% left = plenty (green); <=25% = low (amber, login badged "running low"); <=10% = critical (red, "nearly out"); unknown = neutral, never green. A login's badge is its worst window. Unknown is never shown as zero.
- Status lines: Not read yet / Asking the provider… / Read 3m ago[, refreshing] / partial / "Reports no plan limits: …" (an answer: API-key, Bedrock or Vertex login) / "Could not be read: …" (last good figures kept).
- Separate subscription, own row: `clawtilla account add work claude-code ~/.claude-work`, `clawtilla account login work`, `clawtilla agent set <agent> model.account work`. Failover when a plan runs out is libreclaw's (`agents.model.fallbacks`, see [agents.md](agents.md)).

## Tones and labels clients share

Never re-derive these in a client: `clawt_usage_window_level()` / `clawt_allowance_level_tone()` (meter colour), `clawt_usage_login_level()` (badge), `clawt_usage_window_value_label()` ("62% left"), `clawt_usage_window_reset_label()` ("resets in 2h 41m", from the client's clock), `clawt_usage_meter_text()` (CLI bar), `clawt_usage_idle_label()` (IDLE column), `clawt_usage_turn_is_priced()` (unpriced rule).

## Troubleshooting

| Symptom | Check |
|---|---|
| every agent reports $0 | `ls <state_dir>/agents/*/sessions/libreclaw.db`; tool-only turns are not recorded; a locked/unreadable DB counts as zero (`G_MESSAGES_DEBUG=Clawtilla` on the daemon shows it) |
| numbers reset after `/reset` | expected for `clawtilla agent reset`, which moves `sessions/` aside; old rows in `sessions.reset-<timestamp>`. `clawtilla session reset` drops one named conversation and leaves this database where it is |
| task budget never fires | is it 0 in the file? is the work actually a task (chat has no task id)? |
| fleet quietly stopped answering | `clawtilla event list` for `spending.limit-reached`; raise the cap or wait for midnight |
| a login missing from limits | no agent uses it and it is not under `accounts:` |
| Claude login "permission denied" | old CLI fell back to the panel behind a trust prompt: update Claude Code or trust the daemon's working directory once |
| "Reports no plan limits" on a subscription | CLI signed in with an API key/Bedrock/Vertex; check its `/status` as the daemon's user |

## Paid media (Meshy, PixelLab)

Media calls are not turns but are spend: recorded per agent in `<state_dir>/stores/<id>/media-spend.ndjson`, **counted by the daily caps**, and shown under every Spending table as "Paid media: $X over N calls, on top of the total". Meshy prices in credits: set `orchestration.meshy_credit_micros` (micro-dollars per credit) for them to count in dollars and caps; until then they are listed as unpriced credits. See [media-generation.md](media-generation.md).
