/*
 * test-fed-nonce-slow-disk.c - A federation message while the disk is slow
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A message from a linked fleet is admitted once its nonce is recorded in
 * log.db (federation.db until 0.99.0).  Here the write that carries the nonce waits, as it does
 * on a slow disk, and the daemon's main loop must go on meanwhile.
 *
 * The slow disk is SQLite's own VFS with one write held.  A real daemon
 * takes a signed envelope on its real socket.  No test here says when the
 * message must be answered, only that it is not answered before its nonce
 * is written.
 *
 * While that write is held the world goes on, and the cases under pending/
 * are what may happen meanwhile: a second copy, a message behind it, a
 * link revoked, a key rotated, a connection closed, the daemon stopped, a
 * write that fails -- through each door an envelope comes in by.  There
 * the write is held until the test lets it go, not for a length of time.
 */

/*
 * clawt-test: serial
 * One case bounds the time between two turns of the daemon's loop.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* memmem() */
#endif

#include <clawtilla.h>

#include <gio/gunixsocketaddress.h>
#include <libsoup/soup.h>
#include <sqlite3.h>
#include <string.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

#define HELD_WRITE_USEC   (3 * G_USEC_PER_SEC)
#define LONGEST_TURN_USEC (1 * G_USEC_PER_SEC)
#define TICK_MS           (10)
#define ANSWER_SECONDS    (30)
#define BODY              "{}"

/* ── A disk that holds one write ─────────────────────────────────── */

typedef struct {
	sqlite3_vfs               vfs;
	sqlite3_vfs              *real;
	const sqlite3_io_methods *real_wal_methods;
	sqlite3_io_methods        wal_methods;
	GMutex                    lock;
	gchar                    *nonce;       /* the write that carries it waits */
	gint64                    delay_usec;
	gboolean                  nonce_seen;
	gboolean                  nonce_written;
	GCond                     let_go;
	gboolean                  holding;     /* that write waits to be let go */
	gboolean                  failing;     /* ... and is refused: disk full */
} SlowDisk;

static SlowDisk disk;

static int
slow_disk_write_wal(
	sqlite3_file  *file,
	const void    *data,
	int            size,
	sqlite3_int64  offset
){
	gint64 delay_usec = 0;
	gboolean carries_nonce;
	gboolean fails = FALSE;
	int rc;

	g_mutex_lock(&disk.lock);
	carries_nonce = disk.nonce != NULL && !disk.nonce_seen &&
		memmem(data, (gsize)size, disk.nonce, strlen(disk.nonce)) != NULL;

	if (carries_nonce) {
		disk.nonce_seen = TRUE;
		delay_usec = disk.delay_usec;
		fails = disk.failing;

		/* A test that forgets to let go fails; it does not hang. */
		while (disk.holding)
			g_assert_true(g_cond_wait_until(&disk.let_go, &disk.lock,
				g_get_monotonic_time() + 60 * G_USEC_PER_SEC));
	}

	g_mutex_unlock(&disk.lock);

	if (fails)
		return SQLITE_FULL;

	if (carries_nonce)
		g_usleep((gulong)delay_usec);

	rc = disk.real_wal_methods->xWrite(file, data, size, offset);

	if (carries_nonce) {
		g_mutex_lock(&disk.lock);
		disk.nonce_written = rc == SQLITE_OK;
		g_mutex_unlock(&disk.lock);
	}

	return rc;
}

static int
slow_disk_open(
	sqlite3_vfs  *vfs,
	const char   *name,
	sqlite3_file *file,
	int           flags,
	int          *out_flags
){
	int rc = disk.real->xOpen(disk.real, name, file, flags, out_flags);

	(void)vfs;

	if (rc == SQLITE_OK && name != NULL &&
	    /* whichever of federation's databases keeps the nonces */
	    strstr(name, "/federation/") != NULL &&
	    g_str_has_suffix(name, ".db-wal")) {
		g_mutex_lock(&disk.lock);
		disk.real_wal_methods = file->pMethods;
		disk.wal_methods = *file->pMethods;
		disk.wal_methods.xWrite = slow_disk_write_wal;
		file->pMethods = &disk.wal_methods;
		g_mutex_unlock(&disk.lock);
	}

	return rc;
}

static void
slow_disk_install(void)
{
	disk.real = sqlite3_vfs_find(NULL);
	g_assert_nonnull(disk.real);
	disk.vfs = *disk.real;
	disk.vfs.zName = "clawt-test-slow-disk";
	disk.vfs.pNext = NULL;
	disk.vfs.xOpen = slow_disk_open;
	g_assert_cmpint(sqlite3_vfs_register(&disk.vfs, 1), ==, SQLITE_OK);
}

static void
slow_disk_watch_for(
	const gchar *nonce,
	gint64       delay_usec
){
	g_mutex_lock(&disk.lock);
	g_free(disk.nonce);
	disk.nonce = g_strdup(nonce);
	disk.delay_usec = delay_usec;
	disk.nonce_seen = FALSE;
	disk.nonce_written = FALSE;
	g_mutex_unlock(&disk.lock);
}

static gboolean
slow_disk_has_written_the_nonce(void)
{
	gboolean written;

	g_mutex_lock(&disk.lock);
	written = disk.nonce_written;
	g_mutex_unlock(&disk.lock);

	return written;
}

/* The next write that carries @text waits for slow_disk_let_go(). */
static void
slow_disk_hold(
	const gchar *text
){
	slow_disk_watch_for(text, 0);
	g_mutex_lock(&disk.lock);
	disk.holding = TRUE;
	g_mutex_unlock(&disk.lock);
}

static void
slow_disk_let_go(void)
{
	g_mutex_lock(&disk.lock);
	disk.holding = FALSE;
	g_cond_broadcast(&disk.let_go);
	g_mutex_unlock(&disk.lock);
}

static void
slow_disk_fail(
	gboolean failing
){
	g_mutex_lock(&disk.lock);
	disk.failing = failing;
	g_mutex_unlock(&disk.lock);
}

/* Whether the write that is watched for has reached the disk. */
static gboolean
slow_disk_has_the_nonce(void)
{
	gboolean seen;

	g_mutex_lock(&disk.lock);
	seen = disk.nonce_seen;
	g_mutex_unlock(&disk.lock);

	return seen;
}

/* ── A daemon, and a fleet linked to it ──────────────────────────── */

typedef struct {
	gchar         *dir;
	gchar         *config_path;
	gchar         *socket_path;
	GMainContext  *context;
	ClawtDaemon   *daemon;
	ClawtFleetKey *peer_key;
	gchar         *peer_fleet;
} Fixture;

static gboolean
note_that_it_fired(
	gpointer data
){
	*(gboolean *)data = TRUE;

	return G_SOURCE_REMOVE;
}

/* Past the daemon's first federation tick, which does its hourly pruning. */
static void
run_past_the_first_tick(
	Fixture *fixture
){
	g_autoptr(GSource) timer = g_timeout_source_new_seconds(3);
	gboolean fired = FALSE;

	g_source_set_callback(timer, note_that_it_fired, &fired, NULL);
	g_source_attach(timer, fixture->context);

	while (!fired)
		g_main_context_iteration(fixture->context, TRUE);
}

static void
daemon_start(
	Fixture *fixture
){
	g_autoptr(GError) error = NULL;

	fixture->daemon = clawt_daemon_new(fixture->config_path, fixture->context);
	clawt_daemon_start(fixture->daemon, &error);
	g_assert_no_error(error);
	g_assert_nonnull(fixture->daemon->fed_store);

	if (clawt_fed_registry_by_fleet(fixture->daemon->fed_registry,
	                                fixture->peer_fleet) == NULL) {
		g_autofree gchar *public_key =
			clawt_fleet_key_public_text(fixture->peer_key);

		g_assert_true(clawt_fed_registry_add(
			fixture->daemon->fed_registry,
			clawt_fed_peer_new("friend", fixture->peer_fleet, public_key),
			&error));
		g_assert_no_error(error);
		clawt_daemon_federation_refresh_links(fixture->daemon);
	}

	run_past_the_first_tick(fixture);
}

static void
daemon_stop(
	Fixture *fixture
){
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);

	while (g_main_context_iteration(fixture->context, FALSE))
		;
}

static void
fixture_setup(
	Fixture *fixture
){
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-fed-disk-XXXXXX", &error);
	g_assert_no_error(error);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml", NULL);
	fixture->socket_path = g_build_filename(fixture->dir, "d.sock", NULL);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"federation:\n  enabled: true\n  name: \"Home\"\n"
		"  listen: [\"unix:%s/fed.sock\"]\n"
		"agents:\n  - id: worker\n    runtime:\n      autostart: false\n",
		fixture->dir, fixture->socket_path, fixture->dir, fixture->dir,
		fixture->dir, fixture->dir, fixture->dir);
	g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1, &error));

	fixture->peer_key = clawt_fleet_key_generate(&error);
	g_assert_no_error(error);
	fixture->peer_fleet = clawt_fleet_key_fleet_id(fixture->peer_key);
	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	daemon_start(fixture);
}

static void
fixture_teardown(
	Fixture *fixture
){
	daemon_stop(fixture);
	slow_disk_watch_for(NULL, 0);
	g_main_context_pop_thread_default(fixture->context);
	g_main_context_unref(fixture->context);
	clawt_fleet_key_unref(fixture->peer_key);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->peer_fleet);
	g_free(fixture->dir);
	g_free(fixture->config_path);
	g_free(fixture->socket_path);
}

/* ── One message from that fleet ─────────────────────────────────── */

typedef struct {
	const gchar *socket_path;
	JsonNode    *envelope;
	JsonNode    *reply;
	GError      *error;
	gboolean     nonce_written_when_answered;
	gint         done;
} Message;

static JsonNode *
signed_ping(
	Fixture  *fixture,
	gchar   **out_nonce
){
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtFedStamp) stamp = clawt_fed_stamp_sign(
		fixture->peer_key, 0, "ping", fixture->peer_fleet,
		clawt_daemon_fleet_id(fixture->daemon), BODY, "IPC fed.envelope",
		&error);
	JsonNode *envelope = json_node_new(JSON_NODE_OBJECT);

	g_assert_no_error(error);
	*out_nonce = g_strdup(stamp->nonce);
	json_node_take_object(envelope, clawt_fed_envelope_build(stamp, BODY));

	return envelope;
}

static gpointer
send_message_thread(
	gpointer data
){
	Message *message = data;
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(ClawtClient) client = NULL;

	g_main_context_push_thread_default(context);
	client = clawt_client_new(message->socket_path);

	if (clawt_client_connect(client, &message->error))
		message->reply = clawt_client_request_full(
			client, "fed.envelope", json_node_copy(message->envelope),
			ANSWER_SECONDS, &message->error);

	message->nonce_written_when_answered = slow_disk_has_written_the_nonce();
	clawt_client_disconnect(client);
	g_clear_object(&client);

	/* The read it had cancelled holds it until it is dispatched. */
	while (g_main_context_iteration(context, FALSE))
		;

	g_main_context_pop_thread_default(context);
	g_atomic_int_set(&message->done, TRUE);

	return NULL;
}

typedef struct {
	gint64 last_tick;
	gint64 longest_turn;
} LoopClock;

static gboolean
on_loop_clock_tick(
	gpointer data
){
	LoopClock *clock = data;
	gint64 now = g_get_monotonic_time();

	clock->longest_turn = MAX(clock->longest_turn, now - clock->last_tick);
	clock->last_tick = now;

	return G_SOURCE_CONTINUE;
}

/*
 * Sends @envelope and runs the daemon's loop until it is answered.
 *
 * Returns: the longest time between two ticks of a timer on that loop
 */
static gint64
longest_turn_while_answering(
	Fixture  *fixture,
	JsonNode *envelope,
	Message  *message
){
	g_autoptr(GSource) timer = g_timeout_source_new(TICK_MS);
	LoopClock clock = { g_get_monotonic_time(), 0 };
	GThread *sender;

	memset(message, 0, sizeof(*message));
	message->socket_path = fixture->socket_path;
	message->envelope = envelope;
	g_source_set_callback(timer, on_loop_clock_tick, &clock, NULL);
	g_source_attach(timer, fixture->context);
	sender = g_thread_new("friend", send_message_thread, message);

	while (!g_atomic_int_get(&message->done))
		g_main_context_iteration(fixture->context, TRUE);

	on_loop_clock_tick(&clock);
	g_source_destroy(timer);
	g_thread_join(sender);

	return clock.longest_turn;
}

static void
message_clear(
	Message *message
){
	g_clear_pointer(&message->reply, json_node_unref);
	g_clear_error(&message->error);
}

/* ── The tests ───────────────────────────────────────────────────── */

static void
loop_turns_while_the_nonce_write_takes(
	gint64 delay_usec
){
	Fixture fixture = { 0 };
	Message message;
	g_autoptr(JsonNode) envelope = NULL;
	g_autofree gchar *nonce = NULL;
	gint64 longest_turn;

	fixture_setup(&fixture);
	envelope = signed_ping(&fixture, &nonce);
	slow_disk_watch_for(nonce, delay_usec);
	longest_turn = longest_turn_while_answering(&fixture, envelope, &message);

	g_assert_no_error(message.error);
	g_assert_nonnull(message.reply);
	g_test_message("nonce write held %" G_GINT64_FORMAT " ms; longest turn "
	               "of the daemon's loop %" G_GINT64_FORMAT " ms",
	               delay_usec / 1000, longest_turn / 1000);

	g_assert_true(message.nonce_written_when_answered);
	g_assert_cmpint(longest_turn, <, LONGEST_TURN_USEC);

	message_clear(&message);
	fixture_teardown(&fixture);
}

static void
test_loop_turns_while_the_nonce_is_written_at_once(void)
{
	loop_turns_while_the_nonce_write_takes(0);
}

static void
test_loop_turns_while_the_nonce_write_is_held(void)
{
	loop_turns_while_the_nonce_write_takes(HELD_WRITE_USEC);
}

static void
test_an_answered_message_is_a_replay_after_a_restart(void)
{
	Fixture fixture = { 0 };
	Message message;
	g_autoptr(JsonNode) envelope = NULL;
	g_autofree gchar *nonce = NULL;

	fixture_setup(&fixture);
	envelope = signed_ping(&fixture, &nonce);
	longest_turn_while_answering(&fixture, envelope, &message);
	g_assert_no_error(message.error);
	message_clear(&message);

	daemon_stop(&fixture);
	daemon_start(&fixture);
	longest_turn_while_answering(&fixture, envelope, &message);
	g_assert_null(message.reply);
	g_assert_error(message.error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
	g_assert_nonnull(strstr(message.error->message, "replayed"));
	message_clear(&message);
	fixture_teardown(&fixture);
}

/* ── What may happen while the write is held ─────────────────────── */

typedef struct {
	gboolean  done;
	guint     order;        /* 1 for the first answer of the test, ... */
	JsonNode *reply;
	GError   *error;
	guint     status;       /* by HTTP */
} Answered;

static guint answers_so_far;

static gboolean
answer_is_in(
	gpointer data
){
	return ((Answered *)data)->done;
}

static void
answered_clear(
	Answered *answered
){
	g_clear_pointer(&answered->reply, json_node_unref);
	g_clear_error(&answered->error);
	memset(answered, 0, sizeof(*answered));
}

static gboolean
turn_ends(
	gpointer data
){
	(void)data;

	return G_SOURCE_REMOVE;
}

/* Runs the loop until @holds, or for @ms; whether it held. */
static gboolean
run_until(
	Fixture     *fixture,
	GSourceFunc  holds,
	gpointer     data,
	guint        ms
){
	gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

	while (holds == NULL || !holds(data)) {
		g_autoptr(GSource) bound = g_timeout_source_new(TICK_MS);

		if (g_get_monotonic_time() >= until)
			return FALSE;

		g_source_set_callback(bound, turn_ends, NULL, NULL);
		g_source_attach(bound, fixture->context);
		g_main_context_iteration(fixture->context, TRUE);
		g_source_destroy(bound);
	}

	return TRUE;
}

static gboolean
disk_has_it(
	gpointer data
){
	(void)data;

	return slow_disk_has_the_nonce();
}

#define SOON_MS  (20 * 1000)   /* a watchdog: reached only by a failure */
#define NEVER_MS (300)         /* long enough for a wrong answer to come */

static ClawtClient *
connected(
	const gchar *socket_path
){
	g_autoptr(GError) error = NULL;
	ClawtClient *client = clawt_client_new(socket_path);

	clawt_client_connect(client, &error);
	g_assert_no_error(error);

	return client;
}

static ClawtFedStamp *
stamp_by(
	Fixture       *fixture,
	ClawtFleetKey *key,
	guint          key_index,
	const gchar   *kind,
	const gchar   *body,
	const gchar   *door
){
	g_autoptr(GError) error = NULL;
	ClawtFedStamp *stamp = clawt_fed_stamp_sign(
		key, key_index, kind, fixture->peer_fleet,
		clawt_daemon_fleet_id(fixture->daemon), body, door, &error);

	g_assert_no_error(error);

	return stamp;
}

static ClawtFedStamp *
stamp_of(
	Fixture     *fixture,
	const gchar *kind,
	const gchar *body
){
	return stamp_by(fixture, fixture->peer_key, 0, kind, body,
	                "IPC fed.envelope");
}

static void
on_ipc_answered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Answered *answered = data;

	answered->reply = clawt_client_request_finish(CLAWT_CLIENT(source), result,
	                                              &answered->error);
	answered->done = TRUE;
	answered->order = ++answers_so_far;
}

static void
send_frame(
	ClawtClient         *client,
	const gchar         *frame_kind,
	const ClawtFedStamp *stamp,
	const gchar         *body,
	Answered            *answered
){
	JsonNode *payload = json_node_new(JSON_NODE_OBJECT);

	json_node_take_object(payload, clawt_fed_envelope_build(stamp, body));
	clawt_client_request_async(client, frame_kind, payload, NULL,
	                           on_ipc_answered, answered);
}

/* How many audit lines of @kind ended in @outcome. */
static guint
audited(
	ClawtDaemon *daemon,
	const gchar *kind,
	const gchar *outcome
){
	guint n = 0;
	GList *l;

	for (l = daemon->fed_audit->head; l != NULL; l = l->next) {
		JsonObject *row = l->data;

		if (g_strcmp0(json_object_get_string_member(row, "kind"), kind) == 0 &&
		    g_strcmp0(json_object_get_string_member(row, "outcome"), outcome) == 0)
			n++;
	}

	return n;
}

/* The friend may write to our agent. */
static void
trust_the_friend(
	Fixture *fixture
){
	ClawtFedPeer *peer = clawt_fed_registry_by_fleet(
		fixture->daemon->fed_registry, fixture->peer_fleet);

	g_assert_nonnull(peer);
	peer->tier = CLAWT_FED_TIER_OWNED;
}

static gchar *
message_body(
	const gchar *id
){
	return g_strdup_printf("{\"id\":\"%s\",\"from\":\"chief\",\"to\":\"worker\","
	                       "\"body\":\"the word %s\",\"depth\":0,\"invites\":false}",
	                       id, id);
}

static void
test_second_copy_is_refused(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtClient) one = NULL;
	g_autoptr(ClawtClient) two = NULL;
	g_autoptr(ClawtFedStamp) stamp = NULL;
	g_autofree gchar *body = message_body("m-copy");
	Answered first = { 0 };
	Answered second = { 0 };

	fixture_setup(&fixture);
	trust_the_friend(&fixture);
	one = connected(fixture.socket_path);
	two = connected(fixture.socket_path);
	stamp = stamp_of(&fixture, "message", body);
	slow_disk_hold(stamp->nonce);
	send_frame(one, "fed.envelope", stamp, body, &first);
	g_assert_true(run_until(&fixture, disk_has_it, NULL, SOON_MS));

	/* The copy is refused while the first is neither answered nor acted on. */
	send_frame(two, "fed.envelope", stamp, body, &second);
	g_assert_true(run_until(&fixture, answer_is_in, &second, SOON_MS));
	g_assert_error(second.error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
	g_assert_nonnull(strstr(second.error->message, "replayed"));
	g_assert_false(first.done);
	g_assert_cmpuint(audited(fixture.daemon, "message", "delivered"), ==, 0);

	slow_disk_let_go();
	g_assert_true(run_until(&fixture, answer_is_in, &first, SOON_MS));
	g_assert_no_error(first.error);
	g_assert_cmpuint(audited(fixture.daemon, "message", "delivered"), ==, 1);

	answered_clear(&first);
	answered_clear(&second);
	clawt_client_disconnect(one);
	clawt_client_disconnect(two);
	fixture_teardown(&fixture);
}

/*
 * A key rotated and used at once: what the new key signed arrives while
 * the rotation is still being recorded.  And three connections, answered
 * in the order they spoke.
 */
static void
test_arrival_order_across_a_rotation(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtClient) one = NULL;
	g_autoptr(ClawtClient) two = NULL;
	g_autoptr(ClawtFedStamp) old_ping = NULL;
	g_autoptr(ClawtFedStamp) rotate = NULL;
	g_autoptr(ClawtFedStamp) new_ping = NULL;
	g_autoptr(ClawtFedStamp) forged = NULL;
	ClawtFleetKey *new_key;
	ClawtFleetKey *other_key;
	g_autofree gchar *new_public = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *proof = NULL;
	g_autofree gchar *body = NULL;
	Answered a[4];

	memset(a, 0, sizeof(a));
	fixture_setup(&fixture);
	one = connected(fixture.socket_path);
	two = connected(fixture.socket_path);
	new_key = clawt_fleet_key_generate(&error);
	other_key = clawt_fleet_key_generate(&error);
	g_assert_no_error(error);
	new_public = clawt_fleet_key_public_text(new_key);
	text = g_strdup_printf("rotate|%s|%s", fixture.peer_fleet, new_public);
	proof = clawt_fleet_key_sign_text(new_key, text);
	body = g_strdup_printf("{\"key\":\"%s\",\"proof\":\"%s\"}", new_public, proof);

	old_ping = stamp_of(&fixture, "ping", BODY);
	rotate = stamp_of(&fixture, "rotate", body);
	new_ping = stamp_by(&fixture, new_key, 1, "ping", BODY, "IPC fed.envelope");
	forged = stamp_by(&fixture, other_key, 1, "ping", BODY, "IPC fed.envelope");

	slow_disk_hold(old_ping->nonce);
	send_frame(one, "fed.envelope", old_ping, BODY, &a[0]);
	g_assert_true(run_until(&fixture, disk_has_it, NULL, SOON_MS));
	send_frame(two, "fed.envelope", rotate, body, &a[1]);
	run_until(&fixture, NULL, NULL, NEVER_MS);
	send_frame(one, "fed.envelope", new_ping, BODY, &a[2]);

	/* A third key is nobody's, rotation or not, and is told so at once. */
	send_frame(two, "fed.envelope", forged, BODY, &a[3]);
	g_assert_true(run_until(&fixture, answer_is_in, &a[3], SOON_MS));
	g_assert_error(a[3].error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
	run_until(&fixture, NULL, NULL, NEVER_MS);
	g_assert_false(a[0].done || a[1].done || a[2].done);

	slow_disk_let_go();
	g_assert_true(run_until(&fixture, answer_is_in, &a[2], SOON_MS));
	g_assert_true(a[0].done && a[1].done);
	g_assert_no_error(a[0].error);
	g_assert_no_error(a[1].error);
	g_assert_no_error(a[2].error);
	g_assert_cmpuint(a[0].order, <, a[1].order);
	g_assert_cmpuint(a[1].order, <, a[2].order);

	answered_clear(&a[0]);
	answered_clear(&a[1]);
	answered_clear(&a[2]);
	answered_clear(&a[3]);
	clawt_client_disconnect(one);
	clawt_client_disconnect(two);
	clawt_fleet_key_unref(new_key);
	clawt_fleet_key_unref(other_key);
	fixture_teardown(&fixture);
}

static void
test_link_revoked_meanwhile(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(ClawtClient) operator = NULL;
	g_autoptr(ClawtFedStamp) stamp = NULL;
	g_autofree gchar *body = message_body("m-revoked");
	Answered answered = { 0 };
	Answered revoked = { 0 };

	fixture_setup(&fixture);
	trust_the_friend(&fixture);
	client = connected(fixture.socket_path);
	operator = connected(fixture.socket_path);
	stamp = stamp_of(&fixture, "message", body);
	slow_disk_hold(stamp->nonce);
	send_frame(client, "fed.envelope", stamp, body, &answered);
	g_assert_true(run_until(&fixture, disk_has_it, NULL, SOON_MS));

	clawt_client_request_async(operator, "federation.peer.revoke",
	                           json_from_string("{\"alias\":\"friend\"}", NULL),
	                           NULL, on_ipc_answered, &revoked);
	g_assert_true(run_until(&fixture, answer_is_in, &revoked, SOON_MS));
	g_assert_no_error(revoked.error);

	slow_disk_let_go();
	g_assert_true(run_until(&fixture, answer_is_in, &answered, SOON_MS));
	g_assert_error(answered.error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
	g_assert_cmpuint(audited(fixture.daemon, "message", "delivered"), ==, 0);

	answered_clear(&answered);
	answered_clear(&revoked);
	clawt_client_disconnect(client);
	clawt_client_disconnect(operator);
	fixture_teardown(&fixture);
}

/* The sender is gone, so it will send this again: acting now would be twice. */
static void
test_connection_closed_meanwhile(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(ClawtClient) again = NULL;
	g_autoptr(ClawtFedStamp) stamp = NULL;
	g_autoptr(ClawtFedStamp) next = NULL;
	g_autofree gchar *body = message_body("m-closed");
	Answered lost = { 0 };
	Answered answered = { 0 };

	fixture_setup(&fixture);
	trust_the_friend(&fixture);
	client = connected(fixture.socket_path);
	stamp = stamp_of(&fixture, "message", body);
	slow_disk_hold(stamp->nonce);
	send_frame(client, "fed.envelope", stamp, body, &lost);
	g_assert_true(run_until(&fixture, disk_has_it, NULL, SOON_MS));
	clawt_client_disconnect(client);
	run_until(&fixture, NULL, NULL, NEVER_MS);
	slow_disk_let_go();
	run_until(&fixture, NULL, NULL, NEVER_MS);
	g_assert_cmpuint(audited(fixture.daemon, "message", "delivered"), ==, 0);
	g_assert_cmpuint(audited(fixture.daemon, "message", "refused"), ==, 1);

	/* Sent again, stamped anew, on a new connection: said once. */
	again = connected(fixture.socket_path);
	next = stamp_of(&fixture, "message", body);
	send_frame(again, "fed.envelope", next, body, &answered);
	g_assert_true(run_until(&fixture, answer_is_in, &answered, SOON_MS));
	g_assert_no_error(answered.error);
	g_assert_cmpuint(audited(fixture.daemon, "message", "delivered"), ==, 1);
	g_assert_cmpuint(audited(fixture.daemon, "message", "refused"), ==, 1);

	answered_clear(&lost);
	answered_clear(&answered);
	clawt_client_disconnect(again);
	fixture_teardown(&fixture);
}

static void
swallow(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        data
){
	(void)domain;
	(void)level;

	if (strstr(message, data) == NULL)
		g_error("an unexpected warning: %s", message);
}

typedef struct {
	GLogLevelFlags fatal;
	guint          handler;
} Quiet;

/* From here on a clawtilla warning must contain @about. */
static Quiet
expect_warnings(
	const gchar *about
){
	Quiet quiet;

	quiet.fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	quiet.handler = g_log_set_handler("Clawtilla",
	                                  G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL,
	                                  swallow, (gpointer)about);

	return quiet;
}

static void
expect_no_more_warnings(
	Quiet quiet
){
	g_log_remove_handler("Clawtilla", quiet.handler);
	g_log_set_always_fatal(quiet.fatal);
}

/* Not recorded, not acted on, and the sender is told to come back. */
static void
test_failed_write_refuses(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(ClawtFedStamp) stamp = NULL;
	g_autoptr(ClawtFedStamp) next = NULL;
	g_autofree gchar *body = message_body("m-failed");
	Answered answered = { 0 };
	Quiet quiet;

	fixture_setup(&fixture);
	trust_the_friend(&fixture);
	client = connected(fixture.socket_path);
	stamp = stamp_of(&fixture, "message", body);
	slow_disk_watch_for(stamp->nonce, 0);
	slow_disk_fail(TRUE);
	quiet = expect_warnings("a nonce was not recorded");
	send_frame(client, "fed.envelope", stamp, body, &answered);
	g_assert_true(run_until(&fixture, answer_is_in, &answered, SOON_MS));
	expect_no_more_warnings(quiet);
	slow_disk_fail(FALSE);
	/* What a fleet's outbox keeps and sends again. */
	g_assert_error(answered.error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED);
	g_assert_cmpuint(audited(fixture.daemon, "message", "delivered"), ==, 0);
	answered_clear(&answered);

	next = stamp_of(&fixture, "message", body);
	send_frame(client, "fed.envelope", next, body, &answered);
	g_assert_true(run_until(&fixture, answer_is_in, &answered, SOON_MS));
	g_assert_no_error(answered.error);
	g_assert_cmpuint(audited(fixture.daemon, "message", "delivered"), ==, 1);

	answered_clear(&answered);
	clawt_client_disconnect(client);
	fixture_teardown(&fixture);
}

/*
 * The daemon stops with the disk holding the write: the sender is
 * answered, the message is not acted on, the stop does not wait for ever,
 * and what the disk took in the end is a replay to the next daemon.
 */
static void
test_daemon_stops_meanwhile(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(ClawtClient) after = NULL;
	g_autoptr(ClawtFedStamp) stamp = NULL;
	Answered answered = { 0 };
	Answered replayed = { 0 };
	Quiet quiet;
	gint64 began;
	gint64 took;
	guint i;

	fixture_setup(&fixture);
	client = connected(fixture.socket_path);
	stamp = stamp_of(&fixture, "ping", BODY);
	slow_disk_hold(stamp->nonce);
	send_frame(client, "fed.envelope", stamp, BODY, &answered);
	g_assert_true(run_until(&fixture, disk_has_it, NULL, SOON_MS));

	quiet = expect_warnings("the disk still held");
	began = g_get_monotonic_time();
	daemon_stop(&fixture);
	took = g_get_monotonic_time() - began;
	expect_no_more_warnings(quiet);
	g_test_message("stopped in %" G_GINT64_FORMAT " ms", took / 1000);
	g_assert_cmpint(took, <, 20 * G_USEC_PER_SEC);
	g_assert_true(run_until(&fixture, answer_is_in, &answered, SOON_MS));
	g_assert_error(answered.error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED);

	/* The thread the stop left ends once its disk lets it. */
	slow_disk_let_go();
	for (i = 0; i < 2000 && !slow_disk_has_written_the_nonce(); i++)
		g_usleep(5000);
	g_assert_true(slow_disk_has_written_the_nonce());

	daemon_start(&fixture);
	after = connected(fixture.socket_path);
	send_frame(after, "fed.envelope", stamp, BODY, &replayed);
	g_assert_true(run_until(&fixture, answer_is_in, &replayed, SOON_MS));
	g_assert_error(replayed.error, CLAWT_ERROR, CLAWT_ERROR_AUTH);

	answered_clear(&answered);
	answered_clear(&replayed);
	clawt_client_disconnect(client);
	clawt_client_disconnect(after);
	fixture_teardown(&fixture);
}

/*
 * The rest of the daemon meanwhile: federation.db takes the outbox's
 * writes, and the audit is read behind what is still to be written.
 */
static void
test_the_rest_goes_on(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(ClawtFedStamp) stamp = NULL;
	g_autoptr(JsonObject) out = json_object_new();
	g_autofree gchar *body = message_body("m-rest");
	Answered answered = { 0 };
	Answered audit = { 0 };
	JsonArray *entries;
	gint64 began;

	fixture_setup(&fixture);
	trust_the_friend(&fixture);
	client = connected(fixture.socket_path);
	stamp = stamp_of(&fixture, "message", body);
	slow_disk_hold(stamp->nonce);
	send_frame(client, "fed.envelope", stamp, body, &answered);
	g_assert_true(run_until(&fixture, disk_has_it, NULL, SOON_MS));

	json_object_set_string_member(out, "id", "o1");
	json_object_set_string_member(out, "alias", "friend");
	json_object_set_string_member(out, "kind", "message");
	json_object_set_string_member(out, "body", "{}");
	began = g_get_monotonic_time();
	clawt_fed_store_outbox_put(fixture.daemon->fed_store, out);
	/* Well inside the two seconds SQLite waits for another writer. */
	g_assert_cmpint(g_get_monotonic_time() - began, <, G_USEC_PER_SEC);
	clawt_fed_store_outbox_remove(fixture.daemon->fed_store, "o1");

	clawt_client_request_async(client, "federation.audit",
	                           json_from_string("{\"limit\":5}", NULL), NULL,
	                           on_ipc_answered, &audit);
	run_until(&fixture, NULL, NULL, NEVER_MS);
	g_assert_false(audit.done);
	slow_disk_let_go();
	g_assert_true(run_until(&fixture, answer_is_in, &audit, SOON_MS));
	g_assert_no_error(audit.error);
	answered_clear(&audit);

	/* And one asked for after the answer has the line about it. */
	g_assert_true(run_until(&fixture, answer_is_in, &answered, SOON_MS));
	clawt_client_request_async(client, "federation.audit",
	                           json_from_string("{\"limit\":5}", NULL), NULL,
	                           on_ipc_answered, &audit);
	g_assert_true(run_until(&fixture, answer_is_in, &audit, SOON_MS));
	g_assert_no_error(audit.error);
	entries = json_object_get_array_member(json_node_get_object(audit.reply), "entries");
	g_assert_cmpuint(json_array_get_length(entries), >, 0);
	g_assert_cmpstr(json_object_get_string_member(
		json_array_get_object_element(entries, 0), "kind"), ==, "message");

	answered_clear(&answered);
	answered_clear(&audit);
	clawt_client_disconnect(client);
	fixture_teardown(&fixture);
}

/* Anybody can sign an accept, so few of them may wait at once. */
static void
test_waiting_accepts_are_bounded(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtClient) client = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *body = NULL;
	Answered a[17];
	guint i;

	memset(a, 0, sizeof(a));
	fixture_setup(&fixture);
	client = connected(fixture.socket_path);
	key = clawt_fleet_key_public_text(fixture.peer_key);
	body = g_strdup_printf("{\"invite_id\":\"none\",\"key\":\"%s\"}", key);

	for (i = 0; i < G_N_ELEMENTS(a); i++) {
		g_autoptr(ClawtFedStamp) stamp = stamp_by(
			&fixture, fixture.peer_key, 0, "invite", body, "IPC fed.invite");

		if (i == 0)
			slow_disk_hold(stamp->nonce);

		send_frame(client, "fed.invite", stamp, body, &a[i]);
	}

	g_assert_true(run_until(&fixture, answer_is_in, &a[16], SOON_MS));
	g_assert_error(a[16].error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED);

	for (i = 0; i < 16; i++)
		g_assert_false(a[i].done);

	slow_disk_let_go();
	g_assert_true(run_until(&fixture, answer_is_in, &a[15], SOON_MS));

	for (i = 0; i < G_N_ELEMENTS(a); i++) {
		g_assert_true(a[i].done);
		answered_clear(&a[i]);
	}

	clawt_client_disconnect(client);
	fixture_teardown(&fixture);
}

/* fed.hello: whose connection it is waits too, and nothing slips in behind. */
static void
test_hello_door(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(ClawtFedStamp) stamp = NULL;
	Answered hello = { 0 };
	Answered behind = { 0 };
	Answered copy = { 0 };

	fixture_setup(&fixture);
	client = connected(fixture.socket_path);
	stamp = stamp_by(&fixture, fixture.peer_key, 0, "hello", BODY, "IPC fed.hello");
	slow_disk_hold(stamp->nonce);
	send_frame(client, "fed.hello", stamp, BODY, &hello);
	g_assert_true(run_until(&fixture, disk_has_it, NULL, SOON_MS));

	clawt_client_request_async(client, "agent.list", NULL, NULL,
	                           on_ipc_answered, &behind);
	g_assert_true(run_until(&fixture, answer_is_in, &behind, SOON_MS));
	g_assert_error(behind.error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
	g_assert_false(hello.done);
	answered_clear(&behind);

	slow_disk_let_go();
	g_assert_true(run_until(&fixture, answer_is_in, &hello, SOON_MS));
	g_assert_no_error(hello.error);
	g_assert_true(json_object_get_boolean_member(
		json_node_get_object(hello.reply), "known"));

	/* The fleet's connection now, and no client's; and the copy is nobody. */
	clawt_client_request_async(client, "agent.list", NULL, NULL,
	                           on_ipc_answered, &behind);
	g_assert_true(run_until(&fixture, answer_is_in, &behind, SOON_MS));
	g_assert_error(behind.error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
	send_frame(client, "fed.hello", stamp, BODY, &copy);
	g_assert_true(run_until(&fixture, answer_is_in, &copy, SOON_MS));
	g_assert_no_error(copy.error);
	g_assert_false(json_object_get_boolean_member(
		json_node_get_object(copy.reply), "known"));

	answered_clear(&hello);
	answered_clear(&behind);
	answered_clear(&copy);
	clawt_client_disconnect(client);
	fixture_teardown(&fixture);
}

/* ── The listener ────────────────────────────────────────────────── */

static SoupSession *
listener_session(
	Fixture *fixture
){
	g_autofree gchar *path = g_build_filename(fixture->dir, "fed.sock", NULL);
	g_autoptr(GSocketAddress) address = g_unix_socket_address_new(path);

	return soup_session_new_with_options("remote-connectable", address, NULL);
}

static void
put_header(
	const gchar *name,
	const gchar *value,
	gpointer     data
){
	soup_message_headers_replace(data, name, value);
}

static void
on_http_answered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Answered *answered = data;
	SoupMessage *message = soup_session_get_async_result_message(
		SOUP_SESSION(source), result);
	g_autoptr(GBytes) bytes = soup_session_send_and_read_finish(
		SOUP_SESSION(source), result, &answered->error);

	answered->status = soup_message_get_status(message);
	answered->done = TRUE;
	answered->order = ++answers_so_far;
}

static void
post_envelope(
	SoupSession         *session,
	const ClawtFedStamp *stamp,
	const gchar         *body,
	GCancellable        *cancellable,
	Answered            *answered
){
	g_autoptr(SoupMessage) message = soup_message_new(
		"POST", "http://fleet.invalid/fed/v1/envelope");
	g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));

	clawt_fed_stamp_to_headers(stamp, put_header,
	                           soup_message_get_request_headers(message));
	soup_message_set_request_body_from_bytes(message, "application/json", bytes);
	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT,
	                                 cancellable, on_http_answered, answered);
}

static void
test_http_door(void)
{
	Fixture fixture = { 0 };
	g_autoptr(SoupSession) session = NULL;
	g_autoptr(GCancellable) hang_up = g_cancellable_new();
	g_autoptr(ClawtFedStamp) stamp = NULL;
	g_autoptr(ClawtFedStamp) lost_stamp = NULL;
	g_autoptr(ClawtFedStamp) stopped_stamp = NULL;
	g_autofree gchar *body = message_body("m-http");
	Answered first = { 0 };
	Answered copy = { 0 };
	Answered lost = { 0 };
	Answered stopped = { 0 };
	Quiet quiet;

	fixture_setup(&fixture);
	trust_the_friend(&fixture);
	session = listener_session(&fixture);
	stamp = stamp_by(&fixture, fixture.peer_key, 0, "message", body,
	                 "POST /fed/v1/envelope");
	slow_disk_hold(stamp->nonce);
	post_envelope(session, stamp, body, NULL, &first);
	g_assert_true(run_until(&fixture, disk_has_it, NULL, SOON_MS));
	post_envelope(session, stamp, body, NULL, &copy);
	g_assert_true(run_until(&fixture, answer_is_in, &copy, SOON_MS));
	g_assert_cmpuint(copy.status, ==, 401);
	g_assert_false(first.done);
	slow_disk_let_go();
	g_assert_true(run_until(&fixture, answer_is_in, &first, SOON_MS));
	g_assert_cmpuint(first.status, ==, 200);
	g_assert_cmpuint(audited(fixture.daemon, "message", "delivered"), ==, 1);

	/* One whose sender hangs up is not acted on: it is sent again. */
	lost_stamp = stamp_by(&fixture, fixture.peer_key, 0, "message", body,
	                      "POST /fed/v1/envelope");
	slow_disk_hold(lost_stamp->nonce);
	post_envelope(session, lost_stamp, body, hang_up, &lost);
	g_assert_true(run_until(&fixture, disk_has_it, NULL, SOON_MS));
	g_cancellable_cancel(hang_up);
	g_assert_true(run_until(&fixture, answer_is_in, &lost, SOON_MS));
	run_until(&fixture, NULL, NULL, NEVER_MS);
	slow_disk_let_go();
	run_until(&fixture, NULL, NULL, NEVER_MS);
	g_assert_cmpuint(audited(fixture.daemon, "message", "delivered"), ==, 1);

	/* And one that waits when the daemon stops is not left hanging. */
	stopped_stamp = stamp_by(&fixture, fixture.peer_key, 0, "message", body,
	                         "POST /fed/v1/envelope");
	slow_disk_hold(stopped_stamp->nonce);
	post_envelope(session, stopped_stamp, body, NULL, &stopped);
	g_assert_true(run_until(&fixture, disk_has_it, NULL, SOON_MS));
	quiet = expect_warnings("the disk still held");
	daemon_stop(&fixture);
	expect_no_more_warnings(quiet);
	g_assert_true(run_until(&fixture, answer_is_in, &stopped, SOON_MS));
	g_assert_cmpuint(stopped.status, !=, 200);
	slow_disk_let_go();
	daemon_start(&fixture);

	answered_clear(&first);
	answered_clear(&copy);
	answered_clear(&lost);
	answered_clear(&stopped);
	soup_session_abort(session);
	g_clear_object(&session);
	fixture_teardown(&fixture);
}

typedef struct {
	SoupWebsocketConnection *socket;
	gboolean                 done;
	gboolean                 closed;
	guint                    frames;
} Stream;

static void
on_stream_frame(
	SoupWebsocketConnection *socket,
	gint                     type,
	GBytes                  *bytes,
	gpointer                 data
){
	(void)socket;
	(void)type;
	(void)bytes;
	((Stream *)data)->frames++;
}

static void
on_stream_closed(
	SoupWebsocketConnection *socket,
	gpointer                 data
){
	(void)socket;
	((Stream *)data)->closed = TRUE;
}

static void
on_stream_open(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Stream *stream = data;

	stream->socket = soup_session_websocket_connect_finish(
		SOUP_SESSION(source), result, NULL);
	stream->done = TRUE;

	if (stream->socket != NULL) {
		g_signal_connect(stream->socket, "message",
		                 G_CALLBACK(on_stream_frame), stream);
		g_signal_connect(stream->socket, "closed",
		                 G_CALLBACK(on_stream_closed), stream);
	}
}

static void
open_stream(
	SoupSession         *session,
	const ClawtFedStamp *stamp,
	Stream              *stream
){
	g_autoptr(SoupMessage) message = soup_message_new(
		"GET", "http://fleet.invalid/fed/v1/events");

	clawt_fed_stamp_to_headers(stamp, put_header,
	                           soup_message_get_request_headers(message));
	soup_session_websocket_connect_async(session, message, NULL, NULL,
	                                     G_PRIORITY_DEFAULT, NULL,
	                                     on_stream_open, stream);
}

static gboolean
stream_has_a_frame(
	gpointer data
){
	return ((Stream *)data)->frames > 0;
}

static gboolean
stream_is_closed(
	gpointer data
){
	Stream *stream = data;

	return stream->done && (stream->socket == NULL || stream->closed);
}

static void
stream_clear(
	Stream *stream
){
	if (stream->socket == NULL)
		return;

	g_signal_handlers_disconnect_by_data(stream->socket, stream);

	if (soup_websocket_connection_get_state(stream->socket) ==
	    SOUP_WEBSOCKET_STATE_OPEN)
		soup_websocket_connection_close(stream->socket,
		                                SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);

	g_clear_object(&stream->socket);
}

/* The event stream says nothing until its nonce is written. */
static void
test_stream_door(void)
{
	Fixture fixture = { 0 };
	g_autoptr(SoupSession) session = NULL;
	g_autoptr(ClawtFedStamp) stamp = NULL;
	Stream first = { 0 };
	Stream copy = { 0 };

	fixture_setup(&fixture);
	session = listener_session(&fixture);
	stamp = stamp_by(&fixture, fixture.peer_key, 0, "events", "",
	                 "GET /fed/v1/events");
	slow_disk_hold(stamp->nonce);
	open_stream(session, stamp, &first);
	g_assert_true(run_until(&fixture, disk_has_it, NULL, SOON_MS));
	open_stream(session, stamp, &copy);
	g_assert_true(run_until(&fixture, stream_is_closed, &copy, SOON_MS));
	g_assert_cmpuint(copy.frames, ==, 0);
	run_until(&fixture, NULL, NULL, NEVER_MS);
	g_assert_cmpuint(first.frames, ==, 0);

	slow_disk_let_go();
	g_assert_true(run_until(&fixture, stream_has_a_frame, &first, SOON_MS));
	g_assert_false(first.closed);

	stream_clear(&first);
	stream_clear(&copy);
	run_until(&fixture, NULL, NULL, NEVER_MS);
	soup_session_abort(session);
	g_clear_object(&session);
	fixture_teardown(&fixture);
}

/* ── Down the link we dial ───────────────────────────────────────── */

static gboolean
friend_hears_us(
	gpointer data
){
	ClawtDaemon *friend = data;

	return clawt_daemon_federation_test_push(friend, "home", friend->fed_key,
	                                         friend->fed_key_index, "nothing",
	                                         "{}", 1) > 0;
}

/*
 * A fleet with no address for us pushes down the link we keep to it.  The
 * friend is a daemon of its own here, and it is its nonce, written by us,
 * that is held; its fleet id stands beside it in the same row.
 */
static void
test_push_door(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtDaemon) friend = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *our_key = NULL;
	g_autofree gchar *their_key = NULL;
	g_autofree gchar *body = message_body("m-push");
	g_autofree gchar *refused = message_body("m-push-refused");
	ClawtFedPeer *peer;
	Quiet quiet;

	fixture_setup(&fixture);
	path = g_build_filename(fixture.dir, "friend.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/friend\"\n"
		"  socket: \"%s/f.sock\"\n"
		"  automation_dir: \"%s/friend-pods\"\n"
		"secrets:\n  dir: \"%s/friend-secrets\"\n"
		"skills:\n  dir: \"%s/friend-skills\"\n"
		"defaults:\n  workspace_root: \"%s/friend-agents\"\n"
		"federation:\n  enabled: true\n  name: \"Friend\"\n"
		"agents:\n  - id: chief\n    runtime:\n      autostart: false\n",
		fixture.dir, fixture.dir, fixture.dir, fixture.dir, fixture.dir,
		fixture.dir);
	g_assert_true(g_file_set_contents(path, yaml, -1, &error));
	friend = clawt_daemon_new(path, fixture.context);
	clawt_daemon_start(friend, &error);
	g_assert_no_error(error);

	our_key = clawt_fleet_key_public_text(fixture.daemon->fed_key);
	their_key = clawt_fleet_key_public_text(friend->fed_key);
	g_assert_true(clawt_fed_registry_add(friend->fed_registry,
		clawt_fed_peer_new("home", fixture.daemon->fed_fleet_id, our_key), &error));
	g_assert_no_error(error);
	clawt_daemon_federation_refresh_links(friend);
	peer = clawt_fed_peer_new("dialled", friend->fed_fleet_id, their_key);
	peer->tier = CLAWT_FED_TIER_OWNED;
	peer->endpoint = g_strdup_printf("unix:%s/f.sock#ipc", fixture.dir);
	g_assert_true(clawt_fed_registry_add(fixture.daemon->fed_registry, peer, &error));
	g_assert_no_error(error);
	clawt_daemon_federation_refresh_links(fixture.daemon);
	g_assert_true(run_until(&fixture, friend_hears_us, friend, SOON_MS));
	run_until(&fixture, NULL, NULL, NEVER_MS);

	/* The same push twice, while the first is being written: said once. */
	slow_disk_hold(friend->fed_fleet_id);
	g_assert_cmpuint(clawt_daemon_federation_test_push(
		friend, "home", friend->fed_key, friend->fed_key_index, "message",
		body, 2), ==, 2);
	g_assert_true(run_until(&fixture, disk_has_it, NULL, SOON_MS));
	run_until(&fixture, NULL, NULL, NEVER_MS);
	g_assert_cmpuint(audited(fixture.daemon, "message", "delivered"), ==, 0);
	g_assert_cmpuint(audited(fixture.daemon, "message", "refused"), ==, 1);
	slow_disk_let_go();
	run_until(&fixture, NULL, NULL, NEVER_MS * 3);
	g_assert_cmpuint(audited(fixture.daemon, "message", "delivered"), ==, 1);

	/* One that cannot be recorded: the friend is told, not left waiting. */
	slow_disk_watch_for(friend->fed_fleet_id, 0);
	slow_disk_fail(TRUE);
	quiet = expect_warnings("federation: a");
	g_assert_cmpuint(clawt_daemon_federation_test_push(
		friend, "home", friend->fed_key, friend->fed_key_index, "message",
		refused, 1), ==, 1);
	run_until(&fixture, NULL, NULL, NEVER_MS * 3);
	expect_no_more_warnings(quiet);
	slow_disk_fail(FALSE);
	g_assert_cmpuint(audited(fixture.daemon, "message", "delivered"), ==, 1);
	g_assert_cmpuint(audited(friend, "delivery", "ok"), >=, 2);

	clawt_daemon_stop(friend);
	clawt_test_daemon_stopped();
	g_clear_object(&friend);
	fixture_teardown(&fixture);
}

int
main(int argc, char **argv)
{
	slow_disk_install();
	clawt_test_init(&argc, &argv);

	g_test_add_func("/fed-nonce-slow-disk/control/fast-write",
	                test_loop_turns_while_the_nonce_is_written_at_once);
	g_test_add_func("/fed-nonce-slow-disk/control/replay-after-restart",
	                test_an_answered_message_is_a_replay_after_a_restart);
	g_test_add_func("/fed-nonce-slow-disk/held-write/loop-turns",
	                test_loop_turns_while_the_nonce_write_is_held);
	g_test_add_func("/fed-nonce-slow-disk/pending/second-copy",
	                test_second_copy_is_refused);
	g_test_add_func("/fed-nonce-slow-disk/pending/arrival-order",
	                test_arrival_order_across_a_rotation);
	g_test_add_func("/fed-nonce-slow-disk/pending/link-revoked",
	                test_link_revoked_meanwhile);
	g_test_add_func("/fed-nonce-slow-disk/pending/connection-closed",
	                test_connection_closed_meanwhile);
	g_test_add_func("/fed-nonce-slow-disk/pending/write-fails",
	                test_failed_write_refuses);
	g_test_add_func("/fed-nonce-slow-disk/pending/daemon-stops",
	                test_daemon_stops_meanwhile);
	g_test_add_func("/fed-nonce-slow-disk/pending/the-rest-goes-on",
	                test_the_rest_goes_on);
	g_test_add_func("/fed-nonce-slow-disk/pending/accepts-bounded",
	                test_waiting_accepts_are_bounded);
	g_test_add_func("/fed-nonce-slow-disk/doors/hello", test_hello_door);
	g_test_add_func("/fed-nonce-slow-disk/doors/http", test_http_door);
	g_test_add_func("/fed-nonce-slow-disk/doors/stream", test_stream_door);
	g_test_add_func("/fed-nonce-slow-disk/doors/push", test_push_door);

	return g_test_run();
}
