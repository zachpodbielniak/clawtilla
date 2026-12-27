# The `clawtilla` CLI, part 1: connecting, the fleet, agents, messages, tasks

Every top-level command comes from the verb table in clients/cli/main.c
(`static const ClawtVerb verbs[]`); `scripts/list-cli-commands.sh` prints
them. Part 2 ([cli-2.md](cli-2.md)) covers spend, computers, config,
integrations, routines, skills and backups. Task-shaped sequences are in
[recipes.md](recipes.md).

Most commands talk to a running `clawtillad` over its socket. The ones that
do not: `clawtilla backup`, `clawtilla remote`, `clawtilla daemon`,
`clawtilla config validate --file`, `clawtilla agent face --list/--svg`,
`clawtilla team tag list --well-known`, and every command's usage text.

## Global options (before the command only)

Global flags are parsed only from words *before* the verb, so a message body
can never be eaten as a flag. `clawtilla agent list -s SOCK` does not work;
`clawtilla -s SOCK agent list` does.

An option a command does not take, a missing value or a number that is not one
is refused with exit 1 and nothing is sent, and so is a word too many after a
command that takes only names. Free text (a message, an answer, a comment, a
description) is sent as typed. A session's name is words, never an
option: `session new scout --name x` is refused.

| Option | Meaning |
|---|---|
| `-c, --config FILE` | fleet config (default `~/.clawtilla/config.yaml`) |
| `-s, --socket FILE` | the daemon's unix socket |
| `-p, --profile NAME` | a saved connection (`clawtilla remote list`) |
| `-H, --host HOST` | reach a daemon at this address, not the local socket. Plain text only -- there is no `--tls` here, so the bearer token crosses the network unencrypted; keep it to a tailnet, or save a TLS connection with `remote add --tls` and use `-p` |
| `--port PORT` | port for `--host` (default 8792) |
| `--token TOKEN` | bearer token for `--host` (visible in the process list) |
| `--token-file FILE` | read the `--host` token from FILE (`-` = stdin); prefer it |
| `-V, --version` | clawtilla and libreclaw versions |
| `--license` | AGPL-3.0-or-later notice |
| `--generate-config` | print a starter config YAML (data/default-config.yaml) |
| `--generate-systemd-service` | print a `systemd --user` unit (`clawtilla.service`; `ExecReload` sends SIGHUP); it runs the file named with `-c` |

No arguments prints the command list and exits non-zero.

## `clawtillad` (clients/daemon/main.c)

| Option | Meaning |
|---|---|
| `-c, --config FILE` | config path |
| `-f, --foreground` | stay in the foreground, log to stderr |
| `-b, --bind IP[:PORT]` | listen here *instead of* the configured network addresses; repeatable (`'[fd7a::1]:9000'` for IPv6) |
| `--no-bind` | unix socket only, no network listener |
| `-V, --version` | version |

SIGHUP reloads the config; SIGINT/SIGTERM shut down. `clawtilla daemon`
runs the same daemon in the foreground.

## Daemon, connections, devices

| Command | What it does |
|---|---|
| `clawtilla daemon` | run the daemon in the foreground (same code as clawtillad) |
| `clawtilla [-c FILE] daemon token` | print the TCP/tailnet bearer token, read from `daemon.token_file` or `<state_dir>/tcp-token` of the loaded config (never over IPC); with `-s` and no `-c` it refuses, since it cannot read the token of the daemon at that socket |
| `clawtilla remote list` | saved connections (`connections.yaml`; tokens never printed) |
| `clawtilla remote add <name> <host> [--port N] [--token-file F \| --ask-token] [--tls] [--insecure]` | save a connection; the token from a file (`-` = stdin) or a no-echo prompt. `--token` and unknown flags are refused (VENTURE #798): a token in argv is readable by every user |
| `clawtilla remote pair <name> <host[:port]> <code> [--device-name N] [--tls] [--insecure]` | trade a pairing code for a device token |
| `clawtilla remote rm <name>` | forget one |
| `clawtilla device list` | paired devices (never tokens) |
| `clawtilla device pair [--name NAME] [--qr [--qr-light]]` | print a six-digit, five-minute, single-use code (owner only) |
| `clawtilla device revoke <id>` | kill that device's token and its live connections |
| `clawtilla status` | what this daemon runs now, including any hold and its draining count |
| `clawtilla pause [agent]` | hold the fleet (or one agent): stop delivery, let turns finish |
| `clawtilla resume [agent\|--all]` | lift the hold; queued work goes out in order. `--all` lifts named holds too |
| `clawtilla activity` | every turn running across the fleet, with its last step |
| `clawtilla policy-hook --agent ID --token-file PATH` | Claude Code's PreToolUse hook; the daemon writes it into agent settings -- not for people |

## `clawtilla agent <verb>`

| Verb | What it does |
|---|---|
| `list` | every agent, state, queue depth |
| `show <agent>` | one agent in full |
| `new` / `new --ai "<description>" [--id X] [--name X]` | design an agent interactively or with the model; commits and starts it |
| `create --id <id> [--name X] [--model X] [--computer X] [--image X] [--vm-image PATH] [--face SHAPE] [--color HEX] [--no-start]` | add from flags and start it. Any other `--some-key value` is sent as field `some_key`. `--computer`: none, host, container, vm, distrobox, ssh, display; `--vm-image` is required for vm |
| `rm <agent> [--purge]` | remove; `--purge` deletes its files |
| `reap <agent> [--force]` | end an ephemeral agent; `--force` drops its open work |
| `start` / `stop` / `restart <agent>` | lifecycle. Requests that overlap are each answered: a second restart joins the first, a stop wins over a restart (which then errors "was stopped"), a start during either is refused with why -- wait, then try again |
| `interrupt <agent>` | stop what it is doing now; leave it running |
| `reset <agent>` | clear every stored libreclaw session (`clawtilla agent reset`). This is not `session reset`, which drops one named conversation |
| `logs <agent>` | its log |
| `set <agent> <key> <value>` | change one agent-relative key (`model.model`, `tools.allow`, ...); lists are comma-separated; prints whether to restart or reset |
| `files <agent>` / `edit <agent> [FILE...]` | the org files that become its prompt; open in `$EDITOR` |
| `mount list <agent>` | its own shared folders |
| `mount add <agent> <source> <target> [ro\|rw] [--relabel WHICH]` | share a folder with just this agent (default ro; next start) |
| `mount rm <agent> <target>` | stop sharing it |
| `avatar show <agent> [FILE]` / `avatar set <agent> <file>` / `avatar clear <agent>` | profile picture |
| `face <agent> [SHAPE\|initials\|auto\|random] [--color HEX\|auto]`, `face --list`, `face --svg <agent\|SHAPE> [--color HEX] [--size N]` | the generated face |
| `git-init [agent]` | version an agent's state directory |
| `discover` | agents on disk the config does not know |
| `import <id> [--from DIR \| --link DIR \| --git URL] [--keep-git]` | adopt one, keeping its state; left stopped; with no option the id must be one `agent discover` lists |
| `forget <id>` | move it aside; nothing deleted |
| `rename <id> <new-id>` | a new id for a STOPPED agent (0.92.0): workspace (when at the default path), state dir, its dm/session/inbox rooms (transcripts rewritten), every task naming it, its named sessions and every config value flagged `AGENT_REF` (room members, routines, triggers, chief_of_staff, review_by, mounts, projects, integrations, federation.inbox_agent) move with it. An own CONTAINER (0.92.1) is stopped, committed to `localhost/clawtilla/<new>:renamed-<when>`, set aside as `<name>.before-rename` (kept; `podman rm` it later) and `computer.container.image` is set to the commit, so installed state survives; the exchange dir moves too. Refused: running, mailbox not empty, a distrobox/VM of its own, podman unable to say whether the container exists, an existing `.before-rename`, helper/scratch/rehearsal agents. Federation peers see the new id at the next roster push |

Keys and their effects: [config-keys.md](config-keys.md), [agents.md](agents.md).

## Messages, rooms, notices

| Command | What it does |
|---|---|
| `clawtilla send <agent-or-room-or-AGENT@FLEET> <message...>` | send; words after the target are joined, quoting optional. Mid-turn in your conversation it is held until the turn ends (`Held:`); under `agents.steer: all` it goes into the running turn instead (`Sent into ...'s running turn`), which the agent reads before it answers. `AGENT@FLEET` writes to a linked fleet's agent and prints the `fed:` room (read it with `room history`). In an agent's shell it is that agent's own `clawtilla_message_agent`/`clawtilla_post_room`: from you, same limits and refusals, prints what the tool says, and `$OVERRIDE(` in it is plain text |
| `clawtilla view status [--watch]` / `view off [--agent ID \| --room ROOM \| --all]` / `view relay --agent ID` | Remote view: which conversations have the operator's screen on, and with `--watch` every lease change and call; the kill switch (default: every lease); the agent's `clawtilla-view` MCP server, started from its `.mcp.json`, never by hand. See remote-view.md |
| `clawtilla call <agent>` / `call start <agent>` `[--input DEVICE] [--output DEVICE] [--echo]` | talk to a running agent out loud, from this machine's microphone and speaker; `m` mutes, `q` or Ctrl-C hangs up; `--echo` (headphones) leaves out the echo canceller. A person's command: an agent's socket serves no `call.*` frame. See calls.md |
| `clawtilla call check [<agent>]` | try what hears and what speaks, end to end, without an agent or a microphone; exit 1 and the setting to change when either does not work |
| `clawtilla call check --matrix [<agent>]` | what calls over Matrix lack, for each agent there and on its homeserver; rings nobody; exit 1 when anything is missing |
| `clawtilla call answer [<ring>]` / `call decline [<ring>]` | take the call of an agent that rings, on this machine; or do not |
| `clawtilla call status` / `call hangup [<call>]` | the calls that are on; end one (the only one, when none is named) |
| `clawtilla call models` / `call models download <name>` | the local speech models known to work; fetch one, checked against its checksum. Only on the daemon's machine |
| `clawtilla point [--agent ID] [--work]` | Point and Chat: asks the running clawtilla-gtk (its `app.point` over the session bus), else clawtilla-lrg (`org.clawtilla.Lrg.Point`), else starts `clawtilla-gtk --point`, to capture what the pointer is on and open the bubble. Talks to the client, never the daemon: no socket, no token. Bind it to a key on any desktop (point.md) |
| `clawtilla chat <agent> [--session <sid\|name>]` | interactive chat; prints the agent's replies in the operator's DM (or the `--session` room) as they arrive, no history replay; `--session` sends into that named session's room |
| `clawtilla session list <agent> [--archived]` | named sessions, and with `--archived` those put away too (every finished call is one): name, room, last activity, unread, and `room@message` a fork came from (`-` for none) |
| `clawtilla session new <agent> [name]` | open one; default name `New session` |
| `clawtilla session rename <agent> <sid> <name>` | rename it |
| `clawtilla session archive <agent> <sid>` | hide it; the transcript stays |
| `clawtilla session rm <agent> <sid> [--yes]` | delete it; without `--yes` prints the loss and deletes nothing |
| `clawtilla session reset <agent> <sid>` | drop that one libreclaw conversation; not `agent reset` |
| `clawtilla session fork <room> <message-id> [--name <name>]` | a new session with `<room>` up to and including that message; prints sid, room, name and `native` or `replay` (and why it is a replay) |
| `clawtilla mailbox list <agent>` / `dead <agent>` | queued items / dead-lettered ones (a running agent's mailbox is empty: delivery acks at the socket) |
| `clawtilla mailbox ack <agent> <item>` / `requeue <agent> <item>` | `ack` takes a waiting or dead item out of the queue undelivered (refused once it was handed over); `requeue` retries a dead one |
| `clawtilla mailbox purge <agent>` | drop expired items |
| `clawtilla room list` | rooms and members |
| `clawtilla room create <room> [MEMBER...] [--members a,b]` | make a group room; every member must be an existing agent id (refused otherwise, nothing written). `room add <room> <agent>` takes one agent, checked the same way |
| `clawtilla room add <room> <agent>` | add a member |
| `clawtilla room history <room> [--ids] [--limit N] [--before MESSAGE-ID]` | its last N messages (50), reactions under each; `--ids` prefixes message ids; `--before` the page before that message (stderr says the next one to ask for); `--all` alone: the whole conversation (0.102.0) |
| `clawtilla room react <room> <message-id> <emoji\|:shortcode:> [--remove]` | put an emoji reaction on a message, or take it back (0.83.0) |
| `clawtilla room share <room> <fleet-alias>` / `unshare` | share a declared room with a linked fleet (both grants need `join_rooms`); it appears there as `fedroom:HOST:ROOM` |
| `clawtilla room read <agent\|room>` / `room read --all` | mark read |
| `clawtilla notices [--agent A] [--all]` | what wants you, and alerts |
| `clawtilla notices read <ID\|--all>` / `dismiss <ID>` / `clear [--agent A]` | settle notices; one id each, and a stray word is refused (`clear scout` clears nothing: say `--agent scout`) |
| `clawtilla mute <agent> [--for 90s\|30m\|2h\|3d]` | silence its notifications (bare number = minutes) |
| `clawtilla unmute <agent>` | let them through again |
| `clawtilla event list [subject]` | the daemon's event history; subject is an agent, room or task |

See [mailboxes-and-rooms.md](mailboxes-and-rooms.md).

## Teams, projects, accounts, history, fleet packs

| Command | What it does |
|---|---|
| `clawtilla team list` | teams, leads, how many running |
| `clawtilla team create <id> [DESCRIPTION]` | add one |
| `clawtilla team set <id> <key> <value>` | name, description or color |
| `clawtilla team rm <id>` | remove; its agents become teamless |
| `clawtilla team assign <agent> <team> [lead]` | sets the agent's `team` and `team_role` (lead or member) |
| `clawtilla team tag list [--well-known]` / `tag add <team> <tag>` / `tag remove <team> <tag>` | team tags (e.g. `ephemeral`, `office-custodial`) |
| `clawtilla project list` | projects and this month's spend |
| `clawtilla project create <id> [KEY=VALUE...]` | keys: name, directory, goal, review_by, agents, monthly_budget_usd, budget_warn_percent, budget_hard_stop |
| `clawtilla project set <id> <key> <value>` / `rm <id>` | change (`""` removes a field) / remove |
| `clawtilla account list` / `login <id>` | separate CLI logins; `login` runs the CLI's sign-in for that account |
| `clawtilla account add <id> <provider> <dir> [DESCRIPTION]` / `rm <id>` | add or remove a login |
| `clawtilla history [list] [config\|persona\|skill] [SUBJECT]` | versions of config, persona files (`<agent>/<file>`), skills |
| `clawtilla history show <id>` / `diff <id> [<newer>]` / `restore <id>` | inspect, compare (one id = against now), restore (a new save) |
| `clawtilla fleet export <dir>` | write a pack: agents, teams, routines, triggers, projects, personas, skills; secrets and paths listed to fill |
| `clawtilla fleet import <dir> [--preview] [--skip K:ID] [--add K:ID] [--replace K:ID] [--rename K:ID=NEW] [--allow-dangerous]` | import; a project your agents would read waits for `--add`; places on the other machine are left out; a secret reference is refused; agents, routines and triggers arrive held, skills disabled; a K:ID not in the pack is refused; a skill that would not load refuses the whole import, and your copy stays |

See [teams-and-ephemeral.md](teams-and-ephemeral.md), [tasks-and-projects.md](tasks-and-projects.md).

## Tasks, decisions, waits

| Command | What it does |
|---|---|
| `clawtilla task list [--history] [--state S] [--agent A] [--origin A] [--limit N] [--before CURSOR] [--json [--fields a,b]]` | tasks (default verb), newest first; `--agent` does it, `--origin` asked for it; every filter works with and without `--history`. stdout is only the tasks; with `--json` the last stderr line is `{"next":CURSOR or null,"skipped":N,"omitted":N,"skipped_tasks":[...]}` |
| `clawtilla task show <task> [--journal]` | one task, and what happened to it |
| `clawtilla task create [--agent A] [--title T] [--after T1,T2] [--review lead\|delegator\|operator\|AGENT\|none] [--repo DIR [--base REF]] [--project ID] "<what to do>"` | without `--agent` it goes on the backlog, keeping `--review AGENT|operator|delegator` through assignment (`lead` is refused there; no `--review` takes the assignee's `review_by` at `task assign`); `--agent AGENT@FLEET` hands it to a linked fleet (a proxy task here). In an agent's shell the task is that agent's: a backlog item it wrote down, or with `--agent` its own `clawtilla_delegate` (same refusals; the result comes back to it) |
| `clawtilla task assign <task> <agent>` | hand a backlog task out; from an agent's shell only to somebody it may delegate to |
| `clawtilla task comment <task> <text>` | add a note, sent on to the assignee while it works; run in an agent's shell it is that agent's, never the operator's |
| `clawtilla task link <task> <waits-for>` / `unlink <task> <waits-for>` | dependencies |
| `clawtilla task review <task> accept ["<what was done>"]` / `review <task> changes "<what>"` | verdict; `accept "<what was done>"` also closes a `stalled` task as done |
| `clawtilla task diff <task>` | what its checkout changed |
| `clawtilla task candidates <group>` | the best-of group on `task.show`: attempts, state, model, spend, diffstat |
| `clawtilla task pick <group> <candidate\|accept\|reject>` | operator verdict (`task.rank`) |
| `clawtilla why <file>[:<line>[-<line>]] [--json] [--tree] [--cost]` | who wrote these lines: commit, task, agent and turn, the edit step, who asked and the request ([provenance.md](provenance.md)) |
| `clawtilla rehearse --agent A "<brief>"` / `--routine R` / `--trigger T [--payload F]` / `--task T` | run it against throwaway copies; outward calls stubbed ([rehearsals.md](rehearsals.md)) |
| `clawtilla rehearsal list` / `show <id> [--json]` / `cancel <id>` / `rm <id>` | rehearsals: the report, ending one, removing one |
| `clawtilla task checkout-remove <task> [--force]` | remove its checkout (keeps the branch) |
| `clawtilla task venture-retry <task>` | resend to VENTURE |
| `clawtilla task cancel <task>` | cancel it and what it spawned, stalled or not; non-zero exit naming the state when nothing was cancelled |
| `clawtilla task retry <task\|inc-id> [reason]` | send a failed run round again; refused for a best-of group (delegate again) |
| `clawtilla task incidents` | broken runs, and who was told |
| `clawtilla decision [list [--all]]` | what agents asked you, with each one's `options:` when it has a fixed set |
| `clawtilla decision reveal <id>` | operator only: the call an open approval is about, with nothing masked (kept in memory until it is settled; refused in an agent's shell) |
| `clawtilla decision answer <id> "<free text>"` / `dismiss <id>` / `delete <id>` | answer; dismiss = agent uses its default; delete = remove for good. In an agent's shell the answer is recorded as yours; you cannot answer what you asked yourself (dismiss/delete it to withdraw), nor touch a `review-*` or `best-of-*` card, which is the operator's (use `task review` if you are the reviewer) |
| `clawtilla wait list [agent]` / `wait cancel <id>` | what agents are waiting for |
