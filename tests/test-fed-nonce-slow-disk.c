/*
 * test-fed-nonce-slow-disk.c - A federation message while the disk is slow
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A message from a linked fleet is admitted once its nonce is recorded in
 * federation.db.  Here the write that carries the nonce waits, as it does
 * on a slow disk, and the daemon's main loop must go on meanwhile.
 *
 * The slow disk is SQLite's own VFS with one write held.  A real daemon
 * takes a signed envelope on its real socket.  No test here says when the
 * message must be answered, only that it is not answered before its nonce
 * is written.
 */

/*
 * clawt-test: serial
 * One case bounds the time between two turns of the daemon's loop.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* memmem() */
#endif

#include <clawtilla.h>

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
	int rc;

	g_mutex_lock(&disk.lock);
	carries_nonce = disk.nonce != NULL && !disk.nonce_seen &&
		memmem(data, (gsize)size, disk.nonce, strlen(disk.nonce)) != NULL;

	if (carries_nonce) {
		disk.nonce_seen = TRUE;
		delay_usec = disk.delay_usec;
	}

	g_mutex_unlock(&disk.lock);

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
	    g_str_has_suffix(name, "/federation.db-wal")) {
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

	return g_test_run();
}
