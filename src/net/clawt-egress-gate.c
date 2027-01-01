/*
 * clawt-egress-gate.c - The one way out of a gated agent's sandbox
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "net/clawt-egress-gate.h"
#include "clawt-net.h"
#include "clawt-descriptors.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>

/* How many refusals each agent keeps for the clients to show. */
#define RECENT_REFUSALS 20

/* A per-address connect timeout, before the next address is tried. */
#define CONNECT_TIMEOUT_SECONDS 10

/*
 * Connections in flight per agent.  A runaway loop opening tunnels is
 * answered with 503 here rather than by the daemon running out of file
 * descriptors for everybody.
 */
#define MAX_CONNECTIONS 256

/*
 * Name lookups running at once: per agent, and for the whole gate.  They
 * are synchronous calls on threads the gate owns, one thread to a place,
 * so a resolver that does not answer holds up none of the daemon's other
 * threads.  A lookup counts from when it starts until the resolver returns,
 * which can be long after its connection has gone.  An agent's first lookup
 * may take any free place; its further ones only while fewer than
 * LOOKUPS_SHARED are running, which keeps places for agents that have none.
 * Its last place is only for a name that has resolved for it before.
 */
#define LOOKUPS_PER_AGENT 4
#define LOOKUPS_PER_GATE  12
#define LOOKUPS_SHARED    6

/* How many names that have resolved are remembered for each agent. */
#define RESOLVED_NAMES 64

/* A plain answer's head longer than this is carried as it came. */
#define MAX_ANSWER_HEAD (64 * 1024)

/* ── Requests ────────────────────────────────────────────────────── */

void
clawt_egress_request_free(
	ClawtEgressRequest *request
){
	if (request == NULL)
		return;

	g_free(request->host);
	g_free(request->forward_head);
	g_free(request);
}

gssize
clawt_egress_find_head_end(
	const guint8 *data,
	gsize         length
){
	gsize i;

	for (i = 0; i + 3 < length; i++)
		if (data[i] == '\r' && data[i + 1] == '\n' &&
		    data[i + 2] == '\r' && data[i + 3] == '\n')
			return (gssize)(i + 4);

	return -1;
}

/*
 * A host as a proxy may be asked for it: an address literal, or a name
 * made of the characters names are made of.  Anything else -- a space,
 * a slash, a percent sign, an at sign -- is somebody trying to make the
 * resolver or the log say something it should not.
 */
static gboolean
valid_host(
	const gchar *host
){
	const gchar *p;
	gsize length;

	if (host == NULL || *host == '\0')
		return FALSE;

	if (g_hostname_is_ip_address(host))
		return TRUE;

	length = strlen(host);

	if (length > 253)
		return FALSE;

	for (p = host; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '-' && *p != '.' && *p != '_')
			return FALSE;

	return host[0] != '.' && host[0] != '-';
}

/*
 * host:port or [v6]:port, as a CONNECT target or a URL authority.  The
 * bracket form is the only one an IPv6 literal can take, because its
 * own colons cannot be told from the port's.
 */
static gboolean
split_authority(
	const gchar  *authority,
	guint16       default_port,
	gchar       **out_host,
	guint16      *out_port
){
	g_autofree gchar *host = NULL;
	const gchar *port_text = NULL;
	guint64 port = 0;

	if (authority[0] == '[') {
		const gchar *close = strchr(authority, ']');

		if (close == NULL)
			return FALSE;

		host = g_strndup(authority + 1, (gsize)(close - authority - 1));

		if (!g_hostname_is_ip_address(host) || strchr(host, ':') == NULL)
			return FALSE;

		if (close[1] == ':')
			port_text = close + 2;
		else if (close[1] != '\0')
			return FALSE;
	} else {
		const gchar *colon = strrchr(authority, ':');

		if (colon != NULL && strchr(authority, ':') != colon)
			return FALSE;

		if (colon != NULL) {
			host = g_strndup(authority, (gsize)(colon - authority));
			port_text = colon + 1;
		} else {
			host = g_strdup(authority);
		}
	}

	if (port_text != NULL) {
		if (!g_ascii_string_to_unsigned(port_text, 10, 1, 65535, &port,
		                                NULL))
			return FALSE;
	} else if (default_port != 0) {
		port = default_port;
	} else {
		return FALSE;
	}

	if (!valid_host(host))
		return FALSE;

	*out_host = g_steal_pointer(&host);
	*out_port = (guint16)port;
	return TRUE;
}

static gboolean
header_is_dropped(
	const gchar *line,
	gboolean     websocket
){
	static const gchar *const dropped[] = {
		"proxy-connection", "proxy-authorization", "connection",
		"keep-alive", "te", "trailer", "upgrade", NULL
	};
	const gchar *colon = strchr(line, ':');
	g_autofree gchar *name = NULL;
	guint i;

	if (colon == NULL)
		return TRUE;

	name = g_ascii_strdown(line, (gssize)(colon - line));
	g_strstrip(name);

	/* Hop-by-hop, and the whole of what a WebSocket asks for. */
	if (websocket && g_strcmp0(name, "upgrade") == 0)
		return FALSE;

	for (i = 0; dropped[i] != NULL; i++)
		if (g_strcmp0(name, dropped[i]) == 0)
			return TRUE;

	return FALSE;
}

ClawtEgressRequest *
clawt_egress_parse_request(
	const gchar  *head,
	gsize         length,
	GError      **error
){
	g_autoptr(ClawtEgressRequest) request = NULL;
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	g_auto(GStrv) words = NULL;
	const gchar *method;
	const gchar *target;
	gboolean websocket;

	g_return_val_if_fail(head != NULL, NULL);

	/* A NUL inside the head is not HTTP, and would truncate the parse. */
	if (memchr(head, '\0', length) != NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
		                    "the request contains a NUL byte");
		return NULL;
	}

	text = g_strndup(head, length);
	lines = g_strsplit(text, "\r\n", -1);

	if (lines[0] == NULL || *lines[0] == '\0') {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
		                    "the request has no request line");
		return NULL;
	}

	words = g_strsplit(lines[0], " ", -1);

	if (g_strv_length(words) != 3 || !g_str_has_prefix(words[2], "HTTP/1.")) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
		                    "the request line is not METHOD TARGET HTTP/1.x");
		return NULL;
	}

	method = words[0];
	target = words[1];

	request = g_new0(ClawtEgressRequest, 1);

	if (g_ascii_strcasecmp(method, "CONNECT") == 0) {
		if (!split_authority(target, 0, &request->host, &request->port)) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
			            "CONNECT needs host:port or [address]:port, not "
			            "'%s'", target);
			return NULL;
		}

		request->is_connect = TRUE;
		return g_steal_pointer(&request);
	}

	if (g_ascii_strncasecmp(target, "https://", 8) == 0 ||
	    g_ascii_strncasecmp(target, "wss://", 6) == 0) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
		                    "an https:// or wss:// URL goes through the gate as a "
		                    "CONNECT tunnel, not as a plain request");
		return NULL;
	}

	/*
	 * WebKit sends a plain WebSocket to its proxy as `GET ws://...`, not
	 * as the CONNECT the RFC asks for.  It is the same connection to the
	 * same judged address, so it is let through as one.
	 */
	websocket = g_ascii_strncasecmp(target, "ws://", 5) == 0;

	if (!websocket && g_ascii_strncasecmp(target, "http://", 7) != 0) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
		                    "this is clawtilla's egress gate, an HTTP proxy: "
		                    "send CONNECT host:port, or a request with an "
		                    "absolute http:// URL");
		return NULL;
	}

	{
		const gchar *authority = target + (websocket ? 5 : 7);
		const gchar *path = strchr(authority, '/');
		g_autofree gchar *host_part = NULL;
		GString *forward;
		gboolean upgrades = FALSE;
		guint i;

		host_part = (path != NULL)
		            ? g_strndup(authority, (gsize)(path - authority))
		            : g_strdup(authority);

		/*
		 * Userinfo in a URL is a credential and a classic way to make a
		 * log line lie about the host ("http://good.example@evil/").
		 */
		if (strchr(host_part, '@') != NULL ||
		    !split_authority(host_part, 80, &request->host,
		                     &request->port)) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
			            "'%s' does not name a host the gate can reach",
			            host_part);
			return NULL;
		}

		forward = g_string_new(NULL);
		g_string_append_printf(forward, "%s %s %s\r\n", method,
		                       path != NULL ? path : "/", words[2]);

		for (i = 1; lines[i] != NULL && *lines[i] != '\0'; i++) {
			if (header_is_dropped(lines[i], websocket))
				continue;

			if (websocket &&
			    g_ascii_strncasecmp(lines[i], "upgrade:", 8) == 0)
				upgrades = TRUE;

			g_string_append(forward, lines[i]);
			g_string_append(forward, "\r\n");
		}

		/* Without the header it is an ordinary request, and one only. */
		g_string_append(forward, upgrades
		                ? "Connection: Upgrade\r\n\r\n"
		                : "Connection: close\r\n\r\n");
		request->forward_head = g_string_free(forward, FALSE);
	}

	return g_steal_pointer(&request);
}

gchar *
clawt_egress_answer_head(
	const gchar *head,
	gsize        length
){
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	GString *out;
	guint i;

	g_return_val_if_fail(head != NULL, NULL);

	if (length < 12 || memchr(head, '\0', length) != NULL ||
	    strncmp(head, "HTTP/1.", 7) != 0 || head[8] != ' ' || head[9] == '1')
		return NULL;

	text = g_strndup(head, length);
	lines = g_strsplit(text, "\r\n", -1);

	out = g_string_new(lines[0]);
	g_string_append(out, "\r\nConnection: close\r\n");
	for (i = 1; lines[i] != NULL && *lines[i] != '\0'; i++) {
		if (g_ascii_strncasecmp(lines[i], "connection:", 11) == 0 ||
		    g_ascii_strncasecmp(lines[i], "keep-alive:", 11) == 0)
			continue;
		g_string_append(out, lines[i]);
		g_string_append(out, "\r\n");
	}
	g_string_append(out, "\r\n");

	return g_string_free(out, FALSE);
}

/* ── Refusals ────────────────────────────────────────────────────── */

ClawtEgressRefusal *
clawt_egress_refusal_copy(
	const ClawtEgressRefusal *refusal
){
	ClawtEgressRefusal *copy;

	g_return_val_if_fail(refusal != NULL, NULL);

	copy = g_new0(ClawtEgressRefusal, 1);
	copy->at = refusal->at;
	copy->host = g_strdup(refusal->host);
	copy->port = refusal->port;
	copy->address = g_strdup(refusal->address);
	copy->reason = g_strdup(refusal->reason);

	return copy;
}

void
clawt_egress_refusal_free(
	ClawtEgressRefusal *refusal
){
	if (refusal == NULL)
		return;

	g_free(refusal->host);
	g_free(refusal->address);
	g_free(refusal->reason);
	g_free(refusal);
}

G_DEFINE_BOXED_TYPE(ClawtEgressRefusal, clawt_egress_refusal,
                    clawt_egress_refusal_copy, clawt_egress_refusal_free)

/* ── The gate ────────────────────────────────────────────────────── */

typedef struct _Conn Conn;

/*
 * The lookups that are running.  Apart from the gate, and counted by
 * reference, because a lookup can outlast it.  Everything here is used on
 * the gate's context only.
 */
typedef struct {
	ClawtEgressGate *gate;      /* NULL once the gate is finalized */
	GAsyncQueue     *queue;     /* Lookup*; NULL with no threads */
	GHashTable      *by_agent;  /* agent id -> count */
	GHashTable      *in_flight; /* "agent/name" -> Lookup, not owned */
	guint            running;
} Lookups;

/*
 * One agent's socket, and what it has been refused.  Kept after the
 * socket closes, so a stopped agent's refusals are still there to read.
 */
typedef struct {
	ClawtEgressGate  *gate;            /* weak: the gate owns this */
	gchar            *agent_id;
	gchar            *path;
	GSocketService   *service;
	GQueue           *refusals;        /* ClawtEgressRefusal, newest first */
	guint             refused_today;
	gint              refused_day;     /* local day the count is for */
	guint             connections;

	/*
	 * A rehearsal's copy (VENTURE #148): the only hosts it may reach,
	 * by name -- its model provider's.  NULL for every other agent.
	 */
	gchar           **only_hosts;

	/*
	 * Names that have resolved for this agent, last used first; names
	 * only, never their addresses.  And when it last got a lookup
	 * started, as the gate's serial: 0 for never.
	 */
	GQueue            resolved;
	guint64           served;
} AgentGate;

struct _ClawtEgressGate {
	GObject               parent_instance;

	GMainContext         *context;
	gchar                *socket_dir;
	ClawtEgressAllowlist *allow;
	GHashTable           *agents;      /* agent id -> AgentGate */
	GCancellable         *cancellable;

	ClawtEgressDialFunc   dial;
	gpointer              dial_data;
	GDestroyNotify        dial_destroy;

	guint                 head_ms;     /* accept to tunnel, at most */
	guint                 idle_ms;     /* a tunnel with no bytes, at most */
	/* The same, once the client has finished sending. */
	guint                 ended_idle_ms;

	Lookups              *lookups;
	GQueue                waiting;     /* Conn*, for a place; oldest first */
	GQueue                resolving;   /* Conn*, with a lookup running */
	guint64               served;      /* lookups started, ever */
};

enum {
	SIGNAL_REFUSED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(ClawtEgressGate, clawt_egress_gate, G_TYPE_OBJECT)

static void
agent_gate_stop_service(
	AgentGate *agent
){
	if (agent->service == NULL)
		return;

	clawt_accept_stop(agent->service);
	g_socket_listener_close(G_SOCKET_LISTENER(agent->service));
	g_clear_object(&agent->service);

	if (agent->path != NULL)
		g_unlink(agent->path);
}

static void
agent_gate_free(
	gpointer data
){
	AgentGate *agent = data;

	agent_gate_stop_service(agent);
	g_free(agent->agent_id);
	g_free(agent->path);
	g_strfreev(agent->only_hosts);
	g_queue_clear_full(&agent->resolved, g_free);
	g_queue_free_full(agent->refusals,
	                  (GDestroyNotify)clawt_egress_refusal_free);
	g_free(agent);
}

static AgentGate *
agent_gate_get(
	ClawtEgressGate *self,
	const gchar     *agent_id
){
	AgentGate *agent = g_hash_table_lookup(self->agents, agent_id);

	if (agent != NULL)
		return agent;

	agent = g_new0(AgentGate, 1);
	agent->gate = self;
	agent->agent_id = g_strdup(agent_id);
	agent->refusals = g_queue_new();
	agent->refused_day = -1;
	g_hash_table_insert(self->agents, g_strdup(agent_id), agent);

	return agent;
}

/* The local calendar day, as one comparable number. */
static gint
today(void)
{
	g_autoptr(GDateTime) now = g_date_time_new_now_local();

	return g_date_time_get_year(now) * 1000 +
	       g_date_time_get_day_of_year(now);
}

static void lookup_run(gpointer data);
static void gate_drop_lookups(ClawtEgressGate *self);

/* Pushed once for each lookup thread that is to end. */
static gchar lookup_stop;

/*
 * One of the gate's lookup threads.  It holds its own reference on the
 * queue and touches nothing else of the gate's, so it may end after the
 * Lookups it served has gone.
 */
static gpointer
lookup_thread(
	gpointer data
){
	GAsyncQueue *queue = data;
	gpointer item;

	while ((item = g_async_queue_pop(queue)) != &lookup_stop)
		lookup_run(item);

	g_async_queue_unref(queue);

	return NULL;
}

/*
 * Starts all LOOKUPS_PER_GATE threads, or none: a @lookups left with no
 * queue answers no names.  Not a GThreadPool: an exclusive one whose n-th
 * thread cannot be started is freed under the threads that did start.
 */
static void
lookups_start(
	Lookups *lookups
){
	g_autoptr(GAsyncQueue) queue = g_async_queue_new();
	g_autoptr(GError) error = NULL;
	GThread *threads[LOOKUPS_PER_GATE];
	guint started;
	guint i;

	for (started = 0; started < LOOKUPS_PER_GATE; started++) {
		threads[started] = g_thread_try_new("egress-dns", lookup_thread,
		                                    g_async_queue_ref(queue),
		                                    &error);

		if (threads[started] == NULL) {
			g_async_queue_unref(queue);
			break;
		}
	}

	if (started < LOOKUPS_PER_GATE) {
		g_warning("egress: no threads for name lookups: %s",
		          error->message);

		for (i = 0; i < started; i++)
			g_async_queue_push(queue, &lookup_stop);

		/* Idle, with no lookup ever pushed: this waits on no resolver. */
		for (i = 0; i < started; i++)
			g_thread_join(threads[i]);

		return;
	}

	/* Never joined: one could still be inside the resolver. */
	for (i = 0; i < started; i++)
		g_thread_unref(threads[i]);

	lookups->queue = g_steal_pointer(&queue);
}

static void
lookups_clear(
	gpointer data
){
	Lookups *lookups = data;

	/*
	 * Nothing is queued: each lookup held a reference until it ended.  The
	 * threads are told to end and not waited for.
	 */
	if (lookups->queue != NULL) {
		guint i;

		for (i = 0; i < LOOKUPS_PER_GATE; i++)
			g_async_queue_push(lookups->queue, &lookup_stop);

		g_async_queue_unref(lookups->queue);
	}
	g_hash_table_unref(lookups->by_agent);
	g_hash_table_unref(lookups->in_flight);
}

static void
lookups_unref(
	Lookups *lookups
){
	g_rc_box_release_full(lookups, lookups_clear);
}

static void
clawt_egress_gate_dispose(
	GObject *object
){
	ClawtEgressGate *self = CLAWT_EGRESS_GATE(object);

	clawt_egress_gate_stop(self);

	G_OBJECT_CLASS(clawt_egress_gate_parent_class)->dispose(object);
}

static void
clawt_egress_gate_finalize(
	GObject *object
){
	ClawtEgressGate *self = CLAWT_EGRESS_GATE(object);

	if (self->lookups != NULL) {
		self->lookups->gate = NULL;
		g_clear_pointer(&self->lookups, lookups_unref);
	}

	g_clear_pointer(&self->agents, g_hash_table_unref);
	g_clear_pointer(&self->allow, clawt_egress_allowlist_unref);
	g_clear_pointer(&self->context, g_main_context_unref);
	g_clear_object(&self->cancellable);
	g_free(self->socket_dir);

	if (self->dial_destroy != NULL)
		self->dial_destroy(self->dial_data);

	G_OBJECT_CLASS(clawt_egress_gate_parent_class)->finalize(object);
}

static void
clawt_egress_gate_class_init(
	ClawtEgressGateClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = clawt_egress_gate_dispose;
	object_class->finalize = clawt_egress_gate_finalize;

	/**
	 * ClawtEgressGate::refused:
	 * @gate: the gate
	 * @agent_id: whose connection it was
	 * @refusal: what was refused and why
	 *
	 * Emitted for every connection the gate refuses.
	 */
	signals[SIGNAL_REFUSED] = g_signal_new(
		"refused", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
		NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING,
		CLAWT_TYPE_EGRESS_REFUSAL);
}

static void
clawt_egress_gate_init(
	ClawtEgressGate *self
){
	self->agents = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                     agent_gate_free);
	self->cancellable = g_cancellable_new();
	g_queue_init(&self->waiting);
	g_queue_init(&self->resolving);
	self->lookups = g_rc_box_new0(Lookups);
	self->lookups->gate = self;
	self->lookups->by_agent = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                                g_free, NULL);
	self->lookups->in_flight = g_hash_table_new(g_str_hash, g_str_equal);

	/* Started now; never more is pushed than there are threads. */
	lookups_start(self->lookups);
	self->head_ms = CLAWT_EGRESS_HEAD_DEADLINE_SECONDS * 1000u;
	self->idle_ms = CLAWT_EGRESS_TUNNEL_IDLE_SECONDS * 1000u;
	self->ended_idle_ms = CLAWT_EGRESS_CLIENT_ENDED_IDLE_SECONDS * 1000u;
}

void
clawt_egress_gate_set_deadlines(
	ClawtEgressGate *self,
	guint            head_ms,
	guint            idle_ms
){
	g_return_if_fail(CLAWT_IS_EGRESS_GATE(self));

	self->head_ms = head_ms;
	self->idle_ms = idle_ms;
}

void
clawt_egress_gate_set_client_ended_idle(
	ClawtEgressGate *self,
	guint            idle_ms
){
	g_return_if_fail(CLAWT_IS_EGRESS_GATE(self));

	self->ended_idle_ms = idle_ms;
}

ClawtEgressGate *
clawt_egress_gate_new(
	GMainContext *context,
	const gchar  *socket_dir
){
	ClawtEgressGate *self;

	g_return_val_if_fail(socket_dir != NULL, NULL);

	self = g_object_new(CLAWT_TYPE_EGRESS_GATE, NULL);
	self->socket_dir = g_strdup(socket_dir);

	/*
	 * Captured here, where the sockets will be attached, rather than
	 * asked for at each async call: dispatching a source does not push
	 * its context, so the thread-default inside a callback is whatever
	 * the dispatcher had -- for an embedded daemon, a loop nobody runs.
	 */
	self->context = (context != NULL)
	                ? g_main_context_ref(context)
	                : g_main_context_ref_thread_default();

	return self;
}

void
clawt_egress_gate_set_dial_func(
	ClawtEgressGate     *self,
	ClawtEgressDialFunc  dial,
	gpointer             user_data,
	GDestroyNotify       destroy
){
	g_return_if_fail(CLAWT_IS_EGRESS_GATE(self));

	if (self->dial_destroy != NULL)
		self->dial_destroy(self->dial_data);

	self->dial = dial;
	self->dial_data = user_data;
	self->dial_destroy = destroy;
}

void
clawt_egress_gate_set_allowlist(
	ClawtEgressGate      *self,
	ClawtEgressAllowlist *allow
){
	g_return_if_fail(CLAWT_IS_EGRESS_GATE(self));

	g_clear_pointer(&self->allow, clawt_egress_allowlist_unref);

	if (allow != NULL)
		self->allow = clawt_egress_allowlist_ref(allow);
}

ClawtEgressAllowlist *
clawt_egress_gate_get_allowlist(
	ClawtEgressGate *self
){
	g_return_val_if_fail(CLAWT_IS_EGRESS_GATE(self), NULL);

	return self->allow;
}

gchar *
clawt_egress_gate_socket_path(
	ClawtEgressGate *self,
	const gchar     *agent_id
){
	g_autofree gchar *name = NULL;

	g_return_val_if_fail(CLAWT_IS_EGRESS_GATE(self), NULL);
	g_return_val_if_fail(agent_id != NULL, NULL);

	name = g_strconcat(agent_id, ".sock", NULL);

	return g_build_filename(self->socket_dir, name, NULL);
}

void
clawt_egress_gate_record_refusal(
	ClawtEgressGate *self,
	const gchar     *agent_id,
	const gchar     *host,
	guint16          port,
	const gchar     *address,
	const gchar     *reason
){
	AgentGate *agent;
	ClawtEgressRefusal *refusal;
	gint day = today();

	g_return_if_fail(CLAWT_IS_EGRESS_GATE(self));
	g_return_if_fail(agent_id != NULL);

	agent = agent_gate_get(self, agent_id);

	if (agent->refused_day != day) {
		agent->refused_day = day;
		agent->refused_today = 0;
	}

	agent->refused_today++;

	refusal = g_new0(ClawtEgressRefusal, 1);
	refusal->at = g_get_real_time();
	refusal->host = g_strdup(host);
	refusal->port = port;
	refusal->address = g_strdup(address);
	refusal->reason = g_strdup(reason);

	g_queue_push_head(agent->refusals, refusal);

	while (g_queue_get_length(agent->refusals) > RECENT_REFUSALS)
		clawt_egress_refusal_free(g_queue_pop_tail(agent->refusals));

	g_signal_emit(self, signals[SIGNAL_REFUSED], 0, agent_id, refusal);
}

guint
clawt_egress_gate_refused_today(
	ClawtEgressGate *self,
	const gchar     *agent_id
){
	AgentGate *agent;

	g_return_val_if_fail(CLAWT_IS_EGRESS_GATE(self), 0);

	agent = (agent_id != NULL) ? g_hash_table_lookup(self->agents, agent_id)
	                           : NULL;

	if (agent == NULL || agent->refused_day != today())
		return 0;

	return agent->refused_today;
}

GPtrArray *
clawt_egress_gate_recent_refusals(
	ClawtEgressGate *self,
	const gchar     *agent_id
){
	GPtrArray *out;
	AgentGate *agent;
	GList *l;

	g_return_val_if_fail(CLAWT_IS_EGRESS_GATE(self), NULL);

	out = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_egress_refusal_free);
	agent = (agent_id != NULL) ? g_hash_table_lookup(self->agents, agent_id)
	                           : NULL;

	if (agent == NULL)
		return out;

	for (l = agent->refusals->head; l != NULL; l = l->next)
		g_ptr_array_add(out, clawt_egress_refusal_copy(l->data));

	return out;
}

/* ── One connection ──────────────────────────────────────────────── */

/*
 * One lookup on the gate's pool.  @conns belongs to the gate's context: the
 * connections of one agent waiting for this name, less those that have
 * given up.  The thread never reads it.
 */
typedef struct {
	Lookups      *lookups;
	GMainContext *context;
	GQueue        conns;       /* Conn* */
	gchar        *key;         /* its entry in lookups->in_flight */
	gchar        *agent_id;
	gchar        *host;
	GResolver    *resolver;
	GList        *found;
	GError       *error;
} Lookup;

struct _Conn {
	ClawtEgressGate    *gate;
	gchar              *agent_id;
	/* The lookup this connection waits for, once it has a place. */
	Lookup             *lookup;
	gboolean            waiting;     /* in the gate's waiting queue */
	GSocketConnection  *client;
	GCancellable       *cancellable;
	GByteArray         *buffer;
	gsize               head_length;
	ClawtEgressRequest *request;
	GPtrArray          *addresses;   /* GInetAddress, each one checked */
	guint               next;
	GSocketClient      *connector;
	GIOStream          *upstream;
	GInetAddress       *reached;     /* where the upstream socket went */
	gchar              *last_error;
	gboolean            counted;

	/*
	 * Bounds on a connection that holds one of its agent's
	 * MAX_CONNECTIONS slots and does nothing (VENTURE #906 item 11): a
	 * head that never ends, or a tunnel no byte crosses.  Two hundred
	 * and fifty-six of either answered 503 to the agent's own provider
	 * traffic until it restarted.
	 */
	GSource            *deadline;      /* until the tunnel is joined */
	GSource            *idle_check;    /* while it is */
	gint64              last_activity; /* monotonic, a byte either way */
	/*
	 * Set once the client has finished sending while the server has not:
	 * the shorter idle bound applies.  @client_eof is set once its end has
	 * been read, all it sent having been passed on.  @hangup watches for
	 * the client closing altogether, in a joined tunnel and while waiting
	 * for a lookup place.
	 */
	gboolean            client_ended;
	gboolean            client_eof;
	GSource            *hangup;
	guint               pumps;         /* directions still open */

	/*
	 * The answer to a plain request until its head is whole, NULL once it
	 * is: the rest is only carried.  And what is being written of it.
	 */
	GByteArray         *answer;
	GByteArray         *sending;
};

static void
conn_free(
	Conn *conn
){
	if (conn->counted) {
		AgentGate *agent = g_hash_table_lookup(conn->gate->agents,
		                                       conn->agent_id);

		if (agent != NULL && agent->connections > 0)
			agent->connections--;
	}

	if (conn->deadline != NULL) {
		g_source_destroy(conn->deadline);
		g_clear_pointer(&conn->deadline, g_source_unref);
	}

	if (conn->idle_check != NULL) {
		g_source_destroy(conn->idle_check);
		g_clear_pointer(&conn->idle_check, g_source_unref);
	}

	if (conn->hangup != NULL) {
		g_source_destroy(conn->hangup);
		g_clear_pointer(&conn->hangup, g_source_unref);
	}

	g_clear_object(&conn->upstream);
	g_clear_object(&conn->reached);
	g_clear_object(&conn->connector);
	g_clear_pointer(&conn->addresses, g_ptr_array_unref);
	g_clear_pointer(&conn->request, clawt_egress_request_free);
	g_clear_pointer(&conn->buffer, g_byte_array_unref);
	g_clear_pointer(&conn->answer, g_byte_array_unref);
	g_clear_pointer(&conn->sending, g_byte_array_unref);
	g_clear_object(&conn->cancellable);
	g_clear_object(&conn->client);
	g_object_unref(conn->gate);
	g_free(conn->agent_id);
	g_free(conn->last_error);
	g_free(conn);
}

/*
 * Every async call below names the gate's context by pushing it: the
 * *_async family attaches to whatever is thread-default, and inside a
 * callback that is not necessarily the context the callback came from.
 */
#define WITH_CONTEXT(gate, call) \
	G_STMT_START { \
		g_main_context_push_thread_default((gate)->context); \
		call; \
		g_main_context_pop_thread_default((gate)->context); \
	} G_STMT_END

static void
on_reply_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Conn *conn = user_data;

	g_output_stream_write_all_finish(G_OUTPUT_STREAM(source), result, NULL,
	                                 NULL);
	g_io_stream_close(G_IO_STREAM(conn->client), NULL, NULL);
	conn_free(conn);
}

/*
 * An answer that ends the connection.  The reason goes in the body and a
 * header, because the client is a CLI that will print one of them, and
 * "403" with nothing after it reads as the remote site refusing.
 */
static void
conn_answer(
	Conn        *conn,
	guint        status,
	const gchar *phrase,
	const gchar *reason
){
	g_autofree gchar *body = NULL;
	g_autofree gchar *flat = NULL;
	GOutputStream *out;
	gchar *reply;

	flat = g_strdup(reason != NULL ? reason : phrase);
	g_strdelimit(flat, "\r\n", ' ');

	body = g_strdup_printf("clawtilla egress gate: %s\n", flat);
	reply = g_strdup_printf("HTTP/1.1 %u %s\r\n"
	                        "Content-Type: text/plain; charset=utf-8\r\n"
	                        "X-Clawtilla-Egress: %s\r\n"
	                        "Content-Length: %" G_GSIZE_FORMAT "\r\n"
	                        "Connection: close\r\n\r\n%s",
	                        status, phrase, flat, strlen(body), body);

	out = g_io_stream_get_output_stream(G_IO_STREAM(conn->client));

	/* The reply is owned by the closure; freed when the write is done. */
	g_object_set_data_full(G_OBJECT(conn->client), "clawt-egress-reply",
	                       reply, g_free);

	WITH_CONTEXT(conn->gate,
		g_output_stream_write_all_async(out, reply, strlen(reply),
		                                G_PRIORITY_DEFAULT, NULL,
		                                on_reply_written, conn));
}

static void
conn_refuse(
	Conn        *conn,
	const gchar *address,
	const gchar *reason
){
	clawt_egress_gate_record_refusal(conn->gate, conn->agent_id,
	                                 conn->request->host,
	                                 conn->request->port, address, reason);
	conn_answer(conn, 403, "Forbidden", reason);
}

/*
 * One direction of a joined tunnel.  g_io_stream_splice_async() cannot
 * say when the last byte crossed, so the tunnel is pumped here: each
 * chunk read is written whole before the next read, and stamps the
 * connection's activity for the idle check.
 */
typedef struct {
	Conn          *conn;
	GInputStream  *in;
	GOutputStream *out;
	GIOStream     *out_stream;  /* whose write side ends with @in */
	guint8         buffer[16384];
} Pump;

static void pump_read(Pump *pump);
static void conn_client_ended(Conn *conn);
static void pump_answer(Pump *pump, gboolean ended);

/* Both directions done, or the tunnel cut: close both and free. */
static void
pump_done(
	Pump *pump
){
	Conn *conn = pump->conn;

	g_free(pump);

	if (--conn->pumps > 0) {
		/*
		 * The other direction may still be waiting on a peer that will
		 * never write again; it ends when that peer closes, the idle
		 * check fires, or the gate stops.
		 */
		return;
	}

	g_io_stream_close(G_IO_STREAM(conn->client), NULL, NULL);
	g_io_stream_close(conn->upstream, NULL, NULL);
	conn_free(conn);
}

/*
 * One direction has ended: pass the end on as a half-close where the
 * other side is a socket, so a client that shuts its write side still
 * reads the answer.
 */
static void
pump_half_close(
	Pump *pump
){
	if (G_IS_SOCKET_CONNECTION(pump->out_stream))
		g_socket_shutdown(g_socket_connection_get_socket(
			G_SOCKET_CONNECTION(pump->out_stream)), FALSE, TRUE, NULL);
	else
		g_output_stream_close(pump->out, NULL, NULL);
}

static void
on_pump_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Pump *pump = user_data;

	if (!g_output_stream_write_all_finish(G_OUTPUT_STREAM(source), result,
	                                      NULL, NULL)) {
		g_cancellable_cancel(pump->conn->cancellable);
		pump_done(pump);
		return;
	}

	pump->conn->last_activity = g_get_monotonic_time();

	if (pump->out_stream == G_IO_STREAM(pump->conn->client))
		g_clear_pointer(&pump->conn->sending, g_byte_array_unref);

	/* An interim answer has gone, and more of it may be here already. */
	if (pump->out_stream == G_IO_STREAM(pump->conn->client) &&
	    pump->conn->answer != NULL) {
		pump_answer(pump, FALSE);
		return;
	}

	pump_read(pump);
}

/*
 * Moves what can go to the client from @conn->answer to @conn->sending,
 * and answers whether anything can.  An interim head (100 Continue) goes
 * at once, since the client may be waiting for it with its body, and the
 * answer is still to come.  The answer's own head goes when it is whole.
 * One past the bound, or cut short by @ended, goes as it came: whether it
 * is HTTP is the client's to say.
 */
static gboolean
answer_take(
	Conn     *conn,
	gboolean  ended
){
	g_autofree gchar *head = NULL;
	const gchar *start = (const gchar *)conn->answer->data;
	gssize end;

	if (conn->answer->len == 0)
		return FALSE;

	end = clawt_egress_find_head_end(conn->answer->data, conn->answer->len);
	if (end < 0 && !ended && conn->answer->len < MAX_ANSWER_HEAD)
		return FALSE;

	if (end >= 12 && strncmp(start, "HTTP/1.", 7) == 0 && start[9] == '1' &&
	    strncmp(start + 9, "101", 3) != 0) {
		conn->sending = g_byte_array_new();
		g_byte_array_append(conn->sending, conn->answer->data, (guint)end);
		g_byte_array_remove_range(conn->answer, 0, (guint)end);
		return TRUE;
	}

	if (end >= 0)
		head = clawt_egress_answer_head(start, (gsize)end);
	if (head != NULL) {
		g_byte_array_remove_range(conn->answer, 0, (guint)end);
		g_byte_array_prepend(conn->answer, (const guint8 *)head,
		                     (guint)strlen(head));
	}
	conn->sending = g_steal_pointer(&conn->answer);
	return TRUE;
}

/*
 * The server has finished a plain answer, and with it the connection: the
 * one request it was judged for is done, and nothing the client says after
 * that is for this server.
 */
static void
pump_answered(
	Pump *pump
){
	g_cancellable_cancel(pump->conn->cancellable);
	pump_done(pump);
}

/* What can go of the answer collected so far, or the next read. */
static void
pump_answer(
	Pump     *pump,
	gboolean  ended
){
	Conn *conn = pump->conn;

	if (!answer_take(conn, ended)) {
		if (ended)
			pump_answered(pump);
		else
			pump_read(pump);
		return;
	}

	WITH_CONTEXT(conn->gate,
		g_output_stream_write_all_async(pump->out, conn->sending->data,
		                                conn->sending->len,
		                                G_PRIORITY_DEFAULT,
		                                conn->cancellable,
		                                on_pump_written, pump));
}

static void
on_pump_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Pump *pump = user_data;
	gssize count;

	count = g_input_stream_read_finish(G_INPUT_STREAM(source), result, NULL);

	if (count < 0) {
		/* An error one way is the end of both. */
		g_cancellable_cancel(pump->conn->cancellable);
		pump_done(pump);
		return;
	}

	/* A plain answer waits for its head, which has a word to be added. */
	if (pump->out_stream == G_IO_STREAM(pump->conn->client) &&
	    pump->conn->answer != NULL) {
		Conn *conn = pump->conn;

		conn->last_activity = g_get_monotonic_time();
		g_byte_array_append(conn->answer, pump->buffer, (guint)count);
		pump_answer(pump, count == 0);
		return;
	}

	if (count == 0 && !pump->conn->request->is_connect &&
	    pump->out_stream == G_IO_STREAM(pump->conn->client)) {
		pump_answered(pump);
		return;
	}

	if (count == 0) {
		Conn *conn = pump->conn;

		/* Only while the other direction is still open is there a wait. */
		if (pump->out_stream != G_IO_STREAM(conn->client) &&
		    conn->pumps > 1)
			conn_client_ended(conn);

		pump_half_close(pump);
		pump_done(pump);
		return;
	}

	pump->conn->last_activity = g_get_monotonic_time();

	WITH_CONTEXT(pump->conn->gate,
		g_output_stream_write_all_async(pump->out, pump->buffer,
		                                (gsize)count, G_PRIORITY_DEFAULT,
		                                pump->conn->cancellable,
		                                on_pump_written, pump));
}

static void
pump_read(
	Pump *pump
){
	WITH_CONTEXT(pump->conn->gate,
		g_input_stream_read_async(pump->in, pump->buffer,
		                          sizeof(pump->buffer), G_PRIORITY_DEFAULT,
		                          pump->conn->cancellable, on_pump_read,
		                          pump));
}

/*
 * g_socket_client_set_timeout() is the per-address connect bound, and
 * GLib leaves it on the socket it connected.  A GSource on that socket
 * then fires after CONNECT_TIMEOUT_SECONDS of silence, which cut a
 * joined tunnel at 10 s -- under CLAWT_EGRESS_TUNNEL_IDLE_SECONDS, and
 * under a half-closed tunnel the idle check is still watching.  Zero
 * is "no timeout".  The connect has already finished, so the next
 * address is still tried when this one does not answer in time.
 *
 * The accepted client socket is not one of these: the only
 * g_socket_client_set_timeout() in this file is in conn_connect_next(),
 * and a dial function's stream is not a GSocketClient socket.
 */
static void
conn_drop_connect_timeout(
	Conn *conn
){
	GSocket *socket;

	if (!G_IS_SOCKET_CONNECTION(conn->upstream))
		return;

	socket = g_socket_connection_get_socket(
		G_SOCKET_CONNECTION(conn->upstream));

	if (socket != NULL)
		g_socket_set_timeout(socket, 0);
}

/*
 * How long @conn's tunnel may carry nothing; 0 for no bound.  Once the
 * client has finished sending, the shorter of the two that is set.
 */
static guint
conn_idle_bound_ms(
	Conn *conn
){
	guint idle = conn->gate->idle_ms;
	guint ended = conn->gate->ended_idle_ms;

	if (!conn->client_ended || ended == 0)
		return idle;

	return (idle == 0) ? ended : MIN(idle, ended);
}

static gboolean on_idle_check(gpointer user_data);

/*
 * Sets the idle timer for the time left before the bound is reached,
 * counted from the last byte, replacing any timer already set.
 */
static void
conn_arm_idle(
	Conn *conn
){
	guint bound = conn_idle_bound_ms(conn);
	gint64 left_us;

	if (conn->idle_check != NULL) {
		g_source_destroy(conn->idle_check);
		g_clear_pointer(&conn->idle_check, g_source_unref);
	}

	if (bound == 0)
		return;

	left_us = conn->last_activity + (gint64)bound * 1000 -
	          g_get_monotonic_time();

	/* Rounded up, so the timer does not fire a fraction early. */
	conn->idle_check = g_timeout_source_new(
		(guint)((MAX(left_us, 0) + 999) / 1000));
	g_source_set_callback(conn->idle_check, on_idle_check, conn, NULL);
	g_source_attach(conn->idle_check, conn->gate->context);
}

/* A tunnel no byte has crossed for its idle bound is cut. */
static gboolean
on_idle_check(
	gpointer user_data
){
	Conn *conn = user_data;
	gint64 bound_us = (gint64)conn_idle_bound_ms(conn) * 1000;

	/* Bytes crossed since the timer was set: wait out what is left. */
	if (g_get_monotonic_time() - conn->last_activity < bound_us) {
		conn_arm_idle(conn);
		return G_SOURCE_REMOVE;
	}

	/* The shorter bound is the one that can surprise: say when it cuts. */
	if (conn->client_ended &&
	    conn_idle_bound_ms(conn) == conn->gate->ended_idle_ms)
		g_message("egress: %s: tunnel to %s port %u cut, no byte for "
		          "%u ms after the client finished sending",
		          conn->agent_id, conn->request->host,
		          conn->request->port, conn->gate->ended_idle_ms);

	g_cancellable_cancel(conn->cancellable);
	g_clear_pointer(&conn->idle_check, g_source_unref);
	return G_SOURCE_REMOVE;
}

/*
 * The client closed its socket, or it failed.
 *
 * A connection still waiting for a lookup place is dropped, so that no
 * lookup is made for nobody.  In a tunnel whose client's end has been read
 * there is nothing left to pass on, and it ends.  Otherwise what the client
 * sent may still be on its way to the server, so the tunnel goes on under
 * the shorter idle bound.  The source goes either way: the condition stays
 * true, and would be dispatched without end.
 */
static gboolean
on_client_hangup(
	GSocket      *socket,
	GIOCondition  condition,
	gpointer      user_data
){
	Conn *conn = user_data;

	g_clear_pointer(&conn->hangup, g_source_unref);

	/* Dispatched for the cancellation: the pending I/O ends it. */
	if (g_cancellable_is_cancelled(conn->cancellable))
		return G_SOURCE_REMOVE;

	if (conn->waiting) {
		g_queue_remove(&conn->gate->waiting, conn);
		conn_free(conn);
	} else if (conn->client_eof) {
		g_cancellable_cancel(conn->cancellable);
	} else {
		conn->client_ended = TRUE;
		conn->last_activity = g_get_monotonic_time();
		conn_arm_idle(conn);
	}

	return G_SOURCE_REMOVE;
}

static void
conn_drop_hangup(
	Conn *conn
){
	if (conn->hangup != NULL) {
		g_source_destroy(conn->hangup);
		g_clear_pointer(&conn->hangup, g_source_unref);
	}
}

/* Watches for the client closing, in place of any watch there is. */
static void
conn_watch_hangup(
	Conn *conn
){
	GSocket *socket = g_socket_connection_get_socket(conn->client);

	conn_drop_hangup(conn);

	conn->hangup = g_socket_create_source(socket, G_IO_HUP,
	                                      conn->cancellable);
	g_source_set_callback(conn->hangup, G_SOURCE_FUNC(on_client_hangup),
	                      conn, NULL);
	g_source_attach(conn->hangup, conn->gate->context);
}

/*
 * The client's read side has ended.  A client that only shut its write
 * side still reads the answer; one that closed altogether raises
 * G_IO_HUP, and its tunnel ends then.  A relay keeps its socket open
 * while the server is silent, so the idle bound is shortened too.
 */
static void
conn_client_ended(
	Conn *conn
){
	conn->client_eof = TRUE;
	conn->client_ended = TRUE;
	conn->last_activity = g_get_monotonic_time();
	conn_arm_idle(conn);
	conn_watch_hangup(conn);
}

static void
conn_splice(
	Conn *conn
){
	Pump *up = g_new0(Pump, 1);
	Pump *down = g_new0(Pump, 1);

	/* Joined: the setup deadline is done with, the idle bound begins. */
	if (conn->deadline != NULL) {
		g_source_destroy(conn->deadline);
		g_clear_pointer(&conn->deadline, g_source_unref);
	}

	conn_drop_connect_timeout(conn);
	conn->last_activity = g_get_monotonic_time();

	conn_arm_idle(conn);

	up->conn = conn;
	up->in = g_io_stream_get_input_stream(G_IO_STREAM(conn->client));
	up->out = g_io_stream_get_output_stream(conn->upstream);
	up->out_stream = conn->upstream;

	down->conn = conn;
	down->in = g_io_stream_get_input_stream(conn->upstream);
	down->out = g_io_stream_get_output_stream(G_IO_STREAM(conn->client));
	down->out_stream = G_IO_STREAM(conn->client);

	if (!conn->request->is_connect)
		conn->answer = g_byte_array_new();

	/*
	 * From here, not only once the client's end is read: a server that
	 * takes nothing leaves a write pending, and the end is never read.
	 */
	conn_watch_hangup(conn);

	conn->pumps = 2;
	pump_read(up);
	pump_read(down);
}

/*
 * What arrived after the head: for a CONNECT, the start of the TLS
 * handshake a client sent without waiting; for plain HTTP, the start of
 * the body.  It belongs upstream either way.
 */
static GBytes *
conn_leftover(
	Conn *conn
){
	return g_bytes_new(conn->buffer->data + conn->head_length,
	                   conn->buffer->len - conn->head_length);
}

static void
on_upstream_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Conn *conn = user_data;

	if (!g_output_stream_write_all_finish(G_OUTPUT_STREAM(source), result,
	                                      NULL, NULL)) {
		conn_free(conn);
		return;
	}

	conn_splice(conn);
}

static void
on_established_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Conn *conn = user_data;
	g_autoptr(GBytes) leftover = NULL;
	GOutputStream *up;

	if (!g_output_stream_write_all_finish(G_OUTPUT_STREAM(source), result,
	                                      NULL, NULL)) {
		conn_free(conn);
		return;
	}

	leftover = conn_leftover(conn);

	if (g_bytes_get_size(leftover) == 0) {
		conn_splice(conn);
		return;
	}

	up = g_io_stream_get_output_stream(G_IO_STREAM(conn->upstream));
	g_object_set_data_full(G_OBJECT(conn->upstream), "clawt-egress-head",
	                       g_bytes_ref(leftover),
	                       (GDestroyNotify)g_bytes_unref);

	WITH_CONTEXT(conn->gate,
		g_output_stream_write_all_async(
			up, g_bytes_get_data(leftover, NULL),
			g_bytes_get_size(leftover), G_PRIORITY_DEFAULT,
			conn->cancellable, on_upstream_written, conn));
}

static void conn_connect_next(Conn *conn);

/*
 * Connected.  The address the socket actually reached is read back and
 * judged again, rather than assumed to be the one asked for: the check
 * is about where the bytes go, and this is the only place that knows.
 * conn->reached is that address -- read off the socket for a real
 * connection, reported by the dial function for an injected one.
 */
static void
conn_established(
	Conn *conn
){
	g_autoptr(GPtrArray) reached = NULL;
	g_autofree gchar *refusal = NULL;
	g_autofree gchar *text = NULL;
	GInetAddress *address = conn->reached;

	if (address == NULL) {
		g_io_stream_close(conn->upstream, NULL, NULL);
		conn_answer(conn, 502, "Bad Gateway",
		            "could not tell which address the connection reached");
		return;
	}

	reached = g_ptr_array_new_with_free_func(g_object_unref);
	g_ptr_array_add(reached, g_object_ref(address));

	refusal = clawt_egress_decide(conn->request->host, conn->request->port,
	                              reached,
	                              clawt_egress_gate_get_allowlist(conn->gate));

	if (refusal != NULL) {
		text = g_inet_address_to_string(address);
		g_io_stream_close(G_IO_STREAM(conn->upstream), NULL, NULL);
		conn_refuse(conn, text, refusal);
		return;
	}

	if (conn->request->is_connect) {
		static const gchar established[] =
			"HTTP/1.1 200 Connection Established\r\n\r\n";
		GOutputStream *out =
			g_io_stream_get_output_stream(G_IO_STREAM(conn->client));

		WITH_CONTEXT(conn->gate,
			g_output_stream_write_all_async(
				out, established, sizeof(established) - 1,
				G_PRIORITY_DEFAULT, conn->cancellable,
				on_established_written, conn));
		return;
	}

	/*
	 * Plain HTTP: the rewritten head, then whatever of the body came
	 * with it, then the two streams joined.
	 */
	{
		g_autoptr(GBytes) leftover = conn_leftover(conn);
		GByteArray *first = g_byte_array_new();
		GOutputStream *up =
			g_io_stream_get_output_stream(G_IO_STREAM(conn->upstream));
		GBytes *bytes;

		g_byte_array_append(first, (const guint8 *)conn->request->forward_head,
		                    (guint)strlen(conn->request->forward_head));
		g_byte_array_append(first, g_bytes_get_data(leftover, NULL),
		                    (guint)g_bytes_get_size(leftover));
		bytes = g_byte_array_free_to_bytes(first);

		g_object_set_data_full(G_OBJECT(conn->upstream), "clawt-egress-head",
		                       bytes, (GDestroyNotify)g_bytes_unref);

		WITH_CONTEXT(conn->gate,
			g_output_stream_write_all_async(
				up, g_bytes_get_data(bytes, NULL),
				g_bytes_get_size(bytes), G_PRIORITY_DEFAULT,
				conn->cancellable, on_upstream_written, conn));
	}
}

static void
on_connected(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Conn *conn = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GSocketAddress) remote = NULL;
	GSocketConnection *connection;

	connection = g_socket_client_connect_finish(G_SOCKET_CLIENT(source),
	                                            result, &error);

	if (connection == NULL) {
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
			conn_free(conn);
			return;
		}

		/*
		 * The next address, not a failure: one family not routing is
		 * the ordinary case on a host with an AAAA answer and no IPv6.
		 */
		g_free(conn->last_error);
		conn->last_error = g_strdup(error->message);
		conn_connect_next(conn);
		return;
	}

	conn->upstream = G_IO_STREAM(connection);
	remote = g_socket_connection_get_remote_address(connection, NULL);

	if (remote != NULL && G_IS_INET_SOCKET_ADDRESS(remote))
		conn->reached = g_object_ref(g_inet_socket_address_get_address(
			G_INET_SOCKET_ADDRESS(remote)));

	conn_established(conn);
}

static void
conn_connect_next(
	Conn *conn
){
	g_autoptr(GSocketAddress) target = NULL;
	GInetAddress *address;

	if (conn->next >= conn->addresses->len) {
		g_autofree gchar *why = g_strdup_printf(
			"could not connect to %s port %u: %s", conn->request->host,
			conn->request->port,
			conn->last_error != NULL ? conn->last_error : "no address");

		conn_answer(conn, 502, "Bad Gateway", why);
		return;
	}

	address = g_ptr_array_index(conn->addresses, conn->next++);

	/*
	 * An injected dial stands in for the socket, and is handed exactly
	 * what the socket would be: one checked address.  What it reports
	 * reaching goes through the same re-check as a real connection's
	 * remote address, which is the point of having it.
	 */
	if (conn->gate->dial != NULL) {
		g_autoptr(GError) error = NULL;
		GInetAddress *reached = NULL;
		GIOStream *stream;

		stream = conn->gate->dial(address, conn->request->port, &reached,
		                          conn->gate->dial_data, &error);

		if (stream == NULL) {
			g_clear_object(&reached);
			g_free(conn->last_error);
			conn->last_error = g_strdup(error != NULL ? error->message
			                                          : "dial failed");
			conn_connect_next(conn);
			return;
		}

		conn->upstream = stream;
		conn->reached = reached;
		conn_established(conn);
		return;
	}

	target = g_inet_socket_address_new(address, conn->request->port);

	if (conn->connector == NULL) {
		conn->connector = g_socket_client_new();

		/*
		 * Never through a proxy of the daemon's: the address handed in
		 * is the checked one, and a proxy would connect wherever it
		 * liked.  TLS is the client's business inside the tunnel.
		 */
		g_socket_client_set_enable_proxy(conn->connector, FALSE);

		/*
		 * How long this address may take to accept.  Past it, the next
		 * address is tried.  conn_splice() clears it on the socket:
		 * left on, those same seconds cut a joined tunnel that is quiet.
		 */
		g_socket_client_set_timeout(conn->connector,
		                            CONNECT_TIMEOUT_SECONDS);
	}

	WITH_CONTEXT(conn->gate,
		g_socket_client_connect_async(conn->connector,
		                              G_SOCKET_CONNECTABLE(target),
		                              conn->cancellable, on_connected,
		                              conn));
}

/*
 * Resolved: every address is judged before any is tried.  Interleaving
 * the families means a host whose first family cannot route reaches the
 * other one after a single failure rather than after all of its own.
 */
static void
conn_decide(
	Conn *conn
){
	g_autofree gchar *refusal = NULL;
	g_autoptr(GPtrArray) ordered = NULL;
	guint v4 = 0;
	guint v6 = 0;
	guint i;

	refusal = clawt_egress_decide(conn->request->host, conn->request->port,
	                              conn->addresses,
	                              clawt_egress_gate_get_allowlist(conn->gate));

	if (refusal != NULL) {
		g_autofree gchar *refused = NULL;

		/* The address that was refused, for the clients to show. */
		for (i = 0; i < conn->addresses->len && refused == NULL; i++) {
			GInetAddress *a = g_ptr_array_index(conn->addresses, i);

			if (!clawt_net_address_is_public(a) &&
			    !clawt_egress_allowlist_permits(
			        clawt_egress_gate_get_allowlist(conn->gate),
			        conn->request->host, a, conn->request->port))
				refused = g_inet_address_to_string(a);
		}

		conn_refuse(conn, refused, refusal);
		return;
	}

	ordered = g_ptr_array_new_with_free_func(g_object_unref);

	while (ordered->len < conn->addresses->len) {
		gboolean added = FALSE;

		for (i = v6; i < conn->addresses->len; i++) {
			GInetAddress *a = g_ptr_array_index(conn->addresses, i);

			v6 = i + 1;
			if (g_inet_address_get_family(a) == G_SOCKET_FAMILY_IPV6) {
				g_ptr_array_add(ordered, g_object_ref(a));
				added = TRUE;
				break;
			}
		}

		for (i = v4; i < conn->addresses->len; i++) {
			GInetAddress *a = g_ptr_array_index(conn->addresses, i);

			v4 = i + 1;
			if (g_inet_address_get_family(a) == G_SOCKET_FAMILY_IPV4) {
				g_ptr_array_add(ordered, g_object_ref(a));
				added = TRUE;
				break;
			}
		}

		if (!added)
			break;
	}

	g_ptr_array_unref(conn->addresses);
	conn->addresses = g_steal_pointer(&ordered);
	conn->next = 0;
	conn_connect_next(conn);
}

/* The lookup has answered: on to the addresses, or say why not. */
static void
conn_resolved(
	Conn   *conn,
	GList  *found,
	GError *error
){
	GList *l;

	if (found == NULL) {
		g_autofree gchar *why = g_strdup_printf(
			"could not resolve %s: %s", conn->request->host,
			error != NULL ? error->message : "no answer");

		conn_answer(conn, 502, "Bad Gateway", why);
		return;
	}

	conn->addresses = g_ptr_array_new_with_free_func(g_object_unref);

	for (l = found; l != NULL; l = l->next)
		g_ptr_array_add(conn->addresses, g_object_ref(l->data));

	conn_decide(conn);
}

static guint
lookups_of(
	Lookups     *lookups,
	const gchar *agent_id
){
	return GPOINTER_TO_UINT(g_hash_table_lookup(lookups->by_agent,
	                                            agent_id));
}

/* What one agent's lookups of one name share.  Names have no case. */
static gchar *
lookup_key(
	const gchar *agent_id,
	const gchar *host
){
	g_autofree gchar *lower = g_ascii_strdown(host, -1);

	return g_strdup_printf("%s/%s", agent_id, lower);
}

static GList *
resolved_find(
	AgentGate   *agent,
	const gchar *host
){
	GList *l;

	for (l = agent->resolved.head; l != NULL; l = l->next)
		if (g_ascii_strcasecmp(l->data, host) == 0)
			return l;

	return NULL;
}

/* @host resolved for @agent: first in its list, the oldest making room. */
static void
resolved_remember(
	AgentGate   *agent,
	const gchar *host
){
	GList *known = resolved_find(agent, host);

	if (known != NULL) {
		g_queue_unlink(&agent->resolved, known);
		g_queue_push_head_link(&agent->resolved, known);
		return;
	}

	g_queue_push_head(&agent->resolved, g_strdup(host));

	while (g_queue_get_length(&agent->resolved) > RESOLVED_NAMES)
		g_free(g_queue_pop_tail(&agent->resolved));
}

/* Whether @agent_id may start a lookup of @host now. */
static gboolean
lookups_have_place(
	ClawtEgressGate *self,
	const gchar     *agent_id,
	const gchar     *host
){
	Lookups *lookups = self->lookups;
	guint own = lookups_of(lookups, agent_id);

	if (own >= LOOKUPS_PER_AGENT || lookups->running >= LOOKUPS_PER_GATE)
		return FALSE;

	/* The last of an agent's places is for a name known to answer. */
	if (own == LOOKUPS_PER_AGENT - 1 &&
	    resolved_find(agent_gate_get(self, agent_id), host) == NULL)
		return FALSE;

	return own == 0 || lookups->running < LOOKUPS_SHARED;
}

static void
lookup_free(
	gpointer data
){
	Lookup *lookup = data;

	g_resolver_free_addresses(lookup->found);
	g_clear_error(&lookup->error);
	g_clear_object(&lookup->resolver);
	/* A source destroyed undispatched must not leave its entry behind. */
	if (g_hash_table_lookup(lookup->lookups->in_flight, lookup->key) ==
	    lookup)
		g_hash_table_remove(lookup->lookups->in_flight, lookup->key);

	g_queue_clear(&lookup->conns);
	g_main_context_unref(lookup->context);
	lookups_unref(lookup->lookups);
	g_free(lookup->key);
	g_free(lookup->agent_id);
	g_free(lookup->host);
	g_free(lookup);
}

static void gate_start_waiting(ClawtEgressGate *self);

/* On the gate's context: the resolver has returned. */
static gboolean
on_lookup_done(
	gpointer user_data
){
	Lookup *lookup = user_data;
	Lookups *lookups = lookup->lookups;
	Conn *conn;
	guint own = lookups_of(lookups, lookup->agent_id);

	/* The place is free only now, whatever became of the connection. */
	lookups->running--;

	if (own > 1)
		g_hash_table_insert(lookups->by_agent, g_strdup(lookup->agent_id),
		                    GUINT_TO_POINTER(own - 1));
	else
		g_hash_table_remove(lookups->by_agent, lookup->agent_id);

	/* Nobody joins a lookup that has answered. */
	g_hash_table_remove(lookups->in_flight, lookup->key);

	if (lookups->gate != NULL) {
		if (lookup->found != NULL)
			resolved_remember(agent_gate_get(lookups->gate,
			                                 lookup->agent_id),
			                  lookup->host);
		gate_start_waiting(lookups->gate);
	}

	/*
	 * One at a time off the queue: answering one can stop the gate, which
	 * takes the rest off it.
	 */
	while ((conn = g_queue_pop_head(&lookup->conns)) != NULL) {
		g_queue_remove(&conn->gate->resolving, conn);
		conn->lookup = NULL;
		conn_resolved(conn, lookup->found, lookup->error);
	}

	return G_SOURCE_REMOVE;
}

/*
 * On a lookup thread.  The synchronous call with no cancellable returns when
 * the lookup is really over; the asynchronous one returns to its caller on
 * cancellation while the lookup goes on, and could not be counted.
 */
static void
lookup_run(
	gpointer data
){
	Lookup *lookup = data;
	g_autoptr(GSource) done = g_idle_source_new();

	lookup->found = g_resolver_lookup_by_name(lookup->resolver, lookup->host,
	                                          NULL, &lookup->error);

	/*
	 * A source rather than g_main_context_invoke(), which would run the
	 * callback here if nothing owned the context at that moment.
	 *
	 * On a context that is never iterated again this is never dispatched.
	 * The lookup holds a reference on the context, so neither is freed,
	 * nor the threads: whoever drops the gate while lookups run has to go on
	 * iterating its context until they end, or accept that.
	 */
	g_source_set_priority(done, G_PRIORITY_DEFAULT);
	g_source_set_callback(done, on_lookup_done, lookup, lookup_free);
	g_source_attach(done, lookup->context);
}

/* @conn waits for @lookup's answer. */
static void
conn_join_lookup(
	Conn   *conn,
	Lookup *lookup
){
	conn_drop_hangup(conn);
	conn->waiting = FALSE;
	conn->lookup = lookup;
	g_queue_push_tail(&lookup->conns, conn);
	g_queue_push_tail(&conn->gate->resolving, conn);
}

/*
 * Takes a place and hands @conn's name to a thread.  Others of the same
 * agent waiting for the name join it.
 */
static void
conn_start_lookup(
	Conn *conn
){
	ClawtEgressGate *self = conn->gate;
	Lookups *lookups = self->lookups;
	Lookup *lookup = g_new0(Lookup, 1);
	GList *l;

	lookup->lookups = g_rc_box_acquire(lookups);
	lookup->context = g_main_context_ref(self->context);
	g_queue_init(&lookup->conns);
	lookup->key = lookup_key(conn->agent_id, conn->request->host);
	lookup->agent_id = g_strdup(conn->agent_id);
	lookup->host = g_strdup(conn->request->host);
	lookup->resolver = g_resolver_get_default();

	lookups->running++;
	g_hash_table_insert(lookups->by_agent, g_strdup(conn->agent_id),
	                    GUINT_TO_POINTER(
	                            lookups_of(lookups, conn->agent_id) + 1));
	g_hash_table_insert(lookups->in_flight, lookup->key, lookup);
	agent_gate_get(self, conn->agent_id)->served = ++self->served;

	conn_join_lookup(conn, lookup);

	for (l = self->waiting.head; l != NULL; ) {
		Conn *other = l->data;
		GList *next = l->next;
		g_autofree gchar *key = lookup_key(other->agent_id,
		                                   other->request->host);

		if (g_str_equal(key, lookup->key)) {
			g_queue_delete_link(&self->waiting, l);
			conn_join_lookup(other, lookup);
		}

		l = next;
	}

	/* A place is a thread, so one is free to take it. */
	g_async_queue_push(lookups->queue, lookup);
}

/*
 * Gives free places to those waiting: the agent with the fewest lookups
 * running first, among equals the one served longest ago, and among its
 * requests the one that has waited longest.
 */
static void
gate_start_waiting(
	ClawtEgressGate *self
){
	for (;;) {
		Conn *next = NULL;
		guint fewest = 0;
		guint64 oldest = 0;
		GList *l;

		for (l = self->waiting.head; l != NULL; l = l->next) {
			Conn *conn = l->data;
			guint own = lookups_of(self->lookups, conn->agent_id);
			guint64 served;

			if (!lookups_have_place(self, conn->agent_id,
			                        conn->request->host))
				continue;

			served = agent_gate_get(self, conn->agent_id)->served;

			if (next == NULL || own < fewest ||
			    (own == fewest && served < oldest)) {
				next = conn;
				fewest = own;
				oldest = served;
			}
		}

		if (next == NULL)
			return;

		g_queue_remove(&self->waiting, next);
		conn_start_lookup(next);
	}
}

/*
 * The gate is stopping: connections with no I/O pending, which no
 * cancellation would reach.  A running lookup is left to finish alone.
 */
static void
gate_drop_lookups(
	ClawtEgressGate *self
){
	Conn *conn;

	while ((conn = g_queue_pop_head(&self->waiting)) != NULL)
		conn_free(conn);

	while ((conn = g_queue_pop_head(&self->resolving)) != NULL) {
		g_queue_remove(&conn->lookup->conns, conn);
		conn_free(conn);
	}
}

static void
conn_resolve(
	Conn *conn
){
	g_autoptr(GInetAddress) literal = NULL;
	g_autofree gchar *key = NULL;
	Lookups *lookups = conn->gate->lookups;
	Lookup *running;
	AgentGate *agent = (conn->agent_id != NULL)
		? g_hash_table_lookup(conn->gate->agents, conn->agent_id) : NULL;

	/*
	 * A rehearsal's copy reaches its model provider and nothing else:
	 * judged by the name asked for, before anything is resolved, so no
	 * other host is even looked up.  Every check after this still
	 * applies to the hosts it may reach -- the addresses they resolve to
	 * are judged as anybody's are.
	 */
	if (agent != NULL && agent->only_hosts != NULL &&
	    !g_strv_contains((const gchar * const *)agent->only_hosts,
	                     conn->request->host)) {
		conn_refuse(conn, NULL,
		            "this agent is a rehearsal's copy, and reaches its "
		            "model provider and nothing else");
		return;
	}

	literal = g_inet_address_new_from_string(conn->request->host);

	if (literal != NULL) {
		conn->addresses = g_ptr_array_new_with_free_func(g_object_unref);
		g_ptr_array_add(conn->addresses, g_steal_pointer(&literal));
		conn_decide(conn);
		return;
	}

	if (lookups->queue == NULL) {
		conn_answer(conn, 503, "Service Unavailable",
		            "the gate cannot look names up");
		return;
	}

	/* The same name is already being looked up: no second place. */
	key = lookup_key(conn->agent_id, conn->request->host);
	running = g_hash_table_lookup(lookups->in_flight, key);

	if (running != NULL) {
		conn_join_lookup(conn, running);
		return;
	}

	if (lookups_have_place(conn->gate, conn->agent_id,
	                       conn->request->host)) {
		conn_start_lookup(conn);
		return;
	}

	/* The setup deadline bounds the wait, and the client closing ends it. */
	conn->waiting = TRUE;
	g_queue_push_tail(&conn->gate->waiting, conn);
	conn_watch_hangup(conn);
}

static void conn_read(Conn *conn);

static void
on_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Conn *conn = user_data;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;
	gssize end;

	bytes = g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result,
	                                         &error);

	if (bytes == NULL || g_bytes_get_size(bytes) == 0) {
		conn_free(conn);
		return;
	}

	g_byte_array_append(conn->buffer, g_bytes_get_data(bytes, NULL),
	                    (guint)g_bytes_get_size(bytes));

	end = clawt_egress_find_head_end(conn->buffer->data, conn->buffer->len);

	if (end < 0) {
		if (conn->buffer->len >= CLAWT_EGRESS_MAX_HEAD) {
			conn_answer(conn, 431, "Request Header Fields Too Large",
			            "the request head is longer than the gate reads");
			return;
		}

		conn_read(conn);
		return;
	}

	conn->head_length = (gsize)end;

	{
		g_autoptr(GError) parse_error = NULL;

		conn->request = clawt_egress_parse_request(
			(const gchar *)conn->buffer->data, conn->head_length,
			&parse_error);

		if (conn->request == NULL) {
			conn_answer(conn, 400, "Bad Request", parse_error->message);
			return;
		}
	}

	conn_resolve(conn);
}

static void
conn_read(
	Conn *conn
){
	GInputStream *in = g_io_stream_get_input_stream(G_IO_STREAM(conn->client));
	gsize room = CLAWT_EGRESS_MAX_HEAD - conn->buffer->len;

	/* Never more than the head may be, so the bound is on what is read. */
	WITH_CONTEXT(conn->gate,
		g_input_stream_read_bytes_async(in, MIN(room, (gsize)4096),
		                                G_PRIORITY_DEFAULT,
		                                conn->cancellable, on_read, conn));
}

static gboolean
on_conn_deadline(
	gpointer user_data
){
	Conn *conn = user_data;

	g_clear_pointer(&conn->deadline, g_source_unref);

	if (conn->waiting) {
		g_queue_remove(&conn->gate->waiting, conn);
		conn->waiting = FALSE;
		conn_answer(conn, 503, "Service Unavailable",
		            "name lookups through the gate are all busy; "
		            "try again shortly");
	} else if (conn->lookup != NULL) {
		/* The lookup keeps its place until it ends. */
		g_queue_remove(&conn->gate->resolving, conn);
		g_queue_remove(&conn->lookup->conns, conn);
		conn_free(conn);
	} else {
		g_cancellable_cancel(conn->cancellable);
	}

	return G_SOURCE_REMOVE;
}

static gboolean
on_incoming(
	GSocketService    *service,
	GSocketConnection *connection,
	GObject           *source_object,
	gpointer           user_data
){
	AgentGate *agent = user_data;
	ClawtEgressGate *self = agent->gate;
	Conn *conn;

	conn = g_new0(Conn, 1);
	conn->gate = g_object_ref(self);
	conn->agent_id = g_strdup(agent->agent_id);
	conn->client = g_object_ref(connection);
	conn->cancellable = g_cancellable_new();
	conn->buffer = g_byte_array_new();

	/* One parent cancellable, so stop() reaches every connection. */
	g_signal_connect_object(self->cancellable, "cancelled",
	                        G_CALLBACK(g_cancellable_cancel),
	                        conn->cancellable, G_CONNECT_SWAPPED);

	if (agent->connections >= MAX_CONNECTIONS) {
		g_autofree gchar *why = g_strdup_printf(
			"this agent already has %u connections open through the gate",
			agent->connections);

		conn_answer(conn, 503, "Service Unavailable", why);
		return TRUE;
	}

	agent->connections++;
	conn->counted = TRUE;

	/*
	 * Until the tunnel is joined -- the head, the resolve, the connect --
	 * at most the gate's head deadline; past it the connection is
	 * cancelled, which every step below reads as the end.
	 */
	if (self->head_ms > 0) {
		conn->deadline = g_timeout_source_new(self->head_ms);
		g_source_set_callback(conn->deadline, on_conn_deadline, conn, NULL);
		g_source_attach(conn->deadline, self->context);
	}

	conn_read(conn);

	return TRUE;
}

void
clawt_egress_gate_set_only_hosts(
	ClawtEgressGate     *self,
	const gchar         *agent_id,
	const gchar * const *hosts
){
	AgentGate *agent;

	g_return_if_fail(CLAWT_IS_EGRESS_GATE(self));
	g_return_if_fail(agent_id != NULL);

	agent = agent_gate_get(self, agent_id);
	g_strfreev(agent->only_hosts);
	agent->only_hosts = (hosts != NULL) ? g_strdupv((gchar **)hosts) : NULL;
}

gchar *
clawt_egress_gate_open(
	ClawtEgressGate  *self,
	const gchar      *agent_id,
	GError          **error
){
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GSocketService) service = NULL;
	AgentGate *agent;
	gboolean bound;

	g_return_val_if_fail(CLAWT_IS_EGRESS_GATE(self), NULL);
	g_return_val_if_fail(agent_id != NULL, NULL);

	/*
	 * One more try for threads that would not start before, once a call:
	 * the daemon makes its gate once and would otherwise refuse every name
	 * until it was restarted.
	 */
	if (self->lookups->queue == NULL)
		lookups_start(self->lookups);

	agent = agent_gate_get(self, agent_id);

	if (agent->service != NULL && agent->path != NULL &&
	    g_file_test(agent->path, G_FILE_TEST_EXISTS))
		return g_strdup(agent->path);

	agent_gate_stop_service(agent);
	g_free(agent->path);
	agent->path = clawt_egress_gate_socket_path(self, agent_id);

	if (!clawt_check_socket_path(agent->path, error))
		return NULL;

	if (g_mkdir_with_parents(self->socket_dir, 0700) != 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "could not create %s: %s", self->socket_dir,
		            g_strerror(errno));
		return NULL;
	}

	/*
	 * A socket left by an earlier daemon.  Ours to remove: the daemon
	 * holds the state directory's lock, so nothing else is serving it.
	 */
	g_unlink(agent->path);

	address = g_unix_socket_address_new(agent->path);
	service = clawt_accept_service_new();
	g_signal_connect(service, "incoming", G_CALLBACK(on_incoming), agent);

	/* The context the connections arrive on, and are served from. */
	g_main_context_push_thread_default(self->context);
	bound = g_socket_listener_add_address(G_SOCKET_LISTENER(service),
	                                      address, G_SOCKET_TYPE_STREAM,
	                                      G_SOCKET_PROTOCOL_DEFAULT, NULL,
	                                      NULL, error);
	if (bound)
		clawt_accept_start(service, TRUE);
	g_main_context_pop_thread_default(self->context);

	if (!bound) {
		g_prefix_error(error, "binding the egress gate for %s: ", agent_id);
		return NULL;
	}

	if (g_chmod(agent->path, 0600) != 0) {
		clawt_accept_stop(service);
		g_socket_listener_close(G_SOCKET_LISTENER(service));
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "could not restrict %s: %s", agent->path,
		            g_strerror(errno));
		return NULL;
	}

	agent->service = g_steal_pointer(&service);

	return g_strdup(agent->path);
}

void
clawt_egress_gate_close(
	ClawtEgressGate *self,
	const gchar     *agent_id
){
	AgentGate *agent;

	g_return_if_fail(CLAWT_IS_EGRESS_GATE(self));

	agent = (agent_id != NULL) ? g_hash_table_lookup(self->agents, agent_id)
	                           : NULL;

	if (agent != NULL)
		agent_gate_stop_service(agent);
}

void
clawt_egress_gate_stop(
	ClawtEgressGate *self
){
	GHashTableIter iter;
	gpointer value;

	g_return_if_fail(CLAWT_IS_EGRESS_GATE(self));

	/*
	 * A fresh one afterwards, so a gate stopped by one daemon stop can
	 * be opened again by the next start in the same process.
	 */
	if (self->cancellable != NULL) {
		g_cancellable_cancel(self->cancellable);
		g_clear_object(&self->cancellable);
		self->cancellable = g_cancellable_new();
	}

	gate_drop_lookups(self);

	if (self->agents == NULL)
		return;

	g_hash_table_iter_init(&iter, self->agents);

	while (g_hash_table_iter_next(&iter, NULL, &value))
		agent_gate_stop_service(value);
}

/* ── What the clients say ────────────────────────────────────────── */

const gchar *
clawt_egress_network_label(void)
{
	return "Network";
}

const gchar *
clawt_egress_network_choice_label(
	const gchar *nick
){
	if (g_strcmp0(nick, "open") == 0)
		return "Open";

	if (g_strcmp0(nick, "gated") == 0)
		return "Through clawtilla's gate";

	if (g_strcmp0(nick, "none") == 0)
		return "None";

	return nick;
}

const gchar *
clawt_egress_network_choice_explanation(
	const gchar *nick
){
	if (g_strcmp0(nick, "open") == 0)
		return "Reaches everything this machine can, your LAN and tailnet "
		       "included.";

	if (g_strcmp0(nick, "gated") == 0)
		return "Public internet only, through a proxy that refuses this "
		       "machine, your LAN, tailnet and cloud metadata.";

	if (g_strcmp0(nick, "none") == 0)
		return "No network; only provider keys clawtilla brokers still "
		       "reach their provider.";

	return NULL;
}

const gchar *
clawt_egress_network_notice(
	const gchar *network,
	const gchar *confine
){
	gboolean confined = g_strcmp0(confine, "bwrap") == 0;

	if (confined)
		return NULL;

	if (network != NULL && *network != '\0' &&
	    g_strcmp0(network, "open") != 0)
		return "Gating the network needs the sandbox: without it the "
		       "agent could ignore the gate. This agent is disabled "
		       "(shadow) until sandboxing is on or the network is open.";

	return "Turn on sandboxing first. Outside the sandbox the agent's "
	       "CLI can ignore a proxy, so only Open can be given.";
}

gchar *
clawt_egress_status_line(
	const gchar *network,
	guint        refused_today
){
	if (g_strcmp0(network, "gated") == 0)
		return g_strdup_printf("egress: gated (%u refused today)",
		                       refused_today);

	if (g_strcmp0(network, "none") == 0)
		return g_strdup("egress: none (brokered provider keys only)");

	return g_strdup("egress: open");
}

gchar *
clawt_egress_refusal_line(
	const gchar *host,
	guint        port,
	const gchar *address,
	const gchar *reason
){
	GString *out = g_string_new(NULL);

	g_string_append_printf(out, "%s:%u", host != NULL ? host : "?", port);

	if (address != NULL && *address != '\0' &&
	    g_strcmp0(address, host) != 0)
		g_string_append_printf(out, " (%s)", address);

	if (reason != NULL && *reason != '\0')
		g_string_append_printf(out, " -- %s", reason);

	return g_string_free(out, FALSE);
}

const gchar *
clawt_egress_url_wait_refusal(
	const gchar *network
){
	if (g_strcmp0(network, "gated") == 0)
		return "Your network goes through clawtilla's egress gate, and a "
		       "URL wait would be fetched by the daemon around it, so it "
		       "is not offered to you. Fetch the page yourself through the "
		       "gate, or wait on a file, a task or a command instead.";

	if (g_strcmp0(network, "none") == 0)
		return "You have no network, and a URL wait would be fetched by "
		       "the daemon on your behalf, so it is not offered to you. "
		       "Wait on a file, a task or a command instead.";

	return NULL;
}

const gchar *
clawt_egress_allowlist_label(void)
{
	return "Private addresses gated agents may reach";
}

const gchar *
clawt_egress_allowlist_explanation(void)
{
	return "A gated agent reaches the public internet only. Add an "
	       "address (100.101.102.103), a network (192.168.1.0/24) or a "
	       "host name, with an optional :port, to let it reach that "
	       "too -- a tailnet service, say. Cloud metadata can never be "
	       "opened.";
}
