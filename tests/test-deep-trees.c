/*
 * test-deep-trees.c - Trees deeper than a stack or a descriptor table
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * What an agent's container leaves in the exchange or in its workspace
 * can be thousands of directories deep, and the daemon measures, ages and
 * removes it (VENTURE #1030).  Every test here runs with fewer
 * descriptors than the tree has levels.
 */

#include <clawtilla.h>

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "clawt-test-util.h"

#define LEVELS      (6000)
#define DESCRIPTORS (160)
#define LEAF        (4000)

typedef struct {
	gchar         *dir;
	gchar         *root;
	struct rlimit  before;
} Fixture;

static void
setup(Fixture *f, gconstpointer data)
{
	struct rlimit few;

	(void)data;

	alarm(100);
	f->dir = g_dir_make_tmp("clawt-deep-XXXXXX", NULL);
	f->root = g_build_filename(f->dir, "exchange", NULL);
	g_assert_cmpint(g_mkdir(f->root, 0700), ==, 0);

	g_assert_cmpint(getrlimit(RLIMIT_NOFILE, &f->before), ==, 0);
	few = f->before;
	few.rlim_cur = DESCRIPTORS;
	g_assert_cmpint(setrlimit(RLIMIT_NOFILE, &few), ==, 0);
}

static void
teardown(Fixture *f, gconstpointer data)
{
	g_autofree gchar *above = g_path_get_dirname(f->dir);

	(void)data;

	alarm(0);
	g_assert_cmpint(setrlimit(RLIMIT_NOFILE, &f->before), ==, 0);
	/* clawt_test_remove_tree() goes by path, and these are too long. */
	g_assert_true(clawt_remove_tree(f->dir, above, NULL));
	g_free(f->dir);
	g_free(f->root);
}

/* @levels directories under @root/@name with a file of LEAF bytes in the last. */
static void
make_deep(const gchar *root, const gchar *name, guint levels, gint64 mtime)
{
	static gchar bytes[LEAF];
	gint fd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	struct timespec times[2];
	guint i;

	g_assert_cmpint(fd, >=, 0);
	times[0].tv_sec = times[1].tv_sec = (time_t)mtime;
	times[0].tv_nsec = times[1].tv_nsec = 0;

	for (i = 0; i < levels; i++) {
		const gchar *step = i == 0 ? name : "d";
		gint next;

		g_assert_cmpint(mkdirat(fd, step, 0700), ==, 0);
		next = openat(fd, step, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		g_assert_cmpint(next, >=, 0);
		if (mtime > 0)
			g_assert_cmpint(futimens(fd, times), ==, 0);
		close(fd);
		fd = next;
	}

	{
		gint leaf = openat(fd, "leaf", O_WRONLY | O_CREAT | O_CLOEXEC, 0600);

		g_assert_cmpint(leaf, >=, 0);
		g_assert_cmpint(write(leaf, bytes, sizeof bytes), ==, LEAF);
		if (mtime > 0)
			g_assert_cmpint(futimens(leaf, times), ==, 0);
		close(leaf);
	}
	if (mtime > 0)
		g_assert_cmpint(futimens(fd, times), ==, 0);
	close(fd);
}

static gboolean
there(const gchar *root, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(root, name, NULL);
	struct stat st;

	return lstat(path, &st) == 0;
}

typedef struct {
	ClawtExchange *exchange;
	gint           days;
	guint          removed;
	gint64         size;
} Sweep;

/* As the daemon's workers run it: on a thread, with a thread's stack. */
static gpointer
sweep_thread(gpointer data)
{
	Sweep *sweep = data;

	sweep->size = clawt_exchange_get_size(sweep->exchange);
	sweep->removed = clawt_exchange_sweep(sweep->exchange, sweep->days);
	return NULL;
}

/* What is deep is counted, and goes in one piece when the size says so. */
static void
test_the_size_limit_reaches_down(Fixture *f, gconstpointer data)
{
	const gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	g_autoptr(ClawtExchange) exchange = clawt_exchange_new(f->root, 2 * LEAF);
	Sweep sweep = { NULL, 0, 0, 0 };

	(void)data;

	make_deep(f->root, "oldest", LEVELS, now - 3000);
	make_deep(f->root, "shallow", 3, now - 2000);
	make_deep(f->root, "newest", LEVELS, now - 1000);

	sweep.exchange = exchange;
	g_thread_join(g_thread_new("sweep", sweep_thread, &sweep));

	g_assert_cmpint(sweep.size, ==, 3 * LEAF);
	g_assert_cmpuint(sweep.removed, ==, 1);
	g_assert_cmpint(clawt_exchange_get_size(exchange), ==, 2 * LEAF);
	g_assert_true(there(f->root, "shallow/d/d/leaf"));
}

/* Its age is that of the newest thing in it, however far down. */
static void
test_the_age_limit_reaches_down(Fixture *f, gconstpointer data)
{
	const gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	g_autoptr(ClawtExchange) exchange = clawt_exchange_new(f->root, 0);
	Sweep sweep = { NULL, 7, 0, 0 };
	g_autofree gchar *box = g_build_filename(f->root, "old", NULL);

	(void)data;

	make_deep(f->root, "old", LEVELS, now - 30 * 24 * 60 * 60);
	make_deep(f->root, "new", LEVELS, 0);

	sweep.exchange = exchange;
	g_thread_join(g_thread_new("sweep", sweep_thread, &sweep));

	g_assert_cmpuint(sweep.removed, ==, 1);
	g_assert_cmpint(clawt_exchange_get_size(exchange), ==, LEAF);
	/* What is left of it is shallow: nothing below the entry stayed. */
	g_assert_cmpuint(clawt_disk_usage(box, NULL), <, 1024 * 1024);
}

static void
test_measured_and_removed(Fixture *f, gconstpointer data)
{
	const gint64 then = 1000000000;
	g_autofree gchar *tree = g_build_filename(f->root, "tree", NULL);
	g_autofree gchar *kept = g_build_filename(f->root, "kept", NULL);
	g_autoptr(GError) error = NULL;
	guint64 freed = 0;
	guint removed = 0;
	guint skipped = 1;
	guint64 size;
	gint dir;

	(void)data;

	make_deep(f->root, "tree", LEVELS, then);
	size = clawt_disk_usage(tree, &skipped);
	g_assert_cmpuint(skipped, ==, 0);
	g_assert_cmpuint(size, >=, LEAF);
	g_assert_cmpint(clawt_disk_newest_mtime(tree, 0), ==, then);

	/* As the sweep of a workspace's tmp removes it... */
	g_assert_true(clawt_disk_age_out(f->root, then + 1, &freed, &removed,
	                                 &skipped));
	g_assert_cmpuint(removed, ==, 1);
	g_assert_cmpuint(skipped, ==, 0);
	g_assert_cmpuint(freed, ==, size);
	g_assert_false(there(f->root, "tree"));

	/* ...which keeps one with something new at the bottom. */
	make_deep(f->root, "kept", LEVELS, 0);
	g_assert_true(clawt_disk_age_out(f->root, then + 1, NULL, &removed, NULL));
	g_assert_cmpuint(removed, ==, 0);
	g_assert_true(there(f->root, "kept"));

	/* And as an agent's directories are removed. */
	dir = open(f->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	g_assert_cmpint(dir, >=, 0);
	g_assert_true(clawt_beneath_remove_at(dir, "kept", kept, &error));
	g_assert_no_error(error);
	close(dir);
	g_assert_false(there(f->root, "kept"));
}

/* Something in the way far down is named, and what is above it stays. */
static void
test_a_removal_that_cannot(Fixture *f, gconstpointer data)
{
	g_autofree gchar *tree = g_build_filename(f->root, "tree", NULL);
	g_autofree gchar *sealed = g_build_filename(tree, "d", "d", NULL);
	g_autoptr(GError) error = NULL;

	(void)data;

	if (geteuid() == 0) {
		g_test_skip("root is refused nothing");
		return;
	}

	make_deep(f->root, "tree", 4, 0);
	g_assert_cmpint(g_chmod(sealed, 0500), ==, 0);
	g_assert_false(clawt_remove_tree(tree, f->root, &error));
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, sealed));
	g_assert_true(there(sealed, "d"));
	g_assert_cmpint(g_chmod(sealed, 0700), ==, 0);
}

/* A copy says no rather than run out of descriptors on the way down. */
static void
test_a_copy_is_refused(Fixture *f, gconstpointer data)
{
	g_autofree gchar *from = g_build_filename(f->root, "from", NULL);
	g_autofree gchar *shallow = g_build_filename(f->root, "shallow", NULL);
	g_autofree gchar *to = g_build_filename(f->dir, "to", NULL);
	g_autofree gchar *too = g_build_filename(f->dir, "too", NULL);
	g_autoptr(GError) error = NULL;
	guint copied = 0;

	(void)data;

	make_deep(f->root, "from", 1000, 0);
	g_assert_false(clawt_copy_tree(from, to, FALSE, NULL, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	make_deep(f->root, "shallow", 40, 0);
	g_assert_true(clawt_copy_tree(shallow, too, FALSE, &copied, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(copied, ==, 1);
}

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);

#define ADD(name, func) \
	g_test_add("/deep-trees/" name, Fixture, NULL, setup, func, teardown)
	ADD("the-size-limit-reaches-down", test_the_size_limit_reaches_down);
	ADD("the-age-limit-reaches-down", test_the_age_limit_reaches_down);
	ADD("measured-and-removed", test_measured_and_removed);
	ADD("a-removal-that-cannot", test_a_removal_that_cannot);
	ADD("a-copy-is-refused", test_a_copy_is_refused);
#undef ADD

	return g_test_run();
}
