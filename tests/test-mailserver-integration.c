/*
 * test-mailserver-integration.c - A real Stalwart, and real inboxes on it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Behind CLAWT_TEST_INTEGRATION=1: it runs this user's rootless podman
 * and pulls Stalwart's image if it is not here.  The whole managed path,
 * as the daemon drives it:
 *
 *   start the container (the mail-server flavour of #ClawtBroker), wait
 *   for it; configure it -- a fresh one is in bootstrap mode, so that
 *   finishes first-run setup and asks for a restart; restart; configure
 *   again, which makes nothing new; make two accounts; then send from
 *   one to the other over JMAP, find the arrival with a poll and over
 *   the push stream, read it, mark it read, and run the wake service's
 *   delayed path: unread at the deadline wakes, read before it does not.
 *
 * Ports and state are its own (47580, 47525, a temporary state
 * directory), and everything is removed at the end -- the state with
 * `podman unshare`, since the container's user wrote it.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <string.h>

#include "clawt-test-util.h"

#define START_WAIT_SECONDS (10 * 60)
#define MAIL_WAIT_SECONDS  (60)

static gboolean
integration_enabled(
	void
){
	return g_getenv("CLAWT_TEST_INTEGRATION") != NULL;
}

static void
podman_quietly(
	const gchar *const *args
){
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	guint i;

	g_ptr_array_add(argv, (gpointer)"podman");
	for (i = 0; args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)args[i]);
	g_ptr_array_add(argv, NULL);
	g_spawn_sync(NULL, (gchar **)argv->pdata, NULL,
	             G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
	             G_SPAWN_STDERR_TO_DEV_NULL,
	             NULL, NULL, NULL, NULL, NULL, NULL);
}

static gboolean
container_exists(
	const gchar *name
){
	const gchar *argv[] = { "podman", "container", "exists", name, NULL };
	gint status = 1;

	g_spawn_sync(NULL, (gchar **)argv, NULL,
	             G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
	             G_SPAWN_STDERR_TO_DEV_NULL,
	             NULL, NULL, NULL, NULL, &status, NULL);
	return g_spawn_check_wait_status(status, NULL);
}

static ClawtBrokerState
wait_for_state(
	ClawtBroker      *server,
	GMainContext     *context,
	ClawtBrokerState  wanted
){
	gint64 deadline = g_get_monotonic_time() +
	                  (gint64)START_WAIT_SECONDS * G_USEC_PER_SEC;

	while (g_get_monotonic_time() < deadline) {
		ClawtBrokerState state = clawt_broker_get_state(server);

		if (state == wanted || state == CLAWT_BROKER_STATE_ERROR)
			return state;
		g_main_context_iteration(context, TRUE);
	}
	return clawt_broker_get_state(server);
}

/* Waits for *@result to be set by a callback, iterating @context. */
static void
wait_for_result(
	GMainContext  *context,
	GAsyncResult **result
){
	gint64 deadline = g_get_monotonic_time() + 60 * G_USEC_PER_SEC;

	while (*result == NULL && g_get_monotonic_time() < deadline)
		g_main_context_iteration(context, TRUE);
	g_assert_nonnull(*result);
}

static void
on_result(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GAsyncResult **out = data;

	(void)source;
	*out = g_object_ref(result);
}

static void
configure(
	SoupSession                *session,
	GMainContext               *context,
	const gchar                *base,
	const gchar                *authorization,
	const ClawtMailServerSetup *setup,
	gboolean                   *needs_restart
){
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;

	clawt_mailserver_configure_async(session, base, authorization, setup, NULL,
	                                 on_result, &result);
	wait_for_result(context, &result);
	g_assert_true(clawt_mailserver_configure_finish(result, needs_restart,
	                                                &error));
	g_assert_no_error(error);
}

static gchar *
make_account(
	SoupSession  *session,
	GMainContext *context,
	const gchar  *base,
	const gchar  *authorization,
	const gchar  *name,
	const gchar  *password
){
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	gchar *address;

	clawt_mailserver_create_account_async(session, base, authorization, name,
	                                      "agents.test", password, NULL,
	                                      on_result, &result);
	wait_for_result(context, &result);
	g_autofree gchar *wanted = g_strdup_printf("%s@agents.test", name);

	address = clawt_mailserver_create_account_finish(result, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(address, ==, wanted);
	return address;
}

/* Polls @backend until something arrives; returns the arrivals. */
static GPtrArray *
poll_until(
	ClawtInboxBackend  *backend,
	GMainContext       *context,
	gchar             **cursor
){
	gint64 deadline = g_get_monotonic_time() +
	                  (gint64)MAIL_WAIT_SECONDS * G_USEC_PER_SEC;

	while (g_get_monotonic_time() < deadline) {
		g_autoptr(GAsyncResult) result = NULL;
		g_autoptr(GError) error = NULL;
		g_autofree gchar *next = NULL;
		GPtrArray *arrivals;

		clawt_inbox_backend_poll_async(backend, *cursor, NULL, on_result,
		                               &result);
		wait_for_result(context, &result);
		arrivals = clawt_inbox_backend_poll_finish(backend, result, &next,
		                                           &error);
		g_assert_no_error(error);
		g_assert_nonnull(next);
		g_free(*cursor);
		*cursor = g_steal_pointer(&next);
		if (arrivals->len > 0)
			return arrivals;
		g_ptr_array_unref(arrivals);
		g_usleep(G_USEC_PER_SEC);
	}

	g_assert_not_reached();
	return NULL;
}

static void
send_mail(
	ClawtInboxBackend *from,
	GMainContext      *context,
	const gchar       *to,
	const gchar       *subject,
	const gchar       *text
){
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	const gchar *recipients[2] = { to, NULL };
	ClawtInboxOutgoing outgoing;

	memset(&outgoing, 0, sizeof(outgoing));
	outgoing.to = recipients;
	outgoing.subject = subject;
	outgoing.text = text;
	clawt_inbox_backend_send_async(from, &outgoing, NULL, on_result, &result);
	wait_for_result(context, &result);
	id = clawt_inbox_backend_send_finish(from, result, &error);
	g_assert_no_error(error);
	g_assert_nonnull(id);
}

static void
on_push(
	gpointer data
){
	guint *pushes = data;

	(*pushes)++;
}

typedef struct {
	guint  delivered;
	gchar *last;
} Deliveries;

static gboolean
on_deliver(
	const gchar *agent_id,
	const gchar *label,
	const gchar *body,
	gpointer     data
){
	Deliveries *deliveries = data;

	g_assert_cmpstr(agent_id, ==, "scout");
	g_assert_cmpstr(label, ==, "work");
	deliveries->delivered++;
	g_free(deliveries->last);
	deliveries->last = g_strdup(body);
	return TRUE;
}

/* Ticks the service until it is idle (or a minute has gone). */
static void
settle(
	ClawtInboxService *service,
	GMainContext      *context
){
	gint64 deadline = g_get_monotonic_time() + 60 * G_USEC_PER_SEC;

	do {
		while (g_main_context_iteration(context, FALSE))
			;
		if (!clawt_inbox_service_is_busy(service))
			return;
		g_main_context_iteration(context, TRUE);
	} while (g_get_monotonic_time() < deadline);
	g_assert_false(clawt_inbox_service_is_busy(service));
}

static void
test_managed_stalwart(
	void
){
	g_autoptr(GMainContext) context = NULL;
	g_autoptr(ClawtPodBridge) bridge = NULL;
	g_autoptr(ClawtBroker) server = NULL;
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(SoupSession) session = NULL;
	g_autoptr(ClawtInboxBackend) scout = NULL;
	g_autoptr(ClawtInboxBackend) kudu = NULL;
	g_autoptr(GPtrArray) arrivals = NULL;
	g_autoptr(ClawtInboxMessage) got = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(ClawtInboxStore) store = NULL;
	g_autoptr(ClawtInboxService) service = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *password = NULL;
	g_autofree gchar *admin = NULL;
	g_autofree gchar *scout_address = NULL;
	g_autofree gchar *kudu_address = NULL;
	g_autofree gchar *scout_auth = NULL;
	g_autofree gchar *kudu_auth = NULL;
	g_autofree gchar *cursor = NULL;
	g_autofree gchar *store_path = NULL;
	const gchar *base = "http://127.0.0.1:47580";
	ClawtMailServerSetup setup;
	ClawtInboxAccountConfig account;
	Deliveries deliveries = { 0, NULL };
	gboolean needs_restart = FALSE;
	ClawtInboxState state;
	guint pushes = 0;
	gint64 deadline;

	if (!integration_enabled()) {
		g_test_skip("set CLAWT_TEST_INTEGRATION=1 to run Stalwart in podman");
		return;
	}
	if (container_exists(CLAWT_MAILSERVER_CONTAINER)) {
		g_test_skip("a " CLAWT_MAILSERVER_CONTAINER " container already "
		            "exists; this test would replace it");
		return;
	}

	dir = g_dir_make_tmp("clawt-mailserver-real-XXXXXX", NULL);
	state_dir = g_build_filename(dir, "state", NULL);
	yaml = g_strdup_printf(
		"daemon:\n  state_dir: \"%s\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"mailserver:\n  mode: managed\n  http_port: 47580\n"
		"  smtp_port: 47525\n  domain: agents.test\n",
		state_dir, dir);
	config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);

	context = g_main_context_new();
	g_main_context_push_thread_default(context);
	session = soup_session_new_with_options("timeout", 30, NULL);

	/* the container, as the daemon starts it */
	bridge = clawt_pod_bridge_new(CLAWT_TEST_POD_MODULE_DIR);
	server = clawt_broker_new_flavoured(bridge, context,
	                                    clawt_mailserver_flavour());
	clawt_broker_set_config(server, config, state_dir);
	clawt_broker_start(server);
	g_assert_cmpint(wait_for_state(server, context, CLAWT_BROKER_STATE_RUNNING),
	                ==, CLAWT_BROKER_STATE_RUNNING);

	password = clawt_mailserver_admin_password(state_dir, &error);
	g_assert_no_error(error);
	admin = clawt_inbox_jmap_authorization_for("admin", password);

	/* fresh: the first configure is the bootstrap, and wants a restart */
	memset(&setup, 0, sizeof(setup));
	setup.domain = "agents.test";
	configure(session, context, base, admin, &setup, &needs_restart);
	g_assert_true(needs_restart);

	clawt_broker_restart(server);
	g_assert_cmpint(wait_for_state(server, context, CLAWT_BROKER_STATE_RUNNING),
	                ==, CLAWT_BROKER_STATE_RUNNING);

	/* configured: nothing to restart, and again nothing (idempotent) */
	configure(session, context, base, admin, &setup, &needs_restart);
	g_assert_false(needs_restart);
	configure(session, context, base, admin, &setup, &needs_restart);
	g_assert_false(needs_restart);

	/* two agents' accounts */
	scout_address = make_account(session, context, base, admin, "scout",
	                             "scout-Passw0rd-xyz");
	kudu_address = make_account(session, context, base, admin, "kudu",
	                            "kudu-Passw0rd-xyz");
	scout_auth = clawt_inbox_jmap_authorization_for(scout_address,
	                                                "scout-Passw0rd-xyz");
	kudu_auth = clawt_inbox_jmap_authorization_for(kudu_address,
	                                               "kudu-Passw0rd-xyz");
	scout = CLAWT_INBOX_BACKEND(clawt_inbox_jmap_new(session, base,
	                                                 scout_address, scout_auth));
	kudu = CLAWT_INBOX_BACKEND(clawt_inbox_jmap_new(session, base,
	                                                kudu_address, kudu_auth));

	/* the first poll establishes a cursor and reports nothing */
	{
		g_autoptr(GAsyncResult) first = NULL;
		g_autoptr(GPtrArray) none = NULL;

		clawt_inbox_backend_poll_async(scout, NULL, NULL, on_result, &first);
		wait_for_result(context, &first);
		none = clawt_inbox_backend_poll_finish(scout, first, &cursor, &error);
		g_assert_no_error(error);
		g_assert_cmpuint(none->len, ==, 0);
		g_assert_nonnull(cursor);
	}

	/* the push stream opens, with Basic credentials on the upgrade */
	g_assert_true(clawt_inbox_backend_watch(scout, on_push, &pushes));
	deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	while (!clawt_inbox_backend_is_streaming(scout) &&
	       g_get_monotonic_time() < deadline)
		g_main_context_iteration(context, TRUE);
	g_assert_true(clawt_inbox_backend_is_streaming(scout));

	/* kudu writes; scout's poll finds it, and the stream said so */
	send_mail(kudu, context, scout_address, "Activate your account",
	          "Your code is 424242.");
	arrivals = poll_until(scout, context, &cursor);
	g_assert_cmpuint(arrivals->len, ==, 1);
	g_assert_cmpstr(clawt_inbox_message_get_subject(g_ptr_array_index(arrivals, 0)),
	                ==, "Activate your account");
	g_assert_cmpstr(clawt_inbox_message_get_from_address(
	                    g_ptr_array_index(arrivals, 0)), ==, kudu_address);
	g_assert_true(clawt_inbox_message_get_unread(g_ptr_array_index(arrivals, 0)));
	deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	while (pushes == 0 && g_get_monotonic_time() < deadline)
		g_main_context_iteration(context, TRUE);
	g_assert_cmpuint(pushes, >, 0);

	/* read it: the body is there, and fetching did not mark it read */
	clawt_inbox_backend_get_async(scout,
	                              clawt_inbox_message_get_id(g_ptr_array_index(arrivals, 0)),
	                              NULL, on_result, &result);
	wait_for_result(context, &result);
	got = clawt_inbox_backend_get_finish(scout, result, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(clawt_inbox_message_get_text(got), "424242"));
	g_assert_true(clawt_inbox_message_get_unread(got));
	g_clear_object(&result);

	clawt_inbox_backend_set_read_async(scout, clawt_inbox_message_get_id(got),
	                                   TRUE, NULL, on_result, &result);
	wait_for_result(context, &result);
	g_assert_true(clawt_inbox_backend_set_read_finish(scout, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	g_clear_pointer(&got, clawt_inbox_message_unref);

	clawt_inbox_backend_get_async(scout,
	                              clawt_inbox_message_get_id(g_ptr_array_index(arrivals, 0)),
	                              NULL, on_result, &result);
	wait_for_result(context, &result);
	got = clawt_inbox_backend_get_finish(scout, result, &error);
	g_assert_no_error(error);
	g_assert_false(clawt_inbox_message_get_unread(got));
	g_clear_object(&result);
	clawt_inbox_backend_unwatch(scout);

	/* a reply threads, and arrives in kudu's inbox */
	{
		ClawtInboxOutgoing reply;
		g_autofree gchar *id = NULL;
		g_autofree gchar *kudu_cursor = NULL;
		g_autoptr(GAsyncResult) first = NULL;
		g_autoptr(GPtrArray) none = NULL;
		g_autoptr(GPtrArray) answers = NULL;

		clawt_inbox_backend_poll_async(kudu, NULL, NULL, on_result, &first);
		wait_for_result(context, &first);
		none = clawt_inbox_backend_poll_finish(kudu, first, &kudu_cursor, &error);
		g_assert_no_error(error);

		memset(&reply, 0, sizeof(reply));
		reply.reply_to = clawt_inbox_message_get_id(got);
		reply.text = "Activated, thank you.";
		clawt_inbox_backend_send_async(scout, &reply, NULL, on_result, &result);
		wait_for_result(context, &result);
		id = clawt_inbox_backend_send_finish(scout, result, &error);
		g_assert_no_error(error);
		g_clear_object(&result);

		answers = poll_until(kudu, context, &kudu_cursor);
		g_assert_cmpstr(clawt_inbox_message_get_subject(g_ptr_array_index(answers, 0)),
		                ==, "Re: Activate your account");
	}

	/*
	 * The wake service, delayed with no delay: an unread message wakes at
	 * the next due pass; one read before that pass does not.
	 */
	store_path = g_build_filename(dir, "inbox.db", NULL);
	store = clawt_inbox_store_new(store_path, &error);
	g_assert_no_error(error);
	service = clawt_inbox_service_new(store, context, on_deliver, &deliveries);
	memset(&account, 0, sizeof(account));
	account.agent_id = "scout";
	account.label = "work";
	account.rules.wake = CLAWT_INBOX_WAKE_DELAYED;
	account.rules.delay_minutes = 0;
	account.poll_seconds = 30;
	account.max_wakes_per_hour = 6;
	clawt_inbox_service_set_account(service, &account, scout);

	clawt_inbox_service_tick(service);          /* first poll: the cursor */
	settle(service, context);

	send_mail(kudu, context, scout_address, "Weekly report", "Numbers attached.");
	deadline = g_get_monotonic_time() + MAIL_WAIT_SECONDS * G_USEC_PER_SEC;
	while (deliveries.delivered == 0 && g_get_monotonic_time() < deadline) {
		clawt_inbox_service_poll_now(service, "scout", "work");
		settle(service, context);
		clawt_inbox_service_tick(service);
		settle(service, context);
		if (deliveries.delivered == 0)
			g_usleep(G_USEC_PER_SEC);
	}
	g_assert_cmpuint(deliveries.delivered, ==, 1);
	g_assert_nonnull(strstr(deliveries.last, "Weekly report"));
	g_assert_nonnull(strstr(deliveries.last, "untrusted-email-arrivals"));

	/* the second message is read before its wake: no turn */
	send_mail(kudu, context, scout_address, "Read me first", "Already seen.");
	{
		g_autoptr(GPtrArray) later = NULL;
		g_autofree gchar *probe_cursor = clawt_inbox_store_get_cursor(store,
		                                                              "scout",
		                                                              "work");

		/* the service records it first... */
		later = poll_until(scout, context, &probe_cursor);
		clawt_inbox_service_poll_now(service, "scout", "work");
		settle(service, context);
		/* ...then it is read on the server, and only then is it due */
		clawt_inbox_backend_set_read_async(
			scout, clawt_inbox_message_get_id(g_ptr_array_index(later, 0)),
			TRUE, NULL, on_result, &result);
		wait_for_result(context, &result);
		g_assert_true(clawt_inbox_backend_set_read_finish(scout, result, &error));
		g_clear_object(&result);

		clawt_inbox_service_tick(service);
		settle(service, context);
		g_assert_cmpuint(deliveries.delivered, ==, 1);
		g_assert_true(clawt_inbox_store_get_state(
			store, "scout", "work",
			clawt_inbox_message_get_id(g_ptr_array_index(later, 0)), &state));
		g_assert_cmpint(state, ==, CLAWT_INBOX_STATE_SUPPRESSED);
	}

	/* the records the domain needs */
	{
		g_autoptr(GAsyncResult) dns = NULL;
		g_autofree gchar *zone = NULL;

		clawt_mailserver_dns_async(session, base, admin, "agents.test", NULL,
		                           on_result, &dns);
		wait_for_result(context, &dns);
		zone = clawt_mailserver_dns_finish(dns, &error);
		g_assert_no_error(error);
		g_assert_nonnull(strstr(zone, "IN MX"));
		g_assert_nonnull(strstr(zone, "_domainkey"));
	}

	clawt_inbox_service_stop(service);
	g_clear_object(&service);
	g_free(deliveries.last);

	clawt_broker_stop_sync(server);
	g_main_context_pop_thread_default(context);

	{
		const gchar *rm[] = { "rm", "-f", "--ignore", CLAWT_MAILSERVER_CONTAINER,
		                      NULL };
		const gchar *unshare[] = { "unshare", "rm", "-rf", dir, NULL };

		podman_quietly(rm);
		podman_quietly(unshare);
	}
	if (g_file_test(dir, G_FILE_TEST_EXISTS))
		clawt_test_remove_tree(dir);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/mailserver-integration/managed-stalwart",
	                test_managed_stalwart);

	return g_test_run();
}
