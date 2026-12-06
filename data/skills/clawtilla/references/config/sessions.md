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
whose drop has not landed stays as a hidden row, is dropped by the
same sweep, and the row is removed once the drop lands.

Not rendered into libreclaw: the daemon does this.
