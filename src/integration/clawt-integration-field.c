/*
 * clawt-integration-field.c - What to ask somebody adding an integration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Both clients rendered configuration keys straight at people.  The web
 * editor labelled its inputs `imap_host`, `smtp_port`, `access_token`
 * and `user_id`, with the schema's whole documentation paragraph as the
 * placeholder; the GTK notify editor drew every backend's fields at
 * once, so choosing "Desktop notification" still asked for a Matrix
 * homeserver and a room.
 *
 * Neither is a mistake in any one place.  They are what a form looks
 * like when it is generated from a data model instead of written for the
 * person filling it in, and the fix is to write down the missing half:
 * what each thing is called, what it is for, what a real one looks like,
 * and when it applies at all.
 */

#include "clawt-integration-field.h"
#include "clawt-error.h"
#include "clawt-util.h"
#include "config/clawt-config-schema.h"
#include "integration/clawt-notify.h"
#include "ipc/clawt-ipc-proto.h"

#include <string.h>

/* ── Choices ─────────────────────────────────────────────────────── */

/*
 * The spellings are ClawtApplyWrites' nicks, shown from most careful to
 * least -- not the enum's order, which only ever grows at the end.
 */
static const gchar *const apply_writes_levels[] = {
    "off", "low_risk", "all", NULL
};

static const gchar *const apply_writes_labels[] = {
    "Ask first",
    "Apply ordinary writes; ask for money, people, access and deletes",
    "Apply at once", NULL
};

static const gchar *const notify_backends[] = {
    "desktop", "ntfy", "gotify", "matrix", "command", "apprise", NULL
};

static const gchar *const notify_backend_labels[] = {
    "Desktop notification", "ntfy", "Gotify", "A Matrix room",
    "Run a command", "Apprise (Telegram, Signal, email and 100 more)", NULL
};

static const gchar *const notify_priorities[] = {
    "low", "normal", "high", "urgent", NULL
};

static const gchar *const notify_priority_labels[] = {
    "Low", "Normal", "High", "Urgent", NULL
};

static const gchar *const notify_events[] = {
    "question", "error", "call", "done", "routine", "update", "budget", NULL
};

static const gchar *const notify_event_labels[] = {
    "An agent is blocked on you",
    "An agent broke",
    "An agent is calling you",
    "A task finished",
    "A routine failed to run",
    "A newer clawtilla exists",
    "A daily spending cap refused work",
    NULL
};

/*
 * ClawtInboxWake's nicks, in the order a person would weigh them.
 * tests/test-integration-field.c walks the enum and fails when one is
 * missing here, so a mode added later cannot be unreachable from a form.
 */
static const gchar *const inbox_wake_modes[] = {
    "off", "delayed", "immediate", NULL
};

static const gchar *const inbox_wake_labels[] = {
    "Never -- the agent checks its mail when it chooses to",
    "When a message is still unread after a while",
    "As soon as each message arrives",
    NULL
};

/*
 * The Matrix channel's end-to-end encryption choices (VENTURE #475): the
 * values libreclaw's matrix-glib channel accepts.  A choice's default is
 * its first value, so the trust keys start at clawtilla's defaults
 * (CLAWT_MATRIX_ENCRYPTION_SHARE_DEFAULT, strict since 0.96.0, VENTURE
 * #806; CLAWT_MATRIX_ENCRYPTION_ACCEPT_DEFAULT, decision e21e4fd3).
 * clawt_integration_matrix_check() refuses anything else, as libreclaw
 * does: a typo is never read as a wider setting.
 */
static const gchar *const matrix_backends[] = {
    "libsoup", "matrix-glib", NULL
};

static const gchar *const matrix_backend_labels[] = {
    "libsoup -- plain rooms only",
    "matrix-glib -- also reads and writes encrypted rooms",
    NULL
};

static const gchar *const matrix_share_modes[] = {
    "verified", "cross_signed", "all", NULL
};

static const gchar *const matrix_share_labels[] = {
    "Only devices the agent verified (strict)",
    "Devices the agent verified, and those their owner cross-signed",
    "Every device that is not blocked",
    NULL
};

static const gchar *const matrix_accept_modes[] = {
    "unverified", "verified", NULL
};

static const gchar *const matrix_accept_labels[] = {
    "Everyone; unverified devices are answered but never get commands",
    "Only verified devices (strict)",
    NULL
};

static const gchar *const agentmail_regions[] = {
    "us", "eu", NULL
};

static const gchar *const agentmail_region_labels[] = {
    "United States (agentmail.to)", "Europe (agentmail.eu)", NULL
};

/* ── The fields ──────────────────────────────────────────────────── */

/*
 * Ordered as somebody fills them in, not as the schema declares them.
 *
 * The schema's order is the generated config file's order and is
 * load-bearing there for a different reason -- a section inserted
 * mid-way reopens the previous one.  Here the only thing that matters is
 * that the question you can answer comes before the one that depends on
 * it, which is why `backend` is first among notify's.
 */
static const ClawtIntegrationField fields[] = {

    /* ── matrix ──────────────────────────────────────────────────── */

    { "matrix", "homeserver", "Homeserver",
      "The server the bot's account lives on.",
      "https://matrix.example.org",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, TRUE },

    { "matrix", "user_id", "User ID",
      "The bot's own account, not yours -- two agents on one login "
      "answer as the same person.",
      "@bot:example.org",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, TRUE },

    { "matrix", "access_token", "Access token",
      "A reference -- env:NAME, file:PATH or command:... -- never the "
      "token itself. Sign in below and clawtilla mints one and writes "
      "the path here for you.",
      "file:~/.clawtilla/secrets/matrix.token",
      CLAWT_FIELD_SECRET, NULL, NULL, NULL, NULL, TRUE },

    { "matrix", "rooms", "Rooms",
      "Which rooms it listens in. Empty means every room it has been "
      "invited to.",
      "!abc:example.org, !def:example.org",
      CLAWT_FIELD_LIST, NULL, NULL, NULL, NULL, FALSE },

    { "matrix", "require_mention", "Only when mentioned",
      "Otherwise it answers everything said in those rooms.",
      NULL,
      CLAWT_FIELD_BOOLEAN, NULL, NULL, NULL, NULL, FALSE },

    /*
     * End-to-end encryption (VENTURE #475).  Only the libreclaw
     * executable built with `make MATRIX_GLIB=1` has it, so an embedded
     * agent with any of it on is refused when its config is rendered.
     */
    { "matrix", "encryption", "Encrypted rooms",
      "Read and write end-to-end encrypted rooms. Needs a libreclaw built "
      "with make MATRIX_GLIB=1 and runtime.type: process.",
      NULL,
      CLAWT_FIELD_BOOLEAN, NULL, NULL, NULL, NULL, FALSE },

    { "matrix", "encryption_share", "Share room keys with",
      "With encrypted rooms: who can read what the agent says there.",
      NULL,
      CLAWT_FIELD_CHOICE, matrix_share_modes, matrix_share_labels,
      NULL, NULL, FALSE },

    { "matrix", "encryption_accept", "Read messages from",
      "With encrypted rooms: unverified devices are answered but never "
      "get commands; choose verified for strict.",
      NULL,
      CLAWT_FIELD_CHOICE, matrix_accept_modes, matrix_accept_labels,
      NULL, NULL, FALSE },

    /*
     * libsoup stays the first choice, so it is what an integration with
     * no `backend` written resolves to -- libreclaw's default, and what
     * every integration made before 0.94.0 runs on.  A *new* one starts
     * on matrix-glib through initial_values[] below, which the daemon
     * writes at integration.add (VENTURE #717).
     */
    { "matrix", "backend", "Channel",
      "Which implementation. New integrations use matrix-glib; one with "
      "none set is on libsoup. Encrypted rooms always use matrix-glib.",
      NULL,
      CLAWT_FIELD_CHOICE, matrix_backends, matrix_backend_labels,
      NULL, NULL, FALSE },

    { "matrix", "device_id", "Device ID",
      "The device the access token belongs to. Normally found by asking "
      "the server; set it only if that is wrong.",
      "ABCDEFGHIJ",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    /*
     * libreclaw 0.44.0 (VENTURE #723): an answer to a message written in
     * a thread goes into the thread; this says whether the thread is
     * also a conversation of its own.  matrix-glib only, so it is asked
     * only there.
     */
    { "matrix", "thread_sessions", "A thread is its own conversation",
      "Off, a thread shares its room's conversation and only the answer "
      "goes into the thread. On, each thread is a separate session.",
      NULL,
      CLAWT_FIELD_BOOLEAN, NULL, NULL, "backend", "matrix-glib", FALSE },

    /*
     * VENTURE #735: the agent acting in Matrix on its own account.  Only
     * matrix-glib has the tools, so only there is it asked.
     */
    { "matrix", "tools_enabled", "Matrix tools",
      "Let the agent send, list rooms, read history, react, and move "
      "files in Matrix when asked -- not only answer the message in front "
      "of it.",
      NULL,
      CLAWT_FIELD_BOOLEAN, NULL, NULL, "backend", "matrix-glib", FALSE },

    { "matrix", "tools_targets", "Also reachable by the tools",
      "Rooms, aliases or user ids beyond the rooms above. The user ids "
      "the agent accepts invites from (accept_invites_from) are "
      "reachable already, by user id.",
      "@you:example.org, !other:example.org",
      CLAWT_FIELD_LIST, NULL, NULL, "backend", "matrix-glib", FALSE },

    /* ── libresearch ──────────────────────────────────────────────── */

    { "libresearch", "url", "Server",
      "Where libresearchd answers. Its own default is local.",
      "http://127.0.0.1:8087",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, TRUE },

    { "libresearch", "token", "Token",
      "Only when the server sets api.require_token. A reference -- "
      "env:NAME, file:PATH or command:... -- never the token itself.",
      "file:~/.clawtilla/secrets/libresearch.token",
      CLAWT_FIELD_SECRET, NULL, NULL, NULL, NULL, FALSE },

    /* ── meshy ─────────────────────────────────────────────────── */

    { "meshy", "token", "API key",
      "From meshy.ai, Settings, API (msy_...). A reference -- "
      "env:NAME, file:PATH or command:... -- never the key itself. A paid "
      "plan is needed to make one.",
      "file:~/.clawtilla/secrets/meshy.key",
      CLAWT_FIELD_SECRET, NULL, NULL, NULL, NULL, TRUE },

    { "meshy", "url", "Server",
      "Leave empty for Meshy itself. Set only for a proxy or a test server.",
      "https://api.meshy.ai",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    /* ── pixellab ──────────────────────────────────────────────────── */

    { "pixellab", "token", "API token",
      "From pixellab.ai, Account, API. A reference -- env:NAME, file:PATH "
      "or command:... -- never the token itself.",
      "file:~/.clawtilla/secrets/pixellab.key",
      CLAWT_FIELD_SECRET, NULL, NULL, NULL, NULL, TRUE },

    { "pixellab", "url", "Server",
      "Leave empty for PixelLab itself. Set only for a proxy or a test "
      "server.",
      "https://api.pixellab.ai/v2",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    /* ── agentmail ──────────────────────────────────────────────── */

    { "agentmail", "address", "Address",
      "The inbox's address, which is also its id on AgentMail. "
      "clawtilla inbox provision makes the inbox and fills this in.",
      "scout@agentmail.to",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, TRUE },

    { "agentmail", "token", "Inbox key",
      "A key scoped to this inbox (am_...), which provisioning makes. A "
      "reference -- env:NAME, file:PATH or command:... -- never the key "
      "itself.",
      "file:~/.clawtilla/secrets/inbox/scout-signups/key",
      CLAWT_FIELD_SECRET, NULL, NULL, NULL, NULL, TRUE },

    { "agentmail", "account", "Label",
      "What this inbox is called when an agent has more than one -- "
      "work, signups. Empty is the integration's name.",
      "signups",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    { "agentmail", "wake", "Start a turn for new mail",
      "Off, the agent reads its inbox when it decides to -- polling for "
      "a sign-up's activation mail, say -- and nothing else happens.",
      NULL,
      CLAWT_FIELD_CHOICE, inbox_wake_modes, inbox_wake_labels,
      NULL, NULL, FALSE },

    { "agentmail", "wake_delay_minutes", "After this many minutes unread",
      "Mail the agent reads before then -- its own or anybody's reading "
      "-- never starts a turn.",
      "10",
      CLAWT_FIELD_INT, NULL, NULL, "wake", "delayed", FALSE },

    { "agentmail", "priority_senders", "Always wake at once for",
      "Addresses, @domains or globs. These wake the agent even when new "
      "mail otherwise does not. The From line can be forged, so this is "
      "a fast lane, not a permission.",
      "boss@example.com, @alerts.example.org",
      CLAWT_FIELD_LIST, NULL, NULL, NULL, NULL, FALSE },

    { "agentmail", "ignore_senders", "Never wake for",
      "Newsletters, receipts, notifications: still in the inbox, never a "
      "turn.",
      "noreply@*, @news.example.com",
      CLAWT_FIELD_LIST, NULL, NULL, NULL, NULL, FALSE },

    { "agentmail", "max_wakes_per_hour", "At most this many turns an hour",
      "Anybody with the address can write to it. Past this, mail waits "
      "and arrives as one notice. 0 means no limit.",
      "6",
      CLAWT_FIELD_INT, NULL, NULL, NULL, NULL, FALSE },

    { "agentmail", "region", "Region",
      NULL, NULL,
      CLAWT_FIELD_CHOICE, agentmail_regions, agentmail_region_labels,
      NULL, NULL, FALSE },

    { "agentmail", "admin_token", "Organisation key (for provisioning)",
      "Only while you are making inboxes: provisioning uses it to make "
      "each inbox and its own narrower key, and no agent ever sees it.",
      "env:AGENTMAIL_API_KEY",
      CLAWT_FIELD_SECRET, NULL, NULL, NULL, NULL, FALSE },

    { "agentmail", "domain", "Domain for new inboxes",
      "Empty is agentmail.to. Your own needs AgentMail's DNS records "
      "first.",
      "agents.example.org",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    { "agentmail", "url", "Server",
      "Leave empty for AgentMail itself. Set only for a test server.",
      "https://api.agentmail.to",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    /* ── stalwart ──────────────────────────────────────────────── */

    { "stalwart", "address", "Address",
      "The account's address on the mail server. clawtilla inbox "
      "provision makes the account and fills this in.",
      "scout@agents.example.org",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, TRUE },

    { "stalwart", "token", "Credential",
      "The account's API key, or its password when Login is set. A "
      "reference -- env:NAME, file:PATH or command:... -- never the "
      "secret itself.",
      "file:~/.clawtilla/secrets/inbox/scout-work/key",
      CLAWT_FIELD_SECRET, NULL, NULL, NULL, NULL, TRUE },

    { "stalwart", "username", "Login",
      "Only when the credential is a password. Empty for an API key.",
      "scout@agents.example.org",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    { "stalwart", "account", "Label",
      "What this inbox is called when an agent has more than one -- "
      "work, signups. Empty is the integration's name.",
      "signups",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    { "stalwart", "wake", "Start a turn for new mail",
      "Off, the agent reads its inbox when it decides to -- polling for "
      "a sign-up's activation mail, say -- and nothing else happens.",
      NULL,
      CLAWT_FIELD_CHOICE, inbox_wake_modes, inbox_wake_labels,
      NULL, NULL, FALSE },

    { "stalwart", "wake_delay_minutes", "After this many minutes unread",
      "Mail the agent reads before then -- its own or anybody's reading "
      "-- never starts a turn.",
      "10",
      CLAWT_FIELD_INT, NULL, NULL, "wake", "delayed", FALSE },

    { "stalwart", "priority_senders", "Always wake at once for",
      "Addresses, @domains or globs. These wake the agent even when new "
      "mail otherwise does not. The From line can be forged, so this is "
      "a fast lane, not a permission.",
      "boss@example.com, @alerts.example.org",
      CLAWT_FIELD_LIST, NULL, NULL, NULL, NULL, FALSE },

    { "stalwart", "ignore_senders", "Never wake for",
      "Newsletters, receipts, notifications: still in the inbox, never a "
      "turn.",
      "noreply@*, @news.example.com",
      CLAWT_FIELD_LIST, NULL, NULL, NULL, NULL, FALSE },

    { "stalwart", "max_wakes_per_hour", "At most this many turns an hour",
      "Anybody with the address can write to it. Past this, mail waits "
      "and arrives as one notice. 0 means no limit.",
      "6",
      CLAWT_FIELD_INT, NULL, NULL, NULL, NULL, FALSE },

    { "stalwart", "url", "Server",
      "Empty is the fleet's own mail server (mailserver.mode). Otherwise "
      "the server's JMAP base URL.",
      "https://mail.example.org",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    /* ── grokbot ─────────────────────────────────────────────────── */

    { "grokbot", "url", "Routine webhook",
      "In Grok, open the bot's routine, add a Webhook trigger, and copy "
      "the address it shows under \"POST to\".",
      "https://api2.cursor.sh/automations/webhook/...",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, TRUE },

    { "grokbot", "token", "Webhook key",
      "The key Grok shows beside that address (crsr_...). A reference "
      "-- env:NAME, file:PATH or command:... -- never the key itself: "
      "anybody holding it can start the bot.",
      "file:~/.clawtilla/secrets/grok-chief.key",
      CLAWT_FIELD_SECRET, NULL, NULL, NULL, NULL, TRUE },

    { "grokbot", "push_replies", "Send agents' replies to the bot",
      "Each reply starts a run of the routine, so the bot answers on its "
      "own; each run counts against Grok's hourly limit. Off, the bot "
      "reads replies with clawtilla_grok_replies.",
      NULL,
      CLAWT_FIELD_BOOLEAN, NULL, NULL, NULL, NULL, FALSE },

    /* ── email ───────────────────────────────────────────────────── */

    { "email", "username", "Mailbox",
      "The full address it signs in as, and replies from.",
      "agent@example.org",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, TRUE },

    { "email", "password", "Password",
      "A reference -- env:NAME, file:PATH or command:... -- never the "
      "password itself.",
      "env:AGENT_MAIL_PASSWORD",
      CLAWT_FIELD_SECRET, NULL, NULL, NULL, NULL, TRUE },

    { "email", "imap_host", "IMAP server",
      "Where it reads mail from.",
      "imap.example.org",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, TRUE },

    { "email", "imap_port", "IMAP port",
      "993 for TLS, which is almost always the answer.",
      "993",
      CLAWT_FIELD_INT, NULL, NULL, NULL, NULL, FALSE },

    { "email", "smtp_host", "SMTP server",
      "Where it sends replies through.",
      "smtp.example.org",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, TRUE },

    { "email", "smtp_port", "SMTP port",
      "587 for STARTTLS, 465 for TLS.",
      "587",
      CLAWT_FIELD_INT, NULL, NULL, NULL, NULL, FALSE },

    { "email", "folders", "Folders",
      "Which to watch. Empty means INBOX alone.",
      "INBOX, Projects",
      CLAWT_FIELD_LIST, NULL, NULL, NULL, NULL, FALSE },

    /*
     * libreclaw 0.44.0 (VENTURE #714).  A From line can be forged, so a
     * sender is trusted only on a DMARC pass that the operator's own
     * mail server reported -- and with no server named, nobody is.
     */
    { "email", "require_dmarc", "Trust senders only after DMARC",
      "On, a sender gets commands and $OVERRIDE only when your mail "
      "server reports a DMARC pass. With no authserv id below, nobody "
      "does: every sender is answered, untrusted.",
      NULL,
      CLAWT_FIELD_BOOLEAN, NULL, NULL, NULL, NULL, FALSE },

    { "email", "trusted_authserv_id", "Your mail server's authserv-id",
      "The first word of the Authentication-Results header your own "
      "server adds -- usually its host name. Only that header is read.",
      "mx.example.org",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    /* ── webhook ─────────────────────────────────────────────────── */

    { "webhook", "port", "Port",
      "Must differ per agent -- two cannot bind the same one, and the "
      "second to start simply fails.",
      "8790",
      CLAWT_FIELD_INT, NULL, NULL, NULL, NULL, TRUE },

    { "webhook", "max_body_bytes", "Largest body (bytes)",
      "A request with a larger body is answered 413 before it is read. "
      "0 takes any size.",
      "1048576",
      CLAWT_FIELD_INT, NULL, NULL, NULL, NULL, FALSE },

    /*
     * No bind address here on purpose.  `bind_address` exists as
     * agents.integrations.webhook.bind_address -- an inline, per-agent
     * key -- and there is no `integrations.bind_address`, so a named
     * instance has nowhere to put one and the daemon would drop it:
     * clawt_daemon_apply_integration_fields() only applies members that
     * are `integrations.*` leaves.  Offering the control anyway would be
     * a field somebody fills in, a save that reports success, and a
     * value read from nowhere.
     */

    /* ── mcp ─────────────────────────────────────────────────────── */

    { "mcp", "command", "Command",
      "The server's binary. Use this or a URL, never both.",
      "npx",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    { "mcp", "args", "Arguments",
      "Separated by commas; write \\, for a comma inside one. Only used "
      "with a command.",
      "-y, @modelcontextprotocol/server-filesystem, /srv/shared",
      CLAWT_FIELD_LIST, NULL, NULL, NULL, NULL, FALSE },

    { "mcp", "url", "URL",
      "For a server already running somewhere. Use this or a command, "
      "never both.",
      "https://mcp.example.org/sse",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    { "mcp", "tools", "Tools",
      "Which of the server's tools agents may call. Empty means all of "
      "them.",
      "read_file, list_directory",
      CLAWT_FIELD_LIST, NULL, NULL, NULL, NULL, FALSE },

    /* ── connector ───────────────────────────────────────────────── */

    { "connector", "provider", "Provider",
      "Which catalogue entry this is an account with.",
      "github",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, TRUE },

    { "connector", "instance", "Instance",
      "For a self-hosted service, its own address. Every URL the "
      "connector uses is a path onto this.",
      "https://git.example.org",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    { "connector", "account", "Account",
      "Which account, when you have more than one with this provider.",
      "work",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    { "connector", "scopes", "Scopes",
      "What to ask the provider for. Leave empty for the catalogue's "
      "own list.",
      "repo, read:org",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    /*
     * Only VENTURE stages writes today, so only it reads this; the
     * label says so rather than the form hiding it, because a form that
     * grows a field when the provider is typed is a form nobody can
     * predict.
     */
    { "connector", "apply_writes", "Writes without approval (VENTURE)",
      "Ask first holds every change the agent makes for your approval. "
      "The middle level applies ordinary writes (tickets, comments, "
      "worklogs) and still asks for anything touching money, people, "
      "access, credentials, outward sends or deletes -- VENTURE 0.10.0 "
      "or later. Apply at once lets it change VENTURE freely, as its own "
      "account.",
      NULL,
      CLAWT_FIELD_CHOICE, apply_writes_levels, apply_writes_labels,
      NULL, NULL, FALSE },

    { "connector", "mirror_tasks", "Mirror tasks as tickets (VENTURE)",
      "Copies each task of the agents this connector covers into a "
      "VENTURE ticket -- status, assignee, results, comments -- when its "
      "repository is one VENTURE knows. Each agent writes as its own "
      "account.",
      NULL,
      CLAWT_FIELD_BOOLEAN, NULL, NULL, NULL, NULL, FALSE },

    { "connector", "service_token_file", "Operator's token file (VENTURE)",
      "With tasks mirrored: a token file for the operator's own VENTURE "
      "account, which files the operator's tasks and any task no agent "
      "involved has an account for. Keep it out of the connectors "
      "directory, so no agent's box mounts it.",
      "~/.config/clawtilla/venture-operator.json",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    { "connector", "mirror_intake", "Take tickets assigned to the agent (VENTURE)",
      "With tasks mirrored: a todo ticket assigned to the agent's VENTURE "
      "user starts a task for it, ten an hour at most. Anyone who can edit "
      "tickets there can then hand it work.",
      NULL,
      CLAWT_FIELD_BOOLEAN, NULL, NULL, NULL, NULL, FALSE },

    { "connector", "tools", "Tools",
      "Which of the connector's tools agents may call. Empty means all "
      "of them.",
      "list_issues, create_issue",
      CLAWT_FIELD_LIST, NULL, NULL, NULL, NULL, FALSE },

    { "connector", "repos", "Repositories",
      "Which repositories a forge connector may touch. Empty means every "
      "repository the token can reach. A glob's * does not cross a slash.",
      "owner/allowed, group/*",
      CLAWT_FIELD_LIST, NULL, NULL, NULL, NULL, FALSE },

    /* ── notify ──────────────────────────────────────────────────── */

    /*
     * First, because everything after it depends on the answer.  This is
     * the field whose absence made the old form ask a desktop
     * notification for a Matrix homeserver.
     */
    { "notify", "backend", "How it reaches you",
      NULL, NULL,
      CLAWT_FIELD_CHOICE, notify_backends, notify_backend_labels,
      NULL, NULL, TRUE },

    { "notify", "url", "Topic URL",
      "The ntfy topic to publish to. Anyone who knows it can read your "
      "notifications, so pick something nobody will guess.",
      "https://ntfy.sh/clawtilla-7f3a91",
      CLAWT_FIELD_TEXT, NULL, NULL, "backend", "ntfy", TRUE },

    { "notify", "url", "Server URL",
      "Your Gotify server.",
      "https://gotify.example.org",
      CLAWT_FIELD_TEXT, NULL, NULL, "backend", "gotify", TRUE },

    { "notify", "token", "Token",
      "A reference -- env:NAME, file:PATH or command:... -- never the "
      "token itself. Leave empty for an unprotected ntfy topic.",
      "env:NTFY_TOKEN",
      CLAWT_FIELD_SECRET, NULL, NULL, "backend", "ntfy,gotify", FALSE },

    { "notify", "homeserver", "Homeserver",
      "The account the notice is sent from.",
      "https://matrix.example.org",
      CLAWT_FIELD_TEXT, NULL, NULL, "backend", "matrix", TRUE },

    { "notify", "room", "Room",
      "A room with nobody else in it works well.",
      "!alerts:example.org",
      CLAWT_FIELD_TEXT, NULL, NULL, "backend", "matrix", TRUE },

    { "notify", "command", "Command",
      "Run when there is something to say.",
      "/usr/bin/notify-send",
      CLAWT_FIELD_TEXT, NULL, NULL, "backend", "command", TRUE },

    /*
     * The whole URL is the credential here, so it is a secret reference
     * like a token -- the daemon hands it to apprise in a 0600 file, and
     * no client ever shows it back.
     */
    { "notify", "apprise_url", "Apprise URL",
      "A reference -- env:NAME, file:PATH or command:... -- to the URL, "
      "never the URL itself: it carries the service's token. A file may "
      "hold several, one per line.",
      "file:~/.config/clawtilla/apprise.url",
      CLAWT_FIELD_SECRET, NULL, NULL, "backend", "apprise", TRUE },

    { "notify", "command", "Apprise program",
      "Only when apprise is not on the daemon's PATH.",
      "/usr/bin/apprise",
      CLAWT_FIELD_TEXT, NULL, NULL, "backend", "apprise", FALSE },

    { "notify", "args", "Arguments",
      "Separated by commas; write \\, for a comma inside one. {{title}} and "
      "{{body}} are replaced; with neither, the two are appended as the "
      "last arguments.",
      "-u, critical, {{title}}, {{body}}",
      CLAWT_FIELD_LIST, NULL, NULL, "backend", "command", FALSE },

    { "notify", "events", "Tell me about",
      NULL, NULL,
      CLAWT_FIELD_FLAGS, notify_events, notify_event_labels,
      NULL, NULL, FALSE },

    { "notify", "priority", "Priority",
      NULL, NULL,
      CLAWT_FIELD_CHOICE, notify_priorities, notify_priority_labels,
      NULL, NULL, FALSE },

    { "notify", "title", "Say it is from",
      "Worth setting when more than one fleet notifies the same phone.",
      "workstation",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE },

    { "notify", "quiet_hours", "Quiet hours",
      "Silences this notifier completely, wrapping midnight if you ask "
      "it to. To still be woken for a broken agent, make a second "
      "notifier without this.",
      "23:00-07:00",
      CLAWT_FIELD_TEXT, NULL, NULL, NULL, NULL, FALSE }
};

/* ── Type names ──────────────────────────────────────────────────── */

/*
 * The ids are lowercase config values and both clients showed them as
 * headings and as the rows of a picker.  "mcp" and "notify" are not
 * words, and "local" and "cmacs" say nothing at all to somebody who has
 * not read the source.
 */
static const struct {
    const gchar *type;
    const gchar *label;
} type_labels[] = {
    { "matrix",    "Matrix" },
    { "email",     "Email" },
    { "webhook",   "Incoming webhook" },
    { "local",     "This terminal" },
    { "cmacs",     "Emacs" },
    { "mcp",       "MCP server" },
    { "connector", "Connected account" },
    { "libresearch", "Web research (libresearch)" },
    { "grokbot",   "Grok bot" },
    { "meshy",     "3D models (Meshy)" },
    { "pixellab",  "Pixel art (PixelLab)" },
    { "agentmail", "Email inbox (AgentMail)" },
    { "stalwart",  "Email inbox (Stalwart)" },
    { "notify",    "Notifications" }
};

const gchar *
clawt_integration_type_label(const gchar *type)
{
    gsize i;

    if (type == NULL)
        return "";

    for (i = 0; i < G_N_ELEMENTS(type_labels); i++) {
        if (g_strcmp0(type_labels[i].type, type) == 0)
            return type_labels[i].label;
    }

    /*
     * A type this build does not know is a plugin's, and its own id is a
     * better answer than a blank -- a picker with an empty row in it is
     * worse than one with an unfamiliar word.
     */
    return type;
}

/* ── What a new integration is created with ─────────────────────── */

/*
 * A value written into a *new* integration when the request that creates
 * it names none, as distinct from a field's default, which is what an
 * integration with nothing written resolves to.
 *
 * Two answers because they had to differ: VENTURE #717 moved new Matrix
 * integrations onto libreclaw's matrix-glib channel, and flipping the
 * default instead would have moved every existing one too -- a fleet's
 * working libsoup integration turned into a new, unverified device on its
 * next restart, by an upgrade nobody asked to do that.  Writing the key
 * keeps the old ones where they are and makes the new ones say so.
 *
 * Each row must name a field of its type and one of that field's choices;
 * tests/test-integration-field.c fails on a row that does not.
 */
static const struct {
    const gchar *type;
    const gchar *key;
    const gchar *value;
} initial_values[] = {
    { "matrix", "backend", "matrix-glib" },
};

/* ── Lookup ──────────────────────────────────────────────────────── */

const ClawtIntegrationField *
clawt_integration_fields(const gchar *type, gsize *n_fields)
{
    gsize first = 0;
    gsize count = 0;
    gsize i;

    g_return_val_if_fail(n_fields != NULL, NULL);

    *n_fields = 0;

    if (type == NULL)
        return fields;

    for (i = 0; i < G_N_ELEMENTS(fields); i++) {
        if (g_strcmp0(fields[i].type, type) != 0)
            continue;

        if (count == 0)
            first = i;

        count++;
    }

    *n_fields = count;

    /*
     * The table is grouped by type, so a run is contiguous -- checked by
     * the test rather than assumed, because a field added in the wrong
     * place would silently truncate its type's form here.
     */
    return fields + first;
}

gboolean
clawt_integration_field_applies(const ClawtIntegrationField *field,
                                const gchar                 *when_value)
{
    g_auto(GStrv) wanted = NULL;
    guint i;

    g_return_val_if_fail(field != NULL, FALSE);

    if (field->when_key == NULL)
        return TRUE;

    if (when_value == NULL)
        return FALSE;

    wanted = g_strsplit(field->when_value, ",", -1);

    for (i = 0; wanted[i] != NULL; i++) {
        if (g_strcmp0(g_strstrip(wanted[i]), when_value) == 0)
            return TRUE;
    }

    return FALSE;
}

/* Whether @value is one of @field's choices, as its readers spell them. */
static gboolean
is_choice_of(const ClawtIntegrationField *field, const gchar *value)
{
    g_autofree gchar *schema_key = NULL;
    const ClawtSchemaEntry *entry;
    gint parsed = 0;

    if (g_strv_contains(field->choices, value))
        return TRUE;

    /* The one list of flags, which its reader takes in any case too. */
    if (field->kind == CLAWT_FIELD_FLAGS && g_str_equal(field->key, "events")) {
        guint flag = 0;

        return clawt_flags_from_nick(CLAWT_TYPE_NOTIFY_EVENTS, value, &flag);
    }

    /* A key read as an enum is read in any case, `Low_Risk` as low_risk. */
    schema_key = g_strdup_printf("integrations.%s", field->key);
    entry = clawt_config_schema_lookup(schema_key);

    return entry != NULL && entry->type == CLAWT_SCHEMA_ENUM &&
           entry->enum_type != NULL &&
           clawt_enum_from_nick(entry->enum_type(), value, &parsed) &&
           g_strv_contains(field->choices,
                           clawt_enum_to_nick(entry->enum_type(), parsed));
}

gboolean
clawt_integration_check_value(const gchar  *type,
                              const gchar  *key,
                              const gchar  *value,
                              GError      **error)
{
    const ClawtIntegrationField *list;
    gboolean elsewhere = FALSE;
    gsize n = 0;
    gsize i;

    g_return_val_if_fail(key != NULL, FALSE);

    if (value == NULL || *value == '\0')
        return TRUE;

    if (g_strcmp0(type, "notify") == 0 && g_str_equal(key, "quiet_hours")) {
        gint start;
        gint end;

        if (clawt_notify_parse_quiet_hours(value, &start, &end))
            return TRUE;

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "quiet_hours: '%s' is not a time range such as "
                    "23:00-07:00", value);
        return FALSE;
    }

    /*
     * The address of a tool server.  Text that is not one was kept, and
     * the connector could never work: the first thing to say so was a
     * refusal in an agent's tool call, after the form had asked for a
     * token.
     */
    if ((g_strcmp0(type, "connector") == 0 || g_strcmp0(type, "mcp") == 0) &&
        g_str_equal(key, "url")) {
        g_autoptr(GUri) uri = g_uri_parse(value, G_URI_FLAGS_NONE, NULL);
        const gchar *scheme = (uri != NULL) ? g_uri_get_scheme(uri) : NULL;
        const gchar *host = (uri != NULL) ? g_uri_get_host(uri) : NULL;

        if ((g_strcmp0(scheme, "https") == 0 ||
             g_strcmp0(scheme, "http") == 0) && host != NULL && *host != '\0')
            return TRUE;

        /*
         * A path on the connector's own `instance`.  Whether its service
         * has one is the provider's to say, which is not known here: see
         * clawt_connector_check_url().
         */
        if (g_strcmp0(type, "connector") == 0 && value[0] == '/' &&
            value[1] != '/')
            return TRUE;

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "url: '%s' is not a server's address: it is a whole one, "
                    "such as https://mcp.example.com/mcp", value);
        return FALSE;
    }

    list = clawt_integration_fields(type, &n);

    for (i = 0; type != NULL && i < n; i++) {
        g_auto(GStrv) words = NULL;
        guint w;

        if (list[i].choices == NULL || !g_str_equal(list[i].key, key))
            continue;

        words = (list[i].kind == CLAWT_FIELD_FLAGS)
            ? g_strsplit(value, ",", -1) : g_strsplit(value, "\n", 1);

        for (w = 0; words[w] != NULL; w++) {
            g_autofree gchar *allowed = NULL;

            if (list[i].kind == CLAWT_FIELD_FLAGS &&
                *g_strstrip(words[w]) == '\0')
                continue;

            if (is_choice_of(&list[i], words[w]))
                continue;

            allowed = g_strjoinv(", ", (gchar **)list[i].choices);
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "'%s' is not a value of %s for %s: it is one of %s",
                        words[w], key, type, allowed);
            return FALSE;
        }

        return TRUE;
    }

    /*
     * `backend` is one key with each type's own values, so on a type that
     * lists none the schema's -- notify's -- say nothing about it.
     */
    for (i = 0; i < G_N_ELEMENTS(fields); i++)
        elsewhere = elsewhere || (fields[i].choices != NULL &&
                                  g_str_equal(fields[i].key, key));

    if (!elsewhere) {
        g_autofree gchar *schema_key = g_strdup_printf("integrations.%s",
                                                       key);
        const ClawtSchemaEntry *entry = clawt_config_schema_lookup(
            schema_key);

        if (entry != NULL && entry->type == CLAWT_SCHEMA_ENUM)
            return clawt_config_schema_check_text(entry, key, value, error);
    }

    return TRUE;
}

const gchar *
clawt_integration_field_default(const ClawtIntegrationField *field)
{
    g_autofree gchar *key = NULL;
    const ClawtSchemaEntry *entry;
    gsize i;

    g_return_val_if_fail(field != NULL, NULL);

    if (field->kind != CLAWT_FIELD_CHOICE || field->choices == NULL)
        return NULL;

    /*
     * What the daemon reads for an unwritten key, which need not be the
     * first shown: a notifier's `priority` is `normal` and the list runs
     * from `low`.  `backend` is one key with two types' values and its
     * schema default is notify's, so for Matrix it is no choice and the
     * first stands.
     */
    key = g_strdup_printf("integrations.%s", field->key);
    entry = clawt_config_schema_lookup(key);

    for (i = 0; entry != NULL && field->choices[i] != NULL; i++) {
        if (g_strcmp0(field->choices[i], entry->default_value) == 0)
            return field->choices[i];
    }

    return field->choices[0];
}

gboolean
clawt_integration_field_flag_default(const ClawtIntegrationField *field)
{
    g_autofree gchar *key = NULL;
    const ClawtSchemaEntry *entry;
    gboolean on = FALSE;

    g_return_val_if_fail(field != NULL, FALSE);

    /* The schema's spelling, read the way the daemon's getter reads it. */
    key = g_strdup_printf("integrations.%s", field->key);
    entry = clawt_config_schema_lookup(key);

    return entry != NULL &&
           clawt_boolean_from_text(entry->default_value, &on) && on;
}

gboolean
clawt_integration_field_has_flag(const ClawtIntegrationField *field,
                                 JsonObject                  *integration,
                                 const gchar                 *choice)
{
    g_autofree gchar *key = NULL;
    g_auto(GStrv) chosen = NULL;
    const ClawtSchemaEntry *entry;
    guint i;

    g_return_val_if_fail(field != NULL, FALSE);
    g_return_val_if_fail(choice != NULL, FALSE);

    chosen = clawt_ipc_payload_strv(integration, field->key);

    if (chosen == NULL) {
        key = g_strdup_printf("integrations.%s", field->key);
        entry = clawt_config_schema_lookup(key);

        if (entry == NULL || entry->default_value == NULL)
            return FALSE;

        chosen = g_strsplit(entry->default_value, ",", -1);
    }

    /*
     * In any case, as the notifier reads them: a box left clear for
     * `Task-Failed` would switch it off at the next save.
     */
    for (i = 0; chosen[i] != NULL; i++) {
        if (g_ascii_strcasecmp(g_strstrip(chosen[i]), choice) == 0)
            return TRUE;
    }

    return FALSE;
}

const gchar *
clawt_integration_field_initial(const ClawtIntegrationField *field)
{
    gsize i;

    g_return_val_if_fail(field != NULL, NULL);

    for (i = 0; i < G_N_ELEMENTS(initial_values); i++) {
        if (g_strcmp0(initial_values[i].type, field->type) == 0 &&
            g_strcmp0(initial_values[i].key, field->key) == 0)
            return initial_values[i].value;
    }

    return NULL;
}

gboolean
clawt_integration_field_add_int(const ClawtIntegrationField *field,
                                JsonBuilder                 *builder,
                                const gchar                 *text,
                                GError                     **error)
{
    g_autofree gchar *trimmed = NULL;
    gint64 value = 0;

    g_return_val_if_fail(field != NULL, FALSE);
    g_return_val_if_fail(JSON_IS_BUILDER(builder), FALSE);

    trimmed = g_strstrip(g_strdup(text != NULL ? text : ""));

    if (*trimmed != '\0' &&
        !g_ascii_string_to_signed(trimmed, 10, G_MININT64, G_MAXINT64,
                                  &value, NULL)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "%s is a whole number.", field->label);
        return FALSE;
    }

    json_builder_set_member_name(builder, field->key);

    if (*trimmed == '\0')
        json_builder_add_null_value(builder);
    else
        json_builder_add_int_value(builder, value);

    return TRUE;
}

gboolean
clawt_integration_field_add_secret(const ClawtIntegrationField *field,
                                   JsonArray *secrets, const gchar *text,
                                   GError **error)
{
    g_auto(GStrv) parts = NULL;
    JsonObject *one;

    g_return_val_if_fail(field != NULL, FALSE);
    g_return_val_if_fail(secrets != NULL, FALSE);

    if (text == NULL || *text == '\0')
        return TRUE;

    parts = g_strsplit(text, ":", 2);

    if (parts[1] == NULL || *parts[1] == '\0') {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "A secret is a reference: env:NAME, file:PATH or "
                    "command:... -- not the value itself.");
        return FALSE;
    }

    one = json_object_new();
    json_object_set_string_member(one, "key", field->key);
    json_object_set_string_member(one, "backend", parts[0]);
    json_object_set_string_member(one, "locator", parts[1]);
    json_array_add_object_element(secrets, one);

    return TRUE;
}

/* One item of a list as it is typed, so a split gives it back whole. */
static void
append_list_item(GString *out, const gchar *item)
{
    const gchar *p;

    for (p = item; *p != '\0'; p++) {
        gboolean edge = p == item || p[1] == '\0';

        /*
         * Escaped only where a split would read it: a regular expression
         * or a path with backslashes of its own looks as it was written.
         */
        if (*p == ',' || (*p == ' ' && edge) ||
            (*p == '\\' && (p[1] == '\\' || p[1] == ',' || p[1] == ' ' ||
                            p[1] == '\0')))
            g_string_append_c(out, '\\');

        g_string_append_c(out, *p);
    }
}

gchar *
clawt_integration_field_list_text(JsonObject *values, const gchar *key)
{
    g_autoptr(GString) out = g_string_new(NULL);
    JsonNode *member;
    JsonArray *array;
    guint i;

    g_return_val_if_fail(key != NULL, NULL);

    member = (values != NULL) ? json_object_get_member(values, key) : NULL;

    if (member == NULL || !JSON_NODE_HOLDS_ARRAY(member))
        return g_strdup("");

    array = json_node_get_array(member);

    for (i = 0; i < json_array_get_length(array); i++) {
        JsonNode *item = json_array_get_element(array, i);

        if (!JSON_NODE_HOLDS_VALUE(item) ||
            json_node_get_value_type(item) != G_TYPE_STRING)
            continue;

        if (out->len > 0)
            g_string_append(out, ", ");

        append_list_item(out, json_node_get_string(item));
    }

    return g_string_free(g_steal_pointer(&out), FALSE);
}

GStrv
clawt_integration_field_split_list(const gchar *text)
{
    g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GString) item = g_string_new(NULL);
    gsize keep = 0;     /* how much of @item is not trailing space */
    const gchar *p;

    for (p = (text != NULL) ? text : ""; ; p++) {
        if (*p == ',' || *p == '\0') {
            g_string_truncate(item, keep);

            if (item->len > 0)
                g_ptr_array_add(items, g_strdup(item->str));

            g_string_truncate(item, 0);
            keep = 0;

            if (*p == '\0')
                break;

            continue;
        }

        if (*p == '\\' && (p[1] == ',' || p[1] == '\\' || p[1] == ' ')) {
            p++;
            g_string_append_c(item, *p);
            keep = item->len;
            continue;
        }

        if (g_ascii_isspace(*p)) {
            if (keep > 0)
                g_string_append_c(item, *p);

            continue;
        }

        g_string_append_c(item, *p);
        keep = item->len;
    }

    g_ptr_array_add(items, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&items), FALSE);
}

void
clawt_integration_secrets_write(JsonArray *secrets, JsonBuilder *builder)
{
    guint n;
    guint i;

    g_return_if_fail(secrets != NULL);
    g_return_if_fail(JSON_IS_BUILDER(builder));

    n = json_array_get_length(secrets);

    for (i = 0; i < n; i++) {
        JsonObject *one = json_array_get_object_element(secrets, i);

        /*
         * The first in the members a daemon of any version reads, so a
         * form with one secret is the payload it always was.
         */
        if (i == 0) {
            json_builder_set_member_name(builder, "secret_key");
            json_builder_add_string_value(
                builder, json_object_get_string_member(one, "key"));
            json_builder_set_member_name(builder, "secret_backend");
            json_builder_add_string_value(
                builder, json_object_get_string_member(one, "backend"));
            json_builder_set_member_name(builder, "secret_locator");
            json_builder_add_string_value(
                builder, json_object_get_string_member(one, "locator"));
            continue;
        }

        if (i == 1) {
            json_builder_set_member_name(builder, "secrets");
            json_builder_begin_array(builder);
        }

        json_builder_add_value(
            builder, json_node_copy(json_array_get_element(secrets, i)));
    }

    if (n > 1)
        json_builder_end_array(builder);
}

gchar *
clawt_integration_needs_summary(const gchar *type)
{
    const ClawtIntegrationField *list;
    gsize n = 0;
    gsize i;
    g_autoptr(GPtrArray) names = NULL;
    GString *out;

    list = clawt_integration_fields(type, &n);
    names = g_ptr_array_new();

    for (i = 0; i < n; i++) {
        /*
         * Only the unconditional ones.  A field required *given* a
         * choice you have not made yet cannot be listed before you make
         * it -- saying a notifier needs a room would be wrong for four
         * of its five backends.
         */
        if (!list[i].required || list[i].when_key != NULL)
            continue;

        g_ptr_array_add(names, (gpointer)list[i].label);
    }

    if (names->len == 0)
        return NULL;

    out = g_string_new("Needs ");

    for (i = 0; i < names->len; i++) {
        if (i > 0)
            g_string_append(out, i + 1 == names->len ? " and " : ", ");

        g_string_append(out, g_ptr_array_index(names, i));
    }

    g_string_append_c(out, '.');

    return g_string_free(out, FALSE);
}
