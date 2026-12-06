# Provenance: from a line of code to the request

Since 0.82.0 (VENTURE #149). Full text: `docs/provenance.org`; wire: `docs/ipc-protocol.org`, "provenance.*".

## Ask it

- Operator: `clawtilla why src/foo.c:212` (`:200-220` for a range; no line = whole file, at most 2000 lines). `--json` for the `provenance.why` reply, `--tree` for every task in the delegation chain. git runs in the CLI; the daemon joins the rest. Daemon unreachable: it prints the commit and its trailers and says that is all.
- Agent: `clawtilla_why` (`path`, `line`, `line_end`, `repo` or `task`), READ, no gate. Only the checkouts of tasks you own (assignee, or you delegated it or one above it) and `provenance.agent_repos`; anything else is refused before git runs. A task, a ledger step, or the text of a request from a room you are not a member of is withheld (named, not quoted). git errors are not shown to you. `provenance.*` is refused on the agent socket.
- Clients: the task's **Changes** view in GTK, web and lrg has a **Why?** for a line of the diff.
- `provenance.steps {turn|task|rehearsal_id}`: the ledger's rows.

## What the answer holds

Per commit: `verdict` (`agent`, `not_agent`, `unknown`, `uncommitted`), `said` (one sentence when it is not plain), `commit`, `source` (`trailers`, `branch`, `none`), `trailers`, `hops` in order `task`, `agent`, `step`, `asked_by` (depth 1 = direct delegator), `request` (the highest `request_message` in the chain, quoted), `cost` (spend seen since the daemon started), and `checks` (disagreements and gaps).

## How it is written

- A task's checkout commits as `<agent> <checkout.author_email>` (default `{agent}@clawtilla.invalid`); its `prepare-commit-msg` hook appends `Clawtilla-Task`, `Clawtilla-Agent`, `Clawtilla-Turn`, `Clawtilla-Request` from `<git dir>/clawtilla/provenance`, which the daemon rewrites at each turn's start. Amend/squash keep them (`addIfDifferent`); `--no-verify` does not skip them.
- Only the checkout's own config is written. A worktree needs `extensions.worktreeConfig` in the repository's shared config: set once, the single write outside the checkout. The repository's own hooks still run through shims.
- The ledger `<state_dir>/provenance.db`: Write/Edit/MultiEdit/NotebookEdit with their path, Bash with its command (no path), `computer.exec`, every `clawtilla_*` call. Written by its own thread in batches; never on a turn's path. Details redacted (`clawt_redact_secrets()`, URL passwords too) before every clip, and a clipped detail drops the token the cut went through; a secret-handling tool (`clawtilla_browser_fill_secret`, `clawtilla_secret_ref`) records its name only. Kept `provenance.keep_days` (365).
- Turn ids (`turn-...`) are minted when a turn begins: on the task journal (`running in turn <id>`), `turn.cost`, every ledger row, the trailer.
- Rehearsals (#148) record into the same ledger with `rehearsal_id` set.

## Limits -- say them, never guess

- **Bash**: a shell can change any file; when only a shell could have, the step hop says "changed in a turn that ran a shell" and quotes the command.
- **Expired branch, no trailers** (commits before 0.82.0, or the hook bypassed): an author ending in the `checkout.author_email` suffix is answered `unknown` ("an agent wrote it; the task cannot be seen"); anything else `not_agent`, with the note that a deleted branch would look the same.
- A `clawtilla/<id>` branch also contains what it started from; a commit that is an ancestor of the task's base is not credited to it.
- A task pruned after `orchestration.task_retention_days`: only what the commit says. A turn older than `provenance.keep_days`: a `checks` entry.
- A trailer is never trusted alone: a turn the ledger puts on another task or agent is a `checks` entry.
- cmacs `M-x clawtilla-why` (CLI `--json` at point, org buffer) belongs in the cmacs repo and is not written yet.
