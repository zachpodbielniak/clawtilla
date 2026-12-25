/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* memmem(), which gnu89 alone does not declare */
#define _GNU_SOURCE

#include <clawtilla.h>
#include <glib/gstdio.h>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include "clawt-test-util.h"

/* Every operation uses a private temporary state tree, never the user's daemon. */
static void
test_roundtrip(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-backup-XXXXXX", NULL);
	g_autofree gchar *state = g_build_filename(dir, "state", NULL);
	g_autofree gchar *archive = g_build_filename(dir, "archive", NULL);
	g_autofree gchar *dest = g_build_filename(dir, "restored", NULL);
	g_autofree gchar *path = NULL;
	g_autofree gchar *result = NULL;
	g_autofree gchar *contents = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *excluded_names[] = { "token", "tcp-token", ".mcp.json", NULL };
	guint i;
	gsize archive_size;
	g_assert_cmpint(g_mkdir(state, 0700), ==, 0);
	{
		g_autofree gchar *workspace = g_build_filename(state, "agents", "bot", "workspace", NULL);
		g_autofree gchar *project_config = g_build_filename(workspace, "config.yaml", NULL);
		g_autofree gchar *generated = g_build_filename(state, "agents", "bot", "config.yaml", NULL);
		g_assert_cmpint(g_mkdir_with_parents(workspace, 0700), ==, 0);
		g_assert_true(g_file_set_contents(project_config, "project: keep\n", -1, &error));
		g_assert_true(g_file_set_contents(generated, "credential: exclude\n", -1, &error));
	}
	{
		g_autofree gchar *config = g_build_filename(state, "config.yaml", NULL);
		g_autofree gchar *hidden = g_build_filename(state, ".identity", NULL);
		g_assert_true(g_file_set_contents(config, "agents: {}\n", -1, &error));
		g_assert_true(g_file_set_contents(hidden, "persona\n", -1, &error));
	}
	path = g_build_filename(state, "events", NULL);
	g_assert_cmpint(g_mkdir(path, 0700), ==, 0);
	g_free(g_steal_pointer(&path));
	path = g_build_filename(state, "events", "today.ndjson", NULL);
	g_assert_true(g_file_set_contents(path, "event\n", -1, &error));
	for (i = 0; excluded_names[i]; i++) {
		g_autofree gchar *secret = g_build_filename(state, excluded_names[i], NULL);
		g_assert_true(g_file_set_contents(secret, "credential", -1, &error));
	}
	{
		g_autofree gchar *secret_dir = g_build_filename(state, "secrets", NULL);
		g_autofree gchar *secret = g_build_filename(secret_dir, "oauth.json", NULL);
		g_assert_cmpint(g_mkdir(secret_dir, 0700), ==, 0);
		g_assert_true(g_file_set_contents(secret, "credential", -1, &error));
	}
	/*
	 * Credentials whose names say nothing, archived in plain text while
	 * the help said credentials were excluded (VENTURE #877).
	 */
	{
		const gchar *hidden[] = {
			"mailserver/admin-password",
			"mailserver/data/etc/config.toml",
			"broker/keys/agent-bot.json",
			"broker/keys/team-ops.json",
			"agents/bot-copy/login/.claude/.credentials.json",
			"logins/bot/0-.claude/.credentials.json",
			/* and those #877 left (#1034) */
			"broker/encryption-key",
			"broker/jwt-secret",
			"broker/database-password",
			"broker/data/store.db",
			"browsers/agent.bot/data/cookies.sqlite",
			"displays/bot/vnc-password",
			"grok/chief.routine-key",
			"grok/chief.mcp-key",
			"launch/bot/mcp.json",
			NULL
		};

		for (i = 0; hidden[i]; i++) {
			g_autofree gchar *file = g_build_filename(state, hidden[i], NULL);
			g_autofree gchar *parent = g_path_get_dirname(file);

			g_assert_cmpint(g_mkdir_with_parents(parent, 0700), ==, 0);
			g_assert_true(g_file_set_contents(file, "credential", -1, &error));
		}
	}
	{
		/* What sits beside them, or shares a name deeper, is still kept. */
		const gchar *kept[] = {
			"grok/notes.org", "agents/bot/workspace/browsers/list.org", NULL
		};

		for (i = 0; kept[i]; i++) {
			g_autofree gchar *file = g_build_filename(state, kept[i], NULL);
			g_autofree gchar *parent = g_path_get_dirname(file);

			g_assert_cmpint(g_mkdir_with_parents(parent, 0700), ==, 0);
			g_assert_true(g_file_set_contents(file, "kept\n", -1, &error));
		}
	}
	/*
	 * PostgreSQL's directory is another uid's and 0700: opening it, only
	 * to leave it out, refused the backup of the whole fleet (#1034).
	 */
	{
		g_autofree gchar *pgdata = g_build_filename(state, "broker", "db", "pgdata", NULL);

		g_assert_cmpint(g_mkdir_with_parents(pgdata, 0700), ==, 0);
		g_assert_cmpint(g_chmod(pgdata, 0000), ==, 0);
	}
	{
		g_auto(GStrv) left_out = NULL;
		g_auto(GStrv) kept = NULL;
		const gchar *const *said;
		static const gchar *const names[] = {
			"broker", "browsers", "grok/chief.routine-key", "secrets", "token",
			"tcp-token", ".mcp.json", "agents/bot/config.yaml",
			"launch", NULL
		};

		clawt_backup_create_report(state, archive, NULL, &left_out, NULL,
			&error);
		g_assert_no_error(error);
		said = (const gchar *const *)left_out;
		/* Everything, not only what had no telling name (#1034). */
		for (i = 0; names[i] != NULL; i++)
			if (!g_strv_contains(said, names[i]))
				g_error("the report does not name %s", names[i]);
		g_assert_false(g_strv_contains(said, "grok/notes.org"));

		/* And whoever restores it is told the same, by the archive. */
		result = clawt_backup_restore_report(archive, NULL, &kept, &error);
		g_assert_no_error(error);
		g_assert_nonnull(kept);
		g_assert_cmpuint(g_strv_length(kept), ==, g_strv_length(left_out));
		for (i = 0; kept[i] != NULL; i++)
			g_assert_true(g_strv_contains(said, kept[i]));
		g_assert_null(strstr(result, "left-out"));
		g_assert_nonnull(strstr(clawt_backup_to_have_again("logins"), "sign in"));
		g_assert_null(clawt_backup_to_have_again("agents/bot/config.yaml"));
		g_clear_pointer(&result, g_free);
	}
	result = clawt_backup_restore(archive, NULL, &error);
	g_assert_null(strstr(result, "mailserver"));
	g_assert_null(strstr(result, "broker"));
	g_assert_null(strstr(result, "cookies"));
	g_assert_null(strstr(result, "displays"));
	g_assert_null(strstr(result, "-key"));
	g_assert_null(strstr(result, "/login/"));
	g_assert_null(strstr(result, "logins"));
	g_assert_nonnull(strstr(result, "grok/notes.org\n"));
	g_assert_nonnull(strstr(result, "agents/bot/workspace/browsers/list.org\n"));
	g_assert_nonnull(strstr(result, "events/today.ndjson\n"));
	g_assert_nonnull(strstr(result, "config.yaml\n"));
	g_assert_nonnull(strstr(result, ".identity\n"));
	g_assert_nonnull(strstr(result, "agents/bot/workspace/config.yaml\n"));
	g_assert_null(strstr(result, "agents/bot/config.yaml\n"));
	g_assert_null(strstr(result, "token"));
	g_assert_null(strstr(result, "oauth"));
	g_assert_null(strstr(result, ".mcp.json"));
	g_assert_false(g_file_test(dest, G_FILE_TEST_EXISTS));
	g_free(g_steal_pointer(&result));
	result = clawt_backup_restore(archive, dest, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_free(g_steal_pointer(&path));
	path = g_build_filename(dest, "events", "today.ndjson", NULL);
	g_assert_true(g_file_get_contents(path, &contents, NULL, &error));
	g_assert_cmpstr(contents, ==, "event\n");
	g_free(g_steal_pointer(&path));
	path = g_build_filename(dest, ".clawtilla-left-out", NULL);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	g_assert_null(clawt_backup_restore(archive, dest, &error));
	g_clear_error(&error);
	g_assert_false(clawt_backup_create(state, archive, &error));
	g_clear_error(&error);
	g_free(g_steal_pointer(&contents));
	g_assert_true(g_file_get_contents(archive, &contents, &archive_size, &error));
	contents[archive_size - 1] ^= 1;
	g_assert_true(g_file_set_contents(archive, contents, (gssize)archive_size, &error));
	g_assert_null(clawt_backup_restore(archive, NULL, &error));
	g_assert_nonnull(strstr(error->message, "SHA256 mismatch"));
	g_clear_error(&error);
	contents[0] = 'X';
	g_assert_true(g_file_set_contents(archive, contents, (gssize)archive_size, &error));
	g_assert_null(clawt_backup_restore(archive, NULL, &error));
	g_assert_nonnull(error);
	{
		g_autofree gchar *pgdata = g_build_filename(state, "broker", "db", "pgdata", NULL);

		g_chmod(pgdata, 0700);
	}
	clawt_test_remove_tree(dir);
}

/* A separately opened descriptor reproduces the daemon's lifetime flock. */
static void
test_locked_and_symlink(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-backup-XXXXXX", NULL);
	g_autofree gchar *lock = g_build_filename(dir, "daemon.lock", NULL);
	g_autofree gchar *archive = g_strconcat(dir, ".archive", NULL);
	g_autofree gchar *link = g_build_filename(dir, "escape", NULL);
	g_autoptr(GError) error = NULL;
	gint fd = g_open(lock, O_CREAT | O_RDWR, 0600);
	g_assert_cmpint(fd, >=, 0);
	g_assert_cmpint(flock(fd, LOCK_EX | LOCK_NB), ==, 0);
	g_assert_false(clawt_backup_create(dir, archive, &error));
	g_assert_nonnull(strstr(error->message, "stop the daemon"));
	g_assert_false(g_file_test(archive, G_FILE_TEST_EXISTS));
	g_clear_error(&error);
	close(fd);
	g_assert_cmpint(symlink("/etc", link), ==, 0);
	g_assert_false(clawt_backup_create(dir, archive, &error));
	g_assert_nonnull(strstr(error->message, "symlinks"));
	g_assert_nonnull(strstr(error->message, "escape"));
	g_assert_false(g_file_test(archive, G_FILE_TEST_EXISTS));
	clawt_test_remove_tree(dir);
}

/* @levels directories below @top, and a file in the last. */
static void
make_nested(const gchar *top, guint levels)
{
	g_autoptr(GString) path = g_string_new(top);
	guint i;

	for (i = 0; i < levels; i++)
		g_string_append(path, "/d");
	g_assert_cmpint(g_mkdir_with_parents(path->str, 0700), ==, 0);
	g_string_append(path, "/last.org");
	g_assert_true(g_file_set_contents(path->str, "last", -1, NULL));
}

/*
 * What an agent nested too deep is left out and named, and the rest of the
 * fleet still has its backup.  In the daemon's own part it is refused.
 */
static void
test_nested_too_deep(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-backup-XXXXXX", NULL);
	g_autofree gchar *state = g_build_filename(dir, "state", NULL);
	g_autofree gchar *deep = g_build_filename(state, "agents", "bot", "deep",
		NULL);
	g_autofree gchar *fits = g_build_filename(state, "agents", "fits", NULL);
	g_autofree gchar *own = g_build_filename(state, "own", NULL);
	g_autofree gchar *archive = g_build_filename(dir, "a.clawt", NULL);
	g_autofree gchar *second = g_build_filename(dir, "b.clawt", NULL);
	g_autofree gchar *restored = g_build_filename(dir, "restored", NULL);
	g_autofree gchar *soul = g_build_filename(restored, "agents", "fits",
		"d", "d", "last.org", NULL);
	g_autofree gchar *manifest = NULL;
	g_auto(GStrv) skipped = NULL;
	g_autoptr(GError) error = NULL;

	make_nested(deep, 100);
	make_nested(fits, 2);

	if (!clawt_backup_create_report(state, archive, NULL, NULL, &skipped,
		&error))
		g_error("%s", error->message);
	g_assert_cmpuint(g_strv_length(skipped), ==, 1);
	g_assert_true(g_str_has_prefix(skipped[0], "agents/bot/deep/d/"));

	/* What is in it can be restored: the same limit holds there. */
	manifest = clawt_backup_restore(archive, restored, &error);
	g_assert_no_error(error);
	g_assert_nonnull(manifest);
	g_assert_true(g_file_test(soul, G_FILE_TEST_IS_REGULAR));

	make_nested(own, 100);
	g_assert_false(clawt_backup_create(state, second, &error));
	g_assert_nonnull(strstr(error->message, "64 levels"));
	g_assert_false(g_file_test(second, G_FILE_TEST_EXISTS));

	clawt_test_remove_tree(dir);
}

/*
 * The link `agent import --link` makes is left out and named, and so is
 * one inside an agent's directory; the target of neither is read.  A link
 * in the daemon's own part of the state still refuses, naming itself.
 */
static void
test_linked_agent(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-backup-XXXXXX", NULL);
	g_autofree gchar *state = g_build_filename(dir, "state", NULL);
	g_autofree gchar *bot = g_build_filename(state, "agents", "bot", NULL);
	g_autofree gchar *soul = g_build_filename(bot, "SOUL.org", NULL);
	g_autofree gchar *outside = g_build_filename(dir, "outside", NULL);
	g_autofree gchar *notes = g_build_filename(outside, "notes.org", NULL);
	g_autofree gchar *linked = g_build_filename(state, "agents", "linked", NULL);
	g_autofree gchar *inner = g_build_filename(bot, "inner", NULL);
	g_autofree gchar *archive = g_build_filename(dir, "a.clawt", NULL);
	g_autofree gchar *second = g_build_filename(dir, "b.clawt", NULL);
	g_autofree gchar *agents = g_build_filename(state, "agents", NULL);
	g_autofree gchar *outside_agents = g_build_filename(dir, "agents", NULL);
	g_autofree gchar *listed = NULL;
	g_autofree gchar *bytes = NULL;
	g_auto(GStrv) links = NULL;
	g_autoptr(GError) error = NULL;
	gsize length = 0;

	g_assert_cmpint(g_mkdir_with_parents(bot, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(outside, 0700), ==, 0);
	g_assert_true(g_file_set_contents(soul, "* Bot\n", -1, NULL));
	g_assert_true(g_file_set_contents(notes, "elsewhere\n", -1, NULL));
	g_assert_cmpint(symlink(outside, linked), ==, 0);

	g_assert_true(clawt_backup_create_full(state, archive, &links, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(g_strv_length(links), ==, 1);
	g_assert_cmpstr(links[0], ==, "agents/linked");
	listed = clawt_backup_restore(archive, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(listed, "agents/bot/SOUL.org\n"));
	g_assert_null(strstr(listed, "linked"));

	g_assert_cmpint(symlink(outside, inner), ==, 0);
	g_clear_pointer(&links, g_strfreev);
	g_clear_pointer(&listed, g_free);
	g_assert_true(clawt_backup_create_full(state, second, &links, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(g_strv_length(links), ==, 2);
	g_assert_true(g_strv_contains((const gchar *const *)links, "agents/bot/inner"));
	/* Neither the listing nor the bytes hold what is on the far side. */
	listed = clawt_backup_restore(second, NULL, &error);
	g_assert_no_error(error);
	g_assert_null(strstr(listed, "notes.org"));
	g_assert_null(strstr(listed, "inner"));
	g_assert_true(g_file_get_contents(second, &bytes, &length, NULL));
	g_assert_null(memmem(bytes, length, "elsewhere", strlen("elsewhere")));

	/* The whole of agents/ moved away is a backup without a fleet. */
	g_assert_cmpint(g_rename(agents, outside_agents), ==, 0);
	g_assert_cmpint(symlink(outside_agents, agents), ==, 0);
	g_assert_cmpint(g_unlink(second), ==, 0);
	g_assert_false(clawt_backup_create(state, second, &error));
	g_assert_nonnull(strstr(error->message, "agents is one"));
	g_assert_false(g_file_test(second, G_FILE_TEST_EXISTS));
	clawt_test_remove_tree(dir);
}

/* A link at @dir/@name to @target, and the directories above it. */
static void
link_at(const gchar *dir, const gchar *name, const gchar *target)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);

	g_assert_cmpint(g_mkdir_with_parents(parent, 0700), ==, 0);
	g_assert_cmpint(symlink(target, path), ==, 0);
}

/*
 * A fleet as a daemon leaves it, not as a fixture imagines it (#1020): a
 * chief of staff is given the bundled skill, by a link in its workspace,
 * and with the workspaces where they are by default that link refused
 * every backup.  Beside it, what an agent's own work leaves there.
 */
static void
test_a_fleet_that_ran(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-backup-XXXXXX", NULL);
	g_autofree gchar *state = g_build_filename(dir, "state", NULL);
	g_autofree gchar *chief = g_build_filename(state, "agents", "chief", NULL);
	g_autofree gchar *config = g_build_filename(state, "config.yaml", NULL);
	g_autofree gchar *archive = g_build_filename(dir, "a.clawt", NULL);
	g_autofree gchar *huge = g_build_filename(chief, "disk.img", NULL);
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *listed = NULL;
	g_auto(GStrv) links = NULL;
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(ClawtDaemon) daemon = NULL;
	g_autoptr(GError) error = NULL;
	gboolean skill = FALSE;
	guint i;
	gint fd;

	g_assert_cmpint(g_mkdir(state, 0700), ==, 0);
	yaml = g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s\"\n"
		"  socket: \"%s/daemon.sock\"\n  automation_dir: \"%s/pods\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"agents:\n  - id: chief\n    chief_of_staff: true\n"
		"defaults:\n  autostart: false\n  workspace_root: \"%s/agents\"\n",
		state, state, state, state, state, state);
	g_assert_true(g_file_set_contents(config, yaml, -1, NULL));
	daemon = clawt_daemon_new(config, context);
	g_assert_true(clawt_daemon_start(daemon, &error));
	g_assert_no_error(error);
	clawt_daemon_stop(daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&daemon);
	while (g_main_context_iteration(context, FALSE))
		;

	/* A Python venv, an npm install, and a link that leads nowhere. */
	link_at(chief, "venv/bin/python", "/usr/bin/python3");
	link_at(chief, "venv/lib64", "lib");
	link_at(chief, "web/node_modules/.bin/tsc", "../typescript/bin/tsc");
	link_at(chief, "latest", "/nowhere/at/all");

	g_assert_true(clawt_backup_create_full(state, archive, &links, &error));
	g_assert_no_error(error);
	for (i = 0; links[i] != NULL; i++)
		skill = skill || g_str_has_suffix(links[i], "/skills/clawtilla");
	g_assert_true(skill);
	g_assert_true(g_strv_contains((const gchar *const *)links,
		"agents/chief/venv/bin/python"));
	listed = clawt_backup_restore(archive, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(listed, "agents/chief/SOUL.org\n"));
	g_assert_null(strstr(listed, "venv"));

	/* What is still refused says which file it is. */
	fd = g_open(huge, O_CREAT | O_WRONLY, 0600);
	g_assert_cmpint(fd, >=, 0);
	g_assert_cmpint(ftruncate(fd, 65 * 1024 * 1024), ==, 0);
	close(fd);
	g_assert_cmpint(g_unlink(archive), ==, 0);
	g_assert_false(clawt_backup_create(state, archive, &error));
	g_assert_nonnull(strstr(error->message, "agents/chief/disk.img: "));
	clawt_test_remove_tree(dir);
}

/* Recompute the outer checksum so malformed-member tests reach the parser. */
static void
test_hostile_manifest(void)
{
	g_autofree gchar *oversized = g_strnfill(65536, '/');
	const gchar *names[] = { "../escape", "/absolute", "a//b", "secrets/key", "agents/bot/config.yaml", "a\nb", "safe", "duplicate", "parent", oversized, NULL };
	g_autofree gchar *dir = g_dir_make_tmp("clawt-backup-XXXXXX", NULL);
	g_autofree gchar *archive = g_build_filename(dir, "archive", NULL);
	g_autofree gchar *dest = g_build_filename(dir, "restore", NULL);
	guint i;
	for (i = 0; names[i]; i++) {
		GVariantBuilder builder;
		g_autoptr(GVariant) payload = NULL;
		g_autoptr(GBytes) body = NULL;
		g_autofree gchar *sum = NULL;
		g_autoptr(GString) file = NULL;
		g_autoptr(GError) error = NULL;
		g_variant_builder_init(&builder, G_VARIANT_TYPE("a(ssay)"));
		g_variant_builder_add(&builder, "(ss@ay)", names[i], i == 6 ? "bad checksum" : "2d711642b726b04401627ca9fbac32f5c8530fb1903cc4db02258717921a4881",
			g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, "x", 1, 1));
		if (i == 7 || i == 8)
			g_variant_builder_add(&builder, "(ss@ay)", i == 7 ? "duplicate" : "parent/child",
				"2d711642b726b04401627ca9fbac32f5c8530fb1903cc4db02258717921a4881",
				g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, "x", 1, 1));
		payload = g_variant_ref_sink(g_variant_builder_end(&builder));
		body = g_variant_get_data_as_bytes(payload);
		sum = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, body);
		file = g_string_new("CLAWT-BACKUP-1\n");
		g_string_append_printf(file, "%s\n", sum);
		g_string_append_len(file, g_bytes_get_data(body, NULL), g_bytes_get_size(body));
		g_assert_true(g_file_set_contents(archive, file->str, (gssize)file->len, &error));
		g_assert_null(clawt_backup_restore(archive, dest, &error));
		g_assert_nonnull(error);
		g_assert_false(g_file_test(dest, G_FILE_TEST_EXISTS));
	}
	clawt_test_remove_tree(dir);
}

/* Help must dispatch offline, without reaching a socket or a local daemon. */
static void
test_cli(void)
{
	gchar *args[] = { BUILD_OUTDIR "/clawtilla", "backup", "--help", NULL };
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	g_autoptr(GError) error = NULL;
	gint status;
	if (!g_test_subprocess()) {
		g_test_trap_subprocess(NULL, 20 * G_USEC_PER_SEC, 0);
		g_test_trap_assert_passed();
		return;
	}
	g_assert_true(g_spawn_sync(NULL, args, NULL, 0, NULL, NULL, &out, &err, &status, &error));
	g_assert_no_error(error);
	g_assert_true(g_spawn_check_wait_status(status, &error));
	g_assert_nonnull(strstr(out, "backup restore"));
	g_assert_cmpstr(err, ==, "");
	{
		g_autofree gchar *dir = g_dir_make_tmp("clawt-backup-cli-XXXXXX", NULL);
		g_autofree gchar *state = g_build_filename(dir, "state", NULL);
		g_autofree gchar *archive = g_build_filename(dir, "fleet.clawt", NULL);
		g_autofree gchar *dest = g_build_filename(dir, "restored", NULL);
		g_autofree gchar *file = g_build_filename(state, "config.yaml", NULL);
		g_autofree gchar *restored = g_build_filename(dest, "config.yaml", NULL);
		g_autofree gchar *contents = NULL;
		gchar *create[] = { BUILD_OUTDIR "/clawtilla", "backup", "create", state, archive, NULL };
		gchar *preview[] = { BUILD_OUTDIR "/clawtilla", "backup", "preview", archive, NULL };
		gchar *restore[] = { BUILD_OUTDIR "/clawtilla", "backup", "restore", archive, dest, NULL };
		gchar **commands[] = { create, preview, restore };
		guint i;
		g_assert_cmpint(g_mkdir(state, 0700), ==, 0);
		g_assert_true(g_file_set_contents(file, "agents: []\n", -1, &error));
		{
			g_autofree gchar *login = g_build_filename(state, "logins", "a", NULL);

			g_assert_cmpint(g_mkdir_with_parents(login, 0700), ==, 0);
		}
		for (i = 0; i < G_N_ELEMENTS(commands); i++) {
			g_clear_pointer(&out, g_free);
			g_clear_pointer(&err, g_free);
			g_assert_true(g_spawn_sync(NULL, commands[i], NULL, 0, NULL, NULL, &out, &err, &status, &error));
			g_assert_no_error(error);
			g_assert_true(g_spawn_check_wait_status(status, &error));
			g_assert_no_error(error);
			/* What is left out is said when it is made and when it is
			 * restored; a preview is the list and nothing else. */
			g_test_message("%s", err);
			if (i == 1) {
				g_assert_cmpstr(err, ==, "");
			} else {
				g_assert_nonnull(strstr(err, "sign in to each CLI"));
				g_assert_nonnull(strstr(err, "(logins)"));
			}
			if (i == 1) {
				g_assert_nonnull(strstr(out, "config.yaml"));
				g_assert_false(g_file_test(dest, G_FILE_TEST_EXISTS));
			}
		}
		g_assert_true(g_file_get_contents(restored, &contents, NULL, &error));
		g_assert_cmpstr(contents, ==, "agents: []\n");
		clawt_test_remove_tree(dir);
	}
}

int
main(int argc, char **argv)
{
	clawt_test_init(&argc, &argv);
	g_test_add_func("/backup/roundtrip", test_roundtrip);
	g_test_add_func("/backup/locked-symlink", test_locked_and_symlink);
	g_test_add_func("/backup/nested-too-deep", test_nested_too_deep);
	g_test_add_func("/backup/linked-agent", test_linked_agent);
	g_test_add_func("/backup/a-fleet-that-ran", test_a_fleet_that_ran);
	g_test_add_func("/backup/hostile-manifest", test_hostile_manifest);
	g_test_add_func("/backup/cli", test_cli);
	return g_test_run();
}
