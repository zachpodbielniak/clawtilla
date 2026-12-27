# Recipes

Short, verified sequences. Commands are in [cli.md](cli.md) and
[cli-2.md](cli-2.md); every key is in [config-keys.md](config-keys.md). A
fleet agent does the same work through its `clawtilla_*` tools where it has
them ([mcp-tools.md](mcp-tools.md)); these are the operator's spellings.

## Change any setting safely

1. Find the key in [config-keys.md](config-keys.md). Agent keys are written
   without the `agents.` prefix when set on one agent (`agents.model.model`
   is `model.model`).
2. Check first: `clawtilla config show` (fleet), `clawtilla agent show <agent>`.
3. Apply it by where the key lives:
   - one agent: `clawtilla agent set <agent> <key> <value>` (lists
     comma-separated);
   - a team or project field: `clawtilla team set ...`, `clawtilla project set ...`;
   - anything fleet-level (`daemon.*`, `orchestration.*`, `defaults.*`, ...):
     `clawtilla config edit` (opens `$EDITOR`, reloads on save), or edit the
     file and run `clawtilla config reload`. There is no `config set`.
4. Validate a hand edit before reloading: `clawtilla config validate --file ~/.clawtilla/config.yaml --strict`.
   Text sent to the daemon (names, descriptions, instructions, goals) is
   refused with `invalid-argument` when it holds a control character or a
   Unicode line separator, and a name must be one line. A save whose text
   would not load again is refused and the old file kept (`config-write`):
   `clawtilla config reload` goes back to it.
5. Make it take effect -- `agent set` says which:
   - "Restart it" (tool lists, computer, runtime keys): `clawtilla agent restart <agent>`;
   - any `persona.*` key, `computer.confine_tools`, or an edited persona file:
     `clawtilla agent reset <agent>` (a resumed session is never re-handed a
     system prompt, and a confined CLI's flags are set at its start);
   - a listener (`daemon.webhook_enabled`, `daemon.tailscale`, `daemon.tcp_enabled`):
     restart the daemon -- safely, see "Pause the fleet" below.
6. Undo: `clawtilla history config`, `clawtilla history diff <id>`, `clawtilla history restore <id>`.

## Add an agent with a container computer

1. `clawtilla image` -- pick an image (or any reference podman can pull).
2. `clawtilla agent create --id scout --model sonnet --computer container --image <ref>`
   (starts it; `--no-start` to leave it stopped).
3. `clawtilla agent edit scout` -- write who it is; then `clawtilla agent reset scout`.
4. `clawtilla computer exec scout -- uname -a` to check the machine.
5. Stopping a container destroys it unless `computer.container.keep` is on:
   `clawtilla computer stop scout --remove` is required when it would. See [computers.md](computers.md).

Or `clawtilla agent new --ai "reads my notes and answers questions"` to have it designed.

## Let a git hook in a container check a task

1. `clawtilla agent set <agent> computer.agent_socket read`, then `clawtilla agent restart <agent>` (the container is made again).
2. In the hook: `clawtilla task show "$TASK" --json`. Exit 1 means refused or unreachable, not "no such task": decide what the hook does then.
3. Check from the host: `clawtilla computer exec <agent> -- clawtilla task list --json`. See [computers.md](computers.md), "container".

## Confine an agent's own tools to its computer

For a coder or reviewer that must not touch the host (VENTURE #431).

1. Give it a container or VM computer with the workspace mount on (the default) and a provider that can be confined: claude-code, claude-tmux, grok-build or opencode -- every `model.fallbacks` entry too.
2. `clawtilla agent set <agent> computer.confine_tools true` -- refused, with the reason, if its provider, a fallback or its computer cannot carry it (codex-cli, cursor, antigravity, acp; none, distrobox, ssh; `computer.workspace: false`).
3. `clawtilla agent reset <agent>`: the CLI's flags and its prompt change at a fresh session.
4. Check: `clawtilla config render <agent>` shows `ai.confine_tools: true` and a prompt naming `clawtilla_computer_read`; the agent's tool list has `clawtilla_computer_read/_write/_edit/_glob/_grep` and no Bash.

The whole fleet: `defaults.confine_tools: true` in `clawtilla config edit`; an agent opts out with `computer.confine_tools: false`.

## Make a chief of staff and a team with a lead

1. `clawtilla agent set chief chief_of_staff true` (at most one agent; it receives work addressed to the fleet and outranks leads).
2. `clawtilla team create research "Literature and sources"`.
3. `clawtilla team assign wren research lead` and `clawtilla team assign kudu research`
   (sets `team` and `team_role`; one lead per team; leads delegate only inside their team).
4. `clawtilla team list` -- check the lead and members.
5. `clawtilla send chief "summarize this week's commits"`, then `clawtilla task list`.

See [teams-and-ephemeral.md](teams-and-ephemeral.md), [orchestration.md](orchestration.md).

## Grant a tool permission

1. Capability tools are booleans: `clawtilla agent set <agent> tools.ephemeral true`,
   `tools.manage_fleet true` (both flagged dangerous), `tools.office true`, `tools.schedule true`.
2. Narrow or widen by name: `clawtilla agent set <agent> tools.allow clawtilla_delegate,clawtilla_task_list`
   (unset = all tools it has the capability for) or `tools.deny <names>` (deny always wins).
3. Decide what needs asking: `clawtilla agent set <agent> policy.rules "exec=ask,delete=deny"`
   (MATCH=MODE, first match wins; modes allow, review, ask, hand_back, deny).
4. `clawtilla agent restart <agent>` -- tools are listed at session start.
5. Answer its asks: `clawtilla decision list`, `clawtilla decision answer <id> "yes"`. See [security.md](security.md).

## Share a folder

- Whole fleet: `clawtilla folders add ~/source` (add `--ro`, `--team T` or `--agent A`; repeatable).
- One agent: `clawtilla agent mount add scout ~/src /work rw`, then `clawtilla agent restart scout`. Refused for an agent with `computer.use`: its folders are that machine's, under `computers:`.
- A source this user does not own: add `--relabel none`. Check with `clawtilla folders list` / `clawtilla agent mount list scout`.
- A VM guest only sees a share added before its first boot: `clawtilla computer rebuild <agent>` (agent stopped). See [computers.md](computers.md).

## Add an MCP connector and sign in

1. `clawtilla connector catalog`.
2. Remote server: `clawtilla connector add notion --url https://mcp.notion.com/mcp --scope selected --agents scout`,
   then `clawtilla connector connect notion`.
   Token instead of OAuth: `clawtilla connector add gh --provider github --account work --command github-mcp-server --scope all`,
   then `clawtilla connector key gh` (token on stdin).
3. `clawtilla connector list` -- live or not; `clawtilla agent restart scout`.
4. A plain MCP server with no credential: `clawtilla integration add github mcp scope=all command=npx args=-y,@modelcontextprotocol/server-github`.
See [connectors.md](connectors.md), [integrations.md](integrations.md).

## Sign in to SaaS apps from any device (broker dashboard over HTTPS)

1. Once, by the human: enable HTTPS certificates in the Tailscale admin console (DNS page), and run `sudo tailscale set --operator=$USER` on the daemon's machine.
2. `clawtilla broker serve on` -- or the switch in any client's Broker row, from any machine on the tailnet. It answers once Serve is set up, with the URL or the reason it is not.
3. `clawtilla broker open` (or Open dashboard in a client) opens `https://<machine>.<tailnet>.ts.net:47443`; register that URL's callbacks with each SaaS app.
Tailnet only, never Funnel; a Funnel turned on later takes the handler down (`serve: refused`). See [integrations.md](integrations.md).

## Schedule a routine

1. `clawtilla routine add standup chief description="Yesterday's commits" instructions="Summarise the last 24 hours of commits." schedule=weekdays at=09:00`
   (custom: `schedule=custom cron="0 */6 * * *"`).
2. `clawtilla routine run standup` to try it; `clawtilla routine list` for the next run.
3. Change with `clawtilla routine set standup enabled=false`. See [routines-and-triggers.md](routines-and-triggers.md).

## Add a webhook trigger

1. Turn on the receiver: `daemon.webhook_enabled: true` via `clawtilla config edit`, then restart the daemon (port `daemon.webhook_port`, default 8788).
2. `clawtilla trigger add ci builder provider=forgejo repo=zach/clawtilla events=push instructions="A push landed on {{repo}} {{ref}}. Run the tests."`
   -- copy the secret and address now; they are printed once.
3. Point the forge's webhook at it; `clawtilla trigger capture ci` shows the first delivery.
4. `clawtilla trigger set ci enabled=true`; `clawtilla trigger deliveries ci` afterwards. Lost secret: `clawtilla trigger rotate ci`, then steps 3 and 4 again: it is off until its next delivery is captured and you enable it.

## Give a skill to a team

1. `clawtilla skill import ~/src/repo/skills/release` (or `clawtilla skill new release "..."`).
2. Read it: `clawtilla skill show release` -- it lands disabled.
3. `clawtilla skill enable release`, then `clawtilla skill assign release team:research` (or an agent id, or `fleet`).
4. `clawtilla skill test release --agent wren` if it has tests. See [skills-and-teach.md](skills-and-teach.md).

## Pause the fleet and resume (and restart the daemon safely)

1. `clawtilla pause` -- the FLEET, not one agent: a named pause (`clawtilla pause <agent>`) leaves every other agent working, so a restart would cut their turns. Delivery stops, running turns finish.
2. `clawtilla status` until it says `safe to restart` (the daemon's `safe_to_restart`: fleet held, no turn in flight anywhere); queued work stays queued.
3. Restart if needed: `systemctl --user restart clawtilla` (the unit from `clawtilla --generate-systemd-service`).
4. `clawtilla resume`.

## Back up and restore

1. `clawtilla pause`, wait for zero, then stop the daemon (`systemctl --user stop clawtilla`).
2. `clawtilla backup create ~/.clawtilla ~/fleet.clawt`, then `clawtilla backup verify ~/fleet.clawt`.
3. Restore into a new directory: `clawtilla backup preview ~/fleet.clawt`, `clawtilla backup restore ~/fleet.clawt ~/restored-fleet`.
4. Credentials, tokens and sessions are not in it: sign connectors in again. Nor is the integration broker (`broker/`): `podman unshare tar -C ~/.clawtilla -czf broker.tgz broker`. See [operating.md](operating.md).

## Reach a remote daemon

1. On the daemon's machine: `clawtilla daemon token` (tailnet listener on by default, `daemon.tailscale`).
2. Here: `ssh box clawtilla daemon token | clawtilla remote add workstation 100.72.0.41 --token-file -` (or `--ask-token`; `--token` is refused, VENTURE #798),
   or pair instead: `clawtilla device pair --name laptop` there, `clawtilla remote pair workstation 100.72.0.41 <code>` here.
3. `clawtilla --profile workstation agent list` (global flags go before the command).
   One-off: `clawtilla -H 100.72.0.41 --token-file F status` (`--token T` works but shows in `ps`). See [clients.md](clients.md).

## Link this fleet with another

1. Both fleets: `federation: {enabled: true, name: ..., owner: ...}`, restart the daemon; `clawtilla federation status`.
2. Two fleets you own (your other daemon): `clawtilla federation link 100.64.0.7:8792 --alias homelab` (tailnet; asks for its owner token) or a socket path.
3. A colleague, or anyone else: `clawtilla federation invite --tier limited` here, send the `clawt-fed1-...` string;
   there: `clawtilla federation inspect ...` then `clawtilla federation accept ... --tier trusted --alias you`; read the safety words to each other.
4. Lock one fleet down to one agent: `clawtilla federation set ALIAS reach=listed agents=atlas cap.exec=deny`; check with `clawtilla federation explain ALIAS`.
5. Tag fleets and write one rule for all of them: `clawtilla federation tag ALIAS +client-acme`, then in clawtilla.yaml (`clawtilla config edit`) `federation.rules: ["tag:client-acme: reach=listed; cap.exec=deny"]` (or the Rules editor in any client) and `clawtilla config reload`; rules apply after the tier, before the fleet's own overrides.
6. On a LAN with no tailnet: both sides `federation.allow_lan_plaintext: true` (sealing stays `auto`, so bodies are encrypted), listen on the LAN address (`federation.listen: ["unix:...", "192.168.1.20:7711"]`), restart, invite with `--endpoint http://192.168.1.20:7711`.
7. Through a tunnel: `clawtilla federation expose --cloudflare --hostname H`, then `federation.public_url`; for a quick test tunnel see federation.md (it cannot reach a unix socket). See [federation.md](federation.md).
8. Found by discovery: `clawtilla federation discover` lists clawtilla daemons on the tailnet; link one you own with `clawtilla federation link HOST:PORT --alias NAME` (it asks for that daemon's owner token).

## Write to an agent in another fleet

1. Find it: the sidebar's Linked fleets, or `clawtilla agent list` (its `fleets`), as `AGENT@ALIAS`.
2. `clawtilla send atlas@lab "can you check last night's build?"`; read the answer with `clawtilla room history fed:lab:user:atlas`.
3. Let one of your agents do it too: `clawtilla agent set support tools.federation true`; it then uses `clawtilla_message_agent agent_id=atlas@lab`.
4. Make a fleet's messages wait for you: `clawtilla federation set ALIAS message=ask` -- each lands as a Deliver/Decline decision.
5. Keep an agent out of reach of most fleets: `clawtilla agent set billing federation_reach tier:owned`. See [federation.md](federation.md), "Messages".

## Hand work to an agent in another fleet

1. `clawtilla task create --agent atlas@lab "summarise last week's incidents"` (or an agent with `tools.federation`: `clawtilla_delegate agent_id=atlas@lab`).
2. Watch it: `clawtilla task list` (the proxy, assignee `atlas@lab`); their fleet may hold it for its operator.
3. Call it off: `clawtilla task cancel <id>` -- it is cancelled there too.
4. Read back how it went: `clawtilla federation transcript lab --task <id>` (their `transcripts` grant decides).
5. On the doing side, limit what work for that fleet may do: `clawtilla federation set ALIAS cap.exec=deny max_concurrent_tasks=2 budget_cents_per_day=500`. See [federation.md](federation.md), "Delegation and caps".

## Check spend and plan limits

1. `clawtilla cost --today`, `clawtilla cost --days 7 --by origin`, `clawtilla cost --by model --csv > spend.csv`.
2. `clawtilla limits` (live, up to 60 s) or `clawtilla limits --cached`.
3. Caps: `orchestration.daily_fleet_budget_micros` (fleet per day), `orchestration.task_budget_usd` (per task and everything under it),
   a project's `monthly_budget_usd` (`clawtilla project set <id> monthly_budget_usd 40`). See [spending-and-usage.md](spending-and-usage.md).

## Let the operator call an agent

1. `clawtilla call models`, then `clawtilla call models download sherpa-onnx-streaming-zipformer-en-2023-06-26` and `... vits-piper-en_US-amy-low` (almost 400 MB: ask first; run it on the daemon's machine; this voice needs `espeak-ng`).
2. In clawtilla.yaml (`clawtilla config edit`, which reloads on save): `calls: {hear: {service: local, model: sherpa-onnx-streaming-zipformer-en-2023-06-26}, speak: {service: local, model: vits-piper-en_US-amy-low}}`.
3. `clawtilla call check` until both halves say `ok`.
4. Quicker answers: `clawtilla agent set <agent> calls.model <a fast model of its provider>`.
5. The operator runs `clawtilla call <agent>`. See [calls.md](calls.md).
6. To let it ring them: `clawtilla agent set <agent> calls.may_call_me true`, `clawtilla agent restart <agent>`, and `calls.quiet_hours: "22:00-08:00"` in clawtilla.yaml. Only when they asked for it.

## Recover a stuck task

1. `clawtilla activity` -- is a turn actually running, and its last step.
2. `clawtilla task show <task> --journal`; `clawtilla wait list <agent>`; `clawtilla decision list` (it may be waiting on you).
3. A stopped agent holds its queue: `clawtilla mailbox list <agent>`, `clawtilla mailbox dead <agent>`, `clawtilla mailbox requeue <agent> <item>`.
4. Wedged turn: `clawtilla agent interrupt <agent>`; still bad: `clawtilla agent restart <agent>`.
5. Give up or rerun: `clawtilla task cancel <task>` or `clawtilla task retry <task> "reason"`; incidents: `clawtilla task incidents`.
6. History: `clawtilla event list <task>`, `clawtilla sentinel --days 1 --output -`. See [tasks-and-projects.md](tasks-and-projects.md).

## Export and import a fleet pack

1. `clawtilla fleet export ~/fleet-pack` -- secrets and machine paths are left out and listed to fill. Persona and skill files go as written: read them first.
2. Elsewhere: `clawtilla fleet import ~/fleet-pack --preview`.
3. `clawtilla fleet import ~/fleet-pack --rename agent:scout=scout2` (also `--skip`, `--replace KIND:ID`, `--add project:ID` for a project your agents would read; `--allow-dangerous` only after reading every setting `--preview` lists as needing it). Since 0.95.0 an import that would leave an agent unable to render (e.g. a new embedded agent under a matrix-glib Matrix integration) is refused whole, naming each agent, nothing written; fix the pack or the resolution and import again. `history restore` of a config version is refused the same way.
4. Agents arrive held (`runtime.autostart: false`), routines and triggers off (`enabled: false`) and skills disabled: fill credentials, `clawtilla skill enable ...`, `clawtilla agent start <agent>`, then `clawtilla routine set <id> enabled=true`.
5. `KIND:ID` is as the preview lists it (`routine:nightly`, not `nightly`); one the pack does not have refuses the import.

## Share a room with another fleet

1. Both sides: `clawtilla federation set ALIAS join_rooms=true`.
2. Host: `clawtilla room share design lab`. Their sidebar shows "design @ <your fleet>".
3. Stop: `clawtilla room unshare design lab` (revoking the link also ends it). See [federation.md](federation.md).

## See who changed an agent, and when

Open the operator's chat with the agent (`clawtilla room history AGENT`): since 0.74.0 every change another agent (or the agent itself) made to its settings, routines, triggers, mounts, integrations or skills is a compact note there, with who made it. `clawtilla history config` has the full text of each version, authored by the same actor. To see the operator's own changes in the chats too: `clawtilla config edit` and set `orchestration.config_notes: all`, then `clawtilla config reload`. When you change another agent and it needs to act on the change, message it -- the note is a record and starts no turn.

## Give an agent Meshy or PixelLab

1. Key in a 0600 file under `secrets.dir` (or an env var the daemon has).
2. `clawtilla config edit`: add `integrations: [{name: pixellab, type: pixellab, scope: selected, agents: [artist], token: {file: ~/.clawtilla/secrets/pixellab.key}}]`, then `clawtilla config reload`.
3. `clawtilla agent restart artist` (tools are read at session start).
4. Every paid generation is asked of the operator with its price (a free `print-analyze` is not asked; `object-dismiss` is asked as a plain confirmation). To trust the agent, add `clawtilla_pixellab_*=allow` to its `policy.rules` with `clawtilla config edit` -- an agent's list **replaces** `defaults.policy.rules`, so copy the fleet's rules in too (see [security.md](security.md)).
5. For Meshy spend in dollars and caps: set `orchestration.meshy_credit_micros`.

## Give an agent an email address

1. AgentMail: an organisation key in an env var or a 0600 file. Stalwart: `mailserver.mode: managed` and `mailserver.domain` (or `external` with `url`, `admin`), then `clawtilla config reload` and wait for `clawtilla mailserver status` to say running (the first start restarts itself once).
2. `clawtilla integration add signups agentmail admin_token=env:AGENTMAIL_API_KEY` (or `clawtilla integration add work stalwart`).
3. Decide how mail wakes it: `clawtilla integration set signups wake=delayed wake_delay_minutes=10 priority_senders=@example.com` (default `off`: nothing wakes it).
4. `clawtilla inbox provision scout signups` -- the address and the credential's path come back.
5. `clawtilla agent restart scout` (tools are read at session start); `clawtilla inbox list scout` should say live.
6. For "sign up, then wait for the activation mail", tell the agent to use `clawtilla_wait_until` with an `inbox` condition rather than polling. See [inbox.md](inbox.md).

## Restyle the office

1. Keys: `clawtilla office api-key pixellab` (and `meshy` for 3D furniture), or bind those integrations to any agent.
2. `clawtilla office world restyle modern-office neon --style "cyberpunk, neon signs" --3d` -- prints a decision id; nothing is spent yet.
3. `clawtilla decision answer <id> approve`. The outcome is logged (and said in the asking agent's chat when an agent asked).
4. `clawtilla office use neon` when you like it. A failed step is listed; ask again with the same name to buy only what is missing.
