# Configuration: `provenance`

GENERATED FILE -- do not edit.  Produced from
`src/config/clawt-config-schema.c` by `make config-files`.

The full documentation of every key in this section.  The index of
all of them is ../config-keys.md.

## `provenance`

The provenance ledger: what `clawtilla why` reads to go from a line of
code to the step, turn, task and request that wrote it.

<state_dir>/provenance.db keeps one row per step that can change
something: a file tool's edit with its path, a shell command, a command
on a computer, a clawtilla tool call. Rows are written by a thread of
the ledger's own, in batches, never on a turn's path. See
docs/provenance.org.

### `provenance.keep_days`

- Type: integer
- Default: `365`
- Since: 0.82.0

Days a ledger row is kept.

Pruned at start and then hourly. A commit older than this still names
its task and turn in its trailers; `why` then says the ledger has no
step of that turn. The daemon's record of which turn made a commit
(for a commit with no trailers) is pruned by the same age, counted
from when it was recorded. 0 keeps every row.

### `provenance.agent_repos`

- Type: list of strings
- Default: unset
- Since: 0.82.0

Repositories any agent may ask `why` about besides its own tasks'
checkouts. Absolute paths; a repository under one counts.

An agent may otherwise name only the checkout of a task it is
assigned or delegated (or sits above in the chain). The operator's
`clawtilla why` and provenance.why are not limited by this. Every
repository is read with git hardened against its own configuration
either way: listing one here lets agents read its history, not run
anything in it. See docs/provenance.org.
