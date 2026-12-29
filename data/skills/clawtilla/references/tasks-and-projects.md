# Tasks, projects, history and fleet packs

Source docs: docs/tasks.org, docs/orchestration.org ("Tasks", "The chief-of-staff pattern"), docs/maintenance.org ("Version history", "A fleet pack instead"), clients/cli/main.c. Key details: [config-keys.md](config-keys.md). How delegation and settle notices behave: [orchestration.md](orchestration.md).

## What a task is

One unit of work: origin (who asked), assignee, prompt, title, state, result, `parent_id` and depth. Made by `clawtilla_delegate` or `clawtilla task create` in their shell (agents), `clawtilla task create` / any client (operator), routines, triggers, and VENTURE tickets ([grok-and-venture.md](grok-and-venture.md)).

## States

| State | Means | Finished | Cancellable | Retryable |
|---|---|---|---|---|
| `unassigned` | operator's backlog, nobody has it | no | yes | no |
| `pending` | with its assignee, no turn yet | no | yes | no |
| `running` | assignee started a turn on it (set at `clawt_agent_begin_turn()`, not at creation) | no | yes | no |
| `blocked` | waiting for `after` tasks to complete | no | yes | no |
| `review` | finished by assignee, or its turn ended without a report (inferred result, 0.95.1), awaiting reviewer | no | yes | no |
| `completed` | done (accepted, if reviewed) | yes | no | no |
| `failed` | broke, or the agent/daemon went away under it | yes | no | yes |
| `stalled` | a limit stopped it (watchdog, room budget, loop guard, progress guard) | yes | no | yes |
| `cancelled` | somebody cancelled it | yes | no | no |
| `ranking` | best-of group, attempts finished, reviewer has not answered | no | yes | no |
| `awaiting-pick` | best-of group waiting on the operator's card | no | yes | no |
| `chosen` | best-of attempt the pick kept | yes | no | no |
| `not-chosen` | best-of attempt the pick passed over (tone info, not pending's neutral) | yes | no | no |

- Code asks predicates, never compares states: `clawt_task_state_is_finished()`, `_is_active()` (pending, running), `_is_cancellable()` (not finished, or stalled), `_is_retryable()`. Waiting states (`unassigned`, `blocked`, `review`) are not active: turn timeouts, crash handling and restart reconcile ignore them.
- **A `stalled` task waits for a decision** and stays in every list and on the board until it gets one (0.110.4; a routine's or trigger's run leaves after a day): `clawtilla_task_retry`; or, when the work was done all the same, `clawtilla_task_complete` with `result` from its delegator or reviewer (operator: `clawtilla task review <id> accept "what was done"`); or `clawtilla_task_cancel`. Its own assignee cannot close it: tell the delegator what was done and where.
- Badge colour: `clawt_task_state_tone()` (completed green, failed/cancelled red, stalled amber, running blue, pending grey).
- There is no `orphaned`: stopping an agent fails its tasks ("the agent handling this stopped before finishing").
- `pending` does NOT mean nobody picked it up yet in the sense of "delegate again": check `clawtilla_task_list` before re-delegating.

## How a task finishes (agent side)

- Assignee: `clawtilla_task_complete` (`task_id`, `result`). Just answering is NOT completing (0.95.1, VENTURE #491): the last thing it wrote becomes an *inferred* result and the task goes to `review` with its delegator as reviewer (see "Review"). Calling `clawtilla_task_complete` while it waits there completes it. A `clawtilla_wait_until` it set from a turn on that task keeps the task open while the wait is pending; the turn's text becomes the progress note, and the wait's notice is the turn that reports (0.85.0).
- Not done yet: `clawtilla_task_progress` (`task_id`, `note`) holds it open past THIS turn only (repeat each turn) and marks it `running`. Optional `phase` (since 0.78.0) says where on the agent board it is; see "The agent board".
- Turn-end completion is vetoed when: the turn was not the assignee's; the assignee is still typing; it called `clawtilla_task_progress` this turn; it has children still running.
- Settle notice: on any terminal state clawtilla (not the assignee) tells the delegator, in the room the delegation was made in, closed exchange. Act with tools: `clawtilla_message_user` for a root task, `clawtilla_task_progress`/`_complete` on the parent mid-chain. Never poll; results for a busy room are held and merged.
- Cancel: `clawtilla_task_cancel` (delegator or assignee only) takes the whole subtree, stalled tasks included. Nothing left to cancel is an error naming the state, not a success. Depth limit is `orchestration.max_hops` measured from the parent.
- Follow: `clawtilla_task_list`, `clawtilla_task_status` (last five comments), `clawtilla_task_result`. All task verbs check the caller is origin or assignee.
- `thread: "new"` on delegate gives the task its own room `task:<id>` and a fresh session; default `standing` uses the pair's `dm:` room (tasks between a pair share context and queue). Unknown values refused.
- `model` on delegate applies to the assignment's turn only (libreclaw >= 0.28.0). It must be a name that assignee's provider runs, from the catalogue `clawtilla_agent_options` prints. A provider with no list accepts the name. A bad name, including one `candidates[].model` or one entry of `models`, refuses the call before any task exists and names the assignee, the provider, the name, and the names that provider runs.
- A refused delegate (reviewer, repo, project budget, thread room, `after`, or the router's hop/rate/budget/cycle limit at the send) cancels the task it made, as the delegator, and the error names it ("Not delegated: ... Task ID ... is cancelled and will not run"). Nothing was sent and there is nothing to retry or cancel: delegate again once the cause clears.

## Store and restart (`tasks.db`, since 0.35.0)

- Every transition written by `ClawtTaskManager` before `task-changed` is emitted. Fields set outside it need `clawt_task_manager_save()` (AGENTS.md).
- Journal per task: `clawtilla task show <id> --journal`. Thread (notes: progress, result, comments, review verdicts) emits `task.noted`, never `task.changed`.
- Live set = unfinished + finished in the last day (`task.list`, clients). Older: `clawtilla task list --history [--state S] [--agent A] [--origin A] [--limit N] [--before CURSOR]`. Still answerable by id.
- Paging (0.99.0): pass the page's `next` to `--before` until there is none; never build it from `created_at` (tasks made in the same second would be lost). Only a page with no `next` is the end: one over 8 MiB is cut to what fits and says how many it left out (`omitted`); tasks the store cannot read are skipped, counted and named on stderr. In a script use `--json --fields id,state,...`: stdout is the array, the last line of stderr is `{"next","skipped","omitted","skipped_tasks"}`. An unknown field or state is refused, naming the valid ones for fields. Leaving out `prompt` and `result` fits many more tasks on a page.
- Retention `orchestration.task_retention_days` (180; 0 keeps all). Unfinished tasks are never pruned, nor any ancestor of a task that stays; a prune takes the task's notes, links, held delivery and VENTURE outbox/comment rows with it, and note ids are never reused. A restart loads every ancestor of an open task (0.96.0).
- Restart: tasks restored silently (no notices, no incidents). An unfinished task with nothing carrying it (no progress hold, no turn ended on one with no turn working since, no unfinished child, no mailbox item, no wait, no queued handoff) is re-queued once by the daemon, from its delegator, marked `retried_after_restart: true`, and not charged to the delegator's rate limit. It is `failed` with "the daemon restarted while this ran ... Retry it" only when it was already retried after a restart or its cut turn had acted outside the fleet; then `clawtilla task retry <id>`.
- Task spend is reseeded from usage ledgers so `task_budget_usd` keeps counting.
- A `task` command that answers "the change is made and in use, but it is not saved yet" did its work: the disk refuses `tasks.db` (full, locked). Do not repeat it and do not restart the daemon; free space, and the held changes are saved within 15 seconds (`store.saved` in `clawtilla event list`; `store.unsaved` when it began). A restart before that loses them.
- If `tasks.db` will not open the daemon runs in memory and lists say "held in memory" (`clawt_task_list_caption()`).

## Operator tasks and the backlog (since 0.36.0)

```
clawtilla task create --title "Release notes" "Write the 2.4 release notes."   # unassigned backlog
clawtilla task list --state unassigned
clawtilla task assign <task-id> scout       # only off the backlog; otherwise it is a handoff
clawtilla task comment <task-id> "Leave out internal refactors."
```

An assigned operator task is sent as `user` with the task contract. A comment on a pending/running task is also sent to the assignee (steered into a running turn or queued, never its own turn); on backlog/blocked/finished tasks it is only kept.

## Tags (`tags`, since 0.84.0)

- `clawtilla_delegate` `tags: "fix,verification"`; `clawtilla task create --tag fix,verification`. Each tag must be in `cost.tags`; an unknown one refuses the task and lists the known ones. A child given none takes its parent's. `clawtilla task show` prints them. Turns are counted by them in `clawtilla cost --by tag`; turns on no tagged task are tagged by `cost.tag_rules` (origin glob → tags) or are `untagged`.

## Blockers (`after`, since 0.37.0)

- `clawtilla_delegate` `after: "task-a,task-b"`; `clawtilla task create --after A,B`; `clawtilla task link|unlink <task> <blocker>`; agent `clawtilla_task_link` (`task_id`, `after`, `remove`) on a task it delegated that is still `blocked`.
- Only `completed` releases, and so does a best-of winner in `chosen`. A failed/stalled/cancelled blocker keeps holding and the waiter is told once: retry it, cancel the waiter, or unlink. Removing the last blocker releases now. Tasks released together past the sender's `rate_limit_per_minute` stay `pending` and go out as it allows; nothing to retry, and a comment on one is only kept until then. Held deliveries persist in `tasks.db` (`held_deliveries`).
- Refused: unknown id, self-link, cycles, a task already handed over or ended, no task store. A delegation with `after` whose hand-over is already at the hop limit (the delegating turn's depth + 1 >= the target room's `rooms.max_hops`, else `orchestration.max_hops`) is refused when made (0.94.0), not held and failed on release: the held delivery keeps that depth.

## Review (since 0.38.0)

- Reviewer resolved once at creation (`clawt_task_resolve_reviewer()`), in precedence: the delegation's/task's `review`, then the project's `review_by`, then the assignee's `agents.review_by`. Values: `lead` (team lead, or chief if none), `delegator`, `operator`, an agent id, empty/`none`. Never the assignee (self-landing means no review; naming the assignee outright refuses the task). A reviewer that is removed is replaced by the operator.
- Finishing moves it to `review`; `review-requested` fires once per result. If the reviewer is the assignee at that moment, the reviewer becomes the operator before the signal and the inbox decision is posted. Agent reviewer is notified; the operator gets inbox decision `review-<task id>`.
- An agent named in `waiting_on` ends the wait by answering in the direct room or in the task's own room (`clawtilla_message_agent` with `task_id`, 0.110.4). A task with its own room gets the answer there, in one turn.
- A task blocked with `waiting_on` runs again when that party comments on it: `task comment` (the operator's, for `waiting_on: operator`) or a comment on its mirrored VENTURE ticket. The assignee gets one notice with the comment in it. Anybody else's comment is delivered and the wait stands. Setting the ticket to `done` while it waits completes the task. A task held by `after` only keeps comments. `task unblock` ends a wait with nothing to say.
- The CLI in an agent's shell acts as that agent, not as the operator (VENTURE #919; `CLAWTILLA_AGENT_ID`): `task comment` is worded and stamped as yours, `task review`/`task pick` is refused unless you are the reviewer, `cancel`/`assign`/`retry`/`unblock` name you. A label, not a credential.
- `clawtilla task create` in an agent's shell makes *your* task, not the operator's (0.101.0, VENTURE #974). Without `--agent`: an unassigned backlog item, like `clawtilla_task_backlog`. With `--agent`: your `clawtilla_delegate` -- child of the task your turn is on, result back to you, and refused wherever the tool is (team rule, hops, budgets, action rules). `task assign` is held to the same team rule. Reviewer: `--review` if given; else, where one is needed by `lead`/`delegator` or an inferred ending, *your* lead (or chief), or the operator when you have none or the lead is the assignee.
- One session per checkout (VENTURE #920): what a delegator says to its assignee in their direct room while the assignee has a `thread: new` task of theirs in a checkout (running, or waiting on somebody) is delivered in that task's room, the last one started when there are several. Name the task with `task_id` to choose. `clawtilla_message_agent` with a `task_id` is refused when that task has no room of its own and no turn running on it: send it without. In a turn answering what your assignee asked you, a message without `task_id` is that answer.
- Only the turn working on a task settles it by ending (VENTURE #932): with `thread: new`, a turn in the task's own room; otherwise the last of its running turns. A remark about the task in another room leaves it `running`. The end of a wait is told in the task's own room too.
- Inferred results (0.95.1, VENTURE #491): a turn ending without `clawtilla_task_complete` (and not vetoed) sends the task to `review` with `result_inferred` set. Reviewer: the task's own if it has one, else the delegator -- the delegating agent, or the operator's inbox (`review-<task>`) when the operator / VENTURE intake / an integration created it -- marked `review_inferred`. Nobody, so it still completes on the inference (and `orchestration.task_amend_minutes` applies), for routine/trigger runs, another fleet's work (`fleet:` origin), rehearsal copies, skill tests and best-of candidates. The reviewer's notice says the result "was not written as a report"; the raw reply is only recorded in the room. Accept completes; send-back returns it to the assignee; the assignee's own `clawtilla_task_complete` meanwhile completes it as an ordinary report (inferred reviewer dropped, settle notice to the delegator, inbox decision withdrawn), or with a configured reviewer keeps it in review and asks that reviewer again. In review it is not finished: the parent's turn end is vetoed by it, no settle notice yet.
- A finishing task (any terminal state) has its open `review-<task>` decision dismissed and `decision.settled` published.
- Verdicts: agent `clawtilla_task_review` (`task_id`, `accept`, `notes` required when not accepting); operator `clawtilla task review <id> accept` or `clawtilla task review <id> changes "<what>"`. Changes send it back to `pending` and bump `review_round`. After `orchestration.review_rounds` (3; 0 = unlimited) the operator decides. Each verdict renews the tree budget. Changes are refused when the assignee is not in the fleet: accept, or cancel and delegate again.
- Set per agent: `clawtilla agent set builder review_by lead`.

## Best-of (since 0.82.0)

One `clawtilla_delegate` with `candidates: [{agent_id, model?}]` or `n` plus `agent_id` (optional `models` cycled). Not both. `mode: consult` and `after` are refused. The group is the delegator's task; each attempt is a child in its own room (`thread` is forced to `new`) and is not told it is one of N. Checkouts share one pinned base commit. The group stays `running` until every attempt has finished or `deadline_seconds` (else `orchestration.best_of_deadline_seconds`, 0 = none) cancels stragglers. Reviewer is never an attempt. `review` omitted uses the project's `review_by` when that person is not an attempt, else an attempt's `agents.review_by` when that person is not an attempt, else the delegator, or the operator when the delegator is an attempt. A project `review_by` that names an attempt, including a lead resolved to one, is discarded. With `auto_pick` that fall-through is the operator, never the delegator. `clawtilla_task_complete`, `clawtilla_task_progress` and failing the group are refused; ranking, or every attempt failing, finishes it, and any finished state cancels attempts still running. A candidate settling does not renew `orchestration.tree_message_budget`; the group's finish does. The ranking consult is posted in the group's room only when the reviewer is a member and no other agent is; otherwise the reviewer's direct room, or the operator's card. A diff past the cap is spilled with the same fence and the candidate id list. `none` is the card only. `auto_pick` is refused before anything exists when that would leave the delegator ranking their own fan-out. `clawtilla_rank_candidates` is the only verdict (also `task.rank` and decision `best-of-<group>`). `auto_pick` (argument or `orchestration.best_of_auto_pick`) lets the reviewer's pick stand; otherwise the card asks, and a pick that is not a completed candidate is refused with the group left where it was. A reviewer who owns an attempt does not have the pick applied, even with `auto_pick`. A handoff of the group or a candidate is refused. A restart cancels attempts still running under a finished group, and fails a group the daemon stopped while opening (delegate again). One settle notice to the delegator, attempts folded. If none completed, the group `failed` and the reason names each attempt. `orchestration.best_of_rank_seconds` (600) posts the card and moves the group to `awaiting-pick`; a restart asks again. The card defaults after a day. `orchestration.best_of_max` (4) caps N. Up front, N × `orchestration.task_budget_usd` is checked against a hard-stop project, including one inferred from the checkout repository, minus in-memory reservations for groups still open, and refused by name before any task exists. The hold is not on the ledger; a candidate's share drops on its first charge or when it settles, the rest when the group finishes, and a restart starts at zero. A candidate's dollars walk up to the group, so the attempts share one cap and `spend_usd` is that sum. `chosen` releases `after:`. The group's checkout records the winner's repository, branch and base, not the path. Retrying an attempt after the group has left `running` is refused. The consult fences brief, result and diff as untrusted data. VENTURE links the winning branch only. `clawtilla task candidates <group>`, `clawtilla task pick <group> <id|accept|reject>`, `clawtilla task diff <candidate>`. `task.show` carries `group`. There is no `task.get` and no `clawtilla delegate` CLI. A failed group cannot be retried (`retryable: false` on the task object; the refusal says so): delegate the work again. One of its attempts can be, only while the group is still running.

## Checkouts (`repo`, since 0.39.0)

- `clawtilla task create --agent builder --repo ~/src/shop [--base REF] "..."`; delegate `repo` (absolute host path, never inside an agent's workspace or the state dir -- refused, VENTURE #846) and `base`; routines/triggers `worktree: true`.
- Checkout at `<workspace>/tasks/<task-without-task->` on branch `clawtilla/<task>`, base pinned to a commit. `git worktree` for unconfined host agents; hard-linked clone for bwrap/container/VM/distrobox. Refused for ssh hosts and remote podman connections, a bad path/base, an existing destination, or a backlog task with no assignee.
- `clawtilla task diff <id>` (committed + uncommitted + untracked names; 512 KiB cap); still works from the branch after removal.
- `clawtilla task checkout-remove <id> [--force]` (refused while pending/running; without `--force`, also when dirty or holding commits that are nowhere else -- another branch, a stash, a detached HEAD, a submodule commit (any branch, or stashed) on no remote: commit on the task's branch; branch always kept). Refused even with `--force` when somebody committed on `clawtilla/<task>` in the repository itself (move those commits to another branch first). A git failure is refused as "could not tell whether ... is clean (<error>)", not as changes (0.89.0: the dirty check used to fail on every checkout because the confined git could not read `~/.config/git/ignore`). Auto-removed `orchestration.checkout_keep_days` (14) after finishing if clean and holding no such commits, its submodules released first.
- `$CLAWT_SESSION_DIR` of a task's room goes to the trash once the task has ended for good (completed, cancelled, closed as done) and its turn is over; work git would lose keeps it. A failed or stalled task keeps it, so a retry finds the files (0.110.8); undecided, it goes with the task after `orchestration.task_retention_days`.
- A task's processes run in a cgroup `clawtilla-task-<id>` that ends with the task. At start a daemon ends only leftovers marked as its own (`user.clawtilla.owner` = its state directory's device:inode, 0.110.8), so a second daemon on a copied state directory spares the first one's running tasks.
- On finish (0.89.0; never pending/running/review): `git clean -fdX` in the checkout and every populated submodule (`orchestration.checkout_clean_on_finish`, default true; only what the repo's own ignores name) and, if clean, its submodules emptied and its modules dir removed (`orchestration.checkout_release_submodules`, default true; not `deinit`; a submodule with a commit on no remote is kept, on any of its branches or stashed; `git submodule update --init` restores). History says `ignored files cleaned: N MiB` / `submodules released: N MiB`. The hourly sweep repeats both, reads tasks that left memory back from the store, and with `orchestration.checkout_max_total_gb` (0 = off) removes oldest finished clean checkouts until the `tasks/` dirs fit (branches kept, history says so).
- A checkout or submodule that borrows its objects (`clone --shared`, `submodule update --reference`) is judged and swept like any other (0.110.6). "it borrows its objects from ..." means its `objects/info/alternates` names something that is not a repository's object store: correct that file, or `checkout-remove --force`.
- Worktrees (host agents only): new branch only, never inside the operator's tree, removed only as a verified linked worktree (`git worktree remove` + `prune`). Container/VM/distrobox/bwrap keep clones (a worktree's `.git` points into the operator's `.git`, which cannot be bound into a running box and would let the agent write hooks the operator runs). A clone's submodules are cloned from the repo's own `.git/modules` (hard links, url synced back) unless `checkout.submodules_from_repository: false`.
- Provenance (0.82.0): every checkout commits as `<checkout.author_name> <checkout.author_email>` (defaults `{agent}` and `{agent}@clawtilla.invalid`; 0.84.0 added `author_name`, for a commit-msg hook that refuses an agent's name) and its `prepare-commit-msg` hook appends `Clawtilla-Task`, `-Agent`, `-Turn`, `-Request` trailers -- kept through `--amend`, squashes and `--no-verify`. Both live in the checkout's own config (`git config --worktree` for a worktree, which sets `extensions.worktreeConfig` in the repository once; nothing else of the operator's is touched); the repo's own hooks still run through shims. `checkout.identity: operator` (0.84.0) sets no identity, so commits bear the repo's or global one; `checkout.trailers: false` (0.84.0) makes the hook a plain shim, and `why` then finds the task by branch. `checkout.provenance: false` (0.86.0) writes neither hooks path nor identity, so the host's own config and hooks apply; the daemon then records each commit a turn made when the turn ends (task, agent, turn, request; a `commit <sha> in turn <id>` journal row), and `why` answers from that record (`source: record`), else by branch. `clawtilla why file:line` reads them back: see [provenance.md](provenance.md).
- A task carries `request_message`: the room message that asked for it (the delegator's turn's message, or the operator's).

## Projects (since 0.40.0)

```yaml
projects:
  - id: shop
    name: Shop
    directory: /home/me/src/shop      # host path; checkouts of it (or a shared git remote) belong here
    goal: "Ship the new checkout flow"
    review_by: lead                   # beats agents.review_by
    agents: [builder, tester]         # only whose PROJECTS.org lists it; empty = everyone
    monthly_budget_usd: 40            # 0 = no budget (spend still shown)
    budget_warn_percent: 80           # one `budget` notification a month
    budget_hard_stop: true            # refuse NEW work once spent (delegate, create, task.assign from the backlog)
```

- Membership decided once at creation: explicit `project` (unknown id refuses), else parent's, else by directory/remote match (`clawt_git_remote_canonical()`), else none.
- Assignee is told name + goal (stored as `project_brief`). `PROJECTS.org` gets a managed region (no live spend).
- Month = tasks MADE this calendar month (local time), summed from usage ledgers, read at most once a minute.
- Hard stop refuses delegation, new tasks, worktree routine/trigger runs and held releases with `LOOP_LIMIT`; running work continues.
- Hard stop while the month is unread (every start) or unreadable: new work refused with the reason; a held task stays held and is released when the figure is in. A failed read never counts as $0: the last figure stands.
- Manage: `clawtilla project list` (month spend, `(stopped)`), `clawtilla project create <id> key=value ...` (name, directory, goal, review_by, agents, monthly_budget_usd, budget_warn_percent, budget_hard_stop), `clawtilla project set <id> <key> <value>` (`""` removes), `clawtilla project rm <id>`. `directory` is a full path: the CLI resolves `.` or `~/x` where you run it, IPC takes `~/repo` (its own home) and refuses a relative one. IPC `project.list/create/set/remove`. VENTURE keys: `venture_repo_id`, `venture_milestone_id`, `venture_goal_id`.

## The agent board (`task.board`, since 0.78.0)

"Where is X right now, and what is still in front of it?" for one agent or a team's lead. Rules: docs/tasks.org "The agent board"; wire shape: docs/ipc-protocol.org "task.board".

- Cards = the agent's TOP-LEVEL tasks in the live set (assigned to it, parent not its own). Its own sub-tasks are chips, not cards. Children = chips (worker, state, elapsed, sibling `after` links).
- One column each, by the pure `clawt_board_classify()`, first match wins: hidden (not its, unassigned, cancelled, finished before the window) → `done` (completed in window) → `blocked` (pinned: failed/stalled itself; failed/stalled child not acknowledged by a later progress/phase report; open operator decision on it or a child, or a child waiting on `operator`; its own `waiting_on`; phase `blocked`; quiet) → `backlog` (pending, or held on `after:`) → `review` (its own result awaits its reviewer) → reported phase (planning, delegated, reviewing→review, gating/landing→gating) → `review` (a child's result awaits THIS agent) → `delegated` (a live child) → `planning`.
- Phase: optional `phase` on `clawtilla_task_progress` / `clawtilla_task_complete` (planning|delegated|reviewing|gating|landing|blocked, case forgiven). Unknown → the call is refused and nothing is recorded. Stored on the task; cleared when it goes back to `pending`. Overrides inference, never the blocked reasons.
- Quiet (not "stalled", which is a state): running, no wait pending, every unfinished child running, nothing heard (progress, phase, streamed step, state change) for `orchestration.board_quiet_minutes` (20; 0 off). Cards carry `quiet_at` for client-side timers.
- Timeline per card/chip: state spans from the journal (a row per state change since 0.35.0), else from created/started/finished stamps (`source: stamps`); phase spans from the task's phase history (0.78.0 on).
- Totals: `listed` (= `task.list {agent}`) = `cards` + `hidden` + `nested` − `from_history`.
- No daemon polling: clients re-ask on `task.changed`, `task.noted`, `agent.state`, `mailbox.*`, `decision.*`, `wait.changed`, `agent.activity`; patch steps from `turn.step`.
- Waiting, not idle (0.78.0): an agent with a pending wait and no turn is `activity: waiting` on `agent.list` and the board's header/lanes, with `wait_label` and `waiting_since`. Give `clawtilla_wait_until` a `job` ("gate g39 in clawt-oxpecker") and that is what the Fleet shows instead of the label.
- `clawtilla task board --agent A [--team T] [--window today|6h|7d] [--no-timeline] [--json]`; text = `clawt_board_render_text()` over the same JSON.

## Stuck tasks (`task.stuck`, since 0.82.0)

An open task nobody is moving, nothing failed. Said once per stall as the bus event `task.stuck` (subject the task; details `task`, `agent` = the owner, `signal`, `since` = Unix seconds the condition began, `child` for a hand-back, `message` = a sentence). A notice in the clients; a pod binds `on_task_stuck`. A daemon restart starts the clocks over and may repeat a report. Rules: docs/tasks.org "Stuck tasks".

| `signal` | When | Key (`orchestration.stuck.`) | Default |
|---|---|---|---|
| `orphaned` | owner `idle` while the task is pending/running with no open child | `orphaned_minutes` | 5 |
| `missed_handback` | a child settled; owner has not started a turn since (idle or waiting; if it was mid-turn, counted from that turn's end) | `missed_handback_minutes` | 5 |
| `hung_turn` | owner `working`, nothing heard about it or its task, and its process tree under `agents.runtime.busy_cpu_percent` over the last sixth of the budget | `hung_turn_minutes` | 30 |

- 0 turns one off; fleet-wide; `clawtilla config reload` reaches it (armed timers re-armed from when their condition began).
- No sweep: one GLib timeout per task (orphaned, hand-back) or per working agent (hung), armed when the condition starts, destroyed when it stops. Seeded once at daemon start; fed from the bus after.
- Never stuck: an agent with a pending clawtilla wait (`waiting`); a delegator with a child still open; `blocked`/`unassigned`/`review` tasks; a child its parent's owner cancelled, accepted or closed as done itself (0.110.8); a silent turn whose processes use the CPU (a build, a test run -- re-measured every sixth of the budget).
- Heard (resets a hung turn): any bus event naming the agent (`agent` detail, a message's `from`, the subject of `agent.*`/`turn.*`/`wait.*`) or its task (`task` detail, subject of `task.*`). Not `agent.typing` -- libreclaw refreshes it every 25 s for as long as its process lives, so a hung turn types for ever -- nor `agent.activity`, `office.presence`, `computer.frame*`, `federation.presence/typing/roster`.
- A hung turn is reported against the task whose room (`task:ID`) the turn is in, else an open task the agent owns; a working agent with no task is not reported. Reported only: `agents.runtime.turn_timeout_seconds` is what stops a turn.
- A stopped agent is `idle`: work handed to an agent that is not running is orphaned after 5 minutes. That is the signal working, not noise -- start the agent, or cancel the task and hand it to somebody running.
- Not the `stalled` state (a limit stopped it) and not the board's `quiet` (drawn when asked).

## Task CLI summary

```
clawtilla task list [--history] [--state S] [--agent A] [--origin A] [--limit N] [--before CURSOR] [--json [--fields a,b]]
clawtilla task board --agent A [--team T] [--window today|<N>h|<N>d] [--no-timeline] [--json]
clawtilla task show <id> [--journal]
clawtilla task create [--agent A] [--title T] [--after T1,T2] [--review lead|delegator|operator|AGENT|none] \
        [--repo DIR [--base REF]] [--project ID] "<prompt>"
clawtilla task assign|comment|link|unlink|review|diff|checkout-remove|cancel ...
clawtilla task retry <task-id|incident-id> [reason]
clawtilla task incidents
clawtilla task venture-retry <id>      # requeue given-up VENTURE writes (task.venture_retry)
```

## Version history (`history`, since 0.41.0)

`revisions.db` keeps every saved version of the config, each persona `.org` file, and every skill's `SKILL.md` (newest 200 per subject; >2 MiB refused; secrets redacted). A config version keeps secret references (`{file: x}`, `{env: X}`, a bare secret file name, `*_file` paths), comments and layout, and replaces only literal values -- credential-named scalars that are not references and anything token-shaped -- with `"[REDACTED]"`, so every version parses and restores (0.95.0; before, a version naming a token file could not be restored). A restore takes each `[REDACTED]` value from the live config (same keys, list entries by `id`/`name`) and is refused, naming the keys, when it has none there.
```
clawtilla history [list] [config|persona|skill] [SUBJECT]   # persona subject: scout/SOUL.org; an unknown word, kind, name or id exits 1
clawtilla history show <id>
clawtilla history diff <id> [<newer id>]                    # one id = compare with now
clawtilla history restore <id>                              # goes through the edit path; becomes newest; redacted secrets are taken from the live config, refused by key when it has none
```

## Fleet packs (`fleet`, since 0.42.0)

- `clawtilla fleet export <dir>` (dir absent or empty): `FLEET.yaml` (agents, teams, routines, triggers, projects), `agents/<id>/*.org`, library skills. Never exported: secret values/refs (schema SECRET type or credential-shaped names in any case, `env:` included; a value shaped like a credential under any name -- in a value of several words only the credential, as `[REDACTED]`), workspaces, the `daemon` section, credential files, ephemeral helpers. Each omission listed in `to_fill`. Persona and skill files are copied as written.
- `clawtilla fleet import <dir> --preview` shows each item, `exists`/`new`, whom a routine/trigger wakes and when, a project's agents and goal, how many settings need `--allow-dangerous` with each one's value and yours, what replacing yours would loosen, and `to_fill`.
- `clawtilla fleet import <dir> [--skip KIND:ID] [--add KIND:ID] [--replace KIND:ID] [--rename KIND:ID=NEWID] [--allow-dangerous]`. Existing items skipped unless told, and so is a project that agents already here would read (`--add project:ID`). Settings naming a place on the other machine (workspace, mounts, sockets, container names) are left out and listed; an item with a secret reference is refused whatever is allowed. Any setting not marked harmless (`CLAWT_SCHEMA_FLAG_PACK_OK`), not what the item would have here anyway and not only tightening refuses the WHOLE import without `--allow-dangerous`: confinement, action rules, tools, every `env` name, integration fields, a routine's `when`, unknown keys, a team or agent id something here already names (security.md has the rule). `--replace` also asks about limits of yours the pack drops or loosens (a trigger's `repo`/`branch`/`events`/`ignore_actors`/`max_pending`, a routine's `max_runs_per_day`/`once`/`expires`, a project's budget and hard stop). A `KIND:ID` the pack does not have is refused, nothing taken. A rename reaches what else in the pack names the item (routine/trigger/project agents, reviewers, teams, condition leaves); a skill cannot be renamed.
- Agents arrive held (`runtime.autostart: false`), routines and triggers `enabled: false`, skills disabled, persona files never overwritten; import is a history version (author `import`).
- After: fill `to_fill`, read and enable skills ([skills-and-teach.md](skills-and-teach.md)), start agents, enable routines and triggers.

## Troubleshooting

| Symptom | Do |
|---|---|
| failed "the daemon restarted while this ran" | `clawtilla task retry <id>` |
| `blocked` never starts | `clawtilla task show <blocker> --journal`; retry or `task unlink` |
| stuck in `stalled` | nobody decided: `clawtilla task retry <id>`, `clawtilla task review <id> accept "what was done"`, or `clawtilla task cancel <id>` |
| stuck in `review` | reviewer silent or rounds exhausted: `clawtilla task review <id> accept|changes "..."` |
| `repo` refused | ssh/remote-podman assignee, or bad path/base; refusal quotes git |
| project work refused `LOOP_LIMIT` | hard stop hit: raise `monthly_budget_usd` or wait for the month |
| delegator never heard back | check `clawtilla task show --journal`; settle notice goes to the delegating room |
| `task.stuck` `orphaned` | the owner is idle (often stopped) with the task open: `clawtilla agent start <owner>`, or `clawtilla task cancel <id>` and delegate it again |
| `task.stuck` `missed_handback` | the owner's mailbox holds the settle notice: is the owner running, held (`agent.failover`), or over its daily cap? |
| `task.stuck` `hung_turn` | `clawtilla activity`, then `clawtilla agent interrupt <owner>` if the CLI is wedged |
