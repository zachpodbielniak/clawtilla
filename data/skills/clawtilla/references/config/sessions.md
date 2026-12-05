# Configuration: `sessions`

GENERATED FILE -- do not edit.  Produced from
`src/config/clawt-config-schema.c` by `make config-files`.

The full documentation of every key in this section.  The index of
all of them is ../config-keys.md.

## `sessions`

Named conversations, across the fleet.

Not rendered into libreclaw: the daemon does this.

### `sessions.archive_drop_days`

- Type: integer
- Default: `7`
- Since: 0.82.0

How many days an archived session keeps its libreclaw conversation.

0 drops that conversation as soon as the session is archived. The
transcript stays until the session is deleted. A drop that does not
land is tried again when that agent's link finishes hello, once an
hour, and the next time a session is archived. A deleted session
stays as a hidden row and is not given dropped_at. The sweep asks
again while the link is down, and again after a busy answer. The
row is removed when the drop lands. It is removed without a drop
on a definitive refusal (invalid, unsupported, absent or failed),
when the room has no session key, when the agent is gone from the
config, or when the link is up and cannot drop.

Not rendered into libreclaw: the daemon does this.

### `sessions.fork_replay_max_bytes`

- Type: integer
- Default: `32768`
- Since: 0.82.0

How long the history a replayed fork hands the agent may be, in bytes.

A fork that cannot use the CLI's own fork hands the agent the
conversation up to the fork point with the first message sent in the
new session. When that history is longer than this, the first message
and the most recent ones that fit are kept, and the agent is told how
many were left out. Values below 1024 are read as 1024.

Not rendered into libreclaw: the daemon does this.
