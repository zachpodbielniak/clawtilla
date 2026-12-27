/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * test-container-seccomp.c - The filter an agent's container is made with
 *
 * VENTURE #1070.  Hermetic: a profile is text, and what podman is asked
 * for is a table.  That a real container is refused the calls is
 * tests/test-container-socket-integration.sh's to say.
 */

#include "clawt-test-util.h"

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <string.h>

static const gchar PROFILE[] =
	"{\"defaultAction\":\"SCMP_ACT_ERRNO\",\"defaultErrnoRet\":38,"
	"\"archMap\":[{\"architecture\":\"SCMP_ARCH_X86_64\"}],"
	"\"syscalls\":["
	"{\"names\":[\"read\",\"keyctl\",\"write\"],\"action\":\"SCMP_ACT_ALLOW\","
	"\"includes\":{\"caps\":[\"CAP_SYS_ADMIN\"]}},"
	"{\"names\":[\"add_key\",\"request_key\"],\"action\":\"SCMP_ACT_ALLOW\"},"
	"{\"names\":[\"openat\"],\"action\":\"SCMP_ACT_ALLOW\"}]}";

/* The three go, a rule of nothing else goes with them, the rest stays. */
static void
test_the_keyrings_are_left_out(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = clawt_container_seccomp_without_keys(PROFILE,
	                                                             &error);

	g_assert_no_error(error);
	g_assert_cmpstr(out, ==,
		"{\"defaultAction\":\"SCMP_ACT_ERRNO\",\"defaultErrnoRet\":38,"
		"\"archMap\":[{\"architecture\":\"SCMP_ARCH_X86_64\"}],"
		"\"syscalls\":["
		"{\"names\":[\"read\",\"write\"],\"action\":\"SCMP_ACT_ALLOW\","
		"\"includes\":{\"caps\":[\"CAP_SYS_ADMIN\"]}},"
		"{\"names\":[\"openat\"],\"action\":\"SCMP_ACT_ALLOW\"}]}");
}

/* A profile that allows by default would let through what is taken out. */
static void
test_what_is_no_such_profile(void)
{
	static const gchar *const wrong[] = {
		"", "not json", "[]", "{}", "{\"syscalls\":[]}",
		"{\"defaultAction\":\"SCMP_ACT_ERRNO\"}",
		"{\"defaultAction\":1,\"syscalls\":[]}",
		"{\"defaultAction\":\"SCMP_ACT_ALLOW\",\"syscalls\":[]}",
		"{\"defaultAction\":\"SCMP_ACT_LOG\",\"syscalls\":[]}"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(wrong); i++) {
		g_autoptr(GError) error = NULL;

		g_assert_null(clawt_container_seccomp_without_keys(wrong[i],
		                                                   &error));
		g_assert_nonnull(error);
	}
}

/* A profile somebody chose is theirs; one commented out is not a choice. */
static void
test_a_chosen_profile_stands(void)
{
	static const struct {
		const gchar *file;
		const gchar *text;
		gboolean     theirs;
	} cases[] = {
		{ "containers.conf", "[containers]\n#seccomp_profile = \"/x\"\n",
		  FALSE },
		{ "containers.conf", "[containers]\n  seccomp_profile = \"/x\"\n",
		  TRUE },
		{ "containers.conf.d/10.conf", "seccomp_profile=\"/x\"\n", TRUE },
		{ "containers.conf.d/10.conf.bak", "seccomp_profile=\"/x\"\n",
		  FALSE }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *dir = g_dir_make_tmp("clawt-seccomp-XXXXXX", NULL);
		g_autofree gchar *path = g_build_filename(dir, cases[i].file, NULL);
		g_autofree gchar *above = g_path_get_dirname(path);
		const gchar *const dirs[] = { "/nonexistent", dir, NULL };

		g_assert_false(clawt_container_seccomp_is_operators(dirs));
		g_assert_cmpint(g_mkdir_with_parents(above, 0700), ==, 0);
		g_assert_true(g_file_set_contents(path, cases[i].text, -1, NULL));
		g_assert_cmpint(clawt_container_seccomp_is_operators(dirs), ==,
		                cases[i].theirs);
		clawt_test_remove_tree(dir);
	}
}

/* Nothing is asked of podman until there is a file for it to open. */
static void
test_only_a_written_filter_is_named(void)
{
	g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
	g_autoptr(ClawtComputer) box = clawt_container_computer_new(
		"alpha", bridge, "example:1");
	g_autoptr(GHashTable) params = NULL;

	clawt_container_computer_set_seccomp_path(
		CLAWT_CONTAINER_COMPUTER(box), "/srv/state/seccomp/containers.json");
	params = clawt_container_computer_build_create_params(
		CLAWT_CONTAINER_COMPUTER(box));
	g_assert_null(g_hash_table_lookup(params, "seccomp_profile"));
}

/* From this machine's own podman, where it has one. */
static void
test_written_from_podmans(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	if (!g_file_test("/usr/share/containers/seccomp.json",
	                 G_FILE_TEST_EXISTS)) {
		g_test_skip("no podman profile on this machine");
		return;
	}

	dir = g_dir_make_tmp("clawt-seccomp-XXXXXX", NULL);
	path = g_build_filename(dir, "seccomp", "containers.json", NULL);
	if (clawt_container_seccomp_write(path, &error)) {
		g_assert_true(g_file_get_contents(path, &text, NULL, &error));
		g_assert_nonnull(strstr(text, "\"openat\""));
		g_assert_null(strstr(text, "keyctl"));
		g_assert_null(strstr(text, "request_key"));
	}
	g_assert_no_error(error);
	clawt_test_remove_tree(dir);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);

	g_test_add_func("/container-seccomp/the-keyrings-are-left-out",
	                test_the_keyrings_are_left_out);
	g_test_add_func("/container-seccomp/what-is-no-such-profile",
	                test_what_is_no_such_profile);
	g_test_add_func("/container-seccomp/a-chosen-profile-stands",
	                test_a_chosen_profile_stands);
	g_test_add_func("/container-seccomp/only-a-written-filter-is-named",
	                test_only_a_written_filter_is_named);
	g_test_add_func("/container-seccomp/written-from-podmans",
	                test_written_from_podmans);

	return g_test_run();
}
