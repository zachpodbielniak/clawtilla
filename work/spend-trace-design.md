# Spend trace: tags, provenance, chart

## Goal

Show fleet spend by kind of work, as an UpSet chart of the tag overlaps `clawtilla cost --by tag` already counts, and follow one tag down to the task, the turn, and the files that turn changed. From a line, `clawtilla why --cost` reports what that turn cost.

This builds on task tags, `cost.tag_rules`, and `clawtilla cost --by tag` (67944720). The tag set is still that one grouping. `--by agent,tag` splits the same tags by agent. The chart calls an agent a bot. The code keeps the name agent.

## Data path

1. Libreclaw writes one `token_usage` row per turn: `id`, `recorded_at`, `session_key`, `room`, tokens, `cost_usd_micros`. The row has no turn id and no task id.
2. On each reply, `charge_turn_to_task()` drains new rows. `clawt_daemon_usage_origin()` reads the live turn in that room (`clawt_agent_describe_turn_in`: sender, task, model) and the task's tags. `turn_origin` in `<agent>/sessions/clawtilla-ledger.db` stores that beside the row id.
3. `clawt_usage_ledger_add_agent()` joins the two on `usage_id`. For `--by tag`, stored tags win. An empty set takes the first matching `cost.tag_rules` glob on the origin label. Anything left is the `untagged` region. Regions are exact sets and add up to the total. The `tags` array counts a turn under every tag it has, so those rows overlap.
4. Provenance (`<state_dir>/provenance.db`, table `steps`) is one row per file, shell, exec, or `clawtilla_*` step: `turn`, `agent`, `task`, `room`, `at` (microseconds), `path`, `class`. `turn_of()` in `daemon-provenance.c` sets `turn` and `task` from the same live turn the usage origin reads. File steps name a path. Shell steps do not.
5. `clawtilla why` blames the line to a commit, reads `Clawtilla-Turn` / `Clawtilla-Task`, and `provenance.why` joins the ledger and the task tree. The reply names the turn. It does not name a cost.

## What is missing

The usage ledger has no `turn_id`. Provenance keys by turn. The two stores cannot be joined by equality, so a line's turn cannot be priced and a provenance task cannot be applied to a usage row that stored none.

A time join (same agent and room, `recorded_at` inside the step span or within 15 seconds after it) was measured on the live fleet for the window `recorded_at >= 1796076730` (the one-off's 7 days, live sessions only, priced turns, about $23,019). It agreed with the ledger on 200 turns and disagreed on 6, including turns whose ledger task is the one `describe_turn_in` recorded. The nearest previous step span is often the previous turn, because a turn with no file or shell step leaves no row. That join is not used.

On the same window the ledger already has a task for about $9,183. Filling a missing task from provenance by the rejected time join would move about $148. Inside the provenance file's own span (about 12 hours, `at` from 1796638258658922) a phrase tagger's untagged share moves from 6.0% to 5.9%. Provenance does not cover the earlier days, and a direct-message turn whose `task` column is null has the same answer in both stores: `turn_of()` and `describe_turn_in` read one turn. Scraping task ids out of shell text tags status checks as the tasks they mentioned. That is not done.

Live `tasks.db` has 2510 tasks and none with a `tags` field. Live `cost.tag_rules` is empty. `clawtilla cost --by tag` on today's daemon data is therefore one untagged region until something else classifies the turn. The one-off's 24.6% untagged ($15,478.97 of $62,955.73, including `sessions.reset-*` archives the cost command does not read) is that classifier with no provenance task. Reset archives stay out of `clawtilla cost`, so the chart's total is the live-session total, not $62,955.73.

## Decisions

- Add `turn_id` on `turn_origin`, written at charge time from `clawt_agent_get_turn_id_in()`. Readers of an older file treat the column as absent.
- When a turn has no stored tags and no stored task, and its `turn_id` is set, read `provenance.db` read-only and take the task if every step of that turn names the same one. No time matching.
- Tag order, unchanged where it already exists: stored tags, else that task's stored tags, else the first `cost.tag_rules` match, else the work-kind rules from `spend-tags/rules.md` (union, one parent hop). The work-kind rules run only for `--by tag` and `--by agent,tag`, and only when the three above produced nothing, so an operator's `cost.tag_rules` still wins and the existing tag tests keep their untagged rows.
- Each such turn is also counted once under its agent, and again under every tag it has, including `untagged` when it has none. The five group nicks stay `agent`, `model`, `origin`, `day`, `tag`. `agent,tag` is an extra ledger mode, not a sixth nick, so the Spending selectors do not grow a tab. The tag chart prints the bot section under the UpSet. The web Spending page shows that chart when the grouping is tag.
- `clawtilla cost --by tag --chart` reads the state files in this process. The running daemon is not restarted and is not asked to group. The same prepare step is on `usage.ledger` for the next time the daemon starts.
- `clawtilla cost --task ID` lists that task's priced turns and the provenance file paths for it.
- `clawtilla why --cost` adds the cost of each turn the reply names, from `turn_id` in the ledgers. A turn with no such row is said to have none.

Work-kind rules follow `rules.md`: prefix and phrase tags on the task title and prompt (a `Goal:` section stops at `Steps:` or `Done when`; a title that is only the worker.md line is ignored; parentheticals are removed), agent and assignee tags, origin tags for a turn with no task. `task-sources.tsv` is not read. A parent contributes its feature, fix, verification, ops, or research tags when this task has none of those and the parent's title says transplant or its assignee starts with `ls-dev`.

## CLI

```
clawtilla cost --by tag --days 7 --chart
clawtilla cost --by agent,tag --days 7
clawtilla cost --by agent,tag --agent BOT --days 7
clawtilla cost --by tag --agent BOT --task TASK
clawtilla why src/foo.c:212 --cost
```

`--chart` implies `--by tag` unless `--by agent,tag` is set, and then the chart is the same picture. It prints one bar per tag (share of the priced total, inclusive), one UpSet row per exact set, then one block per bot: that bot's total once, then its tags. Tag lines overlap. Bot totals add up to the fleet total.

`--by agent,tag` prints the cross-tab (heading BOT) instead of the tag table, and `--csv` writes `bot,tag,...`. It reads the state files in this process, same as `--chart`, so today's daemon does not have to be restarted. `--agent ID` keeps one bot. From there `--task TASK` is the task, and `why --cost` is the lines.

## Web

Settings → Spending (`clients/web/web-settings.c`) is the cost page. It already draws `usage.ledger` for the selected period and grouping. When the grouping is tag, it prints `clawt_usage_ledger_chart()` above the table. The Why page (`clients/web/web-work.c`) prints a turn cost when the `provenance.why` reply carries `cost_micros` on an answer. The daemon adds that from the ledger when it is this build. Until it is restarted, the page has no cost line and `clawtilla why --cost` still reads the files itself.

## Tests

- A ledger written before `turn_id` still migrates, and a recorded turn round-trips the id. The migrate test's column count becomes 11.
- Work-kind rules: a `feat:` title is feature, a trigger origin with no task is not chat, an operator turn is chat, a turn with two phrase hits is one region, a child of a transplant parent inherits feature, stored tags are not replaced.
- Provenance: one turn, one task, the usage row has no task and no tags, `--by tag` with work rules counts it under the task's title. Two tasks on one turn leave it untagged. A missing provenance file does not fail the report.
- The chart names each tag, the untagged share, and an overlap row whose dollars are the region's.
- `clawt_usage_turn_cost()` sums only rows with that `turn_id`.
- `--by agent,tag`: two agents, one shared tag. Each bot's total counts the turn once. The shared tag counts it under both bots. The sum of bot totals is the fleet total. A turn with no tags is that bot's untagged row. The chart heading says bots. The CSV header is `bot,tag`. `clawt_usage_ledger_new("agent,tag")` keeps that mode. `clawt_usage_group_index("agent,tag")` stays -1. A provenance task with no stored tags is counted under that bot.

## Untagged, measured

Phrase rules, live sessions, 7 days, ledger task only: 29.1% untagged ($6,696 of $23,014). The one-off's 24.6% includes reset archives and a slightly different rule text. Strict time-overlap provenance fill moves the live 7-day figure by about $148 and is rejected because of the 6 disagreements. Equality on `turn_id` moves nothing on this fleet, because no row stores a turn id yet. That is the before and the after.
