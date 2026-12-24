/*
 * test-point-settings.c - Point and Chat's settings and its privacy gate
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * point.yaml (src/point/clawt-point-settings.c): every key of the table
 * read and written through the one text path, defaults that are the
 * table's, a file that survives the round trip, a file with mistakes
 * that keeps the rest and says what it ignored, refusals that change
 * nothing, the 0600 file, and the deny list that is asked before any
 * capture -- regular expressions, case, the title as well as the app,
 * and a pattern that does not compile still denying what it names.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>

#include "clawt-test-util.h"

/* ── The table ──────────────────────────────────────────────────── */

/* Every key the table lists has a value, reads back what it was given,
   and the defaults are the table's own text. */
static void
test_every_key_round_trips(
	void
){
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	guint i;

	g_assert_cmpuint(clawt_point_setting_count(), >=, 6);
	g_assert_null(clawt_point_setting_nth(clawt_point_setting_count()));
	for (i = 0; i < clawt_point_setting_count(); i++) {
		const ClawtPointSettingInfo *info = clawt_point_setting_nth(i);
		g_autofree gchar *text = clawt_point_settings_get_text(s, info->key);
		g_autoptr(GError) error = NULL;
		g_autofree gchar *again = NULL;

		g_assert_nonnull(info->title);
		g_assert_nonnull(info->doc);
		g_assert_true(clawt_point_setting_lookup(info->key) == info);
		g_assert_cmpstr(text, ==, info->default_text);
		g_assert_true(clawt_point_settings_set_text(s, info->key, text,
		                                            &error));
		g_assert_no_error(error);
		again = clawt_point_settings_get_text(s, info->key);
		g_assert_cmpstr(again, ==, text);
		if (info->type == CLAWT_POINT_SETTING_CHOICE)
			g_assert_nonnull(info->choices);
	}
	g_assert_null(clawt_point_setting_lookup("no_such_key"));
}

static void
test_defaults(
	void
){
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	gint w = 0;
	gint h = 0;

	g_assert_true(clawt_point_settings_get_send_image(s));
	g_assert_null(clawt_point_settings_get_work_preamble(s));
	clawt_point_settings_get_crop(s, &w, &h);
	g_assert_cmpint(w, ==, 900);
	g_assert_cmpint(h, ==, 420);
	g_assert_cmpint(clawt_point_settings_get_backend(s), ==,
	                CLAWT_POINT_BACKEND_NONE);
	g_assert_true(g_strv_contains(clawt_point_settings_get_deny_apps(s),
	                              "keepass"));
	g_assert_cmpuint(clawt_point_settings_get_problems(s)->len, ==, 0);
}

/* Each kind of bad value is refused, and the key keeps what it had. */
static void
test_set_text_refuses_and_keeps(
	void
){
	static const struct {
		const gchar *key;
		const gchar *text;
	} bad[] = {
		{ "send_image", "maybe" },
		{ "send_image", "" },
		{ "crop_width", "63" },
		{ "crop_width", "4097" },
		{ "crop_width", "9x" },
		{ "crop_height", "" },
		{ "backend", "x11" },
		{ "nope", "1" },
	};
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++) {
		g_autoptr(GError) error = NULL;
		g_autofree gchar *before = clawt_point_settings_get_text(s, bad[i].key);
		g_autofree gchar *after = NULL;

		g_assert_false(clawt_point_settings_set_text(s, bad[i].key,
		                                             bad[i].text, &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
		after = clawt_point_settings_get_text(s, bad[i].key);
		g_assert_cmpstr(after, ==, before);
	}

	/* a flag takes the words every flag does (VENTURE #1020) */
	g_assert_true(clawt_point_settings_set_text(s, "send_image", "off",
	                                            NULL));
	g_assert_false(clawt_point_settings_get_send_image(s));
	g_assert_true(clawt_point_settings_set_text(s, "send_image", "yes",
	                                            NULL));
	g_assert_true(clawt_point_settings_get_send_image(s));

	/* and the good ones are taken, case-insensitively where it reads so */
	g_assert_true(clawt_point_settings_set_text(s, "send_image", "FALSE",
	                                            NULL));
	g_assert_false(clawt_point_settings_get_send_image(s));
	g_assert_true(clawt_point_settings_set_text(s, "backend", "Portal",
	                                            NULL));
	g_assert_cmpint(clawt_point_settings_get_backend(s), ==,
	                CLAWT_POINT_BACKEND_PORTAL);
	g_assert_true(clawt_point_settings_set_text(s, "backend", "pick", NULL));
	g_assert_cmpint(clawt_point_settings_get_backend(s), ==,
	                CLAWT_POINT_BACKEND_PICK);
	g_assert_true(clawt_point_settings_set_text(s, "backend", "gowl", NULL));
	g_assert_cmpint(clawt_point_settings_get_backend(s), ==,
	                CLAWT_POINT_BACKEND_GOWL);
	g_assert_true(clawt_point_settings_set_text(s, "work_preamble",
	                                            "  Just file it.  ", NULL));
	g_assert_cmpstr(clawt_point_settings_get_work_preamble(s), ==,
	                "Just file it.");
	g_assert_true(clawt_point_settings_set_text(s, "work_preamble", " ",
	                                            NULL));
	g_assert_null(clawt_point_settings_get_work_preamble(s));
	g_assert_true(clawt_point_settings_set_text(s, "deny_apps",
	                                            " a , ,b,", NULL));
	g_assert_cmpuint(g_strv_length((gchar **)
	                 clawt_point_settings_get_deny_apps(s)), ==, 2);
}

/* ── The file ───────────────────────────────────────────────────── */

static void
test_file_round_trip(
	void
){
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	g_autoptr(ClawtPointSettings) back = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	guint i;

	g_assert_true(clawt_point_settings_set_text(s, "send_image", "false",
	                                            NULL));
	g_assert_true(clawt_point_settings_set_text(s, "work_preamble",
	    "Log it.\n\"Do not\" start it.\t\\done", NULL));
	g_assert_true(clawt_point_settings_set_text(s, "deny_apps",
	    "org\\.keepassxc\\..*,my \"vault\"", NULL));
	g_assert_true(clawt_point_settings_set_text(s, "crop_width", "1200",
	                                            NULL));
	g_assert_true(clawt_point_settings_set_text(s, "backend", "portal",
	                                            NULL));

	text = clawt_point_settings_to_data(s);
	g_assert_true(g_str_has_prefix(text, "# clawtilla Point and Chat"));
	back = clawt_point_settings_parse(text, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(clawt_point_settings_get_problems(back)->len, ==, 0);
	for (i = 0; i < clawt_point_setting_count(); i++) {
		const gchar *key = clawt_point_setting_nth(i)->key;
		g_autofree gchar *a = clawt_point_settings_get_text(s, key);
		g_autofree gchar *b = clawt_point_settings_get_text(back, key);

		g_assert_cmpstr(a, ==, b);
	}

	/* An empty deny list is written as one, not as nothing */
	g_assert_true(clawt_point_settings_set_text(s, "deny_apps", "", NULL));
	g_clear_pointer(&text, g_free);
	text = clawt_point_settings_to_data(s);
	g_assert_nonnull(strstr(text, "deny_apps: []\n"));
}

/* One mistake costs one key, and is reported; the rest is kept. */
static void
test_file_mistakes_are_reported(
	void
){
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_parse(
		"send_image: false\n"
		"crop_width: 12\n"
		"crop_height: 500\n"
		"backend: [gowl]\n"
		"colour: blue\n"
		"deny_apps:\n  - one\n  - \"two,three\"\n", &error);
	GPtrArray *problems;
	gint w = 0;
	gint h = 0;
	guint i;
	gboolean said[4] = { FALSE, FALSE, FALSE, FALSE };

	g_assert_no_error(error);
	g_assert_false(clawt_point_settings_get_send_image(s));
	clawt_point_settings_get_crop(s, &w, &h);
	g_assert_cmpint(w, ==, 900);   /* out of range: default */
	g_assert_cmpint(h, ==, 500);   /* kept */
	g_assert_cmpint(clawt_point_settings_get_backend(s), ==,
	                CLAWT_POINT_BACKEND_NONE);
	g_assert_true(g_strv_contains(clawt_point_settings_get_deny_apps(s),
	                              "keepass"));

	problems = clawt_point_settings_get_problems(s);
	g_assert_cmpuint(problems->len, ==, 4);
	for (i = 0; i < problems->len; i++) {
		const gchar *p = g_ptr_array_index(problems, i);

		said[0] |= strstr(p, "crop_width") != NULL;
		said[1] |= strstr(p, "backend") != NULL;
		said[2] |= strstr(p, "'colour'") != NULL;
		said[3] |= strstr(p, "deny_apps") != NULL;
	}
	g_assert_true(said[0] && said[1] && said[2] && said[3]);

	/* A copy carries its problems */
	{
		g_autoptr(ClawtPointSettings) copy = clawt_point_settings_copy(s);

		g_assert_cmpuint(clawt_point_settings_get_problems(copy)->len, ==, 4);
	}
}

static void
test_file_not_yaml_or_not_a_mapping(
	void
){
	g_autoptr(GError) error = NULL;
	ClawtPointSettings *s;

	s = clawt_point_settings_parse("- a\n- b\n", &error);
	g_assert_null(s);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	s = clawt_point_settings_parse("a: [unclosed\n", &error);
	g_assert_null(s);
	g_assert_nonnull(error);
	g_clear_error(&error);

	/* Empty is every default */
	s = clawt_point_settings_parse("", &error);
	g_assert_no_error(error);
	g_assert_true(clawt_point_settings_get_send_image(s));
	clawt_point_settings_free(s);
}

/* Saved 0600 into a directory made for it, and read back; a missing
   file is every default. */
static void
test_save_and_load(
	void
){
	g_autofree gchar *dir = g_dir_make_tmp("clawt-point-settings-XXXXXX",
	                                       NULL);
	g_autofree gchar *path = g_build_filename(dir, "sub", "point.yaml", NULL);
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	g_autoptr(ClawtPointSettings) missing = NULL;
	g_autoptr(ClawtPointSettings) back = NULL;
	g_autoptr(GError) error = NULL;
	GStatBuf st;

	missing = clawt_point_settings_load(path, &error);
	g_assert_no_error(error);
	g_assert_true(clawt_point_settings_get_send_image(missing));

	g_assert_true(clawt_point_settings_set_text(s, "send_image", "false",
	                                            NULL));
	g_assert_true(clawt_point_settings_save(s, path, &error));
	g_assert_no_error(error);
	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);

	back = clawt_point_settings_load(path, &error);
	g_assert_no_error(error);
	g_assert_false(clawt_point_settings_get_send_image(back));

	clawt_test_remove_tree(dir);
}

static void
on_key_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	guint *left = user_data;
	g_autoptr(GError) error = NULL;

	(void)source;
	clawt_point_settings_set_key_finish(result, &error);
	g_assert_no_error(error);
	(*left)--;
}

static void
on_key_refused(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)source;
	g_assert_false(clawt_point_settings_set_key_finish(result, user_data));
}

/*
 * One key changed is one key written: what another client put in the file
 * meanwhile stays, the last of several changes to a key wins, and a file
 * that cannot be read is refused rather than replaced by the defaults.
 */
static void
test_set_key_leaves_the_rest(
	void
){
	g_autofree gchar *dir = g_dir_make_tmp("clawt-point-settings-XXXXXX",
	                                       NULL);
	g_autofree gchar *path = g_build_filename(dir, "point.yaml", NULL);
	g_autofree gchar *left_alone = NULL;
	g_autoptr(ClawtPointSettings) other = clawt_point_settings_new();
	g_autoptr(ClawtPointSettings) back = NULL;
	g_autoptr(GError) error = NULL;
	guint left = 0;
	guint i;

	g_assert_true(clawt_point_settings_set_text(other, "work_preamble",
	                                            "ours", NULL));
	g_assert_true(clawt_point_settings_save(other, path, &error));
	g_assert_no_error(error);

	for (i = 0; i < 21; i++) {
		left++;
		clawt_point_settings_set_key_async(path, "send_image",
		                                   i % 2 == 0 ? "false" : "true",
		                                   NULL, on_key_written, &left);
	}

	while (left > 0)
		g_main_context_iteration(NULL, TRUE);

	back = clawt_point_settings_load(path, &error);
	g_assert_no_error(error);
	g_assert_false(clawt_point_settings_get_send_image(back));
	g_assert_cmpstr(clawt_point_settings_get_work_preamble(back), ==, "ours");

	g_assert_true(g_file_set_contents(path, "- not\n- a mapping\n", -1,
	                                  NULL));
	clawt_point_settings_set_key_async(path, "send_image", "false", NULL,
	                                   on_key_refused, &error);

	while (error == NULL)
		g_main_context_iteration(NULL, TRUE);

	g_assert_true(g_file_get_contents(path, &left_alone, NULL, NULL));
	g_assert_cmpstr(left_alone, ==, "- not\n- a mapping\n");

	clawt_test_remove_tree(dir);
}

/* The default path is the client's config directory, never the fleet's. */
static void
test_default_path(
	void
){
	g_autofree gchar *path = clawt_point_settings_default_path();
	g_autofree gchar *want = g_build_filename(g_get_user_config_dir(),
	                                          "clawtilla", "point.yaml",
	                                          NULL);

	g_assert_cmpstr(path, ==, want);
}

/* ── The privacy gate ───────────────────────────────────────────── */

static void
test_denies(
	void
){
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	gchar *hit;

	/* The defaults: a password manager by app id, by title, any case */
	hit = clawt_point_settings_denies(s, "org.keepassxc.KeePassXC", NULL);
	g_assert_cmpstr(hit, ==, "keepass");
	g_free(hit);
	hit = clawt_point_settings_denies(s, "firefox",
	                                  "Bitwarden — Mozilla Firefox");
	g_assert_cmpstr(hit, ==, "bitwarden");
	g_free(hit);
	hit = clawt_point_settings_denies(s, "org.gnome.World.Secrets", "");
	g_assert_nonnull(hit);
	g_free(hit);
	hit = clawt_point_settings_denies(s, "org.gnome.Nautilus", "Downloads");
	g_assert_null(hit);
	hit = clawt_point_settings_denies(s, NULL, NULL);
	g_assert_null(hit);

	/* A regular expression is one; a broken one still denies its text */
	g_assert_true(clawt_point_settings_set_text(s, "deny_apps",
	    "^org\\.example\\.vault$,secret(s,", NULL));
	hit = clawt_point_settings_denies(s, "org.example.vault", NULL);
	g_assert_nonnull(hit);
	g_free(hit);
	hit = clawt_point_settings_denies(s, "org.example.vaults", NULL);
	g_assert_null(hit);
	hit = clawt_point_settings_denies(s, "x", "My SECRET(S folder");
	g_assert_cmpstr(hit, ==, "secret(s");
	g_free(hit);

	/* An empty list denies nothing */
	g_assert_true(clawt_point_settings_set_text(s, "deny_apps", "", NULL));
	hit = clawt_point_settings_denies(s, "org.keepassxc.KeePassXC", NULL);
	g_assert_null(hit);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);

	g_test_add_func("/point-settings/every-key-round-trips",
	                test_every_key_round_trips);
	g_test_add_func("/point-settings/defaults", test_defaults);
	g_test_add_func("/point-settings/set-text-refuses-and-keeps",
	                test_set_text_refuses_and_keeps);
	g_test_add_func("/point-settings/file-round-trip", test_file_round_trip);
	g_test_add_func("/point-settings/file-mistakes-are-reported",
	                test_file_mistakes_are_reported);
	g_test_add_func("/point-settings/file-not-yaml-or-not-a-mapping",
	                test_file_not_yaml_or_not_a_mapping);
	g_test_add_func("/point-settings/save-and-load", test_save_and_load);
	g_test_add_func("/point-settings/set-key-leaves-the-rest",
	                test_set_key_leaves_the_rest);
	g_test_add_func("/point-settings/default-path", test_default_path);
	g_test_add_func("/point-settings/denies", test_denies);
	return g_test_run();
}
