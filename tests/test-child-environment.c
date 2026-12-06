/*
 * test-child-environment.c - The environment every child of the daemon gets
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #220: a routine told to run `clawtilla ...` found it only when
 * the daemon's own PATH happened to hold the install directory -- not
 * under a systemd user unit with PREFIX=~/.local.  The daemon now names
 * its own bin directory once (clawt_set_own_bindir()), and
 * clawt_build_child_environment() puts it first on every child's PATH,
 * the agent's own env: PATH included, without duplicating it, and names
 * its clawtilla in CLAWTILLA_BIN.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"

/* The value of @name in @environment, or NULL. */
static const gchar *
env_value(
	GStrv        environment,
	const gchar *name
){
	gsize length = strlen(name);
	guint i;

	for (i = 0; environment != NULL && environment[i] != NULL; i++)
		if (strncmp(environment[i], name, length) == 0 &&
		    environment[i][length] == '=')
			return environment[i] + length + 1;

	return NULL;
}

/* A bin directory holding an executable clawtilla, as an install has. */
static gchar *
make_bindir(
	gchar **out_root
){
	g_autofree gchar *root = g_dir_make_tmp("clawt-bindir-XXXXXX", NULL);
	gchar *bindir = g_build_filename(root, "bin", NULL);
	g_autofree gchar *cli = g_build_filename(bindir, "clawtilla", NULL);

	g_assert_cmpint(g_mkdir_with_parents(bindir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(cli, "#!/bin/sh\nexit 0\n", -1, NULL));
	g_assert_cmpint(g_chmod(cli, 0755), ==, 0);
	*out_root = g_steal_pointer(&root);

	return bindir;
}

static void
test_bindir_goes_first(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *bindir = make_bindir(&root);
	g_autofree gchar *old_path = g_strdup(g_getenv("PATH"));
	g_autofree gchar *expected = NULL;
	g_autofree gchar *cli = g_build_filename(bindir, "clawtilla", NULL);
	g_auto(GStrv) environment = NULL;

	g_setenv("PATH", "/usr/bin", TRUE);
	clawt_set_own_bindir(bindir);

	environment = clawt_build_child_environment(NULL);
	expected = g_strconcat(bindir, ":/usr/bin", NULL);
	g_assert_cmpstr(env_value(environment, "PATH"), ==, expected);
	g_assert_cmpstr(env_value(environment, "CLAWTILLA_BIN"), ==, cli);
	g_assert_true(g_file_test(env_value(environment, "CLAWTILLA_BIN"),
	                          G_FILE_TEST_IS_EXECUTABLE));

	clawt_set_own_bindir(NULL);
	g_setenv("PATH", old_path, TRUE);
	clawt_test_remove_tree(root);
}

static void
test_bindir_is_not_duplicated(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *bindir = make_bindir(&root);
	g_autofree gchar *old_path = g_strdup(g_getenv("PATH"));
	g_autofree gchar *already = NULL;
	g_auto(GStrv) environment = NULL;

	already = g_strconcat("/usr/bin:", bindir, NULL);
	g_setenv("PATH", already, TRUE);
	clawt_set_own_bindir(bindir);

	environment = clawt_build_child_environment(NULL);
	g_assert_cmpstr(env_value(environment, "PATH"), ==, already);

	clawt_set_own_bindir(NULL);
	g_setenv("PATH", old_path, TRUE);
	clawt_test_remove_tree(root);
}

/* An agent's env: PATH replaces the daemon's, and still gets it first. */
static void
test_an_agent_path_gets_it_too(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *bindir = make_bindir(&root);
	g_autofree gchar *expected = NULL;
	g_autoptr(GHashTable) extra = g_hash_table_new(g_str_hash, g_str_equal);
	g_auto(GStrv) environment = NULL;
	guint i;
	guint paths = 0;

	clawt_set_own_bindir(bindir);
	g_hash_table_insert(extra, (gpointer)"PATH", (gpointer)"/opt/tools/bin");

	environment = clawt_build_child_environment(extra);
	expected = g_strconcat(bindir, ":/opt/tools/bin", NULL);
	g_assert_cmpstr(env_value(environment, "PATH"), ==, expected);

	for (i = 0; environment[i] != NULL; i++)
		if (g_str_has_prefix(environment[i], "PATH="))
			paths++;
	g_assert_cmpuint(paths, ==, 1);

	clawt_set_own_bindir(NULL);
	clawt_test_remove_tree(root);
}

/* With nothing set, nothing changes: the PATH is the daemon's own. */
static void
test_unset_changes_nothing(void)
{
	g_autofree gchar *old_path = g_strdup(g_getenv("PATH"));
	g_auto(GStrv) environment = NULL;

	g_setenv("PATH", "/usr/bin", TRUE);
	clawt_set_own_bindir(NULL);

	environment = clawt_build_child_environment(NULL);
	g_assert_cmpstr(env_value(environment, "PATH"), ==, "/usr/bin");
	g_assert_null(env_value(environment, "CLAWTILLA_BIN"));

	g_setenv("PATH", old_path, TRUE);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/child-environment/bindir-goes-first",
	                test_bindir_goes_first);
	g_test_add_func("/child-environment/bindir-is-not-duplicated",
	                test_bindir_is_not_duplicated);
	g_test_add_func("/child-environment/an-agent-path-gets-it-too",
	                test_an_agent_path_gets_it_too);
	g_test_add_func("/child-environment/unset-changes-nothing",
	                test_unset_changes_nothing);

	return g_test_run();
}
