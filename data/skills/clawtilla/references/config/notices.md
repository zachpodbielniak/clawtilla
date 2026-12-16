# Configuration: `notices`

GENERATED FILE -- do not edit.  Produced from
`src/config/clawt-config-schema.c` by `make config-files`.

The full documentation of every key in this section.  The index of
all of them is ../config-keys.md.

## `notices`

The notification list the daemon keeps for every client.

Errors and notices -- a refused message, a turn that timed out, an
agent that stopped -- are recorded in <state_dir>/notices.db, read
and dismissed there, and drawn by every client from notice.list. Each
agent can be muted. These keys say how much of it is kept. See
docs/clients.org, "Notifications".

### `notices.keep`

- Type: integer
- Default: `500`
- Since: 0.52.0

How many notices are kept, newest first.

Read and dismissed ones count too: the list is a record, and a
dismissed row is still there with include_dismissed. Pruned at start
and then hourly. 0 keeps every one, until notices.keep_days.

### `notices.keep_days`

- Type: integer
- Default: `30`
- Since: 0.52.0

Days a notice is kept.

Pruned at start and then hourly, whichever of this and notices.keep
drops a notice first. 0 keeps them until notices.keep.

### `notices.degraded_cooldown_seconds`

- Type: integer
- Default: `600`
- Since: 0.91.1

How long after an agent's "is degraded" notice another is held back.

An agent whose link drops and comes back enters degraded each time,
and each entry was a notice and a push: 427 in three minutes for 38
agents, which buried everything else. One notice per agent per
cooldown now; a repeat inside it still changes the agent's state in
every client, it just is not a notice or a push. A daemon in its stop
drain sends none. 0 notifies every entry.
