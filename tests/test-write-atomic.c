/*
 * test-write-atomic.c - clawt_write_file_atomic() with writers that share a pid
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The temporary used to be named "<path>.tmp-<pid>".  The daemon and its
 * worker threads share one pid, so a Matrix sign-in storing a token on a
 * worker and the refresh worker renewing it wrote through the same
 * temporary: one writer's rename took the other's half-written file, or
 * found nothing left to rename (VENTURE #477, review item j).  Threads in
 * one process are exactly that situation, so this test is a handful of
 * threads writing one path at once.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define WRITERS          (8)
#define WRITES_EACH      (200)
#define CONTENT_BYTES    (4096)

typedef struct {
	const gchar *path;
	gchar       *contents;   /* CONTENT_BYTES of one letter per writer */
	gint         failures;
	gchar       *first_error;
} Writer;

/* Writes the one path over and over, counting every refusal. */
static gpointer
writer_thread(gpointer data)
{
	Writer *writer = data;
	guint i;

	for (i = 0; i < WRITES_EACH; i++) {
		g_autoptr(GError) error = NULL;

		if (!clawt_write_file_atomic(writer->path, writer->contents,
		                             CONTENT_BYTES, 0600, FALSE, &error)) {
			writer->failures++;

			if (writer->first_error == NULL)
				writer->first_error = g_strdup(error != NULL
				                               ? error->message
				                               : "(no message)");
		}
	}

	return NULL;
}

/*
 * Every write succeeds, the file ends whole -- one writer's bytes, not a
 * mix -- with the mode asked for, and no temporary is left beside it.
 */
static void
test_writers_in_one_process_do_not_collide(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	Writer writers[WRITERS];
	GThread *threads[WRITERS];
	GDir *listing;
	const gchar *name;
	struct stat st;
	gsize length = 0;
	guint i;
	guint entries = 0;

	dir = g_dir_make_tmp("clawt-write-atomic-XXXXXX", &error);
	g_assert_no_error(error);
	path = g_build_filename(dir, "token", NULL);

	for (i = 0; i < WRITERS; i++) {
		writers[i].path = path;
		writers[i].contents = g_malloc(CONTENT_BYTES);
		memset(writers[i].contents, 'a' + (gint)i, CONTENT_BYTES);
		writers[i].failures = 0;
		writers[i].first_error = NULL;
	}

	for (i = 0; i < WRITERS; i++)
		threads[i] = g_thread_new("writer", writer_thread, &writers[i]);

	for (i = 0; i < WRITERS; i++)
		g_thread_join(threads[i]);

	for (i = 0; i < WRITERS; i++) {
		if (writers[i].failures != 0)
			g_test_message("writer %u: %d failures, first: %s", i,
			               writers[i].failures, writers[i].first_error);

		g_assert_cmpint(writers[i].failures, ==, 0);
	}

	/* Whole: CONTENT_BYTES, all one letter. */
	g_assert_true(g_file_get_contents(path, &text, &length, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(length, ==, CONTENT_BYTES);

	for (i = 1; i < CONTENT_BYTES; i++)
		g_assert_cmpint(text[i], ==, text[0]);

	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0600);

	/* Only the file itself: every temporary was renamed or removed. */
	listing = g_dir_open(dir, 0, &error);
	g_assert_no_error(error);

	while ((name = g_dir_read_name(listing)) != NULL) {
		g_test_message("left in the directory: %s", name);
		entries++;
	}

	g_dir_close(listing);
	g_assert_cmpuint(entries, ==, 1);

	for (i = 0; i < WRITERS; i++) {
		g_free(writers[i].contents);
		g_free(writers[i].first_error);
	}

	clawt_test_remove_tree(dir);
}

/*
 * The contract other callers rely on: the mode is set, a backup keeps the
 * previous contents, and an empty write is an empty file.
 */
static void
test_the_contract_is_kept(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *backup = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	struct stat st;
	gsize length = 0;

	dir = g_dir_make_tmp("clawt-write-atomic-XXXXXX", &error);
	g_assert_no_error(error);
	path = g_build_filename(dir, "config.yaml", NULL);
	backup = g_strdup_printf("%s.bak", path);

	g_assert_true(clawt_write_file_atomic(path, "one", -1, 0640, FALSE,
	                                      &error));
	g_assert_no_error(error);
	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0640);

	g_assert_true(clawt_write_file_atomic(path, "two", -1, 0600, TRUE,
	                                      &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(path, &text, NULL, &error));
	g_assert_cmpstr(text, ==, "two");
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(backup, &text, NULL, &error));
	g_assert_cmpstr(text, ==, "one");
	g_clear_pointer(&text, g_free);
	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0600);

	g_assert_true(clawt_write_file_atomic(path, "", 0, 0600, FALSE, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(path, &text, &length, &error));
	g_assert_cmpuint(length, ==, 0);

	clawt_test_remove_tree(dir);
}

/*
 * The backup is a copy: the file being replaced keeps its name until the
 * new one takes it, so there is no moment with no file.  Moved aside, the
 * old file's own inode is what the backup would be.
 */
static void
test_the_backup_is_a_copy(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-write-atomic-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
	g_autofree gchar *backup = g_strconcat(path, ".bak", NULL);
	g_autofree gchar *held = g_build_filename(dir, "held", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	struct stat before;
	struct stat kept;

	g_assert_true(clawt_write_file_atomic(path, "one", -1, 0640, FALSE,
	                                      &error));
	g_assert_no_error(error);
	/* a second name, so the inode cannot be used again */
	g_assert_cmpint(link(path, held), ==, 0);
	g_assert_cmpint(g_stat(path, &before), ==, 0);

	g_assert_true(clawt_write_file_atomic(path, "two", -1, 0600, TRUE,
	                                      &error));
	g_assert_no_error(error);
	g_assert_cmpint(g_stat(backup, &kept), ==, 0);
	g_assert_cmpuint(kept.st_ino, !=, before.st_ino);
	g_assert_cmpuint(kept.st_mode & 0777, ==, 0640);
	g_assert_true(g_file_get_contents(backup, &text, NULL, &error));
	g_assert_cmpstr(text, ==, "one");

	clawt_test_remove_tree(dir);
}

/*
 * A name in a tree is a name, whatever it spells: a directory called
 * `$HOME` inside a tree being removed is that directory, not the home.
 */
static void
test_remove_tree_takes_names_literally(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-write-atomic-XXXXXX", NULL);
	g_autofree gchar *home = g_build_filename(dir, "home", NULL);
	g_autofree gchar *keep = g_build_filename(home, "keep", NULL);
	g_autofree gchar *tree = g_build_filename(dir, "tree", NULL);
	g_autofree gchar *odd = g_build_filename(tree, "$HOME", "sub", NULL);
	g_autofree gchar *file = g_build_filename(odd, "f", NULL);
	g_autofree gchar *tilde = g_build_filename(tree, "~", NULL);
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(g_mkdir_with_parents(home, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(odd, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(tilde, 0700), ==, 0);
	g_assert_true(g_file_set_contents(keep, "x", -1, NULL));
	g_assert_true(g_file_set_contents(file, "x", -1, NULL));

	g_assert_true(clawt_remove_tree(tree, dir, &error));
	g_assert_no_error(error);
	g_assert_false(g_file_test(tree, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(keep, G_FILE_TEST_EXISTS));

	clawt_test_remove_tree(dir);
}

/* What a name, and what a paragraph, may hold. */
static void
test_text_checks(void)
{
	static const gchar *const never[] = {
		"a\x1b[31mb", "a\x01", "a\x7f", "a\xc2\x85" "b", "a\xc2\x9b",
		"a\xe2\x80\xa8" "b", "a\xe2\x80\xa9" "b", "a\rb", "a\xff", NULL
	};
	static const gchar *const lines[] = { "a\nb", "a\r\nb", "a\tb", NULL };
	guint i;

	for (i = 0; never[i] != NULL; i++) {
		g_autoptr(GError) line = NULL;
		g_autoptr(GError) prose = NULL;

		g_assert_false(clawt_check_line("the name", never[i], &line));
		g_assert_error(line, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
		g_assert_nonnull(strstr(line->message, "the name"));
		g_assert_false(clawt_check_prose("the text", never[i], &prose));
		g_assert_error(prose, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	}

	for (i = 0; lines[i] != NULL; i++) {
		g_assert_false(clawt_check_line("the name", lines[i], NULL));
		g_assert_true(clawt_check_prose("the text", lines[i], NULL));
	}

	g_assert_true(clawt_check_line("the name", "Caf\xc3\xa9: \"R&D\" #1",
	                               NULL));
	g_assert_true(clawt_check_line("the name", "", NULL));
	g_assert_true(clawt_check_line("the name", NULL, NULL));
	g_assert_true(clawt_check_prose("the text", NULL, NULL));
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/write-atomic/writers-in-one-process",
	                test_writers_in_one_process_do_not_collide);
	g_test_add_func("/write-atomic/contract",
	                test_the_contract_is_kept);

	g_test_add_func("/write-atomic/the-backup-is-a-copy",
	                test_the_backup_is_a_copy);
	g_test_add_func("/write-atomic/remove-tree-takes-names-literally",
	                test_remove_tree_takes_names_literally);
	g_test_add_func("/write-atomic/text-checks", test_text_checks);

	return g_test_run();
}
