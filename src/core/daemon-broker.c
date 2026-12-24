/*
 * daemon-broker.c - The integration broker, as the daemon runs it, and
 * the client surface for it: broker.*
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Started when the daemon starts with `broker.enabled` on, or when a
 * reload turns it on; stopped with the daemon.  Never waited on: a start
 * pulls an image of several hundred megabytes, so it answers at once and
 * `broker.status` says starting until the gateway answers its health
 * check.  A fleet with the key off makes no broker object at all, so
 * `make test` -- whose fixtures start daemons by the hundred -- never
 * reaches podman for a feature none of them use.
 */

#include "clawtilla.h"

#include <string.h>

#include <glib/gstdio.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

static void serve_reconcile(ClawtDaemon *self);
static gchar *handler_path(ClawtDaemon *self);

/*
 * Every move is announced, so a client drawing the Broker row redraws
 * when it starts, comes up, fails or stops.
 */
static void
on_broker_changed(
	ClawtBroker *broker,
	gpointer     user_data
){
	ClawtDaemon *self = user_data;

	if (self->bus != NULL)
		clawt_event_bus_emit(self->bus, "broker.changed",
		                     clawt_enum_to_nick(
		                         CLAWT_TYPE_BROKER_STATE,
		                         (gint)clawt_broker_get_state(broker)));
}

/* Made on first need, so a fleet without the broker never has one. */
static ClawtBroker *
ensure_broker(
	ClawtDaemon *self
){
	if (self->broker == NULL) {
		self->broker = clawt_broker_new(self->pod_bridge,
		                                self->main_context);
		g_signal_connect(self->broker, "changed",
		                 G_CALLBACK(on_broker_changed), self);
	}

	clawt_broker_set_config(self->broker, self->config, self->state_dir);

	return self->broker;
}

void
clawt_daemon_broker_sync(
	ClawtDaemon *self
){
	ClawtBrokerState state;

	if (self->config == NULL)
		return;

	/*
	 * Before the start, so a URL Serve no longer backs is taken back
	 * first; asynchronous, so the start never waits on tailscaled.  A
	 * fleet that never asked for either key, with nothing of ours left in
	 * tailscaled, asks tailscaled nothing.
	 */
	{
		const gchar *url = clawt_config_get_string(self->config,
		                                           "broker.public_url");
		g_autofree gchar *path = handler_path(self);

		if (clawt_config_get_boolean(self->config, "broker.serve") ||
		    (url != NULL && *url != '\0') ||
		    g_file_test(path, G_FILE_TEST_EXISTS) ||
		    self->broker_serve_state != NULL)
			serve_reconcile(self);
	}

	if (!clawt_config_get_boolean(self->config, "broker.enabled")) {
		/* Turned off while it ran: stop it, and keep what it holds. */
		if (self->broker == NULL)
			return;

		clawt_broker_set_config(self->broker, self->config, self->state_dir);
		state = clawt_broker_get_state(self->broker);

		if (state == CLAWT_BROKER_STATE_STARTING ||
		    state == CLAWT_BROKER_STATE_RUNNING ||
		    state == CLAWT_BROKER_STATE_ERROR)
			clawt_broker_stop(self->broker);

		return;
	}

	/*
	 * On, and not running: start it.  A broker that failed stays failed
	 * until somebody presses start -- a reload for an unrelated edit is
	 * not a request to try again.
	 */
	state = clawt_broker_get_state(ensure_broker(self));

	if (state == CLAWT_BROKER_STATE_STOPPED ||
	    state == CLAWT_BROKER_STATE_DISABLED)
		clawt_broker_start(self->broker);
}

/*
 * No more rechecks, and everybody waiting on one is told.  A pending
 * freed without its reply leaves the client waiting out its timeout, and
 * holds its connection for ever.
 */
static void
clawt_daemon_broker_serve_teardown(
	ClawtDaemon *self
){
	g_autoptr(GPtrArray) waiting =
		g_steal_pointer(&self->broker_serve_waiting);
	guint i;

	/* a cancelled job's callback touches nothing but its own memory */
	if (self->broker_serve_cancel != NULL)
		g_cancellable_cancel(self->broker_serve_cancel);

	g_clear_object(&self->broker_serve_cancel);
	self->broker_serve_busy = FALSE;
	self->broker_serve_again = FALSE;

	if (self->broker_serve_recheck != NULL) {
		g_source_destroy(self->broker_serve_recheck);
		g_clear_pointer(&self->broker_serve_recheck, g_source_unref);
	}

	for (i = 0; waiting != NULL && i < waiting->len; i++) {
		ClawtIpcPending *pending = g_ptr_array_index(waiting, i);

		clawt_ipc_pending_respond(pending, clawt_ipc_error_new(
			clawt_ipc_pending_get_request(pending),
			CLAWT_ERROR_NOT_CONNECTED,
			"the daemon is stopping; ask again once it is back"));
	}
}

void
clawt_daemon_broker_stop(
	ClawtDaemon *self
){
	clawt_daemon_broker_serve_teardown(self);

	if (self->broker == NULL)
		return;

	clawt_broker_stop_sync(self->broker);
}

void
clawt_daemon_broker_release(
	ClawtDaemon *self
){
	clawt_daemon_broker_serve_teardown(self);
	g_clear_pointer(&self->broker_serve_state, g_free);
	g_clear_pointer(&self->broker_serve_detail, g_free);

	if (self->broker == NULL)
		return;

	g_signal_handlers_disconnect_by_data(self->broker, self);
	g_clear_object(&self->broker);
}

JsonNode *
clawt_daemon_broker_refuse_managed(
	ClawtDaemon *self,
	JsonNode    *request,
	const gchar *name
){
	ClawtIntegrationConfig *instance;

	if (name == NULL || self->config == NULL)
		return NULL;

	instance = clawt_config_get_integration(self->config, name);

	if (instance == NULL || !clawt_integration_config_is_managed(instance))
		return NULL;

	/*
	 * Refused where it arrives.  An edit to a connector made from the
	 * config would be accepted, written into a node no save reaches, and
	 * gone at the next reload -- reported as done and never done.
	 */
	{
		g_autofree gchar *message = g_strdup_printf(
			"'%s' is the integration broker's connector, made by "
			"clawtilla from broker.* and the agent's broker_server; "
			"change those, or store its key with `clawtilla broker key`",
			name);

		return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
		                           message);
	}
}

/* ── broker.serve: the dashboard on the tailnet, over https ── */

/*
 * How long a Funnel turned on for the port can go unnoticed.  Three small
 * requests over a unix socket, so it is often.
 */
#define SERVE_RECHECK_SECONDS (5)
#define SERVE_HANDLER_FILE "serve-handler"

static JsonNode *status_reply(ClawtDaemon *self, JsonNode *request);

/* What the handler proxies to: the dashboard, which proxies the API. */
static gchar *
serve_target(
	ClawtConfig *config
){
	const gchar *key =
		(clawt_broker_get_type_value(config) == CLAWT_BROKER_JENTIC)
		? "broker.port" : "broker.dashboard_port";

	return g_strdup_printf("http://127.0.0.1:%" G_GINT64_FORMAT,
	                       clawt_config_get_int(config, key));
}

/*
 * The handler this daemon last put in tailscaled, remembered on disk: a
 * port or target changed while the daemon was down still finds the old
 * one to take back.
 */
static gchar *
handler_path(
	ClawtDaemon *self
){
	g_autofree gchar *dir = clawt_broker_dir(self->state_dir);

	return g_build_filename(dir, SERVE_HANDLER_FILE, NULL);
}

static gboolean
handler_read(
	ClawtDaemon  *self,
	guint        *port,
	gchar       **target
){
	g_autofree gchar *path = handler_path(self);
	g_autofree gchar *text = NULL;
	g_auto(GStrv) parts = NULL;
	guint64 value = 0;

	if (!g_file_get_contents(path, &text, NULL, NULL))
		return FALSE;

	parts = g_strsplit(g_strstrip(text), " ", 2);

	if (g_strv_length(parts) != 2 ||
	    !g_ascii_string_to_unsigned(parts[0], 10, 1, 65535, &value, NULL) ||
	    !g_str_has_prefix(parts[1], "http://127.0.0.1:"))
		return FALSE;

	*port = (guint)value;
	*target = g_strdup(parts[1]);

	return TRUE;
}

static void
handler_write(
	ClawtDaemon *self,
	guint        port,
	const gchar *target
){
	g_autofree gchar *path = handler_path(self);
	g_autofree gchar *dir = clawt_broker_dir(self->state_dir);
	g_autofree gchar *kept = NULL;
	g_autoptr(GError) error = NULL;
	guint kept_port = 0;

	if (target == NULL) {
		g_unlink(path);
		return;
	}

	/* every recheck comes here: written, and synced, only when it moved */
	if (handler_read(self, &kept_port, &kept) && kept_port == port &&
	    g_strcmp0(kept, target) == 0)
		return;

	{
		g_autofree gchar *text = g_strdup_printf("%u %s\n", port, target);

		if (!clawt_ensure_dir(dir, 0700, &error) ||
		    !g_file_set_contents_full(path, text, -1,
		                              G_FILE_SET_CONTENTS_CONSISTENT, 0600,
		                              &error))
			g_warning("broker.serve: could not record the handler: %s",
			          error->message);
	}
}

static void
serve_set_state(
	ClawtDaemon *self,
	const gchar *state,
	const gchar *detail
){
	gboolean moved = g_strcmp0(self->broker_serve_state, state) != 0 ||
	                 g_strcmp0(self->broker_serve_detail, detail) != 0;

	g_free(self->broker_serve_state);
	self->broker_serve_state = g_strdup(state);
	g_free(self->broker_serve_detail);
	self->broker_serve_detail = g_strdup(detail);

	if (moved && detail != NULL && g_strcmp0(state, "on") != 0)
		g_message("broker.serve: %s: %s", state, detail);

	if (moved && self->bus != NULL)
		clawt_event_bus_emit(self->bus, "broker.changed", "serve");
}

/*
 * The URL the containers should be told, made true: stored, and the
 * broker restarted when what it was told is now different -- its URLs
 * are its environment, and podman sets an environment at create.
 */
static void
serve_apply_url(
	ClawtDaemon *self,
	const gchar *url
){
	g_autofree gchar *dir = clawt_broker_dir(self->state_dir);
	g_autofree gchar *after = NULL;
	g_autoptr(GError) error = NULL;
	ClawtBrokerState state;

	if (!clawt_broker_store_public_url(self->state_dir, url, &error)) {
		serve_set_state(self, "error", error->message);
		return;
	}

	after = clawt_broker_public_url(self->config, dir);

	/*
	 * Compared with what the running containers were told, never with the
	 * file read again: after a reload that changed broker.public_url the
	 * old file already reads as nothing, so the gateway kept a URL that
	 * had just been refused for Funnel.  Found by running it.
	 */
	if (self->broker == NULL ||
	    g_strcmp0(clawt_broker_get_public_url(self->broker), after) == 0)
		return;

	state = clawt_broker_get_state(self->broker);

	if (state == CLAWT_BROKER_STATE_RUNNING ||
	    state == CLAWT_BROKER_STATE_STARTING) {
		g_message("broker: restarting so it is told %s",
		          after != NULL ? after : "its loopback URLs again");
		clawt_broker_restart(self->broker);
	}
}

/* Every request waiting on this reconcile is answered with its outcome. */
static void
serve_answer_waiting(
	ClawtDaemon *self
){
	g_autoptr(GPtrArray) waiting = NULL;
	guint i;

	if (self->broker_serve_waiting == NULL ||
	    self->broker_serve_waiting->len == 0)
		return;

	waiting = g_steal_pointer(&self->broker_serve_waiting);

	for (i = 0; i < waiting->len; i++) {
		ClawtIpcPending *pending = g_ptr_array_index(waiting, i);

		clawt_ipc_pending_respond(pending, status_reply(
			self, clawt_ipc_pending_get_request(pending)));
	}
}

static gboolean
on_serve_recheck(
	gpointer user_data
){
	serve_reconcile(user_data);

	return G_SOURCE_CONTINUE;
}

static void
serve_done(
	ClawtDaemon *self
){
	gboolean wanted;

	self->broker_serve_busy = FALSE;

	if (self->broker_serve_again) {
		self->broker_serve_again = FALSE;
		serve_reconcile(self);
		return;
	}

	/*
	 * Rechecked every few seconds while it is asked for: Funnel can be
	 * turned on for the port at any time by anybody with the CLI, and a
	 * dashboard on the internet must not wait for the next restart.
	 */
	wanted = self->config != NULL &&
	         clawt_config_get_boolean(self->config, "broker.enabled") &&
	         (clawt_config_get_boolean(self->config, "broker.serve") ||
	          (clawt_config_get_string(self->config, "broker.public_url")
	           != NULL &&
	           *clawt_config_get_string(self->config, "broker.public_url")
	           != '\0'));

	/* and while a handler of ours is still to be taken back */
	if (!wanted && self->state_dir != NULL) {
		g_autofree gchar *path = handler_path(self);

		wanted = g_file_test(path, G_FILE_TEST_EXISTS);
	}

	if (wanted && self->broker_serve_recheck == NULL) {
		self->broker_serve_recheck =
			g_timeout_source_new_seconds(SERVE_RECHECK_SECONDS);
		g_source_set_callback(self->broker_serve_recheck, on_serve_recheck,
		                      self, NULL);
		g_source_attach(self->broker_serve_recheck, self->main_context);
	} else if (!wanted && self->broker_serve_recheck != NULL) {
		g_source_destroy(self->broker_serve_recheck);
		g_clear_pointer(&self->broker_serve_recheck, g_source_unref);
	}

	serve_answer_waiting(self);
}

/*
 * A failure that is tailscaled not answering keeps the URL the broker
 * was told: Serve's configuration lives in tailscaled and survives it,
 * and restarting the gateway because tailscaled restarted would be
 * churn.  Every other failure -- Funnel, no certificate, a port that is
 * somebody else's, a refusal to write -- takes the URL away, so the
 * gateway never builds sign-ins on an address that is unsafe or dead.
 */
static void
serve_failed(
	ClawtDaemon  *self,
	const GError *error
){
	gboolean transient = g_error_matches(error, CLAWT_ERROR,
	                                     CLAWT_ERROR_NOT_CONNECTED) ||
	                     g_error_matches(error, CLAWT_ERROR,
	                                     CLAWT_ERROR_NOT_FOUND);
	gboolean funnel = g_error_matches(error, CLAWT_ERROR,
	                                  CLAWT_ERROR_PERMISSION_DENIED) &&
	                  strstr(error->message, "Funnel") != NULL;

	if (!transient)
		serve_apply_url(self, NULL);

	serve_set_state(self, funnel ? "refused" : "error", error->message);
}

typedef struct {
	ClawtDaemon *daemon;
	gchar       *url;
} CheckJob;

static void
on_funnel_checked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	CheckJob *job = user_data;
	ClawtDaemon *self = job->daemon;
	g_autoptr(GError) error = NULL;
	gboolean funnel = FALSE;

	if (!clawt_tailscale_funnel_check_finish(result, &funnel, &error)) {
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
			/*
			 * It did not say, which is not "no": never told to the
			 * gateway unchecked.  One already checked and in use is
			 * kept while tailscaled is merely down, by serve_failed().
			 */
			serve_failed(self, error);
			serve_done(self);
		}
	} else if (funnel) {
		g_autoptr(GError) refusal = g_error_new(
			CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
			"Funnel is on for %s, which puts the dashboard on the public "
			"internet; turn it off (`tailscale funnel status`) -- the "
			"gateway is told its loopback URLs until then", job->url);

		serve_failed(self, refusal);
		serve_done(self);
	} else {
		serve_apply_url(self, job->url);
		serve_set_state(self, "on", NULL);
		serve_done(self);
	}

	g_free(job->url);
	g_free(job);
}

/* broker.public_url, set by hand: checked, then told to the gateway. */
static void
serve_check_public(
	ClawtDaemon *self,
	const gchar *url
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *host_port = NULL;
	g_autofree gchar *host = NULL;
	CheckJob *job;
	gint port;

	if (!clawt_broker_check_public_url(url, &error)) {
		serve_failed(self, error);
		serve_done(self);
		return;
	}

	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);

	/*
	 * Only a MagicDNS name can be this machine's Serve; for anything else
	 * the proxy is the person's own and there is nothing here to ask.
	 */
	/* as tailscaled keys it: a name is the same in any case, or dotted */
	host = g_ascii_strdown(g_uri_get_host(uri), -1);

	while (g_str_has_suffix(host, "."))
		host[strlen(host) - 1] = '\0';

	if (!g_str_has_suffix(host, ".ts.net")) {
		serve_apply_url(self, url);
		serve_set_state(self, "on", NULL);
		serve_done(self);
		return;
	}

	port = g_uri_get_port(uri);
	host_port = g_strdup_printf("%s:%d", host,
	                            port > 0 ? port : 443);
	job = g_new0(CheckJob, 1);
	job->daemon = self;
	job->url = g_strdup(url);
	clawt_tailscale_funnel_check_async(self->main_context, host_port,
	                                   self->broker_serve_cancel,
	                                   on_funnel_checked, job);
}

typedef struct {
	ClawtDaemon *daemon;
	gboolean     enable;
	guint        port;
	gchar       *target;
} ServeJob;

static void
serve_job_free(
	ServeJob *job
){
	g_free(job->target);
	g_free(job);
}

static void
on_served(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ServeJob *job = user_data;
	ClawtDaemon *self = job->daemon;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *url = NULL;
	gboolean changed = FALSE;
	gboolean ok;
	const gchar *wanted;

	ok = clawt_tailscale_serve_finish(result, &url, &changed, &error);

	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		serve_job_free(job);
		return;
	}

	if (!job->enable) {
		/*
		 * Not taken back, whatever the reason: the handler may still be
		 * there, so its record is kept and the recheck timer tries again.
		 * Not at once -- a tailscaled that is down refuses instantly, and
		 * that was a loop with no delay in it.
		 */
		if (!ok) {
			g_autofree gchar *detail = g_strdup_printf(
				"the handler on port %u is still in tailscaled and could "
				"not be taken back; trying again every few seconds: %s",
				job->port, error->message);

			if (!clawt_config_get_boolean(self->config, "broker.serve") ||
			    !clawt_config_get_boolean(self->config, "broker.enabled"))
				serve_apply_url(self, NULL);

			serve_set_state(self, "error", detail);
			serve_job_free(job);
			serve_done(self);
			return;
		}

		/* taken back, or nothing of ours was there; on to what is wanted */
		handler_write(self, 0, NULL);
		self->broker_serve_again = TRUE;
		serve_job_free(job);
		serve_done(self);
		return;
	}

	if (!ok) {
		/* a Funnel refusal took our handler down before it was reported */
		if (changed)
			handler_write(self, 0, NULL);

		/*
		 * Failed before Funnel could be judged, with a handler of ours
		 * recorded: it may be up, and nobody has looked.  Said, since
		 * nothing can be taken down that cannot be read.
		 */
		{
			g_autofree gchar *kept = NULL;
			guint kept_port = 0;

			if (handler_read(self, &kept_port, &kept) &&
			    !(g_error_matches(error, CLAWT_ERROR,
			                      CLAWT_ERROR_PERMISSION_DENIED) &&
			      strstr(error->message, "Funnel") != NULL))
				g_prefix_error(&error, "the handler on port %u may still be "
				               "served, unchecked for Funnel: ", kept_port);
		}

		serve_failed(self, error);
		serve_job_free(job);
		serve_done(self);
		return;
	}

	handler_write(self, job->port, job->target);

	if (changed)
		g_message("broker.serve: serving the dashboard at %s (tailnet only)",
		          url);

	wanted = clawt_config_get_string(self->config, "broker.public_url");
	serve_job_free(job);

	if (wanted != NULL && *wanted != '\0') {
		serve_check_public(self, wanted);
		return;
	}

	serve_apply_url(self, url);
	serve_set_state(self, "on", NULL);
	serve_done(self);
}

static void
serve_start_job(
	ClawtDaemon *self,
	gboolean     enable,
	guint        port,
	const gchar *target
){
	ServeJob *job = g_new0(ServeJob, 1);

	job->daemon = self;
	job->enable = enable;
	job->port = port;
	job->target = g_strdup(target);
	clawt_tailscale_serve_async(self->main_context, port, target, enable,
	                            self->broker_serve_cancel, on_served, job);
}

/*
 * Makes tailscaled, the stored URL and the gateway agree with the config.
 * One at a time: a request arriving mid-way marks it to run again, so the
 * last word always wins and two edits of tailscaled never race.
 */
static void
serve_reconcile(
	ClawtDaemon *self
){
	g_autofree gchar *target = NULL;
	g_autofree gchar *old_target = NULL;
	const gchar *wanted;
	gboolean serve;
	guint port;
	guint old_port = 0;

	if (self->config == NULL || self->state_dir == NULL)
		return;

	if (self->broker_serve_busy) {
		self->broker_serve_again = TRUE;
		return;
	}

	if (self->broker_serve_cancel == NULL)
		self->broker_serve_cancel = g_cancellable_new();

	self->broker_serve_busy = TRUE;
	clawt_tailscale_set_socket_path(
		clawt_config_get_string(self->config, "daemon.tailscale_socket"));
	serve = clawt_config_get_boolean(self->config, "broker.enabled") &&
	        clawt_config_get_boolean(self->config, "broker.serve");
	port = (guint)CLAMP(clawt_config_get_int(self->config,
	                                         "broker.serve_port"), 1, 65535);
	target = serve_target(self->config);
	wanted = clawt_config_get_string(self->config, "broker.public_url");

	/* A handler of ours that is not the one wanted now goes first. */
	if (handler_read(self, &old_port, &old_target) &&
	    (!serve || old_port != port || g_strcmp0(old_target, target) != 0)) {
		serve_start_job(self, FALSE, old_port, old_target);
		return;
	}

	if (serve) {
		/*
		 * Pending only on the way in: the recheck of a settled
		 * state must not flip it through pending and announce it again.
		 */
		if (self->broker_serve_state == NULL ||
		    g_strcmp0(self->broker_serve_state, "off") == 0)
			serve_set_state(self, "pending", NULL);

		serve_start_job(self, TRUE, port, target);
		return;
	}

	if (wanted != NULL && *wanted != '\0' &&
	    clawt_config_get_boolean(self->config, "broker.enabled")) {
		serve_check_public(self, wanted);
		return;
	}

	serve_apply_url(self, NULL);
	serve_set_state(self, "off", NULL);
	serve_done(self);
}

static void
build_serve_status(
	ClawtDaemon *self,
	JsonBuilder *builder
){
	g_autofree gchar *dir = clawt_broker_dir(self->state_dir);
	g_autofree gchar *url = clawt_broker_public_url(self->config, dir);
	const gchar *state = self->broker_serve_state;

	if (state == NULL)
		state = clawt_config_get_boolean(self->config, "broker.serve")
		        ? "pending" : "off";

	json_builder_set_member_name(builder, "serve");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "enabled");
	json_builder_add_boolean_value(
		builder, clawt_config_get_boolean(self->config, "broker.serve"));
	json_builder_set_member_name(builder, "state");
	json_builder_add_string_value(builder, state);
	json_builder_set_member_name(builder, "port");
	json_builder_add_int_value(
		builder, clawt_config_get_int(self->config, "broker.serve_port"));

	if (url != NULL) {
		json_builder_set_member_name(builder, "url");
		json_builder_add_string_value(builder, url);
	}

	if (self->broker_serve_detail != NULL) {
		json_builder_set_member_name(builder, "detail");
		json_builder_add_string_value(builder, self->broker_serve_detail);
	}

	json_builder_end_object(builder);
}

/* ── broker.logs, answered from a worker ── */

typedef struct {
	ClawtDaemon     *daemon;
	ClawtIpcPending *pending;
} LogsJob;

static void
on_logs(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LogsJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = clawt_broker_logs_finish(CLAWT_BROKER(source),
	                                                  result, &error);
	JsonNode *request = clawt_ipc_pending_get_request(job->pending);

	if (text == NULL) {
		clawt_ipc_pending_respond(job->pending,
		                          clawt_ipc_error_new(request,
		                                              CLAWT_ERROR_FAILED,
		                                              error->message));
	} else {
		g_autoptr(JsonBuilder) builder = json_builder_new();

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "logs");
		json_builder_add_string_value(builder, text);
		json_builder_end_object(builder);

		clawt_ipc_pending_respond(job->pending,
		                          clawt_ipc_response_new(
		                              request,
		                              json_builder_get_root(builder)));
	}

	g_free(job);
}

static JsonNode *
status_reply(
	ClawtDaemon *self,
	JsonNode    *request
){
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	clawt_broker_build_status(self->broker, self->config, builder);
	build_serve_status(self, builder);
	json_builder_end_object(builder);

	return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

JsonNode *
clawt_daemon_handle_broker(
	ClawtDaemon  *self,
	const gchar  *kind,
	JsonNode     *request,
	JsonObject   *payload,
	gboolean     *handled
){
	g_autoptr(GError) error = NULL;

	*handled = TRUE;

	if (g_strcmp0(kind, "broker.status") == 0)
		return status_reply(self, request);

	/*
	 * The lifecycle verbs answer with the status straight away, saying
	 * starting or stopping: the work is the broker's, on worker threads,
	 * and a client that waited for a pull would look hung.
	 */
	if (g_strcmp0(kind, "broker.start") == 0 ||
	    g_strcmp0(kind, "broker.restart") == 0) {
		if (!clawt_config_get_boolean(self->config, "broker.enabled"))
			return clawt_ipc_error_new(
				request, CLAWT_ERROR_NOT_SUPPORTED,
				"broker.enabled is off; set `broker.enabled: true` "
				"(`clawtilla config edit`, which reloads and so starts it)");

		/* Refused here as well as at start, so the reason is the reply. */
		if (!clawt_broker_check_confinement(self->config, &error))
			return clawt_ipc_error_new(request, error->code,
			                           error->message);

		if (g_strcmp0(kind, "broker.start") == 0)
			clawt_broker_start(ensure_broker(self));
		else
			clawt_broker_restart(ensure_broker(self));

		return status_reply(self, request);
	}

	if (g_strcmp0(kind, "broker.stop") == 0) {
		clawt_broker_stop(ensure_broker(self));

		return status_reply(self, request);
	}

	/*
	 * Serve on or off, from any client: written to the config, then made
	 * true -- tailscaled, the stored URL, the gateway restarted -- and
	 * answered once it is, with the status that says where it is served
	 * or why it is not.  Without `enabled` it is a check now.
	 */
	if (g_strcmp0(kind, "broker.serve") == 0) {
		ClawtIpcPending *pending;

		if (!clawt_daemon_fields_typed(payload, "broker.", &error))
			return clawt_ipc_error_new(request, error->code,
			                           error->message);

		if (payload != NULL && json_object_has_member(payload, "enabled")) {
			gboolean on = clawt_ipc_payload_boolean(payload, "enabled",
			                                        FALSE);

			if (on != clawt_config_get_boolean(self->config,
			                                   "broker.serve")) {
				if (!clawt_config_set_boolean(self->config, "broker.serve",
				                              on) ||
				    !clawt_config_save(self->config, &error))
					return clawt_ipc_error_new(request, error->code,
					                           error->message);
			}
		}

		if (!clawt_config_get_boolean(self->config, "broker.enabled")) {
			serve_reconcile(self);
			return status_reply(self, request);
		}

		/* in-process, with no connection to answer later: answer now */
		if (!clawt_ipc_server_can_defer(self->ipc_server)) {
			serve_reconcile(self);
			return status_reply(self, request);
		}

		pending = clawt_ipc_server_defer(self->ipc_server, request);

		if (pending == NULL) {
			serve_reconcile(self);
			return status_reply(self, request);
		}

		if (self->broker_serve_waiting == NULL)
			self->broker_serve_waiting = g_ptr_array_new();

		g_ptr_array_add(self->broker_serve_waiting, pending);
		serve_reconcile(self);

		return NULL;
	}

	if (g_strcmp0(kind, "broker.logs") == 0) {
		LogsJob *job;

		job = g_new0(LogsJob, 1);
		job->daemon = self;
		job->pending = clawt_ipc_server_defer(self->ipc_server, request);

		if (job->pending == NULL) {
			g_free(job);

			return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
			                           "this request cannot be answered "
			                           "later");
		}

		clawt_broker_logs_async(ensure_broker(self), NULL, on_logs, job);

		return NULL;
	}

	/*
	 * A key for one gateway server, kept 0600 in the shape every
	 * connector's token has.  The path comes back, never the value; and
	 * the key arrives over the socket rather than as an argument, which
	 * would put it in the shell history and the process table.
	 */
	if (g_strcmp0(kind, "broker.key") == 0) {
		const gchar *target = clawt_ipc_payload_string(payload, "target");
		const gchar *key = clawt_ipc_payload_string(payload, "key");
		g_autoptr(ClawtOauthToken) token = NULL;
		g_autoptr(JsonBuilder) builder = NULL;
		g_autofree gchar *path = NULL;
		g_autofree gchar *dir = NULL;
		g_autofree gchar *keys = NULL;
		g_autofree gchar *trimmed = NULL;

		if (!clawt_broker_target_is_valid(target))
			return clawt_ipc_error_new(
				request, CLAWT_ERROR_INVALID_ARGUMENT,
				"name an agent, or a team as team:<id>");

		if (key == NULL || *key == '\0')
			return clawt_ipc_error_new(request,
			                           CLAWT_ERROR_INVALID_ARGUMENT,
			                           "key is required");

		dir = clawt_broker_dir(self->state_dir);
		keys = g_build_filename(dir, "keys", NULL);

		if (!clawt_ensure_dir(dir, 0700, &error) ||
		    !clawt_ensure_dir(keys, 0700, &error))
			return clawt_ipc_error_new(request, error->code,
			                           error->message);

		trimmed = g_strstrip(g_strdup(key));
		token = g_new0(ClawtOauthToken, 1);
		token->access_token = g_steal_pointer(&trimmed);
		path = clawt_broker_key_path(self->state_dir, target);

		if (!clawt_oauth_token_save(token, path, &error))
			return clawt_ipc_error_new(request, error->code,
			                           error->message);

		/*
		 * Re-rendered so a confined agent's box binds the key at its next
		 * start; the connector itself already named this path.
		 */
		clawt_event_bus_emit(self->bus, "broker.changed", "key");

		builder = json_builder_new();
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "key_file");
		json_builder_add_string_value(builder, path);
		json_builder_end_object(builder);

		return clawt_ipc_response_new(request,
		                              json_builder_get_root(builder));
	}

	*handled = FALSE;
	return NULL;
}
