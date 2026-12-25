/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <clawtilla.h>
#include "backup.h"
#include <string.h>

/* How many left-out links are named; a node_modules has hundreds. */
#define LINKS_NAMED (20)

/* And how many paths of one kind that a backup leaves out. */
#define PATHS_NAMED (8)

/*
 * What @paths were, a line for each kind with how to have it again, and
 * the paths themselves; with @everything, also what needs nothing done.
 */
static void
print_left_out(const gchar *const *paths, gboolean everything)
{
	g_autoptr(GHashTable) said = g_hash_table_new(g_str_hash, g_str_equal);
	guint i;

	for (i = 0; paths[i] != NULL; i++) {
		const gchar *again = clawt_backup_to_have_again(paths[i]);
		const gchar *kind = again != NULL ? again : "made again by clawtilla";
		g_autoptr(GString) named = NULL;
		guint count = 0;
		guint k;

		if (!g_hash_table_add(said, (gpointer)kind) ||
			(again == NULL && !everything))
			continue;
		named = g_string_new(NULL);
		for (k = i; paths[k] != NULL; k++) {
			const gchar *one = clawt_backup_to_have_again(paths[k]);
			g_autofree gchar *shown = NULL;

			if (g_strcmp0(one, again) != 0)
				continue;
			if (++count > PATHS_NAMED)
				continue;
			shown = g_strescape(paths[k], NULL);
			g_string_append_printf(named, "%s%s", count > 1 ? ", " : "", shown);
		}
		if (count > PATHS_NAMED)
			g_string_append_printf(named, " and %u more", count - PATHS_NAMED);
		g_printerr("  %s (%s)\n", kind, named->str);
	}
}

/* What a restored fleet still lacks; %NULL for an archive that has no list. */
static void
print_to_do(gchar **left_out)
{
	g_auto(GStrv) all = NULL;
	guint i;

	if (left_out != NULL) {
		for (i = 0; left_out[i] != NULL; i++)
			if (clawt_backup_to_have_again(left_out[i]) != NULL)
				break;
		if (left_out[i] == NULL)
			return;
		g_printerr("backup: to do before the restored fleet is whole:\n");
		print_left_out((const gchar *const *)left_out, FALSE);
		return;
	}

	all = clawt_backup_all_to_have_again();
	g_printerr("backup: this archive does not say what it left out. If the "
		"fleet had them, to do:\n");
	for (i = 0; all[i] != NULL; i++)
		g_printerr("  %s\n", all[i]);
}

/* Offline verbs never connect to the daemon or initialize its state. */
gint
clawt_cli_backup(gint argc, gchar **argv)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *manifest = NULL;
	gboolean ok = FALSE;
	if (argc == 3 && (g_str_equal(argv[2], "--help") || g_str_equal(argv[2], "-h"))) {
		g_print("Offline backup (stop the daemon first):\n"
			"  clawtilla backup create STATE_DIR ARCHIVE\n"
			"  clawtilla backup verify ARCHIVE\n"
			"  clawtilla backup preview ARCHIVE\n"
			"  clawtilla backup restore ARCHIVE NEW_DIRECTORY\n"
			"Examples:\n"
			"  clawtilla backup create ~/.clawtilla ~/fleet.clawt\n"
			"  clawtilla backup preview ~/fleet.clawt\n"
			"  clawtilla backup restore ~/fleet.clawt ~/restored-fleet\n"
			"Includes the fleet config.yaml. Excludes, at any depth: secrets, credentials,\n"
			"  token, tcp-token, sessions, daemon.lock, .git, .env, .ssh, .mcp.json;\n"
			"  and by path: agents/<id>/config.yaml (generated), mailserver/,\n"
			"  broker/, browsers/, displays/, logins/, agents/<id>/login/,\n"
			"  grok/*.routine-key, grok/*.mcp-key.  What was there is named, and a\n"
			"  restore says what to sign in to again; the\n"
			"  broker needs a backup of its own (docs/connectors.org).\n"
			"256 MiB archive / 64 MiB file limits; symlinks are never\n"
			"  followed: under agents/ (assigned skills, an agent imported with --link,\n"
			"  an agent's own) they are left out and named, anywhere else refused;\n"
			"  so is what an agent nested more than 64 directories deep.\n"
			"  See docs/maintenance.org.\n");
		return 0;
	}
	if (argc == 3 && g_str_equal(argv[2], "--license")) {
		g_print("SPDX-License-Identifier: AGPL-3.0-or-later\n");
		return 0;
	}
	if (argc == 5 && g_str_equal(argv[2], "create")) {
		g_auto(GStrv) links = NULL;
		g_auto(GStrv) left_out = NULL;
		g_auto(GStrv) deep = NULL;
		guint inside = 0;
		guint i;

		ok = clawt_backup_create_report(argv[3], argv[4], &links, &left_out,
			&deep, &error);
		if (left_out != NULL && left_out[0] != NULL) {
			g_printerr("backup: not in the archive:\n");
			print_left_out((const gchar *const *)left_out, TRUE);
		}
		if (left_out != NULL &&
			g_strv_contains((const gchar *const *)left_out, "broker"))
			g_printerr("backup: the integration broker's keys and database need "
				"a backup of their own: podman unshare tar -C %s -czf "
				"broker.tgz broker (docs/connectors.org)\n", argv[3]);
		for (i = 0; links != NULL && links[i] != NULL; i++) {
			/* agents/<id> is the agent; anything deeper is a link it has. */
			if (strchr(links[i] + strlen("agents/"), '/') == NULL)
				g_printerr("backup: %s is a link to an agent imported from "
					"elsewhere; its files are not in the archive\n", links[i]);
			else
				inside++;
		}
		if (inside > 0) {
			guint said = 0;

			g_printerr("backup: %u link(s) in agents' directories are not in the "
				"archive, and nothing outside the state directory that they "
				"lead to is; the links to assigned skills are made again when "
				"an agent starts:\n", inside);
			for (i = 0; links[i] != NULL && said < LINKS_NAMED; i++) {
				if (strchr(links[i] + strlen("agents/"), '/') == NULL)
					continue;
				g_printerr("  %s\n", links[i]);
				said++;
			}
			if (inside > said)
				g_printerr("  and %u more\n", inside - said);
		}
		if (deep != NULL && deep[0] != NULL) {
			const guint count = g_strv_length(deep);

			g_printerr("backup: %u entr%s in agents' directories %s nested "
				"more than 64 levels deep, or too long to name, and not in "
				"the archive:\n", count, count == 1 ? "y" : "ies",
				count == 1 ? "is" : "are");
			for (i = 0; i < count && i < LINKS_NAMED; i++) {
				/* An agent's names, and long: escaped, and the start. */
				g_autofree gchar *shown = g_strescape(deep[i], NULL);

				g_printerr("  %.200s%s\n", shown,
					strlen(shown) > 200 ? "..." : "");
			}
			if (count > LINKS_NAMED)
				g_printerr("  and %u more\n", count - LINKS_NAMED);
		}
	} else if ((argc == 4 && (g_str_equal(argv[2], "verify") || g_str_equal(argv[2], "preview"))) ||
		(argc == 5 && g_str_equal(argv[2], "restore"))) {
		g_auto(GStrv) left_out = NULL;

		manifest = clawt_backup_restore_report(argv[3], argc == 5 ? argv[4] : NULL,
			&left_out, &error);
		ok = manifest != NULL;
		if (ok)
			g_print("%s", manifest);
		if (ok && argc == 5)
			print_to_do(left_out);
	} else {
		g_printerr("Usage: clawtilla backup --help\n");
		return 2;
	}
	if (!ok) {
		g_printerr("backup: %s\n", error->message);
		return 1;
	}
	return 0;
}
