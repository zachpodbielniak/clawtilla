/*
 * daemon-inbox.c - Agents' own email: accounts, wakes, tools, IPC
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The daemon's half of src/inbox/.  An `agentmail` or `stalwart`
 * integration bound to an agent becomes an account on the inbox
 * service, built here because the credential is resolved here; a wake
 * the service decides on is delivered here, into a room of its own; and
 * the clawtilla_inbox_* tools are answered here, on the deferred path,
 * because every one of them waits on a mail service.
 *
 * - The credential is resolved in this process and handed to the
 *   backend; it never reaches the agent, a log line or a reply.
 * - A wake goes into `inbox:<agent>:<label>` as the `inbox` sender with
 *   invites_reply off: the agent acts through its tools, and its
 *   closing words are not mailed to anybody.
 * - No IPC handler here waits on a mail service.  Listing for a client
 *   reads the store; provisioning, which must call out, is deferred.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"
#include "config/clawt-secret-ref-private.h"
#include "clawt-http.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <string.h>

/* ── Which inboxes an agent has ──────────────────────────────────── */

static gboolean
is_inbox_type(
	const gchar *id
){
	return g_strcmp0(id, "agentmail") == 0 || g_strcmp0(id, "stalwart") == 0;
}

/* The label an inbox is known by: its `account`, else its name, folded. */
static gchar *
label_for(
	ClawtIntegrationBinding *binding
){
	const gchar *account = clawt_integration_binding_get_string(binding,
	                                                            "account");

	return clawt_inbox_label_slug(account != NULL && *account != '\0'
	                              ? account
	                              : clawt_integration_binding_get_name(binding));
}

/*
 * The agent's inbox bindings, keyed by label.  Two that fold to one
 * label are a fleet mistake: the first keeps it and the second is
 * dropped with a warning naming both, because routing a model's
 * "inbox: work" to whichever registered first is the guess the label
 * exists to take away.
 */
static GHashTable *
inbox_bindings(
	ClawtDaemon *self,
	const gchar *agent_id
){
	GHashTable *found = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
		(GDestroyNotify)clawt_integration_binding_unref);
	ClawtAgentConfig *agent = clawt_config_get_agent(self->config, agent_id);
	g_autoptr(GPtrArray) bindings = NULL;
	guint i;

	if (agent == NULL || clawt_agent_config_is_shadow(agent))
		return found;

	bindings = clawt_integration_resolve_for_agent(self->config, agent);
	for (i = 0; bindings != NULL && i < bindings->len; i++) {
		ClawtIntegrationBinding *binding = g_ptr_array_index(bindings, i);
		g_autofree gchar *label = NULL;
		ClawtIntegrationBinding *earlier;

		if (!is_inbox_type(clawt_integration_binding_get_info(binding)->id))
			continue;

		label = label_for(binding);
		earlier = g_hash_table_lookup(found, label);
		if (earlier != NULL) {
			g_warning("inbox: %s: integrations '%s' and '%s' are both labelled "
			          "'%s'; only the first is used -- give the second an "
			          "`account` of its own", agent_id,
			          clawt_integration_binding_get_name(earlier),
			          clawt_integration_binding_get_name(binding), label);
			continue;
		}
		g_hash_table_insert(found, g_steal_pointer(&label),
		                    clawt_integration_binding_ref(binding));
	}

	return found;
}

/* ── The fleet's mail server, as an inbox sees it ────────────────── */

gchar *
clawt_daemon_mailserver_jmap_url(
	ClawtDaemon  *self,
	GError      **error
){
	gint mode = CLAWT_MAIL_SERVER_OFF;
	const gchar *nick;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

	nick = clawt_config_get_string(self->config, "mailserver.mode");
	if (nick != NULL)
		clawt_enum_from_nick(CLAWT_TYPE_MAIL_SERVER_MODE, nick, &mode);

	switch ((ClawtMailServerMode)mode) {
	case CLAWT_MAIL_SERVER_OFF:
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "this stalwart inbox names no `url` and mailserver.mode "
		            "is off: set one or the other");
		return NULL;

	case CLAWT_MAIL_SERVER_MANAGED: {
		const gchar *host = clawt_config_get_string(self->config,
		                                            "mailserver.bind");

		/*
		 * The daemon dials the published port on this machine; a wildcard
		 * bind is reached on loopback, and an IPv6 literal needs brackets.
		 */
		if (host == NULL || *host == '\0' || g_strcmp0(host, "0.0.0.0") == 0)
			host = "127.0.0.1";
		if (g_strcmp0(host, "::") == 0)
			host = "::1";
		return strchr(host, ':') != NULL
			? g_strdup_printf("http://[%s]:%" G_GINT64_FORMAT, host,
			                  clawt_config_get_int(self->config,
			                                       "mailserver.http_port"))
			: g_strdup_printf("http://%s:%" G_GINT64_FORMAT, host,
			                  clawt_config_get_int(self->config,
			                                       "mailserver.http_port"));
	}

	case CLAWT_MAIL_SERVER_EXTERNAL: {
		const gchar *url = clawt_config_get_string(self->config,
		                                           "mailserver.url");

		if (url == NULL || *url == '\0') {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			            "mailserver.mode is external and mailserver.url is "
			            "empty");
			return NULL;
		}
		return g_strdup(url);
	}
	}

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
	            "mailserver.mode is not one this build knows");
	return NULL;
}

/*
 * Plain http only where nothing on the way can read it: loopback or the
 * tailnet.  An inbox credential sent in the clear over a LAN is
 * somebody else's to read.
 */
static gboolean
url_is_safe(
	const gchar  *url,
	GError      **error
){
	g_autoptr(GUri) uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	g_autoptr(GInetAddress) address = NULL;
	const gchar *host;

	if (uri == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "'%s' is not a URL", url);
		return FALSE;
	}
	if (g_strcmp0(g_uri_get_scheme(uri), "https") == 0)
		return TRUE;
	if (g_strcmp0(g_uri_get_scheme(uri), "http") != 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "'%s' is neither http nor https", url);
		return FALSE;
	}

	host = g_uri_get_host(uri);
	if (g_strcmp0(host, "localhost") == 0)
		return TRUE;
	address = host != NULL ? g_inet_address_new_from_string(host) : NULL;
	if (address != NULL &&
	    (g_inet_address_get_is_loopback(address) ||
	     clawt_net_address_classify(address) == CLAWT_NET_ADDRESS_CGNAT))
		return TRUE;

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
	            "plain http to %s would send an inbox credential in the "
	            "clear; use https, or reach it on loopback or the tailnet",
	            host != NULL ? host : "that server");
	return FALSE;
}

/* ── Building an account ─────────────────────────────────────────── */

/* The session every inbox request goes out on, made on our context. */
static SoupSession *
inbox_session(
	ClawtDaemon *self
){
	if (self->inbox_session == NULL) {
		g_main_context_push_thread_default(self->main_context);
		self->inbox_session = self->inbox_session_factory != NULL
			? self->inbox_session_factory(self)
			: clawt_http_session_new_with_options("timeout", 60, NULL);
		g_main_context_pop_thread_default(self->main_context);
	}
	return self->inbox_session;
}

/*
 * A credential, read through the daemon's secrets.  Never logged, and
 * never waited for: a `command:` one is asked for before this, on a
 * worker (add_account(), handle_provision()).
 */
static gchar *
read_ref(
	ClawtDaemon     *self,
	ClawtSecretRef  *ref,
	const gchar     *name,
	const gchar     *key,
	GError         **error
){
	g_autofree gchar *used_by = NULL;
	gchar *value;

	if (ref == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "integration '%s' has no `%s`", name, key);
		return NULL;
	}

	used_by = g_strdup_printf("integration '%s'", name);
	value = clawt_daemon_secret_read(self, ref, used_by, error);
	if (value != NULL)
		g_strstrip(value);
	return value;
}

/* What can be refused before the credential is asked for. */
static gboolean
backend_precheck(
	ClawtIntegrationBinding  *binding,
	GError                  **error
){
	const gchar *address = clawt_integration_binding_get_string(binding,
	                                                            "address");

	if (address == NULL || strchr(address, '@') == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "integration '%s' has no address yet -- run `clawtilla "
		            "inbox provision`", clawt_integration_binding_get_name(binding));
		return FALSE;
	}
	return TRUE;
}

/* The backend, from the binding and its resolved credential (wiped). */
static ClawtInboxBackend *
backend_build(
	ClawtDaemon              *self,
	ClawtIntegrationBinding  *binding,
	gchar                    *secret,
	GError                  **error
){
	const gchar *service = clawt_integration_binding_get_info(binding)->id;
	const gchar *address = clawt_integration_binding_get_string(binding,
	                                                            "address");
	const gchar *url = clawt_integration_binding_get_string(binding, "url");
	ClawtInboxBackend *backend;

	if (g_strcmp0(service, "agentmail") == 0) {
		g_autofree gchar *api = NULL;
		g_autofree gchar *ws = NULL;

		clawt_inbox_agentmail_urls_for(
			clawt_integration_binding_get_string(binding, "region"), url,
			&api, &ws);
		if (url != NULL && *url != '\0' && !url_is_safe(api, error))
			return NULL;

		g_main_context_push_thread_default(self->main_context);
		backend = CLAWT_INBOX_BACKEND(clawt_inbox_agentmail_new(
			inbox_session(self), api, ws, address, secret));
		g_main_context_pop_thread_default(self->main_context);
	} else {
		g_autofree gchar *base = NULL;
		g_autofree gchar *authorization = NULL;
		const gchar *username = clawt_integration_binding_get_string(binding,
		                                                             "username");

		base = (url != NULL && *url != '\0')
			? g_strdup(url) : clawt_daemon_mailserver_jmap_url(self, error);
		if (base == NULL || !url_is_safe(base, error))
			return NULL;

		authorization = clawt_inbox_jmap_authorization_for(username, secret);
		g_main_context_push_thread_default(self->main_context);
		backend = CLAWT_INBOX_BACKEND(clawt_inbox_jmap_new(
			inbox_session(self), base, address, authorization));
		g_main_context_pop_thread_default(self->main_context);
		memset(authorization, 0, strlen(authorization));
	}

	return backend;
}

/*
 * What decides whether an account must be rebuilt: everything the
 * backend and the rules are made from, with the credential's *locator*
 * standing for its value -- a rotated key behind the same file is
 * picked up at the next reload that changes anything else, or a daemon
 * restart, never by reading the secret on every reload.
 */
static gchar *
fingerprint_of(
	ClawtDaemon             *self,
	ClawtIntegrationBinding *binding
){
	g_autoptr(ClawtSecretRef) ref = clawt_integration_binding_get_secret(binding,
	                                                                     "token");
	g_auto(GStrv) priority = clawt_integration_binding_get_string_list(
		binding, "priority_senders");
	g_auto(GStrv) ignore = clawt_integration_binding_get_string_list(
		binding, "ignore_senders");
	g_autofree gchar *priority_text = priority != NULL
		? g_strjoinv(",", priority) : g_strdup("");
	g_autofree gchar *ignore_text = ignore != NULL
		? g_strjoinv(",", ignore) : g_strdup("");
	const gchar *const keys[] = { "address", "url", "region", "username",
	                              "wake", NULL };
	GString *out = g_string_new(clawt_integration_binding_get_info(binding)->id);
	guint i;

	for (i = 0; keys[i] != NULL; i++) {
		const gchar *value = clawt_integration_binding_get_string(binding,
		                                                          keys[i]);

		g_string_append_printf(out, "\x1f%s", value != NULL ? value : "");
	}
	g_string_append_printf(out, "\x1f%s\x1f%" G_GINT64_FORMAT "\x1f%"
	                       G_GINT64_FORMAT "\x1f%" G_GINT64_FORMAT "\x1f%s\x1f%s",
	                       ref != NULL ? clawt_secret_ref_get_locator(ref) : "",
	                       clawt_integration_binding_get_int(binding,
	                                                         "wake_delay_minutes"),
	                       clawt_integration_binding_get_int(binding,
	                                                         "poll_seconds"),
	                       clawt_integration_binding_get_int(binding,
	                                                         "max_wakes_per_hour"),
	                       priority_text, ignore_text);

	/*
	 * An inbox that names no address reads the fleet's mail server, whose
	 * address is not in the binding: without it here, an account went on
	 * asking the server the fleet had moved away from.
	 */
	{
		const gchar *url = clawt_integration_binding_get_string(binding, "url");

		if (g_strcmp0(clawt_integration_binding_get_info(binding)->id,
		              "agentmail") != 0 && (url == NULL || *url == '\0')) {
			g_autofree gchar *fleet = clawt_daemon_mailserver_jmap_url(self,
			                                                           NULL);

			g_string_append_printf(out, "\x1f%s", fleet != NULL ? fleet : "");
		}
	}

	return g_string_free(out, FALSE);
}

/*
 * Credentials resolving on a worker, by account key: the fingerprint each
 * was started for.  A newer sync that changes an account replaces its
 * entry, so an older resolution that lands late is recognised and dropped
 * rather than installing settings that are no longer the config's.
 */
static GHashTable *
pending_prints(
	ClawtDaemon *self
){
	GHashTable *table = g_object_get_data(G_OBJECT(self),
	                                      "clawt-inbox-pending");

	if (table == NULL) {
		table = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
		                              g_free);
		g_object_set_data_full(G_OBJECT(self), "clawt-inbox-pending", table,
		                       (GDestroyNotify)g_hash_table_unref);
	}
	return table;
}

/*
 * How long an account goes on with the credential it has while that
 * cannot be read again: as the secret cache has it.
 */
#define KEEP_USEC (G_GINT64_CONSTANT(24) * 60 * 60 * G_USEC_PER_SEC)

/* What is known of the credential a running account was made with. */
typedef struct {
	gchar    *digest;         /* SHA-256: whether it is still the same */
	gint64    failing_since;  /* monotonic; 0 when it could be read */
	gboolean  recheck;        /* a reload was asked for since it was read */
} Credential;

static void
credential_free(
	gpointer data
){
	Credential *credential = data;

	g_free(credential->digest);
	g_free(credential);
}

/* By account key, one for each in inbox_prints. */
static GHashTable *
credentials(
	ClawtDaemon *self
){
	GHashTable *table = g_object_get_data(G_OBJECT(self),
	                                      "clawt-inbox-credentials");

	if (table == NULL) {
		table = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
		                              credential_free);
		g_object_set_data_full(G_OBJECT(self), "clawt-inbox-credentials",
		                       table, (GDestroyNotify)g_hash_table_unref);
	}
	return table;
}

/*
 * Whether a running account loses its credential to a failure to read it:
 * at once when a reload was asked for and it is gone -- that is how
 * somebody takes it away, and the account went on reading mail with it
 * until the daemon was restarted -- and after a day in any case.
 */
static gboolean
credential_is_lost(
	Credential *credential,
	gboolean    unanswered
){
	gint64 now = g_get_monotonic_time();

	if (credential->failing_since == 0)
		credential->failing_since = now;
	return (credential->recheck && !unanswered) ||
	       now - credential->failing_since >= KEEP_USEC;
}

/*
 * How long an account whose `command:` credential failed while it ran
 * waits before the command is run again, by how often it has failed.  It
 * was run every minute: with a password manager that prompts, a prompt
 * every minute for as long as nobody was there to answer.
 */
static const guint backoff_minutes[] = { 1, 2, 5, 15 };

typedef struct {
	gchar  *print;     /* the settings it failed for */
	guint   failures;  /* in a row */
	gint64  due;       /* monotonic */
} Backoff;

static void
backoff_free(
	gpointer data
){
	Backoff *backoff = data;

	g_free(backoff->print);
	g_free(backoff);
}

/* By account key; gone once it is read, or a reload is asked for. */
static GHashTable *
backoffs(
	ClawtDaemon *self
){
	GHashTable *table = g_object_get_data(G_OBJECT(self),
	                                      "clawt-inbox-backoffs");

	if (table == NULL) {
		table = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
		                              backoff_free);
		g_object_set_data_full(G_OBJECT(self), "clawt-inbox-backoffs", table,
		                       (GDestroyNotify)g_hash_table_unref);
	}
	return table;
}

/* Counts a failure; returns the minutes until it is tried again. */
static guint
backoff_next(
	ClawtDaemon *self,
	const gchar *key,
	const gchar *print
){
	Backoff *backoff = g_hash_table_lookup(backoffs(self), key);
	guint minutes;

	if (backoff == NULL || g_strcmp0(backoff->print, print) != 0) {
		backoff = g_new0(Backoff, 1);
		backoff->print = g_strdup(print);
		g_hash_table_replace(backoffs(self), g_strdup(key), backoff);
	}

	minutes = backoff_minutes[MIN(backoff->failures,
	                              G_N_ELEMENTS(backoff_minutes) - 1)];
	backoff->failures++;
	backoff->due = g_get_monotonic_time() +
	               (gint64)minutes * 60 * G_USEC_PER_SEC;
	return minutes;
}

static gboolean
on_retry_sync(
	gpointer data
){
	ClawtDaemon *self = data;

	g_object_set_data(G_OBJECT(self), "clawt-inbox-retry", NULL);
	clawt_daemon_inbox_sync(self, FALSE);
	return G_SOURCE_REMOVE;
}

/*
 * Tries the accounts again at @due (monotonic), or sooner when one is due
 * sooner; those whose time has not come are passed over.  A credential that could not be
 * resolved -- a password manager that was locked, a command that timed
 * out once -- used to wait for the next reload, which nothing arranges.
 */
static void
schedule_retry(
	ClawtDaemon *self,
	gint64       due
){
	GSource *source = g_object_get_data(G_OBJECT(self), "clawt-inbox-retry");

	if (source != NULL) {
		if (due < g_source_get_ready_time(source))
			g_source_set_ready_time(source, due);
		return;
	}

	source = g_timeout_source_new(0);
	g_source_set_ready_time(source, due);
	g_source_set_callback(source, on_retry_sync, self, NULL);
	g_source_attach(source, self->main_context);
	/* the daemon outlives this: torn down with the inbox service */
	g_object_set_data_full(G_OBJECT(self), "clawt-inbox-retry", source,
	                       (GDestroyNotify)g_source_destroy);
	g_source_unref(source);
}

/*
 * Says why an account that does not run is not there, once per reason:
 * it is tried again every minute, or in @minutes and then later, and a
 * file nobody has made yet would otherwise be a line in the log for each.
 */
static void
warn_not_watched(
	ClawtDaemon *self,
	const gchar *key,
	const gchar *agent_id,
	const gchar *label,
	const gchar *why,
	gboolean     retried,
	guint        minutes
){
	g_autofree gchar *again = !retried ? g_strdup("")
		: g_hash_table_contains(backoffs(self), key)
		? g_strdup_printf("; it is not watched, and is tried again in %u "
		                  "minute%s", minutes, minutes == 1 ? "" : "s")
		: g_strdup("; it is not watched, and is tried again every minute");
	GHashTable *said = g_object_get_data(G_OBJECT(self), "clawt-inbox-said");

	if (said == NULL) {
		said = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
		g_object_set_data_full(G_OBJECT(self), "clawt-inbox-said", said,
		                       (GDestroyNotify)g_hash_table_unref);
	}

	if (retried && g_strcmp0(g_hash_table_lookup(said, key), why) == 0)
		return;

	g_hash_table_replace(said, g_strdup(key), g_strdup(why));
	g_warning("inbox: %s/%s: %s%s", agent_id, label, why, again);
}

/* Whether its credential is a program's answer, which may be a prompt. */
static gboolean
runs_a_command(
	ClawtIntegrationBinding *binding
){
	g_autoptr(ClawtSecretRef) ref = clawt_integration_binding_get_secret(binding,
	                                                                     "token");

	return ref != NULL &&
	       clawt_secret_ref_get_backend(ref) == CLAWT_SECRET_BACKEND_COMMAND;
}

/*
 * Installs an account whose credential has been resolved, or keeps the
 * one that is running when it could not be.
 *
 * A failed rebuild of a working account used to drop it: a reload that
 * changed one setting while a `command:` secret timed out once took the
 * running account, its stream and its schedule away until the next
 * reload (VENTURE #907 item 4).  The account that works is kept, on its
 * previous settings, and the build is tried again.
 *
 * An account that has never run is not watched, and is tried again too
 * when it was the credential that failed: a password manager still
 * locked when the daemon started left the inbox off until somebody
 * reloaded.  A setting that is wrong waits for the reload that fixes it.
 */
static void
finish_account(
	ClawtDaemon             *self,
	const gchar             *agent_id,
	const gchar             *label,
	ClawtIntegrationBinding *binding,
	const gchar             *print,
	gchar                   *secret,
	const GError            *resolve_error,
	gboolean                 unanswered
){
	g_autofree gchar *key = g_strconcat(agent_id, "\x1f", label, NULL);
	g_autofree gchar *digest = secret != NULL
		? g_compute_checksum_for_string(G_CHECKSUM_SHA256, secret, -1) : NULL;
	Credential *credential = g_hash_table_lookup(credentials(self), key);
	gboolean running = clawt_inbox_service_get_backend(self->inbox_service,
	                                                   agent_id, label) != NULL;
	g_autoptr(GError) error = resolve_error != NULL
		? g_error_copy(resolve_error) : NULL;
	g_autoptr(ClawtInboxBackend) backend = NULL;
	g_autofree gchar *wake_nick = NULL;
	g_auto(GStrv) priority = NULL;
	g_auto(GStrv) ignore = NULL;
	ClawtInboxAccountConfig config;
	gint wake = CLAWT_INBOX_WAKE_OFF;
	guint minutes = 1;

	/* what a program answered resets it, whatever is made of the answer */
	if (resolve_error == NULL)
		g_hash_table_remove(backoffs(self), key);
	else if (runs_a_command(binding) &&
	         (running || g_hash_table_contains(backoffs(self), key)))
		minutes = backoff_next(self, key, print);

	/* read again and the same: its stream stays open */
	if (digest != NULL && running && credential != NULL &&
	    g_strcmp0(credential->digest, digest) == 0 &&
	    g_strcmp0(g_hash_table_lookup(self->inbox_prints, key), print) == 0) {
		memset(secret, 0, strlen(secret));
		credential->recheck = FALSE;
		credential->failing_since = 0;
		return;
	}

	if (secret != NULL) {
		backend = backend_build(self, binding, secret, &error);
		memset(secret, 0, strlen(secret));
	}

	if (backend == NULL && running && resolve_error != NULL &&
	    credential != NULL && credential_is_lost(credential, unanswered)) {
		clawt_inbox_service_remove_account(self->inbox_service, agent_id,
		                                   label);
		g_hash_table_remove(credentials(self), key);
		running = FALSE;
	}

	if (backend == NULL) {
		gint64 retry_at = g_get_monotonic_time() +
		                  (gint64)minutes * 60 * G_USEC_PER_SEC;

		if (running) {
			g_warning("inbox: %s/%s: %s; the account keeps running on its "
			          "previous settings%s, and is tried again in %u "
			          "minute%s", agent_id, label, error->message,
			          resolve_error != NULL
			          ? " for up to a day (take the reference out to stop it "
			            "at once)" : "",
			          minutes, minutes == 1 ? "" : "s");
			schedule_retry(self, retry_at);
			return;
		}
		warn_not_watched(self, key, agent_id, label, error->message,
		                 resolve_error != NULL, minutes);
		if (resolve_error != NULL)
			schedule_retry(self, retry_at);
		/* never ran: a broken account is not watched with stale settings */
		g_hash_table_remove(self->inbox_prints, key);
		return;
	}

	wake_nick = g_strdup(clawt_integration_binding_get_string(binding, "wake"));
	if (wake_nick != NULL &&
	    !clawt_enum_from_nick(CLAWT_TYPE_INBOX_WAKE, wake_nick, &wake)) {
		/*
		 * An unknown mode is not 0 silently: off is a working
		 * behaviour, so say which word was not understood.
		 */
		g_warning("inbox: %s/%s: wake '%s' is not off, delayed or immediate; "
		          "treating it as off", agent_id, label, wake_nick);
		wake = CLAWT_INBOX_WAKE_OFF;
	}

	priority = clawt_integration_binding_get_string_list(binding,
	                                                     "priority_senders");
	ignore = clawt_integration_binding_get_string_list(binding, "ignore_senders");

	memset(&config, 0, sizeof(config));
	config.agent_id = agent_id;
	config.label = label;
	config.rules.wake = (ClawtInboxWake)wake;
	config.rules.delay_minutes = (gint)CLAMP(
		clawt_integration_binding_get_int(binding, "wake_delay_minutes"),
		0, 10080);
	config.rules.priority_senders = (const gchar *const *)priority;
	config.rules.ignore_senders = (const gchar *const *)ignore;
	config.poll_seconds = (guint)CLAMP(
		clawt_integration_binding_get_int(binding, "poll_seconds"), 30, 86400);
	config.max_wakes_per_hour = (guint)CLAMP(
		clawt_integration_binding_get_int(binding, "max_wakes_per_hour"), 0, 120);

	/*
	 * The label may have named another mailbox before -- removed and
	 * added again as another service, or pointed at another address --
	 * and a cursor is an answer to one service about one mailbox.  Asked
	 * here because every way of adding an account comes through here, a
	 * hand edit while the daemon was stopped included.
	 */
	{
		const gchar *address = clawt_integration_binding_get_string(binding,
		                                                            "address");
		g_autofree gchar *lower = g_ascii_strdown(address != NULL
		                                          ? address : "", -1);
		g_autofree gchar *source = g_strdup_printf("%s %s",
			clawt_integration_binding_get_info(binding)->id, lower);

		if (clawt_inbox_store_set_source(self->inbox_store, agent_id, label, source))
			g_message("inbox: %s/%s: now reads another mailbox, so what was "
			          "kept about the old one is forgotten and new mail "
			          "counts from now", agent_id, label);
	}

	clawt_inbox_service_set_account(self->inbox_service, &config, backend);
	g_hash_table_replace(self->inbox_prints, g_strdup(key), g_strdup(print));
	credential = g_new0(Credential, 1);
	credential->digest = g_steal_pointer(&digest);
	g_hash_table_replace(credentials(self), g_strdup(key), credential);

	/* it runs: the same failure later is news again */
	if (g_object_get_data(G_OBJECT(self), "clawt-inbox-said") != NULL)
		g_hash_table_remove(g_object_get_data(G_OBJECT(self),
		                                      "clawt-inbox-said"), key);
}

typedef struct {
	ClawtDaemon             *daemon;    /* owned */
	gchar                   *agent_id;
	gchar                   *label;
	ClawtIntegrationBinding *binding;   /* owned */
	gchar                   *print;
	gchar                   *ticket;    /* what pending_prints() has for it */
} AccountJob;

static void
account_job_free(
	AccountJob *job
){
	g_object_unref(job->daemon);
	g_free(job->agent_id);
	g_free(job->label);
	clawt_integration_binding_unref(job->binding);
	g_free(job->print);
	g_free(job->ticket);
	g_free(job);
}

static void
on_account_secret(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	AccountJob *job = data;
	ClawtDaemon *self = job->daemon;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *key = g_strconcat(job->agent_id, "\x1f", job->label,
	                                    NULL);
	g_autofree gchar *secret = NULL;
	gboolean unanswered = FALSE;

	(void)source;

	secret = clawt_secret_ref_resolve_finish_full(result, &unanswered, &error);
	if (secret != NULL)
		g_strstrip(secret);

	/* superseded by a newer sync, or the daemon's inbox is gone */
	if (self->inbox_service == NULL ||
	    g_strcmp0(g_hash_table_lookup(pending_prints(self), key),
	              job->ticket) != 0) {
		if (secret != NULL)
			memset(secret, 0, strlen(secret));
		account_job_free(job);
		return;
	}
	g_hash_table_remove(pending_prints(self), key);

	finish_account(self, job->agent_id, job->label, job->binding, job->print,
	               secret, error, unanswered);
	account_job_free(job);
}

static void
add_account(
	ClawtDaemon             *self,
	const gchar             *agent_id,
	const gchar             *label,
	ClawtIntegrationBinding *binding,
	GHashTable              *keep
){
	g_autofree gchar *key = g_strconcat(agent_id, "\x1f", label, NULL);
	g_autofree gchar *print = fingerprint_of(self, binding);
	g_autofree gchar *resolving = g_strconcat(print, "\x1e", NULL);
	const Credential *credential = g_hash_table_lookup(credentials(self), key);
	const Backoff *backoff = g_hash_table_lookup(backoffs(self), key);
	const gchar *ticket;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtSecretRef) ref = NULL;
	g_autofree gchar *secret = NULL;

	g_hash_table_add(keep, g_strdup(key));

	/* unchanged: leave its stream open and its poll on schedule */
	if ((credential == NULL || !credential->recheck) &&
	    g_strcmp0(g_hash_table_lookup(self->inbox_prints, key), print) == 0 &&
	    clawt_inbox_service_get_backend(self->inbox_service, agent_id, label) != NULL)
		return;

	/* already being resolved for these very settings */
	ticket = g_hash_table_lookup(pending_prints(self), key);
	if (ticket != NULL && g_str_has_prefix(ticket, resolving))
		return;

	/* it failed for these very settings, and its time has not come */
	if (backoff != NULL && g_strcmp0(backoff->print, print) == 0 &&
	    g_get_monotonic_time() < backoff->due) {
		schedule_retry(self, backoff->due);
		return;
	}

	if (!backend_precheck(binding, &error)) {
		g_warning("inbox: %s/%s: %s", agent_id, label, error->message);
		/* not kept: a broken account is not watched with stale settings */
		g_hash_table_remove(keep, key);
		g_hash_table_remove(self->inbox_prints, key);
		g_hash_table_remove(pending_prints(self), key);
		g_hash_table_remove(credentials(self), key);
		return;
	}

	/*
	 * A `command:` secret runs a program -- a password manager that is
	 * locked waits for its whole timeout -- so it is resolved on a
	 * worker and the account is made when it answers.  Daemon start and
	 * every reload ran it here, on the main context, once per account
	 * (VENTURE #907 item 3).  A file or an environment variable is read
	 * here: that is not a wait.
	 */
	ref = clawt_integration_binding_get_secret(binding, "token");
	if (ref != NULL &&
	    clawt_secret_ref_get_backend(ref) == CLAWT_SECRET_BACKEND_COMMAND) {
		g_autofree gchar *secrets_dir =
			clawt_config_get_path_value(self->config, "secrets.dir");
		AccountJob *job = g_new0(AccountJob, 1);
		/* one asked for by a reload is not answered by one before it */
		static guint serial = 0;

		job->daemon = g_object_ref(self);
		job->agent_id = g_strdup(agent_id);
		job->label = g_strdup(label);
		job->binding = clawt_integration_binding_ref(binding);
		job->print = g_strdup(print);
		job->ticket = g_strdup_printf("%s%u", resolving, ++serial);
		g_hash_table_replace(pending_prints(self), g_strdup(key),
		                     g_strdup(job->ticket));

		if (self->main_context != NULL)
			g_main_context_push_thread_default(self->main_context);
		clawt_secret_ref_resolve_async(ref, secrets_dir,
			(guint)clawt_config_get_int(self->config,
			                            "secrets.command_timeout_seconds"),
			NULL, on_account_secret, job);
		if (self->main_context != NULL)
			g_main_context_pop_thread_default(self->main_context);
		return;
	}

	g_hash_table_remove(pending_prints(self), key);
	secret = read_ref(self, ref, clawt_integration_binding_get_name(binding),
	                  "token", &error);
	finish_account(self, agent_id, label, binding, print, secret, error,
	               FALSE);
	if (clawt_inbox_service_get_backend(self->inbox_service, agent_id,
	                                    label) == NULL)
		g_hash_table_remove(keep, key);
}

void
clawt_daemon_inbox_sync(
	ClawtDaemon *self,
	gboolean     asked
){
	g_autoptr(GHashTable) keep = NULL;
	GPtrArray *agents;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->inbox_service == NULL)
		return;

	if (asked) {
		/* what is being read was asked for before this reload */
		g_hash_table_remove_all(pending_prints(self));
		g_hash_table_remove_all(backoffs(self));
		g_hash_table_iter_init(&iter, credentials(self));
		while (g_hash_table_iter_next(&iter, NULL, &value))
			((Credential *)value)->recheck = TRUE;
	}

	keep = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	agents = clawt_config_get_agents(self->config);

	for (i = 0; agents != NULL && i < agents->len; i++) {
		const gchar *agent_id = clawt_agent_config_get_id(
			g_ptr_array_index(agents, i));
		g_autoptr(GHashTable) bindings = inbox_bindings(self, agent_id);
		GHashTableIter bound;
		gpointer label;
		gpointer binding;

		g_hash_table_iter_init(&bound, bindings);
		while (g_hash_table_iter_next(&bound, &label, &binding))
			add_account(self, agent_id, label, binding, keep);
	}

	clawt_inbox_service_keep_accounts(self->inbox_service, keep);

	/* forget the prints of what went, and what was resolving for it */
	g_hash_table_iter_init(&iter, self->inbox_prints);
	while (g_hash_table_iter_next(&iter, &key, NULL)) {
		if (!g_hash_table_contains(keep, key))
			g_hash_table_iter_remove(&iter);
	}
	g_hash_table_iter_init(&iter, pending_prints(self));
	while (g_hash_table_iter_next(&iter, &key, NULL)) {
		if (!g_hash_table_contains(keep, key))
			g_hash_table_iter_remove(&iter);
	}
	g_hash_table_iter_init(&iter, credentials(self));
	while (g_hash_table_iter_next(&iter, &key, NULL)) {
		if (!g_hash_table_contains(keep, key))
			g_hash_table_iter_remove(&iter);
	}
	g_hash_table_iter_init(&iter, backoffs(self));
	while (g_hash_table_iter_next(&iter, &key, NULL)) {
		if (!g_hash_table_contains(keep, key))
			g_hash_table_iter_remove(&iter);
	}
}

void
clawt_daemon_inbox_test_age(
	ClawtDaemon *self,
	gint64       usec
){
	GSource *retry = g_object_get_data(G_OBJECT(self), "clawt-inbox-retry");
	GHashTableIter iter;
	gpointer value;

	g_hash_table_iter_init(&iter, backoffs(self));
	while (g_hash_table_iter_next(&iter, NULL, &value))
		((Backoff *)value)->due -= usec;
	if (retry != NULL)
		g_source_set_ready_time(retry, g_source_get_ready_time(retry) - usec);
}

/* ── Delivering a wake ───────────────────────────────────────────── */

static gboolean
deliver_wake(
	const gchar *agent_id,
	const gchar *label,
	const gchar *body,
	gpointer     user_data
){
	ClawtDaemon *self = user_data;
	g_autofree gchar *owner = NULL;
	g_autoptr(ClawtMessage) message = NULL;
	g_autoptr(GError) error = NULL;
	ClawtRoom *room;

	if (self->rooms == NULL || self->router == NULL ||
	    clawt_agent_manager_get(self->agents, agent_id) == NULL)
		return FALSE;

	/*
	 * A room per inbox, so mail is a session of its own: it neither
	 * lands in the operator's conversation nor inherits it.
	 */
	owner = g_strconcat(agent_id, ":", label, NULL);
	room = clawt_room_manager_get_inbox(self->rooms, owner, agent_id);
	if (room == NULL)
		return FALSE;

	message = clawt_message_new(clawt_room_get_id(room), "inbox", body);
	clawt_message_set_invites_reply(message, FALSE);

	if (clawt_mailbox_router_send(self->router, message, &error) < 0) {
		g_warning("inbox: %s/%s: the wake was not delivered: %s", agent_id,
		          label, error != NULL ? error->message : "refused");
		return FALSE;
	}

	return TRUE;
}

static void
on_activity(
	ClawtInboxService *service,
	const gchar       *agent_id,
	const gchar       *label,
	const gchar       *kind,
	guint              count,
	gpointer           user_data
){
	ClawtDaemon *self = user_data;

	(void)service;
	(void)label;
	(void)count;

	/* the subject is the agent: a client redraws that agent's inboxes */
	if (self->bus != NULL) {
		g_autofree gchar *event = g_strconcat("inbox.", kind, NULL);

		clawt_event_bus_emit(self->bus, event, agent_id);
	}
}

/* ── The tools ───────────────────────────────────────────────────── */

typedef struct {
	ClawtDaemon        *daemon;
	gchar              *agent_id;
	gchar              *label;
	gchar              *tool;
	JsonObject         *arguments;
	ClawtInboxBackend  *backend;
	ClawtMcpMediaReply  reply;
	gpointer            reply_data;
	/* for clawtilla_inbox_list */
	GPtrArray          *labels;
	GString            *summary;
	guint               pending;
	/* for clawtilla_inbox_read */
	ClawtInboxMessage  *message;
} ToolCall;

static void
tool_call_free(
	ToolCall *call
){
	g_free(call->agent_id);
	g_free(call->label);
	g_free(call->tool);
	g_clear_pointer(&call->arguments, json_object_unref);
	g_clear_object(&call->backend);
	g_clear_pointer(&call->labels, g_ptr_array_unref);
	if (call->summary != NULL)
		g_string_free(call->summary, TRUE);
	g_clear_pointer(&call->message, clawt_inbox_message_unref);
	g_free(call);
}

/* Answers exactly once, and frees the call. */
static void
answer(
	ToolCall    *call,
	const gchar *text,
	gboolean     is_error
){
	call->reply(text, NULL, is_error, call->reply_data);
	tool_call_free(call);
}

static const gchar *
argument_string(
	JsonObject  *arguments,
	const gchar *name
){
	JsonNode *node = arguments != NULL
		? json_object_get_member(arguments, name) : NULL;

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

static gboolean
argument_boolean(
	JsonObject  *arguments,
	const gchar *name,
	gboolean     fallback
){
	JsonNode *node = arguments != NULL
		? json_object_get_member(arguments, name) : NULL;

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
		return fallback;
	if (json_node_get_value_type(node) == G_TYPE_BOOLEAN)
		return json_node_get_boolean(node);
	/* a model writing "false" as a string still meant false */
	if (json_node_get_value_type(node) == G_TYPE_STRING)
		return g_ascii_strcasecmp(json_node_get_string(node), "false") != 0;
	return fallback;
}

static gint64
argument_int(
	JsonObject  *arguments,
	const gchar *name,
	gint64       fallback
){
	JsonNode *node = arguments != NULL
		? json_object_get_member(arguments, name) : NULL;

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
		return fallback;
	if (json_node_get_value_type(node) == G_TYPE_INT64)
		return json_node_get_int(node);
	if (json_node_get_value_type(node) == G_TYPE_DOUBLE)
		return (gint64)json_node_get_double(node);
	if (json_node_get_value_type(node) == G_TYPE_STRING)
		return g_ascii_strtoll(json_node_get_string(node), NULL, 10);
	return fallback;
}

/* `a@b, c@d` as a list, each one checked to be an address. */
static GStrv
recipients_of(
	const gchar  *text,
	const gchar  *what,
	GError      **error
){
	g_auto(GStrv) parts = NULL;
	GPtrArray *out;
	guint i;

	if (text == NULL || *text == '\0')
		return NULL;

	parts = g_strsplit(text, ",", -1);
	out = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; parts[i] != NULL; i++) {
		g_autofree gchar *address = NULL;

		g_strstrip(parts[i]);
		if (*parts[i] == '\0')
			continue;
		address = clawt_inbox_address_parse(parts[i]);
		if (address == NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "%s: '%s' is not an email address", what, parts[i]);
			g_ptr_array_unref(out);
			return NULL;
		}
		g_ptr_array_add(out, g_steal_pointer(&address));
	}
	g_ptr_array_add(out, NULL);

	return (GStrv)g_ptr_array_free(out, FALSE);
}

/*
 * Which inbox a call means: the one named, or the only one.  A call
 * naming none when there are several is refused with their labels --
 * never answered from the first, which is the guess this exists to
 * prevent.
 */
static gboolean
pick_inbox(
	ToolCall  *call,
	GError   **error
){
	ClawtDaemon *self = call->daemon;
	g_autoptr(GPtrArray) labels = clawt_inbox_service_labels_for(
		self->inbox_service, call->agent_id);
	const gchar *named = argument_string(call->arguments, "inbox");

	if (labels->len == 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "you have no inbox that is working right now");
		return FALSE;
	}

	if (named == NULL || *named == '\0') {
		if (labels->len > 1) {
			g_ptr_array_add(labels, NULL);
			{
				g_autofree gchar *list = g_strjoinv(", ", (gchar **)labels->pdata);

				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
				            "you have more than one inbox (%s); say which with "
				            "`inbox`", list);
			}
			return FALSE;
		}
		call->label = g_strdup(g_ptr_array_index(labels, 0));
	} else
		call->label = clawt_inbox_label_slug(named);

	call->backend = clawt_inbox_service_get_backend(self->inbox_service,
	                                                call->agent_id, call->label);
	if (call->backend == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "you have no inbox called '%s'", call->label);
		return FALSE;
	}
	g_object_ref(call->backend);

	return TRUE;
}

/* clawtilla_inbox_messages and _search */
static void
on_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	ToolCall *call = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) messages = NULL;
	g_autofree gchar *cursor = NULL;
	g_autofree gchar *text = NULL;

	messages = clawt_inbox_backend_list_finish(CLAWT_INBOX_BACKEND(source),
	                                           result, &cursor, &error);
	if (messages == NULL) {
		g_autofree gchar *refusal = g_strdup_printf(
			"Listing inbox \"%s\" failed: %s", call->label, error->message);

		answer(call, refusal, TRUE);
		return;
	}

	text = clawt_inbox_describe_list(call->label, messages, cursor);
	answer(call, text, FALSE);
}

static void
start_list(
	ToolCall *call,
	gboolean  search
){
	ClawtInboxQuery query;
	gint64 minutes = argument_int(call->arguments, "since_minutes", 0);

	memset(&query, 0, sizeof(query));
	query.limit = (guint)CLAMP(argument_int(call->arguments, "limit", 20), 1, 100);
	query.cursor = argument_string(call->arguments, "cursor");

	if (search) {
		query.text = argument_string(call->arguments, "query");
		if (query.text == NULL || *query.text == '\0') {
			answer(call, "Say what to search for in `query`.", TRUE);
			return;
		}
	} else {
		query.unread_only = argument_boolean(call->arguments, "unread", FALSE);
		query.from = argument_string(call->arguments, "from");
		query.subject = argument_string(call->arguments, "subject");
		if (minutes > 0)
			query.since = g_get_real_time() - minutes * 60 * G_USEC_PER_SEC;
	}

	g_main_context_push_thread_default(call->daemon->main_context);
	clawt_inbox_backend_list_async(call->backend, &query, NULL, on_listed, call);
	g_main_context_pop_thread_default(call->daemon->main_context);
}

/* clawtilla_inbox_read: fetched, then (by default) marked read */
static void
on_read_marked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	ToolCall *call = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	gboolean marked;

	marked = clawt_inbox_backend_set_read_finish(CLAWT_INBOX_BACKEND(source),
	                                             result, &error);
	if (marked) {
		clawt_inbox_message_set_unread(call->message, FALSE);
		clawt_inbox_service_note_read(call->daemon->inbox_service,
		                              call->agent_id, call->label,
		                              clawt_inbox_message_get_id(call->message));
	}

	text = clawt_inbox_describe_message(call->label, call->message);
	if (!marked) {
		/* the message is still worth having; say what did not happen */
		g_autofree gchar *with_note = g_strdup_printf(
			"%s\n\n(It could not be marked read -- %s -- so it may still wake "
			"you; clawtilla_inbox_mark can try again.)", text, error->message);

		answer(call, with_note, FALSE);
		return;
	}
	answer(call, text, FALSE);
}

static void
on_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	ToolCall *call = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	call->message = clawt_inbox_backend_get_finish(CLAWT_INBOX_BACKEND(source),
	                                               result, &error);
	if (call->message == NULL) {
		g_autofree gchar *refusal = g_strdup_printf(
			"Reading that message failed: %s", error->message);

		answer(call, refusal, TRUE);
		return;
	}

	if (argument_boolean(call->arguments, "mark_read", TRUE) &&
	    clawt_inbox_message_get_unread(call->message)) {
		g_main_context_push_thread_default(call->daemon->main_context);
		clawt_inbox_backend_set_read_async(call->backend,
		                                   clawt_inbox_message_get_id(call->message),
		                                   TRUE, NULL, on_read_marked, call);
		g_main_context_pop_thread_default(call->daemon->main_context);
		return;
	}

	text = clawt_inbox_describe_message(call->label, call->message);
	answer(call, text, FALSE);
}

/* clawtilla_inbox_mark */
static void
on_marked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	ToolCall *call = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	const gchar *id = argument_string(call->arguments, "id");
	gboolean read = argument_boolean(call->arguments, "read", TRUE);

	if (!clawt_inbox_backend_set_read_finish(CLAWT_INBOX_BACKEND(source), result,
	                                         &error)) {
		text = g_strdup_printf("Marking that message failed: %s", error->message);
		answer(call, text, TRUE);
		return;
	}

	if (read)
		clawt_inbox_service_note_read(call->daemon->inbox_service,
		                              call->agent_id, call->label, id);

	text = g_strdup_printf("Message %s is marked %s.", id, read ? "read" : "unread");
	answer(call, text, FALSE);
}

/* clawtilla_inbox_send and _reply */
static void
on_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	ToolCall *call = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *text = NULL;

	id = clawt_inbox_backend_send_finish(CLAWT_INBOX_BACKEND(source), result,
	                                     &error);
	if (id == NULL) {
		text = g_strdup_printf("It was not sent: %s", error->message);
		answer(call, text, TRUE);
		return;
	}

	text = g_strdup_printf("Sent from %s%s%s.",
	                       clawt_inbox_backend_get_address(call->backend),
	                       *id != '\0' ? " as message " : "", id);
	answer(call, text, FALSE);
}

static void
start_send(
	ToolCall *call,
	gboolean  reply
){
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) to = NULL;
	g_auto(GStrv) cc = NULL;
	ClawtInboxOutgoing outgoing;

	memset(&outgoing, 0, sizeof(outgoing));
	outgoing.text = argument_string(call->arguments, "text");
	if (outgoing.text == NULL || *outgoing.text == '\0') {
		answer(call, "There is nothing to send: `text` is empty.", TRUE);
		return;
	}

	if (reply) {
		outgoing.reply_to = argument_string(call->arguments, "id");
		outgoing.reply_all = argument_boolean(call->arguments, "all", FALSE);
		if (outgoing.reply_to == NULL) {
			answer(call, "Say which message to reply to, with `id`.", TRUE);
			return;
		}
	} else {
		to = recipients_of(argument_string(call->arguments, "to"), "to", &error);
		if (error == NULL)
			cc = recipients_of(argument_string(call->arguments, "cc"), "cc",
			                   &error);
		if (error != NULL) {
			answer(call, error->message, TRUE);
			return;
		}
		if (to == NULL || to[0] == NULL) {
			answer(call, "Say who it is to, with `to`.", TRUE);
			return;
		}
		outgoing.to = (const gchar *const *)to;
		outgoing.cc = (const gchar *const *)cc;
		outgoing.subject = argument_string(call->arguments, "subject");
	}

	g_main_context_push_thread_default(call->daemon->main_context);
	clawt_inbox_backend_send_async(call->backend, &outgoing, NULL, on_sent, call);
	g_main_context_pop_thread_default(call->daemon->main_context);
}

/* clawtilla_inbox_list: every inbox, with its unread count */
static void
on_counted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	ToolCall *call = data;
	ClawtInboxBackend *backend = CLAWT_INBOX_BACKEND(source);
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) unread = NULL;
	g_autofree gchar *cursor = NULL;
	ClawtDaemon *self = call->daemon;
	const gchar *label = g_object_get_data(G_OBJECT(backend), "clawt-inbox-label");

	unread = clawt_inbox_backend_list_finish(backend, result, &cursor, &error);

	g_string_append_printf(call->summary, "- \"%s\": %s (%s)", label,
	                       clawt_inbox_backend_get_address(backend),
	                       clawt_inbox_backend_get_service(backend));
	if (unread != NULL)
		g_string_append_printf(call->summary, ", %u%s unread", unread->len,
		                       cursor != NULL ? " or more" : "");
	else
		g_string_append_printf(call->summary, ", unread unknown (%s)",
		                       error->message);
	g_string_append_printf(call->summary, "%s\n",
	                       clawt_inbox_service_is_streaming(self->inbox_service,
	                                                        call->agent_id, label)
	                       ? "" : "; new mail is noticed at the next poll");

	if (--call->pending == 0) {
		g_autofree gchar *text = g_string_free(g_steal_pointer(&call->summary),
		                                       FALSE);

		answer(call, text, FALSE);
	}
}

static void
start_inbox_list(
	ToolCall *call
){
	ClawtDaemon *self = call->daemon;
	guint i;

	call->labels = clawt_inbox_service_labels_for(self->inbox_service,
	                                              call->agent_id);
	if (call->labels->len == 0) {
		answer(call, "You have no inbox that is working right now.", FALSE);
		return;
	}

	call->summary = g_string_new(NULL);
	g_string_append_printf(call->summary,
		"Your inbox%s, by label -- pass the label as `inbox` when you have "
		"more than one:\n", call->labels->len == 1 ? "" : "es");
	call->pending = call->labels->len;

	g_main_context_push_thread_default(self->main_context);
	for (i = 0; i < call->labels->len; i++) {
		const gchar *label = g_ptr_array_index(call->labels, i);
		ClawtInboxBackend *backend = clawt_inbox_service_get_backend(
			self->inbox_service, call->agent_id, label);
		ClawtInboxQuery query;

		memset(&query, 0, sizeof(query));
		query.unread_only = TRUE;
		query.limit = 100;
		/* the label rides on the backend for the answer to name it */
		g_object_set_data_full(G_OBJECT(backend), "clawt-inbox-label",
		                       g_strdup(label), g_free);
		clawt_inbox_backend_list_async(backend, &query, NULL, on_counted, call);
	}
	g_main_context_pop_thread_default(self->main_context);
}

static gboolean
inbox_available(
	const gchar *agent_id,
	gpointer     user_data
){
	ClawtDaemon *self = user_data;
	g_autoptr(GPtrArray) labels = NULL;

	if (self->inbox_service == NULL)
		return FALSE;

	labels = clawt_inbox_service_labels_for(self->inbox_service, agent_id);
	return labels->len > 0;
}

static void
inbox_call(
	const gchar        *agent_id,
	const gchar        *tool,
	JsonObject         *arguments,
	ClawtMcpMediaReply  reply,
	gpointer            reply_data,
	gpointer            user_data
){
	ClawtDaemon *self = user_data;
	ToolCall *call = g_new0(ToolCall, 1);
	g_autoptr(GError) error = NULL;

	call->daemon = self;
	call->agent_id = g_strdup(agent_id);
	call->tool = g_strdup(tool);
	call->arguments = arguments != NULL ? json_object_ref(arguments) : NULL;
	call->reply = reply;
	call->reply_data = reply_data;

	if (self->inbox_service == NULL) {
		answer(call, "You have no inbox here.", TRUE);
		return;
	}

	if (g_strcmp0(tool, "clawtilla_inbox_list") == 0) {
		start_inbox_list(call);
		return;
	}

	if (!pick_inbox(call, &error)) {
		answer(call, error->message, TRUE);
		return;
	}

	if (g_strcmp0(tool, "clawtilla_inbox_messages") == 0)
		start_list(call, FALSE);
	else if (g_strcmp0(tool, "clawtilla_inbox_search") == 0)
		start_list(call, TRUE);
	else if (g_strcmp0(tool, "clawtilla_inbox_read") == 0) {
		const gchar *id = argument_string(arguments, "id");

		if (id == NULL || *id == '\0') {
			answer(call, "Say which message to read, with `id`.", TRUE);
			return;
		}
		g_main_context_push_thread_default(self->main_context);
		clawt_inbox_backend_get_async(call->backend, id, NULL, on_fetched, call);
		g_main_context_pop_thread_default(self->main_context);
	} else if (g_strcmp0(tool, "clawtilla_inbox_mark") == 0) {
		const gchar *id = argument_string(arguments, "id");

		if (id == NULL || *id == '\0') {
			answer(call, "Say which message to mark, with `id`.", TRUE);
			return;
		}
		g_main_context_push_thread_default(self->main_context);
		clawt_inbox_backend_set_read_async(call->backend, id,
		                                   argument_boolean(arguments, "read", TRUE),
		                                   NULL, on_marked, call);
		g_main_context_pop_thread_default(self->main_context);
	} else if (g_strcmp0(tool, "clawtilla_inbox_send") == 0)
		start_send(call, FALSE);
	else if (g_strcmp0(tool, "clawtilla_inbox_reply") == 0)
		start_send(call, TRUE);
	else {
		g_autofree gchar *refusal = g_strdup_printf("There is no tool %s.", tool);

		answer(call, refusal, TRUE);
	}
}

/* ── Provisioning ────────────────────────────────────────────────── */

typedef struct {
	ClawtDaemon     *daemon;
	ClawtIpcPending *pending;
	gchar           *agent_id;
	gchar           *integration;
	gchar           *label;
} Provision;

static void
provision_free(
	Provision *provision
){
	g_free(provision->agent_id);
	g_free(provision->integration);
	g_free(provision->label);
	g_free(provision);
}

static void
provision_fail(
	Provision    *provision,
	const GError *error
){
	clawt_ipc_pending_respond(
		provision->pending,
		clawt_ipc_error_new(clawt_ipc_pending_get_request(provision->pending),
		                    error->code, error->message));
	provision_free(provision);
}

/*
 * Writes the new inbox's credential (0600, in a 0700 directory of its
 * own under secrets.dir) and its address and reference into the
 * integration, for this agent.  The reply names the file, never the
 * key.
 */
static void
provision_store(
	Provision   *provision,
	const gchar *address,
	const gchar *secret,
	const gchar *username
){
	ClawtDaemon *self = provision->daemon;
	ClawtIntegrationConfig *instance = clawt_config_get_integration(
		self->config, provision->integration);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonBuilder) builder = NULL;
	g_autofree gchar *secrets_dir = clawt_config_get_path_value(self->config,
	                                                            "secrets.dir");
	g_autofree gchar *leaf = g_strconcat(provision->agent_id, "-",
	                                     provision->label, NULL);
	g_autofree gchar *dir = g_build_filename(secrets_dir, "inbox", leaf, NULL);
	g_autofree gchar *path = g_build_filename(dir, "key", NULL);
	g_autofree gchar *parent = g_build_filename(secrets_dir, "inbox", NULL);
	g_autofree gchar *prefix = NULL;
	ClawtDaemonSaving *saving;
	JsonNode *reply;

	if (instance == NULL) {
		g_set_error(&error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "the integration '%s' went away while the inbox was made "
		            "(the inbox %s exists; set its address and a key by hand)",
		            provision->integration, address);
		provision_fail(provision, error);
		return;
	}

	if (!clawt_ensure_dir(secrets_dir, 0700, &error) ||
	    !clawt_ensure_dir(parent, 0700, &error) ||
	    !clawt_ensure_dir(dir, 0700, &error) ||
	    !clawt_write_file_atomic(path, secret, (gssize)strlen(secret), 0600,
	                             FALSE, &error)) {
		g_prefix_error(&error, "the inbox %s was made but its key could not be "
		               "kept: ", address);
		provision_fail(provision, error);
		return;
	}

	/* per agent: one instance covers several agents, each its own inbox */
	clawt_integration_config_set_string(instance, provision->agent_id, "address",
	                                    address);
	clawt_integration_config_set_secret(instance, provision->agent_id, "token",
	                                    CLAWT_SECRET_BACKEND_FILE, path);
	if (username != NULL)
		clawt_integration_config_set_string(instance, provision->agent_id,
		                                    "username", username);

	/* an instance scoped to named agents gains this one */
	if (!clawt_integration_config_covers_agent(
	        instance, clawt_config_get_agent(self->config, provision->agent_id))) {
		g_auto(GStrv) agents = clawt_integration_config_get_string_list(
			instance, NULL, "agents");
		g_autoptr(GPtrArray) more = g_ptr_array_new();
		guint i;

		for (i = 0; agents != NULL && agents[i] != NULL; i++)
			g_ptr_array_add(more, agents[i]);
		g_ptr_array_add(more, provision->agent_id);
		g_ptr_array_add(more, NULL);
		clawt_integration_config_set_string_list(instance, NULL, "agents",
		                                         (const gchar *const *)more->pdata);
	}

	/*
	 * Saved, reloaded and answered in a save scope of its own (VENTURE
	 * #250): this runs when the mail server answers, outside the request,
	 * so the reload would otherwise wait for the writer on the main loop.
	 */
	prefix = g_strdup_printf("the inbox %s was made and its key kept at %s, "
	                         "but the configuration was not saved: ", address,
	                         path);
	saving = clawt_daemon_saving_begin(self);

	if (!clawt_config_save(self->config, &error)) {
		clawt_daemon_saving_end(self, saving, NULL, NULL, NULL);
		g_prefix_error(&error, "%s", prefix);
		provision_fail(provision, error);
		return;
	}

	clawt_daemon_reload_after_save_emit(self, "integration.changed",
	                                    provision->integration, NULL);

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "address");
	json_builder_add_string_value(builder, address);
	json_builder_set_member_name(builder, "label");
	json_builder_add_string_value(builder, provision->label);
	json_builder_set_member_name(builder, "key_file");
	json_builder_add_string_value(builder, path);
	json_builder_end_object(builder);

	reply = clawt_ipc_response_new(
		clawt_ipc_pending_get_request(provision->pending),
		json_builder_get_root(builder));
	clawt_daemon_saving_end_respond(self, saving,
	                                g_steal_pointer(&provision->pending), reply,
	                                prefix);
	provision_free(provision);
}

static void
on_agentmail_provisioned(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Provision *provision = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *address = NULL;
	g_autofree gchar *key = NULL;

	(void)source;

	if (!clawt_inbox_agentmail_provision_finish(result, &address, &key, &error)) {
		provision_fail(provision, error);
		return;
	}

	provision_store(provision, address, key, NULL);
	memset(key, 0, strlen(key));
}

static void
on_stalwart_provisioned(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Provision *provision = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *address = NULL;
	g_autofree gchar *login = NULL;
	g_autofree gchar *secret = NULL;

	(void)source;

	if (!clawt_daemon_mailserver_provision_finish(result, &address, &login,
	                                              &secret, &error)) {
		provision_fail(provision, error);
		return;
	}

	provision_store(provision, address, secret, login);
	memset(secret, 0, strlen(secret));
}

static JsonNode *
handle_provision(
	ClawtDaemon *self,
	JsonNode    *request,
	JsonObject  *payload
){
	const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
	const gchar *name = clawt_ipc_payload_string(payload, "integration");
	const gchar *username = clawt_ipc_payload_string(payload, "username");
	ClawtIntegrationConfig *instance = name != NULL
		? clawt_config_get_integration(self->config, name) : NULL;
	ClawtAgentConfig *agent = agent_id != NULL
		? clawt_config_get_agent(self->config, agent_id) : NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtSecretRef) admin_ref = NULL;
	JsonNode *later = NULL;
	g_autofree gchar *used_by = NULL;
	const gchar *existing;
	const gchar *agent_name;
	const gchar *type;
	gboolean agentmail;
	Provision *provision;

	if (agent == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
		                           "there is no such agent");
	if (instance == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
		                           "there is no integration called that; add "
		                           "one of type agentmail or stalwart first");

	type = clawt_integration_config_get_type_id(instance);
	if (!is_inbox_type(type))
		return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
		                           "that integration is not an inbox "
		                           "(agentmail or stalwart)");

	/* refused before anything is made: an address would be overwritten */
	existing = clawt_integration_config_get_string(instance, agent_id, "address");
	agent_name = clawt_agent_config_get_string(agent, "name");
	if (agent_name == NULL || *agent_name == '\0')
		agent_name = agent_id;
	if (existing != NULL && *existing != '\0')
		return clawt_ipc_error_new(request, CLAWT_ERROR_ALREADY_EXISTS,
		                           "this agent already has an inbox there; "
		                           "remove its address first to make another");

	/*
	 * The credential that makes the account, before anything is made: a
	 * password manager that is locked is waited for off the loop.
	 */
	agentmail = g_strcmp0(type, "agentmail") == 0;
	admin_ref = agentmail
		? clawt_integration_config_get_secret(instance, agent_id, "admin_token")
		: clawt_daemon_mailserver_admin_ref(self);
	used_by = agentmail ? g_strdup_printf("integration '%s'", name)
	                    : g_strdup("mailserver.admin");
	if (clawt_daemon_secret_defer(self, request, admin_ref, used_by, &later))
		return later;

	provision = g_new0(Provision, 1);
	provision->daemon = self;
	provision->agent_id = g_strdup(agent_id);
	provision->integration = g_strdup(name);
	{
		const gchar *account = clawt_integration_config_get_string(instance,
		                                                           agent_id,
		                                                           "account");

		provision->label = clawt_inbox_label_slug(account != NULL && *account != '\0'
		                                          ? account : name);
	}

	if (agentmail) {
		g_autofree gchar *api = NULL;
		g_autofree gchar *ws = NULL;
		g_autofree gchar *admin = NULL;
		g_autofree gchar *key_name = NULL;
		const gchar *url = clawt_integration_config_get_string(instance, agent_id,
		                                                       "url");

		admin = read_ref(self, admin_ref, name, "admin_token", &error);
		if (admin == NULL) {
			g_prefix_error(&error, "provisioning needs the organisation key: ");
			provision_free(provision);
			return clawt_ipc_error_new(request, error->code, error->message);
		}
		clawt_inbox_agentmail_urls_for(
			clawt_integration_config_get_string(instance, agent_id, "region"),
			url, &api, &ws);

		provision->pending = clawt_ipc_server_defer(self->ipc_server, request);
		if (provision->pending == NULL) {
			provision_free(provision);
			return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
			                           "this request cannot be answered later");
		}

		key_name = g_strdup_printf("clawtilla %s (%s)", agent_id,
		                           provision->label);
		g_main_context_push_thread_default(self->main_context);
		clawt_inbox_agentmail_provision_async(
			inbox_session(self), api, admin,
			username != NULL ? username : agent_id,
			clawt_integration_config_get_string(instance, agent_id, "domain"),
			agent_name, key_name, NULL,
			on_agentmail_provisioned, provision);
		g_main_context_pop_thread_default(self->main_context);
		memset(admin, 0, strlen(admin));
		return NULL;
	}

	provision->pending = clawt_ipc_server_defer(self->ipc_server, request);
	if (provision->pending == NULL) {
		provision_free(provision);
		return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
		                           "this request cannot be answered later");
	}

	clawt_daemon_mailserver_provision_async(
		self, username != NULL ? username : agent_id,
		clawt_integration_config_get_string(instance, agent_id, "domain"),
		agent_name, on_stalwart_provisioned, provision);
	return NULL;
}

/* ── IPC ─────────────────────────────────────────────────────────── */

/* One inbox, as a client lists it. */
static void
add_inbox_row(
	ClawtDaemon             *self,
	JsonBuilder             *builder,
	const gchar             *agent_id,
	const gchar             *label,
	ClawtIntegrationBinding *binding
){
	g_autofree gchar *error = clawt_inbox_service_last_error(self->inbox_service,
	                                                         agent_id, label);
	gboolean live = clawt_inbox_service_get_backend(self->inbox_service,
	                                                agent_id, label) != NULL;
	const gchar *address = clawt_integration_binding_get_string(binding,
	                                                            "address");
	const gchar *wake = clawt_integration_binding_get_string(binding, "wake");

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "agent");
	json_builder_add_string_value(builder, agent_id);
	json_builder_set_member_name(builder, "label");
	json_builder_add_string_value(builder, label);
	json_builder_set_member_name(builder, "integration");
	json_builder_add_string_value(builder,
	                              clawt_integration_binding_get_name(binding));
	json_builder_set_member_name(builder, "service");
	json_builder_add_string_value(builder,
	                              clawt_integration_binding_get_info(binding)->id);
	json_builder_set_member_name(builder, "address");
	json_builder_add_string_value(builder, address != NULL ? address : "");
	json_builder_set_member_name(builder, "wake");
	json_builder_add_string_value(builder, wake != NULL ? wake : "off");
	json_builder_set_member_name(builder, "wake_delay_minutes");
	json_builder_add_int_value(builder,
		clawt_integration_binding_get_int(binding, "wake_delay_minutes"));
	json_builder_set_member_name(builder, "live");
	json_builder_add_boolean_value(builder, live);
	json_builder_set_member_name(builder, "streaming");
	json_builder_add_boolean_value(builder,
		clawt_inbox_service_is_streaming(self->inbox_service, agent_id, label));
	json_builder_set_member_name(builder, "error");
	if (error != NULL)
		json_builder_add_string_value(builder, error);
	else if (!live)
		json_builder_add_string_value(builder,
		                              address == NULL || *address == '\0'
		                              ? "not provisioned yet"
		                              : "not running: the daemon log says why");
	else
		json_builder_add_null_value(builder);
	json_builder_end_object(builder);
}

JsonNode *
clawt_daemon_handle_inbox(
	ClawtDaemon  *self,
	const gchar  *kind,
	JsonNode     *request,
	JsonObject   *payload,
	gboolean     *handled
){
	*handled = TRUE;

	if (!g_str_has_prefix(kind, "inbox.")) {
		*handled = FALSE;
		return NULL;
	}

	if (self->inbox_service == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
		                           "inboxes are not running in this daemon");

	/* every inbox, or one agent's: from config and memory, no network */
	if (g_strcmp0(kind, "inbox.list") == 0) {
		const gchar *only = clawt_ipc_payload_string(payload, "agent");
		g_autoptr(JsonBuilder) builder = json_builder_new();
		GPtrArray *agents = clawt_config_get_agents(self->config);
		guint i;

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "inboxes");
		json_builder_begin_array(builder);
		for (i = 0; agents != NULL && i < agents->len; i++) {
			const gchar *agent_id = clawt_agent_config_get_id(
				g_ptr_array_index(agents, i));
			g_autoptr(GHashTable) bindings = NULL;
			g_autoptr(GList) labels = NULL;
			GList *l;

			if (only != NULL && g_strcmp0(only, agent_id) != 0)
				continue;
			bindings = inbox_bindings(self, agent_id);
			labels = g_list_sort(g_hash_table_get_keys(bindings),
			                     (GCompareFunc)g_strcmp0);
			for (l = labels; l != NULL; l = l->next)
				add_inbox_row(self, builder, agent_id, l->data,
				              g_hash_table_lookup(bindings, l->data));
		}
		json_builder_end_array(builder);
		json_builder_end_object(builder);

		return clawt_ipc_response_new(request, json_builder_get_root(builder));
	}

	/* what arrived and what it did: the store, never the mail service */
	if (g_strcmp0(kind, "inbox.messages") == 0) {
		const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
		const gchar *label = clawt_ipc_payload_string(payload, "label");
		g_autoptr(JsonBuilder) builder = json_builder_new();

		if (agent_id == NULL)
			return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
			                           "agent is required");

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "messages");
		json_builder_add_value(builder, clawt_inbox_store_list(
			self->inbox_store, agent_id, label,
			(guint)CLAMP(clawt_ipc_payload_int(payload, "limit", 50), 1, 500)));
		json_builder_end_object(builder);

		return clawt_ipc_response_new(request, json_builder_get_root(builder));
	}

	/* a poll now; the answer arrives as inbox.* events */
	if (g_strcmp0(kind, "inbox.check") == 0) {
		const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
		const gchar *label = clawt_ipc_payload_string(payload, "label");

		if (clawt_inbox_service_get_backend(self->inbox_service, agent_id,
		                                    label) == NULL)
			return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
			                           "that agent has no working inbox by "
			                           "that label");

		clawt_inbox_service_poll_now(self->inbox_service, agent_id, label);
		return clawt_ipc_response_new(request, NULL);
	}

	if (g_strcmp0(kind, "inbox.provision") == 0)
		return handle_provision(self, request, payload);

	return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
	                           "there is no such inbox request");
}

/* ── Wiring ──────────────────────────────────────────────────────── */

void
clawt_daemon_inbox_setup(
	ClawtDaemon *self
){
	static const ClawtMcpInboxHooks hooks = { inbox_available, inbox_call };
	g_autofree gchar *path = NULL;
	g_autoptr(GError) error = NULL;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->inbox_service != NULL)
		return;

	path = g_build_filename(self->state_dir, "inbox.db", NULL);
	self->inbox_store = clawt_inbox_store_new(path, &error);
	if (self->inbox_store == NULL) {
		/* inboxes are lost, the daemon is not */
		g_warning("inbox: %s; agents' inboxes are off until it is fixed",
		          error->message);
		return;
	}

	self->inbox_prints = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                           g_free);
	self->inbox_service = clawt_inbox_service_new(self->inbox_store,
	                                              self->main_context,
	                                              deliver_wake, self);
	g_signal_connect(self->inbox_service, "activity", G_CALLBACK(on_activity),
	                 self);

	if (self->mcp_tools != NULL)
		clawt_mcp_tools_set_inbox_hooks(self->mcp_tools, &hooks, self, NULL);

	clawt_daemon_inbox_sync(self, FALSE);
	clawt_inbox_service_start(self->inbox_service);
}

void
clawt_daemon_inbox_teardown(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	/* the tools lose the hook before the service it calls into goes */
	if (self->mcp_tools != NULL)
		clawt_mcp_tools_set_inbox_hooks(self->mcp_tools, NULL, NULL, NULL);

	if (self->inbox_service != NULL) {
		g_signal_handlers_disconnect_by_data(self->inbox_service, self);
		clawt_inbox_service_stop(self->inbox_service);
	}
	g_clear_object(&self->inbox_service);
	g_clear_object(&self->inbox_store);
	g_clear_pointer(&self->inbox_prints, g_hash_table_unref);
	/* a resolution that lands now finds no service and drops itself */
	g_object_set_data(G_OBJECT(self), "clawt-inbox-pending", NULL);
	g_object_set_data(G_OBJECT(self), "clawt-inbox-credentials", NULL);
	g_object_set_data(G_OBJECT(self), "clawt-inbox-backoffs", NULL);
	g_object_set_data(G_OBJECT(self), "clawt-inbox-retry", NULL);
	if (self->inbox_session != NULL)
		soup_session_abort(self->inbox_session);
	g_clear_object(&self->inbox_session);
}
