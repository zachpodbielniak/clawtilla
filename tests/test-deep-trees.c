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
 * descriptors than the tree has levels, and none may cost the square of
 * them.  Two assert how long they took:
 *
 * clawt-test: serial /deep-trees/removed-in-linear-time
 * clawt-test: serial /deep-trees/swept-in-linear-time
 */

#include <clawtilla.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "clawt-test-util.h"

#define LEVELS      (6000)
#define FAR         (60000)
/* What climbing back out of FAR levels took was 37 s; this takes one. */
#define FAR_USEC    (12 * G_USEC_PER_SEC)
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

/*
 * In place of libc's, for the whole binary: a disk on which nothing can be
 * moved until @moves_refused moves have been asked for.
 */
static gint moves_refused = 0;

int
renameat(int from_dir, const char *from, int to_dir, const char *to)
{
	if (g_atomic_int_get(&moves_refused) > 0) {
		g_atomic_int_add(&moves_refused, -1);
		errno = ENOSPC;
		return -1;
	}

	return (int)syscall(SYS_renameat2, from_dir, from, to_dir, to, 0);
}

/* @levels directories under @root/@name with a file of LEAF bytes in the
 * last, or without one when @mtime is negative. */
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

	if (mtime >= 0) {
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

/* How many directories deep the first chain found under @path is. */
static guint
levels_of(const gchar *path)
{
	gint fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	guint levels = 0;

	g_assert_cmpint(fd, >=, 0);
	for (;;) {
		DIR *dir = fdopendir(fd);
		struct dirent *entry;
		gint next = -1;

		g_assert_nonnull(dir);
		while (next < 0 && (entry = readdir(dir)) != NULL)
			if (entry->d_name[0] != '.' || entry->d_name[1] == 'c')
				next = openat(fd, entry->d_name,
				              O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
				              O_CLOEXEC);
		closedir(dir);
		if (next < 0)
			return levels;
		fd = next;
		levels++;
	}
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

/*
 * A tree too deep to measure is over the size limit whatever is in it,
 * and goes in one piece from as deep as the walk went.
 */
static void
test_the_size_limit_reaches_down(Fixture *f, gconstpointer data)
{
	const gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	g_autoptr(ClawtExchange) exchange = clawt_exchange_new(f->root, 2 * LEAF);
	g_autofree gchar *box = g_build_filename(f->root, "deep", NULL);
	Sweep sweep = { NULL, 0, 0, 0 };

	(void)data;

	make_deep(f->root, "deep", LEVELS, now - 1000);
	make_deep(f->root, "shallow", 3, now - 2000);
	make_deep(f->root, "fits", 60, now - 3000);

	sweep.exchange = exchange;
	g_thread_join(g_thread_new("sweep", sweep_thread, &sweep));

	g_assert_cmpint(sweep.size, ==, 2 * LEAF);
	g_assert_cmpuint(sweep.removed, ==, 1);
	g_assert_cmpuint(levels_of(box), <=, 65);
	g_assert_true(there(f->root, "shallow/d/d/leaf"));
	g_assert_cmpuint(levels_of(f->root), >=, 60);
	g_assert_cmpint(clawt_exchange_get_size(exchange), ==, 2 * LEAF);
}

/* Directories alone have no size, and are removed all the same. */
static void
test_only_directories(Fixture *f, gconstpointer data)
{
	g_autoptr(ClawtExchange) exchange =
		clawt_exchange_new(f->root, G_MAXINT64);
	g_autofree gchar *box = g_build_filename(f->root, "deep", NULL);
	Sweep sweep = { NULL, 0, 0, 0 };

	(void)data;

	make_deep(f->root, "deep", LEVELS, -1);
	sweep.exchange = exchange;
	g_thread_join(g_thread_new("sweep", sweep_thread, &sweep));

	g_assert_cmpint(sweep.size, ==, 0);
	g_assert_cmpuint(sweep.removed, ==, 1);
	g_assert_cmpuint(levels_of(box), <=, 65);
}

/* With no size limit it is removed for its age, which is what shows. */
static void
test_the_age_limit_reaches_down(Fixture *f, gconstpointer data)
{
	const gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	g_autoptr(ClawtExchange) exchange = clawt_exchange_new(f->root, 0);
	Sweep sweep = { NULL, 7, 0, 0 };
	g_autofree gchar *old = g_build_filename(f->root, "old", NULL);
	g_autofree gchar *new = g_build_filename(f->root, "new", NULL);

	(void)data;

	make_deep(f->root, "old", LEVELS, now - 30 * 24 * 60 * 60);
	make_deep(f->root, "new", LEVELS, 0);

	sweep.exchange = exchange;
	g_thread_join(g_thread_new("sweep", sweep_thread, &sweep));

	g_assert_cmpuint(sweep.removed, ==, 1);
	g_assert_cmpuint(levels_of(old), <=, 65);
	g_assert_cmpuint(levels_of(new), ==, LEVELS - 1);
}

static void
test_swept_in_linear_time(Fixture *f, gconstpointer data)
{
	g_autoptr(ClawtExchange) exchange = clawt_exchange_new(f->root, LEAF);
	g_autofree gchar *box = g_build_filename(f->root, "far", NULL);
	Sweep sweep = { NULL, 0, 0, 0 };
	gint64 start;

	(void)data;

	make_deep(f->root, "far", FAR, 0);
	sweep.exchange = exchange;
	start = g_get_monotonic_time();
	g_thread_join(g_thread_new("sweep", sweep_thread, &sweep));
	g_assert_cmpint(g_get_monotonic_time() - start, <, FAR_USEC);
	g_assert_cmpuint(sweep.removed, ==, 1);
	g_assert_cmpuint(levels_of(box), <=, 65);
}

static void
test_removed_in_linear_time(Fixture *f, gconstpointer data)
{
	g_autofree gchar *far = g_build_filename(f->root, "far", NULL);
	g_autoptr(GError) error = NULL;
	gint64 start;

	(void)data;

	make_deep(f->root, "far", FAR, 0);
	start = g_get_monotonic_time();
	g_assert_true(clawt_remove_tree(far, f->root, &error));
	g_assert_no_error(error);
	g_assert_cmpint(g_get_monotonic_time() - start, <, FAR_USEC);
	g_assert_false(there(f->root, "far"));
	/* Nothing was moved out of it on the way. */
	g_assert_cmpuint(levels_of(f->root), ==, 0);
}

/*
 * One directory's own number of entries is bounded, whatever they weigh:
 * the fullest things in it go, and what is beside it stays.
 */
static void
test_too_many_entries(Fixture *f, gconstpointer data)
{
	g_autoptr(ClawtExchange) exchange =
		clawt_exchange_new(f->root, G_MAXINT64);
	Sweep sweep = { NULL, 0, 0, 0 };
	guint i;

	(void)data;

	make_deep(f->root, "neighbour", 3, 0);
	make_deep(f->root, "box", 1, 0);
	for (i = 0; i < 900; i++) {
		g_autofree gchar *name = g_strdup_printf("%s/box/%s/%u", f->root,
		                                         i < 100 ? "some" : "many",
		                                         i);

		g_assert_cmpint(g_mkdir_with_parents(name, 0700), ==, 0);
	}

	clawt_exchange_set_box_entries(1000);
	sweep.exchange = exchange;
	g_thread_join(g_thread_new("sweep", sweep_thread, &sweep));
	g_assert_cmpuint(sweep.removed, ==, 0);

	clawt_exchange_set_box_entries(500);
	g_thread_join(g_thread_new("sweep", sweep_thread, &sweep));
	clawt_exchange_set_box_entries(0);

	g_assert_false(there(f->root, "box/many"));
	g_assert_true(there(f->root, "box/some/0"));
	g_assert_true(there(f->root, "box/leaf"));
	g_assert_true(there(f->root, "neighbour/d/d/leaf"));
}

/* @count loose files, or directories of @each files, called @what-N. */
static void
fill(const gchar *box, const gchar *what, guint count, guint each)
{
	guint i;
	guint j;

	for (i = 0; i < count; i++) {
		g_autofree gchar *path = g_strdup_printf("%s/%s-%u", box, what, i);

		if (each == 0)
			g_assert_true(g_file_set_contents(path, "x", 1, NULL));
		else
			g_assert_cmpint(g_mkdir(path, 0700), ==, 0);
		for (j = 0; j < each; j++) {
			g_autofree gchar *in = g_strdup_printf("%s/%u", path, j);

			g_assert_true(g_file_set_contents(in, "x", 1, NULL));
		}
	}
}

/*
 * In shared/ nobody can tell whose a file is, so what one agent filled it
 * with goes, whatever its shape, and not the fuller or older thing of
 * another agent beside it.
 */
static void
test_a_flood_is_what_goes(Fixture *f, gconstpointer data)
{
	static const guint each[] = { 0, 3 };
	g_autofree gchar *box = g_build_filename(f->root, "shared", NULL);
	guint i;

	(void)data;

	for (i = 0; i < G_N_ELEMENTS(each); i++) {
		g_autoptr(ClawtExchange) exchange =
			clawt_exchange_new(f->root, G_MAXINT64);
		Sweep sweep = { NULL, 0, 0, 0 };
		guint k;

		g_assert_cmpint(g_mkdir(box, 0700), ==, 0);
		fill(box, "report", 1, 40);
		fill(box, "loose", 5, 0);
		/* a later time than the coarse clock gave those */
		g_usleep(20000);
		fill(box, "flood", each[i] == 0 ? 2000 : 500, each[i]);

		clawt_exchange_set_box_entries(1000);
		sweep.exchange = exchange;
		g_thread_join(g_thread_new("sweep", sweep_thread, &sweep));
		clawt_exchange_set_box_entries(0);

		g_assert_cmpuint(sweep.removed, >, 0);
		g_assert_true(there(box, "report-0/39"));
		for (k = 0; k < 5; k++) {
			g_autofree gchar *name = g_strdup_printf("loose-%u", k);

			g_assert_true(there(box, name));
		}
		clawt_test_remove_tree(box);
	}
}

static void
test_measured_and_removed(Fixture *f, gconstpointer data)
{
	const gint64 then = 1000000000;
	g_autofree gchar *tree = g_build_filename(f->root, "tree", NULL);
	g_autofree gchar *kept = g_build_filename(f->root, "kept", NULL);
	g_autoptr(GError) error = NULL;
	guint removed = 0;
	guint skipped = 0;
	gint dir;

	(void)data;

	/* What was not looked at is said. */
	make_deep(f->root, "tree", LEVELS, then);
	(void)clawt_disk_usage(tree, &skipped);
	g_assert_cmpuint(skipped, ==, 1);
	g_assert_cmpint(clawt_disk_newest_mtime(tree, 0), ==, then);

	/* As the sweep of a workspace's tmp removes it... */
	g_assert_true(clawt_disk_age_out(f->root, then + 1, NULL, &removed,
	                                 &skipped));
	g_assert_cmpuint(removed, ==, 1);
	g_assert_cmpuint(skipped, ==, 0);
	g_assert_false(there(f->root, "tree"));

	/* ...and as an agent's directories are. */
	make_deep(f->root, "kept", LEVELS, 0);
	dir = open(f->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	g_assert_cmpint(dir, >=, 0);
	g_assert_true(clawt_beneath_remove_at(dir, "kept", kept, &error));
	g_assert_no_error(error);
	close(dir);
	g_assert_false(there(f->root, "kept"));
}

/*
 * A directory that cannot be moved up is left for later and the rest goes,
 * and it is tried again for as long as something went.  What is left in
 * the end is an error, and goes the next time.
 */
static void
test_a_full_disk(Fixture *f, gconstpointer data)
{
	g_autofree gchar *tree = g_build_filename(f->root, "tree", NULL);
	g_autoptr(GError) error = NULL;
	guint i;
	gint dir;

	(void)data;

	dir = open(f->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	g_assert_cmpint(dir, >=, 0);

	/* Room once the shallow half is gone. */
	g_assert_cmpint(g_mkdir(tree, 0700), ==, 0);
	for (i = 0; i < 6; i++) {
		g_autofree gchar *name = g_strdup_printf("%u", i);

		make_deep(tree, name, i % 2 == 0 ? 200 : 3, 0);
	}
	g_atomic_int_set(&moves_refused, 3);
	g_assert_true(clawt_beneath_remove_at(dir, "tree", tree, &error));
	g_assert_no_error(error);
	g_assert_false(there(f->root, "tree"));

	/* Never any: the shallow half goes all the same. */
	g_assert_cmpint(g_mkdir(tree, 0700), ==, 0);
	for (i = 0; i < 6; i++) {
		g_autofree gchar *name = g_strdup_printf("%u", i);

		make_deep(tree, name, i % 2 == 0 ? 200 : 3, 0);
	}
	g_atomic_int_set(&moves_refused, G_MAXINT);
	g_assert_false(clawt_beneath_remove_at(dir, "tree", tree, &error));
	g_atomic_int_set(&moves_refused, 0);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE);
	g_clear_error(&error);
	for (i = 0; i < 6; i++) {
		g_autofree gchar *name = g_strdup_printf("%u", i);

		g_assert_true(there(tree, name) == (i % 2 == 0));
	}

	g_assert_true(clawt_beneath_remove_at(dir, "tree", tree, &error));
	g_assert_no_error(error);
	close(dir);
}

/*
 * A link below where the removal turns round is removed as the link it
 * is, and a tree wide as well as deep goes too.
 */
static void
test_wide_deep_and_linked(Fixture *f, gconstpointer data)
{
	g_autofree gchar *outside = g_build_filename(f->dir, "outside", NULL);
	g_autofree gchar *tree = g_build_filename(f->root, "tree", NULL);
	g_autoptr(GError) error = NULL;
	guint i;

	(void)data;

	g_assert_cmpint(g_mkdir(outside, 0700), ==, 0);
	make_deep(outside, "keep", 2, 0);
	g_assert_cmpint(g_mkdir(tree, 0700), ==, 0);
	for (i = 0; i < 20; i++) {
		g_autofree gchar *name = g_strdup_printf("arm%u", i);
		gint fd;
		guint level;

		make_deep(tree, name, 200, 0);
		fd = open(tree, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		for (level = 0; level < 200; level++) {
			gint next = openat(fd, level == 0 ? name : "d",
			                   O_RDONLY | O_DIRECTORY | O_CLOEXEC);

			g_assert_cmpint(next, >=, 0);
			close(fd);
			fd = next;
			if (level % 50 == 49)
				g_assert_cmpint(symlinkat(outside, fd, "away"), ==, 0);
		}
		close(fd);
	}

	g_assert_true(clawt_remove_tree(tree, f->root, &error));
	g_assert_no_error(error);
	g_assert_false(there(f->root, "tree"));
	g_assert_true(there(outside, "keep/d/leaf"));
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
	ADD("only-directories", test_only_directories);
	ADD("too-many-entries", test_too_many_entries);
	ADD("swept-in-linear-time", test_swept_in_linear_time);
	ADD("removed-in-linear-time", test_removed_in_linear_time);
	ADD("a-full-disk", test_a_full_disk);
	ADD("a-flood-is-what-goes", test_a_flood_is_what_goes);
	ADD("wide-deep-and-linked", test_wide_deep_and_linked);
	ADD("measured-and-removed", test_measured_and_removed);
	ADD("a-removal-that-cannot", test_a_removal_that_cannot);
	ADD("a-copy-is-refused", test_a_copy_is_refused);
#undef ADD

	return g_test_run();
}
