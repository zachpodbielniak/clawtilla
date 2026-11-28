/*
 * daemon-condition-services.c - Facts for the service condition leaves
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The daemon's half of the leaves in clawt-condition-leaves.c (crispy,
 * venture, usage, integration, connector).  daemon-condition.c's query
 * hands every fact it does not know to
 * clawt_daemon_condition_service_query(), and that is the only way in.
 *
 * Fleet reads are not decided here.  The leaves call
 * clawt_condition_context_may_fleet() before they ask.
 */

#include "clawtilla.h"

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "wait/clawt-condition-private.h"
#include "integration/clawt-venture-query.h"

#include <string.h>

/*
 * How long a worker waits for the main loop to read daemon state for it.
 * The main loop is never meant to be busy this long; a daemon that is
 * shutting down may never get to it, and then the leaf is ERROR rather
 * than a worker parked for ever.
 */
#define ON_MAIN_WAIT_SECONDS (10)

/* ── Reading daemon state from a worker ──────────────────────────── */

/*
 * A check runs on a worker thread, and most of what these leaves read
 * -- the config, the bindings, the provider usage table, the project
 * spend cache -- belongs to the main loop and changes under it.  So the
 * read is handed to the daemon's main context and the worker waits for
 * the answer.  When the caller already owns that context (routine.test
 * runs on the main loop), the read is made in place.
 *
 * The call is reference counted and owns everything it reads from, so
 * a worker that gave up waiting leaves nothing behind that the late
 * callback could touch: it sees `abandoned` and returns.
 */
typedef JsonObject *(*OnMainRead)(ClawtDaemon  *self,
                                  const gchar  *agent_id,
                                  JsonObject   *fields,
                                  GError      **error);

typedef struct {
	gint         refs;
	GMutex       lock;
	GCond        cond;
	gboolean     done;
	gboolean     abandoned;
	ClawtDaemon *daemon;      /* not owned: it owns every check */
	gchar       *agent_id;
	JsonObject  *fields;      /* reffed */
	OnMainRead   read;
	JsonObject  *fact;
	GError      *error;
} OnMainCall;

static void
on_main_call_unref(
	gpointer data
){
	OnMainCall *call = data;

	if (!g_atomic_int_dec_and_test(&call->refs))
		return;

	g_mutex_clear(&call->lock);
	g_cond_clear(&call->cond);
	g_free(call->agent_id);

	if (call->fields != NULL)
		json_object_unref(call->fields);

	if (call->fact != NULL)
		json_object_unref(call->fact);

	g_clear_error(&call->error);
	g_free(call);
}

static gboolean
on_main_dispatch(
	gpointer data
){
	OnMainCall *call = data;
	JsonObject *fact;
	GError *error = NULL;
	gboolean abandoned;

	g_mutex_lock(&call->lock);
	abandoned = call->abandoned;
	g_mutex_unlock(&call->lock);

	if (abandoned)
		return G_SOURCE_REMOVE;

	fact = call->read(call->daemon, call->agent_id, call->fields, &error);

	g_mutex_lock(&call->lock);
	call->fact = fact;
	call->error = error;
	call->done = TRUE;
	g_cond_signal(&call->cond);
	g_mutex_unlock(&call->lock);

	return G_SOURCE_REMOVE;
}

static JsonObject *
on_main(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	OnMainRead    read,
	GError      **error
){
	GMainContext *context = self->main_context != NULL
	                        ? self->main_context
	                        : g_main_context_default();
	OnMainCall *call;
	JsonObject *fact = NULL;
	gint64 deadline;

	if (g_main_context_is_owner(context))
		return read(self, agent_id, fields, error);

	call = g_new0(OnMainCall, 1);
	call->refs = 2;   /* this thread's, and the dispatch's */
	g_mutex_init(&call->lock);
	g_cond_init(&call->cond);
	call->daemon = self;
	call->agent_id = g_strdup(agent_id);
	call->fields = (fields != NULL) ? json_object_ref(fields) : NULL;
	call->read = read;

	g_main_context_invoke_full(context, G_PRIORITY_DEFAULT,
	                           on_main_dispatch, call, on_main_call_unref);

	deadline = g_get_monotonic_time() + ON_MAIN_WAIT_SECONDS * G_TIME_SPAN_SECOND;
	g_mutex_lock(&call->lock);

	while (!call->done) {
		if (!g_cond_wait_until(&call->cond, &call->lock, deadline))
			break;
	}

	if (call->done) {
		fact = g_steal_pointer(&call->fact);

		if (call->error != NULL)
			g_propagate_error(error, g_steal_pointer(&call->error));
	} else {
		call->abandoned = TRUE;
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
		            "the daemon did not answer within %d seconds",
		            ON_MAIN_WAIT_SECONDS);
	}

	g_mutex_unlock(&call->lock);
	on_main_call_unref(call);

	return fact;
}

/* A leaf's string field, or NULL. */
static const gchar *
field_text(
	JsonObject  *fields,
	const gchar *key
){
	JsonNode *node;

	if (fields == NULL || !json_object_has_member(fields, key))
		return NULL;

	node = json_object_get_member(fields, key);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;

	return json_node_get_string(node);
}

/* ── crispy: which computers may run native code ─────────────────── */

/*
 * Whether @agent_id's computer is one a crispy snippet may run on, and
 * if not, why.
 *
 * A snippet is native code, so the line is drawn at the files, not at
 * the arguments.  A container, a VM and an ssh host do not share the
 * daemon's files.  A host computer does, unless bwrap builds the box: the
 * other confinement modes check the paths a command names, and a
 * compiled snippet names none of them before it opens one.  A display
 * computer is a host computer with a screen and is judged by its host.
 * A distrobox shares the operator's home directory, credentials and
 * all.  No computer at all is no.
 */
static JsonObject *
query_crispy_host(
	ClawtDaemon *self,
	const gchar *agent_id
){
	ClawtAgent *agent = NULL;
	ClawtComputer *computer = NULL;
	ClawtHostComputer *host = NULL;
	JsonObject *fact = json_object_new();
	const gchar *reason = NULL;
	gboolean isolated = FALSE;

	if (self->agents != NULL && agent_id != NULL)
		agent = clawt_agent_manager_get(self->agents, agent_id);

	if (agent != NULL)
		computer = clawt_agent_get_computer(agent);

	if (computer == NULL || CLAWT_IS_NULL_COMPUTER(computer)) {
		reason = "crispy runs on the agent's own computer, and this agent "
		         "has none";
	} else if (CLAWT_IS_CONTAINER_COMPUTER(computer) ||
	           CLAWT_IS_VM_COMPUTER(computer) ||
	           CLAWT_IS_SSH_COMPUTER(computer)) {
		isolated = TRUE;
	} else if (CLAWT_IS_DISTROBOX_COMPUTER(computer)) {
		reason = "crispy does not run in a distrobox: it shares the "
		         "operator's home directory, and a snippet is native code";
	} else {
		if (CLAWT_IS_HOST_COMPUTER(computer))
			host = CLAWT_HOST_COMPUTER(computer);
		else if (CLAWT_IS_DISPLAY_COMPUTER(computer))
			host = clawt_display_computer_get_host(
				CLAWT_DISPLAY_COMPUTER(computer));

		if (host != NULL &&
		    clawt_sandbox_get_mode(clawt_host_computer_get_sandbox(host)) ==
		        CLAWT_CONFINE_BWRAP)
			isolated = TRUE;
		else if (host != NULL)
			reason = "crispy on a host computer needs confine: bwrap; the "
			         "other modes check the paths a command names, and a "
			         "compiled snippet names none";
		else
			reason = "crispy does not know this kind of computer";
	}

	json_object_set_boolean_member(fact, "isolated", isolated);

	if (reason != NULL)
		json_object_set_string_member(fact, "reason", reason);

	return fact;
}

/* ── venture: as the agent's own connector ───────────────────────── */

/*
 * On the main loop: which server and which token.  The token is the
 * routine agent's own connector token (clawt_venture_query_account()),
 * returned to the worker in the fact and wiped by it after the request.
 */
static JsonObject *
read_venture_account(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	GError      **error
){
	g_autofree gchar *base = NULL;
	g_autofree gchar *token = NULL;
	JsonObject *account;

	if (!clawt_venture_query_account(self->config, agent_id,
	                                 field_text(fields, "connector"), &base,
	                                 &token, error))
		return NULL;

	account = json_object_new();
	json_object_set_string_member(account, "base", base);
	json_object_set_string_member(account, "token", token);
	memset(token, 0, strlen(token));

	return account;
}

/*
 * The count, on the worker: the request blocks for up to the leaf's
 * timeout and runs a private main context, never the daemon's.
 */
static JsonObject *
query_venture(
	ClawtDaemon            *self,
	ClawtConditionContext  *ctx,
	JsonObject             *fields,
	GError                **error
){
	g_autoptr(JsonObject) account = NULL;
	const gchar *type = field_text(fields, "type");
	const gchar *older = field_text(fields, "older_than");
	JsonObject *filter = NULL;
	JsonObject *fact;
	gint64 older_seconds = 0;
	gint64 count = 0;
	gboolean counted;
	gchar *token;

	account = on_main(self, clawt_condition_context_get_agent(ctx), fields,
	                  read_venture_account, error);

	if (account == NULL)
		return NULL;

	if (older != NULL)
		clawt_condition_parse_duration(older, &older_seconds, NULL);

	if (json_object_has_member(fields, "filter"))
		filter = json_object_get_object_member(fields, "filter");

	counted = clawt_venture_query_count(
		json_object_get_string_member(account, "base"),
		json_object_get_string_member(account, "token"),
		type, filter, field_text(fields, "q"), older_seconds,
		clawt_condition_context_get_now(ctx) / G_USEC_PER_SEC,
		clawt_condition_leaf_timeout(fields), ctx->cancellable, &count,
		error);

	/* the token's copy is wiped before the object goes */
	token = (gchar *)json_object_get_string_member(account, "token");

	if (token != NULL)
		memset(token, 0, strlen(token));

	if (!counted)
		return NULL;

	fact = json_object_new();
	json_object_set_int_member(fact, "count", count);
	return fact;
}

/* ── The way in ──────────────────────────────────────────────────── */

gboolean
clawt_daemon_condition_service_query(
	ClawtDaemon            *self,
	ClawtConditionContext  *ctx,
	const gchar            *kind,
	JsonObject             *fields,
	JsonObject            **out_fact,
	GError                **error
){
	*out_fact = NULL;

	if (g_strcmp0(kind, "venture") == 0) {
		*out_fact = query_venture(self, ctx, fields, error);
		return TRUE;
	}

	if (g_strcmp0(kind, "crispy_host") == 0) {
		*out_fact = query_crispy_host(
			self, clawt_condition_context_get_agent(ctx));
		return TRUE;
	}

	return FALSE;
}
