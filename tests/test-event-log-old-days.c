/*
 * test-event-log-old-days.c - A rare subject and the days already past
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * test-event-log.c has a common subject, so a limited read stops early.
 * Here the subject is rare: the limit is never filled, and what matters
 * is what the days already past cost.
 *
 * An old day on a slow disk is a FIFO: a reader waits in read() until the
 * thread behind it answers, and that thread knows whether anybody opened
 * it.  No test here says how the log must be read.
 */

/*
 * clawt-test: serial
 * One case bounds the time between two watchdog pings.
 */

#include <clawtilla.h>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

#define WATCHDOG_USEC     (1 * G_USEC_PER_SEC)
#define SLOW_READ_USEC    (3 * G_USEC_PER_SEC)
#define GIVE_UP_USEC      (30 * G_USEC_PER_SEC)
#define BIG_DAY_BYTES     (16 * 1024 * 1024)
#define SMALL_DAY_BYTES   (64 * 1024)
#define OLD_DAYS          (3)

/* ── An old day on a slow disk ───────────────────────────────────── */

typedef struct {
	gchar   *path;
	gint64   delay_usec;   /* how long the first read waits */
	gint     opened;       /* somebody opened it for reading */
	gint     stop;
	GThread *thread;
} SlowDay;

static gpointer
slow_day_thread(
	gpointer data
){
	static const gchar line[] =
		"{\"kind\":\"agent.typing\",\"subject\":\"chief\",\"ts\":1}\n";
	SlowDay *day = data;

	while (!g_atomic_int_get(&day->stop)) {
		/* ENXIO until there is a reader */
		gint fd = open(day->path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);

		if (fd < 0) {
			g_usleep(1000);
			continue;
		}

		if (!g_atomic_int_get(&day->opened)) {
			g_atomic_int_set(&day->opened, 1);
			g_usleep(day->delay_usec);
			g_assert_cmpint(write(fd, line, strlen(line)), ==,
			                (gssize)strlen(line));
		}

		close(fd);
		g_usleep(1000);
	}

	return NULL;
}

/* The file of @days_ago, which is well inside the thirty that are kept. */
static gchar *
old_day_path(
	const gchar *events_dir,
	gint         days_ago
){
	g_autoptr(GDateTime) now = g_date_time_new_now_utc();
	g_autoptr(GDateTime) then = g_date_time_add_days(now, -days_ago);
	g_autofree gchar *name = g_date_time_format(then, "%Y-%m-%d.ndjson");

	return g_build_filename(events_dir, name, NULL);
}

static void
slow_day_start(
	SlowDay     *day,
	const gchar *events_dir,
	gint64       delay_usec
){
	memset(day, 0, sizeof(*day));
	g_assert_cmpint(g_mkdir_with_parents(events_dir, 0700), ==, 0);
	day->path = old_day_path(events_dir, 10);
	day->delay_usec = delay_usec;
	g_assert_cmpint(mkfifo(day->path, 0600), ==, 0);
	day->thread = g_thread_new("slow-day", slow_day_thread, day);
}

static void
slow_day_stop(
	SlowDay *day
){
	g_atomic_int_set(&day->stop, 1);
	g_thread_join(day->thread);
	g_free(day->path);
}

/* ── A daemon ────────────────────────────────────────────────────── */

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	gchar        *events_dir;
	gchar        *socket_path;
	GMainContext *context;
	ClawtDaemon  *daemon;
} Fixture;

static void
fixture_setup(
	Fixture *fixture
){
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-old-days-XXXXXX", &error);
	g_assert_no_error(error);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml", NULL);
	fixture->events_dir = g_build_filename(fixture->dir, "state", "events",
	                                       NULL);
	fixture->socket_path = g_build_filename(fixture->dir, "d.sock", NULL);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"agents:\n  - id: worker\n    runtime:\n      autostart: false\n",
		fixture->dir, fixture->socket_path, fixture->dir, fixture->dir,
		fixture->dir);
	g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1, &error));
	fixture->context = g_main_context_new();
}

static void
fixture_teardown(
	Fixture *fixture
){
	g_clear_object(&fixture->daemon);

	while (g_main_context_iteration(fixture->context, FALSE))
		;

	g_main_context_unref(fixture->context);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->config_path);
	g_free(fixture->events_dir);
	g_free(fixture->socket_path);
}

/* ── event.list, seen by the watchdog ────────────────────────────── */

typedef struct {
	Fixture *fixture;
	gint     fd;
	gint64   longest_gap;
	gboolean answered;
	gchar   *failure;
} Systemd;

/* Waits for a WATCHDOG=1; FALSE when none came in time. */
static gboolean
wait_for_ping(
	Systemd *systemd
){
	gchar buffer[256];
	gssize n;

	while ((n = recv(systemd->fd, buffer, sizeof(buffer) - 1, 0)) >= 0) {
		buffer[n] = '\0';

		if (g_str_equal(buffer, "WATCHDOG=1"))
			return TRUE;
	}

	return FALSE;
}

static gpointer
ask_for_a_rare_subject(
	gpointer data
){
	Systemd *systemd = data;
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(GError) error = NULL;

	g_main_context_push_thread_default(context);
	client = clawt_client_new(systemd->fixture->socket_path);

	if (clawt_client_connect(client, &error))
		reply = clawt_client_request(
			client, "event.list",
			json_from_string("{\"subject\":\"nobody\",\"limit\":5}", NULL),
			&error);

	if (reply == NULL)
		systemd->failure = g_strdup(error != NULL ? error->message
		                                          : "no reply");

	clawt_client_disconnect(client);
	g_clear_object(&client);

	/* The read it had cancelled holds it until it is dispatched. */
	while (g_main_context_iteration(context, FALSE))
		;

	g_main_context_pop_thread_default(context);
	g_atomic_int_set(&systemd->answered, TRUE);

	return NULL;
}

/* Pings are timed from before the request to the first one after it. */
static gpointer
systemd_thread(
	gpointer data
){
	Systemd *systemd = data;
	GThread *asker;
	gint64 last;
	gboolean over = FALSE;

	if (!wait_for_ping(systemd)) {
		systemd->failure = g_strdup("the daemon never pinged");
		clawt_daemon_quit(systemd->fixture->daemon);
		return NULL;
	}

	last = g_get_monotonic_time();
	asker = g_thread_new("asker", ask_for_a_rare_subject, systemd);

	while (!over) {
		gint64 now;

		over = g_atomic_int_get(&systemd->answered);

		if (!wait_for_ping(systemd))
			break;

		now = g_get_monotonic_time();
		systemd->longest_gap = MAX(systemd->longest_gap, now - last);
		last = now;
	}

	g_thread_join(asker);

	if (!over && systemd->failure == NULL)
		systemd->failure = g_strdup("the pings stopped for good");

	clawt_daemon_quit(systemd->fixture->daemon);

	return NULL;
}

static gint64
longest_ping_gap_during_event_list(
	gint64 delay_usec
){
	Fixture fixture = { 0 };
	Systemd systemd = { 0 };
	SlowDay day;
	GThread *thread;
	g_autofree gchar *notify_path = NULL;
	g_autofree gchar *watchdog = g_strdup_printf("%" G_GINT64_FORMAT,
	                                             (gint64)WATCHDOG_USEC);
	struct sockaddr_un address = { 0 };
	struct timeval patience = { GIVE_UP_USEC / G_USEC_PER_SEC, 0 };

	fixture_setup(&fixture);
	slow_day_start(&day, fixture.events_dir, delay_usec);

	notify_path = g_build_filename(fixture.dir, "notify.sock", NULL);
	address.sun_family = AF_UNIX;
	g_strlcpy(address.sun_path, notify_path, sizeof(address.sun_path));
	systemd.fixture = &fixture;
	systemd.fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	g_assert_cmpint(systemd.fd, >=, 0);
	g_assert_cmpint(bind(systemd.fd, (struct sockaddr *)&address,
	                     sizeof(address)), ==, 0);
	g_assert_cmpint(setsockopt(systemd.fd, SOL_SOCKET, SO_RCVTIMEO, &patience,
	                           sizeof(patience)), ==, 0);
	g_setenv("NOTIFY_SOCKET", notify_path, TRUE);
	g_setenv("WATCHDOG_USEC", watchdog, TRUE);
	g_unsetenv("WATCHDOG_PID");

	fixture.daemon = clawt_daemon_new(fixture.config_path, fixture.context);
	thread = g_thread_new("systemd", systemd_thread, &systemd);
	g_assert_cmpint(clawt_daemon_run(fixture.daemon), ==, 0);
	g_thread_join(thread);

	g_assert_cmpstr(systemd.failure, ==, NULL);
	g_test_message("old day read: %s; longest time between pings %"
	               G_GINT64_FORMAT " ms, watchdog %" G_GINT64_FORMAT " ms",
	               g_atomic_int_get(&day.opened) ? "yes" : "no",
	               systemd.longest_gap / 1000, (gint64)WATCHDOG_USEC / 1000);

	close(systemd.fd);
	slow_day_stop(&day);
	fixture_teardown(&fixture);

	return systemd.longest_gap;
}

static void
test_event_list_over_a_fast_old_day_keeps_the_watchdog_fed(void)
{
	gint64 longest_ping_gap = longest_ping_gap_during_event_list(0);

	g_assert_cmpint(longest_ping_gap, <, WATCHDOG_USEC);
}

static void
test_event_list_over_a_slow_old_day_keeps_the_watchdog_fed(void)
{
	gint64 longest_ping_gap =
		longest_ping_gap_during_event_list(SLOW_READ_USEC);

	g_assert_cmpint(longest_ping_gap, <, WATCHDOG_USEC);
}

/* ── Many requests, and a stop, while the disk holds one ──────────── */

#define ASKED (40)   /* more than the 32 the daemon holds */

typedef struct {
	guint refused;    /* told at once that too many are held */
	guint stopped;    /* told that the daemon is stopping */
	guint answered;
	guint other;
} Answers;

static void
on_event_list_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Answers *answers = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply =
		clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);

	if (reply != NULL)
		answers->answered++;
	else if (g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT))
		answers->refused++;
	else if (g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED))
		answers->stopped++;
	else {
		g_test_message("event.list: %s", error->message);
		answers->other++;
	}
}

/*
 * Asking again and again while an old day is on a slow disk: what is over
 * the bound is refused at once, a request that needs a worker of the
 * process's own is still answered, and a stop answers the rest without
 * waiting for the disk.
 */
static void
test_repeated_requests_are_bounded_and_a_stop_answers_them(void)
{
	Fixture fixture = { 0 };
	Answers answers = { 0 };
	SlowDay day;
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonNode) usage = NULL;
	g_autoptr(GError) error = NULL;
	gint64 give_up;
	gint64 started;
	gint64 stop_took;
	guint i;

	fixture_setup(&fixture);
	slow_day_start(&day, fixture.events_dir, SLOW_READ_USEC);
	fixture.daemon = clawt_daemon_new(fixture.config_path, fixture.context);
	g_assert_true(clawt_daemon_start(fixture.daemon, &error));
	g_assert_no_error(error);

	g_main_context_push_thread_default(fixture.context);
	client = clawt_client_new(fixture.socket_path);
	g_assert_true(clawt_client_connect(client, &error));
	g_assert_no_error(error);

	started = g_get_monotonic_time();
	for (i = 0; i < ASKED; i++)
		clawt_client_request_async(
			client, "event.list",
			json_from_string("{\"subject\":\"nobody\"}", NULL), NULL,
			on_event_list_answer, &answers);

	give_up = g_get_monotonic_time() + GIVE_UP_USEC;
	while (answers.refused < ASKED - 32 &&
	       g_get_monotonic_time() < give_up)
		if (!g_main_context_iteration(fixture.context, FALSE))
			g_usleep(1000);

	usage = clawt_client_request(client, "usage.summary", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(usage);

	/* All of it while the disk still held the first. */
	g_assert_cmpint(g_get_monotonic_time() - started, <, SLOW_READ_USEC);
	g_assert_cmpuint(answers.refused, ==, ASKED - 32);
	g_assert_cmpuint(answers.answered, ==, 0);

	started = g_get_monotonic_time();
	clawt_daemon_stop(fixture.daemon);
	stop_took = g_get_monotonic_time() - started;
	clawt_test_daemon_stopped();

	while (answers.stopped + answers.other < 32 &&
	       g_get_monotonic_time() < give_up)
		if (!g_main_context_iteration(fixture.context, FALSE))
			g_usleep(1000);

	g_assert_cmpuint(answers.stopped, ==, 32);
	g_assert_cmpuint(answers.other, ==, 0);
	g_test_message("the stop took %" G_GINT64_FORMAT " ms", stop_took / 1000);

	clawt_client_disconnect(client);
	g_clear_object(&client);
	g_main_context_pop_thread_default(fixture.context);
	/* Lets the reader go; what it read has nobody left to hear it. */
	slow_day_stop(&day);
	fixture_teardown(&fixture);
}

/* ── The event condition ─────────────────────────────────────────── */

static void
on_evaluated(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GAsyncResult **out = user_data;

	(void)source;
	*out = g_object_ref(result);
}

/* As a wait or a routine evaluates one: async, from the daemon's loop. */
static JsonNode *
look(
	Fixture        *fixture,
	ClawtCondition *tree,
	JsonObject     *prior,
	gint64         *longest_turn
){
	g_autoptr(ClawtConditionContext) ctx =
		clawt_daemon_condition_context(fixture->daemon, "worker");
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	JsonNode *eval;
	gint64 give_up = g_get_monotonic_time() + GIVE_UP_USEC;

	*longest_turn = 0;
	g_main_context_push_thread_default(fixture->context);
	clawt_condition_evaluate_async(tree, ctx, prior, NULL, on_evaluated,
	                               &result);
	g_main_context_pop_thread_default(fixture->context);

	while (result == NULL && g_get_monotonic_time() < give_up) {
		gint64 started = g_get_monotonic_time();

		if (!g_main_context_iteration(fixture->context, FALSE))
			g_usleep(1000);

		*longest_turn = MAX(*longest_turn, g_get_monotonic_time() - started);
	}

	g_assert_nonnull(result);
	eval = clawt_condition_evaluate_finish(tree, result, &error);
	g_assert_no_error(error);

	return eval;
}

/*
 * The second look asks for what happened since the first, moments ago.
 * No day that ended before then can hold the answer.
 */
static void
test_an_event_condition_leaves_days_before_its_window_alone(void)
{
	Fixture fixture = { 0 };
	SlowDay day;
	g_autoptr(JsonNode) when = json_from_string(
		"{\"kind\":\"event\",\"event\":\"test.happened\","
		"\"agent\":\"worker\"}", NULL);
	g_autoptr(ClawtCondition) tree = NULL;
	g_autoptr(JsonNode) first = NULL;
	g_autoptr(JsonNode) second = NULL;
	g_autoptr(ClawtEvent) happened = NULL;
	g_autoptr(GError) error = NULL;
	gint64 longest_turn;
	gint64 started;
	gboolean opened_a_day_before_the_window;

	fixture_setup(&fixture);
	slow_day_start(&day, fixture.events_dir, SLOW_READ_USEC);
	fixture.daemon = clawt_daemon_new(fixture.config_path, fixture.context);
	g_assert_true(clawt_daemon_start(fixture.daemon, &error));
	g_assert_no_error(error);

	tree = clawt_condition_parse_json(when, "when", &error);
	g_assert_no_error(error);
	first = look(&fixture, tree, NULL, &longest_turn);
	g_assert_cmpstr(json_object_get_string_member(
		json_node_get_object(first), "result"), ==, "false");
	g_assert_false(g_atomic_int_get(&day.opened));

	happened = clawt_event_new("test.happened", "worker");
	clawt_event_bus_publish(fixture.daemon->bus, happened);
	started = g_get_monotonic_time();
	second = look(&fixture, tree, json_object_get_object_member(
		json_node_get_object(first), "prior"), &longest_turn);
	g_assert_cmpstr(json_object_get_string_member(
		json_node_get_object(second), "result"), ==, "true");
	opened_a_day_before_the_window = g_atomic_int_get(&day.opened);
	g_test_message("the look took %" G_GINT64_FORMAT " ms; longest turn of "
	               "the daemon's loop meanwhile %" G_GINT64_FORMAT " ms",
	               (g_get_monotonic_time() - started) / 1000,
	               longest_turn / 1000);

	clawt_daemon_stop(fixture.daemon);
	clawt_test_daemon_stopped();
	slow_day_stop(&day);
	fixture_teardown(&fixture);

	g_assert_false(opened_a_day_before_the_window);
}

/* The control for the case above: a reader of the old day is noticed. */
static void
test_a_reader_of_the_slow_day_is_noticed(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-old-days-XXXXXX", NULL);
	g_autofree gchar *contents = NULL;
	SlowDay day;

	slow_day_start(&day, dir, 0);
	g_usleep(20 * 1000);
	g_assert_false(g_atomic_int_get(&day.opened));
	g_assert_true(g_file_get_contents(day.path, &contents, NULL, NULL));
	g_assert_true(g_atomic_int_get(&day.opened));
	g_assert_nonnull(strstr(contents, "chief"));
	slow_day_stop(&day);
	clawt_test_remove_tree(dir);
}

/* ── Memory ──────────────────────────────────────────────────────── */

/* A "Name:   123" line of a /proc file, or 0. */
static gint64
proc_number(
	const gchar *path,
	const gchar *name
){
	/*
	 * On the stack: the sampler reads this thousands of times, and under
	 * ASan every buffer it freed stayed resident and was counted as the
	 * reader's.
	 */
	gchar contents[8192];
	const gchar *at;
	gssize length;
	gint fd = open(path, O_RDONLY | O_CLOEXEC);

	g_assert_cmpint(fd, >=, 0);
	length = read(fd, contents, sizeof(contents) - 1);
	close(fd);
	g_assert_cmpint(length, >, 0);
	contents[length] = '\0';
	at = strstr(contents, name);

	return at != NULL ? g_ascii_strtoll(at + strlen(name), NULL, 10) : 0;
}

/* Memory of the process's own; a mapped file is not counted. */
static gint64
own_memory_bytes(void)
{
	return proc_number("/proc/self/status", "RssAnon:") * 1024;
}

typedef struct {
	gint   stop;
	gint64 most;
} Sampler;

static gpointer
sampler_thread(
	gpointer data
){
	Sampler *sampler = data;

	while (!g_atomic_int_get(&sampler->stop)) {
		sampler->most = MAX(sampler->most, own_memory_bytes());
		g_usleep(200);
	}

	return NULL;
}

/* What looking for a subject in none of the old days, @bytes each, takes. */
static gint64
memory_to_find_nothing_in_days_of(
	gsize bytes
){
	static const gchar line[] =
		"{\"kind\":\"agent.typing\",\"subject\":\"chief\",\"ts\":1,"
		"\"detail\":{\"room\":\"dm:user:chief\",\"typing\":\"true\"}}\n";
	g_autofree gchar *dir = g_dir_make_tmp("clawt-old-days-XXXXXX", NULL);
	g_autoptr(ClawtEventLog) log = clawt_event_log_new(dir, 30);
	g_autoptr(GPtrArray) events = NULL;
	Sampler sampler = { 0 };
	GThread *thread;
	gsize written = 0;
	gint day;
	gint64 before;
	gint64 read_before;
	gint64 read_bytes;

	for (day = 1; day <= OLD_DAYS; day++) {
		g_autofree gchar *path = old_day_path(dir, day);
		FILE *file = g_fopen(path, "w");
		gsize size;

		g_assert_nonnull(file);
		for (size = 0; size < bytes; size += strlen(line))
			g_assert_cmpint(fputs(line, file), >=, 0);
		g_assert_cmpint(fclose(file), ==, 0);
		written += size;
	}

	before = own_memory_bytes();
	thread = g_thread_new("sampler", sampler_thread, &sampler);
	read_before = proc_number("/proc/thread-self/io", "rchar:");
	events = clawt_event_log_read(log, "nobody", 5);
	read_bytes = proc_number("/proc/thread-self/io", "rchar:") - read_before;
	g_atomic_int_set(&sampler.stop, 1);
	g_thread_join(thread);

	g_assert_cmpuint(events->len, ==, 0);
	g_test_message("%d old days, %" G_GSIZE_FORMAT " bytes in all: %"
	               G_GINT64_FORMAT " read, %" G_GINT64_FORMAT
	               " more memory at the most", OLD_DAYS, written, read_bytes,
	               MAX(sampler.most - before, 0));
	clawt_test_remove_tree(dir);

	return MAX(sampler.most - before, 0);
}

static void
test_finding_nothing_in_small_old_days_takes_little_memory(void)
{
	gint64 memory_used = memory_to_find_nothing_in_days_of(SMALL_DAY_BYTES);

	g_assert_cmpint(memory_used, <, BIG_DAY_BYTES / 2);
}

static void
test_finding_nothing_in_big_old_days_does_not_hold_one_in_memory(void)
{
	gint64 memory_used = memory_to_find_nothing_in_days_of(BIG_DAY_BYTES);

	g_assert_cmpint(memory_used, <, BIG_DAY_BYTES / 2);
}

int
main(int argc, char **argv)
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/event-log-old-days/control/reader-is-noticed",
	                test_a_reader_of_the_slow_day_is_noticed);
	g_test_add_func("/event-log-old-days/control/fast-day-feeds-watchdog",
	                test_event_list_over_a_fast_old_day_keeps_the_watchdog_fed);
	g_test_add_func("/event-log-old-days/control/small-days-memory",
	                test_finding_nothing_in_small_old_days_takes_little_memory);
	g_test_add_func("/event-log-old-days/slow-day-feeds-watchdog",
	                test_event_list_over_a_slow_old_day_keeps_the_watchdog_fed);
	g_test_add_func("/event-log-old-days/requests-bounded-and-stopped",
	                test_repeated_requests_are_bounded_and_a_stop_answers_them);
	g_test_add_func("/event-log-old-days/big-days-memory",
	                test_finding_nothing_in_big_old_days_does_not_hold_one_in_memory);
	g_test_add_func("/event-log-old-days/condition-window",
	                test_an_event_condition_leaves_days_before_its_window_alone);

	return g_test_run();
}
