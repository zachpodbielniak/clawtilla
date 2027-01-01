/*
 * test-stuck-watch.c - A stuck task is noticed once, a healthy one never
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Two halves.  The watch on its own, with budgets of a fraction of a
 * second on a private main context: each signal fires once, and each
 * healthy shape -- a turn that keeps talking, an agent on a live wait, a
 * silent turn whose processes use the CPU, a delegator whose child is
 * still out -- never does.  Then the daemon: a real one, with fake agent
 * processes, publishing `task.stuck` on its bus from its own task and
 * activity events, and a pod scoped to the agent hearing it.
 *
 * Real GLib timeouts throughout, because "a timeout source every event
 * resets" is the thing under test; the budgets are far apart from the
 * steps that keep a healthy case healthy, so a loaded machine makes a
 * case slower, not wrong.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

#include <string.h>
#include <sys/socket.h>

/* ── Driving a context ───────────────────────────────────────────── */

static gboolean
on_elapsed(gpointer data)
{
	*(gboolean *)data = TRUE;
	return G_SOURCE_REMOVE;
}

/* Runs @context for @ms milliseconds of wall time. */
static void
run_for(GMainContext *context, guint ms)
{
	gboolean done = FALSE;
	GSource *source = g_timeout_source_new(ms);

	g_source_set_callback(source, on_elapsed, &done, NULL);
	g_source_attach(source, context);

	while (!done)
		g_main_context_iteration(context, TRUE);

	g_source_destroy(source);
	g_source_unref(source);
}

/* ── What the watch said ─────────────────────────────────────────── */

typedef struct {
	GPtrArray *lines;   /* "task agent signal [child]" */
	gint64     since;   /* the last one's */
} Heard;

static void
on_stuck(ClawtStuckWatch *watch, const gchar *task, const gchar *agent,
         gint signal, gint64 since, const gchar *child, gpointer data)
{
	Heard *heard = data;

	(void)watch;

	g_ptr_array_add(heard->lines, g_strdup_printf("%s %s %s%s%s", task,
		agent != NULL ? agent : "-",
		clawt_stuck_signal_nick((ClawtStuckSignal)signal),
		child != NULL ? " " : "", child != NULL ? child : ""));
	heard->since = since;
}

typedef struct {
	GMainContext    *context;
	ClawtStuckWatch *watch;
	Heard            heard;
	gboolean         cpu_busy;   /* what the fake CPU answers */
	guint            cpu_calls;
	guint            cpu_begins;
} Watch;

static gboolean
fake_cpu(const gchar *agent_id, gboolean begin, gpointer data)
{
	Watch *w = data;

	(void)agent_id;

	w->cpu_calls++;
	if (begin) {
		w->cpu_begins++;
		return FALSE;
	}

	return w->cpu_busy;
}

static void
watch_setup(Watch *w, guint orphaned, guint handback, guint hung,
            gboolean with_cpu)
{
	memset(w, 0, sizeof(*w));
	w->context = g_main_context_new();
	w->watch = clawt_stuck_watch_new(w->context);
	w->heard.lines = g_ptr_array_new_with_free_func(g_free);
	g_signal_connect(w->watch, "stuck", G_CALLBACK(on_stuck), &w->heard);

	if (with_cpu)
		clawt_stuck_watch_set_cpu_func(w->watch, fake_cpu, w, NULL);

	clawt_stuck_watch_set_budgets(w->watch, orphaned, handback, hung);
}

static void
watch_teardown(Watch *w)
{
	g_clear_object(&w->watch);
	while (g_main_context_iteration(w->context, FALSE))
		;
	g_main_context_unref(w->context);
	g_ptr_array_unref(w->heard.lines);
}

static const gchar *
heard_line(Watch *w, guint i)
{
	g_assert_cmpuint(i, <, w->heard.lines->len);
	return g_ptr_array_index(w->heard.lines, i);
}

/* ── Orphaned ────────────────────────────────────────────────────── */

/*
 * Idle with an open task: said once, at the budget and not before, with
 * the time it went idle -- and not again however long it stays that way.
 * Then the timer is gone: a reported stall costs nothing either.
 *
 * clawt-test: serial /stuck/orphaned/fires-once
 * Its bound is on wall-clock time, which a loaded machine breaks,
 * so it runs alone after the parallel run (VENTURE #426).
 */
static void
test_orphaned_fires_once(void)
{
	Watch w;
	gint64 before;

	watch_setup(&w, 200, 0, 0, FALSE);
	clawt_stuck_watch_update_task(w.watch, "t1", "ant", NULL,
	                              CLAWT_TASK_RUNNING, TRUE);
	before = g_get_real_time();
	clawt_stuck_watch_set_activity(w.watch, "ant", CLAWT_AGENT_ACTIVITY_IDLE);
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 1);

	run_for(w.context, 100);
	g_assert_cmpuint(w.heard.lines->len, ==, 0);

	run_for(w.context, 900);
	g_assert_cmpuint(w.heard.lines->len, ==, 1);
	g_assert_cmpstr(heard_line(&w, 0), ==, "t1 ant orphaned");
	g_assert_cmpint(w.heard.since, >=, before);
	g_assert_cmpint(w.heard.since, <=, before + G_USEC_PER_SEC);
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 0);

	/* the same idle again is no change, and nothing re-arms */
	clawt_stuck_watch_set_activity(w.watch, "ant", CLAWT_AGENT_ACTIVITY_IDLE);
	run_for(w.context, 500);
	g_assert_cmpuint(w.heard.lines->len, ==, 1);

	watch_teardown(&w);
}

/*
 * The healthy shapes of an agent that owns open work: it is working, it
 * is waiting on a wait it set, or the work is out with a child.  None
 * fires, and the waiting and delegating ones hold no timer at all.  An
 * idle spell that ends before the budget fires nothing either, and the
 * next one is counted from scratch.
 */
static void
test_orphaned_healthy_never_fires(void)
{
	Watch w;

	watch_setup(&w, 300, 0, 0, FALSE);

	/* waiting on a live wait */
	clawt_stuck_watch_set_activity(w.watch, "ant", CLAWT_AGENT_ACTIVITY_WAITING);
	clawt_stuck_watch_update_task(w.watch, "t1", "ant", NULL,
	                              CLAWT_TASK_RUNNING, TRUE);
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 0);

	/* a delegator whose child is still out */
	clawt_stuck_watch_set_activity(w.watch, "bee", CLAWT_AGENT_ACTIVITY_IDLE);
	clawt_stuck_watch_update_task(w.watch, "p1", "bee", NULL,
	                              CLAWT_TASK_RUNNING, TRUE);
	clawt_stuck_watch_update_task(w.watch, "c1", "ant", "p1",
	                              CLAWT_TASK_PENDING, TRUE);
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 0);

	/* idle, then back to work before the budget, twice */
	clawt_stuck_watch_set_activity(w.watch, "ant", CLAWT_AGENT_ACTIVITY_IDLE);
	run_for(w.context, 150);
	clawt_stuck_watch_set_activity(w.watch, "ant", CLAWT_AGENT_ACTIVITY_WORKING);
	clawt_stuck_watch_set_activity(w.watch, "ant", CLAWT_AGENT_ACTIVITY_IDLE);
	run_for(w.context, 150);
	clawt_stuck_watch_set_activity(w.watch, "ant", CLAWT_AGENT_ACTIVITY_WAITING);

	run_for(w.context, 1000);
	g_assert_cmpuint(w.heard.lines->len, ==, 0);
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 0);

	/* a backlog item or one in review is nobody's to move */
	clawt_stuck_watch_set_activity(w.watch, "cat", CLAWT_AGENT_ACTIVITY_IDLE);
	clawt_stuck_watch_update_task(w.watch, "r1", "cat", NULL,
	                              CLAWT_TASK_REVIEW, TRUE);
	clawt_stuck_watch_update_task(w.watch, "b1", "cat", NULL,
	                              CLAWT_TASK_BLOCKED, TRUE);
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 0);

	watch_teardown(&w);
}

/* ── Missed hand-back ────────────────────────────────────────────── */

/*
 * A child settles and its parent's owner is idle (or waiting): said once,
 * naming the child.  Not as an orphan as well -- one stall, one report.
 */
static void
test_handback_fires_once(void)
{
	Watch w;

	watch_setup(&w, 200, 200, 0, FALSE);
	clawt_stuck_watch_set_activity(w.watch, "bee", CLAWT_AGENT_ACTIVITY_WAITING);
	clawt_stuck_watch_update_task(w.watch, "p1", "bee", NULL,
	                              CLAWT_TASK_RUNNING, TRUE);
	clawt_stuck_watch_update_task(w.watch, "c1", "ant", "p1",
	                              CLAWT_TASK_RUNNING, TRUE);
	clawt_stuck_watch_update_task(w.watch, "c1", "ant", "p1",
	                              CLAWT_TASK_COMPLETED, TRUE);
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 1);

	run_for(w.context, 1000);
	g_assert_cmpuint(w.heard.lines->len, ==, 1);
	g_assert_cmpstr(heard_line(&w, 0), ==, "p1 bee missed_handback c1");

	/* waiting -> idle does not make it an orphan on top */
	clawt_stuck_watch_set_activity(w.watch, "bee", CLAWT_AGENT_ACTIVITY_IDLE);
	run_for(w.context, 600);
	g_assert_cmpuint(w.heard.lines->len, ==, 1);

	watch_teardown(&w);
}

/*
 * The owner takes a turn before the budget: handed back, nothing said.
 * A child the owner cancelled itself owes it nothing.  A child first
 * seen settled -- a daemon that was not there when it did -- neither.
 */
static void
test_handback_healthy_never_fires(void)
{
	Watch w;

	watch_setup(&w, 0, 300, 0, FALSE);
	clawt_stuck_watch_set_activity(w.watch, "bee", CLAWT_AGENT_ACTIVITY_IDLE);
	clawt_stuck_watch_update_task(w.watch, "p1", "bee", NULL,
	                              CLAWT_TASK_RUNNING, TRUE);
	clawt_stuck_watch_update_task(w.watch, "c1", "ant", "p1",
	                              CLAWT_TASK_RUNNING, TRUE);
	clawt_stuck_watch_update_task(w.watch, "c1", "ant", "p1",
	                              CLAWT_TASK_COMPLETED, TRUE);
	run_for(w.context, 100);
	clawt_stuck_watch_set_activity(w.watch, "bee", CLAWT_AGENT_ACTIVITY_WORKING);
	clawt_stuck_watch_set_activity(w.watch, "bee", CLAWT_AGENT_ACTIVITY_IDLE);

	clawt_stuck_watch_update_task(w.watch, "c2", "ant", "p1",
	                              CLAWT_TASK_RUNNING, TRUE);
	clawt_stuck_watch_update_task(w.watch, "c2", "ant", "p1",
	                              CLAWT_TASK_CANCELLED, FALSE);
	clawt_stuck_watch_update_task(w.watch, "c3", "ant", "p1",
	                              CLAWT_TASK_COMPLETED, TRUE);
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 0);

	run_for(w.context, 1000);
	g_assert_cmpuint(w.heard.lines->len, ==, 0);

	watch_teardown(&w);
}

/*
 * The owner was mid-turn when the child settled.  That turn is not the
 * hand-back, and it is not missing one either: the clock waits for it
 * to end, then runs.  A turn after that is the hand-back.
 */
static void
test_handback_counts_from_the_end_of_the_running_turn(void)
{
	Watch w;

	watch_setup(&w, 0, 300, 0, FALSE);
	clawt_stuck_watch_set_activity(w.watch, "bee", CLAWT_AGENT_ACTIVITY_WORKING);
	clawt_stuck_watch_update_task(w.watch, "p1", "bee", NULL,
	                              CLAWT_TASK_RUNNING, TRUE);
	clawt_stuck_watch_update_task(w.watch, "c1", "ant", "p1",
	                              CLAWT_TASK_RUNNING, TRUE);
	clawt_stuck_watch_update_task(w.watch, "c1", "ant", "p1",
	                              CLAWT_TASK_FAILED, TRUE);
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 0);

	/* a long turn, past the budget: still nothing */
	run_for(w.context, 600);
	g_assert_cmpuint(w.heard.lines->len, ==, 0);

	/* it ends; the clock runs from here */
	clawt_stuck_watch_set_activity(w.watch, "bee", CLAWT_AGENT_ACTIVITY_IDLE);
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 1);
	run_for(w.context, 150);
	g_assert_cmpuint(w.heard.lines->len, ==, 0);
	run_for(w.context, 900);
	g_assert_cmpuint(w.heard.lines->len, ==, 1);
	g_assert_cmpstr(heard_line(&w, 0), ==, "p1 bee missed_handback c1");

	watch_teardown(&w);
}

/* ── Hung turn ───────────────────────────────────────────────────── */

/*
 * Working, and nothing heard, and the CPU idle: said once, against the
 * task the turn is in, with the CPU measured first.  A later word
 * re-arms it, and a second silence is a second report.
 */
static void
test_hung_turn_fires_once(void)
{
	Watch w;

	watch_setup(&w, 0, 0, 300, TRUE);
	clawt_stuck_watch_update_task(w.watch, "t1", "ant", NULL,
	                              CLAWT_TASK_RUNNING, TRUE);
	clawt_stuck_watch_update_task(w.watch, "t2", "ant", NULL,
	                              CLAWT_TASK_RUNNING, TRUE);
	clawt_stuck_watch_set_activity(w.watch, "ant", CLAWT_AGENT_ACTIVITY_WORKING);
	clawt_stuck_watch_set_turn_task(w.watch, "ant", "t2");

	run_for(w.context, 1000);
	g_assert_cmpuint(w.heard.lines->len, ==, 1);
	g_assert_cmpstr(heard_line(&w, 0), ==, "t2 ant hung_turn");
	g_assert_cmpuint(w.cpu_begins, ==, 1);
	g_assert_cmpuint(w.cpu_calls, ==, 2);
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 0);

	/* heard from again: watched again, and a second silence is said */
	clawt_stuck_watch_note_event(w.watch, NULL, "t2");
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 1);
	run_for(w.context, 1000);
	g_assert_cmpuint(w.heard.lines->len, ==, 2);

	watch_teardown(&w);
}

/*
 * A turn that keeps saying things -- about itself or about its task --
 * is never hung, however long it runs; the events cost a timestamp and
 * the CPU is never looked at.  A silent turn whose processes are using
 * the CPU (a slow test run) is not hung either, for as long as it stays
 * busy; when it goes still, it is.
 */
static void
test_hung_turn_healthy_never_fires(void)
{
	Watch w;
	guint i;

	watch_setup(&w, 0, 0, 600, TRUE);
	clawt_stuck_watch_update_task(w.watch, "t1", "ant", NULL,
	                              CLAWT_TASK_RUNNING, TRUE);
	clawt_stuck_watch_set_activity(w.watch, "ant", CLAWT_AGENT_ACTIVITY_WORKING);

	for (i = 0; i < 25; i++) {
		run_for(w.context, 80);
		clawt_stuck_watch_note_event(w.watch, (i % 2) ? "ant" : NULL,
		                             (i % 2) ? NULL : "t1");
	}

	g_assert_cmpuint(w.heard.lines->len, ==, 0);
	g_assert_cmpuint(w.cpu_calls, ==, 0);

	/* silent, but busy: measured, again and again, and never said */
	w.cpu_busy = TRUE;
	run_for(w.context, 1500);
	g_assert_cmpuint(w.heard.lines->len, ==, 0);
	g_assert_cmpuint(w.cpu_begins, ==, 1);
	g_assert_cmpuint(w.cpu_calls, >=, 3);

	/* the run finishes and the process sits there: now it is hung */
	w.cpu_busy = FALSE;
	run_for(w.context, 500);
	g_assert_cmpuint(w.heard.lines->len, ==, 1);
	g_assert_cmpstr(heard_line(&w, 0), ==, "t1 ant hung_turn");

	/* a turn that ends is not watched at all */
	clawt_stuck_watch_note_event(w.watch, "ant", NULL);
	clawt_stuck_watch_set_activity(w.watch, "ant", CLAWT_AGENT_ACTIVITY_IDLE);
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 0);

	watch_teardown(&w);
}

/* A working agent that owns no task is not a stuck task. */
static void
test_hung_turn_needs_a_task(void)
{
	Watch w;

	watch_setup(&w, 0, 0, 200, FALSE);
	clawt_stuck_watch_set_activity(w.watch, "ant", CLAWT_AGENT_ACTIVITY_WORKING);
	run_for(w.context, 700);
	g_assert_cmpuint(w.heard.lines->len, ==, 0);

	watch_teardown(&w);
}

/* ── Budgets ─────────────────────────────────────────────────────── */

/*
 * Zero is off: nothing armed, nothing said.  Turning a budget on arms
 * the conditions already true; turning it off takes their timers down.
 */
static void
test_zero_turns_each_off(void)
{
	Watch w;

	watch_setup(&w, 0, 0, 0, TRUE);
	clawt_stuck_watch_set_activity(w.watch, "ant", CLAWT_AGENT_ACTIVITY_IDLE);
	clawt_stuck_watch_set_activity(w.watch, "bee", CLAWT_AGENT_ACTIVITY_WORKING);
	clawt_stuck_watch_update_task(w.watch, "t1", "ant", NULL,
	                              CLAWT_TASK_RUNNING, TRUE);
	clawt_stuck_watch_update_task(w.watch, "t2", "bee", NULL,
	                              CLAWT_TASK_RUNNING, TRUE);
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 0);
	run_for(w.context, 200);
	g_assert_cmpuint(w.heard.lines->len, ==, 0);

	clawt_stuck_watch_set_budgets(w.watch, 60000, 60000, 60000);
	g_assert_cmpuint(clawt_stuck_watch_get_budget(w.watch,
	                 CLAWT_STUCK_ORPHANED), ==, 60000);
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 2);

	clawt_stuck_watch_set_budgets(w.watch, 0, 0, 0);
	g_assert_cmpuint(clawt_stuck_watch_count_timers(w.watch), ==, 0);

	watch_teardown(&w);
}

/* ── Through a real daemon ───────────────────────────────────────── */

/* pid -> stat line */
static GHashTable *fake_proc;
static gboolean    fake_burning;
static gint64      fake_ticks;

static void
fake_process(gint pid, gint ppid, gint64 utime)
{
	gchar *line = g_strdup_printf("%d (proc) S %d %d %d 0 -1 4194304 "
		"100 0 0 0 %" G_GINT64_FORMAT " 0 0 0 20 0 1 0 12345 1000 100\n",
		pid, ppid, pid, pid, utime);

	g_hash_table_insert(fake_proc, g_strdup_printf("%d", pid), line);
}

static gchar **
fake_list(gpointer user_data)
{
	g_autoptr(GPtrArray) out = g_ptr_array_new();
	GHashTableIter iter;
	gpointer key;

	(void)user_data;

	/* a busy child burns a second of CPU between any two looks */
	if (fake_burning)
		fake_ticks += 100;
	fake_process(101, 100, fake_ticks);

	g_hash_table_iter_init(&iter, fake_proc);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		g_ptr_array_add(out, g_strdup(key));
	g_ptr_array_add(out, NULL);

	return (gchar **)g_ptr_array_free(g_steal_pointer(&out), FALSE);
}

static gchar *
fake_read(const gchar *pid, gpointer user_data)
{
	(void)user_data;

	return g_strdup(g_hash_table_lookup(fake_proc, pid));
}

/* Every agent is pid 100, whose one child is 101. */
static gint
fake_pid(ClawtDaemon *self, const gchar *agent_id)
{
	(void)self;
	(void)agent_id;

	return 100;
}

typedef struct {
	gchar        *dir;
	GMainContext *context;
	ClawtDaemon  *daemon;
} DaemonFixture;

static const gchar FLEET[] =
	"agents:\n"
	"  - id: kudu\n"
	"    model:\n      provider: claude-code\n"
	"    runtime:\n      autostart: false\n"
	"  - id: oryx\n"
	"    model:\n      provider: claude-code\n"
	"    runtime:\n      autostart: false\n";

static void
daemon_setup(DaemonFixture *fixture)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-stuck-XXXXXX", NULL);
	path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n%s",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, fixture->dir, FLEET);
	g_assert_true(g_file_set_contents(path, yaml, -1, &error));

	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(path, fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, NULL));

	if (fake_proc == NULL)
		fake_proc = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
		                                  g_free);
	g_hash_table_remove_all(fake_proc);
	fake_process(100, 1, 0);
	fake_burning = FALSE;
	fake_ticks = 0;

	clawt_daemon_turn_set_pid_func(fixture->daemon, fake_pid);
	clawt_busy_watch_set_reader(
		clawt_daemon_turn_get_busy_watch(fixture->daemon), fake_list,
		fake_read, NULL, NULL);
	clawt_busy_watch_set_ticks_per_second(
		clawt_daemon_turn_get_busy_watch(fixture->daemon), 100);
}

static void
daemon_teardown(DaemonFixture *fixture)
{
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_clear_pointer(&fixture->context, g_main_context_unref);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
}

/* The task.stuck events since @cursor, as "task agent signal [child]". */
static GPtrArray *
stuck_events(DaemonFixture *fixture, guint64 cursor)
{
	g_autoptr(GPtrArray) all = clawt_event_bus_replay(fixture->daemon->bus,
	                                                  cursor, NULL);
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	guint i;

	for (i = 0; all != NULL && i < all->len; i++) {
		ClawtEvent *event = g_ptr_array_index(all, i);
		const gchar *child;

		if (g_strcmp0(clawt_event_get_kind(event), "task.stuck") != 0)
			continue;

		/* every one carries its when and its sentence */
		g_assert_cmpint(clawt_event_get_detail_int(event, "since"), >, 0);
		g_assert_nonnull(strstr(clawt_event_get_detail(event, "message"),
		                        "is stuck"));
		g_assert_cmpstr(clawt_event_get_detail(event, "task"), ==,
		                clawt_event_get_subject(event));
		g_assert_cmpint(clawt_alert_tier_for_event(event), ==,
		                CLAWT_ALERT_NOTICE);

		child = clawt_event_get_detail(event, "child");
		g_ptr_array_add(out, g_strdup_printf("%s %s %s%s%s",
			clawt_event_get_subject(event),
			clawt_event_get_detail(event, "agent"),
			clawt_event_get_detail(event, "signal"),
			child != NULL ? " " : "", child != NULL ? child : ""));
	}

	return out;
}

static gchar *
joined(GPtrArray *lines)
{
	g_ptr_array_add(lines, NULL);
	return g_strjoinv(",", (gchar **)lines->pdata);
}

/* The agent's turn starting or ending, the way a link frame would. */
static void
set_working(DaemonFixture *fixture, const gchar *agent_id, gboolean busy)
{
	ClawtAgent *agent = clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture->daemon), agent_id);

	g_assert_nonnull(agent);
	clawt_agent_set_activity(agent, busy, NULL);
	clawt_daemon_activity_refresh(fixture->daemon, agent_id);
}

/* The typing indicator's refresh, from a turn in @task_id's room. */
static void
publish_typing(DaemonFixture *fixture, const gchar *agent_id,
               const gchar *task_id)
{
	g_autoptr(ClawtEvent) event = clawt_event_new("agent.typing", agent_id);
	g_autofree gchar *room = g_strconcat("task:", task_id, NULL);

	clawt_event_set_detail(event, "typing", "true");
	clawt_event_set_detail(event, "room", room);
	clawt_event_bus_publish(fixture->daemon->bus, event);
}

/* A tool @agent_id calls, as an agent would. */
static void
call_tool(DaemonFixture *fixture, const gchar *agent_id, const gchar *tool,
          const gchar *arguments)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) response = NULL;
	g_autofree gchar *request = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"%s\",\"arguments\":%s}}", tool, arguments);
	JsonObject *result;

	g_assert_true(json_parser_load_from_data(parser, request, -1, NULL));
	response = clawt_mcp_tools_call(
		clawt_daemon_get_mcp_tools(fixture->daemon), agent_id, NULL,
		json_parser_get_root(parser));
	g_assert_nonnull(response);
	result = json_object_get_object_member(json_node_get_object(response),
	                                       "result");
	g_assert_false(json_object_get_boolean_member(result, "isError"));
}

/* A file wait set by @agent_id through its own tool. */
static void
set_a_wait(DaemonFixture *fixture, const gchar *agent_id)
{
	call_tool(fixture, agent_id, "clawtilla_wait_until",
	          "{\"label\":\"the gate finishes\",\"kind\":\"file\","
	          "\"path\":\"gate.done\"}");
}

static void
publish_step(DaemonFixture *fixture, const gchar *agent_id)
{
	g_autoptr(ClawtEvent) event = clawt_event_new("turn.step", agent_id);

	clawt_event_set_detail(event, "kind", "tool");
	clawt_event_bus_publish(fixture->daemon->bus, event);
}

/*
 * The defaults reach the watch from the configuration, in minutes: 5, 5
 * and 30.  (The other cases set milliseconds on the watch itself.)
 */
static void
test_daemon_reads_the_budgets(void)
{
	DaemonFixture fixture = { 0 };

	daemon_setup(&fixture);
	g_assert_nonnull(fixture.daemon->stuck);
	g_assert_cmpuint(clawt_stuck_watch_get_budget(fixture.daemon->stuck,
	                 CLAWT_STUCK_ORPHANED), ==, 5 * 60 * 1000);
	g_assert_cmpuint(clawt_stuck_watch_get_budget(fixture.daemon->stuck,
	                 CLAWT_STUCK_MISSED_HANDBACK), ==, 5 * 60 * 1000);
	g_assert_cmpuint(clawt_stuck_watch_get_budget(fixture.daemon->stuck,
	                 CLAWT_STUCK_HUNG_TURN), ==, 30 * 60 * 1000);
	daemon_teardown(&fixture);
}

/*
 * Orphaned, from the daemon's own records: a task handed to a stopped
 * agent, which is idle.  One task.stuck, about the task, naming the
 * agent; the other agent, on a live wait with a task of its own, none.
 */
static void
test_daemon_orphaned_and_a_live_wait(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(GPtrArray) lines = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *expect = NULL;
	g_autofree gchar *workspace = NULL;
	ClawtTaskManager *tasks;
	ClawtTask *idle_task;
	ClawtTask *waiting_task;
	ClawtAgent *oryx;
	guint64 cursor;

	daemon_setup(&fixture);
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 300, 0, 0);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	cursor = clawt_event_bus_get_cursor(fixture.daemon->bus);

	/* oryx sets a wait: waiting, not idle */
	oryx = clawt_agent_manager_get(clawt_daemon_get_agents(fixture.daemon),
	                               "oryx");
	workspace = clawt_agent_config_get_workspace(clawt_agent_get_config(oryx));
	g_assert_cmpint(g_mkdir_with_parents(workspace, 0700), ==, 0);
	set_a_wait(&fixture, "oryx");
	g_assert_cmpuint(clawt_wait_manager_count(fixture.daemon->waits, "oryx"),
	                 ==, 1);

	idle_task = clawt_task_manager_create(tasks, "operator", "kudu",
	                                      "do the thing", NULL, NULL);
	waiting_task = clawt_task_manager_create(tasks, "operator", "oryx",
	                                         "do the other thing", NULL, NULL);
	g_assert_nonnull(idle_task);
	g_assert_nonnull(waiting_task);
	g_assert_true(clawt_task_manager_start(tasks,
	                                       clawt_task_get_id(waiting_task)));

	run_for(fixture.context, 1200);

	lines = stuck_events(&fixture, cursor);
	text = joined(lines);
	expect = g_strdup_printf("%s kudu orphaned", clawt_task_get_id(idle_task));
	g_assert_cmpstr(text, ==, expect);

	daemon_teardown(&fixture);
}

/*
 * A missed hand-back, from the daemon's records: a child of kudu's task,
 * done by oryx, completes while kudu sits idle.  One task.stuck about the
 * parent, naming the child -- and not an orphan report on top.
 */
static void
test_daemon_missed_handback(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(GPtrArray) lines = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *expect = NULL;
	ClawtTaskManager *tasks;
	ClawtTask *parent;
	ClawtTask *child;
	guint64 cursor;

	daemon_setup(&fixture);
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 300, 300, 0);
	tasks = clawt_daemon_get_tasks(fixture.daemon);

	parent = clawt_task_manager_create(tasks, "operator", "kudu",
	                                   "plan it", NULL, NULL);
	g_assert_true(clawt_task_manager_start(tasks, clawt_task_get_id(parent)));
	child = clawt_task_manager_create(tasks, "kudu", "oryx", "build it",
	                                  clawt_task_get_id(parent), NULL);
	g_assert_nonnull(child);
	g_assert_true(clawt_task_manager_start(tasks, clawt_task_get_id(child)));

	/* oryx works on it, so it is not an orphan meanwhile */
	set_working(&fixture, "oryx", TRUE);
	run_for(fixture.context, 100);
	cursor = clawt_event_bus_get_cursor(fixture.daemon->bus);
	g_assert_true(clawt_task_manager_complete(tasks, clawt_task_get_id(child),
	                                          "built"));
	set_working(&fixture, "oryx", FALSE);

	run_for(fixture.context, 1200);

	lines = stuck_events(&fixture, cursor);
	text = joined(lines);
	expect = g_strdup_printf("%s kudu missed_handback %s",
	                         clawt_task_get_id(parent),
	                         clawt_task_get_id(child));
	g_assert_cmpstr(text, ==, expect);

	daemon_teardown(&fixture);
}

/*
 * kudu's running task with two children by oryx, who is working: the
 * first in review with kudu, the second still running.
 */
static void
start_with_a_child_in_review(DaemonFixture *fixture, ClawtTask **parent,
                             ClawtTask **reviewed)
{
	ClawtTaskManager *tasks;
	ClawtTask *running;

	daemon_setup(fixture);
	clawt_stuck_watch_set_budgets(fixture->daemon->stuck, 300, 300, 0);
	tasks = clawt_daemon_get_tasks(fixture->daemon);

	*parent = clawt_task_manager_create(tasks, "operator", "kudu",
	                                    "plan it", NULL, NULL);
	g_assert_true(clawt_task_manager_start(tasks, clawt_task_get_id(*parent)));
	*reviewed = clawt_task_manager_create(tasks, "kudu", "oryx", "build it",
	                                      clawt_task_get_id(*parent), NULL);
	g_assert_nonnull(*reviewed);
	clawt_task_set_reviewer(*reviewed, "kudu");
	g_assert_true(clawt_task_manager_start(tasks,
	                                       clawt_task_get_id(*reviewed)));
	running = clawt_task_manager_create(tasks, "kudu", "oryx", "test it",
	                                    clawt_task_get_id(*parent), NULL);
	g_assert_nonnull(running);
	g_assert_true(clawt_task_manager_start(tasks, clawt_task_get_id(running)));

	set_working(fixture, "oryx", TRUE);
	g_assert_true(clawt_task_manager_complete(tasks,
	                                          clawt_task_get_id(*reviewed),
	                                          "built"));
	g_assert_cmpint(clawt_task_get_state(*reviewed), ==, CLAWT_TASK_REVIEW);
	run_for(fixture->context, 100);
}

/*
 * The operator accepts the child and kudu takes no turn: kudu has not
 * dealt with that result, and the hand-back is missed.
 */
static void
test_daemon_handback_owed_for_a_child_somebody_else_accepted(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(GPtrArray) lines = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *expect = NULL;
	g_autofree gchar *said = NULL;
	ClawtTask *parent;
	ClawtTask *child;
	guint64 cursor;

	start_with_a_child_in_review(&fixture, &parent, &child);
	cursor = clawt_event_bus_get_cursor(fixture.daemon->bus);

	said = clawt_daemon_tasks_review(fixture.daemon, "user",
	                                 clawt_task_get_id(child), TRUE, NULL,
	                                 &error);
	g_assert_no_error(error);
	g_assert_nonnull(said);
	g_assert_cmpint(clawt_task_get_state(child), ==, CLAWT_TASK_COMPLETED);

	run_for(fixture.context, 1200);

	lines = stuck_events(&fixture, cursor);
	text = joined(lines);
	expect = g_strdup_printf("%s kudu missed_handback %s",
	                         clawt_task_get_id(parent),
	                         clawt_task_get_id(child));
	g_assert_cmpstr(text, ==, expect);

	daemon_teardown(&fixture);
}

/*
 * kudu accepts the child itself, in a turn, and says on the parent where
 * it stands: that turn is the hand-back, and its end owes nothing.
 */
static void
test_daemon_no_handback_owed_for_a_child_its_owner_accepted(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(GPtrArray) lines = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *verdict = NULL;
	g_autofree gchar *progress = NULL;
	ClawtTask *parent;
	ClawtTask *child;
	guint64 cursor;

	start_with_a_child_in_review(&fixture, &parent, &child);
	cursor = clawt_event_bus_get_cursor(fixture.daemon->bus);

	set_working(&fixture, "kudu", TRUE);
	run_for(fixture.context, 100);
	verdict = g_strdup_printf("{\"task_id\":\"%s\",\"accept\":true}",
	                          clawt_task_get_id(child));
	call_tool(&fixture, "kudu", "clawtilla_task_review", verdict);
	g_assert_cmpint(clawt_task_get_state(child), ==, CLAWT_TASK_COMPLETED);
	progress = g_strdup_printf("{\"task_id\":\"%s\","
	                           "\"note\":\"built; the tests still run\"}",
	                           clawt_task_get_id(parent));
	call_tool(&fixture, "kudu", "clawtilla_task_progress", progress);
	run_for(fixture.context, 100);
	set_working(&fixture, "kudu", FALSE);
	g_assert_cmpint(clawt_task_get_state(parent), ==, CLAWT_TASK_RUNNING);

	run_for(fixture.context, 1200);

	lines = stuck_events(&fixture, cursor);
	text = joined(lines);
	g_assert_cmpstr(text, ==, "");

	daemon_teardown(&fixture);
}

/*
 * The operator accepted a result kudu was to review: kudu did not hear
 * the verdict in a turn of its own, so the settle notice tells it.  One
 * kudu accepted, or closed as done after a stall, is no news to it.
 */
static void
test_daemon_who_hears_of_an_accept(void)
{
	static const struct {
		const gchar *who;
		gboolean     stalled;
		gboolean     told;
	} cases[] = {
		{ "user", FALSE, TRUE },
		{ "kudu", FALSE, FALSE },
		{ "kudu", TRUE, FALSE },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		DaemonFixture fixture = { 0 };
		g_autoptr(GPtrArray) lines = NULL;
		g_autoptr(GError) error = NULL;
		g_autofree gchar *text = NULL;
		g_autofree gchar *said = NULL;
		ClawtTaskManager *tasks;
		ClawtMailbox *mailbox;
		ClawtTask *parent;
		ClawtTask *child;
		guint64 cursor;
		gint before;

		start_with_a_child_in_review(&fixture, &parent, &child);
		tasks = clawt_daemon_get_tasks(fixture.daemon);
		if (cases[i].stalled) {
			child = clawt_task_manager_create(tasks, "kudu", "oryx",
				"paint it", clawt_task_get_id(parent), NULL);
			g_assert_nonnull(child);
			g_assert_true(clawt_task_manager_stall(tasks,
				clawt_task_get_id(child), "out of turns"));
			set_working(&fixture, "kudu", TRUE);
			run_for(fixture.context, 100);
			set_working(&fixture, "kudu", FALSE);
		}
		mailbox = clawt_agent_get_mailbox(clawt_agent_manager_get(
			clawt_daemon_get_agents(fixture.daemon), "kudu"));
		before = (gint)clawt_mailbox_depth(mailbox);
		cursor = clawt_event_bus_get_cursor(fixture.daemon->bus);

		said = clawt_daemon_tasks_review(fixture.daemon, cases[i].who,
			clawt_task_get_id(child), TRUE,
			cases[i].stalled ? "it is in the branch" : NULL, &error);
		g_assert_no_error(error);
		g_assert_cmpstr(clawt_task_get_reviewer(child), ==,
			cases[i].who);
		run_for(fixture.context, 1200);

		g_assert_cmpint((gint)clawt_mailbox_depth(mailbox) - before,
			==, cases[i].told ? 1 : 0);
		lines = stuck_events(&fixture, cursor);
		text = joined(lines);
		if (!cases[i].told)
			g_assert_cmpstr(text, ==, "");
		daemon_teardown(&fixture);
	}
}

/*
 * A hung turn, through the daemon's activity and its CPU sampler: a turn
 * whose steps keep coming is fine; a silent one whose process tree burns
 * the CPU (a slow test run) is fine; the same tree gone still is hung,
 * once, against the task its turn is in.
 */
static void
test_daemon_hung_turn(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(GPtrArray) lines = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *expect = NULL;
	ClawtTaskManager *tasks;
	ClawtTask *task;
	guint64 cursor;
	guint i;

	daemon_setup(&fixture);
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 0, 0, 600);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	cursor = clawt_event_bus_get_cursor(fixture.daemon->bus);

	task = clawt_task_manager_create(tasks, "operator", "kudu", "test it",
	                                 NULL, NULL);
	g_assert_true(clawt_task_manager_start(tasks, clawt_task_get_id(task)));
	set_working(&fixture, "kudu", TRUE);

	/* steps, well inside the budget */
	for (i = 0; i < 20; i++) {
		run_for(fixture.context, 80);
		publish_step(&fixture, "kudu");
	}

	lines = stuck_events(&fixture, cursor);
	g_assert_cmpuint(lines->len, ==, 0);
	g_clear_pointer(&lines, g_ptr_array_unref);

	/* silent, burning the CPU: several windows, nothing */
	fake_burning = TRUE;
	run_for(fixture.context, 1500);
	lines = stuck_events(&fixture, cursor);
	g_assert_cmpuint(lines->len, ==, 0);
	g_clear_pointer(&lines, g_ptr_array_unref);

	/*
	 * Still: hung, once -- though libreclaw's typing keep-alive goes on
	 * arriving the whole time, as it does for as long as its process
	 * lives, whatever the CLI under it is doing.
	 */
	fake_burning = FALSE;
	for (i = 0; i < 15; i++) {
		publish_typing(&fixture, "kudu", clawt_task_get_id(task));
		run_for(fixture.context, 100);
	}
	lines = stuck_events(&fixture, cursor);
	text = joined(lines);
	expect = g_strdup_printf("%s kudu hung_turn", clawt_task_get_id(task));
	g_assert_cmpstr(text, ==, expect);

	set_working(&fixture, "kudu", FALSE);
	daemon_teardown(&fixture);
}

/* ── Telling the delegator, and marking the task (VENTURE #207) ──── */

/* The stuck notices waiting in @agent_id's mailbox, oldest first. */
static GPtrArray *
stuck_notices(DaemonFixture *fixture, const gchar *agent_id)
{
	ClawtAgent *agent = clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture->daemon), agent_id);
	g_autoptr(GPtrArray) items = NULL;
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	guint i;

	items = clawt_mailbox_list(clawt_agent_get_mailbox(agent), NULL);

	for (i = 0; items != NULL && i < items->len; i++) {
		const gchar *body = clawt_mailbox_item_get_body(
			g_ptr_array_index(items, i));

		if (strstr(body, "has been idle on") != NULL)
			g_ptr_array_add(out, g_strdup(body));
	}

	return out;
}

static guint
count_notices(DaemonFixture *fixture, const gchar *agent_id)
{
	g_autoptr(GPtrArray) notices = stuck_notices(fixture, agent_id);

	return notices->len;
}

/* The reply to the IPC request @kind with the JSON object @payload. */
static JsonNode *
ipc(DaemonFixture *fixture, const gchar *kind, const gchar *payload)
{
	g_autoptr(JsonNode) frame = clawt_ipc_request_new(kind, "s1");
	JsonNode *reply;

	clawt_ipc_frame_set_payload(frame, json_from_string(payload, NULL));
	reply = clawt_daemon_handle_request(fixture->daemon, frame);
	g_assert_nonnull(reply);
	g_assert_false(clawt_ipc_frame_is_error(reply));
	return reply;
}

/* `stuck_since` as task.show says it for @task_id, 0 when absent. */
static gint64
shown_stuck_since(DaemonFixture *fixture, const gchar *task_id)
{
	g_autofree gchar *payload = g_strdup_printf("{\"task\":\"%s\"}",
	                                            task_id);
	g_autoptr(JsonNode) reply = ipc(fixture, "task.show", payload);
	JsonObject *task = json_object_get_object_member(
		clawt_ipc_frame_get_payload(reply), "task");

	return json_object_get_int_member_with_default(task, "stuck_since", 0);
}

/* What the agent tool @name answers @agent_id. */
static gchar *
tool_text(DaemonFixture *fixture, const gchar *agent_id, const gchar *name,
          const gchar *arguments)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) response = NULL;
	g_autofree gchar *request = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"%s\",\"arguments\":%s}}", name, arguments);
	JsonObject *result;
	JsonObject *first;

	g_assert_true(json_parser_load_from_data(parser, request, -1, NULL));
	response = clawt_mcp_tools_call(
		clawt_daemon_get_mcp_tools(fixture->daemon), agent_id, NULL,
		json_parser_get_root(parser));
	result = json_object_get_object_member(json_node_get_object(response),
	                                       "result");
	first = json_array_get_object_element(
		json_object_get_array_member(result, "content"), 0);

	return g_strdup(json_object_get_string_member(first, "text"));
}

/* A running task of kudu's that oryx delegated, left alone until stuck. */
static const gchar *
stuck_task(DaemonFixture *fixture)
{
	ClawtTaskManager *tasks = clawt_daemon_get_tasks(fixture->daemon);
	ClawtTask *task = clawt_task_manager_create(tasks, "oryx", "kudu",
	                                            "do the thing", NULL, NULL);

	g_assert_nonnull(task);
	g_assert_true(clawt_task_manager_start(tasks, clawt_task_get_id(task)));
	return clawt_task_get_id(task);
}

/*
 * One notice per stall: a second report of the same stall says nothing;
 * a progress note, and separately a new turn, end it, and the next stall
 * is told again.  Completion clears the mark.
 */
static void
test_daemon_notice_once_per_stall(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(GPtrArray) notices = NULL;
	g_autofree gchar *expect = NULL;
	ClawtTaskManager *tasks;
	const gchar *id;

	daemon_setup(&fixture);
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 300, 0, 0);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	id = stuck_task(&fixture);

	run_for(fixture.context, 900);
	notices = stuck_notices(&fixture, "oryx");
	g_assert_cmpuint(notices->len, ==, 1);
	expect = g_strdup_printf("kudu has been idle on %s for 0 min with no "
	                         "pending wait or turn; last note: none", id);
	g_assert_nonnull(strstr(g_ptr_array_index(notices, 0), expect));
	g_clear_pointer(&notices, g_ptr_array_unref);
	g_assert_cmpint(shown_stuck_since(&fixture, id), >, 0);
	/*
	 * the assignee gets no notice; and, stopped, no nudge either
	 * (VENTURE #377: only a running agent is nudged)
	 */
	g_assert_cmpuint(count_notices(&fixture, "kudu"), ==, 0);

	/* the detector saying it again, about a task that has not moved */
	g_signal_emit_by_name(fixture.daemon->stuck, "stuck", id, "kudu",
	                      (gint)CLAWT_STUCK_ORPHANED, g_get_real_time(), NULL);
	run_for(fixture.context, 600);
	g_assert_cmpuint(count_notices(&fixture, "oryx"), ==, 1);

	/* progress: cleared at once, and told again when it sticks again */
	g_assert_true(clawt_task_manager_note_progress(tasks, id, "half way"));
	g_assert_cmpint(shown_stuck_since(&fixture, id), ==, 0);
	run_for(fixture.context, 900);
	notices = stuck_notices(&fixture, "oryx");
	g_assert_cmpuint(notices->len, ==, 2);
	g_assert_nonnull(strstr(g_ptr_array_index(notices, 1),
	                        "last note: half way"));
	g_clear_pointer(&notices, g_ptr_array_unref);

	/* a new turn: the same */
	set_working(&fixture, "kudu", TRUE);
	g_assert_cmpint(shown_stuck_since(&fixture, id), ==, 0);
	set_working(&fixture, "kudu", FALSE);
	run_for(fixture.context, 900);
	g_assert_cmpuint(count_notices(&fixture, "oryx"), ==, 3);
	g_assert_cmpint(shown_stuck_since(&fixture, id), >, 0);

	g_assert_true(clawt_task_manager_complete(tasks, id, "done"));
	g_assert_cmpint(shown_stuck_since(&fixture, id), ==, 0);

	daemon_teardown(&fixture);
}

/* A wait set ends the stall, and while it is pending nothing is sent. */
static void
test_daemon_notice_not_with_a_wait(void)
{
	DaemonFixture fixture = { 0 };
	g_autofree gchar *workspace = NULL;
	ClawtAgent *kudu;
	const gchar *id;

	daemon_setup(&fixture);
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 300, 0, 0);
	kudu = clawt_agent_manager_get(clawt_daemon_get_agents(fixture.daemon),
	                               "kudu");
	workspace = clawt_agent_config_get_workspace(clawt_agent_get_config(kudu));
	g_assert_cmpint(g_mkdir_with_parents(workspace, 0700), ==, 0);
	id = stuck_task(&fixture);

	run_for(fixture.context, 900);
	g_assert_cmpuint(count_notices(&fixture, "oryx"), ==, 1);

	set_a_wait(&fixture, "kudu");
	g_assert_cmpint(shown_stuck_since(&fixture, id), ==, 0);
	run_for(fixture.context, 900);
	g_assert_cmpuint(count_notices(&fixture, "oryx"), ==, 1);

	/* and one set before the task was ever stuck: no notice at all */
	id = stuck_task(&fixture);
	run_for(fixture.context, 900);
	g_assert_cmpuint(count_notices(&fixture, "oryx"), ==, 1);
	g_assert_cmpint(shown_stuck_since(&fixture, id), ==, 0);

	daemon_teardown(&fixture);
}

/*
 * The mark where people and agents look: task.list, the board's reply and
 * its terminal rendering, and the two agent tools.
 */
static void
test_daemon_stuck_is_shown(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) list = NULL;
	g_autoptr(JsonNode) board = NULL;
	g_autofree gchar *rendered = NULL;
	g_autofree gchar *status = NULL;
	g_autofree gchar *listed = NULL;
	g_autofree gchar *arguments = NULL;
	JsonObject *row;
	const gchar *id;

	daemon_setup(&fixture);
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 300, 0, 0);
	id = stuck_task(&fixture);
	run_for(fixture.context, 900);

	list = ipc(&fixture, "task.list", "{}");
	row = json_array_get_object_element(json_object_get_array_member(
		clawt_ipc_frame_get_payload(list), "tasks"), 0);
	g_assert_cmpint(json_object_get_int_member_with_default(
		row, "stuck_since", 0), >, 0);

	board = ipc(&fixture, "task.board", "{\"agent\":\"kudu\"}");
	rendered = clawt_board_render_text(clawt_ipc_frame_get_payload(board));
	g_assert_nonnull(strstr(rendered, "      stuck 0m\n"));

	arguments = g_strdup_printf("{\"task_id\":\"%s\"}", id);
	status = tool_text(&fixture, "oryx", "clawtilla_task_status", arguments);
	g_assert_nonnull(strstr(status, "(stuck 0m)"));
	listed = tool_text(&fixture, "oryx", "clawtilla_task_list", "{}");
	g_assert_nonnull(strstr(listed, "(stuck 0m)"));

	daemon_teardown(&fixture);
}

/* ── Nudging the assignee (VENTURE #377) ─────────────────────────── */

/* The fixture's agents are never linked: this says they are running. */
static gboolean
fake_running(ClawtDaemon *self, const gchar *agent_id)
{
	(void)self;
	(void)agent_id;

	return TRUE;
}

/* The nudges waiting in @agent_id's mailbox, oldest first, as items. */
static GPtrArray *
nudges(DaemonFixture *fixture, const gchar *agent_id)
{
	ClawtAgent *agent = clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture->daemon), agent_id);
	g_autoptr(GPtrArray) items = NULL;
	GPtrArray *out = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_mailbox_item_free);
	guint i;

	items = clawt_mailbox_list(clawt_agent_get_mailbox(agent), NULL);

	for (i = 0; items != NULL && i < items->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(items, i);

		if (g_strcmp0(clawt_mailbox_item_get_from(item),
		              CLAWT_SYSTEM_SENDER) == 0 &&
		    strstr(clawt_mailbox_item_get_body(item), " is still open") !=
		        NULL) {
			g_assert_true(clawt_mailbox_item_is_work(item));
			g_ptr_array_add(out, clawt_mailbox_item_copy(item));
		}
	}

	return out;
}

static guint
count_nudges(DaemonFixture *fixture, const gchar *agent_id)
{
	g_autoptr(GPtrArray) found = nudges(fixture, agent_id);

	return found->len;
}

/* How many task.stuck events since @cursor say a nudge was sent. */
static guint
nudge_events(DaemonFixture *fixture, guint64 cursor)
{
	g_autoptr(GPtrArray) all = clawt_event_bus_replay(fixture->daemon->bus,
	                                                  cursor, NULL);
	guint found = 0;
	guint i;

	for (i = 0; all != NULL && i < all->len; i++) {
		ClawtEvent *event = g_ptr_array_index(all, i);

		if (g_strcmp0(clawt_event_get_kind(event), "task.stuck") == 0 &&
		    g_strcmp0(clawt_event_get_detail(event, "nudge_sent"),
		              "true") == 0)
			found++;
	}

	return found;
}

/*
 * A running task the operator gave kudu, in a room of its own when
 * @own_room (`task:<id>`, as `thread: new` and a checkout make one).
 */
static const gchar *
operator_task(DaemonFixture *fixture, gboolean own_room)
{
	ClawtTaskManager *tasks = clawt_daemon_get_tasks(fixture->daemon);
	ClawtTask *task = clawt_task_manager_create(tasks, "user", "kudu",
	                                            "do the thing", NULL, NULL);

	g_assert_nonnull(task);

	if (own_room) {
		ClawtRoom *room = clawt_room_manager_get_task(
			fixture->daemon->rooms, clawt_task_get_id(task), "user", "kudu");

		clawt_task_set_thread_room(task, clawt_room_get_id(room));
		clawt_task_manager_save(tasks, task, NULL);
	}

	g_assert_true(clawt_task_manager_start(tasks, clawt_task_get_id(task)));
	return clawt_task_get_id(task);
}

/* `stuck_nudges` as task.show says it for @task_id, 0 when absent. */
static gint64
shown_nudges(DaemonFixture *fixture, const gchar *task_id)
{
	g_autofree gchar *payload = g_strdup_printf("{\"task\":\"%s\"}",
	                                            task_id);
	g_autoptr(JsonNode) reply = ipc(fixture, "task.show", payload);
	JsonObject *task = json_object_get_object_member(
		clawt_ipc_frame_get_payload(reply), "task");

	return json_object_get_int_member_with_default(task, "stuck_nudges", 0);
}

/*
 * The operator's task, its assignee idle with no wait: one nudge, to
 * kudu alone, from clawtilla, in the task's own room.  Another budget
 * with nothing changed, or the detector saying it again: nothing more.
 * A progress note and, separately, a turn and idle again each start a
 * new episode and nudge again; past max_nudges (3) the task is still
 * marked and nobody is nudged.
 */
static void
test_daemon_nudge_once_per_episode(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(GPtrArray) found = NULL;
	g_autofree gchar *room = NULL;
	ClawtMailboxItem *item;
	ClawtTaskManager *tasks;
	const gchar *id;
	guint64 cursor;

	daemon_setup(&fixture);
	clawt_daemon_stuck_set_running_func(fixture.daemon, fake_running);
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 300, 0, 0);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	cursor = clawt_event_bus_get_cursor(fixture.daemon->bus);
	id = operator_task(&fixture, TRUE);

	run_for(fixture.context, 900);
	found = nudges(&fixture, "kudu");
	g_assert_cmpuint(found->len, ==, 1);
	item = g_ptr_array_index(found, 0);
	room = g_strconcat("task:", id, NULL);
	g_assert_cmpstr(clawt_mailbox_item_get_room(item), ==, room);
	g_assert_cmpstr(clawt_mailbox_item_get_task_id(item), ==, id);
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(item),
	                        "you have been idle on it for 0 min with no "
	                        "wait set. Last note: none."));
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(item),
	                        "clawtilla_wait_until"));
	g_clear_pointer(&found, g_ptr_array_unref);
	g_assert_cmpuint(count_nudges(&fixture, "oryx"), ==, 0);
	g_assert_cmpuint(nudge_events(&fixture, cursor), ==, 1);
	g_assert_cmpint(shown_nudges(&fixture, id), ==, 1);

	/* another budget, nothing changed; and the detector again */
	run_for(fixture.context, 900);
	g_signal_emit_by_name(fixture.daemon->stuck, "stuck", id, "kudu",
	                      (gint)CLAWT_STUCK_ORPHANED, g_get_real_time(), NULL);
	run_for(fixture.context, 100);
	g_assert_cmpuint(count_nudges(&fixture, "kudu"), ==, 1);

	/* progress: a new episode, nudged again, with the note */
	g_assert_true(clawt_task_manager_note_progress(tasks, id, "half way"));
	g_assert_cmpint(shown_stuck_since(&fixture, id), ==, 0);
	run_for(fixture.context, 900);
	found = nudges(&fixture, "kudu");
	g_assert_cmpuint(found->len, ==, 2);
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(
		g_ptr_array_index(found, 1)), "Last note: half way."));
	g_clear_pointer(&found, g_ptr_array_unref);

	/* a turn and idle again: the third */
	set_working(&fixture, "kudu", TRUE);
	set_working(&fixture, "kudu", FALSE);
	run_for(fixture.context, 900);
	g_assert_cmpuint(count_nudges(&fixture, "kudu"), ==, 3);

	/* past max_nudges: marked, not nudged */
	set_working(&fixture, "kudu", TRUE);
	set_working(&fixture, "kudu", FALSE);
	run_for(fixture.context, 900);
	g_assert_cmpint(shown_stuck_since(&fixture, id), >, 0);
	g_assert_cmpuint(count_nudges(&fixture, "kudu"), ==, 3);
	g_assert_cmpuint(nudge_events(&fixture, cursor), ==, 3);
	g_assert_cmpint(shown_nudges(&fixture, id), ==, 3);

	daemon_teardown(&fixture);
}

/*
 * The count is the task's and is stored: a daemon that restarts after
 * the third nudge marks the task again and does not nudge a fourth time.
 */
static void
test_daemon_nudge_cap_survives_a_restart(void)
{
	DaemonFixture fixture = { 0 };
	g_autofree gchar *path = NULL;
	ClawtTask *task;
	g_autofree gchar *id = NULL;
	guint i;

	daemon_setup(&fixture);
	clawt_daemon_stuck_set_running_func(fixture.daemon, fake_running);
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 300, 0, 0);
	id = g_strdup(operator_task(&fixture, TRUE));

	for (i = 0; i < 3; i++) {
		if (i > 0) {
			set_working(&fixture, "kudu", TRUE);
			set_working(&fixture, "kudu", FALSE);
		}
		run_for(fixture.context, 900);
	}
	g_assert_cmpuint(count_nudges(&fixture, "kudu"), ==, 3);

	/* the same state directory, a new daemon */
	path = g_build_filename(fixture.dir, "config.yaml", NULL);
	clawt_daemon_stop(fixture.daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture.daemon);
	while (g_main_context_iteration(fixture.context, FALSE))
		;
	fixture.daemon = clawt_daemon_new(path, fixture.context);
	g_assert_true(clawt_daemon_start(fixture.daemon, NULL));
	clawt_daemon_turn_set_pid_func(fixture.daemon, fake_pid);
	clawt_daemon_stuck_set_running_func(fixture.daemon, fake_running);
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 300, 0, 0);

	task = clawt_task_manager_get(clawt_daemon_get_tasks(fixture.daemon), id);
	g_assert_nonnull(task);
	g_assert_cmpuint(clawt_task_get_stuck_nudges(task), ==, 3);
	g_assert_true(clawt_task_state_is_active(clawt_task_get_state(task)));

	run_for(fixture.context, 900);
	g_assert_cmpint(shown_stuck_since(&fixture, id), >, 0);
	g_assert_cmpuint(count_nudges(&fixture, "kudu"), ==, 3);

	daemon_teardown(&fixture);
}

/* A missed hand-back nudges the owner, names the child, says read it. */
static void
test_daemon_nudge_missed_handback(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(GPtrArray) found = NULL;
	g_autofree gchar *expect = NULL;
	ClawtTaskManager *tasks;
	ClawtTask *child;
	const gchar *parent;

	daemon_setup(&fixture);
	clawt_daemon_stuck_set_running_func(fixture.daemon, fake_running);
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 300, 300, 0);
	tasks = clawt_daemon_get_tasks(fixture.daemon);

	parent = operator_task(&fixture, TRUE);
	child = clawt_task_manager_create(tasks, "kudu", "oryx", "build it",
	                                  parent, NULL);
	g_assert_nonnull(child);
	g_assert_true(clawt_task_manager_start(tasks, clawt_task_get_id(child)));
	set_working(&fixture, "oryx", TRUE);
	run_for(fixture.context, 100);
	g_assert_true(clawt_task_manager_complete(tasks, clawt_task_get_id(child),
	                                          "built"));
	set_working(&fixture, "oryx", FALSE);

	run_for(fixture.context, 1200);
	found = nudges(&fixture, "kudu");
	g_assert_cmpuint(found->len, ==, 1);
	expect = g_strdup_printf("Its child %s settled", clawt_task_get_id(child));
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(
		g_ptr_array_index(found, 0)), expect));
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(
		g_ptr_array_index(found, 0)), "clawtilla_task_result"));
	g_assert_cmpuint(count_nudges(&fixture, "oryx"), ==, 0);

	daemon_teardown(&fixture);
}

/*
 * A hung turn is reported and marked, and never nudges -- not even with
 * hung_turn written into nudge_signals behind the validator's back.
 */
static void
test_daemon_nudge_never_for_a_hung_turn(void)
{
	DaemonFixture fixture = { 0 };
	static const gchar *const every[] = {
		"orphaned", "missed_handback", "hung_turn", NULL
	};
	g_autoptr(GPtrArray) lines = NULL;
	ClawtTaskManager *tasks;
	ClawtTask *task;
	guint64 cursor;
	guint i;

	daemon_setup(&fixture);
	clawt_daemon_stuck_set_running_func(fixture.daemon, fake_running);
	g_assert_true(clawt_config_set_string_list(fixture.daemon->config,
		"orchestration.stuck.nudge_signals", every));
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 0, 0, 600);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	cursor = clawt_event_bus_get_cursor(fixture.daemon->bus);

	task = clawt_task_manager_create(tasks, "user", "kudu", "test it",
	                                 NULL, NULL);
	g_assert_true(clawt_task_manager_start(tasks, clawt_task_get_id(task)));
	set_working(&fixture, "kudu", TRUE);

	for (i = 0; i < 15; i++) {
		publish_typing(&fixture, "kudu", clawt_task_get_id(task));
		run_for(fixture.context, 100);
	}
	lines = stuck_events(&fixture, cursor);
	g_assert_cmpuint(lines->len, ==, 1);
	g_assert_nonnull(strstr(g_ptr_array_index(lines, 0), "hung_turn"));
	g_assert_cmpuint(count_nudges(&fixture, "kudu"), ==, 0);
	g_assert_cmpuint(nudge_events(&fixture, cursor), ==, 0);

	set_working(&fixture, "kudu", FALSE);
	daemon_teardown(&fixture);
}

/* nudge_assignee false: the mark and the delegator's notice, as before. */
static void
test_daemon_nudge_off(void)
{
	DaemonFixture fixture = { 0 };
	const gchar *id;

	daemon_setup(&fixture);
	clawt_daemon_stuck_set_running_func(fixture.daemon, fake_running);
	g_assert_true(clawt_config_set_boolean(fixture.daemon->config,
		"orchestration.stuck.nudge_assignee", FALSE));
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 300, 0, 0);

	id = stuck_task(&fixture);
	run_for(fixture.context, 900);
	g_assert_cmpint(shown_stuck_since(&fixture, id), >, 0);
	g_assert_cmpuint(count_notices(&fixture, "oryx"), ==, 1);
	g_assert_cmpuint(count_nudges(&fixture, "kudu"), ==, 0);

	daemon_teardown(&fixture);
}

/*
 * A pending wait, or a child still open, is not a stall: nobody is
 * marked and nobody nudged.
 */
static void
test_daemon_nudge_not_with_a_wait_or_an_open_child(void)
{
	DaemonFixture fixture = { 0 };
	g_autofree gchar *workspace = NULL;
	ClawtTaskManager *tasks;
	ClawtTask *parent;
	ClawtTask *child;
	ClawtAgent *oryx;
	const gchar *id;
	guint64 cursor;

	daemon_setup(&fixture);
	clawt_daemon_stuck_set_running_func(fixture.daemon, fake_running);
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 300, 300, 0);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	cursor = clawt_event_bus_get_cursor(fixture.daemon->bus);

	/* oryx on a wait, with a task of its own */
	oryx = clawt_agent_manager_get(clawt_daemon_get_agents(fixture.daemon),
	                               "oryx");
	workspace = clawt_agent_config_get_workspace(clawt_agent_get_config(oryx));
	g_assert_cmpint(g_mkdir_with_parents(workspace, 0700), ==, 0);
	set_a_wait(&fixture, "oryx");

	/* kudu, idle, with its task handed on to oryx and still open */
	id = operator_task(&fixture, TRUE);
	parent = clawt_task_manager_get(tasks, id);
	child = clawt_task_manager_create(tasks, "kudu", "oryx", "build it",
	                                  clawt_task_get_id(parent), NULL);
	g_assert_nonnull(child);
	g_assert_true(clawt_task_manager_start(tasks, clawt_task_get_id(child)));

	run_for(fixture.context, 900);
	g_assert_cmpuint(count_nudges(&fixture, "kudu"), ==, 0);
	g_assert_cmpuint(count_nudges(&fixture, "oryx"), ==, 0);
	g_assert_cmpuint(nudge_events(&fixture, cursor), ==, 0);
	g_assert_cmpint(shown_stuck_since(&fixture, id), ==, 0);
	g_assert_cmpint(shown_stuck_since(&fixture, clawt_task_get_id(child)), ==,
	                0);

	daemon_teardown(&fixture);
}

/*
 * A stopped assignee is marked and not nudged: nothing starts an agent
 * somebody stopped, and its work is handed back to it when it starts.
 */
static void
test_daemon_nudge_not_a_stopped_agent(void)
{
	DaemonFixture fixture = { 0 };
	const gchar *id;

	daemon_setup(&fixture);
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 300, 0, 0);
	id = operator_task(&fixture, TRUE);

	run_for(fixture.context, 900);
	g_assert_cmpint(shown_stuck_since(&fixture, id), >, 0);
	g_assert_cmpuint(count_nudges(&fixture, "kudu"), ==, 0);
	g_assert_cmpint(shown_nudges(&fixture, id), ==, 0);

	daemon_teardown(&fixture);
}

/*
 * A task with no room of its own is nudged in the room its delegator and
 * assignee share, where its assignment arrived -- not in a `task:` room
 * made for the purpose, which would be a second session on the work.
 */
static void
test_daemon_nudge_in_the_shared_room(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(GPtrArray) found = NULL;
	ClawtRoom *shared;
	g_autofree gchar *own = NULL;
	const gchar *id;

	daemon_setup(&fixture);
	clawt_daemon_stuck_set_running_func(fixture.daemon, fake_running);
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 300, 0, 0);
	id = operator_task(&fixture, FALSE);

	run_for(fixture.context, 900);
	found = nudges(&fixture, "kudu");
	g_assert_cmpuint(found->len, ==, 1);
	shared = clawt_room_manager_get_direct(fixture.daemon->rooms, "user",
	                                       "kudu");
	g_assert_cmpstr(clawt_mailbox_item_get_room(g_ptr_array_index(found, 0)),
	                ==, clawt_room_get_id(shared));
	own = g_strconcat("task:", id, NULL);
	g_assert_null(clawt_room_manager_get(fixture.daemon->rooms, own));

	daemon_teardown(&fixture);
}

/*
 * A socket for @agent_id's link, as if its runtime had connected.  The
 * far end is returned for reading what was delivered.
 */
static GSocket *
connect_agent(DaemonFixture *fixture, const gchar *agent_id)
{
	ClawtAgent *agent = clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture->daemon), agent_id);
	g_autoptr(GSocket) near_end = NULL;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(ClawtLink) link = NULL;
	g_autoptr(GError) error = NULL;
	GSocket *far_end;
	int fds[2];

	g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), ==, 0);
	near_end = g_socket_new_from_fd(fds[0], &error);
	g_assert_no_error(error);
	far_end = g_socket_new_from_fd(fds[1], &error);
	g_assert_no_error(error);

	connection = g_socket_connection_factory_create_connection(near_end);
	link = clawt_link_new(connection);
	clawt_agent_set_link(agent, link);

	return far_end;
}

/* Everything written to @far_end so far. */
static gchar *
delivered_to(GSocket *far_end)
{
	g_autoptr(GString) out = g_string_new(NULL);
	gchar buffer[16384];

	g_socket_set_blocking(far_end, FALSE);

	for (;;) {
		gssize got = g_socket_receive(far_end, buffer, sizeof(buffer),
		                              NULL, NULL);

		if (got <= 0)
			break;
		g_string_append_len(out, buffer, got);
	}

	return g_string_free(g_steal_pointer(&out), FALSE);
}

/*
 * VENTURE #457: a stuck notice waits in a busy delegator's mailbox, and
 * by the time the delegator can take it the stall may be over.  oryx
 * delegated three tasks to kudu; all three stall and oryx is told while
 * it has no link, so the notices wait.  Then one completes, one moves
 * (a progress note clears its mark), and one stays stuck.  When oryx
 * connects and the mailbox drains, only the one still stuck is
 * delivered; the other two are dead-lettered with the reason.
 */
static void
test_daemon_notice_dropped_when_the_stall_is_over(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(GSocket) far_end = NULL;
	g_autoptr(GPtrArray) dead = NULL;
	g_autofree gchar *seen = NULL;
	g_autofree gchar *done_line = NULL;
	g_autofree gchar *moved_line = NULL;
	g_autofree gchar *live_line = NULL;
	ClawtTaskManager *tasks;
	ClawtMailbox *mailbox;
	const gchar *done;
	const gchar *moved;
	const gchar *live;
	gboolean said_done = FALSE;
	gboolean said_moved = FALSE;
	guint i;

	daemon_setup(&fixture);
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 300, 0, 0);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	mailbox = clawt_agent_get_mailbox(clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture.daemon), "oryx"));
	done = stuck_task(&fixture);
	moved = stuck_task(&fixture);
	live = stuck_task(&fixture);

	/* All three stall; oryx has no link, so the notices wait. */
	run_for(fixture.context, 900);
	g_assert_cmpuint(count_notices(&fixture, "oryx"), ==, 3);

	/*
	 * The stall ends for two of them, and no more are raised from here
	 * (a re-stall would be a new, true notice, and not what this is
	 * about).
	 */
	g_assert_true(clawt_task_manager_complete(tasks, done, "done"));
	g_assert_true(clawt_task_manager_note_progress(tasks, moved,
	                                               "back on it"));
	clawt_stuck_watch_set_budgets(fixture.daemon->stuck, 0, 0, 0);
	g_assert_cmpint(shown_stuck_since(&fixture, done), ==, 0);
	g_assert_cmpint(shown_stuck_since(&fixture, moved), ==, 0);
	g_assert_cmpint(shown_stuck_since(&fixture, live), >, 0);

	/* oryx connects, and the queue drains. */
	far_end = connect_agent(&fixture, "oryx");
	clawt_mailbox_router_drain(clawt_daemon_get_router(fixture.daemon),
	                           "oryx");
	run_for(fixture.context, 300);
	seen = delivered_to(far_end);

	done_line = g_strdup_printf("kudu has been idle on %s for", done);
	moved_line = g_strdup_printf("kudu has been idle on %s for", moved);
	live_line = g_strdup_printf("kudu has been idle on %s for", live);
	g_assert_nonnull(strstr(seen, live_line));
	g_assert_null(strstr(seen, done_line));
	g_assert_null(strstr(seen, moved_line));
	g_assert_cmpuint(count_notices(&fixture, "oryx"), ==, 0);

	/* Dead-lettered with the reason, where the operator can read them. */
	dead = clawt_mailbox_dead_letters(mailbox);
	for (i = 0; dead != NULL && i < dead->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(dead, i);
		const gchar *task_id = clawt_mailbox_item_get_task_id(item);
		const gchar *why = clawt_mailbox_item_get_last_error(item);

		if (g_strcmp0(task_id, done) == 0) {
			g_assert_cmpstr(why, ==,
			                "the task it reported stuck has finished");
			said_done = TRUE;
		} else if (g_strcmp0(task_id, moved) == 0) {
			g_assert_cmpstr(why, ==, "the stall it reported is over");
			said_moved = TRUE;
		}
	}
	g_assert_true(said_done);
	g_assert_true(said_moved);

	clawt_agent_set_link(clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture.daemon), "oryx"), NULL);
	daemon_teardown(&fixture);
}

/* The configuration check refuses hung_turn and names it; defaults hold. */
static void
test_config_nudge_signals(void)
{
	g_autoptr(ClawtConfig) plain = NULL;
	g_autoptr(ClawtConfig) hung = NULL;
	g_autoptr(ClawtConfig) bogus = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) signals = NULL;

	plain = clawt_config_load_from_string("agents: []\n", &error);
	g_assert_no_error(error);
	g_assert_true(clawt_config_validate(plain, &error));
	g_assert_no_error(error);
	g_assert_true(clawt_config_get_boolean(plain,
		"orchestration.stuck.nudge_assignee"));
	g_assert_cmpint(clawt_config_get_int(plain,
		"orchestration.stuck.max_nudges"), ==, 3);
	signals = clawt_config_get_string_list(plain,
		"orchestration.stuck.nudge_signals");
	g_assert_cmpuint(g_strv_length(signals), ==, 2);
	g_assert_cmpstr(signals[0], ==, "orphaned");
	g_assert_cmpstr(signals[1], ==, "missed_handback");

	hung = clawt_config_load_from_string(
		"orchestration:\n  stuck:\n"
		"    nudge_signals: [orphaned, hung_turn]\n", &error);
	g_assert_no_error(error);
	g_assert_false(clawt_config_validate(hung, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
	g_assert_nonnull(strstr(error->message, "may not name hung_turn"));
	g_clear_error(&error);

	bogus = clawt_config_load_from_string(
		"orchestration:\n  stuck:\n"
		"    nudge_signals: [orphan]\n", &error);
	g_assert_no_error(error);
	g_assert_false(clawt_config_validate(bogus, &error));
	g_assert_nonnull(strstr(error->message, "'orphan'"));
}

int
main(int argc, char **argv)
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/stuck/orphaned/fires-once", test_orphaned_fires_once);
	g_test_add_func("/stuck/orphaned/healthy-never-fires",
	                test_orphaned_healthy_never_fires);
	g_test_add_func("/stuck/handback/fires-once", test_handback_fires_once);
	g_test_add_func("/stuck/handback/healthy-never-fires",
	                test_handback_healthy_never_fires);
	g_test_add_func("/stuck/handback/from-the-end-of-the-running-turn",
	                test_handback_counts_from_the_end_of_the_running_turn);
	g_test_add_func("/stuck/hung/fires-once", test_hung_turn_fires_once);
	g_test_add_func("/stuck/hung/healthy-never-fires",
	                test_hung_turn_healthy_never_fires);
	g_test_add_func("/stuck/hung/needs-a-task", test_hung_turn_needs_a_task);
	g_test_add_func("/stuck/budgets/zero-is-off", test_zero_turns_each_off);
	g_test_add_func("/stuck/daemon/budgets", test_daemon_reads_the_budgets);
	g_test_add_func("/stuck/daemon/orphaned-and-a-live-wait",
	                test_daemon_orphaned_and_a_live_wait);
	g_test_add_func("/stuck/daemon/missed-handback",
	                test_daemon_missed_handback);
	g_test_add_func("/stuck/daemon/handback-owed-for-a-child-somebody-else-accepted",
	                test_daemon_handback_owed_for_a_child_somebody_else_accepted);
	g_test_add_func("/stuck/daemon/no-handback-owed-for-a-child-its-owner-accepted",
	                test_daemon_no_handback_owed_for_a_child_its_owner_accepted);
	g_test_add_func("/stuck/daemon/who-hears-of-an-accept",
	                test_daemon_who_hears_of_an_accept);
	g_test_add_func("/stuck/daemon/hung-turn", test_daemon_hung_turn);
	g_test_add_func("/stuck/daemon/notice-once-per-stall",
	                test_daemon_notice_once_per_stall);
	g_test_add_func("/stuck/daemon/notice-dropped-when-the-stall-is-over",
	                test_daemon_notice_dropped_when_the_stall_is_over);
	g_test_add_func("/stuck/daemon/notice-not-with-a-wait",
	                test_daemon_notice_not_with_a_wait);
	g_test_add_func("/stuck/daemon/stuck-is-shown",
	                test_daemon_stuck_is_shown);
	g_test_add_func("/stuck/daemon/nudge/once-per-episode",
	                test_daemon_nudge_once_per_episode);
	g_test_add_func("/stuck/daemon/nudge/cap-survives-a-restart",
	                test_daemon_nudge_cap_survives_a_restart);
	g_test_add_func("/stuck/daemon/nudge/missed-handback",
	                test_daemon_nudge_missed_handback);
	g_test_add_func("/stuck/daemon/nudge/never-for-a-hung-turn",
	                test_daemon_nudge_never_for_a_hung_turn);
	g_test_add_func("/stuck/daemon/nudge/off", test_daemon_nudge_off);
	g_test_add_func("/stuck/daemon/nudge/not-with-a-wait-or-an-open-child",
	                test_daemon_nudge_not_with_a_wait_or_an_open_child);
	g_test_add_func("/stuck/daemon/nudge/not-a-stopped-agent",
	                test_daemon_nudge_not_a_stopped_agent);
	g_test_add_func("/stuck/daemon/nudge/in-the-shared-room",
	                test_daemon_nudge_in_the_shared_room);
	g_test_add_func("/stuck/config/nudge-signals", test_config_nudge_signals);

	return g_test_run();
}
