# Configuration: `remote_view`

GENERATED FILE -- do not edit.  Produced from
`src/config/clawt-config-schema.c` by `make config-files`.

The full documentation of every key in this section.  The index of
all of them is ../config-keys.md.

## `remote_view`

Remote view: the eye beside a client's message box, which lets the
agent in that one conversation see the operator's own screen -- and,
with Drive switched on, act on it -- for as long as it stays on. The
tools run on the client's machine and reach the agent through the
clawtilla-view relay in its .mcp.json. See docs/remote-view.org.

### `remote_view.enabled`

- Type: boolean
- Default: `true`
- Since: 0.93.0

Whether any client may turn remote view on. Off, every offer is
refused and every agent's remote-view tools answer that it is off.
Which agents are given those tools at all is tools.remote_view on
each agent.

### `remote_view.allow_drive`

- Type: boolean
- Default: `true`
- Since: 0.93.0

Whether a client may let an agent drive: type, click, launch apps or
run code on the operator's machine. Off, the Drive switch is refused
and only observing tools (pictures, window lists, text) can be
offered. Drive is off on every new lease either way; this is the
ceiling, not the default. Each drive call is also put through
policy.rules as view:ENDPOINT.TOOL with the desktop_input class.

### `remote_view.max_lease_minutes`

- Type: integer
- Default: `60`
- Since: 0.93.0

The longest a client may turn remote view on for at once, in minutes.
A longer request, or a renewal (view.renew), is shortened to this.
clawtilla's own clients do not renew: the eye goes off when the time
is up, and turning it on again starts a new lease.

### `remote_view.call_timeout_seconds`

- Type: integer
- Default: `30`
- Since: 0.93.0

How long the operator's client has to answer one remote-view call
before the agent is told it did not. A client that stops answering
fails the call; it never holds the agent's turn.
