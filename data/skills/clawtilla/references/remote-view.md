# Remote view

The operator can let the agent in one conversation see their own
screen -- and, if they switch on Drive, act on it -- by turning on the
eye beside the message box in clawtilla-gtk or clawtilla-lrg (VENTURE
#433, `docs/remote-view.org`). It is not your computer
(`computer.desktop.*`); it is theirs, and only while they keep it on.

## Your tools

Agents with `tools.remote_view` (on by default) have a `clawtilla-view`
MCP server. Its six tools are always listed, on or off:

| Tool | Use |
|---|---|
| `view_status` | On or off, until when, which endpoints, whether you may drive. Call it first. |
| `view_context` | Focused app, window title, selected text. No picture. Prefer it when text will do. |
| `view_screenshot` | `target`: `screen` (default), `focused`, `window` (with `window_id` from `view_windows`; gowl only), `pointer`. A PNG, longest side 1600 px. |
| `view_windows` | Windows and monitors with tags. `private: true` is a window on their deny list: do not ask what it is. |
| `view_list_tools` | Each endpoint's tools, marked `[observe]` or `[drive]`. |
| `view_call` | `endpoint` (`screen`, `gowl`, `cmacs`), `tool`, `arguments`: one of those tools. |

## The rules

- **"Off" is an answer, not a fault.** When a tool says "Remote view is
  off for this conversation. Ask the operator to turn it on (the eye
  beside their message box) if you need to see their screen.", ask them.
  Do not retry, and do not try another tool to get round it.
- **It is one conversation.** The lease covers the room the operator
  turned it on in, for you. The same tool called from another
  conversation answers off, and so does a call naming that room
  (`CLAWTILLA_ROOM_ID`) while your turn is somewhere else: the daemon
  believes the room only while you have a turn running in it.
- **Drive tools are refused unless they switched Drive on.** A refusal
  saying driving is not allowed, or naming an action rule, is final for
  this call: do not retry it. Ask the operator if you need it.
- **An action may ask them first.** A rule like `view:*=ask` makes each
  call wait for their decision. Waiting is normal.
- **A private window stays private.** `view_windows` marks a window on their deny list `private`. While one is open, gowl's and cmacs's window listings through `view_call` are refused, and a refusal never says which window it was. Do not try another tool to learn it.
- **An observing tool takes only arguments that observe.** gowl's `screenshot_client` takes `id`, `screenshot_monitor` takes `monitor`, `screenshot_region` takes `x`, `y`, `width`, `height`, `monitor`; none takes `path` (the picture comes back in the answer). A refusal lists what the tool takes.
- **Paths and window ids are theirs**, on their machine, not yours.
- **Look only as much as the task needs.** A screenshot of the whole
  screen shows everything they have open. Prefer `view_context` or one
  window when that answers the question.
- **Each message they send while it is on** starts with a line like
  `[Remote view: the operator's focused window is APP -- "TITLE". ...]`.
  That is the system's note, not their words.

## Operating it (for an agent that manages the fleet)

| Want | How |
|---|---|
| See who has it on | `clawtilla view status` (`--watch` follows `view.offered`, `view.withdrawn`, `view.call`) |
| Turn it off now | `clawtilla view off` (all), `--agent ID`, `--room ROOM`; the owner may end any |
| Never offer it to an agent | `agents.tools.remote_view: false` (removes `clawtilla-view` from its `.mcp.json`; the agent's session needs a restart to lose the tools) |
| Never allow driving | `remote_view.allow_drive: false` |
| Ask before every call | `policy.rules: ["view:*=ask"]`; before every click or keystroke anywhere, `desktop_input=ask` |
| Switch it off for the fleet | `remote_view.enabled: false` |
| Lease length | client `point.yaml` `view_minutes`, capped by `remote_view.max_lease_minutes` |
| Call timeout | `remote_view.call_timeout_seconds` |

A first-time agent needs one session restart to see the
`clawtilla-view` server. Turning the eye on or off never needs one.
Leases do not survive a daemon restart.

Gotchas:

- **gowl or cmacs missing from `view_status`.** Its MCP socket did not
  answer when the eye was turned on. The operator turns it off and on
  again once the program runs.
- **Under GNOME or KDE (portals) there is no window list.** `focused` is
  the whole monitor, `window` is refused, and only the focused window is
  checked against the deny list.
- **The web client has no eye.**
