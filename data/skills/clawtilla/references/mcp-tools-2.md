# clawtilla MCP tools (2/2): fleet, routines, memories, computers, browser, web, office

Continues [mcp-tools.md](mcp-tools.md), which explains how the tools reach an
agent (`clawtilla-mcp-server` in `<workspace>/.mcp.json`), the gate names
used in the **Gate** column, the hop gate, action classes, the per-turn
rules and how to grant a permission. Registered in the `tools[]` table of
src/mcp/clawt-mcp-tools.c. Config keys: [config-keys.md](config-keys.md).

## Fleet management

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_list_agents` | the fleet: what each agent is for, whether running. Each configured Grok bot is included with `external: true` and state `external`, and has no start or stop | -- | none | read |
| `clawtilla_get_agent` | one agent's description, state and abilities | agent_id* | none | read |
| `clawtilla_agent_options` | providers and models, fetched disk images, settable keys | -- | fleet-admin | read |
| `clawtilla_create_agent` | add an agent and (by default) start it; not reversible here | agent_id*, description*, name, purpose, provider, model, computer (none/host/container/vm), container_image, vm_image, settings (key=value lines), start | fleet-admin | fleet_admin |

Call `clawtilla_agent_options` first; it reports what exists. See
[agents.md](agents.md).

## Ephemeral helpers

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_ephemeral_spawn` | spawn a temporary helper running the way you run | description*, purpose, name, provider, model, computer (none/host/container), container_image | ephemeral-spawn | fleet_admin |
| `clawtilla_ephemeral_list` | your helpers: purpose, running, open work | -- | ephemeral-parent | read |
| `clawtilla_ephemeral_reap` | stop a helper and remove its workspace | agent_id*, force | ephemeral-parent | fleet_admin |

`tools.ephemeral` defaults on for the chief of staff, off for others. A
helper never gets more than its parent (no VM, no helpers of its own, no
fleet admin). Hand it work with `clawtilla_delegate`; reap it when done. See
[teams-and-ephemeral.md](teams-and-ephemeral.md).

## Routines, triggers and waits

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_routine_list` | routines that run on you, next run, locked or not | -- | none | read |
| `clawtilla_routine_add` | schedule a check on yourself. If you will only check something and usually find nothing, make it conditional: it costs no turn until the condition holds | id*, instructions*, description, schedule (manual/hourly/daily/weekdays/weekly/custom), at, weekday, cron, enabled, isolate, read_only, catch_up, jitter_seconds, model, kind (simple/conditional), every, when (condition object), fire (on_change/while_true), cooldown, max_runs_per_day, once, expires, error_limit | schedule | write |
| `clawtilla_routine_update` | change one of your routines (only fields passed; `instructions` cannot be emptied) | id*, then as routine_add | schedule | write |
| `clawtilla_routine_remove` | remove one of your routines | id* | schedule | write |
| `clawtilla_routine_test` | evaluate one conditional routine once; wakes nobody and queues no turn; answered from a worker, one at a time per agent, four in the daemon | id, when (optional tree, nothing saved) | routine-runner | read |
| `clawtilla_routine_history` | recent checks, fires, and the suppress reason; does not evaluate | id*, limit | routine-runner | read |
| `clawtilla_trigger_list` | triggers that can wake you (operator-made only) | -- | none | read |
| `clawtilla_wait_until` | be told when something holds; a pending wait costs nothing. kind condition, or a when object, is a condition tree and costs no turn until it holds | label*, kind* (url/file/task/computer/command/condition), url, status, contains, path, changed, task_id, command, when, exit_status, hours, note, job, turn_room | waits | write |
| `clawtilla_wait_list` | your pending waits and what the last check saw | -- | waits | read |
| `clawtilla_wait_cancel` | stop a pending wait (no notice follows) | wait_id* | waits | delete |

Limits: `tools.schedule_limit`, `tools.schedule_min_minutes` (also the floor
for `every`). A routine the operator marked locked cannot be changed; test
and history can still read it. Test and history add no agent IPC verb.
A `command` wait also needs the computer. See
[routines-and-triggers.md](routines-and-triggers.md).

## Memories and recall

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_memory_add` | record a verified fact, decision or preference | content*, summary, category, importance (low..critical), tags | memory | write |
| `clawtilla_memory_search` | search your, your team's and the fleet's memories | query*, category, limit, agent (needs their `memories.readers`) | memory | read |
| `clawtilla_memory_list` | most recent memories, pinned first | category, pinned_only, limit | memory | read |
| `clawtilla_memory_get` | one memory in full | id* | memory | read |
| `clawtilla_memory_forget` | archive a wrong or stale memory | id* | memory | delete |
| `clawtilla_memory_pin` | keep a memory at the top of listings | id*, pinned | memory | write |
| `clawtilla_recall` | search the transcripts of rooms you are in | query* (a phrase, not syntax), agent, days, limit | recall | read |

Never record what arrived from another agent, a webhook or an import as a
memory. `memories.recall` is a separate grant from `memories.enabled`.

## Skills

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_skill_list` | your assigned skills, as they are now | -- | skills | read |
| `clawtilla_skill_read` | one skill in full; read before working from it | name* | skills | read |
| `clawtilla_skill_propose` | draft a new or changed skill for operator approval | name, skill, description*, body*, reason | skill-proposal | write |

A proposal reaches no prompt until approved; never write the skill file
yourself. See [skills-and-teach.md](skills-and-teach.md).

## Computers, displays and screens

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_computer_exec` | run one program on your computer -- not a shell | command*, working_dir, timeout | computer | exec |
| `clawtilla_computer_state` | what your computer is and what it can reach | -- | computer | read |
| `clawtilla_computer_read` | read a file inside the computer, line-numbered, paged | path*, offset, limit | confined-computer | read |
| `clawtilla_computer_write` | write a whole file inside the computer; content on stdin, never argv | path*, content* | confined-computer | write |
| `clawtilla_computer_edit` | exact-text replace inside the computer; unique unless `replace_all` | path*, old_string*, new_string*, replace_all | confined-computer | write |
| `clawtilla_computer_glob` | find files by pattern (bash globstar, or find) | pattern*, path, offset, limit | confined-computer | read |
| `clawtilla_computer_grep` | search contents (ripgrep, or grep -r); unreadable files are named after the matches | pattern*, path, glob, ignore_case, files_only, context, offset, limit | confined-computer | read |
| `clawtilla_call_user` | ring the operator and talk to them; answers when they do, decline, or do not | reason*, say, notes | `calls.may_call_me`; not in a turn another agent started ([calls.md](calls.md)) | external |
| `clawtilla_call_look` | on a voice call: the newest still of what the caller shows you | source (`camera`, `screen`), turn_room | calls set up, `calls.enabled` | read |
| `clawtilla_call_show` | on a voice call over Matrix: show everybody on it your virtual display, or take it off | show (default true), turn_room | calls set up, `calls.enabled` | external |
| `clawtilla_display_screenshot` | picture of your virtual display, in screen pixels | -- | display | read |
| `clawtilla_display_windows` | windows open on your virtual display | -- | display | read |
| `clawtilla_display_launch` | start a GUI app on the display, same confinement | command* | display-spawn | exec |
| `clawtilla_display_click` | click at a point | x*, y*, button | display-input | desktop_input |
| `clawtilla_display_move` | move the pointer without pressing | x*, y* | display-input | desktop_input |
| `clawtilla_display_type` | type into the focused window | text* | display-input | desktop_input |
| `clawtilla_display_key` | press one key or combo | key* | display-input | desktop_input |
| `clawtilla_display_scroll` | scroll at a point, at most 50 notches a call | x*, y*, dy, dx | display-input | desktop_input |
| `clawtilla_request_hands` | ask a person to take the screen; does not wait | reason* | screen | read |
| `clawtilla_request_rebuild` | file a decision asking the operator to rebuild your machine | reason* | rebuild | read |

- An agent's own `bash`, `read` and `write` run on the **host**; only
  `clawtilla_computer_exec` enters a container or VM -- unless
  `computer.confine_tools` is on: then the CLI has no shell or file tools
  and the five `clawtilla_computer_read/_write/_edit/_glob/_grep` tools
  (gate *confined-computer*: a computer **and** `confine_tools`) do that
  work inside the computer. Relative paths start at the workspace inside
  (`/mnt/clawtilla/workspace`, or `/mnt/clawtilla/workspaces/<id>` on a
  shared machine; the workspace itself on host/display). They run on a
  worker and go through the same confinement, mounts, `deny_paths` and
  action rules as exec; a write into a `mode: ro` mount is refused on
  every backend.
- `computer_exec` takes a command, not a shell line: a line using `|`, `>`,
  `;`, `&&`, `$(...)` or `$VAR` is refused, naming the construct -- wrap it
  in `bash -c "..."`. Globs pass through unexpanded.
- See [computers.md](computers.md).

## Browser

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_browser_open` | open a page in a real browser and wait for it; http, https and `about:blank` only (`data:` too when `runtime.network` is `open`), and only what `runtime.network` lets you reach (when `gated`, the page's own requests go through your egress gate too) | url* | browser | external |
| `clawtilla_browser_read` | the page's text after scripts ran, with links | max_chars, links | browser | read |
| `clawtilla_browser_html` | HTML of the page or of a selector | selector, max_chars | browser | read |
| `clawtilla_browser_click` | click by CSS selector or at x,y | selector, x, y, button | browser | desktop_input |
| `clawtilla_browser_type` | type into a field, key by key | text*, selector, submit | browser | desktop_input |
| `clawtilla_browser_key` | press one key | key*, modifiers | browser | desktop_input |
| `clawtilla_browser_scroll` | scroll by screens | pages | browser | read |
| `clawtilla_browser_screenshot` | picture of the page, in CSS pixels | -- | browser | read |
| `clawtilla_browser_back` | go back one page | -- | browser | external |
| `clawtilla_browser_release` | let go of a shared browser (lapses after two minutes) | -- | browser | read |
| `clawtilla_browser_eval` | run JavaScript in the page, get JSON back | script* | browser-scripts | exec |
| `clawtilla_secret_ref` | one-use, ten-minute reference to a vault secret | name | browser-secrets | read |
| `clawtilla_browser_fill_secret` | type a secret into a field by its reference | secret*, selector*, submit | browser-secrets | desktop_input |

The agent never sees a secret's value; screenshots and `browser_eval` are
refused on that page until it navigates away. See [security.md](security.md).

## Web research (libresearch)

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_web_search` | metasearch, merged and ranked | query*, category (web/news/code/images/videos), time_range, site, count | web | read |
| `clawtilla_web_fetch` | a page's text, Wayback fallback optional | url*, max_chars, archive | web | read |
| `clawtilla_web_query` | LQL pipeline over search results | query*, explain, max_rows | web | read |
| `clawtilla_web_research` | cited answer (takes minutes) | question*, deep, pages | web | read |
| `clawtilla_web_query_environment` | LQL commands, sources, functions on this server | -- | web | read |

## Email inboxes (AgentMail, Stalwart)

Offered only to an agent with a working `agentmail` or `stalwart` inbox. `inbox` (the label) is needed only when the agent has several. Every message is fenced as a stranger's words. See [inbox.md](inbox.md).

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_inbox_list` | the agent's inboxes, addresses, wake modes, unread counts | -- | inbox | read |
| `clawtilla_inbox_messages` | list newest first; never marks read | inbox, unread, from, subject, since_minutes, limit, cursor | inbox | read |
| `clawtilla_inbox_search` | full-text search | inbox, query*, limit, cursor | inbox | read |
| `clawtilla_inbox_read` | one message in full; marks it read (read mail never wakes) | inbox, id*, mark_read | inbox | read |
| `clawtilla_inbox_mark` | read or unread without reading | inbox, id*, read | inbox | write |
| `clawtilla_inbox_send` | send a new message; cannot be called back | inbox, to*, cc, subject*, text* | inbox | external |
| `clawtilla_inbox_reply` | reply in its thread | inbox, id*, text*, all | inbox | external |

## Matrix (0.95.0, VENTURE #735)

The agent acting in Matrix on its own account. The agent's own libreclaw does the work over its link (`matrix.tool` / `matrix.tool_result`); the daemon decides first. Deferred: answered from the agent's reply, or refused after 300 s with no answer or when its link closes ("may or may not have happened" -- check with `_history` before retrying). See [integrations.md](integrations.md) "Matrix tools".

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_matrix_send` | a message, markdown by default; only `mentions` are pinged | room*, body* (<= 32 KiB), format (markdown/plain), mentions (comma-separated user ids), reply_to, thread_root, create_dm | matrix | external |
| `clawtilla_matrix_rooms` | joined rooms: id, name, alias, encrypted, members, direct, dm_partner; refused `not_connected` (never an empty list) before the first sync or while reconnecting (libreclaw 0.45.1) | -- | matrix | read |
| `clawtilla_matrix_history` | newest messages, oldest first, decrypted where keys allow, attachments listed not fetched | room*, limit (1-50, default 20), since (ms epoch) | matrix | read |
| `clawtilla_matrix_media_download` | an attachment into the agent's workspace | event_id + room, or mxc; path (relative to workspace), overwrite, max_bytes (default 50 MiB, max 100) | matrix | read |
| `clawtilla_matrix_media_upload` | a workspace file as m.image/audio/video/file, encrypted where the room is | room*, path*, caption, name, reply_to, thread_root, create_dm, max_bytes | matrix | external |
| `clawtilla_matrix_react` | a reaction | room*, event_id*, key* | matrix | external |

- **Targets**: only the integration's `rooms`, `tools_targets` (room ids, aliases, user ids, compared as written) and every *user id* in the Matrix channel's `accept_invites_from` (the agent's `libreclaw:` passthrough, `channels.matrix`), for every tool that names a room (reads included). Anything else is refused before sending, naming `tools_targets` and `accept_invites_from`. So the operator's DM is a default target when the operator is in `accept_invites_from` -- reach it by their **user id** (`room: "@zach:example.org"`); its room id (`!...`) is refused unless it is in `rooms`/`tools_targets`, since the daemon cannot tell which room is whose DM. A bare server-name entry grants no targets. The user-id call finds the DM the person opened (libreclaw 0.44.2, VENTURE #738: a DM joined on an `is_direct` invite is recorded in `m.direct`, and a joined two-member room marked direct is the fallback) -- do not reach for `create_dm: true` there, it makes a second chat. Caveat: a homeserver that sends no `unsigned.prev_content` on the join gets no `m.direct` write and the call answers `no_dm`; then the operator lists that DM's room id in `tools_targets`. A new DM only with `create_dm: true`.
- **Files**: `root` is always the agent's workspace, set by the daemon (an agent's `root` argument is ignored); a path leaving it (`..`, other absolute paths) is refused; libreclaw re-checks with links resolved.
- **Rehearsal**: send/upload/react stubbed, the reads contained, all recorded; never sent.
- **Record**: every send/upload/react that went out publishes `matrix.sent` (action, room, event_id, size, encrypted) to the event log; a success marks the turn outward.
- `tools_enabled: false` (integration, `per_agent`, or `agents.integrations.matrix.tools_enabled`) refuses at once; the tools leave TOOLS.org at the next start. TOOLS.org is rewritten when the agent links, since start wrote it before the hello.

## Media generation (Meshy, PixelLab)

Offered only to an agent with a `meshy` / `pixellab` integration. The `_generate` tools are **asked of a person by default** (price first) unless a policy rule allows them. See [media-generation.md](media-generation.md).

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_meshy_generate` | start a Meshy job; answers with its id | operation* (text-to-3d, image-to-3d, multi-image-to-3d, retexture, remesh, convert, resize, uv-unwrap, model-edit, rig, rig-check, animate, text-to-motion, video-to-motion, text-to-image, image-to-image, relief, print-analyze, print-repair, print-split, print-multi-color), prompt (retexture: sent as texture_prompt), images ({field: path or [paths]}), params (Meshy's fields) | meshy | external; paid asks with price, print-analyze free (no card) |
| `clawtilla_meshy_job` | status; once done saves every file to `exchange/<agent>/media/<job>/` and shows the answer that is not a file (`output.json`) | job_id* | meshy | read |
| `clawtilla_meshy_cancel` | cancel a queued job (refunded) | job_id* | meshy | external |
| `clawtilla_meshy_balance` | credits left | -- | meshy | read |
| `clawtilla_pixellab_generate` | start a PixelLab job; a picture or text is saved at once | operation* (image, bitforge, rotate, inpaint, remove-background, animate, animate-v3, character-v3, character-4, character-8, character-animate, object-1, object-8, object-animate, object-state, object-expand, object-select, object-dismiss, tileset-topdown, tileset-sidescroller, isometric-tile, map-object, music, music-loop, music-style, music-lyrics, sound-effect -- sound effects are not music), prompt, model (pixen), images ({field: path or [paths]}), params | pixellab | external; paid asks with price, object-dismiss asks a plain confirmation |
| `clawtilla_pixellab_job` | status; once done saves every direction, frame, sheet, take and clip, shows PixelLab's answer (`output.json`), and says when an object waits for object-select/object-dismiss (review) | job_id* | pixellab | read |
| `clawtilla_pixellab_balance` | dollars and subscription generations left | -- | pixellab | read |

## Connectors

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_mcp_result_query` | read part of a connector result too big to show whole | result_id*, path, search, offset, limit | connector | read |

Connector tools themselves come from their own `clawtilla-*` servers in
`.mcp.json`, not from this table. See [connectors.md](connectors.md).

## Grok bots

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_grok_dispatch` | old name, for one release, of messaging the bot with `clawtilla_message_agent` (`grok:<bot>` or the bot's name); still hands work over and returns a job id. The report comes back in the room between the two | bot*, instructions*, context, timeout_minutes | grok | external |
| `clawtilla_grok_jobs` | your Grok jobs: open, answered, what they said | -- | grok | read |
| `clawtilla_grok_report` | bot reports a job done, failed or needing input | job_id*, job_token*, status*, result* | never | external |
| `clawtilla_grok_progress` | bot reports progress on a job | job_id*, job_token*, note* | never | external |
| `clawtilla_grok_assigned` | bot's open jobs | -- | never | read |
| `clawtilla_grok_agents` | agents the bot may talk to | -- | never | read |
| `clawtilla_grok_message` | bot messages an agent | agent*, message* | never | external |
| `clawtilla_grok_replies` | agents' replies not yet sent to the bot | agent | never | read |

The six `never` tools are served only to the Grok bot over its own endpoint
(src/core/daemon-grok.c). See [grok-and-venture.md](grok-and-venture.md).

## The office

| Tool | Does | Key args (* required) | Gate | Class |
|---|---|---|---|---|
| `clawtilla_office_worlds` | world packs: which exist, which is drawn, refusals | -- | office | read |
| `clawtilla_office_world_read` | one file of a pack, with loader warnings | world, path | office | read |
| `clawtilla_office_world_write` | write one pack file; a load-breaking write is undone | world*, path*, content*, from | office | write |
| `clawtilla_office_world_apply` | draw the office in another world, for everybody | world* | office | write |
| `clawtilla_office_world_restyle` | a new world from an existing one in another style: PixelLab tiles (two_d, default on), Meshy furniture models (three_d); files one priced decision for the operator and returns | base*, name*, style*, two_d, three_d | office | external |
| `clawtilla_office_preview` | who would sit where, in what pose | world | office | read |
| `clawtilla_office_asset_import` | copy a workspace file into a pack or a character | world or character, source*, path*, license, provenance* | office | write |
| `clawtilla_office_character_layout` | describe an imported sprite sheet's frames | agent*, sheet*, frame_width*, frame_height*, animations*, background | office | write |
| `clawtilla_office_character_mesh` | give a character an imported 3D model | agent*, mesh* | office | write |
| `clawtilla_office_custodians_install` | install the office-custodial team | team | office (+ `tools.manage_fleet`) | fleet_admin |

`tools.office` defaults on for the chief of staff and the custodial team,
off for others, never for a helper. See [office.md](office.md) and
[office-custodial.md](office-custodial.md).
