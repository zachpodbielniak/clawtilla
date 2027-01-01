/*
 * clawt-daemon-private.h - The daemon's own state, and its dispatch
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

#include "core/clawt-sd-notify.h"
#include "core/clawt-daemon.h"
#include "computer/clawt-computer.h"
#include "computer/clawt-vm-image.h"
#include "decision/clawt-decision-store.h"
#include "memory/clawt-operator-profile.h"
#include "memory/clawt-summariser.h"
#include "memory/clawt-transcript-index.h"
#include "integration/clawt-notify.h"
#include "plugin/clawt-automation.h"
#include "task/clawt-handoff-store.h"
#include "chat/clawt-read-store.h"
#include "chat/clawt-session-store.h"
#include "wait/clawt-wait-manager.h"
#include "task/clawt-routine-runner.h"
#include "integration/clawt-venture-bridge.h"
#include "integration/clawt-venture-mirror.h"
#include "trigger/clawt-trigger-store.h"
#include "trigger/clawt-webhook-ingress.h"
#include "usage/clawt-usage.h"

G_BEGIN_DECLS

/*
 * Private to src/core/, and deliberately absent from <clawtilla.h> and
 * from PUBLIC_HEADERS: nothing here is API.
 *
 * The client surface used to be one chain of ~100 frame kinds inside
 * clawt_daemon_handle_request(), which meant every branch that added a
 * verb edited the same few hundred lines of the same file and every one
 * of them conflicted with the others.  It is one file per family now,
 * and those files need the daemon's own struct, the jobs a deferred
 * reply is carried in, and the helpers that build a reply.
 */

/*
 * Runs one approved rebuild: destroys @agent_id's machine and builds a
 * fresh one.  The default is clawt_daemon_computer_rebuild().
 */
typedef gboolean (*ClawtDaemonRebuildFunc)(ClawtDaemon  *daemon,
                                           const gchar  *agent_id,
                                           gchar       **out_note,
                                           gpointer      user_data,
                                           GError      **error);

typedef struct _ClawtProviderUsageLogin ClawtProviderUsageLogin;

/*
 * How a login's usage is read.  NULL means the login's own CLI through
 * ai-glib; a test sets one that answers from a fixture, because make test
 * must not spawn a provider CLI.  The function answers by calling
 * clawt_daemon_provider_usage_landed(), now or later.
 */
typedef void (*ClawtProviderUsageQuery)(ClawtDaemon  *self,
                                        const gchar  *login_id,
                                        const gchar  *provider,
                                        const gchar  *config_dir,
                                        GCancellable *cancellable);

typedef struct _ClawtDaemonReadAhead ClawtDaemonReadAhead;
typedef struct _ClawtDaemonStartStores ClawtDaemonStartStores;

struct _ClawtDaemon {
    GObject parent_instance;

    /*
     * What was read on the task store's thread for the request being
     * answered right now (VENTURE #242), or NULL: see daemon-read-ahead.c.
     */
    ClawtDaemonReadAhead *read_ahead;

    /*
     * What to do once the saves of the request being answered land
     * (VENTURE #243): SaveOutcome *, or NULL outside a request.
     */
    GPtrArray *save_outcomes;

    /*
     * Where an outcome running as a request's saves settle puts an error
     * that should become the request's answer (VENTURE #249): a reload
     * after the save that failed.  NULL outside settling.
     */
    GError **settle_error;

    /*
     * The answer held for the request whose saves are settling, which an
     * outcome may replace (VENTURE #251): agent.create's, once the agent
     * exists and has been started.  NULL outside settling, and when the
     * request answers itself.
     */
    JsonNode **settle_reply;

    /* Tests: how long agent.reset's disk work waits first (VENTURE #244). */
    guint reset_delay_ms;

    /*
     * The one worker for session disk work (daemon-fresh.c, VENTURE
     * #225): clearing a dropped session and keeping when each session
     * started.  One thread, so the jobs run in order.  Made on first
     * use; freed at finalize.
     */
    GThreadPool *session_io;

    /*
     * Session work not over yet: a fresh session's idle not yet run, and
     * jobs handed to session_io whose answer has not run on the loop.
     * Touched on the loop only.  clawt_daemon_stop() waits for 0.
     */
    guint session_jobs;

    /* Tests: how long a fresh session's clear waits first (#225). */
    guint fresh_clear_delay_ms;

    /*
     * When this daemon last started, as a Unix time.  task.list and
     * incident.list still carry it (`since`): a daemon whose task store
     * would not open holds its lists in memory only, and then this is how
     * far back they reach (clawt_task_list_caption()).
     */
    gint64 started_at;

    /*
     * Set by clawt_daemon_set_bind_addresses(), which replaces whatever
     * the config says about network listeners.  The flag is separate from
     * the list because "bind nothing" and "bind whatever is configured"
     * are different answers and an empty list has to mean the first.
     */
    gboolean   bind_override;
    GPtrArray *bind_specs;   /* BindSpec*, owned */

    gchar        *config_path;
    GMainContext *main_context;
    gint          quit_requested;

    /*
     * The one worker that writes agents' rendered files (VENTURE #358,
     * daemon-render.c); made on first use.
     */
    struct _ClawtDaemonRender *render;

    ClawtConfig        *config;
    ClawtAgentManager  *agents;
    ClawtRoomManager   *rooms;
    ClawtTaskManager   *tasks;

    /*
     * tasks.db: every task and incident, written as they change.  NULL
     * when it would not open, and then both are in memory only.
     */
    ClawtTaskStore     *task_store;
    GSource            *task_prune;
    /* The hourly checkout sweep is on a worker (VENTURE #212). */
    gboolean            checkout_sweep_running;
    /* Checkout paths a tidy or the sweep holds on a worker (#430) */
    GHashTable         *checkout_busy;
    /* task id -> the last "could not tell" said in its history (#430) */
    GHashTable         *checkout_kept;
    /* finish-time tidies still on a worker (#430) */
    guint               checkout_tidies;
    /* tests only: a cap in bytes, since the key's unit is a GiB (#430) */
    guint64             checkout_cap_bytes_override;
    /* agent id -> what its computer's /tmp holds (daemon-disk.c, #430) */
    GHashTable         *computer_disk;
    gboolean            tmp_sweep_running;
    /* task id -> gint64*: when its stopped assignee left it (#219) */
    GHashTable         *stop_requeued;
    /* agent id -> gint64 (monotonic us) of its last "is degraded" notice */
    GHashTable         *degraded_said;
    /* agent ids the daemon removed that the manager still has (#1034) */
    GHashTable         *gone_for_good;
    /* agent id -> the tasks that missed it, now it is back (daemon-missing.c) */
    GHashTable         *missing_back;
    /* agent ids a reload added, until they are given what they missed */
    GHashTable         *missing_added;
    GSource            *missing_soon;
    /* agent ids whose agent.import is copying on a worker (VENTURE #441) */
    GHashTable         *importing;
    /* agent ids an agent.rename is moving on the store writer (0.92.0) */
    GHashTable         *renaming;

    /* Renames an earlier daemon did not finish, between their files and
     * their stores (daemon-rename.c); NULL when there are none. */
    GPtrArray          *renames_unfinished;
    /* Renames that are done but for the removal of their record: a stop
     * waits for these too. */
    guint            rename_records;
    /* agent ids being stopped now: no start of one until it is (#442) */
    GHashTable         *stopping;
    /* agent id -> StopRun: the stops that answer later (VENTURE #1023) */
    GHashTable         *stop_runs;
    /* how many of them, and of fresh sessions', await a process's exit */
    guint               stops_waiting;
    /* agent id -> GQueue of Relaunch (daemon-relaunch.c), one at a time */
    GHashTable         *relaunches;
    /*
     * StartAgentJob, borrowed: the starts still on their way, where a
     * stop finds them (VENTURE #1001).
     */
    GPtrArray          *start_jobs;
    /*
     * agent ids whose agent.remove is still taking their machine down or
     * their files away: the id is not free until it has.
     */
    GHashTable         *removing;
    /*
     * owner name -> MachineBusy (daemon-computer.c): the machines being
     * rebuilt or taken down now, and what waits its turn on each.
     */
    GHashTable         *machines_busy;
    /* agents the daemon was to start meanwhile, started when it is over */
    GHashTable         *starts_waiting;
    /* machines going down, or waiting to: what a stop of the daemon waits for */
    guint               machines_down;
    /* "agent\x1froom" -> why the turn behind its last reply failed (#229) */
    GHashTable         *reply_failures;
    gboolean            exchange_sweep_running;
    /* event.list's workers, made at the first one (VENTURE #933) */
    struct _ClawtEventReads *event_reads;
    /*
     * agent id -> the starts (GTask) waiting: an agent start whose socket
     * bind is on a worker (start_probes_run()).  A second start racing it
     * does not bind the same path and find the first one listening; it
     * goes on when that one is done with it (start_agent_probe()).
     */
    GHashTable         *agent_socket_binds;
    /* group id -> GSource, one-shot best-of deadlines.  The value's
     * unref is the hash's; the callback must not unref the running
     * source out from under the context. */
    GHashTable         *best_of_deadlines;
    GSource            *best_of_firing;
    /* task id -> cached diff text.  Memory only: a restart refills it
     * before the ranking consult is sent again. */
    GHashTable         *best_of_diffs;
    /*
     * agent id -> its link token, as the render worker last read or
     * minted it (VENTURE #421).  clawt_daemon_authenticate_agent() checks
     * against this and never against the file: it runs on every link
     * handshake and every tool.rpc, on the main context.
     */
    GHashTable         *agent_tokens;
    GSource            *rate_held;
    /* every version of the config, the persona files and the skills */
    ClawtRevisions     *revisions;
    /* who and why for the save being made now (a restore), else NULL */
    const gchar        *revision_author;
    const gchar        *revision_note;
    JsonNode           *change_snapshot;  /* the config before the next save, for change notes */
    /* project id -> ProjectSpend, a minute's cache of the month's spend */
    GHashTable         *project_spend;
    /* project ids whose month is being read on a worker (VENTURE #242) */
    GHashTable         *project_spend_reading;
    /*
     * Projects whose last spend read failed: id -> what went wrong.  A
     * failed read is not a month that cost nothing, so it leaves the
     * figure as it was, and a hard stop with no figure says why.
     */
    GHashTable         *project_spend_failed;
    /*
     * Held tasks nothing holds any more but their project's unread
     * budget (clawt_daemon_tasks_release_ready()): a set of ids, asked
     * again when a spend read lands, or by release_retry when one failed.
     */
    GHashTable         *release_deferred;
    GSource            *release_retry;
    /* "<project>:<YYYY-MM>" for each budget warning already given */
    GHashTable         *project_warned;
    /*
     * Best-of budget holds.  In memory only: a restart starts at zero,
     * so a crash can admit another wave until the ledgers catch up.
     * best_of_budget_holds owns the hold (token -> hold).  by_group does
     * not: it is group id -> the same hold, dropped when the group is.
     */
    GHashTable         *best_of_budget_holds;
    GHashTable         *best_of_budget_by_group;
    guint64             best_of_hold_seq;
    ClawtMailboxRouter *router;
    ClawtLoopGuard     *guard;
    ClawtUsage         *usage;

    /*
     * agent id -> its last turns that replied, for the usage rows that
     * turn up after the reply (charge_turn_to_task()); NULL until one has.
     */
    GHashTable         *turn_replies;
    /*
     * Task id -> the routine or trigger run that created it, as a
     * ClawtUsageOrigin.  The task itself only knows its sender, which
     * for a routine sharing the operator's room is "user", and the
     * usage ledger asks which routine a turn's work began at.
     */
    ClawtTaskSources   *task_sources;
    ClawtTaskScopes    *task_scopes;
    ClawtEventBus      *bus;
    ClawtEventLog      *log;

    /*
     * Choices agents need a person to make.
     *
     * Beside the alerts rather than inside them: an alert is something
     * that happened and a decision is something that needs you, so one
     * badge meaning both would be a badge nobody could act on.  Durable
     * for the same reason the mailbox is -- an agent that asked and got
     * no answer carried on with its default, and an operator who never
     * saw the question has no way to know that happened.
     */
    ClawtDecisionStore *decisions;

    /*
     * The fleet's searchable transcript, and the model of the person it
     * works for.
     *
     * The index is fed by the router, which is the only place that knows
     * which room a message landed in.  The profile is read when an
     * agent's workspace is scaffolded, so a new agent inherits what the
     * fleet already worked out instead of learning it again.
     */
    ClawtTranscriptIndex *transcripts;
    ClawtOperatorProfile *operator_profile;

    /*
     * Built on the first task that asks for a summary, not at start.
     *
     * Building it eagerly would construct an AI provider for every fleet
     * whether or not any agent has `memories.summarise` on, and the
     * provider is the part that costs money and reaches the network.
     */
    ClawtSummariser *summariser;

	/*
	 * The acknowledgement check's model (orchestration.ack_check_model),
	 * built on the first answer that qualifies and rebuilt when the key
	 * changes -- not at start, which would reach for a provider on every
	 * fleet whether or not the check is on.  The override is a test's
	 * fake and wins over the key.
	 */
	AiProvider *ack_provider;
	gchar      *ack_provider_spec;
	AiProvider *ack_provider_override;
	GPtrArray  *ack_jobs;    /* AckJob*, unowned: checks in flight */

	/*
	 * The memory review (memories.review.*, daemon-memory-review.c): its
	 * model, built on the first pass and rebuilt when the key changes;
	 * a test's fake, which wins; the agent whose pass is in flight (one
	 * at a time, fleet-wide); each agent's last failure, for the
	 * clients; and the timer that looks for an agent that is due.  The
	 * limit is 0 for CLAWT_MEMORY_REVIEW_TIMEOUT_MS, and set by tests.
	 */
	AiProvider *review_provider;
	gchar      *review_provider_spec;
	AiProvider *review_provider_override;
	gchar      *review_running;

	/*
	 * An MCP app's own calls (connector.app_call, daemon-connector.c):
	 * a test's stand-in for the relay's command line, and the limit (0
	 * for CLAWT_MCP_APP_CALL_TIMEOUT_SECONDS).
	 */
	GStrv       app_call_command;
	guint       app_call_timeout_seconds;

	/*
	 * A test's switch: a PKCE sign-in hands out its authorize URL
	 * without binding the redirect port, because `make test` opens no
	 * network socket.  Nothing outside tests sets it.
	 */
	gboolean    connector_redirect_unbound;
	GHashTable *review_errors;
	GSource    *review_tick;
	guint       review_timeout_ms;

	/*
	 * Cross-talk summaries (orchestration.crosstalk_summary): the
	 * exchanges open in agent-to-agent rooms and what has been told.
	 * See daemon-crosstalk.c.
	 */
	struct _ClawtDaemonCrosstalk *crosstalk;

    ClawtExchange      *exchange;

    /*
     * The screen: frames while somebody is watching, and who is holding
     * the pointer.
     *
     * Two objects rather than one because they answer to different
     * things -- the observer is stopped when the last tab closes, the
     * lease outlives every client and lapses on its own clock -- and a
     * lease that went away with the last subscriber would hand the agent
     * back the pointer the moment somebody scrolled the page.
     */
    ClawtObserver      *observer;
    ClawtTakeover      *takeover;
    ClawtLinkServer    *link_server;
    ClawtIpcServer     *ipc_server;

    /*
     * Remote view's leases and calls in flight (daemon-view.c), and the
     * handler that ends a connection's leases when it closes.
     */
    struct _ClawtViewDesk *view_desk;

    /* The calls that are on (daemon-call.c). */
    struct _ClawtDaemonCalls *calls;
    struct _ClawtDaemonLegs  *legs;   /* calls over Matrix */
    struct _ClawtDaemonRings *rings;  /* agents calling the operator */
    gulong                 view_closed_handler;

    /*
     * Paired client devices.  NULL when <state_dir>/devices.yaml could
     * not be read, so that pairing a new device cannot write over the
     * ones a damaged file still holds.
     */
    ClawtDeviceStore   *devices;
    ClawtMcpTools      *mcp_tools;
    ClawtPodBridge     *pod_bridge;
    ClawtPluginManager *plugins;
    ClawtVmImageStore  *vm_images;

    /*
     * The connector catalogue, and the authorizations in progress.
     *
     * The catalogue is cached because it is read on paths a person is
     * waiting on; it is dropped on reload so that editing a file in
     * connectors.dir takes effect without a restart.
     */
    GPtrArray  *connector_catalog;
    GHashTable *connector_flows;   /* flow id -> ConnectorFlow */

    /*
     * Connectors whose remote server answered 401, keyed by name, valued
     * by the `resource_metadata` hint the 401 carried (or "").  Kept in
     * memory: it is what makes a client offer a sign-in, and a daemon
     * that restarted learns it again on the next refused call.
     */
    GHashTable *connector_sign_in_wanted;
    GHashTable *connector_renewals; /* name -> RefreshJob* in flight, borrowed */
    GSource    *connector_refresh;
    /*
     * Matrix SSO and OIDC sign-ins in progress (daemon-matrix-sso.c).
     * Separate from connector_flows: those share one redirect port, and
     * a Matrix sign-in binds its own.
     */
    GHashTable *matrix_flows;      /* flow id -> MatrixFlow */
    gboolean    matrix_refreshing; /* a refresh worker is already running */
    gboolean    registry_refreshing; /* an import is already in flight */

    /*
     * The fleet coming up, one agent per idle turn.
     *
     * Autostart used to run inline in clawt_daemon_start(), which is
     * called before the main loop exists -- so for the whole time the
     * fleet took to provision, the daemon dispatched nothing.  No IPC
     * frame was answered, no signal source ran, and on ~30 container
     * agents that was minutes of a process that could not be talked to
     * and could not be asked to stop; systemd eventually escalated to
     * SIGABRT and the agents were SIGKILLed rather than stopped.
     */
    /* READY=1 and the watchdog; NULL unless clawt_daemon_run() made it. */
    ClawtSdNotify *sd_notify;

    GSource    *autostart_source;
    GPtrArray  *autostart_queue;   /* gchar*, agent ids, in order */
    guint       autostart_next;

    /*
     * The restored tasks' spend, read back at start on a worker
     * (seed_task_spend() in daemon-task.c).  Autostart waits for it, so
     * no agent takes a turn before every restored task's budget has its
     * figure; the guard refuses those tasks' messages until then.  The
     * serial tells a read that a stop (or another start) overtook it.
     */
    gboolean    autostart_after_seed;
    gboolean    spend_seed_pending;
    guint       spend_seed_serial;

    /*
     * The projects' month, read back at start on a worker too
     * (clawt_daemon_project_prime_spend(), VENTURE #718).  Autostart
     * waits for both reads.
     */
    gboolean    spend_prime_pending;
    guint       spend_prime_serial;

    /*
     * Restart recovery (VENTURE #230, daemon-task.c and daemon-replay.c).
     * restart_outward_tasks: ids of tasks whose cut turn had acted
     * outside the fleet, filled while the cut turns are settled and read
     * by the task reconciliation right after, which does not retry them.
     * restart_retries: tasks reconciliation re-queues, one per idle tick
     * from restart_retry_source so a long list does not hold the loop.
     */
    GHashTable *restart_outward_tasks;
    GQueue     *restart_retries;
    GSource    *restart_retry_source;

    /*
     * The stop drain (VENTURE #230, daemon-drain.c): on SIGTERM or
     * control.shutdown the fleet is held in memory, no new turn starts,
     * and the daemon quits when nothing is busy or the cap runs out.
     * stop_draining is the hold's flag; drain_cap fires at the cap and
     * drain_check is the idle that looks again after a turn ends.
     */
    gboolean    stop_draining;
    gint64      drain_started_at;
    GSource    *drain_cap;
    GSource    *drain_check;

    /*
     * Designs waiting to be reviewed.
     *
     * design.agent used to run the model, show a preview, and then --
     * when the person said yes -- run the model *again* with commit set.
     * The second run is a fresh conversation, so what was created was not
     * what was reviewed, which is the one thing the preview exists to
     * guarantee. The designer is kept here between the two steps instead.
     */
    GHashTable *drafts;          /* draft id -> ClawtAgentDesigner */

    /*
     * What each provider says it runs, cached.
     *
     * model.list used to ask the providers while the client waited, and
     * both the new-agent dialog and the agent inspector ask on every
     * build -- so pressing + or clicking an agent stalled for as long as
     * the slowest provider took. Warmed in the background instead, and
     * every request answers from here at once.
     */
    GHashTable *model_cache;     /* provider id -> GStrv (owned) */
    gint64      model_cache_at;  /* monotonic, when it was last warmed */

    /*
     * usage.providers: login id -> ClawtProviderUsageLogin, made on the
     * first request and refreshed only when a client asks, so a daemon
     * nobody looks at never spawns a CLI to read an allowance.
     */
    GHashTable              *provider_usage;
    ClawtProviderUsageQuery  provider_usage_query;

    /* ephemeral agents (0.55.0): the reap-reminder sweep */
    GSource                 *ephemeral_sweep;
    /*
     * Helpers whose start failed, keyed by id (VENTURE #721): how many
     * tries so far and the timer for the next.  Made at the first start.
     */
    GHashTable              *ephemeral_retries;
    /* a test's first retry delay in ms; 0 is the daemon's 5 s */
    guint                    ephemeral_retry_ms;
    /*
     * Set by a test: a spawned helper is made but not started, because
     * make test must not run an agent's CLI.  Never set by the daemon.
     */
    gboolean                 ephemeral_no_start;

    /*
     * How long clawt_daemon_run()'s stop waits on the store writer per
     * flush (VENTURE #719); 0 is CLAWT_STOP_STORE_WAIT_SECONDS.  A test
     * sets it lower.
     */
    guint                    stop_store_wait_seconds;

    /* direct character generation (0.60.0): test seams */
    struct _AiMediaGenerator *(*office_generator_factory)(ClawtDaemon *self);
    guint                    office_generate_poll_ms;
    /* tests: the Meshy/PixelLab client an agent's binding resolves to */
    struct _AiMediaGenerator *(*media_client_factory)(ClawtDaemon *self,
                                                      const gchar *service);
    /*
     * tests: the session inbox and mail-server requests go out on, so a
     * fixture can point it at a server on a unix socket (0.79.0)
     */
    SoupSession             *(*inbox_session_factory)(ClawtDaemon *self);

    /* the office (0.56.0): NULL unless office.enabled */
    ClawtOfficePresence     *office;
    gulong                   office_bus_handler;
    GSource                 *office_tick;
    guint                    office_flush;
    GPtrArray               *office_peers;      /* daemon-office-peers.c; NULL until asked */
    GSource                 *office_peer_tick;
    /* this fleet's id, made once in <state_dir>/fleet-id */
    gchar                   *fleet_id;

    /*
     * Federation (0.66.0, daemon-federation.c): all NULL unless
     * federation.enabled.  The id is the fingerprint of the fleet key's
     * first version and outlives a rotation.
     */
    ClawtFleetKey           *fed_key;
    guint                    fed_key_index;
    /*
     * The keys before it, by index (NULL where the archive is missing):
     * they prove which first key this fleet's id is the fingerprint of,
     * and speak to a peer a rotation has not reached yet.
     */
    GPtrArray               *fed_old_keys;    /* ClawtFleetKey* */
    GHashTable              *fed_untold;      /* alias -> the index of ours it knows, +1 */
    GHashTable              *fed_aliases;     /* alias -> the fleet id it belongs to */
    gchar                   *fed_fleet_id;
    ClawtFedRegistry        *fed_registry;
    /*
     * The registry's files and each link's Access secret are written on
     * one serial worker, never on the main context (VENTURE #406); the
     * secrets are read once at setup and kept here, alias -> secret.
     */
    struct _ClawtFedFiles   *fed_files;
    /* a federation.rotate_key is on the file worker (VENTURE #406) */
    gboolean                 fed_rotating;
    GHashTable              *fed_access;
    ClawtFedReplayGuard     *fed_guard;
    ClawtFedServer          *fed_server;
    GHashTable              *fed_links;       /* alias -> PeerState */
    GSource                 *fed_tick;
    GQueue                  *fed_audit;       /* JsonObject*, newest last */
    gulong                   fed_bus_handler; /* local changes -> roster pushes */
    GSource                 *fed_push_soon;   /* the debounce for those pushes */
    guint                    fed_roster_epoch;  /* moves when a roster would (#212) */
    guint                    fed_roster_builds; /* how many were built: for tests */
    GPtrArray               *fed_roster_snapshot;       /* RosterEntry*: the fleet, copied (#233) */
    guint                    fed_roster_snapshot_epoch; /* the epoch it was copied at */
    /*
     * Messages between fleets (0.68.0).  The outbox and the holds are
     * written through to <state_dir>/federation/, so a restart neither
     * loses a message nor leaves a held one unanswerable.
     */
    ClawtFedStore           *fed_store;       /* federation.db (0.73.0) */
    /*
     * log.db: the nonces and the audit, written on a thread of its own
     * (VENTURE #938).  What arrived and waits for its nonce is in
     * fed_arrivals, FedArrival in the order it came.
     */
    struct _ClawtFedLog     *fed_log;
    GQueue                  *fed_arrivals;
    GQueue                  *fed_audit_reads; /* ClawtIpcPending, in order */
    gboolean                 fed_closing;     /* takes nothing more */
    GPtrArray               *fed_outbox;      /* FedOut*, oldest first */
    GHashTable              *fed_holds;       /* decision id -> JsonObject */
    GHashTable              *fed_invites;     /* message id -> invites a reply */
    GHashTable              *fed_sent;        /* message id -> its room */
    gchar                   *fed_unsent;      /* the last message that could not be queued */
    const gchar             *fed_not_sent;    /* borrowed: a message being recorded, for this side only */
    GHashTable              *fed_heard;       /* alias + id of one handled -> what became of it */
    GHashTable              *fed_heard_counts; /* alias -> how many of those are its */
    GHashTable              *fed_room_depth;  /* fed: room -> last depth in */
    JsonObject              *fed_shares;      /* our room -> [aliases]: rooms we share (0.70.0) */
    GHashTable              *fed_room_seen;   /* fed: room -> unix seconds of its last word */
    GHashTable              *fed_task_seen;   /* federated task id -> last state published (+1) */
    GHashTable              *fed_post_authors; /* message id -> its author's signature block */
    /*
     * A shared room's message has one id in each fleet (each records its
     * own copy), so a reaction names it by the id the receiving fleet
     * knows.  Our id -> "alias\x1fwire id" for a message that came from
     * another fleet, and that wire id -> our id (Since 0.83.0).  Memory
     * only, bounded: a reaction on an old message from before a restart
     * names an id the far end may not know, and is refused there.
     */
    GHashTable              *fed_wire_of;
    GHashTable              *fed_local_of;

    /*
     * Who to tell when something is worth interrupting somebody for.
     *
     * Rebuilt on every reload, because that is when its credentials are
     * resolved -- see ClawtNotifier.
     */
    ClawtNotifier *notifier;

    /*
     * Turn hygiene: what stops a turn, and an exchange, going round for
     * ever.  See src/core/daemon-turn.c, which owns all of it.
     */
    ClawtRepeatWatch *repeats;      /* the same tool call, over and over */
    ClawtTurnWatch   *turn_watch;   /* agents.runtime.turn_timeout_seconds */
    ClawtTurnWatch   *room_watch;   /* rooms.turn_timeout_seconds */
    ClawtSteerQueue  *steers;       /* messages typed at a busy agent */
    GHashTable       *room_holder;  /* room id -> agent id holding its turn */

    /*
     * The steps of each room's running turn: room id -> GPtrArray of
     * ClawtTurnStep*.
     *
     * Kept only while the turn runs, and only so a client that opens a
     * room mid-turn is not left staring at a typing dot with no idea
     * what the agent has been doing.  Both clients rebuild a chat pane
     * when somebody switches rooms, so without this every switch throws
     * the running turn's history away.
     *
     * Never written to the transcript.  A step is not part of the
     * answer, and the last thing in a thread is what
     * clawt_task_manager_complete_on_turn_end() reads as a task's
     * result -- a persisted step would make "Ran 6 commands" the
     * reported outcome of a delegated task.
     *
     * Dropped by clawt_daemon_turn_settle_room(), which is the one
     * place a room's turn ends.
     */
    GHashTable       *room_steps;
    /*
     * room id -> the agent whose step first kept one there, for rooms the
     * daemon does not have: what ROOM_STEP_UNKNOWN_ROOMS is counted per
     * agent against (daemon-step.c, VENTURE #75), and the only agent
     * that may add to such a room's steps (VENTURE #88).
     */
    GHashTable       *room_steps_opener;

    /*
     * The parts of each turn's reply (VENTURE #194): "agent\nroom" ->
     * ReplyParts, see src/core/daemon-reply-parts.c.  What tells the
     * parts libreclaw sends one by one at a turn's end apart from the
     * last of them, which is the turn's answer.
     */
    GHashTable       *reply_parts;
    GHashTable       *turn_grace;   /* agent id -> GSource*, see arm_grace() */
    GSource          *turn_sweep;

    /*
     * The busy check: a silent turn whose process tree is using the CPU
     * is working (agents.runtime.busy_cpu_percent).  @turn_said is agent
     * id -> monotonic usec on the turn watch's clock of the last thing
     * the turn actually reported, which is what busy_max_seconds counts
     * from -- CPU never moves it, or a looping command would hold its
     * turn for ever.  @turn_pid_func answers an agent's root pid; NULL
     * asks the runtime, and a test puts a fake process table behind it.
     */
    /*
     * The sentinel (daemon-sentinel.c): the running `clawtilla sentinel`
     * child, if any, what the last one said when it failed, and -- for
     * tests -- the command to run instead of the CLI found beside us.
     */
    GSubprocess      *sentinel_child;
    gchar            *sentinel_error;
    gchar            *sentinel_command;

    ClawtBusyWatch   *busy_watch;
    /*
     * First-reply rescue (daemon-rescue.c): room turns that have shown
     * nothing yet, keyed agent and room.
     */
    ClawtRescueWatch *rescues;
    /*
     * Saved steps (daemon-steps.c): each agent's desktop input per
     * turn, and the agents a replay is running on now.
     */
    ClawtStepRecorder *step_recorder;
    GHashTable        *replays;
    GHashTable       *turn_said;
    gint            (*turn_pid_func)(ClawtDaemon *self, const gchar *agent_id);
    guint             turn_grace_seconds;

    /*
     * Ownership transfers waiting for the turn that asked for them, and
     * a receipt for every one that has finished.
     *
     * Durable because #ClawtTaskManager is not: after a restart these
     * receipts are the only answer clawtilla has to "what became of the
     * task I handed over", and an agent that reads silence as "it never
     * happened" hands the same work over twice.  See daemon-handoff.c.
     */
    ClawtHandoffStore *handoffs;

    /*
     * How far the operator has read in each conversation: one mark per
     * room in <state_dir>/reads.db.  The unread counts every client
     * draws are derived from it, so reading in one client clears the
     * count in all of them and the count survives a restart.  See
     * daemon-room.c and chat/clawt-read-store.h.
     */
    ClawtReadStore    *reads;

    /*
     * Named conversations with one agent (daemon-session.c):
     * <state_dir>/sessions.db.  session_drops waits on chat.session_drop
     * by envelope id.  sessions_clock is a test's "now", in seconds, and
     * 0 means the real clock.
     */
    ClawtSessionStore *sessions;
    GHashTable        *session_drops;
    /* Forks waiting on chat.session_forked, by envelope id (#152). */
    GHashTable        *session_forks;
    /*
     * A replayed fork's built preface, by room id, until it is spent:
     * a delivery the link refuses is handed again, and must not build
     * the whole history again (#152).
     */
    GHashTable        *session_prefaces;
    gint64             sessions_clock;

    /*
     * Hourly retry of a drop that could not be asked. Destroyed in
     * sessions teardown, including dispose of a daemon that never
     * started.
     */
    GSource           *sessions_sweep;

    /*
     * Each room's own directory (daemon-session-dir.c, VENTURE #213):
     * "agent\x1froom" -> its state, the jobs on workers, and the
     * ::task-changed handler that ends a task's room.
     */
    GHashTable        *session_dirs;
    guint              session_dirs_busy;
    GHashTable        *session_dirs_waiting;  /* tasks over, a turn left */
    gulong             session_dirs_task_handler;
    guint              session_dirs_wait_ms;        /* 0: the default */
    guint              session_dirs_retry_seconds;  /* 0: the default */

    /*
     * The fleet's notification list, and the mutes (daemon-notice.c,
     * core/clawt-notice-store.h): <state_dir>/notices.db, fed from this
     * daemon's own bus.  NULL when it would not open.  `notices_lapse`
     * fires when the soonest timed mute runs out; `notices_clock` is a
     * test's "now", in seconds, and 0 means the real clock.
     *
     * The file is written only on the store writer (VENTURE #369), so
     * the mutes -- read on every recorded event and by every notifier
     * -- are held here too: agent id -> gint64 until (0: until
     * unmuted), changed once the writer has committed the change.
     */
    ClawtNoticeStore  *notices;
    gulong             notices_bus_handler;
    GSource           *notices_lapse;
    gint64             notices_clock;

    /* Seconds a test puts the clock turns are charged by off by. */
    gint64             usage_clock_skew;
    GHashTable        *notices_mutes;

    /*
     * Deliveries the agent never took (daemon-untaken.c, VENTURE #429):
     * one timer per agent with a delivery waiting (agent id -> GSource,
     * owned), the bus handler that arms them, and a test's budget in
     * milliseconds (0: orchestration.untaken_delivery_seconds).
     */
    GHashTable        *untaken_timers;
    gulong             untaken_bus_handler;
    guint              untaken_budget_ms;

    /*
     * The provenance ledger (daemon-provenance.c, VENTURE #149):
     * <state_dir>/provenance.db, fed from turn steps, the bus's
     * computer.exec and the tools' tool.rpc calls.  NULL when it would
     * not open.  Pruned on the hourly task tick.
     */
    ClawtProvenance   *provenance;
    gulong             provenance_bus_handler;

    /*
     * How many `why` questions each agent has running (agent id ->
     * GUINT_TO_POINTER(count)), for the cap in daemon-provenance.c: each
     * holds a worker of the shared pool for as long as its git runs.
     * Main loop only.  NULL until the first question.
     */
    GHashTable        *why_running;

    /*
     * How many turn-end commit records (VENTURE #366) are on a worker
     * now: each reads the checkout's history with git and writes the
     * ledger, and a test waits for this to reach 0.  Main loop only.
     */
    guint              provenance_records_running;

    /*
     * Whether each agent has a profile picture (daemon-agent.c, VENTURE
     * #416): agent id -> what clawt_avatar_resolve_path() last said, and
     * what it was said about, so an agent listing does no stat() on the
     * daemon's context.  Main loop only.  NULL until first used.
     */
    GHashTable        *avatar_known;

    /*
     * Where clawt_daemon_notify() sends a notification instead of the
     * notifiers: a test's recorder, since a hermetic suite has nobody to
     * buzz.  NULL is the operator's path.
     */
    void             (*notify_sink)(ClawtDaemon       *self,
                                    ClawtNotification *notification,
                                    gpointer           user_data);
    gpointer           notify_sink_data;

    /*
     * Held agents (daemon-held.c): an agent whose every turn is refused,
     * by its own agent.failover "held".  held_wakes is agent id -> the
     * GSource that drains its mailbox when the hold runs out;
     * held_accounts is account key -> the pending or sent alert for it.
     * held_alert_delay_ms is how long an account must stay held before
     * it is alerted about; 0 is the default, two minutes.
     * held_wake_slice_ms is the longest one wake timer is armed for: a
     * longer hold is re-armed slice by slice.  0 is the default, a day;
     * a test sets it short to see a hold outlast several slices.
     */
    GHashTable        *held_wakes;
    GHashTable        *held_accounts;
    guint              held_alert_delay_ms;
    guint              held_wake_slice_ms;

    /*
     * Conditions agents asked to be told about, checked by code rather
     * than by waking the model.  One record per wait under
     * <state_dir>/waits, so they survive a restart.  See daemon-wait.c.
     */
    ClawtWaitManager  *waits;
    gulong             waits_changed_handler;

    /*
     * What agent.activity last said of each agent (agent id -> a
     * signature of activity, waits, label and since), so an event goes
     * out only when a row would change.  Made on first use; see
     * clawt_daemon_activity_refresh().
     */
    GHashTable        *activity_seen;

    /*
     * libresearch clients, keyed on agent, url and token reference, so a
     * secret behind a password manager is resolved once rather than on
     * every tool listing -- and a changed integration is a new key, not a
     * stale client.
     */
    GHashTable        *search_clients;
    ClawtSecretCache  *secrets;     /* daemon-secret.c; made on first use */
    GHashTable        *media_clients;    /* agent\x1fservice\x1furl\x1fkey -> AiMediaGenerator */
    JsonNode          *media_jobs;       /* "service:job" -> {agent, operation, prompt, created, saved} */
    SoupSession       *media_session;    /* fetches results: no credentials, bounded */

    /* Machines several agents share, keyed by computers: id. */
    GHashTable        *shared_computers;
    /* Who is driving each shared machine's one screen: id -> DriveLease. */
    GHashTable        *drive_leases;

    /*
     * daemon-rebuild.c: what runs an approved rebuild.  NULL is the
     * operator's path, clawt_daemon_computer_rebuild(); a test puts a
     * recorder here, since a hermetic suite has no machine to destroy.
     */
    ClawtDaemonRebuildFunc rebuild_func;
    gpointer               rebuild_func_data;
    /* Approvals waiting for their idle, so a stop cancels none twice. */
    GPtrArray             *rebuild_pending;
    /* Approvals whose machine is on the worker now; owned by its callback. */
    GPtrArray             *rebuild_running;
    GSource               *rebuild_idle;

    /* Calls waiting on an `ask`, keyed by decision id (daemon-policy.c). */
    GHashTable        *policy_waits;
    /* Calls a decision model is judging now; owned by its callback. */
    GPtrArray         *policy_reviews;
    /*
     * An AiDecider in place of defaults.policy.reviewer's, for a test: a
     * hermetic suite has no model to ask.
     */
    GObject           *policy_decider;
    GSource           *policy_tick;

    /* Idle agents put to sleep, and the day's spend (daemon-idle.c). */
    GSource           *idle_tick;
    GHashTable        *idle_started;   /* agent -> gint64: its start, or a
                                          later turn already read */
    gboolean           idle_reading;   /* a last-turn read is on a worker */
    GHashTable        *idle_stopped;   /* agents asleep until a message */
    gulong             idle_bus_handler;
    /* Stuck tasks: the watch and what feeds it (daemon-stuck.c). */
    ClawtStuckWatch   *stuck;
    gulong             stuck_bus_handler;
    GHashTable        *stuck_marked;   /* task ids carrying stuck_since */
    /* tests: whether an agent counts as running for a nudge; NULL reads it */
    gboolean         (*stuck_running_func)(ClawtDaemon *self,
                                           const gchar *agent_id);
    /* daemon-task.c: an answer from a waited-on agent ends the wait. */
    gulong             waits_bus_handler;
    /* daemon-task.c: the operator writing in a room reopens it. */
    gulong             reopen_bus_handler;
    /* pair_key() set: an answer queued, its wait not yet ended */
    GHashTable        *answers_due;

    /* The comment now ending a task's wait (daemon-task.c), or NULL. */
    gpointer           wait_answer;
    GHashTable        *answers_by_pair;

    /* daemon-browser.c: every browser session, made on an agent's first call */
    ClawtBrowserManager *browsers;
    gulong             browser_bus_handler;
    gboolean           handoff_pumping;

    /* Standing work, and when it is next due. */
    ClawtRoutineRunner *routines;

	/*
	 * Broken runs, filed and reported to whoever leads the team
	 * (orchestration.incidents).  Built once the router exists, and
	 * cleared before it.  agent_last_state remembers each agent's
	 * previous state, which is what tells a crash (running -> error)
	 * from a start that never got that far.
	 */
	ClawtIncidentDesk *incidents;
	GHashTable        *agent_last_state;

	/*
	 * daemon-routine.c: routine runs waiting to hear whether their
	 * agent's computer came up, keyed agent -> (routine -> gint64 run
	 * time in microseconds); the agents whose computer last refused to
	 * start, with why; and the ones a routine is already starting again,
	 * so two routines due in one tick do not start one agent twice.
	 */
	GHashTable        *routine_starts;
	GHashTable        *routine_computer_down;
	GHashTable        *routine_waking;

    /*
     * Which agents are being held, and what to put back afterwards.
     *
     * Always built, never NULL: "there is no hold" is a state this
     * object holds rather than an absence a reader has to check for, and
     * it is what remembers the running set across the restart the hold
     * exists to serve.  See src/agent/clawt-hold.c.
     */
    ClawtHold *hold;

    /*
     * Whether a newer clawtilla exists.
     *
     * Built only when daemon.update_check is on, because it is the one
     * thing here that reaches the network without somebody asking it to.
     * NULL is the ordinary case and every reader has to expect it.
     */
    ClawtUpdateCheck *updates;

    /*
     * Work started by something happening elsewhere.
     *
     * The store is built whether or not the receiver is: it holds each
     * trigger's endpoint and its receipts, and `clawtilla trigger list`
     * has to be able to print an address before anybody turns the
     * listener on. The ingress is NULL unless daemon.webhook_enabled.
     */
    ClawtTriggerStore   *trigger_store;
    ClawtWebhookIngress *ingress;
    GHashTable          *trigger_secrets; /* trigger id -> kept secret, resolve in flight */

    /*
     * VENTURE's staged writes, as decisions.
     *
     * Built whether or not a venture connector is configured, because
     * whether one *is* changes on a reload and the bridge is what asks
     * -- it simply arms no timer when nothing is bound, so a fleet that
     * has never heard of venture pays nothing for it.
     */
    ClawtVentureBridge  *venture;

    /*
     * The business-event catch-up for `provider: venture` triggers with
     * a `replay_connector`.  Opaque here; daemon-venture.c owns it.
     */
    struct _ClawtVentureReplay *venture_replay;

    /*
     * Tasks copied into VENTURE tickets (0.44.0): the mirror, the
     * `task-changed` handler that wakes it, and each directory's git
     * remotes for ten minutes.  daemon-venture-mirror.c owns them.
     */
    ClawtVentureMirror  *venture_mirror;
    gulong               mirror_task_handler;
    GHashTable          *mirror_remotes;

    /*
     * Grok bots: the job store, the POSTs in flight and the deadline
     * sweep.  Opaque here; daemon-grok.c owns it.
     */
    struct _ClawtDaemonGrok *grok;

    /* Pods that watch the fleet and act on it. */
    ClawtAutomation *automation;

    /*
     * The fleet's skills, scanned once and watched.
     *
     * One library for the whole daemon rather than one per agent: a
     * skill lives in exactly one directory and is linked into whichever
     * workspaces need it, so a second scan would be a second answer
     * about the same files.  %NULL when `skills.enabled` is off, which
     * every caller has to treat as "no skills" rather than as an error
     * -- the feature is opt-out and a fleet that never wanted it should
     * pay nothing for it.
     */
    ClawtSkillLibrary *skills;
    gboolean           packs_recovered;  /* clawt_fleet_pack_recover() ran */

    /*
     * Skills agents have proposed, under <state_dir>/skill-proposals.
     * Kept whether or not skills are enabled, so turning them off does
     * not lose a draft somebody has not reviewed yet; the tool is simply
     * not offered while there is no library.
     */
    ClawtSkillProposals *skill_proposals;

    /*
     * Recordings, and the drafts written from them.
     *
     * Built on first use rather than at start: a fleet that never
     * teaches a task pays nothing, and the tables are the only state
     * either half needs. See src/core/daemon-teach.c.
     */
    GHashTable *teach_recorders;  /* id -> ClawtTeachRecorder */
    GHashTable *teach_drafts;     /* id -> ClawtSkillSynthesizer */
    /* a skill test's run task id -> the scratch agent's id (0.50.0) */
    GHashTable *scratch_agents;

    /*
     * Rehearsals (VENTURE #148, daemon-rehearsal.c): id -> rehearsal,
     * those this daemon ran.  Finished ones on disk are read from there.
     * The flags are test doors: register copies without starting a
     * process, answer "is bwrap here" without looking, and run this
     * command (not owned) as a copy's connector relay instead of
     * `clawtilla connector relay`.
     */
    GHashTable *rehearsals;
    guint       rehearsal_prune_id;
    gboolean    rehearsal_no_start;
    gboolean  (*rehearsal_bwrap_probe)(void);
    gchar     **rehearsal_relay_argv;

    gchar   *libreclaw_binary;
    gchar   *state_dir;

    /*
     * An exclusive flock on <state_dir>/daemon.lock, held for the life of
     * the daemon.  See acquire_state_lock().
     */
    gint     state_lock_fd;
    gchar   *link_socket;

    /*
     * Where a file an agent sent its operator is kept, so `attachment.get`
     * can serve the bytes to a client that may be on another machine.
     */
    gchar   *attachment_dir;
    gint64   attachments_swept_at;  /* when unnamed copies were last removed */

    /*
     * Files a client has begun and not finished sending: upload id to
     * daemon-attachment.c's record of it, made at the first one.
     */
    GHashTable *attachment_uploads;
    gulong      attachment_closed_handler;

    /*
     * `runtime.network: gated` and `none`: the egress gate and the
     * provider-key broker, both made the first time an agent needs one
     * (daemon-egress.c), never at daemon start.
     */
    ClawtEgressGate   *egress_gate;

    /*
     * Carries refreshed tokens between the live CLI logins and confined
     * agents' own copies.  Made at the first confined start.
     */
    ClawtLoginSync    *login_sync;
    ClawtEgressBroker *egress_broker;

    /*
     * The integration broker (daemon-broker.c): made when `broker.enabled`
     * is first seen on, never otherwise.
     */
    ClawtBroker       *broker;

    /*
     * broker.serve and broker.public_url (daemon-broker.c, 0.80.0): what
     * the last reconcile found, a reconcile in flight, the requests
     * waiting on it, and the minute timer that rechecks for Funnel.
     */
    gchar             *broker_serve_state;
    gchar             *broker_serve_detail;
    gboolean           broker_serve_busy;
    gboolean           broker_serve_again;
    GPtrArray         *broker_serve_waiting;
    GSource           *broker_serve_recheck;
    GCancellable      *broker_serve_cancel;

    /*
     * Agents' inboxes (daemon-inbox.c, 0.79.0): the store and the service
     * are made at setup; the session on first need.  inbox_prints holds
     * each account's fingerprint, so a reload rebuilds only what changed.
     */
    ClawtInboxStore   *inbox_store;
    ClawtInboxService *inbox_service;
    SoupSession       *inbox_session;
    GHashTable        *inbox_prints;

    /*
     * The fleet's Stalwart (daemon-mailserver.c): a broker with the
     * mail-server flavour, made when `mailserver.mode` is first seen
     * managed.  configured says the server answered its setup since it
     * last came up; note is what went wrong with that, for status.
     */
    ClawtBroker       *mailserver;
    SoupSession       *mailserver_session;
    gboolean           mailserver_configuring;
    gboolean           mailserver_configured;
    gchar             *mailserver_note;
    guint    sweep_source_id;

    /* The container sampler (daemon-usage.c). */
    guint    usage_source_id;
    gboolean usage_in_flight;
    gulong   usage_event_handler;

    /*
     * Matrix device verifications the agents report, and the requests
     * waiting on their answers (daemon-matrix-verify.c, VENTURE #476).
     * In memory only: libreclaw sends every open flow again after each
     * hello, and a flow outlives neither end.
     */
    struct _ClawtMatrixVerify *matrix_verify;

    /*
     * The clawtilla_matrix_* calls waiting on an agent's answer
     * (daemon-matrix-tools.c, VENTURE #735).  In memory only: a call
     * waits on one link and ends with it.
     */
    struct _ClawtMatrixTools *matrix_tools;

    gboolean running;
};

/*
 * How many designs may sit unreviewed at once.  Small on purpose: a
 * draft is a step in a conversation somebody is having right now, not
 * something to accumulate.
 */
#define MAX_PENDING_DRAFTS (8)

/*
 * How long a cached model list is trusted.
 *
 * Providers add models in weeks, not minutes, so this only has to be
 * short enough that a daemon left running for days notices.
 */
#define MODEL_CACHE_TTL_SECONDS (6 * 60 * 60)

/*
 * A flow in progress.
 *
 * Authorising takes as long as a person takes, which is far longer than
 * an IPC request may block -- so `connector.begin` answers as soon as
 * there is something to show them, and `connector.await` is the deferred
 * one that finishes when they have done it.  Splitting it in two is what
 * lets a client display the code the instant it exists rather than after
 * the whole thing has completed, which would be no use to anybody.
 */
typedef struct {
    ClawtDaemon     *daemon;      /* not owned; the daemon outlives a flow */
    gchar           *id;
    gchar           *name;
    gchar           *token_url;
    gchar           *client_id;
    gchar           *client_secret;
    gchar           *verifier;
    gchar           *redirect_uri;
    gchar           *resource;     /* RFC 8707; NULL for a configured flow */
    gboolean         basic_auth;   /* client_secret_basic at the token endpoint */
    ClawtIpcPending *waiter;
    gboolean         settled;
    gboolean         ok;
    gchar           *message;
    gint64           settled_at;
    GCancellable    *redirect_cancel;  /* its loopback wait, while it has one */
    gchar           *server;       /* clawt_connector_server_id() at the start */
    GCancellable    *poll_cancel;  /* a device sign-in's polling, else NULL */
    gchar           *secret_ref;   /* where its client_secret is, or NULL */
} ConnectorFlow;

/*
 * What a loopback wait is handed instead of the flow: the flow is looked
 * up again when the wait ends, because a newer sign-in may have replaced
 * it, and the daemon may be gone by the time the cancelled wait reports.
 */
typedef struct {
    GWeakRef  daemon;
    gchar    *flow_id;
} ConnectorRedirectRef;

ConnectorRedirectRef *clawt_daemon_connector_redirect_ref_new(ClawtDaemon *self,
                                                              const gchar *flow_id);
void clawt_daemon_connector_cancel_redirects(ClawtDaemon *self, const gchar *except_id);

/*
 * The client waiting to be shown a user code.
 *
 * Separate from the flow because it is answered once, the moment the
 * provider hands over the codes -- long before the flow itself settles.
 */
typedef struct {
    ConnectorFlow   *flow;
    ClawtIpcPending *pending;
} BeginWait;

typedef struct {
    gchar           *name;
    ClawtIpcPending *pending;

    /* The grant to withdraw, kept while the client secret is asked for. */
    ClawtOauthToken *token;
    gchar           *revoke_url;
    gchar           *client_id;
    ClawtSecretRef  *secret_ref;    /* nullable */
    gchar           *client_secret; /* nullable: a registered client's */
    gboolean         basic;
} RevokeJob;

/*
 * A renewal, which may or may not have somebody waiting on it: the timer
 * starts these with no client attached, and `connector.refresh` starts
 * one with a deferred request to answer.
 *
 * One is out for a credential at a time (self->connector_renewals): a
 * provider that rotates refresh tokens takes the second use of one for
 * theft and withdraws the grant.  Whoever asks meanwhile is answered with
 * the one that is out.
 */
typedef struct {
    ClawtDaemon     *daemon;    /* weak: NULL once the daemon has gone */
    gchar           *name;
    ClawtOauthToken *sent;      /* what is being renewed, as it was read */
    GPtrArray       *pending;   /* ClawtIpcPending*: who asked, if anybody */
} RefreshJob;

/*
 * `connector.registry_refresh`'s own deferred request.  The periodic
 * sweep import shares the same underlying refresh and completion
 * bookkeeping (clawt_daemon_registry_refresh_landed()) but has no
 * request to answer, so it is not built out of this struct at all.
 */
typedef struct {
    ClawtDaemon     *daemon;
    ClawtIpcPending *pending;
} RegistryRefreshJob;

typedef struct {
    gchar    *name;
    gchar    *type_id;
    gboolean  ok;
    gchar    *message;
} HealthResult;

typedef struct {
    ClawtIpcPending *pending;
    GPtrArray       *checks;    /* ClawtIntegrationBinding* */
    GPtrArray       *results;   /* HealthResult* */
    guint            timeout;
    guint            next;
    ClawtDaemon     *daemon;    /* not owned: it outlives every run */
} HealthRun;

typedef struct {
    ClawtDaemon     *daemon;      /* unowned; it outlives the request */
    ClawtIpcPending *pending;
    gchar           *name;
    gchar           *agent_id;
    gchar           *homeserver;
} MatrixLogin;

/*
 * One operator-run command, waiting for its own answer.
 *
 * `computer.exec` used to run on the daemon's main context and answer
 * from there, so a command from the CLI blocked every other agent's
 * messages, task delivery and timers for as long as it took -- up to the
 * advertised 120 second default.  The tool path had already been moved
 * off the loop; this is the same defect reached from the caller most
 * likely to run something long on purpose.
 */
typedef struct {
    ClawtDaemon     *daemon;     /* reffed: the trail is written at the end */
    ClawtIpcPending *pending;
    ClawtComputer   *computer;   /* reffed: the agent may stop meanwhile */
    gchar           *agent_id;
    gchar           *command;
    gchar           *by;         /* clawt_daemon_request_actor() */
} ExecJob;

typedef struct {
    ClawtDaemon            *daemon;
    ClawtIpcPending        *pending;
    ClawtComputer          *computer;   /* reffed: the agent may stop */
    gchar                  *agent_id;
    gchar                  *owner;      /* the machine, in machines_busy */
    ClawtComputerLifecycle  op;
    gboolean                removes;
} LifecycleJob;

/* ── Helpers the family files build their replies with ───────────── */

/*
 * @self may be NULL, which leaves out what only the daemon knows: the
 * activity members (clawt_daemon_activity_add_members()).
 */
void
clawt_daemon_add_agent_object(ClawtDaemon *self, JsonBuilder *builder,
                              ClawtAgent *agent);

void
clawt_daemon_add_agent_settings(JsonBuilder *builder, ClawtAgent *agent);

void
clawt_daemon_add_binding_object(JsonBuilder *builder,
                                ClawtIntegrationBinding *binding);

void
clawt_daemon_add_decision_object(JsonBuilder   *builder,
                                 ClawtDecision *decision,
                                 gint64         now);

void
clawt_daemon_add_integration_object(JsonBuilder            *builder,
                                    ClawtConfig            *config,
                                    ClawtIntegrationConfig *instance,
                                    const gchar            *agent_id);

void
clawt_daemon_add_key_array(JsonBuilder *builder, const gchar *member,
                           const gchar *const *keys);

void
clawt_daemon_add_mailbox_item(JsonBuilder *builder, ClawtMailboxItem *item);

void
clawt_daemon_add_render_refusals(JsonBuilder *builder, GPtrArray *refusals);

void
clawt_daemon_add_string_array(JsonBuilder *builder, const gchar *name,
                              const gchar * const *items);

void
clawt_daemon_add_string_member(JsonBuilder *builder, const gchar *name,
                               const gchar *value);

/* For an agent that asks, another fleet's words in it are fenced. */
void
clawt_daemon_add_task_object(JsonBuilder *builder, ClawtTask *task);

/* As it is written, whoever asks: for a caller that cuts it to size first. */
void
clawt_daemon_add_task_object_raw(JsonBuilder *builder, ClawtTask *task);

/* daemon-fed-words.c: each does nothing unless an agent made the request. */

/* Whether the request being answered is an agent's: its socket's, or its CLI's. */
gboolean clawt_daemon_agent_is_asking(void);

/* A task object, whole or some of its members. */
void clawt_daemon_fence_task(JsonObject *object, ClawtTask *task);

/* The notes or the journal of @task, changed in place and returned. */
JsonNode *clawt_daemon_fence_notes(JsonNode *notes, ClawtTask *task);
JsonNode *clawt_daemon_fence_journal(JsonNode *journal, ClawtTask *task);

void clawt_daemon_fence_incident(ClawtDaemon *self, JsonObject *object);
void clawt_daemon_fence_decision(ClawtDaemon *self, JsonObject *object);

/* (transfer full): @text, on one line under @alias's name for an agent. */
gchar *clawt_daemon_fed_line(const gchar *alias, const gchar *text, guint max);

/* (transfer full) (nullable): the fleet whose words the question @id holds. */
gchar *clawt_daemon_federation_hold_alias(ClawtDaemon *self, const gchar *id);

/*
 * Every member clawt_daemon_add_task_object() can write, NULL-terminated:
 * what task.list's `fields` chooses from.
 */
const gchar * const *
clawt_daemon_task_object_fields(void);

const ClawtSchemaEntry *
clawt_daemon_agent_setting_entry(const gchar *key);

gboolean
clawt_daemon_apply_integration_fields(ClawtConfig             *config,
                                      ClawtIntegrationConfig  *instance,
                                      JsonObject              *payload,
                                      GError                 **error);

gboolean
clawt_daemon_authenticate_agent(const gchar *agent_id, const gchar *token,
                                gpointer user_data);

/*
 * clawt_daemon_note_agent_token:
 * @self: the daemon
 * @agent_id: whose token
 * @token: (nullable): the token the render worker read or minted; NULL
 *   leaves what is known as it is
 *
 * Main context only.  What clawt_daemon_authenticate_agent() checks
 * against from now on: a token replaced on disk and found by a render
 * replaces the old one, which is refused from then on.
 */
void
clawt_daemon_note_agent_token(ClawtDaemon *self, const gchar *agent_id,
                              const gchar *token);

/*
 * clawt_daemon_forget_agent_token:
 * @self: the daemon
 * @agent_id: whose token
 *
 * Drops an agent's token, for an agent whose files were removed.
 */
void
clawt_daemon_forget_agent_token(ClawtDaemon *self, const gchar *agent_id);

/*
 * ClawtAgentPurge:
 *
 * Paths of one agent's files, copied while its config entry still
 * exists (VENTURE #465).  The trees are removed later, on the store
 * writer's remover thread, after the mailbox close for that agent is
 * already queued.
 */
typedef struct _ClawtAgentPurge ClawtAgentPurge;

/*
 * ClawtAgentPurgeDone:
 * @ok: %TRUE when every tree was removed
 * @was_linked: the workspace was a symlink; only the link was removed
 * @error: (nullable): why a tree stayed, when @ok is %FALSE
 * @data: what was given to clawt_daemon_agent_purge_finish_then()
 *
 * Runs on the daemon's context once the trees are gone.  Not called
 * when the purge was cancelled, or when the context is gone first.
 */
typedef void (*ClawtAgentPurgeDone)(gboolean      ok,
                                    gboolean      was_linked,
                                    const GError *error,
                                    gpointer      data);

/* What is being done to a machine while nothing else may be. */
typedef enum {
    CLAWT_MACHINE_REBUILD,
    CLAWT_MACHINE_START,      /* computer.start; an agent's own start is not */
    CLAWT_MACHINE_RESTART,
    CLAWT_MACHINE_STOP,
    CLAWT_MACHINE_TEARDOWN
} ClawtMachineWork;

/*
 * The name of the machine @agent_id is on, as its computer carries it:
 * its own id, or a shared machine's.  Read while it has a config entry.
 *
 * Returns: (transfer full): the name
 */
gchar *clawt_daemon_machine_owner(ClawtDaemon *self, const gchar *agent_id);

/*
 * %FALSE with @error while @agent_id's machine is being rebuilt, stopped
 * or removed: nothing may start on it, or do anything else to it.
 */
gboolean clawt_daemon_machine_check_free(ClawtDaemon *self,
                                         const gchar *agent_id,
                                         GError     **error);

/*
 * The same for a start of the agent, which may join a machine that
 * computer.start is bringing up.
 */
gboolean clawt_daemon_machine_check_startable(ClawtDaemon *self,
                                              const gchar *agent_id,
                                              GError     **error);

/* The machine is @work's from here to clawt_daemon_machine_release(). */
void clawt_daemon_machine_take(ClawtDaemon *self, const gchar *owner,
                               ClawtMachineWork work);

/*
 * Takes the machine and calls @run, now or when whoever has it is done:
 * two verbs at one machine at once is a removal racing a stop.
 */
void clawt_daemon_machine_queue(ClawtDaemon *self, const gchar *owner,
                                ClawtMachineWork work,
                                void (*run)(gpointer data), gpointer data);

/* Its next in line runs, or it is free. */
void clawt_daemon_machine_release(ClawtDaemon *self, const gchar *owner);

/* Starts the agents whose start was kept until their machine was free. */
void clawt_daemon_start_the_waiting(ClawtDaemon *self);

/* Whether a start of @agent_id nobody has stopped is on its way. */
gboolean clawt_daemon_start_pending(ClawtDaemon *self, const gchar *agent_id);

/* Told how taking a machine down went: @error is %NULL when it is gone. */
typedef void (*ClawtDaemonComputerDown)(ClawtDaemon  *self,
                                        const GError *error,
                                        gpointer      data);

/*
 * clawt_daemon_computer_down_then:
 * @owner: the machine's name (clawt_daemon_machine_owner())
 * @teardown: destroy it (clawt_computer_teardown()), or only stop it
 * @func: (nullable): told how it went
 *
 * Takes @computer down on a worker (clawt_computer_lifecycle_async()),
 * and calls @func on the daemon's context: podman and libvirt answer when
 * they answer.  Meanwhile nothing starts on the machine, and one already
 * being rebuilt or taken down is waited for first.
 */
void clawt_daemon_computer_down_then(ClawtDaemon             *self,
                                     const gchar             *owner,
                                     ClawtComputer           *computer,
                                     gboolean                 teardown,
                                     ClawtDaemonComputerDown  func,
                                     gpointer                 data,
                                     GDestroyNotify           destroy);

/*
 * Whether @agent_id is not settled: the agent that had it is still losing
 * its machine or its files, or a rename is under way from it or to it.
 *
 * Returns: %TRUE with @error set when it is refused
 */
gboolean clawt_daemon_id_refusal(ClawtDaemon *self, const gchar *agent_id,
                                 GError **error);

/*
 * Whether @agent_id's machine and files may still change hands under
 * whoever takes them now: a start is on its way, a stop is still taking
 * its machine down, or clawt_daemon_id_refusal().  The agent's state says
 * STOPPED in all of them, so what needs a stopped agent asks this too.
 *
 * Returns: %TRUE with @error set when it is refused
 */
gboolean clawt_daemon_agent_unsettled(ClawtDaemon *self,
                                      const gchar *agent_id,
                                      GError     **error);

/*
 * The computer that is @agent_id's alone, made from its configuration
 * when it has not been started: %NULL for none and for a shared one.
 *
 * Returns: (transfer full) (nullable): the computer
 */
ClawtComputer *clawt_daemon_agent_own_computer(ClawtDaemon *self,
                                               const gchar *agent_id);

/*
 * Stops the starts of @agent_id still on their way, and destroys a
 * machine one of them brings up all the same.
 */
void clawt_daemon_starts_teardown(ClawtDaemon *self, const gchar *agent_id);

/* Told when an agent, and its machine, are down. */
typedef void (*ClawtDaemonAgentStopped)(ClawtDaemon *self,
                                        const gchar *agent_id,
                                        gboolean     was_running,
                                        gpointer     data);

/*
 * clawt_daemon_stop_agent() with its machine, waiting for neither: a
 * start of the agent is refused until @func has been called.  An agent
 * already on its way down is stopped once, and every @func told then.
 * With nothing running, @func is called before this returns.  The last
 * word: a restart or a reset of the agent under way comes to nothing.
 *
 * What everything on the daemon's loop stops an agent with.
 *
 * Returns: %TRUE if it was running, or on its way up
 */
gboolean clawt_daemon_stop_agent_then(ClawtDaemon             *self,
                                  const gchar             *agent_id,
                                  ClawtDaemonAgentStopped  func,
                                  gpointer                 data,
                                  GDestroyNotify           destroy);

/*
 * clawt_daemon_stop_agent_for_good(), without its machine, waiting for
 * nothing.  @func as in clawt_daemon_stop_agent_then().
 */
void clawt_daemon_stop_agent_for_good_then(
                                  ClawtDaemon             *self,
                                  const gchar             *agent_id,
                                  const gchar             *why,
                                  ClawtDaemonAgentStopped  func,
                                  gpointer                 data,
                                  GDestroyNotify           destroy);

/* The first half of a restart or a reset: daemon-relaunch.c alone. */
gboolean clawt_daemon_stop_agent_to_relaunch(
                                  ClawtDaemon             *self,
                                  const gchar             *agent_id,
                                  gboolean                 stop_machine,
                                  ClawtDaemonAgentStopped  func,
                                  gpointer                 data);

/* Whether @agent_id is on its way down, and not to come up again. */
gboolean clawt_daemon_stop_underway(ClawtDaemon *self, const gchar *agent_id);

/* agent.restart over a connection: deferred, so always %NULL. */
JsonNode *clawt_daemon_restart_agent_answering(ClawtDaemon *self,
                                               JsonNode    *request,
                                               const gchar *agent_id);

/* The same with nobody told: a failure is warned about. */
void clawt_daemon_restart_agent(ClawtDaemon *self, const gchar *agent_id);

/* agent.reset: %NULL when it is answered later. */
JsonNode *clawt_daemon_reset_agent_answering(ClawtDaemon *self,
                                             JsonNode    *request,
                                             const gchar *agent_id);

/*
 * @agent_id has been stopped, or is going: a restart or a reset of it
 * under way ends with it down, and one waiting its turn does not happen.
 */
void clawt_daemon_relaunch_call_off(ClawtDaemon *self, const gchar *agent_id);

/* %TRUE with @error set while one of them is not ready for a start. */
gboolean clawt_daemon_relaunch_refusal(ClawtDaemon  *self,
                                       const gchar  *agent_id,
                                       GError      **error);

/*
 * Whether a reset has stopped @agent_id and is clearing its files, with
 * the machine it was running on left up for the start that follows.
 */
gboolean clawt_daemon_relaunch_holds_machine(ClawtDaemon *self,
                                             const gchar *agent_id);

/* The daemon is stopping: everybody waiting on one is told so. */
void clawt_daemon_relaunch_teardown(ClawtDaemon *self);

/* agent.stop, and agent.restart when @restart: answered once it is so. */
JsonNode *clawt_daemon_stop_agent_answering(ClawtDaemon *self,
                                            JsonNode    *request,
                                            const gchar *agent_id,
                                            gboolean     restart);

/*
 * clawt_daemon_dup_agent_kept_path:
 * @self: the daemon
 * @nth: which of them, from 0
 * @agent_id: the agent
 *
 * What is kept under the state directory by an agent's id, outside its
 * state directory, its workspace and the transcripts.  One list for the
 * rename, which moves each, and the purge, which removes each: the next
 * agent given the id would take over whatever either of them missed.
 *
 * Returns: (transfer full) (nullable): the path, which need not exist, or
 *   %NULL past the last
 */
gchar *clawt_daemon_dup_agent_kept_path(ClawtDaemon *self,
                                        guint        nth,
                                        const gchar *agent_id);

/*
 * clawt_daemon_agent_purge_begin:
 * @self: the daemon
 * @config: the agent, still in the configuration
 * @error: (out) (optional): why the paths could not be taken
 *
 * Copies the workspace, state directory and transcript directory off
 * @config and tells the render worker to drop this agent's plans.
 * Does not delete anything: the caller drops the agent (so its
 * mailbox close is queued) and then finishes the purge.
 *
 * Returns: (transfer full) (nullable): the snapshot, or %NULL
 */
ClawtAgentPurge *clawt_daemon_agent_purge_begin(ClawtDaemon      *self,
                                               ClawtAgentConfig *config,
                                               GError          **error);

/* The same for an agent the configuration no longer has. */
ClawtAgentPurge *clawt_daemon_agent_purge_begin_at(ClawtDaemon  *self,
                                                   const gchar  *agent_id,
                                                   const gchar  *workspace,
                                                   GError      **error);

/*
 * Writes down what the removal of @config's agent is about to destroy,
 * before its entry goes: a daemon that stops in between finishes it at its
 * next start (daemon-teardown.c, VENTURE #1014).  @computer is the machine
 * to destroy, or %NULL; @files whether its files go.  On %FALSE nothing
 * may be removed.
 *
 * Forgotten when the agent stays after all, adopted when an agent has its
 * id again, which is said in the log; struck off as the machine and the files go.  @error is why the machine did not,
 * and keeps it on the record.
 */
gboolean clawt_daemon_teardown_record(ClawtDaemon      *self,
                                      ClawtAgentConfig *config,
                                      ClawtComputer    *computer,
                                      gboolean          files,
                                      GError          **error);
void clawt_daemon_teardown_forget(ClawtDaemon *self, const gchar *agent_id);
void clawt_daemon_teardown_adopted(ClawtDaemon *self, const gchar *agent_id);
void clawt_daemon_teardown_computer_done(ClawtDaemon  *self,
                                         const gchar  *agent_id,
                                         const GError *error);
/* Struck off without @error, and with CLAWT_ERROR_INVALID_ARGUMENT, which is a
 * path outside the roots; with any other something is left, so it stays. */
void clawt_daemon_teardown_files_done(ClawtDaemon  *self,
                                      const gchar  *agent_id,
                                      const GError *error);

/* Finishes, or reports, every removal an earlier daemon left. */
void clawt_daemon_teardowns_resume(ClawtDaemon *self);

/* Drops a snapshot that will not be finished.  Clears the render skip. */
void clawt_daemon_agent_purge_cancel(ClawtDaemon     *self,
                                    ClawtAgentPurge *purge);

/*
 * clawt_daemon_agent_purge_finish:
 * @was_linked: (out) (optional): set when the workspace was a symlink
 *
 * Removes the snapshotted trees on the remover's thread and waits until
 * that is done, or until the limit of a daemon on its way out
 * (clawt_store_writer_set_flush_limit()), which is CLAWT_ERROR_TIMEOUT:
 * the removal goes on, and its teardown record is to stay.  A blocking wait: in-process callers only (a test,
 * anything with no connection to answer later).  A request over a
 * socket uses clawt_daemon_agent_purge_finish_then() instead.
 * Frees @purge.
 *
 * Returns: %TRUE when every tree is gone
 */
gboolean clawt_daemon_agent_purge_finish(ClawtDaemon      *self,
                                        ClawtAgentPurge  *purge,
                                        gboolean         *was_linked,
                                        GError          **error);

/*
 * Queues the removal and returns.  @done runs on the daemon's context
 * with the outcome; @destroy releases @data after @done, or instead of
 * it when the context is gone first.  Frees @purge from that callback.
 */
void clawt_daemon_agent_purge_finish_then(ClawtDaemon         *self,
                                         ClawtAgentPurge     *purge,
                                         ClawtAgentPurgeDone  done,
                                         gpointer             data,
                                         GDestroyNotify       destroy);

/*
 * Queues the removal and returns.  A failure is logged.  No callback.
 * For a caller on the serving loop that must not wait (the reap hook).
 */
void clawt_daemon_agent_purge_detach(ClawtDaemon     *self,
                                    ClawtAgentPurge *purge);

/*
 * clawt_daemon_purge_two_dirs:
 * @agent_id: whose render must already be skipped
 * @workspace: (nullable): removed when @workspace_root is set
 * @state_dir: (nullable): removed when @state_root is set
 *
 * Off this thread: wait until this agent's render has finished, remove
 * both trees (a failure of one does not skip the other), then clear the
 * skip.  Never blocks.  A failure is logged.  For a scratch
 * agent and a rehearsal copy, whose caller is an idle on the loop and
 * must not wait.
 */
void clawt_daemon_purge_two_dirs(ClawtDaemon *self,
                                const gchar *agent_id,
                                const gchar *workspace,
                                const gchar *workspace_root,
                                const gchar *what_workspace,
                                const gchar *state_dir,
                                const gchar *state_root,
                                const gchar *what_state);

gboolean
clawt_daemon_quit_idle(gpointer user_data);

/* clawt_daemon_request_stop(@user_data, FALSE) from an idle source. */
gboolean
clawt_daemon_request_stop_idle(gpointer user_data);

gint
clawt_daemon_compare_by_order(gconstpointer a, gconstpointer b,
                              gpointer user_data);

gboolean
clawt_daemon_computer_stop_removes(ClawtAgentConfig *config);

/*
 * Defined in daemon-computer.c.  One line per agent whose kept container
 * was removed and made again since this daemon started -- adopted from
 * an earlier run and found not to match its config -- naming the agent,
 * the container, when and why.  For team.list's warnings, the Fleet
 * page's channel.  NULL when there is nothing to say.
 */
GStrv
clawt_daemon_container_recreate_notes(ClawtDaemon *self);

/*
 * The same for one agent's computer, or NULL: the sentence agent.list
 * reports as computer_recreated.
 */
const gchar *
clawt_daemon_container_recreate_note(ClawtAgent *agent);

/*
 * Called once a secret has answered, on the daemon's context, or at once
 * when it needed no wait.  @stopped: the daemon was stopped meanwhile, so
 * nothing may act.  @data is @func's to free either way.
 */
typedef void (*ClawtDaemonSecretFunc)(ClawtDaemon *self, gboolean stopped,
                                      gpointer data);

ClawtIntegrationBinding *
clawt_daemon_connector_binding(ClawtDaemon               *self,
                               const gchar               *name,
                               const ClawtConnectorInfo **out_info,
                               GError                   **error);

/*
 * The reference to the client secret the configuration names for a
 * connector, or %NULL when it names no client: a registered one has its
 * own.  Asked for (clawt_daemon_secret_defer()) before the secret is
 * read, which never waits.
 */
ClawtSecretRef *
clawt_daemon_connector_secret_ref(ClawtIntegrationBinding *binding);

/* %FALSE with @error when it is named and cannot be had. */
gboolean
clawt_daemon_connector_client_secret(ClawtDaemon              *self,
                                     ClawtIntegrationBinding  *binding,
                                     gchar                   **out_secret,
                                     GError                  **error);

gchar *
clawt_daemon_connector_remote_url(ClawtIntegrationBinding  *binding,
                                  const ClawtConnectorInfo *connector);

gchar *
clawt_daemon_connector_auth_path(ClawtDaemon *self, const gchar *name);

gboolean
clawt_daemon_connector_endpoints(ClawtDaemon               *self,
                                 ClawtIntegrationBinding   *binding,
                                 const ClawtConnectorInfo  *connector,
                                 gchar                    **out_token_url,
                                 gchar                    **out_client_id,
                                 gchar                    **out_client_secret,
                                 gchar                    **out_resource,
                                 gchar                    **out_revoke_url,
                                 gboolean                  *out_basic,
                                 GError                   **error);

GPtrArray *
clawt_daemon_catalog(ClawtDaemon *self);

void
clawt_daemon_registry_refresh_landed(ClawtDaemon *self);

/*
 * Told once an agent clawt_daemon_create_agent() accepted exists as an
 * object (VENTURE #251), or why it does not: its save was refused, or
 * the reload after it failed.
 */
typedef void (*ClawtDaemonAgentCreated)(ClawtDaemon  *self,
                                        const gchar  *agent_id,
                                        const GError *error,
                                        gpointer      data);

/*
 * Whether a purpose given to clawt_daemon_create_agent() reached
 * SOUL.org.  Its scaffold is written by the render worker (VENTURE #358),
 * so this is known once @done: g_rc_box, released with
 * clawt_daemon_mission_release().  A SOUL.org that could not be written
 * is in @error, for the caller's answer to say -- it used to refuse the
 * create, and a log line alone would tell the person who asked nothing.  @seq is the render to wait for
 * (clawt_daemon_render_after()).
 */
typedef struct {
    gboolean  done;
    gboolean  written;
    gchar    *error;   /* why SOUL.org could not be written, or NULL */
    guint64   seq;
} ClawtDaemonMission;

void clawt_daemon_mission_release(ClawtDaemonMission *mission);

/*
 * Adds @agent_id with @fields, queues @purpose into its SOUL.org, and
 * saves.  FALSE with @error set when it is refused before the save;
 * otherwise TRUE, and @created told once the reload after the save has
 * made the agent (or failed to).  Outside a request that is before this
 * returns.  @destroy is called on @data in every case.  With a purpose,
 * @mission (optional) gets a reference to how it went.
 */
gboolean
clawt_daemon_create_agent(ClawtDaemon             *self,
                          const gchar             *agent_id,
                          GHashTable              *fields,
                          const gchar             *purpose,
                          ClawtDaemonMission     **mission,
                          ClawtDaemonAgentCreated  created,
                          gpointer                 data,
                          GDestroyNotify           destroy,
                          GError                 **error);

gboolean
clawt_daemon_reload_internal(ClawtDaemon *self, GError **error);

void
clawt_daemon_deliver_decision_answer(ClawtDaemon *self,
                                     ClawtDecision *decision);

void
clawt_daemon_exec_job_free(ExecJob *job);

gboolean
clawt_daemon_forget_connector_token(ClawtDaemon *self, const gchar *name,
                                    GError **error);

void
clawt_daemon_health_result_free(HealthResult *self);

void
clawt_daemon_health_run_free(HealthRun *run);

void
clawt_daemon_health_run_start(HealthRun *run);

void
clawt_daemon_lifecycle_job_free(LifecycleJob *job);

/*
 * Whether @key is one of the six computer.container limits -- cpus,
 * cpu_weight, cpuset, memory, memory_swap, pids_limit -- the settings a
 * running machine takes in place.
 */
gboolean
clawt_daemon_is_limit_key(
	const gchar *key
);

/*
 * Gives @agent_id's running container or distrobox the limits its config
 * now names, with `podman update`, on a worker thread. Does nothing for a
 * machine that is not running: its next start applies them.
 */
void
clawt_daemon_apply_limits_in_place(
	ClawtDaemon *self,
	const gchar *agent_id
);

/*
 * clawt_daemon_apply_limits_in_place() for every agent whose machine is
 * running: after a fleet or team default changed (team.set, a reload),
 * which can reach any of them.
 */
void
clawt_daemon_apply_limits_everywhere(
	ClawtDaemon *self
);

/*
 * Defined in daemon-usage.c: the sampler of running container computers
 * (`podman stats`, every CLAWT_USAGE_INTERVAL_SECONDS, one call per
 * podman connection) and the OOM watch (podman's oom event and the
 * cgroup's counter). Started with the daemon, stopped with it.
 */
void
clawt_daemon_usage_start(
	ClawtDaemon *self
);

void
clawt_daemon_usage_stop(
	ClawtDaemon *self
);

/*
 * The agent.list members for a container agent's limits and use:
 * container_limits (each key's effective value, where it came from, the
 * agent's own, what is refused, how the last change landed, the host's
 * size) and container_usage (the last sample). See docs/computers.org.
 */
void
clawt_daemon_add_container_limits(
	JsonBuilder *builder,
	ClawtAgent  *agent
);

/*
 * clawt_daemon_computers_sweep_tmp:
 * The hourly /tmp pass over container and VM computers (daemon-disk.c,
 * VENTURE #430): measured, and aged out per computer.tmp_keep_days while
 * the agent has no task pending or running, all on a worker.
 */
void clawt_daemon_computers_sweep_tmp(ClawtDaemon *self, gint64 now);

/*
 * clawt_daemon_computer_tmp_may_sweep:
 * Whether @agent_id's /tmp may be aged out now: a keep set, and no task
 * of its pending or running.  Memory only.
 */
gboolean clawt_daemon_computer_tmp_may_sweep(ClawtDaemon *self,
                                             const gchar *agent_id,
                                             gint64       keep_days);

/*
 * clawt_daemon_computers_tmp_sweep_running:
 * Whether that pass is still out on its worker.
 */
gboolean clawt_daemon_computers_tmp_sweep_running(ClawtDaemon *self);

/*
 * clawt_daemon_add_computer_disk:
 * agent.list's `computer_disk` for @agent_id -- tmp_bytes, layer_bytes
 * (-1 for unknown), tmp_mounted (null when not a container or unknown),
 * warn_bytes and measured_at -- once a pass has measured it; nothing
 * before.
 */
void clawt_daemon_add_computer_disk(ClawtDaemon *self, JsonBuilder *builder,
                                    const gchar *agent_id);

/*
 * team.list's warnings about limits: a value refused and not applied, a
 * change waiting for a restart, a machine sitting at its memory limit.
 * NULL when there is nothing to say.
 */
GStrv
clawt_daemon_container_limit_notes(
	ClawtDaemon *self
);

ClawtMailbox *
clawt_daemon_mailbox_for(ClawtDaemon *self, JsonObject *payload,
                         GError **error);

void
clawt_daemon_matrix_login_free(MatrixLogin *self);

ClawtMount *
clawt_daemon_mount_from_payload(ClawtConfig  *config,
                                JsonObject   *payload,
                                const gchar  *target,
                                GError      **error);

void
clawt_daemon_on_connector_begun(GObject *source, GAsyncResult *result,
                                gpointer user_data);

void
clawt_daemon_on_connector_redirected(GObject *source, GAsyncResult *result,
                                     gpointer user_data);

void
clawt_daemon_on_connector_refreshed(GObject *source, GAsyncResult *result,
                                    gpointer user_data);

void
clawt_daemon_on_connector_revoked(GObject *source, GAsyncResult *result,
                                  gpointer user_data);

void
clawt_daemon_on_registry_refresh_requested(GObject      *source,
                                           GAsyncResult *result,
                                           gpointer      user_data);

void
clawt_daemon_on_ipc_exec_finished(GObject *source, GAsyncResult *result,
                                  gpointer user_data);

void
clawt_daemon_on_ipc_lifecycle_finished(GObject *source, GAsyncResult *result,
                                       gpointer user_data);

void
clawt_daemon_on_matrix_login(GObject *source, GAsyncResult *result,
                             gpointer user_data);

/*
 * Copies what the store needs and writes the access token on a worker:
 * raw bytes, mode 0600, under secrets.dir.  A sidecar "{file}.refresh"
 * is written only when @session carries a refresh token and
 * @token_endpoint is set, which is the OIDC case; a password response's
 * refresh token has no Matrix refresh call here and is not stored.
 * @issuer is written into that sidecar. A refresh refuses a sidecar
 * with no issuer, or one whose token endpoint is not that origin.
 *
 * secrets.dir is read on the calling context before the worker starts.
 * The worker does not touch the daemon config.  The config update that
 * names the file happens in clawt_daemon_matrix_store_finish(), which
 * the GTask callback calls on that same context.  Does not save.
 *
 * clawt_daemon_matrix_store_set_delay_ms() stalls the worker.  Tests use
 * it to show the main loop still runs.  Production leaves it at 0.
 */
void clawt_daemon_matrix_store_set_delay_ms(gint delay_ms);

/*
 * The access-token file name for @name and @agent_id (NULL for the
 * integration's own): each part escaped so that no two pairs share a
 * name, even on a case-folding secrets.dir, and joined with '-', then
 * "-matrix-token".  A part of lower-case letters, digits, '.' and '_'
 * is unchanged.  (transfer full)
 */
gchar *clawt_daemon_matrix_token_file_name(const gchar *name,
                                           const gchar *agent_id);

void
clawt_daemon_matrix_store_async(ClawtDaemon          *self,
                                const gchar          *name,
                                const gchar          *agent_id,
                                const gchar          *homeserver,
                                ClawtMatrixLogin     *session,
                                const gchar          *token_endpoint,
                                const gchar          *client_id,
                                const gchar          *issuer,
                                GAsyncReadyCallback   callback,
                                gpointer              user_data);

gboolean
clawt_daemon_matrix_store_finish(GAsyncResult  *result,
                                 gchar        **user_id_out,
                                 gchar        **device_id_out,
                                 gchar        **token_path_out,
                                 GError       **error);

/* Drops Matrix sign-in state.  Safe after the IPC server is gone. */
void clawt_daemon_matrix_shutdown(ClawtDaemon *self);

/* Called from the connector refresh tick: sweep, then one worker pass. */
void clawt_daemon_matrix_on_tick(ClawtDaemon *self);

/*
 * Renews OIDC sidecars under @secrets_dir whose expires_at is inside
 * @margin and whose access file, as a whole path, is in @access_paths
 * (compared after g_canonicalize_filename()).  NULL or an empty list
 * refreshes nothing.  Blocking.  A worker calls it; the
 * daemon thread does not.  File failures are logged and skipped.  The
 * access token file stays raw bytes.  A failed refresh leaves the
 * previous files in place.
 */
gboolean clawt_daemon_matrix_refresh_dir(const gchar         *secrets_dir,
                                         gint64               margin,
                                         const gchar *const  *access_paths,
                                         GError             **error);

/*
 * Full paths of the Matrix access file and its .refresh sibling for
 * @name, including a per-agent file only when that agent has its own
 * locator.  Copied before the integration is removed.  NULL when there
 * is nothing to delete.  (transfer full)
 */
gchar **clawt_daemon_matrix_integration_token_paths(ClawtDaemon *self,
                                                    const gchar *name);

/*
 * The same pair for @agent_id, and only when that agent's locator is
 * not the integration's shared file.  (transfer full)
 */
gchar **clawt_daemon_matrix_agent_token_paths(ClawtDaemon *self,
                                              const gchar *agent_id);

/*
 * Blocking unlink, under the Matrix file lock.  A worker calls it; an
 * IPC handler does not.  Only a regular file (not a symlink) whose name
 * is a store-made "*-matrix-token" or its ".refresh", and whose
 * directory resolves to @secrets_dir resolved, is removed -- and not
 * when its access file is, by device and inode, a file one of @keep
 * (NULL for none) names: the paths the config still names, however
 * they are spelled.  Anything else in @paths is left alone without a
 * word.
 */
void clawt_daemon_matrix_forget_files(const gchar         *secrets_dir,
                                      const gchar *const  *paths,
                                      const gchar *const  *keep);

/*
 * Drops from @paths whatever the config still names (any integration's
 * access file, or an existing agent's override), whatever is not
 * directly in secrets.dir, and whatever is not a store-made name -- all
 * config reads, on the daemon context -- then copies the rest to a
 * worker that runs clawt_daemon_matrix_forget_files().  Call it after
 * the integration or agent has left the config.  @paths may be a
 * g_auto(GStrv) that dies when the caller returns.
 */
void clawt_daemon_matrix_forget_async(ClawtDaemon         *self,
                                      const gchar *const  *paths);

/*
 * Removes "<x>-matrix-token[.refresh].tmp-XXXXXX" files that a crash
 * between a write and its rename left in @secrets_dir: regular files
 * only, under the Matrix file lock.  Blocking.  Returns how many went.
 */
guint clawt_daemon_matrix_sweep_temporaries(const gchar *secrets_dir);

/*
 * At daemon start: clawt_daemon_matrix_sweep_temporaries() on a
 * worker, for secrets.dir as configured now.
 */
void clawt_daemon_matrix_start(ClawtDaemon *self);

/*
 * clawt_daemon_matrix_wait_swept: (skip)
 * @timeout_usec: the longest to wait
 *
 * Test only.  Waits for the sweep clawt_daemon_matrix_start() leaves on a
 * thread: a daemon stopped at once leaves it reading the secrets directory
 * the test is about to remove.
 *
 * Returns: %TRUE when none is running
 */
gboolean clawt_daemon_matrix_wait_swept(gint64 timeout_usec);

JsonNode *clawt_daemon_matrix_flows(ClawtDaemon *self,
                                    JsonNode    *request,
                                    JsonObject  *payload);

JsonNode *clawt_daemon_matrix_browser_login(ClawtDaemon *self,
                                            JsonNode    *request,
                                            JsonObject  *payload);

JsonNode *clawt_daemon_matrix_await(ClawtDaemon *self,
                                    JsonNode    *request,
                                    JsonObject  *payload);

void
clawt_daemon_on_matrix_rooms(GObject *source, GAsyncResult *result,
                             gpointer user_data);

void
clawt_daemon_on_notify_tested(GObject *source, GAsyncResult *result,
                              gpointer user_data);

void
clawt_daemon_on_tool_rpc_finished(GObject *source, GAsyncResult *result,
                                  gpointer user_data);

gboolean
clawt_daemon_prepare_state_git(const gchar *state_dir, gboolean init_repo,
                               gboolean *created, gchar **ignore_path,
                               GError **error);

/*
 * What to say when git already tracks files under @state_dir that hold
 * credentials, naming some; NULL when it tracks none, or it is in no
 * repository.  Runs git, so never on the daemon's context.
 */
gchar *clawt_daemon_state_git_tracked(const gchar *state_dir);

/*
 * clawt_daemon_state_git_wait_checked: (skip)
 * @timeout_usec: the longest to wait
 *
 * Test only.  Waits for the check above that a start leaves on a thread: a
 * daemon stopped at once leaves its git reading the state directory the
 * test is about to remove.
 *
 * Returns: %TRUE when none is running
 */
gboolean clawt_daemon_state_git_wait_checked(gint64 timeout_usec);


void
clawt_daemon_refresh_job_free(RefreshJob *job);

/*
 * The renewal of @name's @token already out, or %NULL.  One for a
 * credential since replaced is no answer to a request about the new one.
 */
RefreshJob *
clawt_daemon_connector_renewal(ClawtDaemon *self, const gchar *name,
                               const ClawtOauthToken *token);

/*
 * Starts renewing @token (transfer full) for connector @name, for the
 * server @server (transfer full; used when the token records none), and
 * returns the job, for a caller with a request to answer from it.
 */
RefreshJob *
clawt_daemon_connector_renew(ClawtDaemon *self, const gchar *name,
                             ClawtOauthToken *token, gchar *server,
                             const gchar *token_url, const gchar *client_id,
                             const gchar *client_secret,
                             const gchar *resource, gboolean basic);

void
clawt_daemon_reload_skills(ClawtDaemon *self);

void
clawt_daemon_render_all_agents_into(ClawtDaemon *self, GPtrArray *refusals);

/*
 * Renders @agent and discards the result, purely to find out whether it
 * would be refused.  See the definition for why anything wants that.
 */
gboolean
clawt_daemon_agent_renders(ClawtDaemon      *self,
                           ClawtAgentConfig *agent,
                           GError          **error);

/* The same, rendered from @config rather than the daemon's own. */
gboolean
clawt_daemon_agent_renders_in(ClawtDaemon      *self,
                              ClawtConfig      *config,
                              ClawtAgentConfig *agent,
                              GError          **error);

/*
 * FALSE, naming each agent and its refusal, when @proposed would leave an
 * agent unrenderable that renders now (or a new one that would not).
 * For a door that replaces the whole config: asked before it saves.
 */
gboolean
clawt_daemon_config_renders(ClawtDaemon  *self,
                            ClawtConfig  *proposed,
                            GError      **error);

GPtrArray *
clawt_daemon_render_refusals_new(void);

/*
 * One agent the renderer refused, and why.  Collected so a handler that
 * re-renders the fleet can say so in its reply's `refused` list.
 */
typedef struct {
    gchar *agent_id;
    gchar *message;
} RenderRefusal;

/* ── The render queue (VENTURE #358, daemon-render.c) ─────────────── */

/* Defined while agents' files are written by the render worker. */
#define CLAWT_DAEMON_RENDER_QUEUE 1

typedef struct _ClawtDaemonRender ClawtDaemonRender;

/*
 * A plan applied: @outcome says what it did (its failures are already
 * logged).  On the main context.
 */
typedef void (*ClawtDaemonRenderDone)(ClawtDaemon                *self,
                                      const gchar                *agent_id,
                                      const ClawtFilePlanOutcome *outcome,
                                      gpointer                    data);

/* Everything queued up to a point has landed.  On the main context. */
typedef void (*ClawtDaemonRenderAfter)(ClawtDaemon *self, gpointer data);

/*
 * Queues @plan (taken) for the render worker, folded into this agent's
 * plan if one is queued and not started.  @done (nullable) runs on the
 * main context once it is written; @destroy releases @data either way,
 * including at shutdown, when @done is not run.
 *
 * Returns the plan's sequence number, for clawt_daemon_render_after().
 */
guint64 clawt_daemon_render_enqueue(ClawtDaemon           *self,
                                    ClawtFilePlan         *plan,
                                    ClawtDaemonRenderDone  done,
                                    gpointer               data,
                                    GDestroyNotify         destroy);

/*
 * Applies @plan (taken) on the calling thread, with any plan of the same
 * agent's still queued, serialised against the worker.  Blocking, so
 * only for in-process callers with no connection to answer later: the
 * synchronous clawt_daemon_start_agent() and in-process agent.files and
 * agent.file_write.  Nothing reached from the loop over a socket calls
 * it (VENTURE #358).
 *
 * Returns %TRUE when every group of the plan finished.
 */
gboolean clawt_daemon_render_run_now(ClawtDaemon           *self,
                                     ClawtFilePlan         *plan,
                                     ClawtDaemonRenderDone  done,
                                     gpointer               data,
                                     GDestroyNotify         destroy);

/*
 * Something a held reply must wait for that is not a write: an agent
 * start a reply reports.  Outstanding in the queue until released; the
 * reply gate and clawt_daemon_render_after() wait for it, the in-process
 * flush does not (what releases it may need the loop).
 */
gpointer clawt_daemon_render_hold(ClawtDaemon *self);
void clawt_daemon_render_release(ClawtDaemon *self, gpointer hold);

/* The last sequence number handed out (0 before any). */
guint64 clawt_daemon_render_stamp(ClawtDaemon *self);

/* Whether anything queued after @stamp is still to be written. */
gboolean clawt_daemon_render_pending_since(ClawtDaemon *self,
                                           guint64      stamp);

/*
 * @func once every plan numbered @seq or lower has landed -- at once when
 * they all have.  @destroy releases @data either way.
 */
void clawt_daemon_render_after(ClawtDaemon            *self,
                               guint64                 seq,
                               ClawtDaemonRenderAfter  func,
                               gpointer                data,
                               GDestroyNotify          destroy);

/*
 * Runs the daemon's context until everything queued so far -- writes and
 * holds -- has landed and been delivered.  The in-process request path's
 * and the tests' way of waiting: reached only with no connection to
 * answer later, never from a request over a socket.
 */
void clawt_daemon_render_flush(ClawtDaemon *self);

/*
 * RenderRefusal* for writes that failed on the worker for the requests
 * numbered after @stamp and up to @until: a reply's own, never those of
 * a request that came after it (VENTURE #828).
 */
GPtrArray *clawt_daemon_render_failures_between(ClawtDaemon *self,
                                                guint64      stamp,
                                                guint64      until);

/*
 * The IPC server's reply gate: a reply to a change made to a task waits
 * until its row is written, and says so when it cannot be (daemon-task.c);
 * then clawt_daemon_render_reply_gate() decides.
 */
gboolean clawt_daemon_reply_gate(ClawtIpcPending *pending,
                                 guint64          stamp,
                                 JsonNode        *response,
                                 gpointer         user_data);

/* The same for a request with no connection: @reply (transfer full), or
 * the refusal in its place.  Waits for the store. */
JsonNode *clawt_daemon_task_settle_in_process(ClawtDaemon *self,
                                              JsonNode    *request,
                                              JsonNode    *reply);

/* The IPC server's reply gate (clawt_ipc_server_set_reply_gate()). */
guint64 clawt_daemon_render_reply_stamp(gpointer user_data);
gboolean clawt_daemon_render_reply_gate(ClawtIpcPending *pending,
                                        guint64          stamp,
                                        JsonNode        *response,
                                        gpointer         user_data);

/*
 * An in-process request's reply, held until what it queued has landed
 * (blocking: there is nobody to answer later), with late refusals added.
 */
JsonNode *clawt_daemon_render_settle_in_process(ClawtDaemon *self,
                                                guint64      stamp,
                                                JsonNode    *reply);

/*
 * Re-renders the "Who is here" table of whoever's table lists @team_id's
 * remote members -- the chief of staff, and the team's lead -- through
 * the queue (VENTURE #370).  The tool list region only.
 */
void clawt_daemon_render_team_roster(ClawtDaemon *self, const gchar *team_id);

/*
 * Rewrites one agent's TOOLS.org tool list from the live gate, through
 * the render queue -- for a change that alters what it is offered after
 * its start wrote the list (a hello naming a new feature, VENTURE #735).
 */
void clawt_daemon_refresh_tool_list(ClawtDaemon *self, const gchar *agent_id);

/*
 * Plans one agent's fleet render -- its files and every region clawtilla
 * owns -- and queues it.  @done (nullable: the default records the
 * persona's history) runs as clawt_daemon_render_enqueue()'s does.  A
 * render the config refuses is warned about and its reason put in
 * @refused (nullable); the regions are planned regardless.  Returns
 * %FALSE, with @data not taken, for an agent that is gone or a shadow.
 */
gboolean clawt_daemon_render_plan_agent(ClawtDaemon           *self,
                                        const gchar           *agent_id,
                                        ClawtDaemonRenderDone  done,
                                        gpointer               data,
                                        GDestroyNotify         destroy,
                                        gchar                **refused);

/* What a landed fleet render of @agent_id does on the main context. */
void clawt_daemon_render_agent_landed(ClawtDaemon *self,
                                      const gchar *agent_id);

/*
 * Re-renders every agent, off the loop's back (VENTURE #370): a render
 * hold is taken now, so a reply to the request that called this waits
 * for it through the reply gate (an in-process one through
 * clawt_daemon_render_settle_in_process()), and the agents are planned a
 * few milliseconds at a time from an idle on the daemon's context.  A
 * pass not yet begun takes later calls with it; one under way is
 * followed by exactly one more.  A render the config refuses reaches the
 * waiting reply's `refused` list late, like a worker failure.  Every
 * fleet re-render reached from the loop goes through here; only the
 * daemon's own start plans the fleet inline.
 */
void clawt_daemon_render_fleet_queue(ClawtDaemon *self);

/*
 * Plans whatever a pending fleet pass has not reached yet, inline.  For
 * the daemon's stop, which drains the worker next: a change already
 * answered must still reach the files.
 */
void clawt_daemon_render_fleet_finish(ClawtDaemon *self);

/*
 * Tests only: @hook runs on the main context before each agent a fleet
 * pass plans -- a slow planner, to show the loop turns between agents.
 */
typedef void (*ClawtDaemonRenderPlanHook)(gpointer data);
void clawt_daemon_render_set_plan_hook(ClawtDaemonRenderPlanHook hook,
                                       gpointer                  data);

/* Drains the worker and releases the queue.  Safe to call twice. */
void clawt_daemon_render_teardown(ClawtDaemon *self);

/*
 * clawt_daemon_render_skip_agent:
 * @agent_id: whose files are about to be removed
 *
 * Main context only.  Plans for @agent_id are no longer applied: one
 * not started yet is skipped, and one queued from here on is not
 * written -- but its @done still runs, from the delivery idle, as for
 * any skipped job (VENTURE #760).  Does not wait.  Cleared from the store-writer purge, on the main
 * context, after the trees are gone (VENTURE #465).
 */
void clawt_daemon_render_skip_agent(ClawtDaemon *self,
                                   const gchar *agent_id);

/*
 * clawt_daemon_render_quiesce_agent:
 *
 * Store writer only.  Waits until every render of @agent_id that was
 * already started has finished.  Does nothing when the render queue
 * is already torn down.  Never called on the daemon's context.
 */
void clawt_daemon_render_quiesce_agent(ClawtDaemon *self,
                                      const gchar *agent_id);

/* Main context only.  Plans for @agent_id apply again. */
void clawt_daemon_render_unskip_agent(ClawtDaemon *self,
                                     const gchar *agent_id);

/*
 * clawt_daemon_render_is_purging:
 *
 * %TRUE while @agent_id's files are being removed: its plans are not
 * applied, and a start that finishes in that window is the removal,
 * not a start that failed on its own (VENTURE #465).
 */
gboolean clawt_daemon_render_is_purging(ClawtDaemon *self,
                                       const gchar *agent_id);

gboolean
clawt_daemon_setting_needs_a_new_session(const gchar *key);

/*
 * The credential connector @instance presents, or NULL when it is not
 * connected (clawt_connector_load_token()).
 */
ClawtOauthToken *
clawt_daemon_connector_token(ClawtDaemon             *self,
                             ClawtIntegrationConfig  *instance,
                             GError                 **error);

/* clawt_connector_server_id() of @instance as it is configured now. */
gchar *
clawt_daemon_connector_server(ClawtIntegrationConfig *instance);

/*
 * @token->server, when set, is the server the token was asked of; a
 * connector that names another one by now is refused it.
 */
gboolean
clawt_daemon_store_connector_token(ClawtDaemon      *self,
                                   const gchar      *name,
                                   ClawtOauthToken  *token,
                                   GError          **error);

void
clawt_daemon_sweep_connector_flows(ClawtDaemon *self);

/*
 * After a reload: ends each device sign-in under way whose connector or
 * client secret the configuration no longer has, and, when the reload was
 * @asked for, one whose client secret can be read no more.
 */
void
clawt_daemon_connector_flows_recheck(ClawtDaemon *self, gboolean asked);

/*
 * Moves every connector credential still in the flat layout
 * (`secrets.dir/connector-<name>.json`) into its own directory, and
 * points the configuration at it.  Run once, at start, before any agent.
 */
void
clawt_daemon_connector_migrate_tokens(ClawtDaemon *self);

void
clawt_daemon_warm_model_cache(ClawtDaemon *self);

/*
 * One verb family's share of the client surface.
 *
 * @handled is separate from the return value because a deferred handler
 * answers later and returns %NULL now -- clawt_ipc_server_defer() has
 * already claimed the right to reply, and reading that %NULL as "not
 * mine" would hand the frame to the next family and then to the
 * unknown-kind error, so the client would be answered twice.
 *
 * A family that does not recognise @kind leaves @handled alone.
 */
typedef JsonNode *(*ClawtDaemonFamilyFunc)(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/*
 * The trigger receiver's own lifecycle.
 *
 * In daemon-trigger.c rather than clawt-daemon.c so that everything
 * about triggers -- the store, the listener, the delivery path and the
 * verbs -- is in one file, and clawt_daemon_start() gains two lines
 * rather than a subsystem.
 */
void clawt_daemon_triggers_start(ClawtDaemon *self);

/* Drops the receipts past their retention; at start and every hour. */
void clawt_daemon_triggers_prune(ClawtDaemon *self);

/*
 * Arms the update check, when daemon.update_check says to.
 *
 * Nothing leaves the machine here: the timer is set and the first
 * request happens one interval later.  A check at start would make every
 * fixture that builds a daemon reach the network, and `make test` opens
 * no network socket at all.
 */
void clawt_daemon_updates_start(ClawtDaemon *self);

/*
 * Loads any recorded hold, puts the gate on the agents it names, and
 * says what is being resumed.
 *
 * Called from clawt_daemon_start() after the agents exist, because the
 * gate lives on each agent's runtime and there is nothing to set it on
 * before that.
 */
void clawt_daemon_hold_start(ClawtDaemon *self);

/*
 * Re-applies the gate to every agent the hold covers.
 *
 * A computer is derived from the config and so is a runtime: an agent
 * started after a hold landed builds a fresh one, which knows nothing
 * about it.  Called wherever an agent starts, so a fleet hold covers
 * agents that appear while it is on -- otherwise `agent start` under a
 * hold is a way to take work out of it.
 */
void clawt_daemon_hold_reapply(ClawtDaemon *self);

/*
 * How many of the held agents are still finishing a turn.
 *
 * Derived from clawt_agent_get_busy() rather than remembered, because a
 * remembered count is a thing that outlives what it describes -- and
 * this one decides when an operator is told it is safe to restart.
 */
guint clawt_daemon_hold_draining(ClawtDaemon *self);

/*
 * Writes the hold's `held`/`draining` view into an object.
 */
void clawt_daemon_hold_describe(ClawtDaemon *self, JsonBuilder *builder);

/*
 * Whether @agent_id was running when the fleet was held.
 *
 * Read by autostart_schedule(), which is the one place agents come up.
 * A hold's record wins over `runtime.autostart` for the agents it names,
 * because the two are different sets: after a restart, which agents came
 * back was decided by configuration rather than by what was running a
 * second earlier.
 */
gboolean clawt_daemon_hold_was_running(ClawtDaemon *self,
                                       const gchar *agent_id);

/*
 * Drops the remembered running set, once it has been queued.
 *
 * Left in place it would resurrect that set at the next unrelated start
 * -- a note about a moment outliving the moment.
 */
void clawt_daemon_hold_forget_running(ClawtDaemon *self);

/*
 * Whether this agent's runtime is gated by a hold.
 */
gboolean clawt_daemon_agent_held(ClawtAgent *agent);

/*
 * control.pause and control.resume.  See src/core/daemon-hold.c.
 */
JsonNode *
clawt_daemon_handle_hold(ClawtDaemon  *self,
                         const gchar  *kind,
                         JsonNode     *request,
                         JsonObject   *payload,
                         gboolean     *handled);
void clawt_daemon_triggers_stop(ClawtDaemon *self);

/*
 * clawt_daemon_tasks_watch_waits:
 * @self: the daemon
 *
 * Asks whoever a task now waits on (ClawtTaskManager::task-waiting),
 * ends the wait when that agent's answer is queued for the assignee in
 * their direct room (the bus's mailbox.queued), and wakes the assignee
 * when the wait is lifted (::task-resumed).  daemon-task.c.
 */
void clawt_daemon_tasks_watch_waits(ClawtDaemon *self);

/*
 * clawt_daemon_tasks_in_exchange:
 * @self: the daemon
 * @room_id: a room
 *
 * The tasks being worked on in @room_id: those with a thread of their
 * own when it is that thread, and otherwise those handed over in the
 * delegator's and assignee's direct room.  Where a task was delegated
 * *from* does not count: a task alice gave carol while talking to bob is
 * no part of alice and bob's exchange.  daemon-task.c.
 *
 * Returns: (transfer full) (element-type utf8): ids of active tasks
 */
GPtrArray *clawt_daemon_tasks_in_exchange(ClawtDaemon *self,
                                          const gchar *room_id);

/*
 * clawt_daemon_tasks_reopen_room:
 * @task: a task being retried
 * @stalled_room: the exchange whose ending stalled it, or NULL
 * @who: who retries it
 * @user_data: the daemon
 *
 * The incident desk's reopen hook.  A person's retry clears the stall of
 * the task's exchange, which also hands back the other tasks stopped
 * with it.  An agent's may not reopen a conversation clawtilla ended, so
 * its task gets a room of its own instead.  daemon-task.c.
 */
void clawt_daemon_tasks_reopen_room(ClawtTask   *task,
                                    const gchar *stalled_room,
                                    const gchar *who,
                                    gpointer     user_data);

/* The bus handler clawt_daemon_tasks_watch_waits() connected, gone. */
void clawt_daemon_tasks_unwatch_waits(ClawtDaemon *self);

typedef struct {
    gchar      *text;
    gint64      asked_at;
    gint64      answered_at;
    GHashTable *told_turns;
} ClawtPairAnswer;

gchar *clawt_daemon_refuse_stale_answer(ClawtDaemon *self,
                                        const gchar *party,
                                        const gchar *assignee,
                                        const gchar *turn_room);
void clawt_daemon_note_answer_sent(ClawtDaemon *self,
                                   const gchar *party,
                                   const gchar *assignee,
                                   const gchar *turn_room);

/*
 * clawt_daemon_held_changed:
 * @self: the daemon
 * @agent: an agent whose agent.failover state was just set or cleared
 *
 * Arms the drain for when its hold runs out, and keeps its account's
 * alert: one ERROR notification per account, once the account has had
 * an agent held for the alert delay, and none for a shorter blip.
 */
void clawt_daemon_held_changed(ClawtDaemon *self, ClawtAgent *agent);

/* Every held-agent timer cancelled, for the daemon's stop. */
void clawt_daemon_held_stop(ClawtDaemon *self);

/*
 * clawt_daemon_triggers_task_settled:
 * @self: the daemon
 * @task: a task that has just reached an end state
 *
 * Gives back the trigger slot the run held, if a trigger started it.
 * Every end counts -- completed, failed and cancelled -- because each
 * one is a run that is no longer in flight, which is what
 * `triggers.max_pending` counts.
 */
void clawt_daemon_triggers_task_settled(ClawtDaemon *self,
                                        ClawtTask   *task);

/*
 * device.pair, device.list, device.revoke, and what the daemon does for
 * paired devices on start, reload and sweep.  See src/core/daemon-device.c.
 */
JsonNode *
clawt_daemon_handle_device(ClawtDaemon  *self,
                           const gchar  *kind,
                           JsonNode     *request,
                           JsonObject   *payload,
                           gboolean     *handled);
void clawt_daemon_devices_start(ClawtDaemon *self);

/*
 * view.offer, view.renew, view.withdraw, view.list, view.result (a
 * client's) and view.rpc (an agent's relay).  See src/core/daemon-view.c.
 */
JsonNode *
clawt_daemon_handle_view(ClawtDaemon  *self,
                         const gchar  *kind,
                         JsonNode     *request,
                         JsonObject   *payload,
                         gboolean     *handled);
void clawt_daemon_view_start(ClawtDaemon *self);
void clawt_daemon_view_stop(ClawtDaemon *self);

/*
 * call.start, .hangup, .mute, .status and .check, .answer and .decline, and
 * call.media, which is a connection and not a request.  See
 * src/core/daemon-call.c and daemon-call-ring.c.
 */
JsonNode *
clawt_daemon_handle_call(ClawtDaemon  *self,
                         const gchar  *kind,
                         JsonNode     *request,
                         JsonObject   *payload,
                         gboolean     *handled);
void clawt_daemon_calls_start(ClawtDaemon *self);
void clawt_daemon_calls_stop(ClawtDaemon *self);

/* What an agent's link says of a turn; ignored for a room with no call. */
void clawt_daemon_calls_delta(ClawtDaemon *self, const gchar *agent,
                              const gchar *room, const gchar *message,
                              const gchar *kind, gint block,
                              const gchar *text);
void clawt_daemon_calls_steered(ClawtDaemon *self, const gchar *agent,
                                const gchar *room, const gchar *item,
                                gboolean joined);
void clawt_daemon_calls_turn_over(ClawtDaemon *self, const gchar *agent,
                                  const gchar *room);
void clawt_daemon_calls_reply(ClawtDaemon *self, const gchar *agent,
                              const gchar *room, const gchar *body,
                              const gchar *failure);
/* It stopped, or its link went. */
void clawt_daemon_calls_agent_gone(ClawtDaemon *self, const gchar *agent);

/*
 * @body as it is given to the agent when the two of them have been on a
 * call since: with what was written down of it, which is told once.
 * %NULL when there is nothing to add.
 */
gchar *clawt_daemon_calls_take_brief(ClawtDaemon *self, const gchar *target,
                                     const gchar *body);

/* Starts what carries a call's sound; replaced by tests. */
typedef gboolean (*ClawtDaemonCallStartFunc)(ClawtDaemon        *self,
                                             GSocketConnection **notes,
                                             GSocketConnection **media,
                                             GSubprocess       **process,
                                             gpointer            user_data,
                                             GError            **error);
void clawt_daemon_calls_set_start_func(ClawtDaemon *self,
                                       ClawtDaemonCallStartFunc start,
                                       gpointer user_data);
/* Test only: how long the agent has to write a call down. */
void clawt_daemon_calls_set_summary_ms(ClawtDaemon *self,
                                       gint64 milliseconds);

/*
 * attachment.put, .begin, .piece, .abort and .get: a file's bytes, in one
 * frame or several.  See src/core/daemon-attachment.c.
 */
JsonNode *
clawt_daemon_handle_attachment(ClawtDaemon  *self,
                               const gchar  *kind,
                               JsonNode     *request,
                               JsonObject   *payload,
                               gboolean     *handled);
/* Forgets every file half sent; before the IPC server goes. */
void clawt_daemon_attachments_stop(ClawtDaemon *self);

/* What lets an agent write in the pods' directory, in words, or NULL. */
gchar *clawt_daemon_automation_writer(ClawtDaemon *self,
                                      const gchar *directory);

/* The kept copies no transcript names any more, once a day, on a worker. */
void clawt_daemon_attachments_sweep(ClawtDaemon *self, gint64 now);
void clawt_daemon_devices_configure(ClawtDaemon *self);
void clawt_daemon_devices_sweep(ClawtDaemon *self);

/*
 * clawt_daemon_trigger_deliver:
 * @self: the daemon
 * @trigger: the trigger the delivery is for
 * @event: an authenticated, normalised delivery
 * @out_text: (out) (transfer none): the sentence the sender is told
 *
 * Deduplication, rate limit, filters, handshake and dispatch -- every
 * step after authentication, shared by the webhook listener and the
 * VENTURE business-event replay.
 *
 * Returns: the HTTP status the delivery earns
 */
guint clawt_daemon_trigger_deliver(ClawtDaemon        *self,
                                   ClawtTrigger       *trigger,
                                   ClawtTriggerEvent  *event,
                                   const gchar       **out_text);

/*
 * The VENTURE bridge's own lifecycle, in daemon-venture.c for the same
 * reason: which connectors are bound, where their tokens are and the
 * one outbound HTTP request the daemon makes on its own context are all
 * one subject.
 */
void clawt_daemon_venture_start(ClawtDaemon *self);
void clawt_daemon_venture_stop(ClawtDaemon *self);
void clawt_daemon_venture_sync(ClawtDaemon *self);

/*
 * Who is making the request being answered (daemon-task.c): the one rule
 * for every verb that says who acted (VENTURE #919, #977).
 *
 * An agent's process has CLAWTILLA_AGENT_ID and a client run there puts
 * it on the frame, so what an agent does with the CLI is the agent's.
 * It is a name and never a credential: honouring it may only narrow what
 * the request can do, because leaving it out is all it takes to be taken
 * for the operator.
 *
 * _request_actor() is the agent or "user"; _cli_agent() the agent, only
 * when it is a CLI in its shell, else %NULL; _request_actor_name() is for
 * a sentence; _cli_room() is the conversation that shell belongs to.
 */
const gchar *clawt_daemon_request_actor(void);
const gchar *clawt_daemon_cli_agent(void);
const gchar *clawt_daemon_request_actor_name(void);
const gchar *clawt_daemon_cli_room(JsonNode *request);

/* Why the CLI in an agent's shell may not settle this decision, or %NULL. */
gchar *clawt_daemon_decision_refusal(ClawtDaemon *self, const gchar *id,
                                     gboolean answering);

/*
 * The answer to a verb done with a tool: @said is the tool's own text.
 * It may run long after the request, so who asked is @agent_id --
 * clawt_daemon_cli_agent() is only true while a request is handled.
 */
typedef JsonNode *(*ClawtDaemonToolFunc)(ClawtDaemon *self,
                                         JsonNode    *request,
                                         const gchar *agent_id,
                                         gboolean     refused,
                                         const gchar *said,
                                         gpointer     data);

/*
 * clawt_daemon_run_cli_tool:
 * @self: the daemon
 * @request: the CLI's request
 * @agent_id: the agent whose shell it came from
 * @tool: the tool that does what the verb does
 * @arguments: (transfer full): its arguments
 * @func: makes the verb's answer; called exactly once
 * @data: for @func
 *
 * Does a verb the way the agent's own tool does it, so that its shell is
 * no way round a permission, an action rule or a limit its tools have.
 *
 * Returns: (transfer full) (nullable): the answer, or %NULL when it
 *   comes later -- a rule that asks a person, a checkout
 */
JsonNode *clawt_daemon_run_cli_tool(ClawtDaemon         *self,
                                    JsonNode            *request,
                                    const gchar         *agent_id,
                                    const gchar         *tool,
                                    JsonObject          *arguments,
                                    ClawtDaemonToolFunc  func,
                                    gpointer             data);

/* What a pod's clawtilla action does; @user_data is the daemon. */
gboolean clawt_daemon_pod_action(const gchar *action, GHashTable *params,
                                 GHashTable **out_result, gpointer user_data,
                                 GError **error);

/*
 * A comment kept on a task and said to its assignee (daemon-task.c).
 * @party is who it is from as `waiting_on` names them -- `operator`, an
 * agent id, or NULL for neither -- and one from the party the task waits
 * on ends the wait.
 */
gint64   clawt_daemon_task_comment(ClawtDaemon *self, const gchar *task_id,
                                   const gchar *author, const gchar *party,
                                   const gchar *said, const gchar *text,
                                   gboolean *told, GError **error);
/* An operator-style task handed to its assignee; fails it if refused. */
gboolean clawt_daemon_deliver_operator_task(ClawtDaemon *self,
                                            ClawtTask *task, GError **error);

/*
 * A checkout made off the loop, then @func on the daemon's context.
 *
 * READY: the checkout is already recorded on the live task.  FAILED: the
 * task is still live, nothing was recorded, and @error is the same text
 * clawt_task_checkout_open() returns.  DROPPED: the task was cancelled,
 * finished, or the daemon stopped; @task is NULL, a checkout that did
 * get made is removed on a worker, and @func must still answer a client
 * that is waiting.  @notify runs after @func and owns @data.
 */
typedef enum {
    CLAWT_CHECKOUT_THEN_READY = 0,
    CLAWT_CHECKOUT_THEN_FAILED,
    CLAWT_CHECKOUT_THEN_DROPPED
} ClawtCheckoutThenKind;

typedef void (*ClawtCheckoutThenFunc)(ClawtDaemon            *self,
                                      ClawtTask              *task,
                                      ClawtCheckoutThenKind   kind,
                                      const GError           *error,
                                      gpointer                data);

void clawt_daemon_checkout_then(ClawtDaemon           *self,
                                ClawtTask             *task,
                                const gchar           *repository,
                                const gchar           *base,
                                ClawtCheckoutThenFunc  func,
                                gpointer               data,
                                GDestroyNotify         notify);

/* Every agent's PROJECTS.org region written again (clawt-daemon.c). */
void clawt_daemon_refresh_projects_regions(ClawtDaemon *self);

/* The token file a connector binding names, read; NULL without one. */
gchar *clawt_daemon_venture_token_for(ClawtIntegrationBinding *binding);

/*
 * The task mirror, in daemon-venture-mirror.c: started and stopped with
 * the bridge, re-read on the same reloads.
 */
void      clawt_daemon_venture_mirror_start(ClawtDaemon *self);
void      clawt_daemon_venture_mirror_stop(ClawtDaemon *self);
void      clawt_daemon_venture_mirror_sync(ClawtDaemon *self);
JsonNode *clawt_daemon_venture_mirror_describe(ClawtDaemon *self,
                                               const gchar *task_id);
guint     clawt_daemon_venture_mirror_retry(ClawtDaemon *self,
                                            const gchar *task_id);
/*
 * What @task_id cost, every agent's turns on it with their reset
 * archives: read on a worker thread, and handed to @reply on the
 * daemon's context.  The venture mirror's cost func; a test calls it
 * directly.  @reply is always called, once, and never before this
 * returns.
 */
void      clawt_daemon_venture_mirror_cost(ClawtDaemon                *self,
                                           const gchar                *task_id,
                                           ClawtVentureMirrorCostReply reply,
                                           gpointer                    reply_data);
/*
 * How @agent_id stands for a VENTURE team's ticket: its open tasks, and
 * @leads when it leads a team; -1 when it is no fleet agent.
 */
gint      clawt_daemon_venture_mirror_standing(ClawtDaemon *self,
                                               const gchar *agent_id,
                                               gboolean    *leads);
/*
 * A VENTURE ticket taken in as a task for @agent_id, from @from_agent
 * (an agent that handed it over with its own account) or, NULL, from
 * the operator.  Handed to itself, the task is made and failed with the
 * reason.  Returns the task's id (transfer full), or NULL if none was
 * made.
 */
gchar    *clawt_daemon_venture_mirror_intake(ClawtDaemon *self,
                                             const gchar *agent_id,
                                             gint64       ticket,
                                             const gchar *title,
                                             const gchar *description,
                                             const gchar *url,
                                             const gchar *from_agent);

/* Completes a task that waits on somebody: its ticket was set to done. */
void     clawt_daemon_venture_mirror_done(ClawtDaemon *self,
                                          const gchar *task_id,
                                          const gchar *who);

/*
 * Grok bots, in daemon-grok.c.
 */

/*
 * ClawtDaemonGrokSent:
 * @job: (nullable): the job as it now stands, or %NULL if none was made
 * @refusal: (nullable): why it was not started, in words for the agent
 * @user_data: as given
 *
 * How a send is answered, exactly once: started (@refusal %NULL), or not.
 */
typedef void (*ClawtDaemonGrokSent)(ClawtGrokJob *job,
                                    const gchar  *refusal,
                                    gpointer      user_data);

/*
 * Cross-talk summaries, in daemon-crosstalk.c.
 *
 * clawt_daemon_crosstalk_tick() is what the daemon's own timer calls
 * every two seconds with the wall clock; a test calls it with a time of
 * its choosing.  _set_provider() is a test's fake rewriting model,
 * winning over orchestration.crosstalk_summary_model.
 * _set_channel_send() is a test's stand-in for posting a summary into
 * the Matrix room a request came from (crosstalk_summary_to: source):
 * answered at once, %FALSE with @error for a post that failed.
 */
typedef struct _ClawtDaemonCrosstalk ClawtDaemonCrosstalk;

typedef gboolean (*ClawtDaemonCrosstalkChannelSend)(const gchar  *agent_id,
                                                    const gchar  *channel,
                                                    const gchar  *room_id,
                                                    const gchar  *text,
                                                    gpointer      user_data,
                                                    GError      **error);

void clawt_daemon_crosstalk_setup(ClawtDaemon *self);
void clawt_daemon_crosstalk_teardown(ClawtDaemon *self);
void clawt_daemon_crosstalk_tick(ClawtDaemon *self, gint64 now);
/*
 * An answer in @room_id was handed back to @agent_id in the conversation
 * it asked from, so that exchange needs no summary for that agent: the
 * answer is already in front of whoever reads the room (since 0.34.2).
 */
/*
 * Whether @room_id is a room on @agent_id's Matrix channel: a
 * `!room:server` id its `matrix` integration listens in.
 */
gboolean clawt_daemon_agent_takes_matrix_room(ClawtDaemon *self,
                                              const gchar *agent_id,
                                              const gchar *room_id);
void clawt_daemon_crosstalk_note_handback(ClawtDaemon *self,
                                          const gchar *room_id,
                                          const gchar *agent_id);
void clawt_daemon_crosstalk_set_provider(ClawtDaemon *self,
                                         AiProvider  *provider);
guint clawt_daemon_crosstalk_rewrites_pending(ClawtDaemon *self);
void clawt_daemon_crosstalk_set_channel_send(ClawtDaemon *self,
                                             ClawtDaemonCrosstalkChannelSend send,
                                             gpointer user_data);
ClawtCrosstalk *clawt_daemon_crosstalk_get_tracker(ClawtDaemon *self);

void clawt_daemon_grok_start(ClawtDaemon *self);
void clawt_daemon_grok_stop(ClawtDaemon *self);

/*
 * A configured grokbot, listed beside the agents.  @id is "grok:<name>".
 * describe writes one agent object; append writes one per configured bot.
 */
gboolean clawt_daemon_grok_is_external(ClawtDaemon *self, const gchar *id);
gboolean clawt_daemon_grok_describe(ClawtDaemon *self, JsonBuilder *builder,
                                    const gchar *id);
void clawt_daemon_grok_append_externals(ClawtDaemon *self,
                                        JsonBuilder *builder);

/*
 * clawt_daemon_grok_send:
 * @self: the daemon
 * @agent_id: whose job it is; the bot must be shared with this agent
 * @room_id: (nullable): the conversation the answer comes back into;
 *   %NULL is the direct room between @agent_id and grok:<bot>
 * @task_id: (nullable): the task the asking turn was working on
 * @depth: the hop depth the answer arrives at
 * @bot_asked: the bot, as the agent named it
 * @instructions: what to do
 * @context: (nullable): data to do it with
 * @ttl_minutes: how long to wait; 0 is grok.job_ttl_minutes
 * @done: (scope async): called once with the outcome
 * @done_data: for @done
 * @done_destroy: (nullable): called with @done_data *instead of* @done
 *   when the send can no longer be answered -- the daemon stopped first.
 *   It must not use the daemon.  Never called after @done.
 */
void clawt_daemon_grok_send(ClawtDaemon          *self,
                            const gchar          *agent_id,
                            const gchar          *room_id,
                            const gchar          *task_id,
                            gint                  depth,
                            const gchar          *bot_asked,
                            const gchar          *instructions,
                            const gchar          *context,
                            gint64                ttl_minutes,
                            ClawtDaemonGrokSent   done,
                            gpointer              done_data,
                            GDestroyNotify        done_destroy);

/*
 * clawt_daemon_grok_sweep:
 * @self: the daemon
 * @now: microseconds
 *
 * Gives up every open job past its deadline and tells its agent, and
 * -- at most once an hour of @now -- prunes settled jobs older than
 * grok.retention_days.  The timer calls it every thirty seconds; a test
 * calls it with a clock of its own.
 *
 * Asynchronous since VENTURE #374: the reads and writes are the Grok
 * store worker's, and the agents are told from its completion on the
 * daemon's context.  A sweep still queued answers for this one too.  A
 * test follows it with clawt_daemon_grok_test_drain().
 */
void clawt_daemon_grok_sweep(ClawtDaemon *self, gint64 now);

/**
 * clawt_daemon_grok_attention:
 * @self: the daemon
 * @now: microseconds
 *
 * How many Grok jobs ask for somebody: those whose state needs
 * attention (failed, needs input, expired, refused) and which settled
 * within grok.attention_days of @now -- every one of them when that is
 * 0.  Over the whole store, for a badge or a notification count; the
 * `grok.jobs` reply counts its own listing with the same rule.  @now is
 * a parameter so a test can move the clock.
 *
 * Read from an in-memory copy the daemon keeps of the jobs whose state
 * needs attention (VENTURE #374), never from the store: it is asked on
 * the daemon's thread.  A test that writes the store directly calls
 * clawt_daemon_grok_test_drain() first, which reads that copy again.
 *
 * Returns: the count, 0 without a store
 */
guint clawt_daemon_grok_attention(ClawtDaemon *self, gint64 now);

/*
 * clawt_daemon_grok_attention_jobs:
 * @self: the daemon
 * @now: microseconds
 *
 * The jobs clawt_daemon_grok_attention() counts, for a list that names
 * them -- notice.list's Grok section.
 *
 * Returns: (transfer full) (element-type ClawtGrokJob): the jobs
 */
GPtrArray *clawt_daemon_grok_attention_jobs(ClawtDaemon *self, gint64 now);

/*
 * grok.attention_days and grok.retention_days as the daemon uses them:
 * read from the config and clamped (0..365 and 1..3650).
 */
gint64 clawt_daemon_grok_attention_days(ClawtDaemon *self);

/*
 * clawt_daemon_grok_rename_agent:
 *
 * An agent's jobs, replies and conversations with bots, under its new id.
 * The stored ones on the Grok store's worker.
 */
void clawt_daemon_grok_rename_agent(ClawtDaemon *self, const gchar *from,
                                    const gchar *to);
gint64 clawt_daemon_grok_retention_days(ClawtDaemon *self);

/*
 * clawt_daemon_grok_get_store:
 *
 * Test only.  The store is opened by its worker (VENTURE #374), so this
 * first waits, on the daemon's context, for every store job queued so
 * far -- the open included.  The worker is idle when it returns, and
 * the test may use the store from its own thread until it queues more.
 *
 * Returns: (transfer none) (nullable): the job store, for a test
 */
ClawtGrokStore *clawt_daemon_grok_get_store(ClawtDaemon *self);

/*
 * clawt_daemon_grok_take_agent_reply:
 *
 * An agent's message in a room: kept for, and pushed to, the bot whose
 * conversation it is -- or ignored when the room is not one.  The event
 * bus calls it for every `message`; public to the daemon so a test can.
 * The store write is queued, in order, for the store worker; this
 * returns at once (VENTURE #374).
 */
void clawt_daemon_grok_take_agent_reply(ClawtDaemon *self,
                                        const gchar *room_id,
                                        const gchar *from,
                                        const gchar *text);

/*
 * clawt_daemon_grok_handle:
 *
 * The listener's Grok routes -- a report on /grok/<job>, or one MCP
 * message on /mcp/grok -- run as the listener runs them: one job on the
 * store worker, applied on the daemon's context.  In-process only: it
 * waits for that job by iterating the daemon's context, which the
 * listener never does.  Public to the daemon so a test can drive it
 * without a socket.
 *
 * Returns: (transfer full) (nullable): the response body
 */
gchar *clawt_daemon_grok_handle(ClawtDaemon        *self,
                                ClawtWebhookRoute   route,
                                const gchar        *job_id,
                                GHashTable         *headers,
                                const guchar       *body,
                                gsize               body_length,
                                guint              *out_status,
                                const gchar       **out_content_type);

/*
 * clawt_daemon_grok_test_hold_report_worker: (skip)
 * @hold: %TRUE to block the next report worker, %FALSE to release it
 *
 * Test only.  When @hold is %TRUE, a report worker that has already
 * passed its stopped check waits before it reads anything about the
 * report.  Stop can finalize the daemon in that window.  %FALSE
 * releases every worker waiting there.  Production leaves the hold
 * unset, and the worker does not lock.
 */
void clawt_daemon_grok_test_hold_report_worker(gboolean hold);

/*
 * clawt_daemon_grok_test_report_worker_waiting: (skip)
 *
 * Test only.  %TRUE once a report worker is blocked in the hold above,
 * and %FALSE again once that hold has released it.
 *
 * Returns: whether a report worker is waiting in the hold
 */
gboolean clawt_daemon_grok_test_report_worker_waiting(void);

/*
 * clawt_daemon_grok_test_hold_store_worker: (skip)
 * @hold: %TRUE to park the store worker before its next job
 *
 * Test only.  When @hold is %TRUE the Grok store worker waits before it
 * starts its next job -- the close stop queues included -- so a test can
 * stop the daemon with jobs still queued.  %FALSE releases it.
 */
void clawt_daemon_grok_test_hold_store_worker(gboolean hold);

/*
 * clawt_daemon_grok_test_fail_next_remove: (skip)
 *
 * Test only.  The next grok.remove's delete fails as a store error
 * would, after any cancel it made.
 */
void clawt_daemon_grok_test_fail_next_remove(void);

/*
 * clawt_daemon_grok_test_hold_send: (skip)
 * @daemon: a started daemon with Grok jobs
 * @done: answered with the stop's refusal, consuming @done_data
 * @done_data: what @done or @done_destroy releases
 * @done_destroy: the release when @done is never called
 *
 * Test only.  Parks a send as if it were waiting for tailscaled's
 * answer, so a test can stop the daemon with one held.  Stop must
 * answer it exactly once (VENTURE #758).
 */
void clawt_daemon_grok_test_hold_send(ClawtDaemon         *daemon,
                                      ClawtDaemonGrokSent  done,
                                      gpointer             done_data,
                                      GDestroyNotify       done_destroy);

/*
 * clawt_daemon_grok_test_store_worker_waiting: (skip)
 *
 * Test only.  %TRUE while the store worker is parked by the hold above.
 *
 * Returns: whether the store worker is waiting in the hold
 */
gboolean clawt_daemon_grok_test_store_worker_waiting(void);

/*
 * clawt_daemon_grok_test_store_closes: (skip)
 *
 * Test only.  How many Grok stores the worker has closed, process-wide:
 * the close is the last job stop queues, so a test waits for this to
 * move to know every job queued before stop has run.
 *
 * Returns: the count
 */
guint clawt_daemon_grok_test_store_closes(void);

/*
 * clawt_daemon_grok_test_set_mcp_url: (skip)
 * @url: (nullable): the MCP endpoint to report, or %NULL to ask again
 *
 * Test only.  Process-wide: while set, the daemon takes @url as the MCP
 * endpoint a bot can reach, as it would on a machine whose listener is
 * on the tailnet -- which a test daemon's never is.  grok.setup refuses
 * without an endpoint (VENTURE #349), so its tests set one.  Set and
 * cleared from the test's own thread with no request in flight.
 */
void clawt_daemon_grok_test_set_mcp_url(const gchar *url);

/*
 * clawt_daemon_grok_test_set_store_inline: (skip)
 * @on: %TRUE to run store jobs inline
 *
 * Test only.  Process-wide: while on, a Grok store job runs on the
 * calling thread and its completion is called before the queueing call
 * returns -- the earliest a completion can come.  A caller that read
 * what it handed the task after queueing it would use freed memory, and
 * the tests that set this prove none does (VENTURE #349).  Set and
 * cleared from the test's own thread with no request in flight.
 */
void clawt_daemon_grok_test_set_store_inline(gboolean on);

/* How long clawt_daemon_run() waits for the Grok store worker to finish. */
#define CLAWT_GROK_CLOSE_WAIT_SECONDS (10)

/*
 * How long a stopping clawtillad waits for the store writer, per flush
 * (VENTURE #719): a writer stuck on one job costs this once, and the
 * generated unit's TimeoutStopSec is 30.
 */
#define CLAWT_STOP_STORE_WAIT_SECONDS (10)

/*
 * clawt_daemon_grok_wait_closed: (skip)
 * @timeout_usec: the longest to wait
 *
 * Blocks until every Grok store close that stop has queued has run --
 * and with it every store job queued before that stop.  For
 * clawt_daemon_run(), after its loop has quit and before the process
 * exits; never call it while a loop that the worker's completions need
 * is meant to be running.
 *
 * Returns: %TRUE if the worker finished in time
 */
gboolean clawt_daemon_grok_wait_closed(gint64 timeout_usec);

/*
 * clawt_daemon_grok_test_drain: (skip)
 * @self: the daemon
 *
 * Test only.  Reads the attention copy from the store again, in the
 * queue's turn, then waits on the daemon's context until every Grok
 * store job queued so far has run and been applied.
 */
void clawt_daemon_grok_test_drain(ClawtDaemon *self);

JsonNode *clawt_daemon_provider_usage_snapshot(ClawtDaemon *self,
                                               gboolean     refresh);
JsonNode *clawt_daemon_handle_provider_usage(ClawtDaemon *self,
                                             const gchar *kind,
                                             JsonNode    *request,
                                             JsonObject  *payload,
                                             gboolean    *handled);

/*
 * Stores one login's answer (a usage report, or why there is none) and
 * publishes usage.providers_changed.  Called by the query when it lands.
 */
void clawt_daemon_provider_usage_landed(ClawtDaemon  *self,
                                        const gchar  *login_id,
                                        JsonNode     *report,
                                        const GError *error);
void clawt_provider_usage_login_free(ClawtProviderUsageLogin *login);
void clawt_daemon_provider_usage_stop(ClawtDaemon *self);

/* The office (daemon-office.c, 0.56.0). */
JsonNode *clawt_daemon_handle_office(ClawtDaemon *self,
                                     const gchar *kind,
                                     JsonNode    *request,
                                     JsonObject  *payload,
                                     gboolean    *handled);
const gchar *clawt_daemon_fleet_id(ClawtDaemon *self);
GStrv    clawt_daemon_office_world_dirs(ClawtDaemon *self);
/* Where the shipped default bodies are: beside the binary, then installed. */
GStrv    clawt_daemon_office_body_dirs(void);
/* A default body's directory by id, the first of the body dirs that has it, or NULL. */
gchar   *clawt_daemon_office_body_dir(const gchar *body);
void     clawt_daemon_office_setup(ClawtDaemon *self);
void     clawt_daemon_office_teardown(ClawtDaemon *self);
void     clawt_daemon_office_reconfigure(ClawtDaemon *self);
JsonNode *clawt_daemon_office_layout(ClawtDaemon *self, const gchar *world_id,
                                     GError **error);

/* The custodial team and the office tools (daemon-office-custodial.c, 0.58.0). */
void     clawt_daemon_office_custodial_setup(ClawtDaemon *self);
gchar   *clawt_daemon_office_custodial_team(ClawtDaemon *self);
gchar   *clawt_daemon_office_characters_dir(ClawtDaemon *self);
gchar   *clawt_daemon_office_agent_picture(ClawtAgentConfig *agent);
gboolean clawt_daemon_office_read_picture(ClawtAgentConfig  *agent,
                                          gchar            **out_name,
                                          gchar            **out_data,
                                          gsize             *out_length,
                                          GError           **error);
gboolean clawt_daemon_office_custodians_install(ClawtDaemon  *self,
                                                const gchar  *team,
                                                gboolean      start,
                                                GPtrArray    *out_created,
                                                GError      **error);
gchar   *clawt_daemon_office_commission_character(ClawtDaemon  *self,
                                                  const gchar  *agent_id,
                                                  GError      **error);

/* Other fleets' people, visiting (daemon-office-peers.c, 0.64.0). */
void      clawt_daemon_office_peers_touch(ClawtDaemon *self);
JsonArray *clawt_daemon_office_peers_entries(ClawtDaemon *self);
void      clawt_daemon_office_peers_merge(ClawtDaemon *self, JsonArray *participants,
                                          gint64 now);
JsonNode *clawt_daemon_office_peers_status(ClawtDaemon *self);
void      clawt_daemon_office_peers_stop(ClawtDaemon *self);
/* After a reload: the peers are read again if office.peers changed. */
void      clawt_daemon_office_peers_reconfigure(ClawtDaemon *self);
JsonNode *clawt_daemon_office_peer_pair(ClawtDaemon *self, JsonNode *request,
                                        const gchar *name, const gchar *code);
/*
 * A peer fleet's office.snapshot, made safe to draw: only the peer's own
 * people, each a read-only `external` participant named "<peer>:<id>",
 * every string bounded, at most 200.  NULL with @error when the answer is
 * not a snapshot or is this fleet's own.
 */
JsonArray *clawt_daemon_office_peer_sanitize(const gchar  *peer_name,
                                             JsonObject   *snapshot,
                                             const gchar  *our_fleet,
                                             gchar       **out_fleet,
                                             GError      **error);

/* A character made by the daemon itself (daemon-office-generate.c, 0.60.0). */
gchar   *clawt_daemon_office_store_api_key(ClawtDaemon  *self,
                                           const gchar  *service,
                                           const gchar  *key,
                                           GError      **error);
gboolean clawt_daemon_office_generate_ask(ClawtDaemon  *self,
                                          const gchar  *agent_id,
                                          gchar       **out_service,
                                          GError      **error);
void     clawt_daemon_office_generate_start(ClawtDaemon *self, const gchar *agent_id);
gboolean clawt_daemon_office_generate_settle(ClawtDaemon   *self,
                                             ClawtDecision *decision,
                                             const gchar   *how);

/* Ephemeral agents (daemon-ephemeral.c, 0.55.0). */
JsonNode *clawt_daemon_handle_ephemeral(ClawtDaemon *self,
                                        const gchar *kind,
                                        JsonNode    *request,
                                        JsonObject  *payload,
                                        gboolean    *handled);
/* queued on the store writer (VENTURE #416); a failure is logged there */
gboolean clawt_daemon_ephemeral_save(ClawtDaemon *self, GError **error);
void     clawt_daemon_ephemeral_load(ClawtDaemon *self);

/*
 * Whether @agent_id is a helper that may do what its parent may not, by
 * the checks a spawn makes; asked at every start.
 */
gboolean clawt_daemon_ephemeral_refusal(ClawtDaemon  *self,
                                        const gchar  *agent_id,
                                        GError      **error);

/*
 * Stops each running helper that is refused, and tells its parent.  With
 * @stopped, which is inside an array, an {agent, message} for each.
 */
void     clawt_daemon_ephemeral_judge(ClawtDaemon *self, JsonBuilder *stopped);
/* a reload's: the ephemeral agents @previous held, into self->config */
void     clawt_daemon_ephemeral_carry(ClawtDaemon *self,
                                      ClawtConfig *previous);
gboolean clawt_daemon_ephemeral_has_children(ClawtDaemon *self,
                                             const gchar *parent_id);
/* the new agent's id, or NULL with @error set */
gchar   *clawt_daemon_ephemeral_spawn(ClawtDaemon  *self,
                                      const gchar  *parent_id,
                                      JsonObject   *args,
                                      GError      **error);
/* @caller_id NULL is the operator, who may reap any helper.
 * Waits until the files are gone.  In-process only: a test, or a
 * handler that cannot defer.  A serving caller uses
 * clawt_daemon_ephemeral_reap_later(). */
gboolean clawt_daemon_ephemeral_reap(ClawtDaemon  *self,
                                     const gchar  *caller_id,
                                     const gchar  *agent_id,
                                     gboolean      force,
                                     GError      **error);

/*
 * The same reap, without waiting.  The mailbox close is queued before
 * the tree removal.  @done (nullable) runs on the daemon's context
 * once the trees have been removed; on %FALSE @data is not taken.
 * A %NULL @done logs a removal failure and drops it.
 */
gboolean clawt_daemon_ephemeral_reap_later(ClawtDaemon         *self,
                                          const gchar         *caller_id,
                                          const gchar         *agent_id,
                                          gboolean             force,
                                          ClawtAgentPurgeDone  done,
                                          gpointer             data,
                                          GDestroyNotify       destroy,
                                          GError             **error);
void     clawt_daemon_ephemeral_reparent(ClawtDaemon *self, const gchar *gone_id);
void     clawt_daemon_ephemeral_rename_parent(ClawtDaemon *self,
                                              const gchar *from,
                                              const gchar *to);
void     clawt_daemon_ephemeral_sweep(ClawtDaemon *self, gint64 now);
void     clawt_daemon_ephemeral_setup(ClawtDaemon *self);
void     clawt_daemon_ephemeral_teardown(ClawtDaemon *self);
/*
 * Starts helper @agent_id, and tries again with a growing delay when it
 * does not start; after the last try its open tasks are failed and its
 * parent told (VENTURE #721).  Nothing under ephemeral_no_start.
 */
void     clawt_daemon_ephemeral_start(ClawtDaemon *self, const gchar *agent_id);
/* whether helper @agent_id has open work to be started for at daemon start */
gboolean clawt_daemon_ephemeral_wants_start(ClawtDaemon *self,
                                            const gchar *agent_id);
/* every waiting retry dropped: the daemon is stopping */
void     clawt_daemon_ephemeral_retries_cancel(ClawtDaemon *self);
void     clawt_daemon_ephemeral_add_members(ClawtAgentConfig *agent,
                                            JsonBuilder      *builder);
gchar   *clawt_daemon_ephemeral_describe(ClawtDaemon *self, const gchar *parent_id);

JsonNode *clawt_daemon_handle_grok(ClawtDaemon *self,
                                   const gchar *kind,
                                   JsonNode    *request,
                                   JsonObject  *payload,
                                   gboolean    *handled);

/*
 * clawt_daemon_venture_replay_tick:
 * @self: the daemon
 *
 * Reads the business-event feed for every `provider: venture` trigger
 * that names a `replay_connector`, once.  Called by the replay timer;
 * public to the daemon so a test can drive it without waiting a minute.
 */
void clawt_daemon_venture_replay_tick(ClawtDaemon *self);

/*
 * clawt_daemon_venture_replay_set_session:
 * @self: the daemon
 * @session: the session the feed is read on from now on
 *
 * For tests: points the replay at a socket the test serves.
 */
void clawt_daemon_venture_replay_set_session(ClawtDaemon *self,
                                             SoupSession *session);

/*
 * clawt_daemon_venture_replay_page:
 * @self: the daemon
 * @trigger_id: the trigger the page was read for
 * @body: (array length=length): one page of `/api/v1/business-events`
 * @length: its length, or -1
 * @baseline: %TRUE to only find where the feed ends, delivering nothing
 * @out_count: (out) (optional): how many events were on the page
 * @error: (out) (optional): why the page was not taken
 *
 * Delivers one page through clawt_daemon_trigger_deliver() and then, and
 * only then, saves its cursor.  A baseline page that is full is not the
 * end, and its cursor is returned without being saved.  Split from the HTTP so a test can drive
 * the whole of the catch-up without a server.
 *
 * Returns: (transfer full) (nullable): where the next page starts, or %NULL if
 *   the page was not taken and must be read again
 */
gchar *clawt_daemon_venture_replay_page(ClawtDaemon  *self,
                                        const gchar  *trigger_id,
                                        const gchar  *body,
                                        gssize        length,
                                        gboolean      baseline,
                                        guint        *out_count,
                                        GError      **error);

gboolean
clawt_daemon_venture_answer(ClawtDaemon *self, ClawtDecision *decision);

JsonNode *
clawt_daemon_handle_trigger(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

JsonNode *
clawt_daemon_handle_control(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/*
 * Answers every event.list still being read and lets its worker go.  Safe
 * to repeat; called before the IPC server stops.
 */
void
clawt_daemon_event_reads_teardown(
    ClawtDaemon  *self
);

JsonNode *
clawt_daemon_handle_misc(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

JsonNode *
clawt_daemon_handle_agent(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

JsonNode *
clawt_daemon_handle_memory(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

JsonNode *
clawt_daemon_handle_sentinel(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/*
 * daemon-sentinel.c: the command a scan runs (NULL for the CLI resolved
 * beside the daemon; a test names its own), and dropping a running scan
 * when the daemon stops.
 */
void clawt_daemon_sentinel_set_command(ClawtDaemon *self,
                                       const gchar *command);
void clawt_daemon_sentinel_teardown(ClawtDaemon *self);

/*
 * daemon-rescue.c: a room's turn began, showed something (a step or a
 * reply; @room_id NULL for every room of the agent), and the sweep that
 * offers the silent ones.  `turn.rescue` is the client surface.
 */
void clawt_daemon_rescue_begin(ClawtDaemon *self, const gchar *agent_id,
                               const gchar *room_id);
void clawt_daemon_rescue_life(ClawtDaemon *self, const gchar *agent_id,
                              const gchar *room_id);
void clawt_daemon_rescue_sweep(ClawtDaemon *self);

/*
 * daemon-steps.c: saved steps.  A turn began or ended (the agent edge),
 * and an acting desktop call passed the gate, with its arguments.
 */
void clawt_daemon_steps_turn_began(ClawtDaemon *self, const gchar *agent_id);
void clawt_daemon_steps_turn_ended(ClawtDaemon *self, const gchar *agent_id);
void clawt_daemon_steps_note_call(ClawtDaemon *self, const gchar *agent_id,
                                  const gchar *tool, JsonObject *arguments);

JsonNode *
clawt_daemon_handle_steps(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

JsonNode *
clawt_daemon_handle_rescue(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

JsonNode *
clawt_daemon_handle_egress(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/*
 * The egress gate and broker (daemon-egress.c).  ensure() makes and
 * binds them; prepare_agent() hands a process runtime its network for
 * the next start, refusing rather than downgrading; add_status() writes
 * an agent's `egress` member for agent.show; refresh_allowlist() reads
 * egress.allow into the running gate; stop() and release() are the
 * daemon's own stop and dispose.
 */
gboolean clawt_daemon_egress_ensure(ClawtDaemon *self, GError **error);

/* The gate's socket for @gate_id -- an agent, or a shared browser as
 * "browser:ID" -- bound when it is not yet.  On the daemon's context. */
gchar *clawt_daemon_egress_open_gate(ClawtDaemon  *self,
                                     const gchar  *gate_id,
                                     GError      **error);
gboolean clawt_daemon_egress_prepare_agent(ClawtDaemon          *self,
                                           ClawtAgentConfig     *config,
                                           ClawtProcessRuntime  *runtime,
                                           GError              **error);
void clawt_daemon_egress_add_status(ClawtDaemon *self, JsonBuilder *builder,
                                    ClawtAgent *agent);
void clawt_daemon_egress_refresh_allowlist(ClawtDaemon *self);
void clawt_daemon_egress_stop(ClawtDaemon *self);
void clawt_daemon_egress_release(ClawtDaemon *self);

JsonNode *
clawt_daemon_handle_broker(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/*
 * The integration broker (daemon-broker.c).  sync() starts or stops it to
 * match `broker.enabled`, at daemon start and after every reload; stop()
 * and release() are the daemon's own stop and dispose.
 * refuse_managed() is the error for an edit aimed at one of the
 * broker's connectors, or NULL when @name is not one.
 */
void clawt_daemon_broker_sync(ClawtDaemon *self);
void clawt_daemon_broker_stop(ClawtDaemon *self);
void clawt_daemon_broker_release(ClawtDaemon *self);
JsonNode *clawt_daemon_broker_refuse_managed(ClawtDaemon *self,
                                             JsonNode    *request,
                                             const gchar *name);

JsonNode *
clawt_daemon_handle_mount(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

JsonNode *
clawt_daemon_handle_image(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

JsonNode *
clawt_daemon_handle_revision(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);
JsonNode *clawt_daemon_handle_fleet(ClawtDaemon  *self,
                                    const gchar  *kind,
                                    JsonNode     *request,
                                    JsonObject   *payload,
                                    gboolean     *handled);
JsonNode *clawt_daemon_handle_skill_tests(ClawtDaemon  *self,
                                          const gchar  *kind,
                                          JsonNode     *request,
                                          JsonObject   *payload,
                                          gboolean     *handled);
void clawt_daemon_skill_tests_settled(ClawtDaemon *self, ClawtTask *task);
void clawt_daemon_skill_tests_readd(ClawtDaemon *self, ClawtConfig *previous);
void clawt_daemon_skill_tests_teardown(ClawtDaemon *self);
void clawt_daemon_skill_tests_sweep(ClawtDaemon *self);

/*
 * daemon-rehearsal.c (VENTURE #148).  rehearsal_of() names the rehearsal
 * an agent is a copy for, from the configuration only a scratch agent
 * can claim it in; note_call() records one call a copy made; can_copy()
 * is the refusal (VM, shared machine, unhookable CLI, no bwrap), with
 * the computer type a copy would get; begin() starts one, as the CLI
 * and tests do; settled(), turn_began() and charge() are the daemon's
 * hooks for the root task's end, the turn limit and the budget;
 * quarantines() says an event is a rehearsal's, which no plugin,
 * automation, linked fleet, Grok bot or trigger is shown;
 * contain_review() keeps a review from crossing a rehearsal's edge,
 * whichever door set the reviewer.
 */
const gchar *clawt_daemon_rehearsal_of(ClawtDaemon *self,
                                       const gchar *agent_id);
/* The live agent @agent_id is a rehearsal's copy of, or NULL. */
const gchar *clawt_daemon_rehearsal_live_of(ClawtDaemon *self,
                                            const gchar *agent_id);
void clawt_daemon_rehearsal_note_call(ClawtDaemon               *self,
                                      const gchar               *agent_id,
                                      const gchar               *room,
                                      const gchar               *tool,
                                      ClawtRehearsalDisposition  disposition,
                                      const gchar               *label,
                                      JsonObject                *arguments);
gboolean clawt_daemon_rehearsal_can_copy(ClawtDaemon  *self,
                                         const gchar  *agent_id,
                                         gchar       **out_computer,
                                         GError      **error);
const gchar *clawt_daemon_rehearsal_begin(ClawtDaemon  *self,
                                          JsonObject   *spec,
                                          const gchar  *started_by,
                                          GError      **error);
void clawt_daemon_rehearsal_settled(ClawtDaemon *self, ClawtTask *task);

/*
 * clawt_daemon_rehearsal_test_drain: (skip)
 *
 * Test only.  Runs the daemon's context until every finished
 * rehearsal's diffs are collected and its report written: the diffs are
 * taken on a worker (VENTURE #768), so the report lands a little after
 * the rehearsal ends.
 */
void clawt_daemon_rehearsal_test_drain(ClawtDaemon *self);
void clawt_daemon_rehearsal_turn_began(ClawtDaemon *self,
                                       const gchar *agent_id);
gboolean clawt_daemon_rehearsal_charge(ClawtDaemon *self,
                                       const gchar *agent_id,
                                       gint64       cost_micros);
gboolean clawt_daemon_rehearsal_quarantines(ClawtDaemon *self,
                                            ClawtEvent  *event);
gboolean clawt_daemon_rehearsal_contain_review(ClawtDaemon *self,
                                               ClawtTask   *task);
void clawt_daemon_rehearsal_setup(ClawtDaemon *self);
void clawt_daemon_rehearsal_readd(ClawtDaemon *self, ClawtConfig *previous);
void clawt_daemon_rehearsal_teardown(ClawtDaemon *self);
JsonNode *clawt_daemon_handle_rehearsal(ClawtDaemon  *self,
                                        const gchar  *kind,
                                        JsonNode     *request,
                                        JsonObject   *payload,
                                        gboolean     *handled);
gchar *clawt_daemon_skill_test_verdict(const gchar         *result,
                                       const gchar * const *expect,
                                       const gchar * const *reject);
/*
 * @opened: what clawt_daemon_start_stores_open() read; its revisions
 * store is taken (NULL: it would not open, and the reason is there).
 */
void clawt_daemon_revisions_setup(ClawtDaemon            *self,
                                  ClawtDaemonStartStores *opened);
void clawt_daemon_change_notes_rebase(ClawtDaemon *self);
/*
 * Agents' inboxes (daemon-inbox.c).  setup() opens <state_dir>/inbox.db,
 * hands the tools their hook and starts watching; sync() rebuilds the
 * accounts from the config after a reload; jmap_url() is the fleet's
 * mail server as an inbox reaches it.
 */
void clawt_daemon_inbox_setup(ClawtDaemon *self);
void clawt_daemon_inbox_teardown(ClawtDaemon *self);
/*
 * The accounts as the configuration has them.  @asked for a reload
 * somebody asked for: each credential is read again too, and an account
 * whose credential has been taken away is stopped.
 */
void clawt_daemon_inbox_sync(ClawtDaemon *self, gboolean asked);

/* Test only: every wait before a credential is read again is @usec older. */
void clawt_daemon_inbox_test_age(ClawtDaemon *self, gint64 usec);
gchar *clawt_daemon_mailserver_jmap_url(ClawtDaemon  *self,
                                        GError      **error);
JsonNode *
clawt_daemon_handle_inbox(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/*
 * The fleet's Stalwart (daemon-mailserver.c).  sync() starts or stops a
 * managed one to match `mailserver.mode`; stop() and release() are the
 * daemon's own stop and dispose; provision makes an account for an
 * agent and answers its address, login and password.  @reread is whether
 * a running one's `command:` relay password is run again though the
 * reference is the same: for a reload somebody asked for, not for the one
 * every saved setting ends in.
 */
void clawt_daemon_mailserver_sync(ClawtDaemon *self, gboolean reread);
void clawt_daemon_mailserver_stop(ClawtDaemon *self);
void clawt_daemon_mailserver_release(ClawtDaemon *self);
/*
 * The administrator's password for an external server, or %NULL when there
 * is none to ask for.  Whoever is about to provision, or to ask the server
 * anything, asks for it first: neither waits for it.
 */
ClawtSecretRef *clawt_daemon_mailserver_admin_ref(ClawtDaemon *self);
void clawt_daemon_mailserver_provision_async(ClawtDaemon         *self,
                                             const gchar         *name,
                                             const gchar         *domain,
                                             const gchar         *display_name,
                                             GAsyncReadyCallback  callback,
                                             gpointer             user_data);
gboolean clawt_daemon_mailserver_provision_finish(GAsyncResult  *result,
                                                  gchar        **address,
                                                  gchar        **login,
                                                  gchar        **secret,
                                                  GError       **error);
JsonNode *
clawt_daemon_handle_mailserver(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

void clawt_daemon_media_setup(ClawtDaemon *self);
void clawt_daemon_media_teardown(ClawtDaemon *self);

/* The jobs @from asked for are @to's to collect. */
void clawt_daemon_media_rename_agent(ClawtDaemon *self, const gchar *from,
                                     const gchar *to);
struct _AiMediaGenerator *clawt_daemon_media_office_client(ClawtDaemon  *self,
                                                           const gchar  *service,
                                                           GError      **error);

/*
 * Whether the office has a key for @service, for a question somebody is
 * being asked now: %FALSE with why not.  One a `command:` answers counts
 * as there, since asking it may wait.
 */
gboolean clawt_daemon_media_office_check(ClawtDaemon *self, const gchar *service,
                                         GError **error);

/*
 * %TRUE when clawt_daemon_media_office_client() has to wait for a key:
 * @func is called once it answered and makes the client then.  %FALSE,
 * with @func not called, when it can be made now.
 */
gboolean clawt_daemon_media_office_wait(ClawtDaemon *self, const gchar *service,
                                        ClawtDaemonSecretFunc func, gpointer data);
void clawt_daemon_media_fetch_async(ClawtDaemon               *self,
                                    struct _AiMediaGenerator  *client,
                                    const gchar               *url,
                                    gsize                      max_bytes,
                                    GAsyncReadyCallback        callback,
                                    gpointer                   user_data);
GBytes *clawt_daemon_media_fetch_finish(GAsyncResult  *result,
                                        GError       **error);
void clawt_daemon_office_tell_operator(ClawtDaemon *self, const gchar *agent_id,
                                       const gchar *body);
gboolean clawt_daemon_office_media_wanted(ClawtDaemon *self);
gboolean clawt_daemon_office_media_ask(ClawtDaemon  *self,
                                       const gchar  *agent_id,
                                       gboolean      all_roads,
                                       GError      **error);
void clawt_daemon_office_media_start(ClawtDaemon *self, const gchar *agent_id);
/*
 * A test hook: how long a finished character's import sleeps on its pool
 * thread before it writes, so a test can show the daemon's context keeps
 * running while the import is slow (VENTURE #416).  0 for none.
 */
void clawt_daemon_office_media_set_import_delay(guint milliseconds);

/*
 * clawt_daemon_office_media_record_spend:
 * @self: the daemon
 * @agent_id: whose office character the jobs made
 * @service: `meshy` or `pixellab`
 * @jobs: (element-type AiMediaJob): every billed call
 *
 * Records what @jobs cost into @agent_id's media spend, on the store
 * writer (VENTURE #361), and has the daily caps read @agent_id again once
 * the rows are written.  Never touches the file on the calling thread.
 */
void clawt_daemon_office_media_record_spend(ClawtDaemon *self,
                                            const gchar *agent_id,
                                            const gchar *service,
                                            GPtrArray   *jobs);
gchar *clawt_daemon_office_restyle_ask(ClawtDaemon  *self,
                                       const gchar  *base_id,
                                       const gchar  *name,
                                       const gchar  *style,
                                       gboolean      two_d,
                                       gboolean      three_d,
                                       const gchar  *asked_by,
                                       GError      **error);
void clawt_daemon_office_restyle_start(ClawtDaemon *self, const gchar *decision_id);

/*
 * The office world @name is being assembled (VENTURE #906 item 4):
 * claimed before a restyle's assembly goes to its worker, released when
 * it is told.  FALSE when another restyle of that name holds it -- two
 * workers otherwise interleaved removing, copying and renaming one
 * .NAME.making directory.  On the daemon's context only.
 */
gboolean clawt_daemon_office_restyle_claim(ClawtDaemon *self,
                                           const gchar *name);
void     clawt_daemon_office_restyle_release(ClawtDaemon *self,
                                             const gchar *name);
void clawt_daemon_change_notes_saved(ClawtDaemon *self, const gchar *text);
void clawt_daemon_change_notes_teardown(ClawtDaemon *self);
void clawt_daemon_revisions_teardown(ClawtDaemon *self);
void clawt_daemon_revisions_watch_skills(ClawtDaemon *self);
void clawt_daemon_revisions_record_file(ClawtDaemon *self,
                                        const gchar *kind,
                                        const gchar *subject,
                                        const gchar *path,
                                        const gchar *author);
void clawt_daemon_revisions_record_text(ClawtDaemon *self,
                                        const gchar *kind,
                                        const gchar *subject,
                                        const gchar *text,
                                        const gchar *author);
void clawt_daemon_revisions_record_persona(ClawtDaemon      *self,
                                           ClawtAgentConfig *agent,
                                           const gchar      *only,
                                           const gchar      *author);

JsonNode *
clawt_daemon_handle_project(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);
/*
 * Every agent's state directory, from the configuration only: what a
 * spend read hands to its worker, which lists each one for its
 * databases (clawt_usage_agents_task_spend()).  Never touches a file.
 */
GPtrArray *clawt_daemon_agent_state_dirs(ClawtDaemon *self);
void clawt_daemon_project_remember_spend(ClawtDaemon *self,
                                         const gchar *project_id,
                                         gint64       micros,
                                         gint64       now);
/*
 * @project_id's spend this month, from the cache; a stale figure is read
 * again on a worker and stands meanwhile.  A project never read (added
 * since start) is read on a worker too, never inline (VENTURE #311).
 * The worker starts on the next iteration of the daemon context, so a
 * write the caller still has to queue lands on the store first, and the
 * figure is 0 until it lands -- clawt_daemon_project_spend_known() says
 * which.
 */
gint64 clawt_daemon_project_spend(ClawtDaemon *self,
                                  const gchar *project_id,
                                  gint64       now);
/* The same, %FALSE while a never-read project's first read is out. */
gboolean clawt_daemon_project_spend_known(ClawtDaemon *self,
                                          const gchar *project_id,
                                          gint64       now,
                                          gint64      *out_micros);
/*
 * Reads each of @project_ids' month on a worker and keeps it, at start
 * (VENTURE #718): autostart waits for it (spend_prime_pending), and a
 * hard-stop budget checked meanwhile says the figure is still being
 * read.  It was read inline, on the main thread before anything was
 * served, and on a slow disk that was most of a start systemd killed.
 */
void clawt_daemon_project_prime_spend(ClawtDaemon *self,
                                      GPtrArray   *project_ids,
                                      gint64       now);
/* Drops the start's project read that has not landed (clawt_daemon_stop()). */
void clawt_daemon_project_prime_cancel(ClawtDaemon *self);
/* Drops spend reads still waiting to start.  One already on a worker finishes. */
void clawt_daemon_project_drop_pending_spend(ClawtDaemon *self);
/*
 * Whether @project_id has a hard stop whose figure is not known: nothing
 * can be said about its budget yet, which is not a refusal.  Asking
 * starts the read; clawt_daemon_tasks_release_deferred() is called when
 * it lands.
 */
gboolean clawt_daemon_project_budget_unread(ClawtDaemon *self,
                                            const gchar *project_id);
gboolean clawt_daemon_project_admit(ClawtDaemon  *self,
                                    const gchar  *project_id,
                                    GError      **error);
gboolean clawt_daemon_project_place(ClawtDaemon  *self,
                                    ClawtTask    *task,
                                    const gchar  *named,
                                    const gchar  *repository,
                                    gboolean      review_given,
                                    GError      **error);
gboolean clawt_daemon_project_place_for_tools(ClawtTask    *task,
                                              const gchar  *named,
                                              gboolean      review_given,
                                              gpointer      user_data,
                                              GError      **error);
gboolean clawt_daemon_project_would_admit_best_of(ClawtDaemon  *self,
                                                  const gchar  *named,
                                                  const gchar  *repository,
                                                  gint          count,
                                                  gboolean      review_given,
                                                  const gchar  *origin,
                                                  gchar       **out_reviewer,
                                                  gchar       **out_hold,
                                                  GError      **error);
/* Bind a hold from would_admit to the group it opened.  NULL token
 * is a no-op.  The caller keeps and frees @token. */
void clawt_daemon_project_best_of_bind(ClawtDaemon *self,
                                       const gchar *token,
                                       const gchar *group_id);
/* Drop a hold that never became a group.  NULL token is a no-op. */
void clawt_daemon_project_best_of_drop(ClawtDaemon *self,
                                       const gchar *token);
/*
 * A candidate's charge lowers its share of the hold by what it spent,
 * capped at its slot (VENTURE #195); the rest stays held until it
 * settles.
 */
void clawt_daemon_project_best_of_charge_candidate(ClawtDaemon *self,
                                                   const gchar *group_id,
                                                   const gchar *candidate_id,
                                                   gint64       micros);
/* Release what is left of one candidate's share, on settle.  Once per id. */
void clawt_daemon_project_best_of_release_candidate(ClawtDaemon *self,
                                                    const gchar *group_id,
                                                    const gchar *candidate_id);
/* Release whatever of the group's hold is still outstanding. */
void clawt_daemon_project_best_of_release_group(ClawtDaemon *self,
                                                const gchar *group_id);

JsonNode *
clawt_daemon_handle_team(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

JsonNode *
clawt_daemon_handle_session(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/*
 * Each room's own directory (daemon-session-dir.c, VENTURE #213).  setup
 * runs after the tasks and the sessions are restored: it installs the
 * router's question and follows ::task-changed.  sweep, started by
 * clawt_daemon_start() after clawt_daemon_tasks_reconcile(), cleans up
 * directories whose rooms are over (room_is_over: a task that ended for
 * good, so not one that can be retried, and has no turn left; a session
 * room that is gone).  settle releases what waited for a turn to end.
 * release cleans up one room's
 * directory on a worker (trash, or kept when git would lose work);
 * release_room does it for every agent that has one; release_agent for
 * every directory of an agent (an agent reset).  busy is how many jobs
 * are on workers, for tests.  set_timing changes how long a delivery
 * waits for its directory (wait_ms) and how soon a failed make is tried
 * again (retry_seconds), for tests; 0 keeps a default.
 */
void     clawt_daemon_session_dirs_setup(ClawtDaemon *self);
void     clawt_daemon_session_dirs_teardown(ClawtDaemon *self);
void     clawt_daemon_session_dirs_sweep(ClawtDaemon *self);
void     clawt_daemon_session_dirs_settle(ClawtDaemon *self);
void     clawt_daemon_session_dir_release(ClawtDaemon *self,
                                          const gchar *agent_id,
                                          const gchar *room_id);
void     clawt_daemon_session_dir_release_room(ClawtDaemon *self,
                                               const gchar *room_id);
void     clawt_daemon_session_dirs_release_agent(ClawtDaemon *self,
                                                 const gchar *agent_id);
gboolean clawt_daemon_session_dir_room_is_over(ClawtDaemon *self,
                                               const gchar *agent_id,
                                               const gchar *room_id);
guint    clawt_daemon_session_dirs_busy(ClawtDaemon *self);
void     clawt_daemon_session_dirs_set_timing(ClawtDaemon *self,
                                              guint        wait_ms,
                                              guint        retry_seconds);

void clawt_daemon_sessions_setup(ClawtDaemon *self);
void clawt_daemon_sessions_restore(ClawtDaemon *self);
void clawt_daemon_sessions_teardown(ClawtDaemon *self);
void clawt_daemon_sessions_sweep(ClawtDaemon *self, gint64 now);
void clawt_daemon_sessions_link_up(ClawtDaemon *self, const gchar *agent_id);
void clawt_daemon_sessions_link_closed(ClawtDaemon *self,
                                       const gchar *agent_id);
void clawt_daemon_on_session_dropped(ClawtLinkServer *server,
                                     const gchar    *agent_id,
                                     const gchar    *envelope_id,
                                     const gchar    *session_key,
                                     gboolean        dropped,
                                     const gchar    *reason,
                                     const gchar    *error_text,
                                     ClawtDaemon    *self);

/*
 * Forking a conversation into a new session (daemon-session-fork.c,
 * VENTURE #152).
 */

/*
 * ClawtDaemonSessionForkDone:
 * @self: the daemon
 * @answer: (nullable) (transfer none): the session.fork answer object
 * @error: (nullable): why there is no answer
 * @user_data: what was passed to clawt_daemon_session_fork()
 *
 * Called exactly once for every fork clawt_daemon_session_fork()
 * accepted: at once for a replay, or when the agent answers (or does
 * not, within the timeout) for a native fork.
 */
typedef void (*ClawtDaemonSessionForkDone)(ClawtDaemon  *self,
                                           JsonNode     *answer,
                                           const GError *error,
                                           gpointer      user_data);

/*
 * Starts the fork of @room_id at @message_id.  %FALSE with @error for
 * a refusal (no such room or message, not a one-agent conversation,
 * the message's turn still running, the agent at its open-session cap);
 * @done is then not called.  @allow_native %FALSE forces a replay, for
 * a caller that cannot wait for the agent's answer.
 */
gboolean clawt_daemon_session_fork(ClawtDaemon               *self,
                                   const gchar               *room_id,
                                   const gchar               *message_id,
                                   const gchar               *name,
                                   gboolean                   allow_native,
                                   ClawtDaemonSessionForkDone done,
                                   gpointer                   user_data,
                                   GError                   **error);

void clawt_daemon_on_session_forked(ClawtLinkServer *server,
                                    const gchar     *agent_id,
                                    const gchar     *envelope_id,
                                    const gchar     *new_key,
                                    const gchar     *mode,
                                    const gchar     *reason,
                                    const gchar     *error_text,
                                    ClawtDaemon     *self);

/* The router's preface source: a replayed fork's history, once. */
gchar *clawt_daemon_session_preface(ClawtMailboxRouter *router,
                                    const gchar        *agent_id,
                                    const gchar        *room_id,
                                    gboolean            consume,
                                    gpointer            user_data);

/* Records an answered turn of a session room, for the native rule. */
void clawt_daemon_session_note_answer(ClawtDaemon      *self,
                                      const gchar      *room_id,
                                      ClawtMailboxItem *input,
                                      ClawtMessage     *reply);

/* Watches a session room for its first message (the auto-title). */
void clawt_daemon_session_watch(ClawtDaemon *self, ClawtRoom *room);

void clawt_daemon_sessions_forks_teardown(ClawtDaemon *self);

JsonNode *
clawt_daemon_handle_room(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/*
 * The notification list (daemon-notice.c): notice.list, notice.read,
 * notice.dismiss, notice.clear, notice.mute and notice.unmute.
 */
JsonNode *
clawt_daemon_handle_notice(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/*
 * Opens notices.db, prunes it, and starts listening to the bus; and the
 * reverse.  Both are safe to repeat.
 */
void clawt_daemon_notices_setup(ClawtDaemon *self);
void clawt_daemon_notices_teardown(ClawtDaemon *self);

/*
 * daemon-provenance.c (VENTURE #149): opens provenance.db, prunes it,
 * listens to the bus and hooks the tools; and the reverse.  Both are
 * safe to repeat.
 */
void clawt_daemon_provenance_setup(ClawtDaemon *self);
void clawt_daemon_provenance_teardown(ClawtDaemon *self);

/*
 * A test hook: how long each commit's turn-cost lookup in a `why` answer
 * sleeps first on its worker -- a slow disk, so a test can show the
 * daemon's context keeps running while the usage files are read
 * (VENTURE #416).  0 for none.
 */
void clawt_daemon_provenance_set_cost_delay(guint milliseconds);

/* provenance.keep_days, queued for the ledger's own thread. */
void clawt_daemon_provenance_prune(ClawtDaemon *self);

/*
 * A turn began in @room_id: the task's checkout learns which turn its
 * next commit belongs to.
 */
void clawt_daemon_provenance_turn_began(ClawtDaemon *self,
                                        ClawtAgent  *agent,
                                        const gchar *room_id);

/*
 * A turn in @room_id is ending (its typing indicator's falling edge,
 * called before the agent forgets the turn): when it worked on a task
 * with a checkout, a worker reads the commits between the checkout's
 * base and HEAD and records each one this turn made -- sha, task, agent,
 * turn, request -- so `why` can answer for a commit with no trailers
 * (checkout.provenance: false; VENTURE #366).  Never waits on git here.
 */
void clawt_daemon_provenance_turn_ending(ClawtDaemon *self,
                                         ClawtAgent  *agent,
                                         const gchar *room_id);

/*
 * A test hook: how long each turn-end commit record sleeps on its worker
 * before git runs -- a slow repository, so a test can show the daemon's
 * context keeps running meanwhile (VENTURE #366).  0 for none.
 */
void clawt_daemon_provenance_set_record_delay(guint milliseconds);

/*
 * One streamed step, unredacted as it arrived: kept in the ledger when
 * it can change a file (clawt_provenance_step_from_turn() decides).
 */
void clawt_daemon_provenance_note_step(ClawtDaemon   *self,
                                       ClawtTurnStep *step);

/* provenance.why, provenance.steps */
JsonNode *
clawt_daemon_handle_provenance(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/*
 * clawt_daemon_notices_now:
 *
 * Returns: now in seconds -- the test's clock when `notices_clock` is set
 */
gint64 clawt_daemon_notices_now(ClawtDaemon *self);

/*
 * A test hook: how long notice.list's store reads sleep first, on
 * whichever thread does them -- a slow disk, so a test can show the
 * daemon's context keeps running while the bell's list is read (VENTURE
 * #416).  0 for none.
 */
void clawt_daemon_notice_set_read_delay(guint milliseconds);

/*
 * A test hook: how long agent.avatar, agent.avatar_set and
 * agent.avatar_clear's file work sleeps first on its pool thread -- a
 * slow disk, so a test can show the daemon's context keeps running
 * while a picture is read or written (VENTURE #416).  0 for none.
 */
void clawt_daemon_avatar_set_io_delay(guint milliseconds);

/*
 * A test hook: how long agent.import's work sleeps first on its pool
 * thread -- a large workspace being copied, so a test can show the
 * daemon's context keeps running through an import (VENTURE #441).  0 for
 * none.
 */
void clawt_daemon_import_set_delay(guint milliseconds);

/*
 * agent.rename (daemon-rename.c, since 0.92.0): a stopped agent, its
 * files, its rooms, its tasks and every configuration value naming it,
 * under a new id.  The files move on the store writer and the request is
 * deferred, so %NULL comes back over a connection that can wait; an
 * in-process caller gets the answer.
 */
JsonNode *clawt_daemon_agent_rename(ClawtDaemon *self, JsonNode *request,
                                    JsonObject *payload);

/*
 * Whether every string in @payload is text the configuration can hold and
 * a person can read, asked where it arrives and before any of it is used:
 * clawt_check_line() for a member called `name`, `title` or `label` (or a
 * `value` whose `key` ends in one), clawt_check_prose() for the rest,
 * through nested objects and lists.  Every request, and every agent's
 * tool, that writes free text into the configuration asks it.
 */
gboolean clawt_daemon_text_ok(JsonObject *payload, GError **error);

/*
 * clawt_daemon_text_ok() for one value: @key as in the configuration.
 */
gboolean clawt_daemon_value_ok(const gchar *key, const gchar *value,
                               GError **error);

/*
 * @member of @payload as the text a setting is written from: a string as
 * it is, a JSON true, false or number as it is spelled.  %NULL in @out for
 * one that is absent or null.  A list or an object is refused.  Read as a
 * string only, `"value": true` was "no value", which clears the setting.
 */
gboolean clawt_daemon_payload_text(JsonObject   *payload,
                                   const gchar  *member,
                                   gchar       **out,
                                   GError      **error);

/*
 * Whether every member of @payload that is a flag, a number, text or a
 * tree under @section of the schema ("routines.") holds one; null and the empty
 * string mean "not set" and pass.  Asked before a handler applies
 * anything: the payload readers answer with a fallback for a value they
 * cannot read, so a typo was applied as that fallback.  A flag sent as
 * the number 1 or 0 is made the boolean it stands for in @payload.
 */
gboolean clawt_daemon_fields_typed(JsonObject   *payload,
                                   const gchar  *section,
                                   GError      **error);

/*
 * Whether @id is an agent this fleet has; CLAWT_ERROR_NOT_FOUND naming it
 * otherwise.  For a request that would do nothing for an unknown one: "ok"
 * to `agent stop typo` told its caller the agent they meant had stopped.
 */
gboolean clawt_daemon_agent_known(ClawtDaemon  *self,
                                  const gchar  *id,
                                  GError      **error);

/*
 * The same for each of @wanted.  One that is in @already passes whatever
 * became of it, or a list holding a removed agent could not be edited.
 */
gboolean clawt_daemon_agents_known(ClawtDaemon         *self,
                                   const gchar *const  *wanted,
                                   const gchar *const  *already,
                                   GError             **error);

/*
 * Whether @spec says who reviews work: `lead`, `delegator`, `operator`,
 * `none`, nothing, or an agent this fleet has.
 */
gboolean clawt_daemon_reviewer_known(ClawtDaemon  *self,
                                     const gchar  *spec,
                                     const gchar  *assignee,
                                     GError      **error);

/* Whether @member is in @payload as null or the empty string. */
gboolean clawt_daemon_field_cleared(JsonObject *payload, const gchar *member);

/*
 * Sends @message for a sender with nobody left to be told of a refusal: a
 * turn's closing text, words typed at a busy agent, a post from another
 * fleet.  As clawt_mailbox_router_send(), except that a message refused
 * because the mailbox is full is put on the room's record, marked as not
 * delivered, so what was written is not lost.  Still -1 with @error set:
 * it woke nobody.
 */
gint clawt_daemon_send_or_record(ClawtDaemon *self, ClawtMessage *message,
                                 GError **error);

/*
 * Whether @member may be put in a room: a valid id naming an agent this
 * fleet has (daemon-room.c, VENTURE #451).  The one check room.create,
 * room.add and an agent's clawtilla_create_room all make.
 */
gboolean clawt_daemon_room_member_ok(ClawtDaemon  *self,
                                     const gchar  *member,
                                     GError      **error);

/*
 * A test hook: the podman binary agent.rename runs for an agent's own
 * container, instead of the one on PATH, so a test can answer as podman
 * without one; %NULL for the real one.  Only the rename reads it.
 */
void clawt_daemon_rename_set_podman(const gchar *path);

/* A test's: called after each step of a rename, on the thread it ran on. */
typedef void (*ClawtDaemonRenameStep)(const gchar *step);
void clawt_daemon_rename_set_step(ClawtDaemonRenameStep func);

/*
 * The files of every rename the last daemon did not finish: moved back, or
 * the rest of the way.  Once the state lock is held and before anything
 * looks for an agent's files, which would make new ones.
 */
void clawt_daemon_renames_resume_files(ClawtDaemon *self);

/*
 * And what follows them, once every store is open and before anything
 * decides what to do about an agent there is not.
 */
void clawt_daemon_renames_resume_stores(ClawtDaemon *self);

/*
 * clawt_daemon_avatar_known:
 * @self: the daemon
 * @agent_id: the agent
 * @config: its configuration
 *
 * Whether @agent_id has a profile picture, as an agent listing's
 * has_avatar says it, from what the daemon already knows -- never a
 * stat() here (VENTURE #416).  An agent it has no answer for, or whose
 * agents.avatar or workspace changed, is probed on the store writer; the
 * last answer (FALSE when there is none) stands meanwhile, and
 * agent.changed goes out if the probe finds otherwise.
 *
 * Returns: whether a picture is known to be there
 */
gboolean clawt_daemon_avatar_known(ClawtDaemon *self, const gchar *agent_id,
                                   ClawtAgentConfig *config);

/*
 * clawt_daemon_avatar_note:
 * @self: the daemon
 * @agent_id: the agent
 * @configured: (nullable): agents.avatar as it was when the picture
 *   was written or cleared
 * @workspace: the agent's workspace
 * @present: whether a picture is there now
 *
 * Records the answer the daemon has just made true itself, by writing
 * or clearing a picture, so the next listing says it without a probe.
 */
void clawt_daemon_avatar_note(ClawtDaemon *self, const gchar *agent_id,
                              const gchar *configured,
                              const gchar *workspace, gboolean present);

/*
 * Marks every recorded answer to be probed again at its next listing,
 * keeping it until the probe answers: a reload, after which a picture
 * may have been put in a workspace by hand.
 */
void clawt_daemon_avatar_forget_all(ClawtDaemon *self);

/* Probes every configured agent's picture, off the loop: daemon start. */
void clawt_daemon_avatar_prime(ClawtDaemon *self);

/*
 * A test hook: how long each has_avatar probe sleeps first on its pool
 * thread -- a slow disk (VENTURE #416).  0 for none.
 */
void clawt_daemon_avatar_set_probe_delay(guint milliseconds);

/*
 * A test hook: how long each read of an agent's profile files
 * (agent.file_read, agent.show) sleeps first on its pool thread -- a slow
 * disk.  0 for none.
 */
void clawt_daemon_persona_set_read_delay(guint milliseconds);

/*
 * A test hook: how long a rehearsal copy's clone (cp, VACUUM INTO, the
 * login) sleeps first, on whichever thread does it -- a slow disk, so a
 * test can show the daemon's context keeps running while a copy is made
 * (VENTURE #416).  0 for none.
 */
void clawt_daemon_rehearsal_set_clone_delay(guint milliseconds);

/* Tests: the next bind of an agent's own socket takes this much longer. */
void clawt_daemon_start_set_next_bind_delay(guint milliseconds);

/*
 * clawt_daemon_notices_record:
 * @self: the daemon
 * @event: an event from the bus
 * @now: seconds; the mute in force at this time decides whether the
 *   notice arrives read
 *
 * Records @event if it is an error or a notice.  What the bus handler
 * runs, callable directly so a test can choose the clock.
 *
 * The row is written on the store writer (VENTURE #369), never here;
 * `notice.changed` ("added", with the new id) goes out once it is
 * committed, so a client that asks again on it reads the row.
 *
 * Returns: %TRUE when a notice was queued to be recorded
 */
/*
 * clawt_daemon_notices_forget_agent:
 *
 * Dismisses every notice of @agent_id's still showing, on the store
 * writer -- for an agent that has left the fleet, whose notices would
 * otherwise sit unread in every client for good (VENTURE #440).
 * Dismissed, not deleted: the list is a record.
 */
void clawt_daemon_notices_forget_agent(ClawtDaemon *self,
                                       const gchar *agent_id);

gboolean clawt_daemon_notices_record(ClawtDaemon *self, ClawtEvent *event,
                                     gint64 now);

/*
 * clawt_daemon_notices_prune:
 *
 * Applies notices.keep and notices.keep_days at @now (seconds), and
 * drops lapsed mutes -- from the daemon's table at once, from the file
 * on the store writer (VENTURE #369).  Run at start and from the hourly
 * task prune.
 */
void clawt_daemon_notices_prune(ClawtDaemon *self, gint64 now);

/*
 * clawt_daemon_notices_is_muted:
 *
 * Returns: %TRUE if @agent is muted at @now (seconds)
 */
gboolean clawt_daemon_notices_is_muted(ClawtDaemon *self, const gchar *agent,
                                       gint64 now);

/* A muted agent stays muted, until when it was, under its new id. */
void clawt_daemon_notices_rename_agent(ClawtDaemon *self, const gchar *from,
                                       const gchar *to);

/*
 * clawt_daemon_notify:
 * @self: the daemon
 * @notification: what happened
 *
 * The one door to the push and desktop notifiers: every call site that
 * used to call clawt_notifier_notify() comes through here, so a muted
 * agent is skipped in one place.
 */
void clawt_daemon_notify(ClawtDaemon *self, ClawtNotification *notification);

JsonNode *
clawt_daemon_handle_mailbox(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

JsonNode *
clawt_daemon_handle_task(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/*
 * daemon-board.c: task.board, the agent board (0.78.0).  The board is
 * built by clawt_board_build(); this supplies what only the daemon
 * knows -- agents' live state and steps, mailboxes, open decisions,
 * waits and spend -- and answers with it.
 */
JsonNode *clawt_daemon_task_board(ClawtDaemon *self,
                                  JsonNode    *request,
                                  JsonObject  *payload);

/* ── Defined in daemon-selinux.c: each team's SELinux level ───────── */

/*
 * Registers the daemon as where a team's stored level comes from; after
 * clawt_daemon_tasks_setup(), whose store holds the levels.
 */
void clawt_daemon_selinux_setup(ClawtDaemon *self);

/* Unregisters it, if it is still this daemon's. */
void clawt_daemon_selinux_teardown(ClawtDaemon *self);

/*
 * @team's level in @store, allocated and kept there the first time:
 * clear of every other team's stored pair and of every explicit level in
 * @config (nullable).  What the registered team function does, without a
 * daemon, so the allocation can be tested against a store alone.
 */
gchar *clawt_daemon_selinux_team_level_from(ClawtTaskStore  *store,
                                            ClawtConfig     *config,
                                            const gchar     *team,
                                            GError         **error);

/* Team id to stored level; empty, never NULL, without a store. */
GHashTable *clawt_daemon_team_selinux_levels(ClawtDaemon *self);

/* clawt_selinux_level_shared_mount_warnings() with the stored pairs. */
GStrv clawt_daemon_selinux_warnings(ClawtDaemon *self);

/*
 * An agent's effective level in @config: the level or "team:<id>", ""
 * for podman's random pair, NULL when it has no container at all.
 */
gchar *clawt_daemon_selinux_agent_level(ClawtDaemon *self,
                                        ClawtConfig *config,
                                        const gchar *agent_id,
                                        GHashTable  *team_levels);

/* Agent id to clawt_daemon_selinux_agent_level(), container agents only. */
GHashTable *clawt_daemon_selinux_snapshot(ClawtDaemon *self);

/*
 * What to tell the operator when an agent's level moved from @before to
 * @after: NULL when it did not, or when either side had no container.
 */
gchar *clawt_daemon_selinux_change_note(const gchar *agent_id,
                                        const gchar *before,
                                        const gchar *after);

/* One note per agent whose level differs from @before's snapshot. */
GPtrArray *clawt_daemon_selinux_changes(ClawtDaemon *self,
                                        GHashTable  *before);

/* ── Defined in daemon-drain.c: the stop drain (VENTURE #230) ────── */

/*
 * Looks again, from an idle, whether a draining stop can finish: called
 * wherever an agent's activity or state changes.  Does nothing unless a
 * drain is on.
 */
void clawt_daemon_drain_poke(ClawtDaemon *self);

/* Takes the drain down without quitting, for clawt_daemon_stop(). */
void clawt_daemon_drain_cancel(ClawtDaemon *self);

/* ── Defined in daemon-task.c: the task store ─────────────────────── */

/*
 * How long a finished task stays in the live set, in seconds: on every
 * client's Tasks list and in memory.  Older ones are in the history.
 */
#define CLAWT_DAEMON_TASK_LIVE_SECONDS (24 * 60 * 60)

/*
 * tasks.db and revisions.db, opened by a starting daemon (VENTURE #726).
 *
 * Each open is an SQLite open, a WAL switch and a schema pass -- writes
 * to the -shm file -- and tasks.db is then read whole for the live set.
 * They ran one after the other on the main thread inside
 * clawt_daemon_start(), so a slow disk held the start for as long as
 * both took, as the fleet's mailboxes did before VENTURE #718.  So
 * clawt_daemon_start_stores_open() opens both side by side on two
 * threads, reads the live tasks there too, and the main thread only
 * waits -- telling systemd the start is moving as each lands.  The
 * order is kept: the setups below run after it, in the same place, and
 * the restore is still silent and still before anything listens.
 */
struct _ClawtDaemonStartStores {
    gchar          *tasks_path;
    gint64          finished_since;
    gchar          *revisions_path;

    ClawtTaskStore *task_store;     /* NULL: would not open */
    GError         *task_error;
    GPtrArray      *tasks;          /* the live set, NULL on a failed read */
    GError         *load_error;
    ClawtRevisions *revisions;      /* NULL: would not open */
    GError         *revisions_error;
};

ClawtDaemonStartStores *clawt_daemon_start_stores_open(ClawtDaemon *self);
void clawt_daemon_start_stores_free(ClawtDaemonStartStores *stores);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtDaemonStartStores,
                              clawt_daemon_start_stores_free)

/* @opened: as for clawt_daemon_revisions_setup(); its task store and
 * live set are taken. */
void clawt_daemon_tasks_setup(ClawtDaemon            *self,
                              ClawtDaemonStartStores *opened);
void clawt_daemon_set_wire_tasks(ClawtTaskManager *tasks);
void clawt_daemon_tasks_restore_incidents(ClawtDaemon *self);
guint clawt_daemon_tasks_reconcile(ClawtDaemon *self);

/*
 * Stops the reconciliation's re-queues still waiting their tick, and
 * forgets what the settle step left for it (VENTURE #230).
 */
void clawt_daemon_tasks_restart_retry_cancel(ClawtDaemon *self);

/*
 * Remembers that @task_id's turn was cut after it had acted outside the
 * fleet, so the reconciliation that follows does not retry it.
 */
void clawt_daemon_tasks_note_cut_outward(ClawtDaemon *self,
                                         const gchar *task_id);
/*
 * Drops a start's spend read that has not landed (clawt_daemon_stop()):
 * its answer is then ignored, and the guard no longer holds the restored
 * tasks for it.
 */
void clawt_daemon_tasks_seed_cancel(ClawtDaemon *self);
/*
 * Called once the start's spend read has landed: schedules the autostart
 * clawt_daemon_start() held back for it, if the daemon is still running.
 */
void clawt_daemon_autostart_after_seed(ClawtDaemon *self);
void clawt_daemon_tasks_start_pruning(ClawtDaemon *self);
void clawt_daemon_tasks_stop(ClawtDaemon *self);
gboolean clawt_daemon_tasks_release_ready(ClawtDaemon *self,
                                          const gchar *task_id);
/*
 * Looks again, once @wait microseconds are over, at everything that waits
 * for a sender's rate limit: held hand-overs, and handoffs left queued.
 */
void clawt_daemon_tasks_wait_for_rate(ClawtDaemon *self, gint64 wait);

/*
 * Asks again for the held tasks that waited only for their project's
 * spend to be read.  @read_failed: the read that ended did not answer,
 * so they are asked again in a minute rather than at once.
 */
void clawt_daemon_tasks_release_deferred(ClawtDaemon *self,
                                         gboolean     read_failed);
gboolean clawt_daemon_tasks_hold_for_rate(ClawtDaemon  *self,
                                          ClawtTask    *task,
                                          JsonNode     *delivery,
                                          GError      **error);
gint64 clawt_daemon_tasks_send_rate_held(ClawtDaemon *self);
void clawt_daemon_tasks_blocker_settled(ClawtDaemon *self, ClawtTask *task);
void clawt_daemon_tasks_review_requested(ClawtDaemon *self, ClawtTask *task);
/*
 * clawt_daemon_tasks_agent_gone:
 * What an agent that is not coming back leaves in other people's hands
 * (#1034).  Its own unfinished tasks fail, saying @why; a task that waited
 * on it goes on without its answer; and what it was to review is the
 * operator's.  Its results already in review stay there, to be accepted.
 * Called as it stops and again once it has left the fleet, when an open
 * review card can say that the work cannot be sent back.
 */
void clawt_daemon_tasks_agent_gone(ClawtDaemon *self,
                                   const gchar *agent_id,
                                   const gchar *why);
/*
 * ClawtDaemonCheckoutRemoved:
 * Told on the daemon's context when a checkout removal ends: @error is
 * NULL when it was removed (and its history line written).
 */
typedef void (*ClawtDaemonCheckoutRemoved)(ClawtDaemon  *self,
                                           const gchar  *task_id,
                                           const GError *error,
                                           gpointer      data);
/*
 * clawt_daemon_tasks_remove_checkout_start:
 * Refuses at once, returning FALSE with @error and never calling @done,
 * for no checkout, an active task or an assignee no longer configured;
 * otherwise runs git's dirty check and the removal on a worker and calls
 * @done on the daemon's context (VENTURE #411).
 */
gboolean clawt_daemon_tasks_remove_checkout_start(
	ClawtDaemon                 *self,
	ClawtTask                   *task,
	gboolean                     force,
	const gchar                 *who,
	ClawtDaemonCheckoutRemoved   done,
	gpointer                     data,
	GError                     **error);
/*
 * clawt_daemon_tasks_sweep_checkouts:
 * Starts the sweep of old, clean checkouts and returns at once: which
 * checkouts qualify is read here, on the loop; git's dirty check and the
 * removals run on a worker thread, and their history lines are written
 * back on the loop (VENTURE #212).  A sweep already running is not
 * started twice.
 */
void clawt_daemon_tasks_sweep_checkouts(ClawtDaemon *self, gint64 now);

/*
 * clawt_daemon_tasks_checkout_finished:
 * A task just finished: its checkout's ignored files are cleaned and its
 * submodules released, per orchestration.checkout_clean_on_finish and
 * _release_submodules, on a worker; the history lines are written back
 * on the loop (VENTURE #430).  Nothing for a task without a checkout,
 * one not finished, or a checkout the sweep holds right now.
 */
void clawt_daemon_tasks_checkout_finished(ClawtDaemon *self,
                                          const gchar *task_id);

/*
 * clawt_daemon_tasks_checkout_tidying:
 * Whether a finish-time tidy is still out on a worker.
 */
gboolean clawt_daemon_tasks_checkout_tidying(ClawtDaemon *self);

/*
 * clawt_daemon_tasks_set_checkout_cap_bytes:
 * For tests: the sweep's ceiling in bytes, overriding
 * orchestration.checkout_max_total_gb (a GiB is more than a test should
 * write).  0 goes back to the key.
 */
void clawt_daemon_tasks_set_checkout_cap_bytes(ClawtDaemon *self,
                                               guint64      bytes);

/*
 * clawt_daemon_stopped_tasks_expire:
 * Fails each active task whose assignee has been stopped longer than
 * orchestration.stopped_assignee_hours, timing from the stop (or, for a
 * task inherited across a restart, from the first sweep that saw it).
 * Run from the periodic sweep.  Returns: how many failed.
 */
guint clawt_daemon_stopped_tasks_expire(ClawtDaemon *self, gint64 now);

/* Whether @agent_id's mailbox still holds an undelivered item for @task_id. */
gboolean clawt_daemon_task_still_queued(ClawtDaemon *self,
                                        const gchar *agent_id,
                                        const gchar *task_id);

/* Every active task of @agent_id's, back to pending and handed back. */
guint clawt_daemon_tasks_requeue_for_stop(ClawtDaemon *self,
                                          const gchar *agent_id);

/* ── Agents that are missing (daemon-missing.c) ──────────────────── */

/*
 * clawt_daemon_agent_is_gone:
 * Whether @who is an agent this fleet does not have.  Not for nobody, the
 * operator, something outside (`external:NAME`), another fleet's agent, or
 * either name of an agent being renamed.
 */
gboolean clawt_daemon_agent_is_gone(ClawtDaemon *self, const gchar *who);

/*
 * clawt_daemon_missing_check:
 * Marks each open task that needs an agent the fleet does not have, with
 * since when; settles those whose agent has been missing for
 * orchestration.stopped_assignee_hours, as a removal would; and gives an
 * agent that was added again (clawt_daemon_missing_added()) its work.  @starting: at daemon start, where
 * the restart's own reconcile hands work on.
 */
void clawt_daemon_missing_check(ClawtDaemon *self, gint64 now,
                                gboolean starting);

/*
 * clawt_daemon_missing_added:
 * @agent_id was not in the fleet and is now, so whatever it was working on
 * ended with it and is handed back at the next check.  Nothing else says
 * so: a task's own mark can be older than the agent's return.
 */
void clawt_daemon_missing_added(ClawtDaemon *self, const gchar *agent_id);

/* @agent_id has left again before that. */
void clawt_daemon_missing_removed(ClawtDaemon *self, const gchar *agent_id);

/* The check from an idle: a reload is adding agents one at a time. */
void clawt_daemon_missing_check_soon(ClawtDaemon *self);

/* What it holds, dropped. */
void clawt_daemon_missing_stop(ClawtDaemon *self);

/*
 * clawt_daemon_agent_resolve_cli:
 * A codex-cli agent's program: a set runtime.cli_path checked, else
 * looked up and stored, else refused naming codex (VENTURE #226).
 */
gboolean clawt_daemon_agent_resolve_cli(ClawtDaemon      *self,
                                        ClawtAgentConfig *config,
                                        GError          **error);

/*
 * clawt_daemon_note_reply_failure:
 * Records that the turn behind @agent_id's next answer in @room_id failed
 * (a chat.message_out with `failed`, VENTURE #229); the answer, when it
 * is settled, fails its task with @failure instead of completing it.
 */
void clawt_daemon_note_reply_failure(ClawtDaemon *self, const gchar *agent_id,
                                     const gchar *room_id,
                                     const gchar *failure);

/* Whether a checkout sweep is still running on its worker. */
gboolean clawt_daemon_tasks_sweep_running(ClawtDaemon *self);
void clawt_daemon_tasks_on_review_requested(ClawtTaskManager *manager,
                                            const gchar      *task_id,
                                            gpointer          user_data);
gchar *clawt_daemon_tasks_review(ClawtDaemon  *self,
                                 const gchar  *who,
                                 const gchar  *task_id,
                                 gboolean      accept,
                                 const gchar  *notes,
                                 GError      **error);
/* Whether @decision_id is a review put to the operator. */
gboolean clawt_daemon_review_owns(const gchar *decision_id);

gboolean clawt_daemon_review_settle(ClawtDaemon   *self,
                                    ClawtDecision *decision,
                                    const gchar   *how);
gchar *clawt_daemon_review_for_tools(const gchar  *reviewer,
                                     const gchar  *task_id,
                                     gboolean      accept,
                                     const gchar  *notes,
                                     gpointer      user_data,
                                     GError      **error);
void clawt_daemon_tasks_on_blockers_changed(ClawtTaskManager *manager,
                                            const gchar      *task_id,
                                            gpointer          user_data);

/*
 * clawt_daemon_tasks_inferred_reviewer:
 * The task manager's ClawtTaskInferredReviewerFunc (VENTURE #491): who
 * judges a result inferred from the end of @task's assignee's turn --
 * the delegating agent, `user` for the operator, or NULL for nobody.
 * @user_data is the daemon.
 */
gchar *clawt_daemon_tasks_inferred_reviewer(ClawtTask *task,
                                            gpointer   user_data);

/*
 * clawt_daemon_tasks_withdraw_review:
 * Dismisses @task_id's open review-<task> decision, if it has one, and
 * says so to the clients (decision.settled), so no inbox keeps asking
 * about a review that is over.  Called by every verdict and whenever a
 * task finishes.
 */
void clawt_daemon_tasks_withdraw_review(ClawtDaemon *self,
                                        const gchar *task_id);

/* ── Defined in daemon-best-of.c ─────────────────────────────────── */

void clawt_daemon_best_of_on_changed(ClawtDaemon *self, ClawtTask *task);
void clawt_daemon_best_of_resume(ClawtDaemon *self);
/* @group's reviewer was replaced: whoever it is now is asked to rank. */
void clawt_daemon_best_of_reviewer_changed(ClawtDaemon *self,
                                           ClawtTask   *group);
void clawt_daemon_best_of_stop(ClawtDaemon *self);
gboolean clawt_daemon_best_of_describe_settle(ClawtDaemon *self,
                                              ClawtTask   *task,
                                              gint         state,
                                              GString     *body);
/* Whether @decision_id is a best-of pick put to the operator. */
gboolean clawt_daemon_best_of_owns(const gchar *decision_id);

gboolean clawt_daemon_best_of_settle(ClawtDaemon   *self,
                                     ClawtDecision *decision,
                                     const gchar   *how);
void clawt_daemon_best_of_add_group(ClawtDaemon *self,
                                    JsonBuilder *builder,
                                    ClawtTask   *task);
JsonNode *clawt_daemon_best_of_rank_frame(ClawtDaemon *self,
                                          JsonNode    *request,
                                          JsonObject  *payload);
gchar *clawt_daemon_tasks_rank(ClawtDaemon  *self,
                               const gchar  *who,
                               const gchar  *group_id,
                               const gchar  *pick,
                               const gchar  *ranking,
                               const gchar  *reasons,
                               const gchar  *merge_suggestion,
                               GError      **error);
gchar *clawt_daemon_rank_for_tools(const gchar  *who,
                                   const gchar  *group_id,
                                   const gchar  *pick,
                                   const gchar  *ranking,
                                   const gchar  *reasons,
                                   const gchar  *merge_suggestion,
                                   gpointer      user_data,
                                   GError      **error);

JsonNode *
clawt_daemon_handle_computer(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/*
 * The observer's and the lease's news, turned into events.
 *
 * In daemon-screen.c beside the verbs they belong with rather than in
 * clawt-daemon.c, which is already the file this split exists to stop
 * growing.
 */
void
clawt_daemon_on_observer_frame(ClawtObserver *observer,
                               const gchar   *agent_id,
                               const gchar   *path,
                               gpointer       user_data);

void
clawt_daemon_on_observer_failed(ClawtObserver *observer,
                                const gchar   *agent_id,
                                const gchar   *message,
                                gpointer       user_data);

void
clawt_daemon_on_takeover_changed(ClawtTakeover *takeover,
                                 const gchar   *agent_id,
                                 gpointer       user_data);

JsonNode *
clawt_daemon_handle_screen(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

JsonNode *
clawt_daemon_handle_design(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/**
 * clawt_daemon_keep_draft: (skip)
 * @drafts: (element-type utf8 GObject): a table of kept drafts, keyed by id
 * @id: the draft's id
 * @draft: (transfer none): the designer or synthesizer holding it
 * @max: how many may be kept
 *
 * Keeps @draft under @id, dropping the oldest kept draft first when the
 * table is full.  design.commit and teach.commit read what is kept.
 */
void clawt_daemon_keep_draft(GHashTable  *drafts,
                             const gchar *id,
                             GObject     *draft,
                             guint        max);

/**
 * clawt_daemon_ai_test_set_provider: (skip)
 * @provider: (nullable) (transfer none): the provider to use, or %NULL
 *   to go back to building one from the request or `ai_assist`
 *
 * Test only.  design.agent and teach.synthesize talk to @provider instead
 * of building one, so a test can drive both handlers end to end with a
 * scripted provider and no network.  Process-wide; set it from the test's
 * main thread with nothing in flight, and clear it afterwards.
 */
void clawt_daemon_ai_test_set_provider(AiProvider *provider);

/**
 * clawt_daemon_ai_test_get_provider: (skip)
 *
 * Returns: (transfer none) (nullable): what
 *   clawt_daemon_ai_test_set_provider() set
 */
AiProvider *clawt_daemon_ai_test_get_provider(void);

JsonNode *
clawt_daemon_handle_connector(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

JsonNode *
clawt_daemon_handle_integration(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/* daemon-routine.c: one path for clients' frames and agents' own tools. */
/*
 * command, script_file, git and crispy leaves already committed for
 * @agent_id: every routine except @exclude_routine_id, plus every
 * pending condition wait. A legacy command wait is not a condition
 * tree and does not count. The caller adds the tree it is about to
 * save.
 */
guint clawt_committed_exec_leaves(ClawtConfig       *config,
                                 ClawtWaitManager  *waits,
                                 const gchar       *agent_id,
                                 const gchar       *exclude_routine_id);
gboolean clawt_daemon_routine_save(ClawtDaemon *self, const gchar *id,
                                   JsonObject *payload, gboolean adding,
                                   GError **error);
gboolean clawt_daemon_routine_delete(ClawtDaemon *self, const gchar *id,
                                     GError **error);
gboolean clawt_daemon_routine_for_tools(const gchar *verb, const gchar *id,
                                        JsonObject *payload,
                                        gpointer user_data, GError **error);

/* daemon-condition.c: facts for a conditional check.  Fleet reads are
 * decided by clawt_condition_may_read_fleet(), not here. */
ClawtConditionContext *clawt_daemon_condition_context(ClawtDaemon *self,
                                                      const gchar *agent_id);
ClawtConditionContext *clawt_daemon_routine_context(ClawtRoutineRunner *runner,
                                                    const gchar        *agent_id,
                                                    gpointer            user_data);
/* The URL leaf's timeout in seconds, read as every leaf reads one. */
guint clawt_daemon_condition_url_timeout(JsonObject *fields);
/*
 * Test seam for the url leaf's body cap.  Default off: a url leaf
 * still refuses a private or loopback address.  The cap test points
 * one at 127.0.0.1 and sets this so the refusal is not what it
 * measures.  reset_bytes / bytes_read count what the reader pulled
 * off the socket, which must stay at the cap however large the body.
 */
void clawt_daemon_condition_url_test_allow_private(gboolean allow);
void clawt_daemon_condition_url_test_reset_bytes(void);
guint64 clawt_daemon_condition_url_test_bytes_read(void);
/*
 * The command-wait sentence when @agent_id may not have the daemon
 * start a process: no computer, clawtilla_computer_exec withheld, or an
 * action rule that denies it.
 * NULL when it may.  NULL when @self is NULL -- there is no tool list
 * to apply.  The caller frees the sentence.
 */
gchar *clawt_mcp_exec_refusal(ClawtMcpTools *self, const gchar *agent_id);

/*
 * Test seam: the timeout, in seconds, of the last command a condition
 * leaf handed to a computer.  0 after a reset means nothing ran.
 */
void clawt_daemon_condition_exec_test_reset_timeout(void);
guint clawt_daemon_condition_exec_test_last_timeout(void);
/*
 * TRUE when a condition exec of @status is the supervisor refusing to
 * watch the command.  The sentence has to be the last line of
 * @stderr_text.  @stdout_text is ignored: a command that quotes the
 * sentence and exits 126 is the command's own status.  The supervisor
 * writes the sentence on stderr, and discards the command's stderr,
 * because the computer keeps the first 256 KiB of a stream and drops
 * the tail.  A sentence written after the command on stdout is the
 * part that cut removes, and a bare 126 then matches an expected exit
 * of 126.
 */
gboolean clawt_daemon_condition_exec_is_supervise_refusal(
	gint         status,
	const gchar *stdout_text,
	const gchar *stderr_text);
/*
 * The argv a command, script_file or git leaf runs on @computer:
 * wrapped in `timeout --kill-after=2 N bash -c SUPERVISOR bash` on a
 * container or a distrobox, whose exec runs to completion, and as it
 * stands elsewhere.  SUPERVISOR is clawt_condition_reap_script(): it
 * enters a pid namespace when it can, and the kernel kills that
 * namespace when its pid 1 exits.  Otherwise it is a child subreaper
 * and SIGKILLs every descendant when the deadline's TERM arrives and
 * again when the argv returns.  A fork after the last empty scan of
 * that fallback escapes.  GNU timeout 9.x calls setpgid on itself
 * before it forks, and the command stays in that group.  A same-group
 * TERM misses a setsid child, a child that ignores TERM, and a
 * command that is itself timeout: that timeout leaves the outer group
 * before it forks, so its command is not in the outer group.  It does
 * not move the command.  Without python3 the script exits 127 and
 * names it.
 * @already_wrapped is the caller's own
 * statement that @argv already carries timeout --kill-after and that
 * supervisor (the crispy leaf).  The argv is not sniffed.
 * @out_deadline is how long the daemon waits, @out_wrapped whether
 * the timeout was added here.  NULL-terminated; free with
 * g_ptr_array_unref().
 */
GPtrArray *clawt_daemon_condition_exec_argv(ClawtComputer       *computer,
                                            const gchar *const  *argv,
                                            gboolean             already_wrapped,
                                            guint                timeout_seconds,
                                            guint               *out_deadline,
                                            gboolean            *out_wrapped);
void clawt_daemon_condition_incident(ClawtRoutineRunner *runner,
                                     const gchar        *routine_id,
                                     const gchar        *agent_id,
                                     const gchar        *reason,
                                     gpointer            user_data);
void clawt_daemon_condition_disable(ClawtRoutineRunner *runner,
                                    const gchar        *routine_id,
                                    gpointer            user_data);

void clawt_daemon_condition_fired(ClawtRoutineRunner *runner,
                                  const gchar        *routine_id,
                                  const gchar        *agent_id,
                                  JsonNode           *eval,
                                  gpointer            user_data);

/*
 * Claims the mail @eval's `inbox` leaves matched, so the delayed wake
 * the inbox scheduled for it does not start a second turn.  Called only
 * once a check has woken the agent: claimed when it was read, a match
 * under a false sibling, a cooldown or routine.test told nobody and lost
 * the message its own wake too.
 */
void clawt_daemon_condition_claim_mail(ClawtDaemon *self,
                                       const gchar *agent_id,
                                       JsonNode    *eval);

/*
 * Reads daemon state for a condition check on a worker, on the daemon's
 * main context, and waits for the answer.  Everything a leaf reads that
 * the main loop changes -- the config, the agents, the computers, the
 * decisions, the runner -- goes through this; a store with a thread of
 * its own does not need to.  @read returns what @fact_free frees, or
 * %NULL with its error set.  Ends early with an error when @cancellable
 * fires, and after ten seconds without an answer.
 */
typedef gpointer (*ClawtConditionRead)(ClawtDaemon  *self,
                                       const gchar  *agent_id,
                                       JsonObject   *fields,
                                       gint64        now_us,
                                       GError      **error);
gpointer clawt_daemon_condition_on_main(ClawtDaemon         *self,
                                        const gchar         *agent_id,
                                        JsonObject          *fields,
                                        gint64               now_us,
                                        ClawtConditionRead   read,
                                        GDestroyNotify       fact_free,
                                        GCancellable        *cancellable,
                                        GError             **error);

/*
 * daemon-condition-services.c: the facts behind the crispy, venture,
 * usage, integration and connector leaves.  %TRUE when @fact is one of
 * its facts, with @out_fact set (or %NULL and @error); %FALSE when it
 * is not, and daemon-condition.c says there is no such fact.
 */
gboolean clawt_daemon_condition_service_query(ClawtDaemon            *self,
                                              ClawtConditionContext  *ctx,
                                              const gchar            *fact,
                                              JsonObject             *fields,
                                              JsonObject            **out_fact,
                                              GError                **error);

/*
 * daemon-routine.c: routines.max_start_failures.  A run is watched from
 * delivery until its agent's computer either comes up or refuses to;
 * every start path settles it, whoever began the start.
 */
void clawt_daemon_routine_start_watch(
	ClawtDaemon *self,
	const gchar *routine_id,
	const gchar *agent_id,
	gint64       run_at_us
);
void clawt_daemon_routine_starts_settle(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *computer_error
);
void clawt_daemon_routine_wake_done(
	ClawtDaemon *self,
	const gchar *agent_id
);
void clawt_daemon_routine_starts_teardown(
	ClawtDaemon *self
);

/*
 * How a start went: @error is %NULL when the agent is running.  On the
 * main context.
 */
typedef void (*ClawtDaemonAgentStarted)(ClawtDaemon  *self,
                                        const gchar  *agent_id,
                                        const GError *error,
                                        gpointer      data);

/*
 * Starts @agent_id without blocking the main loop (VENTURE #358): its
 * files are written by the render worker, its computer is started on a
 * thread, and @func says how it went once it has.  What every caller on
 * the main context uses; clawt_daemon_start_agent(), which blocks, is
 * for callers off the loop -- the CLI's in-process paths and tests.
 * @destroy releases @data either way, including at shutdown.
 */
void clawt_daemon_start_agent_then(ClawtDaemon             *self,
                                   const gchar             *agent_id,
                                   ClawtDaemonAgentStarted  func,
                                   gpointer                 data,
                                   GDestroyNotify           destroy);

/*
 * Starts @agent_id without holding the loop and writes "started" (and
 * "start_error") into @reply's payload when it is over; @reply is held
 * meanwhile by a render hold, so the reply gate (or a link answer) does
 * not send it before.  For a reply that reports a start among other
 * things: agent.create, design.commit.
 */
void clawt_daemon_start_agent_into_reply(ClawtDaemon *self,
                                         const gchar *agent_id,
                                         JsonNode    *reply);

/*
 * The answer to @request is "started" (with @payload, taken) or why not,
 * once the start is over: deferred over a connection, waited for
 * in-process.  For handlers whose whole job is a start.
 */
JsonNode *clawt_daemon_start_agent_answering(ClawtDaemon *self,
                                             JsonNode    *request,
                                             const gchar *agent_id,
                                             JsonNode    *payload);

/*
 * Whether @agent_id cannot start only because of something that ends by
 * itself: its process is still stopping, its machine is busy, or a reset
 * is clearing its session.  clawt_daemon_start_agent_background() keeps
 * such a start until then.
 */
gboolean clawt_daemon_start_must_wait(ClawtDaemon *self,
                                      const gchar *agent_id);

/* clawt-daemon.c: an agent start that does not hold the main loop. */
void clawt_daemon_start_agent_background(
	ClawtDaemon *self,
	const gchar *agent_id
);

JsonNode *
clawt_daemon_handle_routine(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/* -- Waits (src/core/daemon-wait.c) ------------------------------ */

/**
 * clawt_daemon_wait_setup:
 * @self: a #ClawtDaemon
 *
 * Opens the waits a previous daemon left under `<state_dir>/waits`,
 * gives the tools their manager, and arms the tick on the daemon's own
 * context.  A directory that cannot be opened withholds the three wait
 * tools rather than failing the start.
 */
void clawt_daemon_wait_setup(ClawtDaemon *self);

/**
 * clawt_daemon_wait_teardown:
 * @self: a #ClawtDaemon
 *
 * Disarms the tick and lets the manager go.  The waits stay on disk.
 * Idempotent.
 */
void clawt_daemon_wait_teardown(ClawtDaemon *self);

/**
 * ClawtDaemonActivity:
 * @activity: clawt_roster_activity() of the agent's busy flag, its
 *   pending waits and its open tasks: what `activity` says on the wire
 *   (since #198/#306)
 * @wait_activity: clawt_board_agent_activity() of the busy flag and the
 *   waits alone -- #71's reading, which the stuck watch keeps, because an
 *   open task with no wait and no turn is the orphan it looks for
 * @waits_pending: how many waits it has pending
 * @wait_label: (nullable): the newest one's clawt_wait_display_label()
 * @waiting_since: when the oldest pending one was set, a Unix time in
 *   seconds, or 0 for none
 * @tasks_open: how many tasks assigned to it are running, or blocked on
 *   its own clawtilla_task_progress `waiting_on`
 * @waiting_task: (nullable): the newest of those, when there is one
 * @task_since: that task's clawt_task_get_last_sign_of_life(), or 0
 * @waiting: @activity is %CLAWT_AGENT_ACTIVITY_WAITING; never TRUE in a
 *   turn
 * @waiting_reason: (nullable): clawt_roster_waiting_reason(), while
 *   @waiting
 *
 * What an agent is doing, as agent.list, agent.activity and the board's
 * source report it (since 0.78.0).  Read from in-memory state only: the
 * agent's flag, the wait manager and the task manager's open tasks.
 * clawt_daemon_activity_clear() frees the strings.
 */
typedef struct {
    ClawtAgentActivity  activity;
    ClawtAgentActivity  wait_activity;
    guint               waits_pending;
    gchar              *wait_label;
    gint64              waiting_since;
    guint               tasks_open;
    gchar              *waiting_task;
    gint64              task_since;
    gboolean            waiting;
    gchar              *waiting_reason;
} ClawtDaemonActivity;

/**
 * clawt_daemon_activity_get:
 * @self: a #ClawtDaemon
 * @agent: an agent
 * @out: (out caller-allocates): filled in
 *
 * One reading of @agent's activity, from what is true now: its busy flag
 * and the wait manager's pending waits.  Nothing is remembered between
 * readings except what clawt_daemon_activity_refresh() compares against.
 */
void clawt_daemon_activity_get(ClawtDaemon         *self,
                               ClawtAgent          *agent,
                               ClawtDaemonActivity *out);

/**
 * clawt_daemon_activity_clear:
 * @activity: a #ClawtDaemonActivity
 *
 * Frees its label and zeroes it.
 */
void clawt_daemon_activity_clear(ClawtDaemonActivity *activity);

/**
 * clawt_daemon_activity_add_members:
 * @self: a #ClawtDaemon
 * @builder: inside an agent's object
 * @agent: the agent
 *
 * `activity`, `waiting`, `waits_pending`, and -- while it has a wait
 * pending -- `wait_label`; while it is waiting, `waiting_reason` and
 * (for an open task) `waiting_task`; and `waiting_since` whenever either
 * a wait is pending or it is waiting, on an agent.list / agent.show
 * object.
 */
void clawt_daemon_activity_add_members(ClawtDaemon *self,
                                       JsonBuilder *builder,
                                       ClawtAgent  *agent);

/**
 * clawt_daemon_activity_refresh:
 * @self: a #ClawtDaemon
 * @agent_id: an agent whose busy flag or waits may have changed
 *
 * Reads @agent_id's activity again and, when it is not what the last
 * agent.activity event said, publishes one (docs/ipc-protocol.org,
 * "agent.activity").  Called where those inputs change -- a wait set,
 * held, expired, cancelled or ended; a turn's agent edge; a turn ended
 * by the daemon itself; a run-state change; one of its tasks changing
 * (clawt_daemon_activity_task_changed()) -- and nowhere else: no timer
 * and no polling.  An agent no longer in the fleet is forgotten.
 */
void clawt_daemon_activity_refresh(ClawtDaemon *self, const gchar *agent_id);

/**
 * clawt_daemon_activity_task_changed:
 * @self: a #ClawtDaemon
 * @task_id: a task that changed
 *
 * A task moving can move its assignee between waiting and idle, and a
 * reassigned one its old assignee too: refreshes the assignee, and every
 * agent whose last agent.activity named @task_id as its reason.
 */
void clawt_daemon_activity_task_changed(ClawtDaemon *self,
                                        const gchar *task_id);

JsonNode *
clawt_daemon_handle_wait(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

JsonNode *
clawt_daemon_handle_browser(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/* daemon-browser.c */
void clawt_daemon_browser_setup(ClawtDaemon *self);
void clawt_daemon_browser_teardown(ClawtDaemon *self);
void clawt_daemon_browser_tick(ClawtDaemon *self, gint64 now);

JsonNode *
clawt_daemon_handle_skill(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/* daemon-skill-proposal.c */
void
clawt_daemon_skill_proposals_open(
	ClawtDaemon *self
);

ClawtSkillProposal *
clawt_daemon_skill_proposal_settle(
	ClawtDaemon  *self,
	const gchar  *id,
	const gchar  *action,
	const gchar  *note,
	const gchar  *description,
	const gchar  *body,
	gboolean      answer_decision,
	GError      **error
);

gboolean
clawt_daemon_skill_proposal_check_answer(
	ClawtDaemon  *self,
	const gchar  *id,
	const gchar  *answer,
	GError      **error
);

ClawtSkillProposal *
clawt_daemon_skill_proposal_answer(
	ClawtDaemon  *self,
	const gchar  *id,
	const gchar  *answer,
	GError      **error
);

void
clawt_daemon_skill_proposal_withdraw(
	ClawtDaemon   *self,
	ClawtDecision *decision
);

gchar *
clawt_daemon_skill_propose_for_tools(
	const gchar  *agent_id,
	const gchar  *name,
	const gchar  *description,
	const gchar  *body,
	gboolean      is_update,
	const gchar  *reason,
	gpointer      user_data,
	GError      **error
);

JsonNode *
clawt_daemon_handle_skill_proposal(
	ClawtDaemon  *self,
	const gchar  *kind,
	JsonNode     *request,
	JsonObject   *payload,
	gboolean     *handled
);

JsonNode *
clawt_daemon_handle_teach(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/*
 * An agent's step, as it happens.
 *
 * Both are fed from points the daemon already has -- the MCP tool
 * observer and the desktop control gate -- rather than from hooks of
 * their own. A second place that sees a tool call is a second place to
 * forget one, which is the shape behind a good deal of this file.
 *
 * Both are no-ops unless that agent is being recorded right now.
 */
void clawt_daemon_teach_note_tool_call(ClawtDaemon *self,
                                       const gchar *agent_id,
                                       const gchar *tool,
                                       const gchar *args);

void clawt_daemon_teach_note_desktop(ClawtDaemon *self,
                                     const gchar *agent_id,
                                     const gchar *tool);

/*
 * Stops every running recording, synchronously, on the way down.
 *
 * Synchronously because the async form would post a worker and a
 * completion onto a context that is about to stop being iterated -- and
 * for a demonstration that means the compositor goes on recording after
 * clawtilla has gone, with its indicator still on the screen and nobody
 * holding the token that would end it.
 */
void clawt_daemon_teach_teardown(ClawtDaemon *self);

JsonNode *
clawt_daemon_handle_config(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/* ── A turn's reply, in parts (src/core/daemon-reply-parts.c) ────── */

/**
 * ClawtReplyPart:
 * @CLAWT_REPLY_PART_LIVE: a reply as it arrives from the link, not yet
 *   judged
 * @CLAWT_REPLY_PART_INTERIM: an earlier part of a turn's reply: recorded
 *   in its room, and never read as the turn's answer
 * @CLAWT_REPLY_PART_FINAL: the turn's answer, or a reply that is not in
 *   parts at all: handled as every reply always was
 * @CLAWT_REPLY_PART_HELD: kept back for orchestration.turn_reply_settle_ms,
 *   because more of the reply may follow it; handled later, as FINAL or
 *   INTERIM, and nothing more is to be done with it now
 *
 * What a reply from an agent is, for clawt_daemon_link_reply()
 * (VENTURE #194).
 */
typedef enum {
    CLAWT_REPLY_PART_LIVE = 0,
    CLAWT_REPLY_PART_INTERIM,
    CLAWT_REPLY_PART_FINAL,
    CLAWT_REPLY_PART_HELD
} ClawtReplyPart;

/*
 * One reply from an agent's link, judged as @part (clawt-daemon.c).  The
 * link server's ::message lands here as LIVE; the reply-parts code calls
 * it again with what a held part turned out to be.
 */
void clawt_daemon_link_reply(ClawtDaemon    *self,
                             const gchar    *agent_id,
                             const gchar    *room_id,
                             const gchar    *body,
                             const gchar    *thread_id,
                             ClawtReplyPart  part);

/*
 * Built when the daemon starts; torn down when it stops, which first
 * settles any part still held so no answer is lost to the shutdown.
 */
void clawt_daemon_reply_parts_setup(ClawtDaemon *self);
void clawt_daemon_reply_parts_teardown(ClawtDaemon *self);

/*
 * A step of a running turn, before it is redacted: a prose step is a
 * stretch of text a tool call followed, which libreclaw will also send
 * as a part of the reply when the turn ends.
 */
void clawt_daemon_reply_parts_note_step(ClawtDaemon   *self,
                                        ClawtTurnStep *step);

/*
 * A new turn in @room_id: whatever is held from the last one there is
 * its answer, and settles now, before the new turn changes the state it
 * is judged against.
 */
void clawt_daemon_reply_parts_turn_began(ClawtDaemon *self,
                                         const gchar *agent_id,
                                         const gchar *room_id);

/*
 * What a reply arriving from the link is: FINAL, INTERIM or HELD.  A
 * held earlier part that this one shows was not the last is handled as
 * INTERIM before this returns.
 */
ClawtReplyPart clawt_daemon_reply_parts_consider(ClawtDaemon *self,
                                                 const gchar *agent_id,
                                                 const gchar *room_id,
                                                 const gchar *body,
                                                 const gchar *thread_id);

/*
 * Settles every held part now, as its turn's answer.  For the stop path
 * and for tests, which would otherwise wait out the settle window.
 */
void clawt_daemon_reply_parts_flush(ClawtDaemon *self);

void clawt_daemon_task_scope_setup(ClawtDaemon *self);

/* ── Fresh sessions (src/core/daemon-fresh.c) ────────────────────── */

/*
 * Gives the router what it needs to drop sessions (fresh_on_task and
 * max_age_minutes, VENTURE #225) and to keep when each one started, and
 * reads every agent's kept start time back on the session worker.  Once
 * per router, after it is made.
 */
void clawt_daemon_fresh_setup(ClawtDaemon *self);

/*
 * Waits until the session work asked for so far is on disk and has been
 * answered: a stopping daemon's, whose process may be gone the moment
 * after.  Turns the daemon's context, for a bounded time.
 */
void clawt_daemon_fresh_quiesce(ClawtDaemon *self);

/* Drops @agent_id's session, from an idle, as the router asks for it. */
void clawt_daemon_fresh_session(ClawtDaemon *self, const gchar *agent_id);
void clawt_daemon_task_scope_teardown(ClawtDaemon *self);
void clawt_daemon_task_scope_sweep(ClawtDaemon *self);

/* ── Turn hygiene (src/core/daemon-turn.c) ───────────────────────── */

/*
 * Built once when the daemon starts, and torn down when it stops.
 * Separate from clawt_daemon_turn_configure() because the objects
 * outlive a reload and the budgets do not.
 */
void clawt_daemon_turn_setup(ClawtDaemon *self);
void clawt_daemon_turn_configure(ClawtDaemon *self);
void clawt_daemon_turn_teardown(ClawtDaemon *self);

/*
 * A turn started, produced something, or settled.
 *
 * Called from the link's typing and message handlers and from the
 * interrupt verb.  Settling is idempotent, which is what lets the
 * interrupt and the runtime's own end-of-turn frame both call it.
 */
void clawt_daemon_turn_begin(ClawtDaemon *self, const gchar *agent_id,
                             const gchar *room_id);
void clawt_daemon_turn_activity(ClawtDaemon *self, const gchar *agent_id);
void clawt_daemon_turn_settle(ClawtDaemon *self, const gchar *agent_id);

/*
 * The room half of a turn beginning and ending.
 *
 * Separate from the agent half because they fire on different edges: an
 * agent becomes busy once, when it was idle, while a room's turn starts
 * every time that room's turn starts -- and an agent talking to three
 * peers is mid-turn in three rooms at once.  Driven from the agent half
 * alone, the second and later rooms were never registered at all, so
 * `rooms.turn_timeout_seconds` could only reach whichever room an idle
 * agent happened to enter first.
 */
void clawt_daemon_turn_begin_room(ClawtDaemon *self, const gchar *agent_id,
                                  const gchar *room_id);

/*
 * clawt_daemon_agent_may_type_in_room:
 * @self: the daemon
 * @agent_id: the agent the link socket's typing frame comes from
 * @room_id: the room the frame names
 *
 * Whether a chat.typing frame from @agent_id may start or end a turn in
 * @room_id (VENTURE #117): the act half of the agent socket's room rule
 * (agent_may_name_room(), VENTURE #75 and #87), plus the agent's own
 * direct rooms that are not made yet.
 *
 * A room the daemon has: only a member.  An unknown `dm:<a>:<b>`: only
 * if @agent_id is one of the pair.  Any other unknown derived id
 * (routine:, trigger:, inbox:, skill-test:, ...): only if it would be
 * @agent_id's own.  Any other room the daemon does not have is one of
 * the agent's own channel conversations, held in libreclaw and not
 * here, and is allowed.
 *
 * Returns: %TRUE when the frame may be taken
 */
gboolean clawt_daemon_agent_may_type_in_room(ClawtDaemon *self,
                                             const gchar *agent_id,
                                             const gchar *room_id);
ClawtRoom *clawt_daemon_create_room(ClawtDaemon  *self,
                                    const gchar  *room_id,
                                    const gchar  *name,
                                    const gchar  *members,
                                    GError      **error);

void clawt_daemon_turn_sweep_now(ClawtDaemon *self);

/*
 * ClawtDaemonMemoryRun:
 * @data: the verb's own data, decided on the daemon's context
 * @changed: (out): set when the verb changed a memory or a proposal
 * @error: why not, when the answer is an error
 *
 * One memory.* verb's store work (daemon-memory.c, VENTURE #416): reads
 * and writes the stores and files named in @data and builds the reply's
 * payload, touching nothing of the daemon's.  May run on a pool thread.
 *
 * Returns: (transfer full) (nullable): the payload, or %NULL with @error
 */
typedef JsonNode *(*ClawtDaemonMemoryRun)(gpointer   data,
                                          gboolean  *changed,
                                          GError   **error);

/*
 * clawt_daemon_memory_answer:
 * @self: the daemon
 * @request: the request being answered
 * @agent_id: (nullable): whose memories memory.changed names, when the
 *   verb says it changed something
 * @run: the store work
 * @data: (transfer full): @run's data
 * @data_free: frees @data
 *
 * Runs @run on a pool thread and defers the reply when the request came
 * over a connection that can be answered later (%NULL comes back); an
 * in-process caller gets the reply here, @run done where it called.
 * memory.changed goes out from the daemon's context in both cases.
 *
 * Returns: (transfer full) (nullable): the reply, or %NULL when deferred
 */
JsonNode *clawt_daemon_memory_answer(ClawtDaemon          *self,
                                     JsonNode             *request,
                                     const gchar          *agent_id,
                                     ClawtDaemonMemoryRun  run,
                                     gpointer              data,
                                     GDestroyNotify        data_free);

/*
 * A test hook: how long each memory.* verb's store work sleeps first,
 * wherever it runs -- a slow disk (VENTURE #416).  0 for none.
 */
void clawt_daemon_memory_set_io_delay(guint milliseconds);

/* memory.journal and memory.undo; see daemon-memory.c. */
JsonNode *clawt_daemon_memory_journal(ClawtDaemon *self, JsonNode *request,
                                      JsonObject *payload);
JsonNode *clawt_daemon_memory_undo(ClawtDaemon *self, JsonNode *request,
                                   JsonObject *payload);

/*
 * For tests: where an agent's root process id comes from (NULL asks the
 * runtime), and the busy check's own watch, so a test can give it a fake
 * process table.
 */
void clawt_daemon_turn_set_pid_func(ClawtDaemon *self,
                                    gint (*func)(ClawtDaemon *self,
                                                 const gchar *agent_id));
ClawtBusyWatch *clawt_daemon_turn_get_busy_watch(ClawtDaemon *self);

/*
 * Whether @agent_id's process tree is using the CPU, measured under its
 * own @key so the turn watchdog's samples are not disturbed: @begin takes
 * a baseline and answers FALSE, then each call answers for the time since
 * the one before, against the agent's runtime.busy_cpu_percent.  FALSE for
 * an embedded agent, a threshold of 0 or no process.  For the hung-turn
 * signal (daemon-stuck.c).
 */
gboolean clawt_daemon_turn_tree_busy(ClawtDaemon *self, const gchar *key,
                                     const gchar *agent_id, gboolean begin);

/*
 * Stuck tasks (daemon-stuck.c): a #ClawtStuckWatch fed from the bus,
 * seeded from the task manager and every agent's activity at setup, its
 * budgets from orchestration.stuck.* (configure, also on a reload), and
 * its one signal published as `task.stuck`.
 */
void clawt_daemon_stuck_setup(ClawtDaemon *self);
/* @text to @task's delegator, one way, in the task's room (clawt-daemon.c). */
void clawt_daemon_send_stuck_notice(ClawtDaemon *self, ClawtTask *task,
                                    const gchar *text);
void clawt_daemon_stuck_configure(ClawtDaemon *self);
void clawt_daemon_stuck_teardown(ClawtDaemon *self);

/*
 * Tests: replaces the "is the assignee running" reading a nudge asks
 * (VENTURE #377), so a fixture without a linked agent can be nudged.
 * NULL restores the agent's own state.
 */
void clawt_daemon_stuck_set_running_func(ClawtDaemon *self,
                                         gboolean (*func)(ClawtDaemon *self,
                                                          const gchar *agent_id));

void clawt_daemon_turn_settle_room(ClawtDaemon *self, const gchar *agent_id,
                                   const gchar *room_id);

/**
 * clawt_daemon_note_step:
 * @self: the daemon
 * @step: one step of a running turn
 *
 * Redacts @step, keeps it for its room while the turn runs, and
 * publishes it as a `turn.step` event.
 *
 * Deliberately not a delivery.  See daemon-step.c.
 */
void clawt_daemon_note_step(ClawtDaemon *self, ClawtTurnStep *step);

/**
 * clawt_daemon_room_steps:
 * @self: the daemon
 * @room_id: (nullable): a room
 *
 * Returns: (transfer container) (element-type ClawtTurnStep): what the
 *   room's running turn has done so far, oldest first.  Empty when no
 *   turn is running, which is not an error.
 */
GPtrArray *clawt_daemon_room_steps(ClawtDaemon *self, const gchar *room_id);

void clawt_daemon_add_step_object(JsonBuilder *builder, ClawtTurnStep *step);

/**
 * clawt_daemon_forget_room_steps:
 * @self: the daemon
 * @room_id: a room that is being removed
 *
 * Drops the steps kept for @room_id and the record of which agent opened
 * them.  See daemon-step.c.
 */
void clawt_daemon_forget_room_steps(ClawtDaemon *self, const gchar *room_id);

/*
 * The acknowledgement check (daemon-ack.c).
 *
 * clawt_daemon_ack_consider() is asked by the link handler about an
 * answer it is about to route to a peer.  FALSE: route it now, as
 * always.  TRUE: the check took it, and will either record it as an
 * acknowledgement or route it when the model has answered -- never
 * both, never neither.
 */
gboolean clawt_daemon_ack_consider(ClawtDaemon  *self,
                                   const gchar  *agent_id,
                                   const gchar  *room_id,
                                   const gchar  *destination,
                                   ClawtMessage *message);

/*
 * Routes an agent's answer the way a turn's closing text is routed: back
 * to the conversation that asked when the daemon can
 * (`orchestration.answer_in_request_room`), into the room it was written
 * in otherwise.  For an answer that was held for a verdict first -- the
 * acknowledgement check -- and must not then take a different road from
 * one that was not (since 0.34.2).
 */
gboolean clawt_daemon_route_answer(ClawtDaemon *self, ClawtMessage *message,
                                   GError **error);

/*
 * Routes every answer still waiting for its verdict, before the daemon
 * stops: nothing would after.
 */
void clawt_daemon_ack_teardown(ClawtDaemon *self);

/* A test's fake model; wins over orchestration.ack_check_model. */
void clawt_daemon_ack_set_provider(ClawtDaemon *self, AiProvider *provider);

/*
 * The periodic memory review (daemon-memory-review.c).  Setup arms the
 * timer and teardown removes it; the tick starts at most one pass, for
 * an agent that is due; start runs one now (memory.review); the handler
 * answers memory.proposals, memory.proposal_accept, _reject,
 * memory.review and memory.review_set.  The provider is a test's fake
 * and wins over memories.review.model.
 */
void      clawt_daemon_memory_review_setup(ClawtDaemon *self);
void      clawt_daemon_memory_review_teardown(ClawtDaemon *self);
void      clawt_daemon_memory_review_tick(ClawtDaemon *self);
gboolean  clawt_daemon_memory_review_start(ClawtDaemon  *self,
                                           const gchar  *agent_id,
                                           GError      **error);
void      clawt_daemon_memory_review_set_provider(ClawtDaemon *self,
                                                  AiProvider  *provider);
JsonNode *clawt_daemon_handle_memory_review(ClawtDaemon  *self,
                                            const gchar  *kind,
                                            JsonNode     *request,
                                            JsonObject   *payload,
                                            gboolean     *handled);

/*
 * The message budget per task tree (daemon-tree.c).
 *
 * Setup gives the loop guard its tree resolver and turns the guard's
 * `tree-exhausted` signal into the `task.tree_budget` alert; settled
 * renews the tree a finished task belongs to, and is called before the
 * settle notice is sent.  A best-of candidate is the exception: its
 * finish does not renew, and the group's own finish does.  The label
 * is what the alert calls a tree.
 */
void   clawt_daemon_tree_setup(ClawtDaemon *self);
void   clawt_daemon_tree_teardown(ClawtDaemon *self);
void   clawt_daemon_tree_settled(ClawtDaemon *self, ClawtTask *task);
gchar *clawt_daemon_tree_label(ClawtDaemon *self, const gchar *root_id);

/*
 * Books @amount_usd of a turn's spend on @task_id and on every ancestor
 * the task manager still knows, so the loop guard's figure for a task is
 * what its whole subtree cost (orchestration.task_budget_usd).
 */
void clawt_daemon_tree_charge(ClawtDaemon *self, const gchar *task_id,
                              gdouble amount_usd);

/* orchestration.get / orchestration.set */
JsonNode *
clawt_daemon_handle_orchestration(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

JsonNode *
clawt_daemon_handle_activity(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
);

/*
 * A turn is waiting on a person, and is waiting no longer.
 *
 * Both budgets hold: stopping a turn under an unanswered question
 * manufactures a stranded decision, which the daemon then has to repair.
 */
void clawt_daemon_turn_hold(ClawtDaemon *self, const gchar *agent_id);
void clawt_daemon_turn_release(ClawtDaemon *self, const gchar *agent_id);

/*
 * Waits for a turn that has been stopped to report that it ended, and
 * releases the agent itself when it never does.
 *
 * Armed by every path that stops a turn.  A stop that only signals is
 * not a stop: without this the agent stays marked busy for ever, the
 * next delivery overlaps a turn nobody is running, and the watch never
 * begins again.
 */
void clawt_daemon_turn_arm_grace(ClawtDaemon *self, const gchar *agent_id);

/*
 * How long that wait is.  0 restores the default.
 *
 * Settable for tests.  The default is fifteen seconds, and a test that
 * waits fifteen seconds for a timer is a test people start skipping --
 * which for the one mechanism that catches a stop that did not stop is
 * the worst thing that could happen to it.
 */
void clawt_daemon_turn_set_grace_seconds(ClawtDaemon *self, guint seconds);

/* -- Handing work over (src/core/daemon-handoff.c) -------------- */

/*
 * Opens the handoff store, wires the tool's hook to it, and runs
 * anything that was queued when the daemon last stopped.
 *
 * Called after clawt_daemon_turn_setup(), because the queue drains from
 * clawt_daemon_turn_settle() and the objects that settle a turn have to
 * exist before one can.
 */
void clawt_daemon_handoff_setup(ClawtDaemon *self);

/*
 * Opens <state_dir>/reads.db.  The first time the file is made, every
 * room is marked read up to its newest message, so the build that
 * introduces shared read marks does not light up every conversation the
 * fleet ever had.  Called after the rooms are loaded, which is what the
 * seeding reads.  In daemon-room.c.
 */
void clawt_daemon_reads_setup(ClawtDaemon *self);
void clawt_daemon_reads_teardown(ClawtDaemon *self);

/**
 * clawt_daemon_room_unread:
 * @self: a #ClawtDaemon
 * @room: the room
 *
 * How many messages in @room the operator has not read, from the read
 * store's mark.  0 when there is no store.
 *
 * Returns: the count
 */
guint clawt_daemon_room_unread(ClawtDaemon *self, ClawtRoom *room);
void clawt_daemon_search_setup(ClawtDaemon *self);

/* ── Secrets the daemon's doors read (daemon-secret.c) ───────────── */

/* Whether @ref (nullable) can be read now: no program has to run first. */
gboolean clawt_daemon_secret_is_ready(ClawtDaemon *self, ClawtSecretRef *ref);

/*
 * The value, the one that last worked if it cannot be had now, or %NULL
 * and @error.  Never waits; ask first.  @used_by is for the log.
 */
gchar *clawt_daemon_secret_read(ClawtDaemon *self, ClawtSecretRef *ref,
                                const gchar *used_by, GError **error);

/*
 * Whether what clawt_daemon_secret_read() just returned is what @ref is,
 * and not what it last was: something kept with it in is kept only then.
 */
gboolean clawt_daemon_secret_is_current(ClawtDaemon *self, ClawtSecretRef *ref);

/* A reload somebody asked for: every program is run again when next needed. */
void clawt_daemon_secret_expire(ClawtDaemon *self);

/* Any reload: what the configuration names no longer is wiped. */
void clawt_daemon_secret_forget(ClawtDaemon *self);

/*
 * The same for the triggers', which are kept apart (daemon-trigger.c):
 * those of triggers that are gone, and, when a reload was @asked for,
 * every one, with whatever is being resolved for them.
 */
void clawt_daemon_trigger_secrets_forget(ClawtDaemon *self, gboolean asked);

/* Test only: they were read @usec longer ago. */
void clawt_daemon_trigger_secrets_test_age(ClawtDaemon *self, gint64 usec);

void clawt_daemon_secret_ask(ClawtDaemon *self, ClawtSecretRef *ref,
                             const gchar *used_by, ClawtDaemonSecretFunc func,
                             gpointer data);

/*
 * For a request handler, before it does anything: %FALSE when it can go
 * on.  %TRUE when @request is served again from the top once @ref
 * (nullable) has answered, and the handler returns @reply: %NULL when
 * that is later, or, in-process, what serving it again just gave.  The
 * loop has then been turned, so nothing the handler had looked up may be
 * used after it.
 */
gboolean clawt_daemon_secret_defer(ClawtDaemon *self, JsonNode *request,
                                   ClawtSecretRef *ref, const gchar *used_by,
                                   JsonNode **reply);
const gchar *clawt_daemon_shared_computer_id(ClawtDaemon *self, const gchar *agent_id);
GPtrArray *clawt_daemon_shared_users(ClawtDaemon *self, const gchar *computer_id,
                                     gboolean running_only, const gchar *except);
/*
 * The agents @computer_id may not be taken from under: up, on their way
 * up, or not yet down.  shared_users()'s running_only is only the first.
 */
GPtrArray *clawt_daemon_shared_in_use(ClawtDaemon *self, const gchar *computer_id,
                                      const gchar *except);
gchar *clawt_daemon_shared_busy_refusal(ClawtDaemon *self, const gchar *agent_id,
                                        const gchar *what);
ClawtComputer *clawt_daemon_shared_computer_get(ClawtDaemon *self, ClawtAgent *agent,
                                                GError **error);
void clawt_daemon_shared_computer_forget(ClawtDaemon *self, const gchar *computer_id);
gboolean clawt_daemon_shared_take_screen(ClawtDaemon *self, const gchar *agent_id,
                                         gchar **out_refusal);
gboolean clawt_daemon_shared_screen_held(ClawtDaemon *self, const gchar *agent_id);
void clawt_daemon_policy_setup(ClawtDaemon *self);
void clawt_daemon_policy_teardown(ClawtDaemon *self);
void clawt_daemon_policy_tick(ClawtDaemon *self);

/* daemon-idle.c: idle_stop_hours, and the cap reaching a notifier */
void     clawt_daemon_idle_setup(ClawtDaemon *self);
void     clawt_daemon_idle_teardown(ClawtDaemon *self);
/* One tick now, for tests: stop idle agents, check the day's spend. */
void     clawt_daemon_idle_tick(ClawtDaemon *self);
/*
 * Reads usage databases: @thread on a worker with @job as its task data,
 * @callback on the daemon's context.  @job holds its own reference to
 * the daemon.
 */
void     clawt_daemon_usage_run_in_thread(ClawtDaemon         *self,
                                          gpointer             job,
                                          GDestroyNotify       free_job,
                                          GTaskThreadFunc      thread,
                                          GAsyncReadyCallback  callback);

/* Whether the daemon stopped @agent_id for being idle and will wake it. */
gboolean clawt_daemon_idle_is_asleep(ClawtDaemon *self, const gchar *agent_id);
void clawt_daemon_policy_abandon(ClawtDaemon *self, const gchar *agent_id);

/* -- Each agent's own IPC socket (src/core/daemon-agent-socket.c) -- */

/*
 * Installs the agent filter on the IPC server and clears stale agent
 * sockets.  Once, after the operator socket is bound.
 */
void     clawt_daemon_agent_sockets_setup(ClawtDaemon *self);
/*
 * Opening one is part of an agent start: bound on a worker by the start
 * probes (clawt_ipc_agent_socket_bind()) and served from the main
 * context (clawt_ipc_server_adopt_agent_socket()) -- see
 * start_probes_run() in clawt-daemon.c.
 */
/* Closes it, and every connection on it, and unlinks it. */
void     clawt_daemon_agent_socket_close(ClawtDaemon *self,
                                         const gchar *agent_id);
/* The agent verbs, for tests and docs: the nth, or NULL past the end. */
const gchar *clawt_daemon_agent_verb_nth(guint index);

/* -- Turns a restart cut short (src/core/daemon-replay.c) -------- */

/*
 * Settles every open turn record of @agent_id after its process has
 * gone: a turn nothing outward is known of, that was not itself a rerun,
 * is handed back once; every other one ends with an interrupted notice
 * in its room.  Returns how many were handed back.
 */
guint clawt_daemon_turns_recover(ClawtDaemon *self, const gchar *agent_id);
/* Every agent's, at start, before anything is delivered. */
void  clawt_daemon_turns_recover_all(ClawtDaemon *self);
/*
 * Ends every open turn of @agent_id as interrupted, saying @why, with no
 * rerun -- for a stop somebody asked for.  Call before the stop.
 */
void  clawt_daemon_turns_abandon(ClawtDaemon *self, const gchar *agent_id,
                                 const gchar *why);

/* -- Deliveries the agent never took (daemon-untaken.c) ---------- */

/*
 * The agent's link went, or a new one replaced it: puts back in its
 * mailbox every delivery no turn took (clawt_agent_return_untaken()),
 * for the next link's drain.  Returns how many items went back.
 */
guint clawt_daemon_untaken_link_lost(ClawtDaemon *self,
                                     const gchar *agent_id);
/* Starts listening for deliveries to time; and the reverse. */
void  clawt_daemon_untaken_setup(ClawtDaemon *self);
void  clawt_daemon_untaken_teardown(ClawtDaemon *self);
/*
 * A test hook: the untaken-delivery budget in milliseconds, in place of
 * orchestration.untaken_delivery_seconds.  0 goes back to the key.
 */
void  clawt_daemon_untaken_set_budget_ms(ClawtDaemon *self,
                                         guint        milliseconds);

/* -- An agent asking for a rebuild (src/core/daemon-rebuild.c) --- */

/* The id prefix every rebuild request's decision carries. */
#define CLAWT_REBUILD_DECISION_PREFIX "rebuild-"
/* Where a rebuild request's question says what a rebuild destroys. */
#define CLAWT_REBUILD_LOSS_MARKER CLAWT_DECISION_LOSS_MARKER

/* The operator's rebuild, shared by computer.rebuild and an approval. */
gboolean clawt_daemon_computer_rebuild(ClawtDaemon  *self,
                                       const gchar  *agent_id,
                                       gchar       **out_note,
                                       GError      **error);
/* A rebuild's end: @error is NULL when it worked, @note what was odd. */
typedef void (*ClawtDaemonRebuiltFunc)(ClawtDaemon  *self,
                                       const gchar  *agent_id,
                                       const gchar  *note,
                                       const GError *error,
                                       gpointer      user_data);
/*
 * The same with the waiting on a worker; @func runs on the daemon's
 * context.  %FALSE with @error when it is refused, and then @func is
 * never called.
 */
gboolean clawt_daemon_computer_rebuild_async(ClawtDaemon             *self,
                                             const gchar             *agent_id,
                                             ClawtDaemonRebuiltFunc   func,
                                             gpointer                 func_data,
                                             GError                 **error);
/* %FALSE with @error while the machine @agent_id is on is being rebuilt. */
gboolean clawt_daemon_computer_check_not_rebuilding(ClawtDaemon  *self,
                                                    const gchar  *agent_id,
                                                    GError      **error);
/*
 * Adds the exchange's mounts to an agent's own @computer, when it can hold
 * them and the agent has it on.  Whether it did.  Every path that builds
 * a computer for an agent has to call it: the mounts are part of what a
 * kept container is compared with.
 */
gboolean clawt_daemon_computer_share_exchange(ClawtDaemon      *self,
                                              ClawtAgentConfig *config,
                                              ClawtComputer    *computer);
/* Wires clawtilla_request_rebuild to the decision inbox. */
void     clawt_daemon_rebuild_setup(ClawtDaemon *self);
void     clawt_daemon_rebuild_teardown(ClawtDaemon *self);
/* What a rebuild of @agent_id's machine destroys, in a sentence. */
gchar   *clawt_daemon_rebuild_loss(ClawtDaemon *self, const gchar *agent_id);
/* Files the decision; what the tool answers, or NULL with @error set. */
gchar   *clawt_daemon_rebuild_request(ClawtDaemon  *self,
                                      const gchar  *agent_id,
                                      const gchar  *reason,
                                      GError      **error);
/*
 * Settles a rebuild request whose decision ended -- @how is "answered",
 * "dismissed" or "deleted".  Returns %FALSE for any other decision, so
 * the caller answers it as it always did.
 */
gboolean clawt_daemon_rebuild_settle(ClawtDaemon   *self,
                                     ClawtDecision *decision,
                                     const gchar   *how);
/* Runs any approval waiting for its idle now, for tests. */
void     clawt_daemon_rebuild_flush(ClawtDaemon *self);
void clawt_daemon_policy_request(ClawtDaemon          *self,
                                 const gchar          *agent_id,
                                 const gchar          *tool,
                                 ClawtActionClass      action,
                                 ClawtPolicyMode       mode,
                                 const gchar          *rule,
                                 const gchar          *summary,
                                 ClawtPolicyReplyFunc  reply,
                                 gpointer              reply_data);
/*
 * As clawt_daemon_policy_request() for a @summary in which something is
 * masked: @plain is the same text unmasked, kept in memory while a person
 * is asked and read by clawt_daemon_policy_reveal().  A masked call is
 * never settled by the reviewer.
 */
void clawt_daemon_policy_request_masked(ClawtDaemon          *self,
                                        const gchar          *agent_id,
                                        const gchar          *tool,
                                        ClawtActionClass      action,
                                        ClawtPolicyMode       mode,
                                        const gchar          *rule,
                                        const gchar          *summary,
                                        const gchar          *plain,
                                        ClawtPolicyReplyFunc  reply,
                                        gpointer              reply_data);
/*
 * What the open ask @id masks, for the operator's own connection alone:
 * the caller checks whose it is.  Never logged, stored or published.
 */
gchar   *clawt_daemon_policy_reveal(ClawtDaemon  *self,
                                    const gchar  *id,
                                    GError      **error);
gboolean clawt_daemon_policy_settle(ClawtDaemon   *self,
                                    ClawtDecision *decision,
                                    const gchar   *how);
void clawt_daemon_publish_decision_settled(ClawtDaemon   *self,
                                           ClawtDecision *decision,
                                           const gchar   *how);
void clawt_daemon_publish_decision_asked(ClawtDaemon   *self,
                                         ClawtDecision *decision);
void clawt_daemon_decision_place(ClawtDaemon   *self,
                                 ClawtDecision *decision);
void clawt_daemon_search_teardown(ClawtDaemon *self);

/*
 * Drops the clients kept, whose tokens a reload may have changed; one
 * whose token a `command:` answered only with @commands, or when its
 * agent's integration no longer names that command.
 */
void clawt_daemon_search_forget(ClawtDaemon *self, gboolean commands);

/* The same for the media services' clients (daemon-media.c). */
void clawt_daemon_media_forget(ClawtDaemon *self, gboolean commands);

/*
 * The libresearch client @agent_id's tools use.
 * Returns: (transfer full) (nullable): NULL with no error when it has none
 */
AiLibresearchSearch *clawt_daemon_search_client(ClawtDaemon  *self,
                                                const gchar  *agent_id,
                                                GError      **error);
void clawt_daemon_handoff_teardown(ClawtDaemon *self);

/*
 * Runs every queued handoff whose source agent is no longer mid-turn.
 *
 * Called from clawt_daemon_turn_settle() for *every* agent rather than
 * only the one whose queue it is: a handoff waiting on a busy recipient
 * is retried when that recipient's own turn ends, and that settle
 * belongs to a different agent.
 */
void clawt_daemon_handoff_pump(ClawtDaemon *self);

/*
 * Where the notice that gives @task to @owner goes and who it is from:
 * the task's own room, from its delegator, when it has one @owner is in;
 * otherwise straight to @owner from @giver.  From clawtilla when that
 * agent is gone.  The strings are the room's, the task's or the caller's.
 */
void clawt_daemon_task_notice_route(ClawtDaemon  *self,
                                    ClawtTask    *task,
                                    const gchar  *giver,
                                    const gchar  *owner,
                                    const gchar **out_target,
                                    const gchar **out_sender);

/*
 * Ends every handoff an agent had queued, with a receipt each.
 *
 * Called from the interrupt path, before the turn settles.  A turn
 * somebody stopped did not finish deciding, and carrying out the
 * handoffs it had queued would be acting on half a decision -- the
 * opposite of what pressing stop means.
 */
void clawt_daemon_handoff_drop_queued(ClawtDaemon *self,
                                      const gchar *agent_id,
                                      const gchar *why);

/*
 * One tool call the daemon served, for the repeat counter.  Both MCP
 * dispatch paths reach it -- the synchronous chain and the deferred
 * computer_exec -- because a rule applied at one of two call sites is a
 * rule about that call site.
 */
void clawt_daemon_turn_note_tool_call(ClawtDaemon *self,
                                      const gchar *agent_id,
                                      const gchar *tool,
                                      const gchar *args);

/*
 * Whether a message to @target should be held rather than routed.
 *
 * Returns %TRUE when it was queued as a steer, in which case nothing has
 * been sent and nothing is in the transcript yet.
 */
gboolean clawt_daemon_turn_steer(ClawtDaemon *self,
                                 const gchar *from,
                                 const gchar *target,
                                 const gchar *body);

/*
 * Emoji reactions (daemon-reaction.c, Since 0.83.0).
 *
 * clawt_daemon_react() is the one door: it normalises @emoji (an emoji
 * or a :shortcode:), puts the reaction on or takes it back in the room's
 * transcript, publishes `message.reaction`, copies it to a shared room's
 * fleets except @from_peer (the alias it came from, or %NULL for a local
 * one), tells the message's author's agent, and wakes
 * it when the operator reacted (orchestration.reaction_wakes).  A no-op
 * when nothing changes.  %FALSE with @error for an unknown room or
 * message, or something that is not one emoji.
 */
gboolean clawt_daemon_react(ClawtDaemon  *self,
                            const gchar  *room_id,
                            const gchar  *message_id,
                            const gchar  *sender_id,
                            const gchar  *sender_name,
                            const gchar  *emoji,
                            gboolean      add,
                            const gchar  *from_peer,
                            GError      **error);

/*
 * The emoji-only rule: when @agent_id's final words in a human-facing
 * turn in @room_id are one to three emoji, put them on the message that
 * started the turn as reactions.  %TRUE when it did, and the caller then
 * sends no message.  Never for a delegated task (@thread_id) or a turn
 * another agent or the daemon started, nor with orchestration.reactions
 * off for the agent.
 */
gboolean clawt_daemon_reaction_reply(ClawtDaemon *self,
                                     const gchar *agent_id,
                                     const gchar *room_id,
                                     const gchar *thread_id,
                                     const gchar *text);

/* orchestration.reactions for @agent_id (per agent, default on). */
gboolean clawt_daemon_reactions_enabled(ClawtDaemon *self,
                                        const gchar *agent_id);

/* Tells @agent_id's link what orchestration.reactions says. */
void clawt_daemon_reactions_refresh_link(ClawtDaemon *self,
                                         const gchar *agent_id);

/*
 * A reaction in a shared room, for its peers (daemon-federation.c).
 * A no-op for a room that is not shared.
 */
void clawt_daemon_federation_share_reaction(ClawtDaemon *self,
                                            const gchar *room_id,
                                            const gchar *message_id,
                                            const gchar *sender_id,
                                            const gchar *emoji,
                                            gboolean     add,
                                            const gchar *except_alias);

/*
 * Applies an agent's chat.steered: folds a steered delivery's turn
 * description into the running turn (or releases a refused one to its
 * own turn), marks the room message as steered and publishes
 * `turn.steered`.  Since 0.28.0.
 *
 * Returns what clawt_agent_settle_steer() did.
 */
ClawtSteerSettle clawt_daemon_turn_settle_steer(ClawtDaemon *self,
                                                const gchar *agent_id,
                                                const gchar *room_id,
                                                const gchar *item_id,
                                                const gchar *outcome,
                                                const gchar *reason,
                                                gboolean     asked);

/*
 * Whether a person's message to @target goes straight into the turn
 * running in their direct room (`agents.steer: all` on an agent whose
 * link steers) rather than being held for the end of the turn.
 * Since 0.28.0.
 */
gboolean clawt_daemon_turn_person_steers(ClawtDaemon *self,
                                         const gchar *target);

/*
 * clawt_daemon_note_task_source:
 * @self: the daemon
 * @task_id: a task a routine or trigger run just created
 * @kind: %CLAWT_USAGE_ORIGIN_ROUTINE or %CLAWT_USAGE_ORIGIN_TRIGGER
 * @id: the routine or trigger id
 *
 * Remembers which run a task began at, so the usage ledger can charge
 * every turn of its tree to that run.
 */
/*
 * clawt_daemon_usage_origin:
 * @self: the daemon
 * @agent_id: whose turn
 * @room: (nullable): the room libreclaw recorded it in
 * @channel: (nullable): the channel it recorded
 *
 * What started a turn, from that room's turn state and the run its
 * task tree began at.  Called by the usage drain for every new turn.
 *
 * Returns: (transfer full): the origin, %CLAWT_USAGE_ORIGIN_UNKNOWN when
 *   nothing described it
 */
ClawtUsageOrigin *clawt_daemon_usage_origin(ClawtDaemon *self,
                                            const gchar *agent_id,
                                            const gchar *room,
                                            const gchar *channel);

/*
 * clawt_daemon_add_failover_members:
 * @builder: a builder inside an agent's object
 * @agent: the agent
 *
 * Adds `failover` and `failover_message` while @agent is on a fallback,
 * and nothing otherwise.
 */
void clawt_daemon_add_failover_members(JsonBuilder *builder,
                                       ClawtAgent  *agent);

void clawt_daemon_note_task_source(ClawtDaemon          *self,
                                   const gchar          *task_id,
                                   ClawtUsageOriginKind  kind,
                                   const gchar          *id);

/*
 * clawt_daemon_task_run_source:
 * @self: the daemon
 * @task_id: a task
 *
 * The routine or trigger @task_id itself is a run of.  Not one it was
 * delegated under, which is a question about who pays.
 *
 * Returns: (transfer none) (nullable): the run's source, or %NULL
 */
const ClawtUsageOrigin *clawt_daemon_task_run_source(ClawtDaemon *self,
                                                     const gchar *task_id);

/* daemon-federation.c */
JsonNode *clawt_daemon_handle_federation(ClawtDaemon *self, const gchar *kind,
                                         JsonNode *request, JsonObject *payload,
                                         gboolean *handled);
void clawt_daemon_federation_setup(ClawtDaemon *self);
void clawt_daemon_federation_teardown(ClawtDaemon *self);

/*
 * Takes nothing more from another fleet and answers everything that still
 * waits for its nonce, so nobody is left waiting for a daemon that is
 * going.  Called before the IPC server stops; safe to repeat.  The audit
 * goes on until clawt_daemon_federation_teardown(), which waits a few
 * seconds at the most for the disk to take the rest of it.
 */
void clawt_daemon_federation_quiesce(ClawtDaemon *self);

/*
 * clawt_daemon_federation_flush_files:
 * @self: the daemon
 *
 * Waits until every registry save and Access-secret write queued so far
 * is on disk.  For tests and anything that rereads the files: it blocks
 * the calling thread (the worker never needs the main context, so it
 * cannot deadlock on it), and nothing on the daemon's loop calls it.
 */
void clawt_daemon_federation_flush_files(ClawtDaemon *self);

/*
 * clawt_daemon_federation_test_push: (skip)
 * @alias: our alias for a fleet that dials us
 * @key: the key to sign with -- a retired one, to test a rotation
 * @key_index: the index the fleet knows @key by
 * @copies: how many times the one signed envelope is sent down each pipe
 *
 * Test only.  Pushes @body as push_envelope() does, but signed with
 * @key and sent @copies times, so a test can replay a push (VENTURE
 * #790) or push a rotation signed by a retired key (VENTURE #754).
 *
 * Returns: how many sends were made
 */
guint clawt_daemon_federation_test_push(ClawtDaemon   *self,
                                        const gchar   *alias,
                                        ClawtFleetKey *key,
                                        guint          key_index,
                                        const gchar   *kind,
                                        const gchar   *body,
                                        guint          copies);

/*
 * clawt_daemon_federation_test_enqueue: (skip)
 *
 * Test only.  Queues @body for @alias as what goes out does.
 */
void clawt_daemon_federation_test_enqueue(ClawtDaemon *self,
                                          const gchar *alias,
                                          const gchar *kind,
                                          const gchar *id,
                                          const gchar *body);

/*
 * clawt_daemon_federation_set_file_delay_for_testing:
 * @self: the daemon
 * @delay_ms: how long the file worker waits before each write
 *
 * Slows the worker so a test can show the main context keeps running
 * while a registry save is in flight.  Teardown cuts the wait short.
 */
void clawt_daemon_federation_set_file_delay_for_testing(ClawtDaemon *self,
                                                        guint        delay_ms);

/*
 * clawt_daemon_federation_receive_task_state:
 * A task.state body from linked fleet @alias, as the receiver applies it
 * to the proxy it names -- the envelope's signature and seal already
 * checked.  For tests that need a body a real peer would not send.
 */
void clawt_daemon_federation_receive_task_state(ClawtDaemon *self,
                                                const gchar *alias,
                                                JsonObject  *o);
void clawt_daemon_federation_refresh_links(ClawtDaemon *self);

/* Held requests for @from, and the grants that name it, are @to's. */
void clawt_daemon_federation_rename_agent(ClawtDaemon *self,
                                          const gchar *from,
                                          const gchar *to);
const gchar *clawt_daemon_federation_fleet_id(ClawtDaemon *self);
JsonNode *clawt_daemon_federation_fleets(ClawtDaemon *self);
/*
 * For tests (VENTURE #233): what the receiving side keeps of a roster
 * another fleet sent, and the roster this fleet would send @alias, built
 * on the calling thread from a fresh snapshot.
 */
JsonObject *clawt_daemon_federation_roster_sanitize(JsonObject *raw);
JsonObject *clawt_daemon_federation_build_roster(ClawtDaemon *self,
                                                 const gchar *alias);
/*
 * For tests (VENTURE #233): called where each roster is built, before it
 * is -- on a worker, so a test can show the main loop runs meanwhile.
 */
typedef void (*ClawtFedRosterBuildHook)(gpointer data);
void clawt_daemon_federation_set_roster_build_hook(ClawtFedRosterBuildHook hook,
                                                   gpointer                data);
gboolean  clawt_daemon_federation_send_ref(ClawtDaemon  *self,
                                           const gchar  *from,
                                           const gchar  *ref,
                                           const gchar  *body,
                                           gboolean      invites,
                                           gchar       **out_room,
                                           GError      **error);
gchar    *clawt_daemon_federation_open(ClawtDaemon  *self,
                                       const gchar  *local,
                                       const gchar  *ref,
                                       GError      **error);
JsonArray *clawt_daemon_federation_remote_agents(ClawtDaemon *self);
GPtrArray *clawt_daemon_federation_mention_names(ClawtDaemon *self, const gchar *room_id);
JsonObject *clawt_daemon_federation_delivery(ClawtDaemon *self,
                                             const gchar *room_id,
                                             const gchar *message_id);
/*
 * Another fleet's agents on a team here (VENTURE #232).
 *
 * clawt_daemon_federation_member_stale(): why @ref cannot be given work
 *   (its link revoked, not active, no longer owned, or it left the
 *   peer's roster), or NULL; worked out from what is held, never stored.
 * clawt_daemon_federation_member_json(): @ref as team.list shows it --
 *   ref, agent, alias, fleet, tier, name, state, busy, stale and
 *   stale_reason.
 * clawt_daemon_federation_member_check(): whether @ref may join a team
 *   (and as lead): an owned, active link, its roster received and
 *   naming it.  Reads only what is in memory.
 */
gchar      *clawt_daemon_federation_member_stale(ClawtDaemon *self,
                                                 const gchar *ref);
JsonObject *clawt_daemon_federation_member_json(ClawtDaemon *self,
                                                const gchar *ref);
gboolean    clawt_daemon_federation_member_check(ClawtDaemon  *self,
                                                 const gchar  *ref,
                                                 gboolean      lead,
                                                 GError      **error);
gchar    *clawt_daemon_federation_delegate(ClawtDaemon  *self,
                                           const gchar  *from,
                                           const gchar  *ref,
                                           const gchar  *work,
                                           const gchar  *title,
                                           const gchar  *reason,
                                           const gchar  *turn_room,
                                           GError      **error);
JsonNode *clawt_daemon_federation_handle_room(ClawtDaemon *self,
                                               const gchar *kind,
                                               JsonNode    *request,
                                               JsonObject  *payload,
                                               gboolean    *handled);
ClawtPolicyMode clawt_daemon_federation_cap(ClawtDaemon      *self,
                                            const gchar      *agent_id,
                                            const gchar      *room_id,
                                            const gchar      *tool,
                                            ClawtActionClass  action);
gboolean  clawt_daemon_federation_hold_settle(ClawtDaemon   *self,
                                              ClawtDecision *decision,
                                              const gchar   *how);
void      clawt_daemon_federation_office_visitors(ClawtDaemon *self,
                                                  JsonArray   *participants,
                                                  GHashTable  *fleets_drawn);

/* ── A request's configuration saves (VENTURE #243) ──────────────── */

/*
 * Called once the saves of the request that registered it have landed:
 * @refused is why one was refused (the file was edited by hand), or NULL
 * when all were written.
 */
typedef void (*ClawtDaemonSaveOutcome)(ClawtDaemon  *self,
                                       const GError *refused,
                                       gpointer      data);

/*
 * Runs @func once the configuration saves made by the request being
 * answered are on disk, or refused -- a handler's undo for a change that
 * must not stand if its save does not.  Outside a request, at once.
 */
void clawt_daemon_after_save(ClawtDaemon            *self,
                             ClawtDaemonSaveOutcome  func,
                             gpointer                data,
                             GDestroyNotify          destroy);

/* What a handler does once the reload after its save has run. */
typedef void (*ClawtDaemonReloaded)(ClawtDaemon *self, gpointer data);

/*
 * clawt_daemon_reload() after the request's saves (VENTURE #249): once
 * they land, from the text just written rather than the file read back,
 * then @then.  A failed reload becomes the request's answer; a refused
 * save is answered as the refusal, and the file is reloaded as it stands
 * so memory matches it again.  Outside a request it reloads now, waiting
 * for the writer, and returns what the reload did.
 */
gboolean clawt_daemon_reload_after_save(ClawtDaemon          *self,
                                        ClawtDaemonReloaded   then,
                                        gpointer              data,
                                        GDestroyNotify        destroy,
                                        GError              **error);

/*
 * clawt_daemon_reload_after_save(), then @event_kind emitted for @id on
 * the bus: the common ending of a handler that saves and reloads.
 */
gboolean clawt_daemon_reload_after_save_emit(ClawtDaemon  *self,
                                             const gchar  *event_kind,
                                             const gchar  *id,
                                             GError      **error);

/* The reload after a save that landed, from the text it wrote. */
gboolean clawt_daemon_reload_from_saved(ClawtDaemon  *self,
                                        GError      **error);

/*
 * clawt_daemon_reload_after_save(), with @done told how it went whatever
 * happened (VENTURE #251): NULL once reloaded, else the refusal or the
 * reload's failure.  Outside a request, before this returns.
 */
void clawt_daemon_reload_after_save_full(ClawtDaemon            *self,
                                         ClawtDaemonSaveOutcome  done,
                                         gpointer                data,
                                         GDestroyNotify          destroy);

/*
 * For an outcome running as a request's saves settle: replaces the
 * answer held for it with @reply (taken), and returns TRUE.  FALSE, with
 * @reply left to the caller, outside settling -- the outcome ran at
 * once, and the handler answers.
 */
gboolean clawt_daemon_settle_reply(ClawtDaemon *self, JsonNode *reply);

/*
 * The same for a tool call's answer: the first text of the tool result
 * held for it becomes @text.  FALSE outside settling.
 */
gboolean clawt_daemon_settle_tool_text(ClawtDaemon *self,
                                       const gchar *text);

/* ── Saves made outside a request (VENTURE #250) ─────────────────── */

/*
 * A save scope for work that runs outside a request -- a callback that
 * finishes a sign-in, a provisioning that came back from the network, a
 * read that came back from the history's thread -- and so has no
 * request's capture to put its configuration saves in.  Opaque.
 */
typedef struct _ClawtDaemonSaving ClawtDaemonSaving;

/*
 * Starts collecting the configuration saves made from here on, and what
 * clawt_daemon_after_save() and clawt_daemon_reload_after_save() are
 * asked to do after them, as a request does.  Inside a request that is
 * already collecting, or with no writer thread, nothing new is started:
 * clawt_daemon_saving_end() then hands its callback to the request, or
 * runs it at once.
 */
ClawtDaemonSaving *clawt_daemon_saving_begin(ClawtDaemon *self);

/*
 * Ends @scope (and frees it): @settled, which may be NULL, runs once
 * every save made in it has landed and what was asked to run after them
 * has run, with why one was refused or the reload after them failed, or
 * NULL.  With no saves it runs before this returns.
 */
void clawt_daemon_saving_end(ClawtDaemon            *self,
                             ClawtDaemonSaving      *scope,
                             ClawtDaemonSaveOutcome  settled,
                             gpointer                data,
                             GDestroyNotify          destroy);

/*
 * clawt_daemon_saving_end(), answering @pending (taken) with @reply
 * (taken) once settled, or with the error, after @error_prefix when it
 * is not NULL.
 */
void clawt_daemon_saving_end_respond(ClawtDaemon       *self,
                                     ClawtDaemonSaving *scope,
                                     ClawtIpcPending   *pending,
                                     JsonNode          *reply,
                                     const gchar       *error_prefix);

/* ── Reading the task store ahead of a request (VENTURE #242) ────── */

/*
 * Answers @request once what it needs has been read: a handler, run as
 * it would have been run with no reading first.
 */
typedef JsonNode *(*ClawtDaemonReadAheadFunc)(ClawtDaemon *self,
                                              JsonNode    *request,
                                              gpointer     data);

ClawtDaemonReadAhead *clawt_daemon_read_ahead_new(ClawtDaemon *self);
void clawt_daemon_read_ahead_free(ClawtDaemonReadAhead *ra);
void clawt_daemon_read_ahead_task(ClawtDaemonReadAhead *ra,
                                  const gchar          *task_id);
void clawt_daemon_read_ahead_notes(ClawtDaemonReadAhead *ra,
                                   gboolean              notes);
void clawt_daemon_read_ahead_journal(ClawtDaemonReadAhead *ra,
                                     const gchar          *task_id);
void clawt_daemon_read_ahead_page_journals(ClawtDaemonReadAhead *ra,
                                           gboolean              wanted);
void clawt_daemon_read_ahead_page(ClawtDaemonReadAhead *ra,
                                  const ClawtTaskQuery *query);
void clawt_daemon_read_ahead_outbox(ClawtDaemonReadAhead *ra,
                                    const gchar          *task_id);

/*
 * Reads what @ra names on the store's thread, then answers @request with
 * @finish.  A request from a connection is deferred meanwhile and NULL
 * returned; one made in-process waits for the reads and is answered now.
 * Consumes @ra.
 */
JsonNode *clawt_daemon_read_ahead_run(ClawtDaemonReadAhead     *ra,
                                      JsonNode                 *request,
                                      ClawtDaemonReadAheadFunc  finish,
                                      gpointer                  finish_data,
                                      GDestroyNotify            finish_destroy);

/*
 * What a request of @kind will need from the store, or NULL when it
 * needs nothing beyond memory: every task id it names, and for a few
 * kinds the notes, journal, history page or outbox they answer with.
 */
ClawtDaemonReadAhead *clawt_daemon_read_ahead_plan(ClawtDaemon *self,
                                                   const gchar *kind,
                                                   JsonObject  *payload);

/* The outbox state read ahead for @task_id, or NULL. */
const ClawtVentureOutboxState *
clawt_daemon_read_ahead_get_outbox(ClawtDaemon *self, const gchar *task_id);

/*
 * task.list's filters, from its payload, for either list and as the
 * handler and the read-ahead both build them.  The strings are the
 * payload's.  FALSE, with @error saying what is wrong, when one is not
 * something it can filter by: never ignored, because an ignored filter
 * answers a different question and looks like an answer to this one.
 */
gboolean clawt_daemon_task_list_query(JsonObject      *payload,
                                      gboolean         history,
                                      ClawtTaskQuery  *query,
                                      GError         **error);

G_END_DECLS
