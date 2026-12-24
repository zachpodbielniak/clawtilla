/*
 * clawt-pod-module.c - clawtilla as a podomation module
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "plugin/clawt-pod-module.h"
#include "plugin/clawt-pod-module-private.h"

#include <string.h>

/* ── What a pod can hear about ───────────────────────────────────── */

/*
 * The hook points, and the one thing each is for.
 *
 * These are the daemon's own event kinds rather than a second
 * vocabulary invented for pods: anything clawtilla publishes is
 * something a pod can react to, and a kind added later needs no work
 * here beyond a line in this table to describe it.
 */
/*
 * The pod-visible name, and the daemon event kind it comes from.
 *
 * They differ twice over, and both were found by writing a pod and
 * watching it fail. The DSL cannot express a dot in an event name --
 * `researcher->agent.state` does not parse -- and every event podomation
 * ships is named `on_something`, which is the convention its bindings
 * are written around. The daemon's kinds keep their dots, since they are
 * the wire format a dozen other things already read.
 */
typedef struct {
    const gchar *pod_name;
    const gchar *bus_kind;
    const gchar *description;
} EventName;

static const EventName events[] = {
    { "on_agent_created", "agent.created",
      "An agent was added to the fleet" },
    { "on_agent_removed", "agent.removed", "An agent was removed" },
    { "on_agent_changed", "agent.changed",
      "An agent's configuration changed" },
    { "on_agent_started", "agent.started", "An agent was started" },
    { "on_agent_stopped", "agent.stopped", "An agent was stopped" },
    { "on_agent_state", "agent.state",
      "An agent changed state; `state` says which, `detail` says why" },
    { "on_agent_connected", "agent.connected",
      "An agent dialled in to the daemon" },
    { "on_agent_disconnected", "agent.disconnected",
      "An agent's link dropped" },
    { "on_agent_failover", "agent.failover",
      "The agent moved to a fallback backend or back, or every turn it "
      "takes is refused and it is held; `state` (fallback, primary or "
      "held), `reason`, `retry_at` and `message` say which" },
    { "on_agent_typing", "agent.typing",
      "A turn began or ended; `typing` says which, `peer` who it is for, "
      "`room` where" },
    { "on_message", "message",
      "A message was routed; `id`, `from`, `to`, `body` and `task`" },
    { "on_task_changed", "task.changed",
      "A delegated task changed state; `state` says which" },
    { "on_task_stuck", "task.stuck",
      "An open task stopped moving with nothing failing; `signal` says how "
      "(orphaned, missed_handback or hung_turn), `task`, `agent`, `since` "
      "and `message` say which, `child` names the child that settled "
      "for a missed hand-back, and `nudge_sent` is true when the assignee "
      "was nudged" },
    { "on_wait_changed", "wait.changed",
      "One of an agent's waits held, expired, was cancelled or ended; "
      "`wait` and `state` say which" },
    { "on_decision_settled", "decision.settled",
      "A decision was answered, dismissed or took its default; `decision`, "
      "`how` and `answer` say which" },
    { "on_incident_opened", "incident.opened",
      "A run failed in a way that opened an incident; `kind`, `task`, "
      "`room` and `occurrences` say which" },
    { "on_routine_ran", "routine.ran", "A scheduled routine started" },
    { "on_routine_changed", "routine.changed",
      "A routine was added, edited or removed" },
    { "on_routine_turned_off", "routine.turned_off",
      "A routine was turned off because its computer did not start "
      "max_start_failures runs in a row; `failures` and `error` say why" },
    { "on_integration_changed", "integration.changed",
      "An integration was added, edited or removed" },
    { "on_integration_health", "integration.health",
      "A service the fleet depends on stopped answering, or answers again; "
      "`state` (down or up), `base` and `message` say which" },
    /*
     * docs/triggers.org promised these five to pods from the start, and
     * the daemon has always published them; this table, which is the
     * only thing a pod can bind to, never had them.  The subject is the
     * trigger id.
     */
    { "on_trigger_fired", "trigger.fired",
      "A webhook delivery started a turn" },
    { "on_trigger_posted", "trigger.posted",
      "A mode: post delivery was written into its room" },
    { "on_trigger_changed", "trigger.changed",
      "A trigger was added, edited, removed or rotated" },
    { "on_trigger_refused", "trigger.refused",
      "A webhook delivery did not authenticate" },
    { "on_trigger_verified", "trigger.verified",
      "A trigger's setup handshake was captured" },
    { "on_trigger_dropped", "trigger.dropped",
      "A delivery was dropped because the trigger had max_pending runs "
      "unfinished; `reason`, `delivery` and `max_pending` say which" },
    { "on_daemon_started", "daemon.started", "The daemon came up" },
    { "on_daemon_reloaded", "daemon.reloaded",
      "The configuration was reloaded" },
    { "on_daemon_stopped", "daemon.stopped", "The daemon is going away" }
};

/*
 * Exposed to podomation in its own shape.  Built once rather than kept
 * as a second table, so the descriptions cannot drift from the names.
 */
static const PodEventDataFieldInfo *
event_fields(void)
{
    static PodEventDataFieldInfo fields[G_N_ELEMENTS(events)];
    static gsize built = 0;

    if (g_once_init_enter(&built)) {
        gsize i;

        for (i = 0; i < G_N_ELEMENTS(events); i++) {
            fields[i].name = events[i].pod_name;
            fields[i].type_name = "event";
            fields[i].description = events[i].description;
        }

        g_once_init_leave(&built, 1);
    }

    return fields;
}

const PodEventDataFieldInfo *
clawt_pod_module_events(guint *n_events)
{
    if (n_events != NULL)
        *n_events = G_N_ELEMENTS(events);

    return event_fields();
}

/* ── What a pod can do ───────────────────────────────────────────── */

/*
 * The actions, as podomation parameter metadata.
 *
 * One flat table rather than a list per action, because podomation asks
 * for the parameters of one handler at a time and the natural shape is
 * "everything, filtered": the alternative is a table per action and a
 * switch to pick between them, which is the same information written
 * twice.
 */
typedef struct {
    const gchar               *name;
    const gchar               *summary;
    const PodHandlerParamInfo *params;
    guint                      n_params;
} Action;

static const PodHandlerParamInfo message_agent_params[] = {
    { "agent", "string", "Who to tell", TRUE },
    { "body", "string", "What to say", TRUE },
    { "priority", "string", "low, normal, high or urgent", FALSE }
};

static const PodHandlerParamInfo delegate_params[] = {
    { "agent", "string", "Who should do it", TRUE },
    { "prompt", "string", "What to ask for", TRUE }
};

static const PodHandlerParamInfo agent_params[] = {
    { "agent", "string", "Which agent", TRUE }
};

static const PodHandlerParamInfo exec_params[] = {
    { "agent", "string", "Whose computer", TRUE },
    { "command", "string",
      "The command. Not a shell line: redirects and pipes arrive as "
      "literal text, so wrap it in `bash -c` when you want shell "
      "behaviour", TRUE },
    { "timeout", "integer", "Seconds before giving up", FALSE }
};

static const PodHandlerParamInfo notify_params[] = {
    { "title", "string", "The line a lock screen shows", TRUE },
    { "body", "string", "The rest", FALSE },
    { "agent", "string", "Which agent it is about, if any", FALSE }
};

static const PodHandlerParamInfo routine_params[] = {
    { "routine", "string", "Which routine", TRUE }
};

/*
 * The same five fields `clawtilla_memory_add` offers an agent, because a
 * memory an automation files and a memory an agent writes end up in one
 * listing and are sorted and searched by the same columns.  Declaring
 * three of them left a pod able to say what kind of thing it had noticed
 * and not how much it mattered, so everything a pod recorded arrived at
 * `normal` -- which is the level a listing sorted by importance shows
 * nothing at.
 */
static const PodHandlerParamInfo memory_params[] = {
    { "agent", "string", "Whose memory", TRUE },
    { "content", "string", "What to remember", TRUE },
    { "category", "string", "general, decision, fact, learning, ...", FALSE },
    { "summary", "string", "One line, for listings", FALSE },
    { "importance", "string", "low, normal, high or critical", FALSE },
    { "tags", "string", "Comma-separated, for narrowing a search", FALSE }
};

static const PodHandlerParamInfo room_params[] = {
    { "room", "string", "Which room", TRUE },
    { "body", "string", "What to say", TRUE }
};

static const Action actions[] = {
    { "message_agent", "Queue a message to an agent",
      message_agent_params, G_N_ELEMENTS(message_agent_params) },
    { "post_room", "Say something to every member of a room",
      room_params, G_N_ELEMENTS(room_params) },
    { "delegate", "Hand an agent a task; returns its id at once",
      delegate_params, G_N_ELEMENTS(delegate_params) },
    { "start_agent", "Start an agent",
      agent_params, G_N_ELEMENTS(agent_params) },
    { "stop_agent", "Stop an agent",
      agent_params, G_N_ELEMENTS(agent_params) },
    { "restart_agent", "Stop an agent and start it again",
      agent_params, G_N_ELEMENTS(agent_params) },
    { "computer_exec", "Run a command on an agent's computer",
      exec_params, G_N_ELEMENTS(exec_params) },
    { "notify", "Tell the operator something",
      notify_params, G_N_ELEMENTS(notify_params) },
    { "run_routine", "Run a routine now",
      routine_params, G_N_ELEMENTS(routine_params) },
    { "memory_add", "Write something into an agent's memory",
      memory_params, G_N_ELEMENTS(memory_params) }
};

/*
 * The actions, in podomation's own shape.  Built once from `actions`,
 * for the reason event_fields() gives above: a second list written out
 * by hand drifts from the table beside it.
 *
 * It used to return `message_agent_params` -- one action's three
 * parameters, under a function called `actions` and a doc comment
 * promising every action.  Nothing outside the module has ever called
 * it, which is the only reason a public getter could name the wrong
 * table for as long as it has.
 *
 * `PodHandlerParamInfo` carries one flat row, so the parameters cannot
 * be nested inside it: the signature is rendered into the description
 * instead, which is what keeps "with what each takes" true of what comes
 * back.  A caller wanting them as data asks
 * pod_event_handler_get_handler_params(), which is the interface method
 * that exists for exactly that.  `required` stays FALSE throughout --
 * it is a property of a parameter, and an action is not one.
 */
static const PodHandlerParamInfo *
action_fields(void)
{
    static PodHandlerParamInfo fields[G_N_ELEMENTS(actions)];
    static gsize built = 0;

    if (g_once_init_enter(&built)) {
        gsize i;

        for (i = 0; i < G_N_ELEMENTS(actions); i++) {
            GString *described = g_string_new(actions[i].summary);
            guint p;

            g_string_append(described, actions[i].n_params > 0
                                       ? " -- takes " : " -- takes nothing");

            for (p = 0; p < actions[i].n_params; p++)
                g_string_append_printf(described, "%s%s%s",
                                       p > 0 ? ", " : "",
                                       actions[i].params[p].name,
                                       actions[i].params[p].required
                                           ? "" : " (optional)");

            fields[i].name = actions[i].name;
            fields[i].type_name = "action";
            fields[i].description = g_string_free(described, FALSE);
            fields[i].required = FALSE;
        }

        g_once_init_leave(&built, 1);
    }

    return fields;
}

const PodHandlerParamInfo *
clawt_pod_module_actions(guint *n_actions)
{
    if (n_actions != NULL)
        *n_actions = G_N_ELEMENTS(actions);

    return action_fields();
}

static const Action *
find_action(const gchar *name)
{
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(actions); i++) {
        if (g_strcmp0(actions[i].name, name) == 0)
            return &actions[i];
    }

    return NULL;
}

/* ── The module ──────────────────────────────────────────────────── */

struct _ClawtPodModule {
    PodModule parent_instance;

    ClawtEventBus      *bus;          /* owned */
    gulong              bus_handler;

    ClawtPodActionFunc  action;
    gpointer            action_data;

    GStrv               agents;       /* NULL means all of them */
    gboolean            running;
    gboolean            immediate;    /* see set_immediate() */

    GMainContext       *context;      /* owned; NULL when started without one */
    GQueue              waiting;      /* PendingEvent*, oldest first */
    GSource            *delivery;     /* owned while events wait */
};

/* An event a pod has yet to be given. */
typedef struct {
    const gchar *name;      /* from events[], never freed */
    GVariant    *payload;   /* owned */
} PendingEvent;

static void
pending_event_free(gpointer data)
{
    PendingEvent *pending = data;

    g_variant_unref(pending->payload);
    g_free(pending);
}

static void
forget_waiting(ClawtPodModule *self)
{
    g_queue_clear_full(&self->waiting, pending_event_free);

    if (self->delivery != NULL) {
        g_source_destroy(self->delivery);
        g_clear_pointer(&self->delivery, g_source_unref);
    }
}

static void event_source_iface_init(PodEventSourceInterface *iface);
static void event_handler_iface_init(PodEventHandlerInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(
    ClawtPodModule, clawt_pod_module, POD_TYPE_MODULE,
    G_IMPLEMENT_INTERFACE(POD_TYPE_EVENT_SOURCE, event_source_iface_init)
    G_IMPLEMENT_INTERFACE(POD_TYPE_EVENT_HANDLER, event_handler_iface_init))

gboolean
clawt_pod_module_covers(ClawtPodModule *self, const gchar *agent_id)
{
    guint i;

    g_return_val_if_fail(CLAWT_IS_POD_MODULE(self), FALSE);

    if (self->agents == NULL || self->agents[0] == NULL)
        return TRUE;

    /*
     * An event with no agent reaches everybody.  There is nothing to
     * filter it against, and dropping it would silently lose every
     * fleet-level hook -- daemon.reloaded, a routine that failed before
     * it had an agent -- from a scoped pod.
     */
    if (agent_id == NULL)
        return TRUE;

    for (i = 0; self->agents[i] != NULL; i++) {
        if (g_strcmp0(self->agents[i], agent_id) == 0)
            return TRUE;
    }

    return FALSE;
}

void
clawt_pod_module_set_agents(ClawtPodModule *self, const gchar *const *agents)
{
    g_return_if_fail(CLAWT_IS_POD_MODULE(self));

    g_clear_pointer(&self->agents, g_strfreev);

    if (agents != NULL && agents[0] != NULL)
        self->agents = g_strdupv((GStrv)agents);
}

/*
 * Which agent an event is about.
 *
 * The subject for the agent.* kinds, and a detail for the rest -- a
 * `message` is about a room and names its sender, and a pod scoped to
 * one agent wants that agent's messages rather than every room it
 * happens to be in.
 */
static const gchar *
event_agent(ClawtEvent *event)
{
    const gchar *kind = clawt_event_get_kind(event);

    if (g_str_has_prefix(kind, "agent."))
        return clawt_event_get_subject(event);

    if (g_strcmp0(kind, "message") == 0)
        return clawt_event_get_detail(event, "from");

    return clawt_event_get_detail(event, "agent");
}

/*
 * One event, from the loop.
 *
 * One per dispatch and not the queue in one go: an action publishes
 * events of its own, and a pod that answers one with another would hold
 * the loop for ever.
 */
static gboolean
deliver_one(gpointer data)
{
    ClawtPodModule *self = data;
    PendingEvent *pending = g_queue_pop_head(&self->waiting);

    if (pending != NULL) {
        g_signal_emit_by_name(self, "event-fired", pending->name,
                              pending->payload);
        pending_event_free(pending);
    }

    if (!g_queue_is_empty(&self->waiting))
        return G_SOURCE_CONTINUE;

    /* Stopped while the pod was acting: the source is gone already. */
    if (self->delivery == g_main_current_source())
        g_clear_pointer(&self->delivery, g_source_unref);

    return G_SOURCE_REMOVE;
}

/*
 * Gives @payload to the pod's bindings, from the loop rather than from
 * inside the publish.
 *
 * A pod's handler can act on the fleet, and another module's handler
 * runs under a nested loop until it answers.  Emitted from
 * clawt_event_bus_publish() both happened in the middle of whatever had
 * published the event: an agent restarted by a pod while its own state
 * change was still being made, and unrelated requests served before that
 * change was finished (#999).
 */
static void
fire(ClawtPodModule *self, const gchar *name, GVariant *payload)
{
    PendingEvent *pending;

    if (self->context == NULL || self->immediate) {
        g_signal_emit_by_name(self, "event-fired", name, payload);
        return;
    }

    pending = g_new0(PendingEvent, 1);
    pending->name = name;
    pending->payload = g_variant_ref(payload);
    g_queue_push_tail(&self->waiting, pending);

    if (self->delivery != NULL)
        return;

    self->delivery = g_idle_source_new();
    g_source_set_priority(self->delivery, G_PRIORITY_DEFAULT);
    g_source_set_callback(self->delivery, deliver_one, g_object_ref(self),
                          g_object_unref);
    g_source_attach(self->delivery, self->context);
}

/*
 * The name a pod knows @event by, or NULL for one it is not shown.
 *
 * Only the documented kinds.  A pod that could bind to anything the
 * daemon ever published would break the day an internal event was
 * renamed, and nothing would have told anybody it was load-bearing.
 */
static const gchar *
pod_name_of(ClawtEvent *event)
{
    const gchar *kind = clawt_event_get_kind(event);
    gsize i;

    /* Nor a rehearsal: an automation acts on what it is shown (#148). */
    if (clawt_event_is_rehearsal(event))
        return NULL;

    for (i = 0; i < G_N_ELEMENTS(events); i++) {
        if (g_strcmp0(events[i].bus_kind, kind) == 0)
            return events[i].pod_name;
    }

    return NULL;
}

gboolean
clawt_pod_module_hears(ClawtEvent *event)
{
    g_return_val_if_fail(event != NULL, FALSE);

    return pod_name_of(event) != NULL;
}

void
clawt_pod_module_set_immediate(ClawtPodModule *self)
{
    g_return_if_fail(CLAWT_IS_POD_MODULE(self));

    self->immediate = TRUE;
}

static void
on_bus_event(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
    ClawtPodModule *self = user_data;
    g_autoptr(GVariantBuilder) builder = NULL;
    const gchar *kind = pod_name_of(event);
    const gchar *subject;

    (void)bus;

    if (!self->running || kind == NULL)
        return;

    if (!clawt_pod_module_covers(self, event_agent(event)))
        return;

    builder = g_variant_builder_new(G_VARIANT_TYPE("a{sv}"));
    subject = clawt_event_get_subject(event);

    if (subject != NULL)
        g_variant_builder_add(builder, "{sv}", "subject",
                              clawt_variant_new_string_lossy(subject));

    if (event_agent(event) != NULL)
        g_variant_builder_add(builder, "{sv}", "agent",
                              clawt_variant_new_string_lossy(event_agent(event)));

    g_variant_builder_add(builder, "{sv}", "timestamp",
                          g_variant_new_int64(
                              clawt_event_get_timestamp(event)));

    /*
     * The details go across as they are, keyed the same way the daemon
     * set them.  One flat list rather than a set per kind, because a
     * detail means the same thing whichever event carries it and a table
     * per kind would be a third copy of what the event already holds.
     *
     * It is still a *list*, which is the trap: a detail the daemon adds
     * later reaches a pod only when it is added here, and nothing warns.
     * Three had gone missing that way and been written down as a
     * limitation rather than fixed -- `peer` and `room`, which
     * agent.typing has carried since the daemon started saying who a turn
     * is for, and `id`, which the router puts on every message.  So a pod
     * could not tell an agent busy on your question from one busy on a
     * peer's, and could not deduplicate the events a subscriber is
     * replayed on connect, which is the one thing `id` exists for.
     *
     * Every key published on a forwarded kind, by where it comes from:
     * `state` and `detail` from agent.state, `typing`, `peer` and `room`
     * from agent.typing, `id`, `from`, `to`, `body` and `task` from
     * message.  `error` and `path` belong to image.finished, which is
     * not forwarded today -- they cost nothing and are ready if it ever
     * is.  Then the failure events: `reason`, `provider`, `model`,
     * `primary_provider`, `primary_model`, `reset_at`, `retry_at`,
     * `context_lost` and `message` from agent.failover; `wait` from
     * wait.changed; `decision`, `how`, `answer` and `via` from
     * decision.settled; `kind`, `team`, `routine`, `recipient` and
     * `occurrences` from incident.opened; `delivery` and `max_pending`
     * from trigger.dropped; `waiting_on` and `question` from a
     * task.changed whose task waits on somebody; `base` from
     * integration.health; `signal`, `since`, `child` and `nudge_sent`
     * from task.stuck; `failures` from routine.turned_off.
     */
    {
        static const gchar *const carried[] = {
            "state", "detail", "typing", "peer", "room",
            "id", "from", "to", "body", "task",
            "error", "path",
            "reason", "provider", "model", "primary_provider",
            "primary_model", "reset_at", "retry_at", "context_lost",
            "message", "wait", "decision", "how", "answer", "via",
            "kind", "team", "routine", "recipient", "occurrences",
            "delivery", "max_pending", "waiting_on", "question", "base",
            "signal", "since", "child", "nudge_sent",
            "failures",
            NULL
        };
        gsize k;

        for (k = 0; carried[k] != NULL; k++) {
            const gchar *value = clawt_event_get_detail(event, carried[k]);

            if (value != NULL)
                g_variant_builder_add(builder, "{sv}", carried[k],
                                      clawt_variant_new_string_lossy(value));
        }
    }

    /*
     * Emitted on the interface's own signal, which is what podomation's
     * bindings listen to.  The payload is floating, and g_signal_emit
     * does not sink it, so the reference is taken and released here
     * rather than leaked once per event -- which for a busy fleet is a
     * leak per message.
     */
    {
        g_autoptr(GVariant) payload =
            g_variant_ref_sink(g_variant_builder_end(builder));

        fire(self, kind, payload);
    }
}

/* ── PodEventSource ──────────────────────────────────────────────── */

static gboolean
clawt_pod_source_start(PodEventSource *source, GMainContext *context,
                       GError **error)
{
    ClawtPodModule *self = CLAWT_POD_MODULE(source);

    if (self->bus == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
                            "this Clawtilla module has no daemon behind it");
        return FALSE;
    }

    if (self->bus_handler == 0)
        self->bus_handler = g_signal_connect(self->bus, "event",
                                             G_CALLBACK(on_bus_event), self);

    if (context != self->context) {
        forget_waiting(self);
        g_clear_pointer(&self->context, g_main_context_unref);

        if (context != NULL)
            self->context = g_main_context_ref(context);
    }

    self->running = TRUE;

    return TRUE;
}

static void
clawt_pod_source_stop(PodEventSource *source)
{
    ClawtPodModule *self = CLAWT_POD_MODULE(source);

    self->running = FALSE;
    forget_waiting(self);
}

static PodEventKind
clawt_pod_source_get_event_kind(PodEventSource *source)
{
    (void)source;

    return POD_EVENT_KIND_CUSTOM;
}

static const gchar *const *
clawt_pod_source_get_supported_events(PodEventSource *source)
{
    static const gchar *names[G_N_ELEMENTS(events) + 1];
    static gsize built = 0;

    (void)source;

    if (g_once_init_enter(&built)) {
        gsize i;

        for (i = 0; i < G_N_ELEMENTS(events); i++)
            names[i] = events[i].pod_name;

        names[G_N_ELEMENTS(events)] = NULL;
        g_once_init_leave(&built, 1);
    }

    return names;
}

static const PodEventDataFieldInfo *
clawt_pod_source_get_event_data_fields(PodEventSource *source,
                                       const gchar    *event_name,
                                       guint          *n_fields)
{
    gsize i;

    (void)source;

    for (i = 0; i < G_N_ELEMENTS(events); i++) {
        if (g_strcmp0(events[i].pod_name, event_name) != 0)
            continue;

        if (n_fields != NULL)
            *n_fields = 1;

        return &event_fields()[i];
    }

    if (n_fields != NULL)
        *n_fields = 0;

    return NULL;
}

static void
event_source_iface_init(PodEventSourceInterface *iface)
{
    iface->start = clawt_pod_source_start;
    iface->stop = clawt_pod_source_stop;
    iface->get_event_kind = clawt_pod_source_get_event_kind;
    iface->get_supported_events = clawt_pod_source_get_supported_events;
    iface->get_event_data_fields = clawt_pod_source_get_event_data_fields;
}

/* ── PodEventHandler ─────────────────────────────────────────────── */

/*
 * A GVariant of parameters, as a string table.
 *
 * podomation hands a handler its arguments as a *tuple*, in the order
 * the module declared them -- `notify(title: "x")` and `notify("x")`
 * both arrive as `('x', '', '')`, padded to the declared length. Reading
 * it as the `a{sv}` the name suggests produced an empty table, so every
 * action failed with "a notification needs a title" while the pod, the
 * binding and the dispatch were all correct.
 *
 * Both shapes are accepted, because a dictionary is what the type
 * signature would lead anybody to expect and there is no reason for a
 * future podomation that sends one to break this.
 *
 * Everything is flattened to a string, which keeps the action callback
 * free of GVariant and therefore testable without one.
 */
static GHashTable *
params_to_hash(GVariant *params, const Action *action)
{
    GHashTable *out = g_hash_table_new_full(g_str_hash, g_str_equal,
                                            g_free, g_free);
    GVariantIter iter;
    const gchar *key;
    GVariant *value;
    gsize i;

    if (params == NULL)
        return out;

    if (g_variant_is_of_type(params, G_VARIANT_TYPE("a{sv}"))) {
        g_variant_iter_init(&iter, params);

        while (g_variant_iter_next(&iter, "{&sv}", &key, &value)) {
            if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING))
                g_hash_table_insert(out, g_strdup(key),
                                    g_variant_dup_string(value, NULL));
            else
                g_hash_table_insert(out, g_strdup(key),
                                    g_variant_print(value, FALSE));

            g_variant_unref(value);
        }

        return out;
    }

    if (!g_variant_is_of_type(params, G_VARIANT_TYPE_TUPLE) ||
        action == NULL)
        return out;

    for (i = 0; i < g_variant_n_children(params) && i < action->n_params;
         i++) {
        g_autoptr(GVariant) child = g_variant_get_child_value(params, i);
        g_autofree gchar *text = NULL;

        if (g_variant_is_of_type(child, G_VARIANT_TYPE_STRING))
            text = g_variant_dup_string(child, NULL);
        else
            text = g_variant_print(child, FALSE);

        /*
         * The padding is empty strings, and an empty string is not the
         * same as a value: `notify(title: "x")` must leave `body` unset
         * rather than set to "", or a backend that renders an empty body
         * shows a notification with nothing in it.
         */
        if (text == NULL || *text == '\0')
            continue;

        g_hash_table_insert(out, g_strdup(action->params[i].name),
                            g_steal_pointer(&text));
    }

    return out;
}

static GVariant *
hash_to_variant(GHashTable *values)
{
    g_autoptr(GVariantBuilder) builder =
        g_variant_builder_new(G_VARIANT_TYPE("a{sv}"));
    GHashTableIter iter;
    gpointer key;
    gpointer value;

    if (values != NULL) {
        g_hash_table_iter_init(&iter, values);

        while (g_hash_table_iter_next(&iter, &key, &value))
            g_variant_builder_add(builder, "{sv}", (const gchar *)key,
                                  clawt_variant_new_string_lossy(value));
    }

    return g_variant_builder_end(builder);
}

static gboolean
clawt_pod_handle_event(PodEventHandler *handler, const gchar *event_name,
                       GVariant *event_data, GVariant *params,
                       GVariant **result)
{
    ClawtPodModule *self = CLAWT_POD_MODULE(handler);
    g_autoptr(GHashTable) arguments = NULL;
    g_autoptr(GHashTable) produced = NULL;
    g_autoptr(GError) error = NULL;
    const Action *action;
    const gchar *agent;

    (void)event_data;

    action = find_action(event_name);

    if (action == NULL) {
        g_warning("Clawtilla: there is no action called '%s'", event_name);
        return FALSE;
    }

    if (self->action == NULL) {
        g_warning("Clawtilla: this module has no daemon behind it, so "
                  "'%s' does nothing", event_name);
        return FALSE;
    }

    arguments = params_to_hash(params, action);
    agent = g_hash_table_lookup(arguments, "agent");

    /*
     * The scope applies to actions as well as events.  A pod scoped to
     * one agent that could still stop another would be a per-agent
     * automation with fleet-wide reach, which is exactly what somebody
     * writing `Clawtilla.New("researcher")` is asking not to have.
     */
    if (!clawt_pod_module_covers(self, agent)) {
        g_warning("Clawtilla: this pod is scoped to particular agents and "
                  "'%s' is not one of them", agent != NULL ? agent : "");
        return FALSE;
    }

    /*
     * A direct room is one agent's conversation, so posting in it is
     * messaging that agent (VENTURE #906 item 9): `post_room` carries no
     * `agent`, and a pod scoped to scribe reached researcher, as the
     * operator, through dm:researcher:user while message_agent to it was
     * refused.  Each agent half of the room must be in scope.  A bare
     * agent id named as a room is refused by the daemon for every pod.
     */
    if (g_strcmp0(event_name, "post_room") == 0) {
        const gchar *room = g_hash_table_lookup(arguments, "room");

        if (room != NULL && g_str_has_prefix(room, "dm:")) {
            g_auto(GStrv) halves = g_strsplit(room + 3, ":", -1);
            guint i;

            for (i = 0; halves[i] != NULL; i++) {
                if (g_strcmp0(halves[i], "user") == 0 ||
                    clawt_pod_module_covers(self, halves[i]))
                    continue;

                g_warning("Clawtilla: this pod is scoped to particular "
                          "agents and the direct room '%s' is '%s''s, who "
                          "is not one of them", room, halves[i]);
                return FALSE;
            }
        }
    }

    if (!self->action(event_name, arguments, &produced, self->action_data,
                      &error)) {
        g_warning("Clawtilla: %s: %s", event_name,
                  error != NULL ? error->message : "it did not work");
        return FALSE;
    }

    if (result != NULL)
        *result = hash_to_variant(produced);

    return TRUE;
}

/*
 * Carries the action out here, on the engine's context, and answers
 * before returning.
 *
 * Without this podomation wraps handle_event() in a worker thread
 * whenever `handler_timeout_seconds` is set, and its default is 30 -- so
 * every action a pod took changed the daemon's agents, tasks and rooms
 * from a second thread while the loop was using them (#999).  The other
 * modules a pod can name keep that worker, and the timeout, because what
 * they do is wait on something outside.
 *
 * @callback is called directly: g_task_return would leave the answer to
 * a later iteration, and podomation runs a nested loop until it has one.
 */
static void
clawt_pod_handle_event_async(PodEventHandler *handler,
                             const gchar *event_name, GVariant *event_data,
                             GVariant *params, GCancellable *cancellable,
                             GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(GTask) task = g_task_new(handler, cancellable, NULL, NULL);
    GVariant *result = NULL;

    g_task_set_source_tag(task, clawt_pod_handle_event_async);
    g_task_set_check_cancellable(task, FALSE);

    if (clawt_pod_handle_event(handler, event_name, event_data, params,
                               &result))
        g_task_return_pointer(task,
                              result != NULL ? g_variant_ref_sink(result)
                                             : NULL,
                              (GDestroyNotify)g_variant_unref);
    else
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                                "%s did not work", event_name);

    if (callback != NULL)
        callback(G_OBJECT(handler), G_ASYNC_RESULT(task), user_data);
}

static const gchar *const *
clawt_pod_get_supported_handlers(PodEventHandler *handler)
{
    static const gchar *names[G_N_ELEMENTS(actions) + 1];
    static gsize built = 0;

    (void)handler;

    if (g_once_init_enter(&built)) {
        gsize i;

        for (i = 0; i < G_N_ELEMENTS(actions); i++)
            names[i] = actions[i].name;

        names[G_N_ELEMENTS(actions)] = NULL;
        g_once_init_leave(&built, 1);
    }

    return names;
}

static const PodHandlerParamInfo *
clawt_pod_get_handler_params(PodEventHandler *handler,
                             const gchar     *handler_name,
                             guint           *n_params)
{
    const Action *action;

    (void)handler;

    action = find_action(handler_name);

    if (action == NULL) {
        if (n_params != NULL)
            *n_params = 0;

        return NULL;
    }

    if (n_params != NULL)
        *n_params = action->n_params;

    return action->params;
}

static const PodHandlerReturnInfo return_fields[] = {
    { "ok", "boolean", "Whether it was done" },
    { "id", "string", "What was created, for the actions that create one" },
    { "detail", "string", "Anything worth saying about it" }
};

static const PodHandlerReturnInfo *
clawt_pod_get_handler_return_fields(PodEventHandler *handler,
                                    const gchar     *handler_name,
                                    guint           *n_fields)
{
    (void)handler;
    (void)handler_name;

    if (n_fields != NULL)
        *n_fields = G_N_ELEMENTS(return_fields);

    return return_fields;
}

static void
event_handler_iface_init(PodEventHandlerInterface *iface)
{
    iface->handle_event = clawt_pod_handle_event;
    iface->handle_event_async = clawt_pod_handle_event_async;
    iface->get_supported_handlers = clawt_pod_get_supported_handlers;
    iface->get_handler_params = clawt_pod_get_handler_params;
    iface->get_handler_return_fields = clawt_pod_get_handler_return_fields;
}

/* ── PodModule ───────────────────────────────────────────────────── */

/*
 * There is nothing to set up.
 *
 * The base class refuses by default, which is right for a module that
 * has to open something -- and wrong here, where the daemon is already
 * running and the bus is already connected. Without this, every pod
 * loaded and then failed to activate, with one line in the log and no
 * events ever delivered.
 */
static gboolean
clawt_pod_module_activate(PodModule *module)
{
    (void)module;

    return TRUE;
}

static void
clawt_pod_module_deactivate(PodModule *module)
{
    ClawtPodModule *self = CLAWT_POD_MODULE(module);

    self->running = FALSE;
    forget_waiting(self);
}

static const gchar *
clawt_pod_module_get_name(PodModule *module)
{
    (void)module;

    return "clawtilla";
}

static const gchar *
clawt_pod_module_get_description(PodModule *module)
{
    (void)module;

    return "React to what a fleet of agents does, and act on it.";
}

static const PodConstructorParamInfo constructor_params[] = {
    { "agents", "string",
      "Agent ids this pod is scoped to. With none, every agent -- and "
      "the scope applies both ways, so a pod named for one agent neither "
      "hears about the others nor can act on them.",
      FALSE }
};

static const PodConstructorParamInfo *
clawt_pod_module_get_constructor_params(PodModule *module, guint *n_params)
{
    (void)module;

    if (n_params != NULL)
        *n_params = G_N_ELEMENTS(constructor_params);

    return constructor_params;
}

/*
 * podomation asks the registered module for one instance per pod, so
 * this is where the scope is applied: the constructor's arguments are
 * the agent ids, and the bus and the callback come from the template.
 */
static PodModule *
clawt_pod_module_create_instance(PodModule   *module,
                                 const gchar *constructor_name,
                                 GPtrArray   *constructor_args)
{
    ClawtPodModule *template = CLAWT_POD_MODULE(module);
    ClawtPodModule *instance = g_object_new(CLAWT_TYPE_POD_MODULE, NULL);
    guint i;

    (void)constructor_name;

    instance->bus = (template->bus != NULL)
        ? g_object_ref(template->bus) : NULL;
    instance->action = template->action;
    instance->action_data = template->action_data;
    instance->immediate = template->immediate;

    if (constructor_args != NULL && constructor_args->len > 0) {
        g_autoptr(GPtrArray) ids = g_ptr_array_new();

        for (i = 0; i < constructor_args->len; i++) {
            const gchar *id = g_ptr_array_index(constructor_args, i);

            if (id != NULL && *id != '\0')
                g_ptr_array_add(ids, g_strdup(id));
        }

        g_ptr_array_add(ids, NULL);
        instance->agents =
            (GStrv)g_ptr_array_free(g_steal_pointer(&ids), FALSE);
    }

    return POD_MODULE(instance);
}

/*
 * Built once from `events` and `actions`, for the reason event_fields()
 * gives above: a list written out by hand drifts from the table beside
 * it.  Section headers are podomation's own convention, and the CLI
 * prints this string verbatim -- `podomation help-module clawtilla` is
 * the one command somebody runs to find out what this module offers, and
 * what it printed before named no event and no action at all.
 *
 * It also spelled the constructor `Clawtilla.New("researcher")`, which is
 * PascalCase and dot notation and parses as neither: `expected '->', got
 * '.'`.  That sat three lines above the paragraph explaining that a dot
 * cannot be parsed.  The EXAMPLES block below is the text that comes back
 * `Configuration is valid.` from podomation's own validator.
 */
static const gchar *
clawt_pod_module_get_help(PodModule *module)
{
    static gchar *help = NULL;
    static gsize built = 0;

    (void)module;

    if (g_once_init_enter(&built)) {
        GString *text;
        gsize i;

        text = g_string_new(
            "clawtilla -- react to a fleet of agents, and act on it.\n"
            "\n"
            "CONSTRUCTOR\n"
            "  Scope comes from the constructor and applies both ways: a\n"
            "  pod scoped to one agent neither hears about the others nor\n"
            "  can act on them.\n"
            "\n"
            "  pod fleet = clawtilla->new();                       every agent\n"
            "  pod one   = clawtilla->new(\"researcher\");           one agent\n"
            "  pod some  = clawtilla->new(\"researcher\", \"scribe\"); a group\n"
            "\n"
            "EVENTS (source)\n"
            "  Every event carries `agent`, `subject` and `timestamp`,\n"
            "  plus whatever its own kind names below.\n"
            "\n");

        for (i = 0; i < G_N_ELEMENTS(events); i++)
            g_string_append_printf(text, "  %-24s %s\n",
                                   events[i].pod_name,
                                   events[i].description);

        g_string_append(text,
            "\n"
            "HANDLERS\n"
            "  Named parameters.  Every action returns `ok`, and `id` for\n"
            "  the ones that create something.\n"
            "\n");

        for (i = 0; i < G_N_ELEMENTS(actions); i++) {
            guint p;

            g_string_append_printf(text, "  %-16s %s\n",
                                   actions[i].name, actions[i].summary);

            for (p = 0; p < actions[i].n_params; p++)
                g_string_append_printf(text, "    %s (%s%s): %s\n",
                                       actions[i].params[p].name,
                                       actions[i].params[p].type_name,
                                       actions[i].params[p].required
                                           ? "" : ", optional",
                                       actions[i].params[p].description);
        }

        g_string_append(text,
            "\n"
            "EXAMPLES\n"
            "  # Restart an agent that fell over, and say so.\n"
            "  pod researcher = clawtilla->new(\"researcher\");\n"
            "\n"
            "  researcher->on_agent_state where event->state == \"error\" =>\n"
            "      clawtilla->restart_agent(agent: \"researcher\");\n"
            "\n"
            "  researcher->on_agent_state where event->state == \"error\" =>\n"
            "      clawtilla->notify(title: \"the researcher fell over\");\n"
            "\n"
            "NOTES\n"
            "  An event name cannot carry a dot -- podomation's lexer\n"
            "  stops at one -- so it is on_agent_state rather than\n"
            "  agent.state, and every event here is named on_something.\n"
            "\n"
            "  `computer_exec` takes a command and not a shell line, so a\n"
            "  redirect arrives as literal text and the command reports\n"
            "  success having done nothing.  Wrap it in `bash -c`.\n");

        help = g_string_free(text, FALSE);
        g_once_init_leave(&built, 1);
    }

    return help;
}

static void
clawt_pod_module_finalize(GObject *object)
{
    ClawtPodModule *self = CLAWT_POD_MODULE(object);

    if (self->bus != NULL && self->bus_handler != 0)
        g_signal_handler_disconnect(self->bus, self->bus_handler);

    forget_waiting(self);
    g_clear_pointer(&self->context, g_main_context_unref);
    g_clear_object(&self->bus);
    g_clear_pointer(&self->agents, g_strfreev);

    G_OBJECT_CLASS(clawt_pod_module_parent_class)->finalize(object);
}

static void
clawt_pod_module_class_init(ClawtPodModuleClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    PodModuleClass *module_class = POD_MODULE_CLASS(klass);

    object_class->finalize = clawt_pod_module_finalize;

    module_class->activate = clawt_pod_module_activate;
    module_class->deactivate = clawt_pod_module_deactivate;
    module_class->get_name = clawt_pod_module_get_name;
    module_class->get_description = clawt_pod_module_get_description;
    module_class->get_help = clawt_pod_module_get_help;
    module_class->create_instance = clawt_pod_module_create_instance;
    module_class->get_constructor_params =
        clawt_pod_module_get_constructor_params;
}

static void
clawt_pod_module_init(ClawtPodModule *self)
{
    g_queue_init(&self->waiting);
}

ClawtPodModule *
clawt_pod_module_new(ClawtEventBus      *bus,
                     ClawtPodActionFunc  action,
                     gpointer            user_data)
{
    ClawtPodModule *self = g_object_new(CLAWT_TYPE_POD_MODULE, NULL);

    self->bus = (bus != NULL) ? g_object_ref(bus) : NULL;
    self->action = action;
    self->action_data = user_data;

    return self;
}
