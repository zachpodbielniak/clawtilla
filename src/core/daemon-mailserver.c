/*
 * daemon-mailserver.c - The fleet's Stalwart, as the daemon runs it, and
 * the client surface for it: mailserver.*
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * `mailserver.mode: managed` runs Stalwart in rootless podman through a
 * #ClawtBroker with the mail-server flavour, so it is pulled, started,
 * watched and restarted exactly as the integration broker is.  Each time
 * it comes up healthy the daemon configures it over JMAP: the first time
 * that finishes Stalwart's own first-run setup and restarts it; after
 * that it makes mailserver.domain if it is missing and writes the relay
 * route.  `external` runs nothing and administers somebody else's
 * server with mailserver.admin; `off` is neither.
 *
 * No IPC handler here waits on the network: status is memory, and every
 * verb that must call Stalwart is deferred.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"
#include "clawt-http.h"

#include <string.h>

/* ── The administrator ───────────────────────────────────────────── */

ClawtSecretRef *
clawt_daemon_mailserver_admin_ref(
	ClawtDaemon *self
){
	g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

	if (clawt_mailserver_get_mode(self->config) != CLAWT_MAIL_SERVER_EXTERNAL)
		return NULL;

	return clawt_config_get_secret(self->config, "mailserver.admin");
}

/*
 * An administrator's Authorization for whichever server the fleet has.
 * Managed: the recovery administrator clawtilla generated.  External:
 * mailserver.admin_user with mailserver.admin, which a request asks for
 * first (clawt_daemon_secret_defer()): it is only read here.
 */
static gchar *
admin_authorization(
	ClawtDaemon  *self,
	GError      **error
){
	g_autofree gchar *password = NULL;
	const gchar *user = "admin";

	switch (clawt_mailserver_get_mode(self->config)) {
	case CLAWT_MAIL_SERVER_OFF:
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		            "mailserver.mode is off, so there is no server to "
		            "administer; set it to managed or external");
		return NULL;

	case CLAWT_MAIL_SERVER_MANAGED:
		password = clawt_mailserver_admin_password(self->state_dir, error);
		if (password == NULL) {
			g_prefix_error(error, "the managed server's administrator "
			               "password (made at its first start): ");
			return NULL;
		}
		break;

	case CLAWT_MAIL_SERVER_EXTERNAL: {
		g_autoptr(ClawtSecretRef) ref =
			clawt_daemon_mailserver_admin_ref(self);
		const gchar *named = clawt_config_get_string(self->config,
		                                             "mailserver.admin_user");

		if (ref == NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			            "mailserver.admin is not set, so clawtilla cannot "
			            "make accounts on that server; give each agent's "
			            "stalwart integration its own username and token");
			return NULL;
		}
		password = clawt_daemon_secret_read(self, ref, "mailserver.admin",
		                                    error);
		if (password == NULL) {
			g_prefix_error(error, "mailserver.admin: ");
			return NULL;
		}
		g_strstrip(password);
		if (named != NULL && *named != '\0')
			user = named;
		break;
	}
	}

	{
		gchar *header = clawt_inbox_jmap_authorization_for(user, password);

		memset(password, 0, strlen(password));
		return header;
	}
}

/* The session every admin request goes out on, made on our context. */
static SoupSession *
admin_session(
	ClawtDaemon *self
){
	if (self->mailserver_session == NULL) {
		g_main_context_push_thread_default(self->main_context);
		self->mailserver_session = self->inbox_session_factory != NULL
			? self->inbox_session_factory(self)
			: clawt_http_session_new_with_options("timeout", 60, NULL);
		g_main_context_pop_thread_default(self->main_context);
	}
	return self->mailserver_session;
}

/* ── Configuring a managed server ────────────────────────────────── */

static void configure_now(ClawtDaemon *self);

static void
on_configured(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	ClawtDaemon *self = data;
	g_autoptr(GError) error = NULL;
	gboolean needs_restart = FALSE;

	(void)source;

	self->mailserver_configuring = FALSE;

	if (!clawt_mailserver_configure_finish(result, &needs_restart, &error)) {
		g_free(self->mailserver_note);
		self->mailserver_note = g_strdup_printf("not configured: %s",
		                                        error->message);
		g_warning("mailserver: %s", self->mailserver_note);
	} else if (needs_restart) {
		/* the first-run setup is written; the mail listeners need a restart */
		g_free(self->mailserver_note);
		self->mailserver_note = g_strdup("first-run setup finished; restarting");
		g_message("mailserver: Stalwart's first-run setup is done; restarting it");
		if (self->mailserver != NULL)
			clawt_broker_restart(self->mailserver);
	} else {
		g_clear_pointer(&self->mailserver_note, g_free);
		self->mailserver_configured = TRUE;
	}

	if (self->bus != NULL)
		clawt_event_bus_emit(self->bus, "mailserver.changed", "configured");

	/* an inbox that failed against a server not yet up is built now */
	clawt_daemon_inbox_sync(self, FALSE);
}

static void
configure_now(
	ClawtDaemon *self
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *authorization = NULL;
	g_autofree gchar *base = NULL;
	ClawtMailServerSetup setup;
	const gchar *relay_host;

	if (self->mailserver_configuring)
		return;

	authorization = admin_authorization(self, &error);
	base = authorization != NULL ? clawt_daemon_mailserver_jmap_url(self, &error)
	                             : NULL;
	if (base == NULL) {
		g_warning("mailserver: %s", error->message);
		return;
	}

	memset(&setup, 0, sizeof(setup));
	setup.domain = clawt_config_get_string(self->config, "mailserver.domain");
	relay_host = clawt_config_get_string(self->config, "mailserver.relay_host");
	if (relay_host != NULL && *relay_host != '\0') {
		g_autoptr(ClawtSecretRef) ref = clawt_config_get_secret(
			self->config, "mailserver.relay_password");

		setup.relay_host = relay_host;
		setup.relay_port = clawt_config_get_int(self->config,
		                                        "mailserver.relay_port");
		setup.relay_username = clawt_config_get_string(self->config,
		                                               "mailserver.relay_username");
		/* the spec put the value in this variable; Stalwart reads it there */
		setup.relay_secret_env = ref != NULL ? "CLAWT_RELAY_PASSWORD" : NULL;
	}

	self->mailserver_configuring = TRUE;
	g_main_context_push_thread_default(self->main_context);
	clawt_mailserver_configure_async(admin_session(self), base, authorization,
	                                 &setup, NULL, on_configured, self);
	g_main_context_pop_thread_default(self->main_context);
}

/*
 * Every move is announced, and each arrival at running configures it:
 * the first run after a fresh volume is the bootstrap, every later one
 * applies what changed in mailserver.* since.
 */
static void
on_mailserver_changed(
	ClawtBroker *broker,
	gpointer     user_data
){
	ClawtDaemon *self = user_data;
	ClawtBrokerState state = clawt_broker_get_state(broker);

	if (self->bus != NULL)
		clawt_event_bus_emit(self->bus, "mailserver.changed",
		                     clawt_enum_to_nick(CLAWT_TYPE_BROKER_STATE,
		                                        (gint)state));

	if (state == CLAWT_BROKER_STATE_RUNNING)
		configure_now(self);
	else if (state != CLAWT_BROKER_STATE_STARTING)
		self->mailserver_configured = FALSE;
}

/* Made on first need, so a fleet without the mode never has one. */
static ClawtBroker *
ensure_mailserver(
	ClawtDaemon *self
){
	if (self->mailserver == NULL) {
		self->mailserver = clawt_broker_new_flavoured(self->pod_bridge,
		                                              self->main_context,
		                                              clawt_mailserver_flavour());
		g_signal_connect(self->mailserver, "changed",
		                 G_CALLBACK(on_mailserver_changed), self);
	}

	clawt_broker_set_config(self->mailserver, self->config, self->state_dir);
	return self->mailserver;
}

/*
 * A running server after a reload.  A changed relay password or port
 * restarts it, and the arrival at running then configures it; anything else is
 * configured in place.
 */
static void
on_mailserver_refreshed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ClawtDaemon *self = user_data;
	ClawtBroker *broker = CLAWT_BROKER(source);
	g_autoptr(GError) error = NULL;
	gboolean restarting = clawt_broker_refresh_finish(broker, result, &error);

	if (error != NULL)
		g_warning("mailserver: %s; it keeps running as it is", error->message);

	/* the daemon let go of it, or it is on its way down and up */
	if (self->mailserver == broker && !restarting &&
	    clawt_broker_get_state(broker) == CLAWT_BROKER_STATE_RUNNING)
		configure_now(self);

	g_object_unref(self);
}

void
clawt_daemon_mailserver_sync(
	ClawtDaemon *self,
	gboolean     reread
){
	ClawtBrokerState state;
	ClawtMailServerMode mode;

	if (self->config == NULL)
		return;

	mode = clawt_mailserver_get_mode(self->config);

	if (mode != CLAWT_MAIL_SERVER_MANAGED) {
		/* turned off or made external while it ran: stop it, keep its volumes */
		if (self->mailserver == NULL)
			return;
		clawt_broker_set_config(self->mailserver, self->config, self->state_dir);
		state = clawt_broker_get_state(self->mailserver);
		if (state == CLAWT_BROKER_STATE_STARTING ||
		    state == CLAWT_BROKER_STATE_RUNNING ||
		    state == CLAWT_BROKER_STATE_ERROR)
			clawt_broker_stop(self->mailserver);
		return;
	}

	state = clawt_broker_get_state(ensure_mailserver(self));
	if (state == CLAWT_BROKER_STATE_STOPPED ||
	    state == CLAWT_BROKER_STATE_DISABLED)
		clawt_broker_start(self->mailserver);
	else if (state == CLAWT_BROKER_STATE_RUNNING)
		/* a reload that changed the domain or the relay applies it now */
		clawt_broker_refresh_async(self->mailserver, reread,
		                           on_mailserver_refreshed,
		                           g_object_ref(self));
}

void
clawt_daemon_mailserver_stop(
	ClawtDaemon *self
){
	if (self->mailserver != NULL)
		clawt_broker_stop_sync(self->mailserver);
}

void
clawt_daemon_mailserver_release(
	ClawtDaemon *self
){
	if (self->mailserver != NULL) {
		g_signal_handlers_disconnect_by_data(self->mailserver, self);
		g_clear_object(&self->mailserver);
	}
	if (self->mailserver_session != NULL)
		soup_session_abort(self->mailserver_session);
	g_clear_object(&self->mailserver_session);
	g_clear_pointer(&self->mailserver_note, g_free);
}

/* ── Accounts, for inbox provisioning ────────────────────────────── */

typedef struct {
	gchar *password;
	gchar *address;
} AccountJob;

static void
account_job_free(
	gpointer data
){
	AccountJob *job = data;

	if (job->password != NULL)
		memset(job->password, 0, strlen(job->password));
	g_free(job->password);
	g_free(job->address);
	g_free(job);
}

static void
on_account_made(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	AccountJob *job = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;

	(void)source;

	job->address = clawt_mailserver_create_account_finish(result, &error);
	if (job->address == NULL)
		g_task_return_error(task, g_steal_pointer(&error));
	else
		g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

void
clawt_daemon_mailserver_provision_async(
	ClawtDaemon         *self,
	const gchar         *name,
	const gchar         *domain,
	const gchar         *display_name,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	AccountJob *job;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *authorization = NULL;
	g_autofree gchar *base = NULL;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	(void)display_name;

	g_main_context_push_thread_default(self->main_context);
	task = g_task_new(NULL, NULL, callback, user_data);
	g_main_context_pop_thread_default(self->main_context);

	job = g_new0(AccountJob, 1);
	g_task_set_task_data(task, job, account_job_free);

	if (domain == NULL || *domain == '\0')
		domain = clawt_config_get_string(self->config, "mailserver.domain");

	authorization = admin_authorization(self, &error);
	base = authorization != NULL ? clawt_daemon_mailserver_jmap_url(self, &error)
	                             : NULL;
	job->password = base != NULL ? clawt_mailserver_generate_password(&error) : NULL;

	if (job->password == NULL || domain == NULL || *domain == '\0') {
		if (error == NULL)
			error = g_error_new(CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			                    "no domain to make the account on: set "
			                    "mailserver.domain or the integration's domain");
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	if (clawt_mailserver_get_mode(self->config) == CLAWT_MAIL_SERVER_MANAGED &&
	    !self->mailserver_configured) {
		g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
		                        "the fleet's mail server is not up yet (`clawtilla "
		                        "mailserver status` says why); try again when it "
		                        "is running");
		g_object_unref(task);
		return;
	}

	g_main_context_push_thread_default(self->main_context);
	clawt_mailserver_create_account_async(admin_session(self), base,
	                                      authorization, name, domain,
	                                      job->password, NULL, on_account_made,
	                                      task);
	g_main_context_pop_thread_default(self->main_context);
}

gboolean
clawt_daemon_mailserver_provision_finish(
	GAsyncResult  *result,
	gchar        **address,
	gchar        **login,
	gchar        **secret,
	GError       **error
){
	AccountJob *job = g_task_get_task_data(G_TASK(result));

	if (!g_task_propagate_boolean(G_TASK(result), error))
		return FALSE;

	/* Stalwart signs a user in by the full address */
	*address = g_strdup(job->address);
	*login = g_strdup(job->address);
	*secret = g_strdup(job->password);
	return TRUE;
}

/* ── IPC ─────────────────────────────────────────────────────────── */

static JsonNode *
status_reply(
	ClawtDaemon *self,
	JsonNode    *request
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autofree gchar *url = NULL;
	g_autoptr(GError) error = NULL;
	ClawtMailServerMode mode = clawt_mailserver_get_mode(self->config);
	ClawtBrokerState state = CLAWT_BROKER_STATE_DISABLED;
	const gchar *domain = clawt_config_get_string(self->config,
	                                              "mailserver.domain");
	const gchar *relay = clawt_config_get_string(self->config,
	                                             "mailserver.relay_host");

	if (mode == CLAWT_MAIL_SERVER_MANAGED && self->mailserver != NULL)
		state = clawt_broker_get_state(self->mailserver);
	url = mode != CLAWT_MAIL_SERVER_OFF
		? clawt_daemon_mailserver_jmap_url(self, &error) : NULL;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "mode");
	json_builder_add_string_value(builder,
		clawt_enum_to_nick(CLAWT_TYPE_MAIL_SERVER_MODE, (gint)mode));
	json_builder_set_member_name(builder, "state");
	json_builder_add_string_value(builder,
		mode == CLAWT_MAIL_SERVER_MANAGED
		? clawt_enum_to_nick(CLAWT_TYPE_BROKER_STATE, (gint)state)
		: mode == CLAWT_MAIL_SERVER_EXTERNAL ? "external" : "off");
	json_builder_set_member_name(builder, "label");
	json_builder_add_string_value(builder,
		mode == CLAWT_MAIL_SERVER_MANAGED ? clawt_broker_state_label(state)
		: mode == CLAWT_MAIL_SERVER_EXTERNAL ? "Somebody else's server" : "Off");
	json_builder_set_member_name(builder, "detail");
	if (mode == CLAWT_MAIL_SERVER_MANAGED && self->mailserver != NULL &&
	    clawt_broker_get_detail(self->mailserver) != NULL)
		json_builder_add_string_value(builder,
		                              clawt_broker_get_detail(self->mailserver));
	else
		json_builder_add_null_value(builder);
	json_builder_set_member_name(builder, "note");
	if (self->mailserver_note != NULL)
		json_builder_add_string_value(builder, self->mailserver_note);
	else
		json_builder_add_null_value(builder);
	json_builder_set_member_name(builder, "configured");
	json_builder_add_boolean_value(builder, self->mailserver_configured);
	json_builder_set_member_name(builder, "url");
	if (url != NULL)
		json_builder_add_string_value(builder, url);
	else
		json_builder_add_null_value(builder);
	json_builder_set_member_name(builder, "domain");
	json_builder_add_string_value(builder, domain != NULL ? domain : "");
	json_builder_set_member_name(builder, "relay");
	json_builder_add_string_value(builder, relay != NULL ? relay : "");
	json_builder_set_member_name(builder, "restarts");
	json_builder_add_int_value(builder, self->mailserver != NULL
	                           ? clawt_broker_get_restarts(self->mailserver) : 0);
	json_builder_end_object(builder);

	return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

typedef struct {
	ClawtDaemon     *daemon;
	ClawtIpcPending *pending;
} Job;

static void
on_dns(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Job *job = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *zone = NULL;
	JsonNode *request = clawt_ipc_pending_get_request(job->pending);

	(void)source;

	zone = clawt_mailserver_dns_finish(result, &error);
	if (zone == NULL)
		clawt_ipc_pending_respond(job->pending,
		                          clawt_ipc_error_new(request, error->code,
		                                              error->message));
	else {
		g_autoptr(JsonBuilder) builder = json_builder_new();

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "zone");
		json_builder_add_string_value(builder, zone);
		json_builder_end_object(builder);
		clawt_ipc_pending_respond(job->pending,
		                          clawt_ipc_response_new(request,
		                                                 json_builder_get_root(builder)));
	}
	g_free(job);
}

static void
on_logs(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Job *job = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	JsonNode *request = clawt_ipc_pending_get_request(job->pending);

	text = clawt_broker_logs_finish(CLAWT_BROKER(source), result, &error);
	if (text == NULL)
		clawt_ipc_pending_respond(job->pending,
		                          clawt_ipc_error_new(request, error->code,
		                                              error->message));
	else {
		g_autoptr(JsonBuilder) builder = json_builder_new();

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "logs");
		json_builder_add_string_value(builder, text);
		json_builder_end_object(builder);
		clawt_ipc_pending_respond(job->pending,
		                          clawt_ipc_response_new(request,
		                                                 json_builder_get_root(builder)));
	}
	g_free(job);
}

JsonNode *
clawt_daemon_handle_mailserver(
	ClawtDaemon  *self,
	const gchar  *kind,
	JsonNode     *request,
	JsonObject   *payload,
	gboolean     *handled
){
	ClawtMailServerMode mode;

	(void)payload;
	*handled = TRUE;

	if (!g_str_has_prefix(kind, "mailserver.")) {
		*handled = FALSE;
		return NULL;
	}

	mode = clawt_mailserver_get_mode(self->config);

	if (g_strcmp0(kind, "mailserver.status") == 0)
		return status_reply(self, request);

	if (g_strcmp0(kind, "mailserver.start") == 0 ||
	    g_strcmp0(kind, "mailserver.restart") == 0 ||
	    g_strcmp0(kind, "mailserver.stop") == 0 ||
	    g_strcmp0(kind, "mailserver.logs") == 0) {
		if (mode != CLAWT_MAIL_SERVER_MANAGED)
			return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
			                           "clawtilla runs the mail server only with "
			                           "`mailserver.mode: managed`");

		if (g_strcmp0(kind, "mailserver.start") == 0)
			clawt_broker_start(ensure_mailserver(self));
		else if (g_strcmp0(kind, "mailserver.restart") == 0)
			clawt_broker_restart(ensure_mailserver(self));
		else if (g_strcmp0(kind, "mailserver.stop") == 0)
			clawt_broker_stop(ensure_mailserver(self));
		else {
			Job *job = g_new0(Job, 1);

			job->daemon = self;
			job->pending = clawt_ipc_server_defer(self->ipc_server, request);
			if (job->pending == NULL) {
				g_free(job);
				return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
				                           "this request cannot be answered later");
			}
			clawt_broker_logs_async(ensure_mailserver(self), NULL, on_logs, job);
			return NULL;
		}
		return status_reply(self, request);
	}

	/* the records to publish: asked of Stalwart, so deferred */
	if (g_strcmp0(kind, "mailserver.dns") == 0) {
		g_autoptr(GError) error = NULL;
		g_autoptr(ClawtSecretRef) admin =
			clawt_daemon_mailserver_admin_ref(self);
		g_autofree gchar *authorization = NULL;
		g_autofree gchar *base = NULL;
		JsonNode *later = NULL;
		Job *job;

		if (clawt_daemon_secret_defer(self, request, admin,
		                              "mailserver.admin", &later))
			return later;

		authorization = admin_authorization(self, &error);
		base = authorization != NULL
			? clawt_daemon_mailserver_jmap_url(self, &error) : NULL;
		if (base == NULL)
			return clawt_ipc_error_new(request, error->code, error->message);

		job = g_new0(Job, 1);
		job->daemon = self;
		job->pending = clawt_ipc_server_defer(self->ipc_server, request);
		if (job->pending == NULL) {
			g_free(job);
			return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
			                           "this request cannot be answered later");
		}

		g_main_context_push_thread_default(self->main_context);
		clawt_mailserver_dns_async(admin_session(self), base, authorization,
		                           clawt_config_get_string(self->config,
		                                                   "mailserver.domain"),
		                           NULL, on_dns, job);
		g_main_context_pop_thread_default(self->main_context);
		return NULL;
	}

	return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
	                           "there is no such mailserver request");
}
