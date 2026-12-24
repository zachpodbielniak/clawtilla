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
#include "usage/clawt-usage-private.h"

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
 * the answer.  When the caller already owns that context (the
 * synchronous clawt_routine_runner_test() a test calls on the loop's own
 * thread), the read is made in place.  routine.test and
 * clawtilla_routine_test run on a worker, which never owns it, so they
 * always take the hand-off.  That cannot deadlock: the loop is not
 * waiting for the worker -- it answers the caller later -- and the one
 * time the main thread does wait for workers, the stop, it cancels them
 * first and this wait ends at the cancel.
 *
 * The call is reference counted and owns everything it reads from, so
 * a worker that gave up waiting leaves nothing behind that the late
 * callback could touch: it sees `abandoned` and returns.
 */
typedef struct {
	gint         refs;
	GMutex       lock;
	GCond        cond;
	gboolean     done;
	gboolean     abandoned;
	gboolean     cancelled;   /* the check's cancellable fired */
	ClawtDaemon *daemon;      /* not owned: it owns every check */
	gchar       *agent_id;
	JsonObject  *fields;      /* reffed */
	gint64       now_us;
	ClawtConditionRead read;
	GDestroyNotify     fact_free;
	gpointer     fact;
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
		call->fact_free(call->fact);

	g_clear_error(&call->error);
	g_free(call);
}

static gboolean
on_main_dispatch(
	gpointer data
){
	OnMainCall *call = data;
	gpointer fact;
	GError *error = NULL;
	gboolean abandoned;

	g_mutex_lock(&call->lock);
	abandoned = call->abandoned;
	g_mutex_unlock(&call->lock);

	if (abandoned)
		return G_SOURCE_REMOVE;

	fact = call->read(call->daemon, call->agent_id, call->fields,
	                  call->now_us, &error);

	g_mutex_lock(&call->lock);
	call->fact = fact;
	call->error = error;
	call->done = TRUE;
	g_cond_signal(&call->cond);
	g_mutex_unlock(&call->lock);

	return G_SOURCE_REMOVE;
}

/* The check was cancelled: wake the worker waiting for the answer. */
static void
on_main_cancelled(
	GCancellable *cancellable,
	gpointer      data
){
	OnMainCall *call = data;

	(void)cancellable;

	g_mutex_lock(&call->lock);
	call->cancelled = TRUE;
	g_cond_signal(&call->cond);
	g_mutex_unlock(&call->lock);
}

gpointer
clawt_daemon_condition_on_main(
	ClawtDaemon         *self,
	const gchar         *agent_id,
	JsonObject          *fields,
	gint64               now_us,
	ClawtConditionRead   read,
	GDestroyNotify       fact_free,
	GCancellable        *cancellable,
	GError             **error
){
	GMainContext *context = self->main_context != NULL
	                        ? self->main_context
	                        : g_main_context_default();
	OnMainCall *call;
	GSource *source;
	gpointer fact = NULL;
	gint64 deadline;
	gulong handler = 0;

	if (g_main_context_is_owner(context))
		return read(self, agent_id, fields, now_us, error);

	if (cancellable != NULL && g_cancellable_is_cancelled(cancellable)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CANCELLED,
		                    "the check was cancelled");
		return NULL;
	}

	call = g_new0(OnMainCall, 1);
	call->refs = 2;   /* this thread's, and the dispatch's */
	g_mutex_init(&call->lock);
	g_cond_init(&call->cond);
	call->daemon = self;
	call->agent_id = g_strdup(agent_id);
	call->fields = (fields != NULL) ? json_object_ref(fields) : NULL;
	call->now_us = now_us;
	call->read = read;
	call->fact_free = fact_free;

	/*
	 * A source, never g_main_context_invoke(): that runs the read on this
	 * thread whenever the process default context is the daemon's and
	 * nobody holds it at that instant.
	 */
	source = g_idle_source_new();
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, on_main_dispatch, call, on_main_call_unref);
	g_source_attach(source, context);
	g_source_unref(source);

	/*
	 * Connected before the lock is taken: g_cancellable_connect() runs
	 * the handler at once when it is already cancelled, and the handler
	 * takes the lock.
	 */
	if (cancellable != NULL)
		handler = g_cancellable_connect(cancellable,
		                                G_CALLBACK(on_main_cancelled), call,
		                                NULL);

	deadline = g_get_monotonic_time() + ON_MAIN_WAIT_SECONDS * G_TIME_SPAN_SECOND;
	g_mutex_lock(&call->lock);

	while (!call->done && !call->cancelled) {
		if (!g_cond_wait_until(&call->cond, &call->lock, deadline))
			break;
	}

	if (call->done) {
		fact = g_steal_pointer(&call->fact);

		if (call->error != NULL)
			g_propagate_error(error, g_steal_pointer(&call->error));
	} else if (call->cancelled) {
		call->abandoned = TRUE;
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CANCELLED,
		                    "the check was cancelled");
	} else {
		call->abandoned = TRUE;
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
		            "the daemon did not answer within %d seconds",
		            ON_MAIN_WAIT_SECONDS);
	}

	g_mutex_unlock(&call->lock);

	/* Outside the lock: a handler running now is waited for, and it locks. */
	if (handler != 0)
		g_cancellable_disconnect(cancellable, handler);

	on_main_call_unref(call);

	return fact;
}

/* The same, for a read whose answer is a fact. */
static JsonObject *
on_main(
	ClawtDaemon         *self,
	const gchar         *agent_id,
	JsonObject          *fields,
	gint64               now_us,
	ClawtConditionRead   read,
	GCancellable        *cancellable,
	GError             **error
){
	return clawt_daemon_condition_on_main(self, agent_id, fields, now_us, read,
	                                      (GDestroyNotify)json_object_unref,
	                                      cancellable, error);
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
static gpointer
read_crispy_host(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	gint64        now_us,
	GError      **error
){
	ClawtAgent *agent = NULL;
	ClawtComputer *computer = NULL;
	ClawtHostComputer *host = NULL;
	JsonObject *fact = json_object_new();
	const gchar *reason = NULL;
	gboolean isolated = FALSE;

	(void)fields;
	(void)now_us;
	(void)error;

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
static gpointer
read_venture_account(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	gint64        now_us,
	GError      **error
){
	g_autofree gchar *base = NULL;
	g_autofree gchar *token = NULL;
	JsonObject *account;

	(void)now_us;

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
	                  clawt_condition_context_get_now(ctx),
	                  read_venture_account, ctx->cancellable, error);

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

/* ── usage: plan windows, the day's spend, a project's budget ────── */

/*
 * The members of the hand-off from read_usage() to read_cost(): where to
 * read the day's spend.  Never a leaf's answer -- read_cost() replaces
 * the object with {"micros": N}.
 */
#define COST_READ_DIRS   "clawtilla.cost.dirs"
#define COST_READ_SINCE  "clawtilla.cost.since"
#define COST_READ_CREDIT "clawtilla.cost.credit"
#define COST_READ_HOME   "clawtilla.cost.home"   /* the whole fleet's */

/*
 * On the main loop: every login's windows (and a refresh started behind
 * the answer, throttled per login), the day's spend, or a project's
 * month.  The leaf compares; the permission check was the leaf's, before
 * it asked.
 */
static gpointer
read_usage(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	gint64        now_us,
	GError      **error
){
	const gchar *measure = field_text(fields, "measure");
	gint64 now = now_us / G_USEC_PER_SEC;
	JsonObject *fact;

	(void)agent_id;

	if (g_strcmp0(measure, "plan") == 0) {
		g_autoptr(JsonNode) snapshot =
			clawt_daemon_provider_usage_snapshot(self, TRUE);

		if (snapshot == NULL || !JSON_NODE_HOLDS_OBJECT(snapshot)) {
			g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			                    "the provider usage could not be read");
			return NULL;
		}

		return json_object_ref(json_node_get_object(snapshot));
	}

	if (g_strcmp0(measure, "cost") == 0) {
		const gchar *one = field_text(fields, "agent");
		g_autoptr(GDateTime) local = g_date_time_new_from_unix_local(now);
		g_autoptr(GDateTime) midnight = NULL;
		GPtrArray *agents;
		JsonArray *dirs;
		gint64 since;
		guint i;

		if (local == NULL) {
			g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			                    "the clock is not a date");
			return NULL;
		}

		/* the local day, as orchestration.daily_fleet_budget_micros counts it */
		midnight = g_date_time_new_local(g_date_time_get_year(local),
		                                 g_date_time_get_month(local),
		                                 g_date_time_get_day_of_month(local),
		                                 0, 0, 0);
		since = g_date_time_to_unix(midnight);

		if (one != NULL && clawt_config_get_agent(self->config, one) == NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			            "there is no agent called %s", one);
			return NULL;
		}

		/*
		 * Where to read, not the read (VENTURE #311): each agent's state
		 * directory and the credit price, from the config on this
		 * thread.  The ledgers themselves are read by query_usage() on
		 * the check's worker -- a directory listing, a stat and a SQLite
		 * read per database, and the media ledger, which do not belong
		 * on the main loop.
		 */
		agents = clawt_config_get_agents(self->config);
		dirs = json_array_new();

		for (i = 0; agents != NULL && i < agents->len; i++) {
			const gchar *id = clawt_agent_config_get_id(
				g_ptr_array_index(agents, i));
			g_autofree gchar *state_dir = NULL;

			if (one != NULL && g_strcmp0(id, one) != 0)
				continue;

			state_dir = clawt_config_agent_state_dir(self->config, id);
			if (state_dir == NULL) {
				json_array_unref(dirs);
				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
				            "%s has no state directory to read", id);
				return NULL;
			}
			json_array_add_string_element(dirs, state_dir);
		}

		fact = json_object_new();
		json_object_set_array_member(fact, COST_READ_DIRS, dirs);
		json_object_set_int_member(fact, COST_READ_SINCE, since);
		json_object_set_int_member(fact, COST_READ_CREDIT,
			clawt_config_get_int(self->config,
			                     "orchestration.meshy_credit_micros"));
		if (one == NULL && self->state_dir != NULL)
			json_object_set_string_member(fact, COST_READ_HOME,
			                              self->state_dir);
		return fact;
	}

	{
		const gchar *id = field_text(fields, "project");
		g_autoptr(ClawtProjectSpec) spec = NULL;
		gint64 spent = 0;

		spec = (id != NULL) ? clawt_config_get_project(self->config, id)
		                    : NULL;

		if (spec == NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			            "there is no project called %s",
			            id != NULL ? id : "(none)");
			return NULL;
		}

		/* never read yet (new since start): ERROR, not a zero */
		if (!clawt_daemon_project_spend_known(self, id, now, &spent)) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			            "project %s's spend is still being read", id);
			return NULL;
		}

		fact = json_object_new();
		json_object_set_int_member(
			fact, "budget_micros",
			(gint64)(spec->monthly_budget_usd * 1000000.0));
		json_object_set_int_member(fact, "spent_micros", spent);
		return fact;
	}
}

/*
 * The day's spend, read here on the check's worker from what
 * read_usage() gathered on the main loop: the same figure the daily caps
 * hold an agent to (clawt_mailbox_router_spend_since_dir()).
 */
static JsonObject *
read_cost(
	JsonObject  *where,
	GError     **error
){
	JsonArray *dirs = json_object_get_array_member(where, COST_READ_DIRS);
	gint64 since = json_object_get_int_member(where, COST_READ_SINCE);
	gint64 credit = json_object_get_int_member(where, COST_READ_CREDIT);
	g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func(g_free);
	gint64 total = 0;
	JsonObject *fact;
	guint i;

	for (i = 0; dirs != NULL && i < json_array_get_length(dirs); i++)
		g_ptr_array_add(all, g_strdup(json_array_get_string_element(dirs, i)));

	/* The cap counts the agents that are gone, so this does. */
	if (json_object_has_member(where, COST_READ_HOME))
		clawt_usage_spent_append(
			json_object_get_string_member(where, COST_READ_HOME), all, since);

	for (i = 0; i < all->len; i++) {
		gint64 micros = 0;

		if (!clawt_mailbox_router_spend_since_dir(
		        g_ptr_array_index(all, i), since, credit,
		        &micros, error))
			return NULL;

		total = (micros > G_MAXINT64 - total) ? G_MAXINT64 : total + micros;
	}

	fact = json_object_new();
	json_object_set_int_member(fact, "micros", total);
	return fact;
}

static JsonObject *
query_usage(
	ClawtDaemon            *self,
	ClawtConditionContext  *ctx,
	JsonObject             *fields,
	GError                **error
){
	JsonObject *fact;
	JsonObject *cost;

	fact = on_main(self, clawt_condition_context_get_agent(ctx), fields,
	               clawt_condition_context_get_now(ctx), read_usage,
	               ctx->cancellable, error);

	if (fact == NULL || !json_object_has_member(fact, COST_READ_DIRS))
		return fact;

	cost = read_cost(fact, error);
	json_object_unref(fact);
	return cost;
}

/* ── integration and connector: what an agent has ────────────────── */

/* The leaf's subject: its `agent`, or the routine's own. */
static const gchar *
subject_of(
	JsonObject  *fields,
	const gchar *agent_id
){
	const gchar *named = field_text(fields, "agent");

	return (named != NULL && *named != '\0') ? named : agent_id;
}

/*
 * The binding called @name among @agent's, by its name or (for an
 * agent's own inline block) its type; of type @type_id when that is
 * not %NULL.
 */
static ClawtIntegrationBinding *
binding_named(
	ClawtConfig *config,
	const gchar *agent_id,
	const gchar *name,
	const gchar *type_id,
	GError     **error
){
	ClawtAgentConfig *agent = clawt_config_get_agent(config, agent_id);
	g_autoptr(GPtrArray) bindings = NULL;
	guint i;

	if (agent == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "there is no agent called %s",
		            agent_id != NULL ? agent_id : "(none)");
		return NULL;
	}

	bindings = clawt_integration_resolve_for_agent(config, agent);

	for (i = 0; bindings != NULL && i < bindings->len; i++) {
		ClawtIntegrationBinding *binding = g_ptr_array_index(bindings, i);
		const gchar *type = clawt_integration_binding_get_info(binding)->id;

		if (type_id != NULL && g_strcmp0(type, type_id) != 0)
			continue;

		if (g_strcmp0(clawt_integration_binding_get_name(binding),
		              name) == 0 ||
		    g_strcmp0(type, name) == 0)
			return clawt_integration_binding_ref(binding);
	}

	return NULL;
}

/*
 * On the main loop.  `exists` is whether anything in the fleet is called
 * that, `bound` whether it reaches the subject, `enabled` whether its
 * instance is switched on (an inline block is on by being there).
 */
static gpointer
read_integration(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	gint64        now_us,
	GError      **error
){
	const gchar *name = field_text(fields, "integration");
	const gchar *subject = subject_of(fields, agent_id);
	g_autoptr(ClawtIntegrationBinding) binding = NULL;
	g_autoptr(GError) local = NULL;
	ClawtIntegrationConfig *instance;
	JsonObject *fact;

	(void)now_us;

	binding = binding_named(self->config, subject, name, NULL, &local);

	if (local != NULL) {
		g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}

	instance = clawt_config_get_integration(self->config, name);
	fact = json_object_new();
	json_object_set_boolean_member(fact, "exists",
	                               binding != NULL || instance != NULL);
	json_object_set_boolean_member(fact, "bound", binding != NULL);
	json_object_set_boolean_member(
		fact, "enabled",
		instance != NULL ? clawt_integration_config_get_enabled(instance)
		                 : binding != NULL);
	return fact;
}

/*
 * On the main loop.  Everything about the credential except the
 * credential, as connector.list reports it: whether a token is there,
 * when it stops working, whether it can renew itself.
 */
static gpointer
read_connector(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	gint64        now_us,
	GError      **error
){
	const gchar *name = field_text(fields, "connector");
	const gchar *subject = subject_of(fields, agent_id);
	g_autoptr(ClawtIntegrationBinding) binding = NULL;
	g_autoptr(ClawtOauthToken) token = NULL;
	g_autoptr(GError) local = NULL;
	ClawtIntegrationConfig *instance;
	JsonObject *fact;

	(void)now_us;

	binding = binding_named(self->config, subject, name, "connector", &local);

	if (local != NULL) {
		g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}

	instance = clawt_config_get_integration(self->config, name);

	if (instance != NULL &&
	    g_strcmp0(clawt_integration_config_get_type_id(instance),
	              "connector") != 0)
		instance = NULL;

	fact = json_object_new();
	json_object_set_boolean_member(fact, "exists",
	                               binding != NULL || instance != NULL);
	json_object_set_boolean_member(fact, "bound", binding != NULL);
	json_object_set_boolean_member(
		fact, "enabled",
		instance != NULL ? clawt_integration_config_get_enabled(instance)
		                 : binding != NULL);

	token = (binding != NULL)
	        ? clawt_connector_load_token(binding, NULL, NULL) : NULL;

	json_object_set_boolean_member(fact, "connected",
	                               token != NULL &&
	                               token->access_token != NULL &&
	                               *token->access_token != '\0');
	json_object_set_int_member(fact, "expires_at",
	                           token != NULL ? token->expires_at : 0);
	json_object_set_boolean_member(fact, "renewable",
	                               token != NULL &&
	                               token->refresh_token != NULL);
	return fact;
}

static JsonObject *
query_integration(
	ClawtDaemon            *self,
	ClawtConditionContext  *ctx,
	const gchar            *fact,
	JsonObject             *fields,
	GError                **error
){
	return on_main(self, clawt_condition_context_get_agent(ctx), fields,
	               clawt_condition_context_get_now(ctx),
	               g_strcmp0(fact, "connector") == 0 ? read_connector
	                                                 : read_integration,
	               ctx->cancellable, error);
}

/* ── inbox: a message the agent is waiting for ──────────────────── */

/*
 * On the main loop: the store, never the mail service -- a wait ticks
 * every few seconds and the inbox service already keeps the store
 * current from its push stream.  Reading claims nothing: a check that
 * wakes nobody must leave the mail its own wake.
 * clawt_daemon_condition_claim_mail() is what claims it.
 */
static gpointer
read_inbox(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	gint64        now_us,
	GError      **error
){
	const gchar *label_text = field_text(fields, "inbox");
	const gchar *within = field_text(fields, "within");
	g_autofree gchar *label = NULL;
	g_autoptr(GPtrArray) labels = NULL;
	gint64 seconds = 3600;
	JsonObject *match;
	JsonObject *fact;

	if (self->inbox_service == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		            "inboxes are not running in this daemon");
		return NULL;
	}

	if (label_text != NULL && *label_text != '\0')
		label = clawt_inbox_label_slug(label_text);
	if (within != NULL)
		clawt_condition_parse_duration(within, &seconds, NULL);

	fact = json_object_new();
	labels = clawt_inbox_service_labels_for(self->inbox_service, agent_id);
	json_object_set_boolean_member(fact, "has_inbox",
		label != NULL
		? clawt_inbox_service_get_backend(self->inbox_service, agent_id,
		                                  label) != NULL
		: labels->len > 0);

	match = clawt_inbox_store_find(self->inbox_store, agent_id, label,
	                               field_text(fields, "from"),
	                               field_text(fields, "subject"),
	                               now_us - seconds * G_USEC_PER_SEC);
	json_object_set_boolean_member(fact, "found", match != NULL);
	if (match != NULL) {
		GList *members = json_object_get_members(match);
		GList *l;

		for (l = members; l != NULL; l = l->next)
			json_object_set_string_member(fact, l->data,
				json_object_get_string_member(match, l->data));
		g_list_free(members);
		json_object_unref(match);
	}

	return fact;
}

void
clawt_daemon_condition_claim_mail(
	ClawtDaemon *self,
	const gchar *agent_id,
	JsonNode    *eval
){
	JsonObject *object = eval != NULL && JSON_NODE_HOLDS_OBJECT(eval)
		? json_node_get_object(eval) : NULL;
	JsonNode *node = object != NULL
		? json_object_get_member(object, "leaves") : NULL;
	JsonArray *leaves;
	guint i;

	if (self->inbox_store == NULL || agent_id == NULL || node == NULL ||
	    !JSON_NODE_HOLDS_ARRAY(node))
		return;

	leaves = json_node_get_array(node);

	for (i = 0; i < json_array_get_length(leaves); i++) {
		JsonObject *leaf = json_array_get_object_element(leaves, i);
		JsonNode *value;
		JsonObject *mail;

		if (leaf == NULL ||
		    g_strcmp0(field_text(leaf, "kind"), "inbox") != 0 ||
		    g_strcmp0(field_text(leaf, "result"), "true") != 0)
			continue;

		value = json_object_get_member(leaf, "value");
		mail = value != NULL && JSON_NODE_HOLDS_OBJECT(value)
			? json_node_get_object(value) : NULL;

		if (mail == NULL || field_text(mail, "inbox") == NULL ||
		    field_text(mail, "id") == NULL)
			continue;

		clawt_inbox_store_claim(self->inbox_store, agent_id,
		                        field_text(mail, "inbox"),
		                        field_text(mail, "id"), NULL);
	}
}

void
clawt_daemon_condition_fired(
	ClawtRoutineRunner *runner,
	const gchar        *routine_id,
	const gchar        *agent_id,
	JsonNode           *eval,
	gpointer            user_data
){
	(void)runner;
	(void)routine_id;

	clawt_daemon_condition_claim_mail(user_data, agent_id, eval);
}

/* ── The way in ──────────────────────────────────────────────────── */

gboolean
clawt_daemon_condition_service_query(
	ClawtDaemon            *self,
	ClawtConditionContext  *ctx,
	const gchar            *fact,
	JsonObject             *fields,
	JsonObject            **out_fact,
	GError                **error
){
	*out_fact = NULL;

	if (g_strcmp0(fact, "integration") == 0 ||
	    g_strcmp0(fact, "connector") == 0) {
		*out_fact = query_integration(self, ctx, fact, fields, error);
		return TRUE;
	}

	if (g_strcmp0(fact, "usage") == 0) {
		*out_fact = query_usage(self, ctx, fields, error);
		return TRUE;
	}

	if (g_strcmp0(fact, "inbox") == 0) {
		*out_fact = on_main(self, clawt_condition_context_get_agent(ctx),
		                    fields, clawt_condition_context_get_now(ctx),
		                    read_inbox, ctx->cancellable, error);
		return TRUE;
	}

	if (g_strcmp0(fact, "venture") == 0) {
		*out_fact = query_venture(self, ctx, fields, error);
		return TRUE;
	}

	if (g_strcmp0(fact, "crispy_host") == 0) {
		*out_fact = on_main(self, clawt_condition_context_get_agent(ctx),
		                    fields, clawt_condition_context_get_now(ctx),
		                    read_crispy_host, ctx->cancellable, error);
		return TRUE;
	}

	return FALSE;
}
