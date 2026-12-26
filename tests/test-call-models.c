/*
 * test-call-models.c - Fetching a speech model, without a network
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include <clawtilla.h>
#include <string.h>

#include "clawt-test-util.h"

typedef struct {
	gchar          *dir;
	gchar          *models;
	gchar          *contents;   /* an archive of the model "tiny" */
	gsize           length;
	gchar          *sum;
	ClawtCallModel  model;
} Fixture;

static void
setup(Fixture *f, gconstpointer data)
{
	const gchar *named = data != NULL ? data : "tiny";
	g_autofree gchar *made = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *archive = NULL;
	gchar *argv[] = { "tar", "-cf", NULL, "-C", NULL, (gchar *)named, NULL };
	gint status = -1;

	f->dir = g_dir_make_tmp("clawt-models-XXXXXX", NULL);
	f->models = g_build_filename(f->dir, "models", NULL);
	made = g_build_filename(f->dir, named, NULL);
	file = g_build_filename(made, "tokens.txt", NULL);
	archive = g_build_filename(f->dir, "a.tar", NULL);
	g_assert_cmpint(g_mkdir_with_parents(made, 0700), ==, 0);
	g_assert_true(g_file_set_contents(file, "a b c", -1, NULL));
	argv[2] = archive;
	argv[4] = f->dir;
	g_assert_true(g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL,
	                           NULL, NULL, NULL, &status, NULL));
	g_assert_cmpint(status, ==, 0);
	g_assert_true(g_file_get_contents(archive, &f->contents, &f->length,
	                                  NULL));
	f->sum = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
		(const guchar *)f->contents, f->length);
	f->model.name = "tiny";
	f->model.sha256 = f->sum;
	f->model.size = f->length;
}

static void
teardown(Fixture *f, gconstpointer data)
{
	(void)data;
	clawt_test_remove_tree(f->dir);
	g_free(f->dir);
	g_free(f->models);
	g_free(f->contents);
	g_free(f->sum);
}

static gboolean
save(Fixture *f, const void *bytes, gsize length, GError **error)
{
	g_autoptr(GInputStream) stream = g_memory_input_stream_new_from_data(
		bytes, (gssize)length, NULL);

	return clawt_call_model_save(&f->model, stream, f->models, NULL, NULL,
	                             NULL, error);
}

/* Not there, and nothing lying about. */
static void
assert_nothing(Fixture *f)
{
	g_autoptr(GDir) dir = g_dir_open(f->models, 0, NULL);

	g_assert_nonnull(dir);
	g_assert_null(g_dir_read_name(dir));
	g_assert_false(clawt_call_model_is_there(&f->model, f->models));
}

static void
test_good(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *file = g_build_filename(f->models, "tiny",
	                                          "tokens.txt", NULL);

	(void)data;
	g_assert_true(save(f, f->contents, f->length, &error));
	g_assert_no_error(error);
	g_assert_true(clawt_call_model_is_there(&f->model, f->models));
	g_assert_true(g_file_test(file, G_FILE_TEST_IS_REGULAR));
}

/* One bit different, one byte short, one byte long: none is unpacked. */
static void
test_bad(Fixture *f, gconstpointer data)
{
	g_autofree gchar *other = g_malloc0(f->length + 1);
	g_autoptr(GError) error = NULL;

	(void)data;
	memcpy(other, f->contents, f->length);
	other[f->length / 2] ^= 1;
	g_assert_false(save(f, other, f->length, &error));
	g_assert_nonnull(strstr(error->message, "checksum"));
	assert_nothing(f);
	g_clear_error(&error);
	g_assert_false(save(f, f->contents, f->length - 1, &error));
	g_assert_nonnull(strstr(error->message, "stopped after"));
	assert_nothing(f);
	g_clear_error(&error);
	other[f->length / 2] ^= 1;
	g_assert_false(save(f, other, f->length + 1, &error));
	g_assert_nonnull(error);
	assert_nothing(f);
}

static void
test_other_name(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;

	(void)data;
	g_assert_false(save(f, f->contents, f->length, &error));
	g_assert_nonnull(strstr(error->message, "holds no tiny"));
	assert_nothing(f);
}

/* What is offered can be fetched, checked, and named in the config. */
static void
test_table(void)
{
	guint hears = 0;
	guint i;

	for (i = 0; i < clawt_call_model_count(); i++) {
		const ClawtCallModel *model = clawt_call_model_nth(i);

		g_assert_true(g_str_has_prefix(model->uri, "https://"));
		g_assert_nonnull(strstr(model->uri, model->name));
		g_assert_cmpuint(strlen(model->sha256), ==, 64);
		g_assert_cmpuint(model->size, >, 1000000);
		g_assert_null(strchr(model->name, '/'));
		g_assert_true(clawt_call_model_find(model->name) == model);
		hears += model->hears ? 1 : 0;
	}
	g_assert_cmpuint(hears, >, 0);
	g_assert_cmpuint(hears, <, i);
	g_assert_null(clawt_call_model_nth(i));
	g_assert_null(clawt_call_model_find("nothing"));
}

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add("/call-models/good", Fixture, NULL, setup, test_good, teardown);
	g_test_add("/call-models/bad", Fixture, NULL, setup, test_bad, teardown);
	g_test_add("/call-models/other-name", Fixture, "other", setup,
	           test_other_name, teardown);
	g_test_add_func("/call-models/table", test_table);
	return g_test_run();
}
