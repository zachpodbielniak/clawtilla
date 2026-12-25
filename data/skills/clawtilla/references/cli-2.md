# The `clawtilla` CLI, part 2: spend, computers, config, integrations, schedules, skills, backups

Continues [cli.md](cli.md) (global options, clawtillad, agents, messages,
tasks). Verified against clients/cli/main.c and clients/cli/backup.c.

## Spend, limits, health

| Command | What it does |
|---|---|
| `clawtilla cost [--today \| --days N] [--agent ID] [--by-day]` | spend per agent and total, last turn, idle flag (`orchestration.idle_hours`); `--by-day` adds 14 days (or N) |
| `clawtilla cost --by agent\|model\|origin\|day\|tag\|agent,tag [--csv] [--chart] [--task ID] [--today \| --days N] [--agent ID]` | group the ledger; UNPRICED turns are counted, not priced (unknown is not free). `--chart` is the tag bars and UpSet, then each bot. `--by agent,tag` is one row per bot (the turn once) and a row per tag. `--task` lists that task's priced turns and provenance paths. `--chart`, `--by agent,tag` and `--task` read this machine's ledger files, so they (and `why --cost`, `sentinel`, `backup`) are refused with `-H` or a `-p` naming a daemon elsewhere |
| `clawtilla limits [--cached] [--json]` | each provider login's plan windows, credits and resets; runs each CLI (up to 60 s) unless `--cached` |
| `clawtilla sentinel [--events DIR] [--output FILE\|-] [--days N] [--min-failures N] [--queue-wait SECONDS] [--daily-spend MICROS]` | read-only scan of the event log; writes `<state_dir>/sentinel.yaml` (the Issues view) |
| `clawtilla memory list <agent> [--category C]` / `search <agent> <query>` / `journal <agent>` | what an agent wrote down (read-only from the CLI) |
| `clawtilla memory undo <agent> <change> [--scope agent\|team\|fleet]` | revert one memory change |
| `clawtilla memory proposals <agent>` / `accept <agent> <proposal>` / `reject <agent> <proposal>` / `review <agent>` | shared-memory proposals |

See [spending-and-usage.md](spending-and-usage.md).

## Computers, files, browsers, folders

| Command | What it does |
|---|---|
| `clawtilla computer exec <agent> [--] COMMAND...` | run a command (an argv, not a shell line; use `bash -c '...'` for pipes) |
| `clawtilla computer status <agent>` | the machine's state, and (0.89.0) a `disk:` line: `/tmp` and writable-layer size, "tmp not mounted, rebuild to apply", over `computer.tmp_warn_gb` |
| `clawtilla computer start <agent>` | power it on |
| `clawtilla computer stop <agent> [--remove]` / `restart <agent> [--remove]` | `--remove` is required when stopping destroys it (a container's default) |
| `clawtilla computer rebuild <agent>` | rebuild the machine (refused while the agent runs; returns when it is done) |
| `clawtilla computer screen <agent>` / `takeover <agent>` / `release <agent>` | its screen; take the controls; give them back |
| `clawtilla computer shared` | machines agents share, and who is on each |
| `clawtilla computer desktop-mcp <agent>` | the guest-desktop MCP relay `.mcp.json` runs; not for people |
| `clawtilla cp <src> <dst>` | copy one file; exactly one side is `<agent>:<path>`; a path under `/mnt/clawtilla/exchange` works for every computer type, other agent paths only on host/display/ssh computers; the local side must be on the daemon's machine |
| `clawtilla browser [list]` | every browser session (`agents.browser.mode`) |
| `clawtilla browser open AGENT URL` / `click AGENT X Y` / `screenshot AGENT FILE` / `stop AGENT` / `secrets AGENT` | drive one; `secrets` lists vault entries it may fill |
| `clawtilla folders [list]` | host folders shared with the fleet |
| `clawtilla folders add <path> [inside] [--ro] [--team T] [--agent A] [--relabel WHICH]` | share one (no flag = every agent with a computer; flags repeat). A relative path is taken from your directory; with a daemon on another machine give the whole path there |
| `clawtilla folders rm <inside>` | stop sharing. `folders add/rm` exit 1 and name the agent when the fleet re-render refused one |
| `clawtilla image` | container images known (add to `defaults.container_images`) |
| `clawtilla image vm list` / `catalog` / `get <url-or-id> [name]` / `rm <name> [--force]` / `cancel <name>` | VM disk images |

See [computers.md](computers.md).

## Configuration and models

| Command | What it does |
|---|---|
| `clawtilla config show` | the daemon's loaded config |
| `clawtilla config validate` | validate what the running daemon holds |
| `clawtilla config validate --file PATH [--strict]` | validate a local YAML without a daemon; `--strict` makes warnings errors |
| `clawtilla config render <agent>` | the libreclaw config.yaml clawtilla writes for that agent |
| `clawtilla config edit` | open the local config in `$EDITOR`, then reload; not reloaded when the editor exits non-zero; refused with `-H` or a remote `-p` (the file is this machine's) and with `-s` unless `-c` names the file |
| `clawtilla config reload` | make the daemon re-read its config (as SIGHUP); exits 1 and names the agent when one's configuration was refused |
| `clawtilla model` | providers, their models, and which run agents (takes no verb) |

There is **no `clawtilla config set`**. Fleet-level keys change through `config edit`, or an
edit plus `config reload`; agent keys through `clawtilla agent set`; team and
project fields through `team set` / `project set`. Every key:
[config-keys.md](config-keys.md).

## Integrations, connectors, the broker

| Command | What it does |
|---|---|
| `clawtilla integration types` | kinds there are (matrix, mcp, notify, grokbot, ...) |
| `clawtilla integration list [agent]` / `show <name>` | instances, and what an agent has |
| `clawtilla integration add <name> <type> [key=value...]` | add one. A secret is `key=file:PATH`, `env:NAME` or `command:"..."`, as many as it needs; a list is `args=a,b`, with `\,` for a comma inside one item (quote it from the shell); a yes/no is true/yes/on/1 or false/no/off/0; anything else is refused |
| `clawtilla integration set <name> [key=value...]` / `set <name> --agent <id> key=value...` | change it, fleet-wide or for one agent |
| `clawtilla integration scope <name> all\|none\|<ids>` | who gets it; an agent that does not exist is refused |
| `clawtilla integration rm <name>` / `health <agent> [name]` / `test <name>` | remove; reachability; send one notification |
| `clawtilla integration matrix-login <name> <homeserver> <user>` | sign in (password on stdin, never stored) |
| `clawtilla integration matrix-rooms <name>` | rooms that account is in |
| `clawtilla matrix verify <agent> <@user:server> [DEVICE] [--wait\|--no-wait]` | start a device verification; `--wait` (default on a terminal) prints the 7 emoji + numbers and asks `Do they match? [y/n/c]`, exit 0 only if verified; `--no-wait` leaves the card in `decision list` |
| `clawtilla matrix bootstrap <agent> [--reset --yes] [--abandon-late]` | cross-signing; password echo-off/stdin; recovery key printed once; refused for 15 min after a timed-out one unless --abandon-late |
| `clawtilla matrix status <agent>` | can it verify; open cards; recovery key path (never the key) |
| `clawtilla connector catalog` / `list` / `registry-refresh` | known services; yours; import the MCP registry (`connectors.registry_enabled`) |
| `clawtilla connector add <name> --provider <id> [--account L] [--client-id ID] [--instance URL] [--scopes "a b"] [--scope all\|selected\|none] [--agents a,b] [--command CMD] [--url URL] [--tools a,b] [--apply-writes off\|all]` | add one; `--url` alone means any remote MCP server. Each option is an `integrations.*` key (`--args a,b` too); one it does not know, or without a value, is refused and nothing is added |
| `clawtilla connector connect <name>` / `discover <name>` | authorize or sign in / ask a remote server how |
| `clawtilla connector key <name>` | paste a token on stdin instead |
| `clawtilla connector refresh <name>` / `revoke <name>` / `rm <name>` | renew; forget here and withdraw there; delete |
| `clawtilla broker status` / `start` / `stop` / `restart` / `logs` | the AnythingMCP/Jentic broker in podman (`broker.enabled`) |
| `clawtilla broker key <agent\|team:<id>>` | store a gateway server's key (stdin) |
| `clawtilla inbox list [agent]` / `messages <agent> [label]` / `check <agent> <label>` | agents' email inboxes: address, wake, live; what arrived and what it did; poll now (see [inbox.md](inbox.md)) |
| `clawtilla inbox provision <agent> <integration> [--username NAME]` | make an AgentMail inbox or Stalwart account and its own credential (0600; the reply is the path) |
| `clawtilla mailserver status` / `start` / `stop` / `restart` / `logs` / `dns` | the fleet's Stalwart (`mailserver.mode`); `dns` prints the records to publish |

See [integrations.md](integrations.md), [connectors.md](connectors.md).

## Routines, triggers, Grok

| Command | What it does |
|---|---|
| `clawtilla routine list` | schedules, kind, next runs; a conditional routine also shows its last check and last fire |
| `clawtilla routine add <id> <agent> [key=value...]` / `set <id> [key=value...]` | keys from `routines.*`. Also `--conditional --every D --when TREE --instructions TEXT --fire on_change\|while_true --cooldown D --max-runs-per-day N --once --expires DATE --file routine.yaml` (`routine add --help`) |
| `clawtilla routine test <id>` | evaluate a conditional routine once; prints each leaf; wakes nobody |
| `clawtilla routine history <id> [--limit N]` | checks and fires, with the suppress reason |
| `clawtilla routine rm <id>` / `run <id>` | remove; run now |
| `clawtilla routine calendar [--from D] [--to D] [--agent A] [--team T] [--disabled] [--expand] [--ics [-o FILE]]` | every routine's runs in a window (default today + 6 days), past ones with ok/failed/skipped/running, folded per day unless `--expand`; `--ics` writes RFC 5545 |
| `clawtilla trigger list` | webhooks that can start a run |
| `clawtilla trigger add <id> <agent> [key=value...]` | prints the secret and address ONCE; starts disabled and unverified. Providers: generic, forgejo, gitea, github, gitlab, venture; mode run or post |
| `clawtilla trigger set <id> [key=value...]` | e.g. `enabled=true`, `match=path=value` (repeat, at most 10), `mode=post room=ops`, `max_pending=2`; `key=` with nothing after it unsets that key |
| `clawtilla trigger rm <id>` / `rotate <id>` | remove, with its address and minted secret; new secret and address, switched off until its next delivery is captured and it is enabled again |
| `clawtilla trigger test <id> [--run]` / `replay <id> [receipt] [--run]` | show the prompt or run it; replay a stored delivery |
| `clawtilla trigger capture <id>` / `check <id> [path=value...]` / `deliveries [id]` | first delivery as it arrived; try a filter; what came of each |
| `clawtilla grok bots` / `jobs [--bot B] [--agent A] [--open]` | Grok bots and their jobs |
| `clawtilla grok send <bot> <instructions...> --agent A [--context TEXT] [--timeout MINUTES]` / `test <bot> --agent A` | hand a job over; the answer lands in the room between that agent and `grok:<bot>`, the same room a message to the bot uses. Ping |
| `clawtilla grok routine-prompt <bot>` / `mcp-key <bot>` / `remove <job>` | paste-once instructions; mint MCP key (printed once); cancel or forget |

See [routines-and-triggers.md](routines-and-triggers.md), [grok-and-venture.md](grok-and-venture.md).

## Skills, teaching, attachments, plugins, the office

| Command | What it does |
|---|---|
| `clawtilla skill list` / `show <name>` | library, provenance |
| `clawtilla skill new <name> <description>` / `import <dir> [origin]` / `edit <name>` / `rm <name>` | write; import (lands disabled, markdown only); edit; delete |
| `clawtilla skill enable <name>` / `disable <name>` | let it reach its agents, or not |
| `clawtilla skill assign <name> <agent\|team:<id>\|fleet>` / `unassign <name> <target>` | who has it |
| `clawtilla skill reload` / `proposals` / `approve <proposal>` / `reject <proposal> [why]` | rescan; agent proposals |
| `clawtilla skill tests <name>` / `test <name> [test] [--agent A]` | saved tests; run them |
| `clawtilla teach list` / `start <agent> [agent\|host-demo\|guest-demo] [goal]` / `stop <id>` / `show <id>` / `rm <id>` / `draft <id>` / `commit <id>` | record a task, draft a SKILL.md, add it (disabled) |
| `clawtilla attachment list <agent\|room>` / `get <id> [-o FILE\|-]` | files a conversation carried. Without `-o`, `get` writes the sender's file name in the current directory, never over an existing file and never a hidden (dot) name |
| `clawtilla plugin list` | loaded plugins |
| `clawtilla office who` / `worlds` / `layout` / `choreography` | who is where, visitors from linked fleets too (`ALIAS:AGENT`); world packs; seats; built-in rules |
| `clawtilla office on` / `off` / `use WORLD` / `renderer auto\|2d\|3d` / `open` | switch it, pick a world, renderer, start clawtilla-office |
| `clawtilla office custodians [install [--team NAME]]` / `character AGENT [--direct]` / `api-key higgsfield\|comfyui` | custodial team; regenerate a character; store the asset key (stdin) |
| `clawtilla office peers` / `peer-pair NAME CODE` | office visitors from another daemon (superseded by federation) |
| `clawtilla federation status` / `tiers` | this fleet's id, safety words, address; the tier presets |
| `clawtilla federation invite [--tier T] [--confirm] [--endpoint URL] [--note N] [--access-id ID] [--qr]` / `invites` / `uninvite ID` | make, list, withdraw one-use invites |
| `clawtilla federation inspect INVITE` / `accept INVITE --tier T [--alias A] [--tag X]...` | read an invite; link with its fleet |
| `clawtilla federation link SOCKET\|HOST:PORT [--alias A] [--tag X]` | link another daemon you own (tier owned both sides) |
| `clawtilla federation list [--filter SEL]` / `show ALIAS` / `explain ALIAS` / `log [ALIAS]` | linked fleets; one fleet's grant and sources; the audit |
| `clawtilla federation set ALIAS [--tier T] [--label L] [--owner O] [--endpoint URL] [FIELD=VALUE]...` / `tag ALIAS +X -Y` | change tier, details, grant overrides, tags |
| `clawtilla federation hide\|unhide\|mute\|unmute\|approve\|ping\|revoke\|forget ALIAS` | per-fleet actions |
| `clawtilla federation log [ALIAS] [--limit N] [-f]` | the audit, newest first; `-f` follows it, with a task line each time delegated work changes state (`federation.task`) |
| `clawtilla federation discover [--candidate ENDPOINT]...` | clawtilla fleets on the tailnet (or at the endpoints given); links nothing |
| `clawtilla federation migrate-office [NAME]` | `office.peers` entries and whether linked; with NAME, link it as owned with its pairing token |
| `clawtilla federation transcript ALIAS (--task PROXY-ID \| --agent AGENT) [--limit N]` | read back work you gave that fleet, or its conversations with an agent, per its `transcripts` grant to you |
| `clawtilla federation rotate-key` / `expose --cloudflare --hostname H` | new fleet key (prints how many fleets are told now, and how many when they answer); print a cloudflared config |

See [skills-and-teach.md](skills-and-teach.md), [plugins.md](plugins.md), [office.md](office.md), [office-custodial.md](office-custodial.md), [federation.md](federation.md).

## Backups (offline; stop the daemon first)

| Command | What it does |
|---|---|
| `clawtilla backup create STATE_DIR ARCHIVE` | verified archive of the fleet: includes config.yaml; excludes by name at any depth secrets, credentials, token, tcp-token, sessions, daemon.lock, .git, .env, .ssh, .mcp.json, and by path agents/<id>/config.yaml (generated), mailserver/ (admin password, mail data), broker/ (keys and database; named on stderr, back it up with `podman unshare tar`), browsers/, displays/, grok/*.routine-key, grok/*.mcp-key, logins/ (confined agents' CLI logins), agents/<id>/login/. Names on stderr everything left out and how to have it again; `restore` prints the same list of what to sign in to |
| `clawtilla backup verify ARCHIVE` / `preview ARCHIVE` | check it; list what is in it |
| `clawtilla backup restore ARCHIVE NEW_DIRECTORY` | restore into a new directory (never over the old) |

Limits: 256 MiB archive, 64 MiB per file, symlinks refused (an agent
imported with `--link` is left out and named instead). See
[operating.md](operating.md).
