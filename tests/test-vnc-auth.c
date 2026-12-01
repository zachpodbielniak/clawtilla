/*
 * test-vnc-auth.c - the VNC password behind a virtual display's viewer
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #76.  The DES underneath is checked against the standard's
 * own known answer and against what TigerVNC's `vncpasswd -f` writes
 * (the answers below were read off vncpasswd 1.16.2 and are fixed here,
 * so the test needs no TigerVNC; a run with vncpasswd installed checks
 * a fresh password against it too).  Then the password itself, its
 * file, and the .vv file and address the viewer is handed.  The real
 * Xvnc -- that a stranger is refused and the operator's viewer let in
 * -- is in test-display.c, beside the other real servers.
 */

#include <clawtilla.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "clawt-test-util.h"

/* Eight bytes from sixteen hex digits. */
static void
hex8(const gchar *hex, guint8 *out)
{
	guint i;

	g_assert_cmpuint(strlen(hex), ==, 16);
	for (i = 0; i < 8; i++)
		out[i] = (guint8)((g_ascii_xdigit_value(hex[2 * i]) << 4) |
		                  g_ascii_xdigit_value(hex[2 * i + 1]));
}

/*
 * DES itself: the classic worked example (key 133457799BBCDFF1) and the
 * all-zero key, whose answer every implementation agrees on.
 */
static void
test_des_known_answers(void)
{
	guint8 key[8];
	guint8 in[8];
	guint8 out[8];
	guint8 want[8];

	hex8("133457799BBCDFF1", key);
	hex8("0123456789ABCDEF", in);
	hex8("85E813540F0AB405", want);
	clawt_vnc_des_encrypt(key, in, out);
	g_assert_cmpmem(out, 8, want, 8);

	hex8("0000000000000000", key);
	hex8("0000000000000000", in);
	hex8("8CA64DE9C1B123A7", want);
	clawt_vnc_des_encrypt(key, in, out);
	g_assert_cmpmem(out, 8, want, 8);
}

/*
 * The password file, byte for byte what `vncpasswd -f` writes: so Xvnc
 * reads the password this wrote.  A password longer than eight is cut
 * to eight, as VNC does.
 */
static void
test_obfuscation_matches_vncpasswd(void)
{
	static const struct {
		const gchar *password;
		const gchar *file;
	} cases[] = {
		{ "abcdefgh",  "DB8AB02565E3B4C2" },
		{ "Ab3dEf7h",  "02DB85ECC58B3D1A" },
		{ "abcdefghXYZ", "DB8AB02565E3B4C2" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		guint8 out[8];
		guint8 want[8];

		hex8(cases[i].file, want);
		clawt_vnc_password_obfuscate(cases[i].password, out);
		g_assert_cmpmem(out, 8, want, 8);
	}
}

/*
 * A fresh password against the real vncpasswd, when there is one: the
 * fixed answers above cover the format, this covers a password nobody
 * chose.
 */
static void
test_obfuscation_against_real_vncpasswd(void)
{
	g_autofree gchar *vncpasswd = g_find_program_in_path("vncpasswd");
	g_autofree gchar *password = NULL;
	g_autoptr(GSubprocess) child = NULL;
	g_autoptr(GBytes) input = NULL;
	g_autoptr(GBytes) output = NULL;
	g_autoptr(GError) error = NULL;
	guint8 mine[8];

	if (vncpasswd == NULL) {
		g_test_skip("needs vncpasswd (Fedora: tigervnc-server-common)");
		return;
	}

	password = clawt_vnc_password_new(&error);
	g_assert_no_error(error);
	input = g_bytes_new(password, strlen(password));
	child = g_subprocess_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
	                         G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                         G_SUBPROCESS_FLAGS_STDERR_SILENCE, &error,
	                         vncpasswd, "-f", NULL);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_communicate(child, input, NULL, &output,
	                                       NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(g_bytes_get_size(output), >=, 8);

	clawt_vnc_password_obfuscate(password, mine);
	g_assert_cmpmem(g_bytes_get_data(output, NULL), 8, mine, 8);
}

/* Eight letters and digits, different every time. */
static void
test_password_new(void)
{
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash,
	                                                   g_str_equal, g_free,
	                                                   NULL);
	guint i;

	for (i = 0; i < 64; i++) {
		g_autoptr(GError) error = NULL;
		gchar *password = clawt_vnc_password_new(&error);
		guint j;

		g_assert_no_error(error);
		g_assert_nonnull(password);
		g_assert_cmpuint(strlen(password), ==, CLAWT_VNC_PASSWORD_LENGTH);
		for (j = 0; password[j] != '\0'; j++)
			g_assert_true(g_ascii_isalnum(password[j]));
		g_assert_false(g_hash_table_contains(seen, password));
		g_hash_table_add(seen, password);
	}
}

/*
 * The challenge response is DES under the password, bits reversed, two
 * blocks.  Checked against the obfuscation's own key handling: with the
 * fixed key as the "password" and the password block as both halves of
 * the challenge, the response is the password file twice -- the same
 * bit-reversed key, the same cipher.
 */
static void
test_auth_response(void)
{
	static const guint8 fixed[9] = { 23, 82, 107, 6, 35, 78, 88, 7, 0 };
	guint8 challenge[16];
	guint8 response[16];
	guint8 file[8];

	memcpy(challenge, "abcdefgh", 8);
	memcpy(challenge + 8, "abcdefgh", 8);
	clawt_vnc_auth_response((const gchar *)fixed, challenge, response);
	clawt_vnc_password_obfuscate("abcdefgh", file);
	g_assert_cmpmem(response, 8, file, 8);
	g_assert_cmpmem(response + 8, 8, file, 8);
}

/*
 * The file: 0600, eight bytes, Xvnc's format -- and written over a
 * symlink planted at its path without following it, so nothing that was
 * there decides where the password goes.
 */
static void
test_password_write(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-vnc-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(root, "vncpasswd", NULL);
	g_autofree gchar *target = g_build_filename(root, "elsewhere", NULL);
	g_autofree gchar *contents = NULL;
	g_autofree gchar *left = NULL;
	g_autoptr(GError) error = NULL;
	guint8 want[8];
	gsize length = 0;
	struct stat st;

	g_assert_true(g_file_set_contents(target, "untouched", -1, NULL));
	g_assert_cmpint(symlink(target, path), ==, 0);

	g_assert_true(clawt_vnc_password_write(path, "Ab3dEf7h", &error));
	g_assert_no_error(error);

	g_assert_cmpint(g_lstat(path, &st), ==, 0);
	g_assert_true(S_ISREG(st.st_mode));
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);
	g_assert_true(g_file_get_contents(path, &contents, &length, NULL));
	hex8("02DB85ECC58B3D1A", want);
	g_assert_cmpmem(contents, length, want, 8);

	g_assert_true(g_file_get_contents(target, &left, NULL, NULL));
	g_assert_cmpstr(left, ==, "untouched");

	clawt_test_remove_tree(root);
}

/* The address a viewer is given, and the .vv file that carries the rest. */
static void
test_viewer_file_and_uri(void)
{
	g_autofree gchar *host = NULL;
	g_autofree gchar *plain = NULL;
	g_autofree gchar *secured = NULL;
	guint port = 0;

	g_assert_true(clawt_vnc_parse_uri("vnc://127.0.0.1:5911", &host, &port));
	g_assert_cmpstr(host, ==, "127.0.0.1");
	g_assert_cmpuint(port, ==, 5911);
	g_assert_false(clawt_vnc_parse_uri("vnc://127.0.0.1", NULL, NULL));
	g_assert_false(clawt_vnc_parse_uri("vnc://:5900", NULL, NULL));
	g_assert_false(clawt_vnc_parse_uri("vnc://h:0", NULL, NULL));
	g_assert_false(clawt_vnc_parse_uri("vnc://h:70000", NULL, NULL));
	g_assert_false(clawt_vnc_parse_uri("vnc://h:59x", NULL, NULL));
	g_assert_false(clawt_vnc_parse_uri("spice://h:5900", NULL, NULL));
	g_assert_false(clawt_vnc_parse_uri(NULL, NULL, NULL));

	plain = clawt_vnc_viewer_file("127.0.0.1", 5900, NULL);
	g_assert_cmpstr(plain, ==,
	                "[virt-viewer]\ntype=vnc\nhost=127.0.0.1\nport=5900\n");

	/* With a password: it, and the viewer told to delete the file. */
	secured = clawt_vnc_viewer_file("127.0.0.1", 5900, "Ab3dEf7h");
	g_assert_cmpstr(secured, ==,
	                "[virt-viewer]\ntype=vnc\nhost=127.0.0.1\nport=5900\n"
	                "password=Ab3dEf7h\ndelete-this-file=1\n");
}

/*
 * The launcher, with a stand-in remote-viewer that copies what it was
 * given: the password reaches it in a private file, never as an
 * argument, and the file is gone once the viewer has exited.
 */
static void
test_viewer_launch_keeps_the_password_off_the_command_line(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-vnc-XXXXXX", NULL);
	g_autofree gchar *bin = g_build_filename(root, "bin", NULL);
	g_autofree gchar *run = g_build_filename(root, "run", NULL);
	g_autofree gchar *viewer = g_build_filename(bin, "remote-viewer", NULL);
	g_autofree gchar *args = g_build_filename(root, "args", NULL);
	g_autofree gchar *copy = g_build_filename(root, "copy", NULL);
	g_autofree gchar *mode = g_build_filename(root, "mode", NULL);
	g_autofree gchar *script = NULL;
	g_autofree gchar *saved_path = g_strdup(g_getenv("PATH"));
	g_autofree gchar *saved_run = g_strdup(g_getenv("XDG_RUNTIME_DIR"));
	g_autofree gchar *path = NULL;
	g_autofree gchar *seen_args = NULL;
	g_autofree gchar *seen_copy = NULL;
	g_autofree gchar *seen_mode = NULL;
	g_autofree gchar *file = NULL;
	g_autoptr(GError) error = NULL;
	guint waited;

	g_assert_cmpint(g_mkdir_with_parents(bin, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(run, 0700), ==, 0);
	script = g_strdup_printf("#!/bin/sh\n"
	                         "echo \"$@\" > '%s'\n"
	                         "cp \"$1\" '%s'\n"
	                         "stat -c %%a \"$1\" > '%s'\n",
	                         args, copy, mode);
	g_assert_true(g_file_set_contents(viewer, script, -1, NULL));
	g_assert_cmpint(g_chmod(viewer, 0755), ==, 0);

	path = g_strdup_printf("%s:%s", bin, saved_path);
	g_setenv("PATH", path, TRUE);
	g_setenv("XDG_RUNTIME_DIR", run, TRUE);

	g_assert_true(clawt_vnc_viewer_launch("vnc://127.0.0.1:5977",
	                                      "Ab3dEf7h", &error));
	g_assert_no_error(error);

	/* Until the stand-in has run and its exit has been seen. */
	for (waited = 0; waited < 10000; waited += 20) {
		g_autoptr(GDir) dir = NULL;
		const gchar *name = NULL;
		gchar *dirpath = g_build_filename(run, "clawtilla-viewer", NULL);

		while (g_main_context_iteration(NULL, FALSE))
			;
		dir = g_dir_open(dirpath, 0, NULL);
		g_free(dirpath);
		name = (dir != NULL) ? g_dir_read_name(dir) : NULL;
		if (g_file_test(mode, G_FILE_TEST_EXISTS) && name == NULL)
			break;
		g_usleep(20 * 1000);
	}

	g_assert_true(g_file_get_contents(args, &seen_args, NULL, NULL));
	g_assert_null(strstr(seen_args, "Ab3dEf7h"));
	g_assert_true(g_str_has_suffix(g_strstrip(seen_args), ".vv"));
	file = g_strdup(seen_args);

	g_assert_true(g_file_get_contents(copy, &seen_copy, NULL, NULL));
	g_assert_nonnull(strstr(seen_copy, "password=Ab3dEf7h\n"));
	g_assert_nonnull(strstr(seen_copy, "port=5977\n"));
	g_assert_true(g_file_get_contents(mode, &seen_mode, NULL, NULL));
	g_assert_cmpstr(g_strstrip(seen_mode), ==, "600");

	g_assert_false(g_file_test(file, G_FILE_TEST_EXISTS));

	g_setenv("PATH", saved_path, TRUE);
	if (saved_run != NULL)
		g_setenv("XDG_RUNTIME_DIR", saved_run, TRUE);
	else
		g_unsetenv("XDG_RUNTIME_DIR");
	clawt_test_remove_tree(root);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/vnc-auth/des/known-answers", test_des_known_answers);
	g_test_add_func("/vnc-auth/password/file-matches-vncpasswd",
	                test_obfuscation_matches_vncpasswd);
	g_test_add_func("/vnc-auth/password/against-real-vncpasswd",
	                test_obfuscation_against_real_vncpasswd);
	g_test_add_func("/vnc-auth/password/new", test_password_new);
	g_test_add_func("/vnc-auth/password/write-refuses-a-symlink",
	                test_password_write);
	g_test_add_func("/vnc-auth/auth-response", test_auth_response);
	g_test_add_func("/vnc-auth/viewer/file-and-uri",
	                test_viewer_file_and_uri);
	g_test_add_func("/vnc-auth/viewer/password-off-the-command-line",
	                test_viewer_launch_keeps_the_password_off_the_command_line);

	return g_test_run();
}
