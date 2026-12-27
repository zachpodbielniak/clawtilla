/*
 * clawt-enums.h - Enumerations and flags for clawtilla
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Every enum here is registered as a GType so it can be a GObject property,
 * appear in introspection, and round-trip through YAML by nickname rather
 * than by integer.  The nicknames are the spelling used in config files and
 * on the wire, so renaming one is a breaking change.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * ClawtAgentState:
 * @CLAWT_AGENT_STATE_STOPPED: configured but not running
 * @CLAWT_AGENT_STATE_STARTING: runtime is coming up, link not yet established
 * @CLAWT_AGENT_STATE_RUNNING: running and linked
 * @CLAWT_AGENT_STATE_DEGRADED: running but its link or computer is unhealthy
 * @CLAWT_AGENT_STATE_STOPPING: shutting down
 * @CLAWT_AGENT_STATE_ERROR: failed to start, or died and will not be restarted
 * @CLAWT_AGENT_STATE_SHADOW: its configuration could not be understood
 *
 * Lifecycle state of a #ClawtAgent.
 *
 * %CLAWT_AGENT_STATE_SHADOW is the forward-compatibility state: an agent
 * whose block names an unknown computer type, integration or mount type --
 * or which fails validation for any other reason -- becomes a shadow rather
 * than aborting daemon startup.  It is listed, it explains itself, and it
 * refuses to run.  This is what lets a config written by a newer build
 * round-trip through an older one without data loss.
 */
typedef enum {
    CLAWT_AGENT_STATE_STOPPED = 0,
    CLAWT_AGENT_STATE_STARTING,
    CLAWT_AGENT_STATE_RUNNING,
    CLAWT_AGENT_STATE_DEGRADED,
    CLAWT_AGENT_STATE_STOPPING,
    CLAWT_AGENT_STATE_ERROR,
    CLAWT_AGENT_STATE_SHADOW
} ClawtAgentState;

/**
 * ClawtAgentCaps:
 * @CLAWT_AGENT_CAPS_NONE: no capabilities
 * @CLAWT_AGENT_CAPS_TOOLS_MCP: can be served the clawtilla_* orchestration tools
 * @CLAWT_AGENT_CAPS_COMPUTER: has a computer it can run commands on
 * @CLAWT_AGENT_CAPS_HOST_CONTROL: its computer is the real host
 * @CLAWT_AGENT_CAPS_DESKTOP: can drive a desktop session
 * @CLAWT_AGENT_CAPS_DESKTOP_INPUT: may inject keys and pointer events, not just observe
 * @CLAWT_AGENT_CAPS_MOUNTS: has host paths mounted into its computer
 * @CLAWT_AGENT_CAPS_STREAMING: emits token deltas rather than whole replies
 * @CLAWT_AGENT_CAPS_EFFORT_LEVELS: its model exposes an effort control
 * @CLAWT_AGENT_CAPS_PEER_COMMS: may message other agents
 * @CLAWT_AGENT_CAPS_INTERRUPT: a running turn can be interrupted
 *
 * What an agent can actually do, derived from its runtime, computer and
 * model rather than from what its config asked for.
 *
 * These exist so no interface offers a control the agent cannot honour, and
 * so the agent is never told it has a tool that is not really there -- an
 * agent that believes it has a computer it cannot reach burns whole turns
 * hunting for it.
 *
 * Which makes a flag nothing derives the worst kind of entry here: it is
 * always false, so every control bound to it is permanently insensitive
 * for the whole fleet.  `images` and `attachments` were exactly that --
 * registered, documented nowhere but here, never once set -- and neither
 * could be derived from anything this build knows.  Nothing records
 * which models accept image input, and every agent can already send its
 * operator a file, so "attachments" only ever restated
 * %CLAWT_AGENT_CAPS_TOOLS_MCP.  Bits 6 and 7 are left unused rather than
 * reassigned, so the flags below them keep the values a caps string has
 * always meant.
 */
typedef enum {
    CLAWT_AGENT_CAPS_NONE           = 0,
    CLAWT_AGENT_CAPS_TOOLS_MCP      = 1 << 0,
    CLAWT_AGENT_CAPS_COMPUTER       = 1 << 1,
    CLAWT_AGENT_CAPS_HOST_CONTROL   = 1 << 2,
    CLAWT_AGENT_CAPS_DESKTOP        = 1 << 3,
    CLAWT_AGENT_CAPS_DESKTOP_INPUT  = 1 << 4,
    CLAWT_AGENT_CAPS_MOUNTS         = 1 << 5,
    /* 1 << 6 and 1 << 7 were `images` and `attachments`; see above. */
    CLAWT_AGENT_CAPS_STREAMING      = 1 << 8,
    CLAWT_AGENT_CAPS_EFFORT_LEVELS  = 1 << 9,
    CLAWT_AGENT_CAPS_PEER_COMMS     = 1 << 10,
    CLAWT_AGENT_CAPS_INTERRUPT      = 1 << 11
} ClawtAgentCaps;

/**
 * ClawtRuntimeType:
 * @CLAWT_RUNTIME_PROCESS: supervise a libreclaw child process
 * @CLAWT_RUNTIME_EMBEDDED: run an LcApp inside the daemon process
 *
 * How an agent's libreclaw instance is hosted.
 *
 * Process is the default: it isolates crashes, keeps per-agent environments
 * and credentials genuinely separate, and lets the agent live inside its own
 * container.  Embedded is cheaper and is what an in-process host such as
 * cmacs wants, at the cost of sharing a fate with every other embedded agent.
 */
typedef enum {
    CLAWT_RUNTIME_PROCESS = 0,
    CLAWT_RUNTIME_EMBEDDED
} ClawtRuntimeType;

/**
 * ClawtRuntimeConfine:
 * @CLAWT_RUNTIME_CONFINE_NONE: the agent's libreclaw and its AI CLI run as
 *   the daemon's user, with the whole filesystem in reach
 * @CLAWT_RUNTIME_CONFINE_BWRAP: they run inside a bubblewrap sandbox that
 *   binds only what the agent needs
 *
 * Whether the agent's own process -- libreclaw, the AI CLI it spawns and
 * every tool that CLI runs -- is confined.
 *
 * Separate from #ClawtConfineMode, which is about clawtilla_computer_exec
 * on a host computer.  The two answer different questions: that one is
 * what a command the agent asks clawtilla to run may touch, this one is
 * what the agent's own Bash, Read and Write may touch.  Only process
 * runtimes can be confined; an embedded agent is the daemon.
 */
typedef enum {
    CLAWT_RUNTIME_CONFINE_NONE = 0,
    CLAWT_RUNTIME_CONFINE_BWRAP
} ClawtRuntimeConfine;

/**
 * ClawtRuntimeNetwork:
 * @CLAWT_RUNTIME_NETWORK_OPEN: the agent's sandbox shares the machine's
 *   network, so it reaches everything the daemon's user can -- the LAN,
 *   the tailnet and this machine's own loopback services included
 * @CLAWT_RUNTIME_NETWORK_GATED: the sandbox has no network of its own;
 *   its only way out is clawtilla's egress gate, an HTTP proxy that
 *   reaches public addresses only (plus the fleet's `egress.allow`)
 * @CLAWT_RUNTIME_NETWORK_NONE: the sandbox has no network at all; only
 *   the provider keys clawtilla brokers still reach their provider
 *
 * Where a confined agent's own process may connect.  Anything but open
 * needs `runtime.confine: bwrap`, because without a network namespace of
 * its own a process can ignore every proxy variable it is given.
 */
typedef enum {
    CLAWT_RUNTIME_NETWORK_OPEN = 0,
    CLAWT_RUNTIME_NETWORK_GATED,
    CLAWT_RUNTIME_NETWORK_NONE
} ClawtRuntimeNetwork;

/**
 * ClawtSteerPolicy:
 * @CLAWT_STEER_NEVER: nothing is steered; a message for a busy turn
 *   waits and becomes the next turn, as before steering existed
 * @CLAWT_STEER_DELEGATOR: a message steers when its sender handed out
 *   the work the running turn is on -- the agent the turn is answering,
 *   or the delegator of the task it is working
 * @CLAWT_STEER_PEERS: as delegator, and any other agent's message in the
 *   same room as the running turn
 * @CLAWT_STEER_ALL: as peers, and a person's message in the agent's own
 *   conversation with them
 *
 * Which deliveries may be handed to the turn already running in their
 * room instead of waiting to become a turn of their own
 * (`agents.steer`, since 0.28.0).  Every level keeps the rules no policy
 * lifts: never into another room's turn, never into a consultation
 * unless it is the consulting agent asking again, never a result the
 * daemon holds for the end of the turn, never a delivery naming
 * another task or a model of its own.
 */
typedef enum {
    CLAWT_STEER_NEVER = 0,
    CLAWT_STEER_DELEGATOR,
    CLAWT_STEER_PEERS,
    CLAWT_STEER_ALL
} ClawtSteerPolicy;

/**
 * ClawtCallService:
 * @CLAWT_CALL_SERVICE_NONE: nothing: there are no calls
 * @CLAWT_CALL_SERVICE_LOCAL: a model on the daemon's machine, run by the
 *   call itself; no sound leaves it
 * @CLAWT_CALL_SERVICE_OPENAI: a server that speaks OpenAI's audio API, such
 *   as whisper.cpp's or Kokoro-FastAPI's, or OpenAI's own
 * @CLAWT_CALL_SERVICE_STREAM: a server that speaks ai-glib's own streaming
 *   protocol
 * @CLAWT_CALL_SERVICE_XAI: xAI's speech service
 *
 * What hears a caller, and what gives an agent its voice
 * (`calls.hear.service`, `calls.speak.service`).
 *
 * Since: 0.107.0
 */
typedef enum {
    CLAWT_CALL_SERVICE_NONE = 0,
    CLAWT_CALL_SERVICE_LOCAL,
    CLAWT_CALL_SERVICE_OPENAI,
    CLAWT_CALL_SERVICE_STREAM,
    CLAWT_CALL_SERVICE_XAI
} ClawtCallService;

/**
 * ClawtCallMode:
 * @CLAWT_CALL_MODE_AGENT: the agent, with calls.hear and calls.speak
 *   between it and the caller
 * @CLAWT_CALL_MODE_REALTIME: a voice model, which asks the agent
 *
 * Who answers when an agent is called (`calls.mode`).
 *
 * Since: 0.110.0
 */
typedef enum {
    CLAWT_CALL_MODE_AGENT = 0,
    CLAWT_CALL_MODE_REALTIME
} ClawtCallMode;

/**
 * ClawtCallRealtimeService:
 * @CLAWT_CALL_REALTIME_SERVICE_NONE: none
 * @CLAWT_CALL_REALTIME_SERVICE_OPENAI: OpenAI's Realtime API, or a server
 *   that speaks it
 * @CLAWT_CALL_REALTIME_SERVICE_XAI: xAI's Grok Voice
 *
 * The voice model of a call in %CLAWT_CALL_MODE_REALTIME
 * (`calls.realtime.service`).
 *
 * Since: 0.110.0
 */
typedef enum {
    CLAWT_CALL_REALTIME_SERVICE_NONE = 0,
    CLAWT_CALL_REALTIME_SERVICE_OPENAI,
    CLAWT_CALL_REALTIME_SERVICE_XAI
} ClawtCallRealtimeService;

/**
 * ClawtCallState:
 * @CLAWT_CALL_STATE_STARTING: the caller's sound or the agent's voice is
 *   not there yet
 * @CLAWT_CALL_STATE_LIVE: they are talking
 * @CLAWT_CALL_STATE_ENDED: over
 *
 * Where a call stands.
 *
 * Since: 0.107.0
 */
typedef enum {
    CLAWT_CALL_STATE_STARTING = 0,
    CLAWT_CALL_STATE_LIVE,
    CLAWT_CALL_STATE_ENDED
} ClawtCallState;

/**
 * ClawtRefusedDrafts:
 * @CLAWT_REFUSED_DRAFTS_KEEP: the refused draft stays in the reply, with
 *   what the agent wrote after it -- the default
 * @CLAWT_REFUSED_DRAFTS_DROP: the reply is only what the agent wrote
 *   after the last refusal
 *
 * What an agent does with a draft a blocking `Stop` hook refused
 * (`model.refused_drafts`).
 *
 * Since: 0.99.0
 */
typedef enum {
    CLAWT_REFUSED_DRAFTS_KEEP = 0,
    CLAWT_REFUSED_DRAFTS_DROP
} ClawtRefusedDrafts;

/**
 * ClawtCrosstalkSummary:
 * @CLAWT_CROSSTALK_SUMMARY_CHIEF: only the chief of staff's conversation
 *   with you is told -- the fleet default
 * @CLAWT_CROSSTALK_SUMMARY_ON: this agent's conversation with you is told
 * @CLAWT_CROSSTALK_SUMMARY_OFF: nothing is posted for this agent
 *
 * Whether an agent-to-agent exchange that ends is summarised into your
 * direct conversation with the agent that took part
 * (`orchestration.crosstalk_summary`, per agent `crosstalk_summary`,
 * since 0.30.0).  Three values rather than a boolean because the
 * default depends on who the agent is: a fleet key set to on cannot say
 * "the chief only", and a per-agent boolean cannot say "whatever the
 * fleet says".
 */
typedef enum {
    CLAWT_CROSSTALK_SUMMARY_CHIEF = 0,
    CLAWT_CROSSTALK_SUMMARY_ON,
    CLAWT_CROSSTALK_SUMMARY_OFF
} ClawtCrosstalkSummary;

/**
 * ClawtCrosstalkSummaryTo:
 * @CLAWT_CROSSTALK_SUMMARY_TO_SOURCE: where the request came from -- a
 *   Matrix room the agent was asked in, or a clawtilla room you are in
 *   -- and your chat with the agent otherwise; the default
 * @CLAWT_CROSSTALK_SUMMARY_TO_CHAT: always your chat with the agent
 *
 * Where a cross-talk summary is posted
 * (`orchestration.crosstalk_summary_to`, per agent
 * `crosstalk_summary_to`, since 0.33.0).  An exchange an agent started
 * while answering someone in a Matrix room is that room's business: the
 * person who asked is there, and may never open clawtilla.
 */
typedef enum {
    CLAWT_CROSSTALK_SUMMARY_TO_SOURCE = 0,
    CLAWT_CROSSTALK_SUMMARY_TO_CHAT
} ClawtCrosstalkSummaryTo;

/**
 * ClawtToolsListing:
 * @CLAWT_TOOLS_LISTING_FULL: the permitted-tool table, one row per tool
 *   with its description; the default
 * @CLAWT_TOOLS_LISTING_NAMES: the same tools as one comma-separated list
 *   of names, without descriptions
 *
 * How the generated tool list in TOOLS.org is written
 * (`defaults.tools_listing`, per agent `prompt.tools_listing`, since
 * 0.86.0).  tools/list still carries the descriptions either way.  The
 * Grok bots table and the connector directory paragraphs are not part
 * of this list.
 */
typedef enum {
    CLAWT_TOOLS_LISTING_FULL = 0,
    CLAWT_TOOLS_LISTING_NAMES
} ClawtToolsListing;

/**
 * ClawtCrosstalkOutcome:
 * @CLAWT_CROSSTALK_ANSWERED: somebody other than whoever reached out
 *   answered
 * @CLAWT_CROSSTALK_NO_REPLY: nobody answered -- a one-way message, or an
 *   agent that never took the turn
 * @CLAWT_CROSSTALK_SETTLED: a task the exchange carried completed
 * @CLAWT_CROSSTALK_FAILED: a task the exchange carried failed
 * @CLAWT_CROSSTALK_STALLED: a task the exchange carried was stopped by
 *   clawtilla for not making progress
 * @CLAWT_CROSSTALK_CANCELLED: a task the exchange carried was cancelled
 * @CLAWT_CROSSTALK_REFUSED: a message in it was refused by a loop guard
 * @CLAWT_CROSSTALK_WORKING: it went quiet with a task still running
 *
 * How a cross-talk exchange ended, as its summary says it.  Derived from
 * the record (clawt_crosstalk_exchange_get_outcome()), never from what
 * an agent claimed.
 */
typedef enum {
    CLAWT_CROSSTALK_ANSWERED = 0,
    CLAWT_CROSSTALK_NO_REPLY,
    CLAWT_CROSSTALK_SETTLED,
    CLAWT_CROSSTALK_FAILED,
    CLAWT_CROSSTALK_STALLED,
    CLAWT_CROSSTALK_CANCELLED,
    CLAWT_CROSSTALK_REFUSED,
    CLAWT_CROSSTALK_WORKING
} ClawtCrosstalkOutcome;

/**
 * ClawtNetAddressClass:
 * @CLAWT_NET_ADDRESS_PUBLIC: routable on the public internet
 * @CLAWT_NET_ADDRESS_LOOPBACK: this machine (127.0.0.0/8, ::1)
 * @CLAWT_NET_ADDRESS_PRIVATE: a local network (RFC 1918, and IPv6's
 *   deprecated site-local fec0::/10)
 * @CLAWT_NET_ADDRESS_LINK_LOCAL: link-local (169.254.0.0/16, fe80::/10)
 * @CLAWT_NET_ADDRESS_CGNAT: shared address space, 100.64.0.0/10 -- which
 *   is also where a tailnet lives
 * @CLAWT_NET_ADDRESS_METADATA: a cloud metadata service (169.254.169.254,
 *   fd00:ec2::254)
 * @CLAWT_NET_ADDRESS_UNIQUE_LOCAL: IPv6 unique-local, fc00::/7
 * @CLAWT_NET_ADDRESS_MULTICAST: multicast or broadcast
 * @CLAWT_NET_ADDRESS_UNSPECIFIED: 0.0.0.0 or ::, which connect() takes to
 *   mean this machine
 * @CLAWT_NET_ADDRESS_THIS_MACHINE: a public address one of this machine's
 *   interfaces holds; only clawt_net_address_classify_here() says it
 * @CLAWT_NET_ADDRESS_ON_LINK: a public address inside the network one of
 *   this machine's interfaces is on; only clawt_net_address_classify_here()
 *   says it
 * @CLAWT_NET_ADDRESS_RESERVED: reserved, documentation or benchmarking
 *   space that nothing public should resolve to
 *
 * What kind of place an address is, for deciding whether an agent may
 * connect to it.  An IPv6 address that embeds an IPv4 one -- v4-mapped,
 * v4-compatible, NAT64, 6to4 -- is classified by the address it embeds.
 */
typedef enum {
    CLAWT_NET_ADDRESS_PUBLIC = 0,
    CLAWT_NET_ADDRESS_LOOPBACK,
    CLAWT_NET_ADDRESS_PRIVATE,
    CLAWT_NET_ADDRESS_LINK_LOCAL,
    CLAWT_NET_ADDRESS_CGNAT,
    CLAWT_NET_ADDRESS_METADATA,
    CLAWT_NET_ADDRESS_UNIQUE_LOCAL,
    CLAWT_NET_ADDRESS_MULTICAST,
    CLAWT_NET_ADDRESS_UNSPECIFIED,
    CLAWT_NET_ADDRESS_RESERVED,
    CLAWT_NET_ADDRESS_THIS_MACHINE,
    CLAWT_NET_ADDRESS_ON_LINK
} ClawtNetAddressClass;

/**
 * ClawtTeamRole:
 * @CLAWT_TEAM_MEMBER: talks to anyone, assigns to nobody
 * @CLAWT_TEAM_LEAD: may hand work to the members of its own team
 *
 * An agent's standing within its team.
 *
 * The distinction is about *assigning*, not about talking. A member
 * messages, asks and shares rooms with anybody in the fleet -- handing
 * something over in conversation is not the same as putting it on
 * somebody's list -- and cannot delegate. A lead can, within its own
 * team and nowhere else.
 */
typedef enum {
    CLAWT_TEAM_MEMBER = 0,
    CLAWT_TEAM_LEAD
} ClawtTeamRole;

/**
 * ClawtRestartPolicy:
 * @CLAWT_RESTART_NEVER: leave it stopped
 * @CLAWT_RESTART_ON_FAILURE: restart only on a non-zero exit or a signal
 * @CLAWT_RESTART_ALWAYS: restart even after a clean exit
 *
 * What to do when an agent's runtime exits.
 */
typedef enum {
    CLAWT_RESTART_NEVER = 0,
    CLAWT_RESTART_ON_FAILURE,
    CLAWT_RESTART_ALWAYS
} ClawtRestartPolicy;

/**
 * ClawtBrokerType:
 * @CLAWT_BROKER_ANYTHINGMCP: AnythingMCP, an MCP gateway whose adapters
 *   turn REST, SOAP, GraphQL and SQL services into MCP tools
 * @CLAWT_BROKER_JENTIC: Jentic One, a credential broker that checks a
 *   per-agent rule before it injects a stored key (public beta)
 *
 * Which integration broker clawtilla runs when `broker.enabled` is on.
 * A later broker is a value here, never a new config section.
 */
typedef enum {
    CLAWT_BROKER_ANYTHINGMCP = 0,
    CLAWT_BROKER_JENTIC
} ClawtBrokerType;

/**
 * ClawtBrokerState:
 * @CLAWT_BROKER_STATE_DISABLED: `broker.enabled` is off
 * @CLAWT_BROKER_STATE_STOPPED: on, and not running
 * @CLAWT_BROKER_STATE_STARTING: its containers are being pulled, created
 *   or started, or they run and the gateway has not answered yet
 * @CLAWT_BROKER_STATE_RUNNING: the gateway answers its health check
 * @CLAWT_BROKER_STATE_STOPPING: its containers are being stopped
 * @CLAWT_BROKER_STATE_ERROR: it failed, and the detail says why
 *
 * Where the managed integration broker is.  A start answers at once with
 * %CLAWT_BROKER_STATE_STARTING rather than waiting on a pull.
 */
typedef enum {
    CLAWT_BROKER_STATE_DISABLED = 0,
    CLAWT_BROKER_STATE_STOPPED,
    CLAWT_BROKER_STATE_STARTING,
    CLAWT_BROKER_STATE_RUNNING,
    CLAWT_BROKER_STATE_STOPPING,
    CLAWT_BROKER_STATE_ERROR
} ClawtBrokerState;

/**
 * ClawtInboxWake:
 * @CLAWT_INBOX_WAKE_OFF: new mail is recorded and wakes nobody; the
 *   agent reads its inbox when it chooses to (the default)
 * @CLAWT_INBOX_WAKE_DELAYED: a message still unread `wake_delay_minutes`
 *   after it arrived starts a turn
 * @CLAWT_INBOX_WAKE_IMMEDIATE: every new message starts a turn at once
 *
 * Whether mail arriving in an agent's inbox starts a turn on its own.
 * A `priority_senders` match wakes at once whichever of these is set:
 * naming a sender is the explicit opt-in, so an empty list is how an
 * inbox is made completely silent.
 *
 * Since: 0.79.0
 */
typedef enum {
    CLAWT_INBOX_WAKE_OFF = 0,
    CLAWT_INBOX_WAKE_DELAYED,
    CLAWT_INBOX_WAKE_IMMEDIATE
} ClawtInboxWake;

/**
 * ClawtInboxVerdict:
 * @CLAWT_INBOX_VERDICT_IGNORE: not mail the agent received (it sent it)
 * @CLAWT_INBOX_VERDICT_RECORD: kept, never wakes anybody
 * @CLAWT_INBOX_VERDICT_WAKE_NOW: starts a turn at once
 * @CLAWT_INBOX_VERDICT_SCHEDULE: starts a turn at its wake time if it is
 *   still unread then
 *
 * What clawt_inbox_wake_decide() says about one arrival.
 *
 * Since: 0.79.0
 */
typedef enum {
    CLAWT_INBOX_VERDICT_IGNORE = 0,
    CLAWT_INBOX_VERDICT_RECORD,
    CLAWT_INBOX_VERDICT_WAKE_NOW,
    CLAWT_INBOX_VERDICT_SCHEDULE
} ClawtInboxVerdict;

/**
 * ClawtInboxState:
 * @CLAWT_INBOX_STATE_RECORDED: seen, and will wake nobody
 * @CLAWT_INBOX_STATE_SCHEDULED: waiting for its wake time
 * @CLAWT_INBOX_STATE_DUE: its wake time came and the server is being
 *   asked whether it is still unread
 * @CLAWT_INBOX_STATE_WOKEN: a turn was started about it
 * @CLAWT_INBOX_STATE_READ: read before anything woke the agent, by a
 *   tool or by anybody else with access to the mailbox
 * @CLAWT_INBOX_STATE_SUPPRESSED: due, but read by then, so nothing ran
 * @CLAWT_INBOX_STATE_CLAIMED: a wait the agent set matched it, so the
 *   wait's own notice is the wake and the delayed one is skipped
 * @CLAWT_INBOX_STATE_IGNORED: mail the agent sent
 *
 * Where one message is in the wake pipeline, as `inbox.db` keeps it.
 *
 * Since: 0.79.0
 */
typedef enum {
    CLAWT_INBOX_STATE_RECORDED = 0,
    CLAWT_INBOX_STATE_SCHEDULED,
    CLAWT_INBOX_STATE_DUE,
    CLAWT_INBOX_STATE_WOKEN,
    CLAWT_INBOX_STATE_READ,
    CLAWT_INBOX_STATE_SUPPRESSED,
    CLAWT_INBOX_STATE_CLAIMED,
    CLAWT_INBOX_STATE_IGNORED
} ClawtInboxState;

/**
 * ClawtMailServerMode:
 * @CLAWT_MAIL_SERVER_OFF: no Stalwart for the fleet; `stalwart`
 *   integrations must each name a `url`
 * @CLAWT_MAIL_SERVER_MANAGED: clawtilla runs Stalwart in rootless podman
 *   and owns its lifecycle, the way it runs the integration broker
 * @CLAWT_MAIL_SERVER_EXTERNAL: a Stalwart somebody else runs, reached at
 *   `mailserver.url` with `mailserver.admin`
 *
 * Where the fleet's Stalwart comes from (`mailserver.mode`).
 *
 * Since: 0.79.0
 */
typedef enum {
    CLAWT_MAIL_SERVER_OFF = 0,
    CLAWT_MAIL_SERVER_MANAGED,
    CLAWT_MAIL_SERVER_EXTERNAL
} ClawtMailServerMode;

/**
 * ClawtComputerType:
 * @CLAWT_COMPUTER_NONE: chat only, no command execution
 * @CLAWT_COMPUTER_HOST: the real machine the daemon runs on
 * @CLAWT_COMPUTER_CONTAINER: a podman container
 * @CLAWT_COMPUTER_DISTROBOX: a distrobox container, wired into the host
 * @CLAWT_COMPUTER_VM: a virtual machine
 * @CLAWT_COMPUTER_SSH: another machine, reached over ssh
 *
 * The kind of computer an agent has.
 *
 * Desktop control is not a type: it is an add-on configured under
 * `computer.desktop` and available alongside any of these.
 *
 * %CLAWT_COMPUTER_DISTROBOX sits between the container and the host
 * rather than beside the container: a distrobox *is* a podman
 * container, but one deliberately wired into the machine around it --
 * the same uid, the host's sockets, its binaries reachable through
 * distrobox-host-exec. That is what makes it a comfortable place to
 * build things and a poor place to put something that should be
 * contained, and it is why it is its own type rather than a flag on
 * the container one. A reader scanning `computer.type` should see the
 * difference.
 *
 * %CLAWT_COMPUTER_SSH is the only one clawtilla does not own. The
 * others it creates and can destroy; an ssh host is somebody's server,
 * already running before the fleet existed and still running after it.
 * That is why clawt_computer_type_has_machine() is %FALSE for it -- there
 * is nothing here that should be able to power-cycle it.
 *
 * Appended rather than inserted: the value is written into
 * clawtilla.yaml as a nick, but a config read by an older build that
 * has never heard of it becomes a shadow agent with a reason, and
 * renumbering the others would change what an existing integer means.
 */
typedef enum {
    CLAWT_COMPUTER_NONE = 0,
    CLAWT_COMPUTER_HOST,
    CLAWT_COMPUTER_CONTAINER,
    CLAWT_COMPUTER_VM,
    CLAWT_COMPUTER_DISTROBOX,
    CLAWT_COMPUTER_SSH,
    CLAWT_COMPUTER_DISPLAY
} ClawtComputerType;

/**
 * ClawtBrowserMode:
 * @CLAWT_BROWSER_NONE: no browser; the agent has clawtilla_web_fetch only
 * @CLAWT_BROWSER_OWN: a session of its own, with its own profile
 * @CLAWT_BROWSER_SHARED: a session declared under `browsers:`, which
 *   several agents may drive, one at a time
 *
 * Whether an agent can drive a real web browser (`agents.browser.mode`,
 * since 0.9.0).  A session is a gsurf on a private Xvfb, started on the
 * first browser tool call; it needs a `GSURF=1` build.
 */
typedef enum {
    CLAWT_BROWSER_NONE = 0,
    CLAWT_BROWSER_OWN,
    CLAWT_BROWSER_SHARED
} ClawtBrowserMode;

GType clawt_browser_mode_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_BROWSER_MODE (clawt_browser_mode_get_type())

/**
 * ClawtVaultKind:
 * @CLAWT_VAULT_PASSWORD: the value itself is typed into the field
 * @CLAWT_VAULT_TOTP: the value is a TOTP seed (base32, or an
 *   `otpauth://totp/` URI) and the daemon types the current RFC 6238 code
 *
 * What a `vault:` entry holds (`vault.kind`, since 0.25.0).  Either way
 * the agent names the entry and never sees what is typed.
 */
typedef enum {
    CLAWT_VAULT_PASSWORD = 0,
    CLAWT_VAULT_TOTP
} ClawtVaultKind;

GType clawt_vault_kind_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_VAULT_KIND (clawt_vault_kind_get_type())

/**
 * ClawtComputerState:
 * @CLAWT_COMPUTER_STATE_ABSENT: nothing provisioned
 * @CLAWT_COMPUTER_STATE_PROVISIONING: being created
 * @CLAWT_COMPUTER_STATE_STOPPED: exists but is not running
 * @CLAWT_COMPUTER_STATE_STARTING: coming up
 * @CLAWT_COMPUTER_STATE_RUNNING: ready for commands
 * @CLAWT_COMPUTER_STATE_STOPPING: shutting down
 * @CLAWT_COMPUTER_STATE_ERROR: unusable; see the last error
 *
 * Lifecycle state of a #ClawtComputer.
 */
typedef enum {
    CLAWT_COMPUTER_STATE_ABSENT = 0,
    CLAWT_COMPUTER_STATE_PROVISIONING,
    CLAWT_COMPUTER_STATE_STOPPED,
    CLAWT_COMPUTER_STATE_STARTING,
    CLAWT_COMPUTER_STATE_RUNNING,
    CLAWT_COMPUTER_STATE_STOPPING,
    CLAWT_COMPUTER_STATE_ERROR
} ClawtComputerState;

/**
 * ClawtVmBackend:
 * @CLAWT_VM_BACKEND_LIBVIRT: podomation's vm_virtmanager module
 * @CLAWT_VM_BACKEND_QEMU: qemu-system-* driven directly over QMP
 *
 * Which implementation backs a VM computer.
 *
 * libvirt is the default and gets snapshots, migration and device hotplug
 * for free.  The QEMU backend exists for hosts with no libvirtd, and trades
 * that surface for having no daemon to install.
 */
typedef enum {
    CLAWT_VM_BACKEND_LIBVIRT = 0,
    CLAWT_VM_BACKEND_QEMU
} ClawtVmBackend;

/**
 * ClawtConfineMode:
 * @CLAWT_CONFINE_NONE: no restriction at all
 * @CLAWT_CONFINE_WORKSPACE: cwd pinned to the agent's root, paths canonicalised
 * @CLAWT_CONFINE_ALLOWLIST: the root plus allow_paths, minus deny_paths
 * @CLAWT_CONFINE_BWRAP: a kernel sandbox built with bubblewrap
 *
 * How much of the host an agent with a host computer may touch.
 *
 * %CLAWT_CONFINE_WORKSPACE and %CLAWT_CONFINE_ALLOWLIST are enforced by
 * canonicalising every path in the command line before running it, which is
 * what closes `..` and symlink escapes together.  They do not stop a program
 * that opens paths itself once it is running -- only %CLAWT_CONFINE_BWRAP
 * does that, because only it involves the kernel.
 *
 * %CLAWT_CONFINE_NONE additionally requires daemon.allow_unconfined_host, so
 * that handing an agent the whole machine takes two deliberate acts rather
 * than one typo.
 */
typedef enum {
    CLAWT_CONFINE_NONE = 0,
    CLAWT_CONFINE_WORKSPACE,
    CLAWT_CONFINE_ALLOWLIST,
    CLAWT_CONFINE_BWRAP
} ClawtConfineMode;

/**
 * ClawtActionClass:
 * @CLAWT_ACTION_READ: looks and changes nothing
 * @CLAWT_ACTION_WRITE: changes a file, a note or a record
 * @CLAWT_ACTION_DELETE: removes something
 * @CLAWT_ACTION_MESSAGE: reaches another agent or a person
 * @CLAWT_ACTION_EXEC: runs a program
 * @CLAWT_ACTION_EXTERNAL: a third party's tool (a connector, an MCP server)
 * @CLAWT_ACTION_DESKTOP_INPUT: types or clicks on a screen
 * @CLAWT_ACTION_FLEET_ADMIN: creates agents or rooms
 *
 * What kind of thing a tool call does, so a policy rule can name a class
 * rather than every tool.  A tool clawtilla cannot classify is
 * %CLAWT_ACTION_EXTERNAL or %CLAWT_ACTION_EXEC, never %CLAWT_ACTION_READ:
 * guessing a call harmless is the direction a guess must not go.
 */
typedef enum {
    CLAWT_ACTION_READ = 0,
    CLAWT_ACTION_WRITE,
    CLAWT_ACTION_DELETE,
    CLAWT_ACTION_MESSAGE,
    CLAWT_ACTION_EXEC,
    CLAWT_ACTION_EXTERNAL,
    CLAWT_ACTION_DESKTOP_INPUT,
    CLAWT_ACTION_FLEET_ADMIN
} ClawtActionClass;

/**
 * ClawtPolicyMode:
 * @CLAWT_POLICY_ALLOW: the call runs
 * @CLAWT_POLICY_REVIEW: a decision model judges it; doubt becomes ask
 * @CLAWT_POLICY_ASK: a person approves or denies it first
 * @CLAWT_POLICY_HAND_BACK: refused, and handed to the operator as a decision
 * @CLAWT_POLICY_DENY: refused
 * @CLAWT_POLICY_STUB: answered with a synthetic success and recorded,
 *   never run -- a rehearsal's answer to a call that would reach outside
 *   the fleet (VENTURE #148, docs/rehearsals.org)
 *
 * What an action rule does with a call it matches.
 *
 * %CLAWT_POLICY_STUB is never a rule's answer.  It is deliberately left
 * out of the registered #GEnum (clawt_policy_mode_get_type()), so no
 * rule, grant or client picker can name it: clawt_enum_from_nick()
 * cannot produce it, and only the rehearsal judgement returns it.
 */
typedef enum {
    CLAWT_POLICY_ALLOW = 0,
    CLAWT_POLICY_REVIEW,
    CLAWT_POLICY_ASK,
    CLAWT_POLICY_HAND_BACK,
    CLAWT_POLICY_DENY,
    CLAWT_POLICY_STUB
} ClawtPolicyMode;

/**
 * ClawtRehearsalDisposition:
 * @CLAWT_REHEARSAL_RUN: run for real; it touches only the rehearsal's
 *   own copies, or reads
 * @CLAWT_REHEARSAL_ROUTE: run, with the agent it names replaced by that
 *   agent's rehearsal copy
 * @CLAWT_REHEARSAL_STUB: would reach outside the fleet: answered with a
 *   synthetic success, recorded, never run.  Decided by the outward
 *   classifier and by nothing else
 * @CLAWT_REHEARSAL_CONTAINED: stays inside the fleet but would reach the
 *   live one -- the operator's decisions, a live room, a live agent
 *   outside the rehearsal, the fleet's configuration: answered and
 *   recorded like a stub, never run
 * @CLAWT_REHEARSAL_DENIED: refused, as it would have been for real
 *
 * What a rehearsal (VENTURE #148, docs/rehearsals.org) does with one
 * call one of its agents makes.  Recorded in the report against every
 * call.
 */
typedef enum {
    CLAWT_REHEARSAL_RUN = 0,
    CLAWT_REHEARSAL_ROUTE,
    CLAWT_REHEARSAL_STUB,
    CLAWT_REHEARSAL_CONTAINED,
    CLAWT_REHEARSAL_DENIED
} ClawtRehearsalDisposition;

/**
 * ClawtDesktopBackend:
 * @CLAWT_DESKTOP_BACKEND_AUTO: the agent's own VM, else gowl, else GNOME
 * @CLAWT_DESKTOP_BACKEND_GOWL: gowl's MCP socket
 * @CLAWT_DESKTOP_BACKEND_GNOME: the gnome-desktop-mcp stdio server
 * @CLAWT_DESKTOP_BACKEND_GUEST: gnome-desktop-mcp inside the agent's VM
 *
 * Which desktop-control implementation to use.
 *
 * The first three drive the screen clawtilla itself is running on.  The
 * fourth drives a desktop installed inside the agent's own VM, which is
 * the only one where the agent clicking something does not click it on
 * somebody's real screen.
 */
typedef enum {
    CLAWT_DESKTOP_BACKEND_AUTO = 0,
    CLAWT_DESKTOP_BACKEND_GOWL,
    CLAWT_DESKTOP_BACKEND_GNOME,
    CLAWT_DESKTOP_BACKEND_GUEST
} ClawtDesktopBackend;

/**
 * ClawtDisplayBackend:
 * @CLAWT_DISPLAY_BACKEND_AUTO: the first that works: gowl, then Xvnc, then
 *   Xvfb
 * @CLAWT_DISPLAY_BACKEND_GOWL: gowl, headless, on a private runtime
 *   directory; apps are Wayland clients (X ones through XWayland)
 * @CLAWT_DISPLAY_BACKEND_XVFB: an X server drawing into memory
 * @CLAWT_DISPLAY_BACKEND_XVNC: TigerVNC's X server: Xvfb with a VNC server
 *   on loopback, so a viewer can watch and drive it live
 *
 * What draws a `display` computer's screen (`computer.display.backend`,
 * since 0.51.0).
 */
typedef enum {
    CLAWT_DISPLAY_BACKEND_AUTO = 0,
    CLAWT_DISPLAY_BACKEND_GOWL,
    CLAWT_DISPLAY_BACKEND_XVFB,
    CLAWT_DISPLAY_BACKEND_XVNC
} ClawtDisplayBackend;

/**
 * ClawtComputerView:
 * @CLAWT_COMPUTER_VIEW_SHELL: run a command and read what it said
 * @CLAWT_COMPUTER_VIEW_SCREEN: watch the desktop, and take it
 * @CLAWT_COMPUTER_VIEW_MOUNTS: which host paths are inside
 * @CLAWT_COMPUTER_VIEW_EXCHANGE: the shared drop-box
 * @CLAWT_COMPUTER_VIEW_BROWSER: the agent's web browser: what page it is
 *   on, and a picture of it (since 0.9.0)
 *
 * The four halves of the Computer page.
 *
 * In the library rather than in each client because both of them offer
 * exactly these four, in this order, and a list spelled out twice is a
 * list that drifts -- which here would mean a tab that exists in a
 * browser and not in the window, with nothing to say so. `make parity`
 * checks that both walk it.
 */
typedef enum {
    CLAWT_COMPUTER_VIEW_SHELL = 0,
    CLAWT_COMPUTER_VIEW_SCREEN,
    CLAWT_COMPUTER_VIEW_MOUNTS,
    CLAWT_COMPUTER_VIEW_EXCHANGE,
    CLAWT_COMPUTER_VIEW_BROWSER
} ClawtComputerView;

/**
 * clawt_computer_view_count:
 *
 * Returns: how many sub-views the Computer page has
 */
guint clawt_computer_view_count(void);

/**
 * clawt_computer_view_nth:
 * @n: an index below clawt_computer_view_count()
 *
 * Returns: the view at @n
 */
ClawtComputerView clawt_computer_view_nth(guint n);

/**
 * clawt_computer_view_nth_nick:
 * @n: an index below clawt_computer_view_count()
 *
 * The spelling that appears in a URL, so a link to a sub-view survives
 * being pasted to somebody else.
 *
 * Returns: (transfer none): the nickname
 */
const gchar *clawt_computer_view_nth_nick(guint n);

/**
 * clawt_computer_view_nth_label:
 * @n: an index below clawt_computer_view_count()
 *
 * Returns: (transfer none): what to put on the tab
 */
const gchar *clawt_computer_view_nth_label(guint n);

/**
 * clawt_computer_view_from_nick:
 * @nick: (nullable): a spelling from a URL
 *
 * An unknown name is %CLAWT_COMPUTER_VIEW_SHELL rather than an error:
 * this arrives from a path somebody typed, and the console is the one
 * sub-view every computer has.
 *
 * Returns: the view
 */
ClawtComputerView clawt_computer_view_from_nick(const gchar *nick);

/**
 * ClawtInputKind:
 * @CLAWT_INPUT_KEY: one key or combo, named the way XKB names it
 * @CLAWT_INPUT_TEXT: a string typed character by character
 * @CLAWT_INPUT_CLICK: a pointer button pressed and released at a point
 * @CLAWT_INPUT_MOVE: the pointer moved, with nothing pressed
 * @CLAWT_INPUT_SCROLL: a scroll at a point
 *
 * What a person holding a takeover lease is doing to a screen.
 *
 * Five shapes because that is what both backends already speak: gowl's
 * `send_key`/`send_text`/`send_mouse`/`send_mouse_move`/`send_scroll`
 * and gnome-desktop-mcp's `KeyCombo`/`TypeText`/`MouseClick`/
 * `MouseMove`/`MouseScroll` line up one for one.  Anything a backend
 * has that the other does not is deliberately absent: an event only one
 * of them can honour is a control that works on one machine.
 *
 * Deliberately without a `_count()`/`_nth()` family.  No client offers
 * these as a list to pick from -- a click comes from clicking the
 * picture and typing comes from a text field -- and an enumeration
 * nobody walks is a list to keep in step with for no reader.
 */
typedef enum {
    CLAWT_INPUT_KEY = 0,
    CLAWT_INPUT_TEXT,
    CLAWT_INPUT_CLICK,
    CLAWT_INPUT_MOVE,
    CLAWT_INPUT_SCROLL
} ClawtInputKind;

/**
 * ClawtMountType:
 * @CLAWT_MOUNT_BIND: a host directory or file bound into the computer
 * @CLAWT_MOUNT_VOLUME: a named podman volume
 * @CLAWT_MOUNT_VIRTIOFS: a host directory shared into a VM over virtiofs
 * @CLAWT_MOUNT_9P: a host directory shared into a VM over 9p
 * @CLAWT_MOUNT_TMPFS: an empty in-memory filesystem
 *
 * The kind of mount.  Not every type is valid for every computer backend;
 * #ClawtMountPlan rejects the invalid combinations rather than letting the
 * backend fail later with a less helpful message.
 */
typedef enum {
    CLAWT_MOUNT_BIND = 0,
    CLAWT_MOUNT_VOLUME,
    CLAWT_MOUNT_VIRTIOFS,
    CLAWT_MOUNT_9P,
    CLAWT_MOUNT_TMPFS
} ClawtMountType;

/**
 * ClawtMountMode:
 * @CLAWT_MOUNT_MODE_RO: read-only
 * @CLAWT_MOUNT_MODE_RW: read-write
 *
 * Access mode for a mount.
 */
typedef enum {
    CLAWT_MOUNT_MODE_RO = 0,
    CLAWT_MOUNT_MODE_RW
} ClawtMountMode;

/**
 * ClawtRelabel:
 * @CLAWT_RELABEL_NONE: do not touch SELinux labels
 * @CLAWT_RELABEL_SHARED: relabel so several containers may share it (:z)
 * @CLAWT_RELABEL_PRIVATE: relabel exclusively for this container (:Z)
 *
 * SELinux relabelling for a bind mount.
 *
 * This matters on Fedora Silverblue and friends, where an unlabelled bind
 * mount is visible in the container but every access is denied -- a failure
 * that reads like a permissions bug rather than a labelling one.
 * %CLAWT_RELABEL_PRIVATE rewrites the host directory's labels, so pointing
 * it at a directory something else also uses will break that other user.
 */
typedef enum {
    CLAWT_RELABEL_NONE = 0,
    CLAWT_RELABEL_SHARED,
    CLAWT_RELABEL_PRIVATE
} ClawtRelabel;

/**
 * clawt_relabel_count:
 *
 * Returns: how many relabel settings there are
 */
guint clawt_relabel_count(void);

/**
 * clawt_relabel_nth:
 * @n: an index below clawt_relabel_count()
 *
 * Returns: the setting at @n, least invasive first
 */
ClawtRelabel clawt_relabel_nth(guint n);

/**
 * clawt_relabel_nth_nick:
 * @n: an index below clawt_relabel_count()
 *
 * Returns: (transfer none): the spelling used in clawtilla.yaml
 */
const gchar *clawt_relabel_nth_nick(guint n);

/**
 * clawt_relabel_nth_label:
 * @n: an index below clawt_relabel_count()
 *
 * Returns: (transfer none): the wording for a person
 */
const gchar *clawt_relabel_nth_label(guint n);

/**
 * ClawtMailboxState:
 * @CLAWT_MAILBOX_PENDING: waiting to be delivered
 * @CLAWT_MAILBOX_LEASED: handed to an agent, awaiting acknowledgement
 * @CLAWT_MAILBOX_DELIVERED: the agent received it
 * @CLAWT_MAILBOX_ACKED: the agent finished with it
 * @CLAWT_MAILBOX_FAILED: delivery failed and it will be retried
 * @CLAWT_MAILBOX_DEAD: retries exhausted; parked in the dead-letter view
 *
 * State of a #ClawtMailboxItem.
 *
 * The lease is what makes delivery survive an agent dying mid-turn: the item
 * returns to %CLAWT_MAILBOX_PENDING when the lease expires rather than being
 * lost or silently delivered twice.
 */
typedef enum {
    CLAWT_MAILBOX_PENDING = 0,
    CLAWT_MAILBOX_LEASED,
    CLAWT_MAILBOX_DELIVERED,
    CLAWT_MAILBOX_ACKED,
    CLAWT_MAILBOX_FAILED,
    CLAWT_MAILBOX_DEAD
} ClawtMailboxState;

/**
 * ClawtPriority:
 * @CLAWT_PRIORITY_LOW: drained after everything else
 * @CLAWT_PRIORITY_NORMAL: the default
 * @CLAWT_PRIORITY_HIGH: ahead of normal traffic
 * @CLAWT_PRIORITY_URGENT: ahead of everything
 *
 * Delivery priority for a mailbox item.  Ordering is FIFO within a band;
 * a higher band always drains first, so a busy agent still sees an urgent
 * message promptly.
 */
typedef enum {
    CLAWT_PRIORITY_LOW = 0,
    CLAWT_PRIORITY_NORMAL,
    CLAWT_PRIORITY_HIGH,
    CLAWT_PRIORITY_URGENT
} ClawtPriority;

/**
 * ClawtOverflowPolicy:
 * @CLAWT_OVERFLOW_REJECT: refuse the post and tell the sender
 * @CLAWT_OVERFLOW_DROP_OLDEST: evict the oldest low-priority item
 * @CLAWT_OVERFLOW_BLOCK_SENDER: rate-limit the sender instead of dropping
 *
 * What a mailbox does when it reaches max_depth.
 *
 * All three are noisy on purpose.  A queue that silently discards is a queue
 * that loses work nobody notices until much later.
 */
typedef enum {
    CLAWT_OVERFLOW_REJECT = 0,
    CLAWT_OVERFLOW_DROP_OLDEST,
    CLAWT_OVERFLOW_BLOCK_SENDER
} ClawtOverflowPolicy;

/**
 * ClawtTaskState:
 * @CLAWT_TASK_PENDING: created, not yet picked up
 * @CLAWT_TASK_RUNNING: the assignee is working on it
 * @CLAWT_TASK_COMPLETED: finished with a result
 * @CLAWT_TASK_FAILED: finished with an error
 * @CLAWT_TASK_CANCELLED: cancelled before finishing
 * @CLAWT_TASK_STALLED: stopped because it was going in circles
 * @CLAWT_TASK_UNASSIGNED: on the operator's backlog, with nobody to do it
 *   yet (since 0.36.0)
 * @CLAWT_TASK_BLOCKED: waiting for other tasks to finish before it is
 *   handed to its assignee (since 0.36.0)
 * @CLAWT_TASK_REVIEW: its assignee finished it and somebody is checking
 *   the result (since 0.36.0)
 * @CLAWT_TASK_RANKING: a best-of group's candidates have all finished
 *   and a reviewer is comparing them.  Not terminal.
 * @CLAWT_TASK_AWAITING_PICK: that comparison is in, and the operator
 *   has not confirmed a winner.  Not terminal.
 * @CLAWT_TASK_CHOSEN: a best-of candidate that was picked.  Terminal.
 * @CLAWT_TASK_NOT_CHOSEN: a best-of candidate that finished and was not
 *   picked.  Terminal.
 *
 * State of a delegated #ClawtTask.
 *
 * The last three of the original set, and the four best-of states after
 * them, were appended rather than placed beside the states they
 * resemble, so a stored or wire value means what it always did.
 * Unassigned, blocked and review are not terminal: an unassigned task
 * waits for an owner, a blocked one for its blockers, and one in review
 * for a verdict.  Ranking and awaiting-pick are the same kind of wait
 * for a best-of group.  Chosen and not-chosen are terminal, like
 * completed.  Ask the predicates -- clawt_task_state_is_active(),
 * clawt_task_state_is_cancellable() -- rather than comparing states, so
 * a state added later is classified in one place.
 *
 * CLAWT_TASK_STALLED is terminal like the three before it, and is its own
 * answer rather than a flavour of failed: work that a limit stopped is
 * work somebody can pick up and finish, where failed work needs
 * diagnosing first.  Reading a stall as a failure sends the reader to
 * look for a bug that is not there.
 */
typedef enum {
    CLAWT_TASK_PENDING = 0,
    CLAWT_TASK_RUNNING,
    CLAWT_TASK_COMPLETED,
    CLAWT_TASK_FAILED,
    CLAWT_TASK_CANCELLED,
    CLAWT_TASK_STALLED,
    CLAWT_TASK_UNASSIGNED,
    CLAWT_TASK_BLOCKED,
    CLAWT_TASK_REVIEW,
    CLAWT_TASK_RANKING,
    CLAWT_TASK_AWAITING_PICK,
    CLAWT_TASK_CHOSEN,
    CLAWT_TASK_NOT_CHOSEN
} ClawtTaskState;

/**
 * ClawtStallReason:
 * @CLAWT_STALL_NONE: nothing has stalled
 * @CLAWT_STALL_REPEATED_MESSAGE: the same message went round again
 * @CLAWT_STALL_TURN_TIMEOUT: a turn produced nothing for its whole budget
 * @CLAWT_STALL_ROOM_TIMEOUT: a member held a room's turn for its whole budget
 * @CLAWT_STALL_REPEATED_TOOL_CALL: one turn made the same call over and over
 *
 * Why an exchange or a turn was ended.
 *
 * The four are worth telling apart because two of them clawtilla can
 * genuinely stop and two it can only observe.  #CLAWT_STALL_REPEATED_MESSAGE,
 * #CLAWT_STALL_TURN_TIMEOUT and #CLAWT_STALL_ROOM_TIMEOUT are about things
 * the daemon owns -- the mailbox router, the runtime, the room -- so the
 * exchange really ends.  #CLAWT_STALL_REPEATED_TOOL_CALL is about the loop
 * inside the model's own CLI, which nothing on this side of the socket
 * steers: it is reported, and escalated to an interrupt, and that is the
 * whole of its reach.
 *
 * There is deliberately no _count()/_nth() family: a reason is reported,
 * never chosen from a list, and a chooser nothing calls is the shape this
 * codebase keeps finding at the bottom of its bugs.
 */
typedef enum {
    CLAWT_STALL_NONE = 0,
    CLAWT_STALL_REPEATED_MESSAGE,
    CLAWT_STALL_TURN_TIMEOUT,
    CLAWT_STALL_ROOM_TIMEOUT,
    CLAWT_STALL_REPEATED_TOOL_CALL
} ClawtStallReason;

/**
 * ClawtHandoffState:
 * @CLAWT_HANDOFF_QUEUED: waiting for the turn that asked for it to end
 * @CLAWT_HANDOFF_DONE: the new owner has the task and has been told
 * @CLAWT_HANDOFF_FAILED: the delivery to the new owner was refused
 * @CLAWT_HANDOFF_DENIED: the team check refused it when it came to run
 * @CLAWT_HANDOFF_BUSY_GAVE_UP: the new owner stayed busy for every retry
 * @CLAWT_HANDOFF_DROPPED: the turn was interrupted, or what it named went away
 * @CLAWT_HANDOFF_ERROR: something else went wrong, with a message
 *
 * What became of an ownership transfer.
 *
 * Six terminal answers rather than "worked" and "did not", because they
 * call for different things from whoever reads the receipt.
 * #CLAWT_HANDOFF_BUSY_GAVE_UP means nobody was free and the work is
 * still yours; #CLAWT_HANDOFF_DENIED means you may not assign to that
 * agent and never could; #CLAWT_HANDOFF_DROPPED means the turn or the
 * task disappeared under it.  Recording all three as a failure sends the
 * reader looking for a bug in the two cases where there is none.
 *
 * There is deliberately no _count()/_nth() family, for the same reason
 * #ClawtStallReason has none: this is reported, never chosen from a
 * list, and a chooser nothing calls is the shape this codebase keeps
 * finding at the bottom of its bugs.
 */
typedef enum {
    CLAWT_HANDOFF_QUEUED = 0,
    CLAWT_HANDOFF_DONE,
    CLAWT_HANDOFF_FAILED,
    CLAWT_HANDOFF_DENIED,
    CLAWT_HANDOFF_BUSY_GAVE_UP,
    CLAWT_HANDOFF_DROPPED,
    CLAWT_HANDOFF_ERROR
} ClawtHandoffState;

/**
 * ClawtLogLevel:
 * @CLAWT_LOG_ERROR: only failures
 * @CLAWT_LOG_WARNING: failures and things that look wrong
 * @CLAWT_LOG_INFO: the default: lifecycle and routing decisions
 * @CLAWT_LOG_DEBUG: everything, including GLib's own debug messages
 *
 * How much the daemon says.
 *
 * Everything at or above the level is written and nothing below.
 * %CLAWT_LOG_ERROR keeps failures, which includes a critical: GLib's own
 * G_LOG_LEVEL_ERROR is the *fatal* one, so bounding there would keep
 * only what is printed on the way to a crash.
 *
 * These said `every frame on every link` until 0.2.0, and there is no
 * such logging -- nor was the key read at all.  Both halves are fixed;
 * the sentence is recorded here because a doc comment describing a
 * feature that does not exist is how it stayed wrong for a year.
 */
typedef enum {
    CLAWT_LOG_ERROR = 0,
    CLAWT_LOG_WARNING,
    CLAWT_LOG_INFO,
    CLAWT_LOG_DEBUG
} ClawtLogLevel;

/**
 * ClawtSecretBackend:
 * @CLAWT_SECRET_BACKEND_FILE: read the value from a file
 * @CLAWT_SECRET_BACKEND_ENV: read the value from the daemon's environment
 * @CLAWT_SECRET_BACKEND_COMMAND: run a command and take its stdout
 *
 * How a secret reference in the config is resolved.  There is deliberately
 * no "inline" backend: a literal secret in the config file is the thing
 * these exist to avoid.
 */
typedef enum {
    CLAWT_SECRET_BACKEND_FILE = 0,
    CLAWT_SECRET_BACKEND_ENV,
    CLAWT_SECRET_BACKEND_COMMAND
} ClawtSecretBackend;

/**
 * ClawtScope:
 * @CLAWT_SCOPE_NONE: nobody; kept in the file but handed to no agent
 * @CLAWT_SCOPE_SELECTED: only the agents named in `agents:`
 * @CLAWT_SCOPE_ALL: every agent in the fleet, including ones added later
 *
 * Which agents an integration instance reaches.
 *
 * %CLAWT_SCOPE_NONE exists so an instance can be parked
 * without being deleted.  Turning a Matrix account off for an afternoon
 * should not mean retyping its homeserver, its user id and its rooms, and
 * a credential that has to be re-entered to be re-enabled tends to end up
 * somewhere worse than the config file.
 */
typedef enum {
    CLAWT_SCOPE_NONE = 0,
    CLAWT_SCOPE_SELECTED,
    CLAWT_SCOPE_ALL
} ClawtScope;

/**
 * clawt_scope_covers:
 * @scope: a #ClawtScope
 * @agents: (nullable) (array zero-terminated=1): agent ids, for
 *   %CLAWT_SCOPE_SELECTED
 * @teams: (nullable) (array zero-terminated=1): team ids, for
 *   %CLAWT_SCOPE_SELECTED
 * @agent_id: the agent being asked about
 * @team: (nullable): the team that agent is on
 *
 * Whether something scoped this way applies to one agent.
 *
 * The one implementation of "who gets this", shared by integrations and
 * by the fleet's shared folders. They were going to be two, and two
 * would have differed exactly once -- on the case nobody wrote a test
 * for, which here is an agent named directly *and* on a listed team.
 *
 * A team is an id, matched against @team. Naming a team is how a rule
 * covers a group without being rewritten every time somebody joins it,
 * which is the whole reason teams exist.
 *
 * %CLAWT_SCOPE_SELECTED with neither list is nobody, not everybody.
 * That is the asymmetry this project already recorded for integrations:
 * a typo that hands a credential -- or a home directory -- to the whole
 * fleet is far worse than one that hands it to nothing and says so.
 *
 * Returns: %TRUE if it applies
 */
gboolean clawt_scope_covers(ClawtScope           scope,
                            const gchar * const *agents,
                            const gchar * const *teams,
                            const gchar         *agent_id,
                            const gchar         *team);

/**
 * ClawtIntegrationKind:
 * @CLAWT_INTEGRATION_KIND_CHANNEL: how people reach the agent
 * @CLAWT_INTEGRATION_KIND_TOOLS: how the agent reaches a service
 * @CLAWT_INTEGRATION_KIND_NOTIFY: how the fleet reaches the operator
 *
 * The direction an integration runs in.
 *
 * The two are configured the same way and do completely different things
 * to an agent, so they are separated here rather than in a comment.  A
 * channel arrives as a conversation and costs the agent a turn; a tools
 * integration arrives as an MCP server in its `.mcp.json` and costs it
 * nothing until it calls one.  Sharing follows from this: a channel
 * shared by two agents means both answer the same person, which is
 * almost never wanted, while a tool server shared by the whole fleet is
 * the ordinary case.
 *
 * @CLAWT_INTEGRATION_KIND_NOTIFY runs in neither direction an agent can
 * see: it is the daemon telling a person something, about an agent,
 * without the agent being involved or knowing it happened.
 */
typedef enum {
    CLAWT_INTEGRATION_KIND_CHANNEL = 0,
    CLAWT_INTEGRATION_KIND_TOOLS,
    CLAWT_INTEGRATION_KIND_NOTIFY
} ClawtIntegrationKind;

/**
 * ClawtNotifyBackend:
 * @CLAWT_NOTIFY_BACKEND_DESKTOP: a desktop notification on the machine the daemon runs on
 * @CLAWT_NOTIFY_BACKEND_NTFY: an ntfy topic
 * @CLAWT_NOTIFY_BACKEND_GOTIFY: a gotify server
 * @CLAWT_NOTIFY_BACKEND_MATRIX: a message into a Matrix room
 * @CLAWT_NOTIFY_BACKEND_COMMAND: run a program and hand it the text
 * @CLAWT_NOTIFY_BACKEND_APPRISE: hand it to the `apprise` CLI, which
 *   reaches a hundred-odd services through one URL scheme
 *
 * How a notification reaches the operator.
 *
 * @CLAWT_NOTIFY_BACKEND_COMMAND is the escape hatch and is meant to be
 * used: a receipt printer, a script, anything already on the machine.
 * The four named ones are there because they are what people actually
 * reach for, not because the list is meant to be closed.
 */
typedef enum {
    CLAWT_NOTIFY_BACKEND_DESKTOP = 0,
    CLAWT_NOTIFY_BACKEND_NTFY,
    CLAWT_NOTIFY_BACKEND_GOTIFY,
    CLAWT_NOTIFY_BACKEND_MATRIX,
    CLAWT_NOTIFY_BACKEND_COMMAND,
    CLAWT_NOTIFY_BACKEND_APPRISE
} ClawtNotifyBackend;

/**
 * ClawtNotifyEvents:
 * @CLAWT_NOTIFY_EVENTS_NONE: nothing
 * @CLAWT_NOTIFY_EVENTS_QUESTION: an agent said something to the operator
 * @CLAWT_NOTIFY_EVENTS_DONE: a task finished
 * @CLAWT_NOTIFY_EVENTS_ERROR: an agent stopped in a way nobody asked for
 * @CLAWT_NOTIFY_EVENTS_ROUTINE: a routine failed to run
 * @CLAWT_NOTIFY_EVENTS_UPDATE: a newer clawtilla exists
 * @CLAWT_NOTIFY_EVENTS_BUDGET: a daily spending cap refused work --
 *   the fleet's or one agent's (`spending.limit-reached`; since 0.8.0)
 * @CLAWT_NOTIFY_EVENTS_CALL: an agent is calling the operator (since
 *   0.110.0)
 *
 * What is worth interrupting somebody for.
 *
 * The default is @CLAWT_NOTIFY_EVENTS_QUESTION,
 * @CLAWT_NOTIFY_EVENTS_ERROR and @CLAWT_NOTIFY_EVENTS_CALL and nothing
 * else, which is the whole rule: an agent *blocked on you* is worth a
 * buzz, one that has broken is worth a buzz, and so is one that is
 * ringing, which it cannot do until it is allowed to. Everything a fleet does while it works is not -- a
 * notifier that fires on every turn is one people turn off, and then it
 * is not there for the two that mattered.
 */
typedef enum {
    CLAWT_NOTIFY_EVENTS_NONE     = 0,
    CLAWT_NOTIFY_EVENTS_QUESTION = 1 << 0,
    CLAWT_NOTIFY_EVENTS_DONE     = 1 << 1,
    CLAWT_NOTIFY_EVENTS_ERROR    = 1 << 2,
    CLAWT_NOTIFY_EVENTS_ROUTINE  = 1 << 3,
    CLAWT_NOTIFY_EVENTS_UPDATE   = 1 << 4,
    CLAWT_NOTIFY_EVENTS_BUDGET   = 1 << 5,
    CLAWT_NOTIFY_EVENTS_CALL     = 1 << 6
} ClawtNotifyEvents;

/**
 * ClawtSchedule:
 * @CLAWT_SCHEDULE_MANUAL: only when somebody asks
 * @CLAWT_SCHEDULE_HOURLY: every hour
 * @CLAWT_SCHEDULE_DAILY: once a day at a chosen time
 * @CLAWT_SCHEDULE_WEEKDAYS: Monday to Friday at a chosen time
 * @CLAWT_SCHEDULE_WEEKLY: once a week on a chosen day
 * @CLAWT_SCHEDULE_CUSTOM: a cron expression
 *
 * How often a routine runs.
 *
 * Every one of these becomes a cron expression, including the presets:
 * "daily at 09:00" *is* `0 9 * * *`, and keeping them as separate kinds
 * of thing would mean two implementations of "when next", one of which
 * is exercised far less and is therefore the one that is wrong.
 */
typedef enum {
    CLAWT_SCHEDULE_MANUAL = 0,
    CLAWT_SCHEDULE_HOURLY,
    CLAWT_SCHEDULE_DAILY,
    CLAWT_SCHEDULE_WEEKDAYS,
    CLAWT_SCHEDULE_WEEKLY,
    CLAWT_SCHEDULE_CUSTOM
} ClawtSchedule;

/**
 * ClawtRunState:
 * @CLAWT_RUN_NEVER: it has not run yet
 * @CLAWT_RUN_OK: the last run started and finished
 * @CLAWT_RUN_FAILED: the last run could not be started
 * @CLAWT_RUN_MISSED: its time passed while the daemon was not running
 *
 * How a routine's last run went.
 *
 * @CLAWT_RUN_MISSED is separate from @CLAWT_RUN_FAILED on purpose. A
 * routine that did not run because the machine was asleep is not broken,
 * and showing it as broken would train somebody to ignore the one that
 * is.
 */
typedef enum {
    CLAWT_RUN_NEVER = 0,
    CLAWT_RUN_OK,
    CLAWT_RUN_FAILED,
    CLAWT_RUN_MISSED
} ClawtRunState;

/**
 * ClawtRunOutcome:
 * @CLAWT_RUN_OUTCOME_STARTED: a task was made for the run
 * @CLAWT_RUN_OUTCOME_FAILED: the run could not be started
 * @CLAWT_RUN_OUTCOME_REFUSED: the run was refused on purpose -- the loop
 *   guard or a spending cap -- and its task cancelled with the reason
 * @CLAWT_RUN_OUTCOME_MISSED: its time passed while the daemon was not
 *   running or not ticking (a machine asleep)
 * @CLAWT_RUN_OUTCOME_CAUGHT_UP: missed, and folded into one later run: the
 *   one a `catch_up` routine makes for everything it missed, or the one
 *   made when its agent's hold lifted
 *
 * What happened to one scheduled time of a routine, as the runner's
 * history keeps it (since 0.78.0).
 *
 * This is the record, not the answer a calendar shows: a started run is
 * finished, failed or still going according to its task, which the
 * daemon looks up when it is asked (#ClawtOccurrenceStatus).
 */
typedef enum {
    CLAWT_RUN_OUTCOME_STARTED = 0,
    CLAWT_RUN_OUTCOME_FAILED,
    CLAWT_RUN_OUTCOME_REFUSED,
    CLAWT_RUN_OUTCOME_MISSED,
    CLAWT_RUN_OUTCOME_CAUGHT_UP
} ClawtRunOutcome;

/**
 * ClawtOccurrenceStatus:
 * @CLAWT_OCCURRENCE_UPCOMING: still in the future
 * @CLAWT_OCCURRENCE_DUE: its time has come and the run has not started yet
 *   -- the next tick, or a jitter still being waited out
 * @CLAWT_OCCURRENCE_RUNNING: its task is still open
 * @CLAWT_OCCURRENCE_OK: its task finished
 * @CLAWT_OCCURRENCE_FAILED: it could not be started, or its task failed
 *   or stalled
 * @CLAWT_OCCURRENCE_SKIPPED: it did not run, for a reason that is not a
 *   fault: the daemon was down, a catch-up folded it, the agent is
 *   stopped, a guard refused it, or somebody cancelled it
 * @CLAWT_OCCURRENCE_UNKNOWN: in the past, with no record of it -- before
 *   the history was kept, pruned from it, or a source clawtilla does not
 *   track (a libreclaw cron)
 *
 * What a calendar shows for one occurrence of a routine
 * (`routine.occurrences`, since 0.78.0).  The nick is the wire value.
 */
typedef enum {
    CLAWT_OCCURRENCE_UPCOMING = 0,
    CLAWT_OCCURRENCE_DUE,
    CLAWT_OCCURRENCE_RUNNING,
    CLAWT_OCCURRENCE_OK,
    CLAWT_OCCURRENCE_FAILED,
    CLAWT_OCCURRENCE_SKIPPED,
    CLAWT_OCCURRENCE_UNKNOWN
} ClawtOccurrenceStatus;

/**
 * ClawtGuestFlavour:
 * @CLAWT_GUEST_FLAVOUR_AUTO: work it out from the image
 * @CLAWT_GUEST_FLAVOUR_FEDORA: Fedora
 * @CLAWT_GUEST_FLAVOUR_ENTERPRISE: CentOS Stream, RHEL and their rebuilds
 * @CLAWT_GUEST_FLAVOUR_DEBIAN: Debian
 * @CLAWT_GUEST_FLAVOUR_UBUNTU: Ubuntu
 * @CLAWT_GUEST_FLAVOUR_ARCH: Arch Linux
 *
 * Which family a guest belongs to, for the purpose of installing things
 * into it.
 *
 * cloud-init picks the package *manager* for you and nothing else, so a
 * seed still has to know the package *names* -- and the names are only
 * half of it.  The display manager is `gdm` on Fedora and `gdm3` on
 * Debian; PyGObject is `python3-gobject` on one and `python3-gi` on the
 * other; and a Debian cloud image has neither the `dconf` binary nor
 * `glib-compile-schemas` until something asks for them.  Get any of
 * those wrong and the guest boots, cloud-init reports success, and the
 * agent is looking at a machine with no session on it.
 *
 * Ubuntu is separate from Debian even though almost everything about
 * them is identical here, because the one thing that is not would fail
 * on both: Debian stable ships Firefox as `firefox-esr` and has no
 * `firefox` package at all, while on Ubuntu `firefox` is a transitional
 * package that installs the snap and there is no `firefox-esr`.  A
 * single family would have to pick one and be wrong on the other half
 * of it.
 *
 * There is no member for a family clawtilla has never heard of.  A guest
 * it cannot place is one where the seed says what it assumed, in a
 * warning naming the key that settles it.
 */
typedef enum {
    CLAWT_GUEST_FLAVOUR_AUTO = 0,
    CLAWT_GUEST_FLAVOUR_FEDORA,
    CLAWT_GUEST_FLAVOUR_ENTERPRISE,
    CLAWT_GUEST_FLAVOUR_DEBIAN,
    CLAWT_GUEST_FLAVOUR_UBUNTU,
    CLAWT_GUEST_FLAVOUR_ARCH
} ClawtGuestFlavour;

/**
 * ClawtConnectorAuth:
 * @CLAWT_CONNECTOR_AUTH_NONE: no credential; the server is open
 * @CLAWT_CONNECTOR_AUTH_DEVICE: OAuth 2.0 device authorization grant
 * @CLAWT_CONNECTOR_AUTH_PKCE: OAuth 2.0 authorization code with PKCE
 * @CLAWT_CONNECTOR_AUTH_API_KEY: a key the person already holds
 *
 * How a connector proves who it is.
 *
 * @CLAWT_CONNECTOR_AUTH_DEVICE is the one to prefer and the reason this
 * is feasible in a daemon at all.  It needs no redirect URI, no listening
 * socket and no browser on the same machine: the daemon asks for a code,
 * the person types it into a page on whatever device they are holding,
 * and the daemon polls until they have.  A headless workstation reached
 * over SSH can be connected from a phone.
 *
 * @CLAWT_CONNECTOR_AUTH_PKCE exists because a good many services never
 * implemented device grant.  It costs a loopback listener and a redirect
 * URI registered in advance, which is why it is second choice rather
 * than the default.
 *
 * @CLAWT_CONNECTOR_AUTH_API_KEY is not OAuth and is not pretending to
 * be, but it belongs here: the point of the broker is that the agent
 * never holds the credential, and that is worth as much for a key
 * pasted from a dashboard as for a token a flow negotiated.
 */
typedef enum {
    CLAWT_CONNECTOR_AUTH_NONE = 0,
    CLAWT_CONNECTOR_AUTH_DEVICE,
    CLAWT_CONNECTOR_AUTH_PKCE,
    CLAWT_CONNECTOR_AUTH_API_KEY
} ClawtConnectorAuth;

/**
 * ClawtCredentialPlacement:
 * @CLAWT_CREDENTIAL_PLACEMENT_ENV: an environment variable on the server process
 * @CLAWT_CREDENTIAL_PLACEMENT_HEADER: an HTTP header on every request
 *
 * Where the relay puts the credential when it starts the tool server.
 *
 * There is deliberately no query-parameter member.  A token in a URL is
 * written to every proxy log and every server access log it passes
 * through, and survives there long after the token is revoked; a
 * connector whose service only accepts that is one clawtilla declines to
 * support rather than one it supports badly.
 */
typedef enum {
    CLAWT_CREDENTIAL_PLACEMENT_ENV = 0,
    CLAWT_CREDENTIAL_PLACEMENT_HEADER
} ClawtCredentialPlacement;

/**
 * ClawtToolDirectoryMode:
 * @CLAWT_TOOL_DIRECTORY_AUTO: a directory when the server is big and the
 *   agent's CLI does not search tools by itself
 * @CLAWT_TOOL_DIRECTORY_ALWAYS: a directory whatever the size and the CLI
 * @CLAWT_TOOL_DIRECTORY_NEVER: every tool listed, however many there are
 *
 * Whether a connector's tools reach an agent one by one or as three
 * tools that search, describe and call the rest.
 *
 * %CLAWT_TOOL_DIRECTORY_AUTO is zero on purpose: an integration that
 * says nothing gets the behaviour the thresholds describe, and an
 * unknown spelling is reported and falls back to it rather than to
 * whatever member happened to be zero.
 */
typedef enum {
    CLAWT_TOOL_DIRECTORY_AUTO = 0,
    CLAWT_TOOL_DIRECTORY_ALWAYS,
    CLAWT_TOOL_DIRECTORY_NEVER
} ClawtToolDirectoryMode;

/**
 * ClawtApplyWrites:
 * @CLAWT_APPLY_WRITES_OFF: every write waits for approval (staged)
 * @CLAWT_APPLY_WRITES_ALL: every write applies at once
 * @CLAWT_APPLY_WRITES_LOW_RISK: ordinary writes apply at once; anything
 *   touching money, people, access, credentials, an outward action or a
 *   delete still waits for approval (since 0.43.0)
 *
 * How freely an agent's writes through a connector land (since 0.36.1).
 * Read by the `venture` connector: `all` starts `venturectl mcp` with
 * `--apply-writes`, `low_risk` with `--apply-writes=low-risk` -- VENTURE
 * classes each write itself (0.10.0 and later).  %CLAWT_APPLY_WRITES_OFF
 * is zero, so a connector that says nothing keeps every write waiting
 * for the operator -- the behaviour it always had.  Appended, not
 * inserted, so a stored value keeps its meaning.
 */
typedef enum {
    CLAWT_APPLY_WRITES_OFF = 0,
    CLAWT_APPLY_WRITES_ALL,
    CLAWT_APPLY_WRITES_LOW_RISK
} ClawtApplyWrites;

/**
 * ClawtCheckoutMode:
 * @CLAWT_CHECKOUT_NONE: no checkout
 * @CLAWT_CHECKOUT_WORKTREE: a `git worktree` of the repository, for an
 *   agent whose tools run on the host unconfined
 * @CLAWT_CHECKOUT_CLONE: a hard-linked local clone, for one confined by
 *   bwrap or working in a container, VM or distrobox
 *
 * How a task's checkout was made (since 0.39.0).  A clone is
 * self-contained, so a sandbox that binds only the workspace can use it;
 * a worktree's `.git` points back into the repository.
 */
typedef enum {
    CLAWT_CHECKOUT_NONE = 0,
    CLAWT_CHECKOUT_WORKTREE,
    CLAWT_CHECKOUT_CLONE
} ClawtCheckoutMode;

/**
 * ClawtCheckoutIdentity:
 * @CLAWT_CHECKOUT_IDENTITY_AGENT: the checkout commits as the assignee,
 *   `<id> <checkout.author_email>`
 * @CLAWT_CHECKOUT_IDENTITY_OPERATOR: the checkout sets no identity, so
 *   git takes the repository's or the operator's global one
 *
 * Who a task's checkout commits as: `checkout.identity` (since 0.84.0).
 */
typedef enum {
    CLAWT_CHECKOUT_IDENTITY_AGENT = 0,
    CLAWT_CHECKOUT_IDENTITY_OPERATOR
} ClawtCheckoutIdentity;

/**
 * ClawtTaskPhase:
 * @CLAWT_TASK_PHASE_NONE: nothing reported; the board infers the column
 *   from the task's state and its children
 * @CLAWT_TASK_PHASE_PLANNING: working it out, nothing handed on yet
 * @CLAWT_TASK_PHASE_DELEGATED: parts of it are with other agents
 * @CLAWT_TASK_PHASE_REVIEWING: reading work handed back to it
 * @CLAWT_TASK_PHASE_GATING: building or testing before it hands back
 * @CLAWT_TASK_PHASE_LANDING: merging, tagging or releasing it
 * @CLAWT_TASK_PHASE_BLOCKED: it says it cannot go on
 *
 * Where its assignee says a task has got to (since 0.78.0), given as
 * `phase` on clawtilla_task_progress or clawtilla_task_complete.  It
 * overrides what the agent board would infer, and lasts until the task
 * next goes back to `pending` (a retry, a review sending it back, a
 * release from a hold).  Appended to only: the nickname is what is
 * stored and sent.
 */
typedef enum {
    CLAWT_TASK_PHASE_NONE = 0,
    CLAWT_TASK_PHASE_PLANNING,
    CLAWT_TASK_PHASE_DELEGATED,
    CLAWT_TASK_PHASE_REVIEWING,
    CLAWT_TASK_PHASE_GATING,
    CLAWT_TASK_PHASE_LANDING,
    CLAWT_TASK_PHASE_BLOCKED
} ClawtTaskPhase;

/**
 * ClawtBoardColumn:
 * @CLAWT_BOARD_HIDDEN: not on the board: cancelled, finished before the
 *   window, or not this agent's
 * @CLAWT_BOARD_BACKLOG: not started, or held until the tasks it waits
 *   for complete
 * @CLAWT_BOARD_PLANNING: being worked on, with nothing handed on
 * @CLAWT_BOARD_DELEGATED: parts of it are with other agents
 * @CLAWT_BOARD_REVIEW: a result waits for a verdict -- a child's for this
 *   agent, or this task's for its reviewer
 * @CLAWT_BOARD_GATING: its assignee says it is building, testing or
 *   landing
 * @CLAWT_BOARD_DONE: completed inside the board's window
 * @CLAWT_BOARD_BLOCKED: something needs somebody: a failed or stalled
 *   child, a decision for the operator, a wait on a person or service,
 *   or the work has gone quiet
 *
 * The column of the agent board (docs/tasks.org, "The agent board") a
 * card is drawn in (since 0.78.0).  clawt_board_classify() decides it.
 */
typedef enum {
    CLAWT_BOARD_HIDDEN = 0,
    CLAWT_BOARD_BACKLOG,
    CLAWT_BOARD_PLANNING,
    CLAWT_BOARD_DELEGATED,
    CLAWT_BOARD_REVIEW,
    CLAWT_BOARD_GATING,
    CLAWT_BOARD_DONE,
    CLAWT_BOARD_BLOCKED
} ClawtBoardColumn;

/**
 * ClawtAgentActivity:
 * @CLAWT_AGENT_ACTIVITY_IDLE: not in a turn, and no clawtilla wait
 *   pending
 * @CLAWT_AGENT_ACTIVITY_WAITING: not in a turn, with at least one
 *   clawtilla wait pending: it set something going -- a build, a deploy,
 *   a task -- and is waiting to be told it finished
 * @CLAWT_AGENT_ACTIVITY_WORKING: a turn is running
 *
 * What an agent is doing (since 0.78.0), beside its run state rather
 * than folded into it: #ClawtAgentState says whether the process is up,
 * and every client reads it as exactly that.  A turn running beats a
 * wait pending, which beats nothing; clawt_board_agent_activity() is the
 * one place that says so, and agent.list, the agent board's header and
 * lanes, `clawtilla agent list` and the office all ask it.  Appended to
 * only: the nickname is what is sent.
 */
typedef enum {
    CLAWT_AGENT_ACTIVITY_IDLE = 0,
    CLAWT_AGENT_ACTIVITY_WAITING,
    CLAWT_AGENT_ACTIVITY_WORKING
} ClawtAgentActivity;

/* GType registration */
GType clawt_agent_state_get_type(void) G_GNUC_CONST;
GType clawt_agent_caps_get_type(void) G_GNUC_CONST;
GType clawt_runtime_type_get_type(void) G_GNUC_CONST;
GType clawt_runtime_confine_get_type(void) G_GNUC_CONST;
GType clawt_runtime_network_get_type(void) G_GNUC_CONST;
GType clawt_steer_policy_get_type(void) G_GNUC_CONST;
GType clawt_call_service_get_type(void) G_GNUC_CONST;
GType clawt_call_mode_get_type(void) G_GNUC_CONST;
GType clawt_call_realtime_service_get_type(void) G_GNUC_CONST;
GType clawt_call_state_get_type(void) G_GNUC_CONST;
GType clawt_refused_drafts_get_type(void) G_GNUC_CONST;
GType clawt_crosstalk_summary_get_type(void) G_GNUC_CONST;
GType clawt_crosstalk_summary_to_get_type(void) G_GNUC_CONST;
GType clawt_tools_listing_get_type(void) G_GNUC_CONST;
GType clawt_crosstalk_outcome_get_type(void) G_GNUC_CONST;
GType clawt_net_address_class_get_type(void) G_GNUC_CONST;
GType clawt_team_role_get_type(void) G_GNUC_CONST;
GType clawt_restart_policy_get_type(void) G_GNUC_CONST;
GType clawt_broker_type_get_type(void) G_GNUC_CONST;
GType clawt_broker_state_get_type(void) G_GNUC_CONST;
GType clawt_inbox_wake_get_type(void) G_GNUC_CONST;
GType clawt_inbox_verdict_get_type(void) G_GNUC_CONST;
GType clawt_inbox_state_get_type(void) G_GNUC_CONST;
GType clawt_mail_server_mode_get_type(void) G_GNUC_CONST;
GType clawt_computer_type_get_type(void) G_GNUC_CONST;
GType clawt_computer_state_get_type(void) G_GNUC_CONST;
GType clawt_vm_backend_get_type(void) G_GNUC_CONST;
GType clawt_confine_mode_get_type(void) G_GNUC_CONST;
GType clawt_action_class_get_type(void) G_GNUC_CONST;
GType clawt_policy_mode_get_type(void) G_GNUC_CONST;
GType clawt_rehearsal_disposition_get_type(void) G_GNUC_CONST;
GType clawt_desktop_backend_get_type(void) G_GNUC_CONST;
GType clawt_display_backend_get_type(void) G_GNUC_CONST;
GType clawt_input_kind_get_type(void) G_GNUC_CONST;
GType clawt_mount_type_get_type(void) G_GNUC_CONST;
GType clawt_mount_mode_get_type(void) G_GNUC_CONST;
GType clawt_relabel_get_type(void) G_GNUC_CONST;
GType clawt_computer_start_get_type(void) G_GNUC_CONST;
GType clawt_computer_socket_get_type(void) G_GNUC_CONST;
GType clawt_mailbox_state_get_type(void) G_GNUC_CONST;
GType clawt_priority_get_type(void) G_GNUC_CONST;
GType clawt_overflow_policy_get_type(void) G_GNUC_CONST;
GType clawt_task_state_get_type(void) G_GNUC_CONST;
GType clawt_stall_reason_get_type(void) G_GNUC_CONST;
GType clawt_handoff_state_get_type(void) G_GNUC_CONST;
GType clawt_secret_backend_get_type(void) G_GNUC_CONST;
GType clawt_log_level_get_type(void) G_GNUC_CONST;
GType clawt_scope_get_type(void) G_GNUC_CONST;
GType clawt_integration_kind_get_type(void) G_GNUC_CONST;
GType clawt_notify_backend_get_type(void) G_GNUC_CONST;
GType clawt_notify_events_get_type(void) G_GNUC_CONST;
GType clawt_schedule_get_type(void) G_GNUC_CONST;
GType clawt_run_state_get_type(void) G_GNUC_CONST;
GType clawt_run_outcome_get_type(void) G_GNUC_CONST;
GType clawt_occurrence_status_get_type(void) G_GNUC_CONST;
GType clawt_guest_flavour_get_type(void) G_GNUC_CONST;
GType clawt_connector_auth_get_type(void) G_GNUC_CONST;
GType clawt_credential_placement_get_type(void) G_GNUC_CONST;
GType clawt_tool_directory_mode_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_APPLY_WRITES (clawt_apply_writes_get_type())
GType clawt_apply_writes_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_CHECKOUT_MODE (clawt_checkout_mode_get_type())
GType clawt_checkout_mode_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_CHECKOUT_IDENTITY (clawt_checkout_identity_get_type())
GType clawt_checkout_identity_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_TASK_PHASE (clawt_task_phase_get_type())
GType clawt_task_phase_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_BOARD_COLUMN (clawt_board_column_get_type())
GType clawt_board_column_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_AGENT_ACTIVITY (clawt_agent_activity_get_type())
GType clawt_agent_activity_get_type(void) G_GNUC_CONST;

#define CLAWT_TYPE_AGENT_STATE      (clawt_agent_state_get_type())
#define CLAWT_TYPE_AGENT_CAPS       (clawt_agent_caps_get_type())
#define CLAWT_TYPE_RUNTIME_TYPE     (clawt_runtime_type_get_type())
#define CLAWT_TYPE_RUNTIME_CONFINE  (clawt_runtime_confine_get_type())
#define CLAWT_TYPE_RUNTIME_NETWORK  (clawt_runtime_network_get_type())
#define CLAWT_TYPE_NET_ADDRESS_CLASS (clawt_net_address_class_get_type())
#define CLAWT_TYPE_STEER_POLICY     (clawt_steer_policy_get_type())
#define CLAWT_TYPE_CALL_SERVICE     (clawt_call_service_get_type())
#define CLAWT_TYPE_CALL_MODE        (clawt_call_mode_get_type())
#define CLAWT_TYPE_CALL_REALTIME_SERVICE (clawt_call_realtime_service_get_type())
#define CLAWT_TYPE_CALL_STATE       (clawt_call_state_get_type())
#define CLAWT_TYPE_REFUSED_DRAFTS   (clawt_refused_drafts_get_type())
#define CLAWT_TYPE_CROSSTALK_SUMMARY (clawt_crosstalk_summary_get_type())
#define CLAWT_TYPE_CROSSTALK_SUMMARY_TO (clawt_crosstalk_summary_to_get_type())
#define CLAWT_TYPE_TOOLS_LISTING (clawt_tools_listing_get_type())
#define CLAWT_TYPE_CROSSTALK_OUTCOME (clawt_crosstalk_outcome_get_type())
#define CLAWT_TYPE_TEAM_ROLE        (clawt_team_role_get_type())
#define CLAWT_TYPE_RESTART_POLICY   (clawt_restart_policy_get_type())
#define CLAWT_TYPE_BROKER_TYPE      (clawt_broker_type_get_type())
#define CLAWT_TYPE_BROKER_STATE     (clawt_broker_state_get_type())
#define CLAWT_TYPE_INBOX_WAKE       (clawt_inbox_wake_get_type())
#define CLAWT_TYPE_INBOX_VERDICT    (clawt_inbox_verdict_get_type())
#define CLAWT_TYPE_INBOX_STATE      (clawt_inbox_state_get_type())
#define CLAWT_TYPE_MAIL_SERVER_MODE (clawt_mail_server_mode_get_type())
#define CLAWT_TYPE_COMPUTER_TYPE    (clawt_computer_type_get_type())
#define CLAWT_TYPE_COMPUTER_STATE   (clawt_computer_state_get_type())
#define CLAWT_TYPE_VM_BACKEND       (clawt_vm_backend_get_type())
#define CLAWT_TYPE_CONFINE_MODE     (clawt_confine_mode_get_type())
#define CLAWT_TYPE_ACTION_CLASS     (clawt_action_class_get_type())
#define CLAWT_TYPE_POLICY_MODE      (clawt_policy_mode_get_type())
#define CLAWT_TYPE_REHEARSAL_DISPOSITION (clawt_rehearsal_disposition_get_type())
#define CLAWT_TYPE_DESKTOP_BACKEND  (clawt_desktop_backend_get_type())
#define CLAWT_TYPE_DISPLAY_BACKEND  (clawt_display_backend_get_type())
#define CLAWT_TYPE_INPUT_KIND       (clawt_input_kind_get_type())
#define CLAWT_TYPE_MOUNT_TYPE       (clawt_mount_type_get_type())
#define CLAWT_TYPE_MOUNT_MODE       (clawt_mount_mode_get_type())
#define CLAWT_TYPE_RELABEL          (clawt_relabel_get_type())
#define CLAWT_TYPE_COMPUTER_START   (clawt_computer_start_get_type())
#define CLAWT_TYPE_COMPUTER_SOCKET  (clawt_computer_socket_get_type())
#define CLAWT_TYPE_MAILBOX_STATE    (clawt_mailbox_state_get_type())
#define CLAWT_TYPE_PRIORITY         (clawt_priority_get_type())
#define CLAWT_TYPE_OVERFLOW_POLICY  (clawt_overflow_policy_get_type())
#define CLAWT_TYPE_TASK_STATE       (clawt_task_state_get_type())
#define CLAWT_TYPE_STALL_REASON     (clawt_stall_reason_get_type())
#define CLAWT_TYPE_HANDOFF_STATE    (clawt_handoff_state_get_type())
#define CLAWT_TYPE_SECRET_BACKEND   (clawt_secret_backend_get_type())
#define CLAWT_TYPE_LOG_LEVEL        (clawt_log_level_get_type())
#define CLAWT_TYPE_SCOPE (clawt_scope_get_type())
#define CLAWT_TYPE_INTEGRATION_KIND  (clawt_integration_kind_get_type())
#define CLAWT_TYPE_NOTIFY_BACKEND    (clawt_notify_backend_get_type())
#define CLAWT_TYPE_NOTIFY_EVENTS     (clawt_notify_events_get_type())
#define CLAWT_TYPE_SCHEDULE          (clawt_schedule_get_type())
#define CLAWT_TYPE_RUN_STATE         (clawt_run_state_get_type())
#define CLAWT_TYPE_RUN_OUTCOME       (clawt_run_outcome_get_type())
#define CLAWT_TYPE_OCCURRENCE_STATUS (clawt_occurrence_status_get_type())
#define CLAWT_TYPE_GUEST_FLAVOUR     (clawt_guest_flavour_get_type())
#define CLAWT_TYPE_CONNECTOR_AUTH    (clawt_connector_auth_get_type())
#define CLAWT_TYPE_CREDENTIAL_PLACEMENT \
    (clawt_credential_placement_get_type())
#define CLAWT_TYPE_TOOL_DIRECTORY_MODE \
    (clawt_tool_directory_mode_get_type())

/**
 * clawt_computer_type_count:
 *
 * How many kinds of computer an agent may be given.
 *
 * Both clients build their control by walking this rather than naming
 * the types. Five hand-written copies of that list is what existed
 * before -- four in the GTK client and one in the web one -- and it is
 * the same shape as the colour schemes, where a palette added to the
 * library was selectable in one client and absent from the other with
 * nothing to say so. A computer type sends no IPC frame of its own and
 * answers no slash command, so `make parity` could not see it either.
 *
 * Returns: the number of types
 */
guint clawt_computer_type_count(void);

/**
 * clawt_computer_type_nth:
 * @n: an index below clawt_computer_type_count()
 *
 * Returns: the type at @n, in the order a client should offer them --
 *   least capable first, so the list reads as an escalation
 */
ClawtComputerType clawt_computer_type_nth(guint n);

/**
 * clawt_computer_type_nth_nick:
 * @n: an index below clawt_computer_type_count()
 *
 * Returns: (transfer none): the stable spelling, as written to
 *   clawtilla.yaml
 */
const gchar *clawt_computer_type_nth_nick(guint n);

/**
 * clawt_computer_type_nth_label:
 * @n: an index below clawt_computer_type_count()
 *
 * What to show a person choosing one.
 *
 * Says what the type *gives away* rather than only what it is, because
 * that is the question somebody is actually answering when they pick
 * one from a list.
 *
 * Returns: (transfer none): the label, never %NULL
 */
const gchar *clawt_computer_type_nth_label(guint n);

/**
 * clawt_computer_type_takes_image:
 * @type: a #ClawtComputerType
 *
 * Whether a container image means anything for @type.
 *
 * Asked rather than branched on, because both clients decide the same
 * thing in five places between them -- whether to offer an image
 * chooser, whether to send an `image` field -- and a type added without
 * touching all five gets a form that quietly drops what somebody typed
 * into it.
 *
 * A VM is %FALSE: it takes a disk image, which is a different setting
 * with a different list behind it.
 *
 * Returns: %TRUE for the container-backed types
 */
gboolean clawt_computer_type_takes_image(ClawtComputerType type);

/**
 * clawt_computer_type_takes_mounts:
 * @type: a #ClawtComputerType
 *
 * Whether @type can be given shared folders.
 *
 * %FALSE for `none`, which has nothing to mount into, and for `host`
 * and `ssh`, where the mount list is the confinement allowlist rather
 * than a set of kernel mounts -- so a "Shared folders" editor there
 * would be editing something else under a name that does not fit.
 *
 * It is also what stops a fleet-wide default folder being contributed
 * to one of those two. A default names a directory on the machine the
 * daemon runs on, and adding it to an allowlist would quietly widen
 * what an agent may reach -- which for `ssh` would also be widening it
 * to a path that is not even on the same computer.
 *
 * Returns: %TRUE if mounts apply
 */
gboolean clawt_computer_type_takes_mounts(ClawtComputerType type);

/**
 * clawt_computer_type_has_machine:
 * @type: a #ClawtComputerType
 *
 * Whether @type has a machine of its own that can be started and
 * stopped independently of the agent.
 *
 * Asked rather than branched on, so a backend added later reaches every
 * surface that offers those verbs -- the right-click menu, the web
 * computer page, the daemon's own refusal -- without any of them being
 * edited. A type that is offered a Stop it cannot honour is the shape
 * of bug this tree keeps finding: a control that reports success and
 * does nothing.
 *
 * %FALSE for `none`, which has no machine at all; for `host`, whose
 * machine is the one clawtilla is running on; and for `ssh`, whose
 * machine is somebody's server that was already running. Stopping any
 * of those is not a thing to offer carefully; it is a thing not to
 * offer.
 *
 * Returns: %TRUE if there is something to start, stop and restart
 */
gboolean clawt_computer_type_has_machine(ClawtComputerType type);

/**
 * clawt_computer_type_delete_label:
 * @type: a #ClawtComputerType
 * @agent_id: the agent it belongs to
 *
 * The words a client offers when an agent is removed, for deleting its
 * machine as well: "Also delete its container, clawt-ada".  %NULL when
 * removing the agent leaves no machine behind -- `none`, `host` and
 * `ssh`, whose machine is not clawtilla's to delete, and `display`, whose
 * server is a process that ends with it.
 *
 * Returns: (transfer full) (nullable): the label, or %NULL to offer nothing
 */
gchar *clawt_computer_type_delete_label(ClawtComputerType  type,
                                        const gchar       *agent_id);

/**
 * ClawtComputerStart:
 * @CLAWT_COMPUTER_START_ON_AGENT_START: the machine comes up with the
 *   agent, before its first turn
 * @CLAWT_COMPUTER_START_ON_FIRST_USE: the machine comes up the first time
 *   the agent (or anybody) runs something in it
 *
 * When an agent's computer is started.
 *
 * The agent's own tools run on the host, so an agent whose turns never
 * reach clawtilla_computer_exec never needed the machine -- and a VM
 * booted for it spends a minute and gigabytes of memory on nothing.
 */
typedef enum {
    CLAWT_COMPUTER_START_ON_AGENT_START = 0,
    CLAWT_COMPUTER_START_ON_FIRST_USE
} ClawtComputerStart;

/**
 * ClawtComputerSocket:
 * @CLAWT_COMPUTER_SOCKET_NONE: programs in the machine cannot reach the
 *   daemon
 * @CLAWT_COMPUTER_SOCKET_READ: they can read what the agent may read, and
 *   change nothing
 *
 * What of the daemon a program in an agent's container can reach.
 *
 * Since: 0.110.4
 */
typedef enum {
    CLAWT_COMPUTER_SOCKET_NONE = 0,
    CLAWT_COMPUTER_SOCKET_READ
} ClawtComputerSocket;

/**
 * clawt_computer_start_count:
 *
 * Returns: how many start modes there are
 */
guint clawt_computer_start_count(void);

/**
 * clawt_computer_start_nth:
 * @n: an index below clawt_computer_start_count()
 *
 * Returns: the mode at @n, the default first
 */
ClawtComputerStart clawt_computer_start_nth(guint n);

/**
 * clawt_computer_start_nth_nick:
 * @n: an index below clawt_computer_start_count()
 *
 * Returns: (transfer none): the spelling used in clawtilla.yaml
 */
const gchar *clawt_computer_start_nth_nick(guint n);

/**
 * clawt_computer_start_nth_label:
 * @n: an index below clawt_computer_start_count()
 *
 * Returns: (transfer none): the wording for a person
 */
const gchar *clawt_computer_start_nth_label(guint n);

/**
 * clawt_computer_type_starts_lazily:
 * @type: a #ClawtComputerType
 *
 * Whether `computer.start: on_first_use` means anything for @type.
 *
 * %TRUE where starting costs something worth deferring: the three types
 * with a machine of their own, and `ssh`, whose start is a round trip
 * (and, with a wake command, possibly waking the machine). %FALSE for
 * `none`, which has nothing to start, and `host`, whose start is a local
 * check that should fail when the agent starts rather than a turn later.
 *
 * Returns: %TRUE if the start can wait for first use
 */
gboolean clawt_computer_type_starts_lazily(ClawtComputerType type);

/**
 * clawt_computer_type_shares_host_paths:
 * @type: a #ClawtComputerType
 *
 * Whether a directory on the machine the daemon runs on can be made to
 * appear inside @type.
 *
 * A separate question from clawt_computer_type_takes_mounts(), which
 * asks whether the *operator's* shared folders apply. This one asks
 * whether clawtilla can place its own -- the agent's workspace and the
 * shared exchange -- and the two differ exactly on `host`, where the
 * mount list is an allowlist but the workspace and the exchange are
 * already right there on the same filesystem.
 *
 * %FALSE only for `none`, which has nowhere to put them, and for `ssh`,
 * which is a different computer. Adding them there would promise an
 * agent a workspace at /mnt/clawtilla/workspace on a machine where
 * nothing of the sort exists, and clawtilla does not create directories
 * on a machine it does not own -- so the promise could never be made
 * good, only discovered to be false a turn later.
 *
 * Returns: %TRUE if clawtilla's own directories can be placed inside
 */
gboolean clawt_computer_type_shares_host_paths(ClawtComputerType type);

/**
 * clawt_computer_type_has_screen:
 * @type: a #ClawtComputerType
 *
 * Whether @type can be asked for a picture of a screen.
 *
 * The fourth predicate of this shape, and asked for exactly the reason
 * the first three are: a client that answered from a list of its own
 * would offer a Screen tab on a backend that has none, or fail to offer
 * one on a backend added later, with nothing to say which.
 *
 * %TRUE says the *type* has somewhere a screen could be. Whether this
 * particular agent has one is a second question -- `computer.desktop`
 * has to be enabled, and the compositor has to answer -- and it is
 * answered by whether the computer implements #ClawtObservable and by
 * what clawt_observable_start() says. A tab that appears and then
 * explains itself is much better than one that is silently absent,
 * which reads as the feature not existing.
 *
 * Returns: %TRUE if there might be a screen to watch
 */
gboolean clawt_computer_type_has_screen(ClawtComputerType type);

/**
 * clawt_enum_to_nick:
 * @enum_type: a registered enum #GType
 * @value: the value to name
 *
 * Returns the registered nickname for @value -- the spelling used in config
 * files and on the wire.
 *
 * Returns: (transfer none) (nullable): the nickname, or %NULL if @value is
 *   not a member of @enum_type
 */
const gchar *clawt_enum_to_nick(GType enum_type, gint value);

/**
 * clawt_enum_from_nick:
 * @enum_type: a registered enum #GType
 * @nick: a nickname to look up
 * @out_value: (out): return location for the value
 *
 * Looks up an enum value by nickname.  Used when reading config and wire
 * frames, so that a typo produces a clear "unknown value" rather than
 * silently selecting whatever happens to be zero.
 *
 * Returns: %TRUE if @nick names a member of @enum_type
 */
gboolean clawt_enum_from_nick(GType enum_type, const gchar *nick, gint *out_value);

/**
 * clawt_enum_nick_list:
 * @enum_type: a registered enum #GType
 *
 * Every nickname @enum_type has, as English prose: "none, host,
 * container, vm and distrobox".
 *
 * For the refusals that tell somebody what they were allowed to write.
 * Spelling that set out by hand is writing the enum a second time, and
 * the second copy stops being true silently: the unknown-computer-type
 * refusal had said "none, host, container and vm" since before
 * distrobox existed, so the one message whose entire job is to list the
 * types omitted one this build supports.
 *
 * Returns: (transfer full): a newly allocated string
 */
gchar *clawt_enum_nick_list(GType enum_type);

/**
 * clawt_flags_from_nick:
 * @flags_type: a registered flags #GType
 * @nick: one flag's nickname
 * @out_value: (out): the value
 *
 * The flags twin of clawt_enum_from_nick(), and it has to exist
 * separately: g_enum_get_value_by_nick() takes a #GEnumClass, so calling
 * it on a flags type is an assertion failure rather than a lookup that
 * returns nothing.
 *
 * That failure is quiet in the way that matters -- it left every notify
 * integration unable to parse its own event list, so nothing was ever
 * notified, while the "send a test" button worked perfectly because it
 * skips the list on purpose.
 *
 * Returns: %TRUE if @nick names a flag
 */
gboolean clawt_flags_from_nick(GType flags_type, const gchar *nick,
                               guint *out_value);

/**
 * clawt_flags_to_string:
 * @flags_type: a registered flags #GType
 * @value: the flags to describe
 *
 * Formats a flags value as a pipe-separated list of nicknames, for logs and
 * for the wire.  An empty value formats as "none" rather than "".
 *
 * Returns: (transfer full): a newly allocated string
 */
gchar *clawt_flags_to_string(GType flags_type, guint value);

/**
 * clawt_flags_list_nicks:
 * @flags_type: a registered flags #GType
 *
 * Every nickname the type carries, as prose: "a, b, c or d".
 *
 * For a refusal that has to tell somebody what they may write instead.
 * Every hand-written copy of an option's values in this tree has drifted
 * from the type it describes -- three key tables, two colour-scheme
 * lists, three integration key lists -- and one living inside the
 * sentence that tells a person what to type is the worst place for it
 * to, because the message is the only thing they will read.
 *
 * Returns: (transfer full): a newly allocated string
 */
gchar *clawt_flags_list_nicks(GType flags_type);

/**
 * ClawtMemoryScope:
 * @CLAWT_MEMORY_SCOPE_AGENT: the agent's own, and nobody else's by default
 * @CLAWT_MEMORY_SCOPE_TEAM: shared with the team the agent is on
 * @CLAWT_MEMORY_SCOPE_FLEET: shared with every agent
 *
 * Where a memory an agent forms is written.
 *
 * Reading fans out across every scope an agent is entitled to; this says
 * only where a new one lands.  Each scope is a separate database file, so
 * "may this agent read that" is answered by which file is opened rather
 * than by a condition in a query -- a permission that is structural
 * cannot be lost to a missing WHERE clause.
 */
typedef enum {
    CLAWT_MEMORY_SCOPE_AGENT = 0,
    CLAWT_MEMORY_SCOPE_TEAM,
    CLAWT_MEMORY_SCOPE_FLEET
} ClawtMemoryScope;

GType clawt_memory_scope_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_MEMORY_SCOPE (clawt_memory_scope_get_type())

/**
 * clawt_memory_scope_count:
 *
 * Returns: how many scopes there are
 */
guint clawt_memory_scope_count(void);

/**
 * clawt_memory_scope_nth:
 * @n: an index below clawt_memory_scope_count()
 *
 * Returns: the scope at @n, narrowest first
 */
ClawtMemoryScope clawt_memory_scope_nth(guint n);

/**
 * clawt_memory_scope_nth_nick:
 * @n: an index below clawt_memory_scope_count()
 *
 * Returns: (transfer none): the spelling used in clawtilla.yaml
 */
const gchar *clawt_memory_scope_nth_nick(guint n);

/**
 * clawt_memory_scope_nth_label:
 * @n: an index below clawt_memory_scope_count()
 *
 * Returns: (transfer none): the wording for a person
 */
const gchar *clawt_memory_scope_nth_label(guint n);

/**
 * ClawtStepKind:
 * @CLAWT_STEP_TEXT: prose the agent wrote partway through a turn
 * @CLAWT_STEP_THINKING: reasoning, which is explicitly not the answer
 * @CLAWT_STEP_TOOL: a tool it reached for, and whether that failed
 * @CLAWT_STEP_STATUS: the backend saying something about itself
 *
 * What one step of a running turn was.
 *
 * Like #ClawtSkillSource and for the same reason, this has no
 * `_count()`/`_nth()` family: nobody picks a step kind.  It is reported
 * by whatever produced the step, and the only consumers are the two
 * clients deciding how to draw it -- which they do through
 * clawt_turn_step_tone(), not by spelling these out.
 */
typedef enum {
    CLAWT_STEP_TEXT = 0,
    CLAWT_STEP_THINKING,
    CLAWT_STEP_TOOL,
    CLAWT_STEP_STATUS
} ClawtStepKind;

GType clawt_step_kind_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_STEP_KIND (clawt_step_kind_get_type())

/**
 * ClawtSkillSource:
 * @CLAWT_SKILL_SOURCE_USER: written here, by a person, in the library
 * @CLAWT_SKILL_SOURCE_IMPORTED: copied in from somewhere else
 * @CLAWT_SKILL_SOURCE_TAUGHT: synthesized from a recorded demonstration
 *
 * Where a skill's text came from, which is the first thing a reviewer
 * needs to know about it.
 *
 * Deliberately *not* offered as a choice, and so deliberately without a
 * `_count()`/`_nth()` family: nobody picks this, it is recorded by
 * whichever path created the skill.  A person selecting "imported" for a
 * file they wrote themselves would be making the provenance record lie,
 * and the provenance record is what the security posture rests on.
 */
typedef enum {
    CLAWT_SKILL_SOURCE_USER = 0,
    CLAWT_SKILL_SOURCE_IMPORTED,
    CLAWT_SKILL_SOURCE_TAUGHT
} ClawtSkillSource;

GType clawt_skill_source_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_SKILL_SOURCE (clawt_skill_source_get_type())

/**
 * ClawtTeachSource:
 * @CLAWT_TEACH_SOURCE_AGENT: an agent's own steps, while it worked
 * @CLAWT_TEACH_SOURCE_HOST_DEMO: a person demonstrating on the host's
 *   own desktop, through gowl
 * @CLAWT_TEACH_SOURCE_GUEST_DEMO: a person demonstrating inside an
 *   agent's VM, through gnome-desktop-mcp
 *
 * Where a recorded demonstration came from.
 *
 * Unlike #ClawtSkillSource this *is* a choice somebody makes -- "watch
 * me do it" and "watch the agent do it" are different requests -- so it
 * carries the walk-the-enumeration family both clients use rather than
 * each of them listing three strings.
 *
 * The distinction is not cosmetic.  An agent trace contains tool calls
 * and command lines clawtilla itself issued; a demonstration contains
 * every key a person pressed, which is credential material until
 * somebody has read it.  A reviewer has to be told which of the two is
 * in front of them.
 */
typedef enum {
    CLAWT_TEACH_SOURCE_AGENT = 0,
    CLAWT_TEACH_SOURCE_HOST_DEMO,
    CLAWT_TEACH_SOURCE_GUEST_DEMO
} ClawtTeachSource;

GType clawt_teach_source_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_TEACH_SOURCE (clawt_teach_source_get_type())

/**
 * clawt_teach_source_count:
 *
 * Returns: how many kinds of recorder there are
 */
guint clawt_teach_source_count(void);

/**
 * clawt_teach_source_nth:
 * @n: an index below clawt_teach_source_count()
 *
 * Returns: the source at @n, least invasive first
 */
ClawtTeachSource clawt_teach_source_nth(guint n);

/**
 * clawt_teach_source_nth_nick:
 * @n: an index below clawt_teach_source_count()
 *
 * Returns: (transfer none): the spelling used on the wire
 */
const gchar *clawt_teach_source_nth_nick(guint n);

/**
 * clawt_teach_source_nth_label:
 * @n: an index below clawt_teach_source_count()
 *
 * Returns: (transfer none): the wording for a person
 */
const gchar *clawt_teach_source_nth_label(guint n);

/**
 * ClawtTeachStepKind:
 * @CLAWT_TEACH_STEP_TOOL: an MCP tool call the agent made
 * @CLAWT_TEACH_STEP_EXEC: a command run on the agent's computer
 * @CLAWT_TEACH_STEP_DESKTOP: something the agent did to a screen
 * @CLAWT_TEACH_STEP_KEY: a key a person pressed
 * @CLAWT_TEACH_STEP_POINTER: a pointer press, release or move
 * @CLAWT_TEACH_STEP_SCROLL: a scroll
 * @CLAWT_TEACH_STEP_MARKER: capture stopped or resumed, and why
 * @CLAWT_TEACH_STEP_NOTE: something clawtilla itself recorded
 *
 * What one entry in a trace is.
 *
 * Not offered as a choice and so deliberately without a
 * `_count()`/`_nth()` family: nothing picks a step kind, it is whatever
 * the recorder saw.
 *
 * %CLAWT_TEACH_STEP_MARKER earns its place by being the opposite of a
 * step.  Both upstream recorders pause themselves for a password field
 * or a locked screen, and a trace that simply omitted those seconds
 * would read as somebody doing nothing -- so the gap is written down as
 * a step of its own, carrying the reason and no key material.
 */
typedef enum {
    CLAWT_TEACH_STEP_TOOL = 0,
    CLAWT_TEACH_STEP_EXEC,
    CLAWT_TEACH_STEP_DESKTOP,
    CLAWT_TEACH_STEP_KEY,
    CLAWT_TEACH_STEP_POINTER,
    CLAWT_TEACH_STEP_SCROLL,
    CLAWT_TEACH_STEP_MARKER,
    CLAWT_TEACH_STEP_NOTE
} ClawtTeachStepKind;

GType clawt_teach_step_kind_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_TEACH_STEP_KIND (clawt_teach_step_kind_get_type())

/**
 * ClawtTriggerProvider:
 * @CLAWT_TRIGGER_PROVIDER_GENERIC: a bearer token and nothing forge-shaped
 * @CLAWT_TRIGGER_PROVIDER_FORGEJO: Forgejo
 * @CLAWT_TRIGGER_PROVIDER_GITEA: Gitea
 * @CLAWT_TRIGGER_PROVIDER_GITHUB: GitHub
 * @CLAWT_TRIGGER_PROVIDER_GITLAB: GitLab
 * @CLAWT_TRIGGER_PROVIDER_VENTURE: VENTURE's own webhooks, signed or
 *   from its durable business-event lane
 *
 * Who is delivering an event, which decides how it is authenticated.
 *
 * The four forges genuinely disagree, and the disagreement is not
 * cosmetic.  Forgejo and Gitea sign the raw body with HMAC-SHA256 and
 * send the hex bare; GitHub sends the same digest behind a `sha256=`
 * prefix; GitLab signs nothing at all and sends the shared secret
 * verbatim in a header, which still has to be compared in constant time.
 *
 * Forgejo additionally sends GitHub- and Gitea-shaped headers for
 * compatibility, so sniffing cannot be the primary answer: it is a
 * fallback for a delivery nobody declared, and it may never widen what a
 * configured trigger accepts.
 *
 * VENTURE is not a forge but signs like one: an HMAC-SHA256 of the body
 * behind `sha256=` in `X-Venture-Signature`.  It is a provider of its
 * own rather than `generic` because its envelope -- `record`, `actor`,
 * and the business-event lane's stable `id` -- is what the placeholders
 * and the deduplication are built from.  Appended, so the stored
 * integer of every existing trigger keeps its meaning.
 */
typedef enum {
    CLAWT_TRIGGER_PROVIDER_GENERIC = 0,
    CLAWT_TRIGGER_PROVIDER_FORGEJO,
    CLAWT_TRIGGER_PROVIDER_GITEA,
    CLAWT_TRIGGER_PROVIDER_GITHUB,
    CLAWT_TRIGGER_PROVIDER_GITLAB,
    CLAWT_TRIGGER_PROVIDER_VENTURE
} ClawtTriggerProvider;

GType clawt_trigger_provider_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_TRIGGER_PROVIDER (clawt_trigger_provider_get_type())

/**
 * clawt_trigger_provider_count:
 *
 * Returns: how many providers are understood
 */
guint clawt_trigger_provider_count(void);

/**
 * clawt_trigger_provider_nth:
 * @n: an index below clawt_trigger_provider_count()
 *
 * Returns: the provider at @n
 */
ClawtTriggerProvider clawt_trigger_provider_nth(guint n);

/**
 * clawt_trigger_provider_nth_nick:
 * @n: an index below clawt_trigger_provider_count()
 *
 * Returns: (transfer none): the spelling used in clawtilla.yaml
 */
const gchar *clawt_trigger_provider_nth_nick(guint n);

/**
 * clawt_trigger_provider_nth_label:
 * @n: an index below clawt_trigger_provider_count()
 *
 * Returns: (transfer none): the wording for a person
 */
const gchar *clawt_trigger_provider_nth_label(guint n);

/**
 * ClawtTriggerMode:
 * @CLAWT_TRIGGER_MODE_RUN: a delivery runs the agent with the expanded
 *   instructions, as it always has
 * @CLAWT_TRIGGER_MODE_POST: a delivery is written into `triggers.room` as
 *   a system message and nothing runs
 *
 * What a delivery that passed every filter turns into.
 *
 * `post` exists because a large share of webhooks want to be *seen*, not
 * acted on -- a deploy finished, a monitor fired, a ticket moved -- and
 * running an agent so that it can say "a deploy finished" spends a turn
 * on reading the payload back.  A post spends nothing: the rendered event
 * lands in the room, is recorded, and wakes nobody.
 *
 * Appended in this order on purpose: %CLAWT_TRIGGER_MODE_RUN is 0, so a
 * trigger that never named a mode keeps the behaviour it had.
 */
typedef enum {
	CLAWT_TRIGGER_MODE_RUN = 0,
	CLAWT_TRIGGER_MODE_POST
} ClawtTriggerMode;

GType clawt_trigger_mode_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_TRIGGER_MODE (clawt_trigger_mode_get_type())

/**
 * clawt_trigger_mode_count:
 *
 * Returns: how many modes a trigger can be in
 */
guint clawt_trigger_mode_count(void);

/**
 * clawt_trigger_mode_nth:
 * @n: an index below clawt_trigger_mode_count()
 *
 * Returns: the mode at @n
 */
ClawtTriggerMode clawt_trigger_mode_nth(guint n);

/**
 * clawt_trigger_mode_nth_nick:
 * @n: an index below clawt_trigger_mode_count()
 *
 * Returns: (transfer none): the spelling used in clawtilla.yaml
 */
const gchar *clawt_trigger_mode_nth_nick(guint n);

/**
 * clawt_trigger_mode_nth_label:
 * @n: an index below clawt_trigger_mode_count()
 *
 * Returns: (transfer none): the wording for a person, as a choice
 */
const gchar *clawt_trigger_mode_nth_label(guint n);

/**
 * clawt_trigger_mode_nth_hint:
 * @n: an index below clawt_trigger_mode_count()
 *
 * One sentence saying what the choice costs, for the line under the
 * selector.  In the library so every client says the same thing about
 * which of the two spends a turn.
 *
 * Returns: (transfer none): the explanation
 */
const gchar *clawt_trigger_mode_nth_hint(guint n);

/**
 * ClawtSection:
 * @CLAWT_SECTION_CHAT: the transcript and composer
 * @CLAWT_SECTION_AGENT: what this agent is, and what is queued for it
 * @CLAWT_SECTION_COMPUTER: the machine it acts on
 * @CLAWT_SECTION_AUTOMATION: work that starts without a person
 * @CLAWT_SECTION_WORK: work in flight, and what it is waiting on
 * @CLAWT_SECTION_LIBRARY: what the fleet knows how to do, and remembers
 *
 * The six groups the pages are drawn in.
 *
 * There are eleven pages and a header bar is not eleven buttons wide:
 * below about 1500 logical pixels the GTK client's switcher was simply
 * clipped, with no ellipsis and nothing in the log -- so the pages a
 * person could reach depended on the monitor.  Grouping them costs one
 * click and makes the row six wide.
 *
 * In the library rather than in each client for the same reason
 * #ClawtComputerView is: both clients draw this row, and a grouping
 * spelled out twice is a grouping that drifts -- which here would mean a
 * page filed under Work in the window and under Library in a browser,
 * with nothing to say so.  `make parity` checks that both walk it.
 */
typedef enum {
    CLAWT_SECTION_CHAT = 0,
    CLAWT_SECTION_AGENT,
    CLAWT_SECTION_COMPUTER,
    CLAWT_SECTION_AUTOMATION,
    CLAWT_SECTION_WORK,
    CLAWT_SECTION_LIBRARY
} ClawtSection;

/**
 * ClawtGrokJobState:
 * @CLAWT_GROK_JOB_SENT: written down, the POST not yet answered
 * @CLAWT_GROK_JOB_ACCEPTED: Grok started a run; nothing heard from it yet
 * @CLAWT_GROK_JOB_WORKING: the bot has reported progress
 * @CLAWT_GROK_JOB_DONE: the bot reported a result
 * @CLAWT_GROK_JOB_FAILED: the bot said it could not, or the POST failed
 * @CLAWT_GROK_JOB_NEEDS_INPUT: the bot stopped with a question
 * @CLAWT_GROK_JOB_EXPIRED: nothing came back before the deadline
 * @CLAWT_GROK_JOB_REFUSED: Grok would not start a run at all
 *
 * Where one piece of work handed to a Grok bot stands.
 *
 * The first three are open; the rest are settled and nothing moves a job
 * out of them.  The list is walked, never written out, by everything
 * that needs it -- the store's SQL included -- through
 * clawt_grok_job_state_count() and clawt_grok_job_state_nth(); the
 * classifications are in src/integration/clawt-grok.c, each a switch
 * with no `default:`.
 *
 * Since 0.10.0.
 */
typedef enum {
    CLAWT_GROK_JOB_SENT = 0,
    CLAWT_GROK_JOB_ACCEPTED,
    CLAWT_GROK_JOB_WORKING,
    CLAWT_GROK_JOB_DONE,
    CLAWT_GROK_JOB_FAILED,
    CLAWT_GROK_JOB_NEEDS_INPUT,
    CLAWT_GROK_JOB_EXPIRED,
    CLAWT_GROK_JOB_REFUSED
} ClawtGrokJobState;

GType clawt_grok_job_state_get_type(void) G_GNUC_CONST;

/**
 * ClawtPointTarget:
 * @CLAWT_POINT_TARGET_WINDOW: a window as a whole (also what is
 *   recorded when nothing finer could be told)
 * @CLAWT_POINT_TARGET_FIELD: a text field, with no selection in it
 * @CLAWT_POINT_TARGET_SELECTION: text the user had selected
 * @CLAWT_POINT_TARGET_REGION: a region of the screen the user picked,
 *   with no window behind it (the Screenshot portal's interactive pick)
 * @CLAWT_POINT_TARGET_ELEMENT: an accessibility element under the
 *   pointer (a button, a cell, a link)
 *
 * What kind of thing a Point and Chat capture found under the pointer
 * (docs/point.org).  Nicks: `window`, `field`, `selection`, `region`,
 * `element`.
 *
 * Since: 0.90.0
 */
typedef enum {
    CLAWT_POINT_TARGET_WINDOW = 0,
    CLAWT_POINT_TARGET_FIELD,
    CLAWT_POINT_TARGET_SELECTION,
    CLAWT_POINT_TARGET_REGION,
    CLAWT_POINT_TARGET_ELEMENT
} ClawtPointTarget;

#define CLAWT_TYPE_POINT_TARGET (clawt_point_target_get_type())
GType clawt_point_target_get_type(void) G_GNUC_CONST;

/**
 * ClawtPointBackend:
 * @CLAWT_POINT_BACKEND_NONE: nothing was captured (a context built by
 *   hand, or text alone)
 * @CLAWT_POINT_BACKEND_GOWL: gowl's IPC socket: the exact window under
 *   the pointer, its picture and its field's selection
 * @CLAWT_POINT_BACKEND_PORTAL: the ScreenCast portal for the picture
 *   and the pointer, the accessibility bus for the focused application
 *   and its selection
 * @CLAWT_POINT_BACKEND_PICK: the Screenshot portal's interactive pick:
 *   a region the user chose, nothing else known
 *
 * Which capture backend saw a Point and Chat context.  Nicks: `none`,
 * `gowl`, `portal`, `pick`.
 *
 * Since: 0.90.0
 */
typedef enum {
    CLAWT_POINT_BACKEND_NONE = 0,
    CLAWT_POINT_BACKEND_GOWL,
    CLAWT_POINT_BACKEND_PORTAL,
    CLAWT_POINT_BACKEND_PICK
} ClawtPointBackend;

#define CLAWT_TYPE_POINT_BACKEND (clawt_point_backend_get_type())
GType clawt_point_backend_get_type(void) G_GNUC_CONST;

/**
 * ClawtPointMode:
 * @CLAWT_POINT_MODE_ASK: an ordinary question (Enter): the answer
 *   streams back into the bubble
 * @CLAWT_POINT_MODE_WORK: a work item (Ctrl+Enter): the same message
 *   with the work-item instruction in front, so the agent logs it and
 *   does not start it
 *
 * What a Point and Chat send is for.  Nicks: `ask`, `work`.
 *
 * Since: 0.90.0
 */
typedef enum {
    CLAWT_POINT_MODE_ASK = 0,
    CLAWT_POINT_MODE_WORK
} ClawtPointMode;

#define CLAWT_TYPE_POINT_MODE (clawt_point_mode_get_type())
GType clawt_point_mode_get_type(void) G_GNUC_CONST;

/**
 * ClawtPointMarkKind:
 * @CLAWT_POINT_MARK_POINTER: the ring the capture puts where the
 *   pointer was; one point, its centre
 * @CLAWT_POINT_MARK_PEN: a freehand line the user drew; any number of
 *   points
 * @CLAWT_POINT_MARK_ARROW: an arrow from its first point to its last
 * @CLAWT_POINT_MARK_BOX: a rectangle with two opposite corners
 *
 * One mark drawn on a Point and Chat picture (#ClawtPointMarkup,
 * docs/point.org).  Nicks: `pointer`, `pen`, `arrow`, `box`.
 *
 * Since: 0.91.0
 */
typedef enum {
    CLAWT_POINT_MARK_POINTER = 0,
    CLAWT_POINT_MARK_PEN,
    CLAWT_POINT_MARK_ARROW,
    CLAWT_POINT_MARK_BOX
} ClawtPointMarkKind;

#define CLAWT_TYPE_POINT_MARK_KIND (clawt_point_mark_kind_get_type())
GType clawt_point_mark_kind_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_GROK_JOB_STATE (clawt_grok_job_state_get_type())

/**
 * clawt_grok_job_state_count:
 *
 * Returns: how many job states there are
 */
guint clawt_grok_job_state_count(void);

/**
 * clawt_grok_job_state_nth:
 * @n: an index below clawt_grok_job_state_count()
 *
 * Returns: the state at @n
 */
ClawtGrokJobState clawt_grok_job_state_nth(guint n);

/**
 * clawt_grok_job_state_nth_nick:
 * @n: an index below clawt_grok_job_state_count()
 *
 * Returns: (transfer none): the nickname, as the wire spells it
 */
const gchar *clawt_grok_job_state_nth_nick(guint n);

/**
 * clawt_grok_job_state_label:
 * @state: a #ClawtGrokJobState
 *
 * Returns: (transfer none): the state in words for a badge
 */
const gchar *clawt_grok_job_state_label(ClawtGrokJobState state);

/**
 * ClawtPage:
 * @CLAWT_PAGE_CHAT: the transcript and composer
 * @CLAWT_PAGE_AGENT: the inspector
 * @CLAWT_PAGE_MAILBOX: the queue and its dead letters
 * @CLAWT_PAGE_COMPUTER: shell, screen, mounts, exchange
 * @CLAWT_PAGE_ROUTINES: work on a schedule
 * @CLAWT_PAGE_TRIGGERS: work started by an event elsewhere
 * @CLAWT_PAGE_TASKS: delegated work
 * @CLAWT_PAGE_DECISIONS: what is waiting on a person
 * @CLAWT_PAGE_FLOW: what the agents are saying to each other
 * @CLAWT_PAGE_ACTIVITY: every turn running across the fleet, to stop or steer
 * @CLAWT_PAGE_SKILLS: the fleet's procedures, and who carries them
 * @CLAWT_PAGE_MEMORY: recall, and the operator profile
 * @CLAWT_PAGE_FLEET: what each agent costs and which are idle (since 0.8.0)
 * @CLAWT_PAGE_GROK: the Grok bots the fleet hands work to, and every job
 *   sent to one (since 0.10.0)
 * @CLAWT_PAGE_OFFICE: the office -- who is where, and with OFFICE=1 the
 *   office drawn (since 0.56.0)
 * @CLAWT_PAGE_SCHEDULE: routines across a day, a week and a month, and
 *   the next runs (since 0.78.0)
 * @CLAWT_PAGE_REHEARSALS: work run against throwaway copies, and what it
 *   would have done (since 0.82.0, VENTURE #148)
 * @CLAWT_PAGE_SPEND: what the fleet spent, charted by tag, agent, model
 *   and origin over a period, with a trend over days (since 0.86.0)
 *
 * Every page either client can show, in the order they are drawn.
 *
 * A page belongs to exactly one #ClawtSection, and the sections are
 * contiguous in this order -- so the group a page is in can be read off
 * the table rather than decided by whoever draws it.
 */
typedef enum {
    CLAWT_PAGE_CHAT = 0,
    CLAWT_PAGE_AGENT,
    CLAWT_PAGE_MAILBOX,
    CLAWT_PAGE_COMPUTER,
    CLAWT_PAGE_ROUTINES,
    CLAWT_PAGE_TRIGGERS,
    CLAWT_PAGE_TASKS,
    CLAWT_PAGE_DECISIONS,
    CLAWT_PAGE_FLOW,
    CLAWT_PAGE_ACTIVITY,
    CLAWT_PAGE_SKILLS,
    CLAWT_PAGE_MEMORY,
    CLAWT_PAGE_FLEET,
    CLAWT_PAGE_GROK,
    CLAWT_PAGE_OFFICE,
    CLAWT_PAGE_SCHEDULE,
    CLAWT_PAGE_REHEARSALS,
    CLAWT_PAGE_SPEND
} ClawtPage;

/**
 * clawt_section_count:
 *
 * Returns: how many groups the pages are drawn in
 */
guint clawt_section_count(void);

/**
 * clawt_section_nth:
 * @n: an index below clawt_section_count()
 *
 * The @n'th section is the one whose enumeration value is @n: the table
 * is in enumeration order, and tests/test-sections.c pins that, so a
 * client may index an array of its own by the value it holds.
 *
 * Returns: the section at @n
 */
ClawtSection clawt_section_nth(guint n);

/**
 * clawt_section_nth_nick:
 * @n: an index below clawt_section_count()
 *
 * Returns: (transfer none): the nickname
 */
const gchar *clawt_section_nth_nick(guint n);

/**
 * clawt_section_nth_label:
 * @n: an index below clawt_section_count()
 *
 * Returns: (transfer none): what to put on the tab
 */
const gchar *clawt_section_nth_label(guint n);

/**
 * clawt_section_nick:
 * @section: a #ClawtSection
 *
 * The spelling used as a widget name, so a client need not know that
 * the table is in enumeration order to look one up.
 *
 * Returns: (transfer none): the nickname
 */
const gchar *clawt_section_nick(ClawtSection section);

/**
 * clawt_section_label:
 * @section: a #ClawtSection
 *
 * Returns: (transfer none): what to put on the tab
 */
const gchar *clawt_section_label(ClawtSection section);

/**
 * clawt_section_from_nick:
 * @nick: (nullable): a section's nickname
 *
 * An unknown name is %CLAWT_SECTION_CHAT rather than an error, matching
 * clawt_page_from_nick(): this arrives from a widget name or a saved
 * setting, and the conversation is where somebody wants to land.
 *
 * Returns: the section
 */
ClawtSection clawt_section_from_nick(const gchar *nick);

/**
 * clawt_section_page_count:
 * @section: a #ClawtSection
 *
 * How many pages @section holds.  One means the section *is* the page
 * and no second row of tabs should be drawn for it -- ask this rather
 * than listing which sections have children, which is the list that
 * would go stale when a page moves.
 *
 * Returns: the count, or 0 for a section that is not one
 */
guint clawt_section_page_count(ClawtSection section);

/**
 * clawt_section_page_nth:
 * @section: a #ClawtSection
 * @n: an index below clawt_section_page_count()
 *
 * Returns: the @n'th page of @section
 */
ClawtPage clawt_section_page_nth(ClawtSection section, guint n);

/**
 * clawt_section_default_page:
 * @section: a #ClawtSection
 *
 * What a click on @section's own tab should land on: its first page.
 *
 * Returns: the page
 */
ClawtPage clawt_section_default_page(ClawtSection section);

/**
 * clawt_page_count:
 *
 * How many pages there are, across every section.
 *
 * Deliberately without a `clawt_page_nth()` beside it, which would make
 * this a *choice* enumeration -- and it is not one.  Nothing offers a
 * person a flat list of eleven pages; a page is reached through its
 * section, so what a client walks is clawt_section_count() and then
 * clawt_section_page_count().  This is here so a client can size an
 * array that it indexes by the #ClawtPage it is holding, which
 * tests/test-sections.c pins by asserting every value is below it.
 *
 * Returns: how many pages there are, across every section
 */
guint clawt_page_count(void);

/**
 * clawt_page_nick:
 * @page: a #ClawtPage
 *
 * The spelling that appears in a URL and as a widget name, so a link to
 * a page survives being pasted to somebody else.
 *
 * Returns: (transfer none): the nickname
 */
const gchar *clawt_page_nick(ClawtPage page);

/**
 * clawt_page_label:
 * @page: a #ClawtPage
 *
 * What to put on the tab.  Not always the section's own label: the
 * inspector is "Agent" as a group and "Overview" as one page of it,
 * because "Agent > Agent" reads as a mistake.
 *
 * Returns: (transfer none): the label
 */
const gchar *clawt_page_label(ClawtPage page);

/**
 * clawt_page_section:
 * @page: a #ClawtPage
 *
 * Returns: the section @page is drawn under
 */
ClawtSection clawt_page_section(ClawtPage page);

/**
 * clawt_page_from_nick:
 * @nick: (nullable): a spelling from a URL or a widget name
 *
 * An unknown name is %CLAWT_PAGE_CHAT rather than an error: this arrives
 * from a path somebody typed, and the conversation is the page every
 * agent has.
 *
 * Returns: the page
 */
ClawtPage clawt_page_from_nick(const gchar *nick);

/**
 * ClawtPointScope:
 * @CLAWT_POINT_SCOPE_POINTER: around the pointer, cropped (Point and
 *   Chat's own capture)
 * @CLAWT_POINT_SCOPE_FOCUSED: the focused window as a whole
 * @CLAWT_POINT_SCOPE_WINDOW: one window named by its id (gowl only)
 * @CLAWT_POINT_SCOPE_SCREEN: a whole monitor
 *
 * How much of the screen a capture takes.  Point and Chat uses
 * %CLAWT_POINT_SCOPE_POINTER; remote view's `view_screenshot` lets the
 * agent choose (docs/remote-view.org).  Nicks: `pointer`, `focused`,
 * `window`, `screen`.
 *
 * Since: 0.93.0
 */
typedef enum {
    CLAWT_POINT_SCOPE_POINTER = 0,
    CLAWT_POINT_SCOPE_FOCUSED,
    CLAWT_POINT_SCOPE_WINDOW,
    CLAWT_POINT_SCOPE_SCREEN
} ClawtPointScope;

#define CLAWT_TYPE_POINT_SCOPE (clawt_point_scope_get_type())
GType clawt_point_scope_get_type(void) G_GNUC_CONST;

/**
 * ClawtViewClass:
 * @CLAWT_VIEW_CLASS_OBSERVE: only looks: a picture, a listing, text
 * @CLAWT_VIEW_CLASS_DRIVE: acts on the operator's machine: input,
 *   launching, evaluating code, changing configuration -- and any tool
 *   the table does not know
 *
 * What a remote-view tool does, decided by the daemon from one table
 * (clawt_view_tool_class()).  A drive tool is refused unless the lease
 * allows driving.  Nicks: `observe`, `drive`.
 *
 * Since: 0.93.0
 */
typedef enum {
    CLAWT_VIEW_CLASS_OBSERVE = 0,
    CLAWT_VIEW_CLASS_DRIVE
} ClawtViewClass;

#define CLAWT_TYPE_VIEW_CLASS (clawt_view_class_get_type())
GType clawt_view_class_get_type(void) G_GNUC_CONST;

/**
 * ClawtViewTone:
 * @CLAWT_VIEW_TONE_OFF: no remote view in this room
 * @CLAWT_VIEW_TONE_OBSERVE: the room's agent may see the operator's
 *   screen
 * @CLAWT_VIEW_TONE_DRIVE: the room's agent may also act on it
 *
 * How a client draws a room's remote-view state: one colour per tone,
 * chosen by the library so every client agrees.  Nicks: `off`,
 * `observe`, `drive`.
 *
 * Since: 0.93.0
 */
typedef enum {
    CLAWT_VIEW_TONE_OFF = 0,
    CLAWT_VIEW_TONE_OBSERVE,
    CLAWT_VIEW_TONE_DRIVE
} ClawtViewTone;

#define CLAWT_TYPE_VIEW_TONE (clawt_view_tone_get_type())
GType clawt_view_tone_get_type(void) G_GNUC_CONST;

G_END_DECLS
