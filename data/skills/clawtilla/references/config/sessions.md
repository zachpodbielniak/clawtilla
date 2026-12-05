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
land is tried again the next time a session is archived or the
daemon starts.

Not rendered into libreclaw: the daemon does this.
