/*
 * clawt-agent-launch.c - What an agent's process is started from
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>

#include "agent/clawt-agent-launch.h"

#define AGENTS   "agents"
#define LAUNCH   "launch"

/*
 * Text a libreclaw that knows the key has in it: the key as its log names
 * it, which no symbol or other string of an older one spells.
 */
#define MCP_CONFIG_MARKER "ai.mcp_config"

/*
 * Weak, for an embedded agent: the library is linked into this process,
 * so there is no executable to look in, and one from before the key is
 * not a reason for clawtilla not to build.
 */
extern const gchar *lc_config_get_mcp_config(LcConfig *self)
	__attribute__((weak));

/* ── Where ───────────────────────────────────────────────────────── */

gchar *
clawt_agent_launch_root(
	const gchar *state_root
){
	g_return_val_if_fail(state_root != NULL, NULL);

	return g_build_filename(state_root, LAUNCH, NULL);
}

gchar *
clawt_agent_launch_dir(
	const gchar *agent_state_dir
){
	g_autofree gchar *id = NULL;
	g_autofree gchar *parent = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *top = NULL;

	g_return_val_if_fail(agent_state_dir != NULL, NULL);

	id = g_path_get_basename(agent_state_dir);
	parent = g_path_get_dirname(agent_state_dir);
	name = g_path_get_basename(parent);
	top = g_path_get_dirname(parent);

	if (g_strcmp0(name, AGENTS) != 0)
		return g_build_filename(agent_state_dir, LAUNCH, NULL);

	return g_build_filename(top, LAUNCH, id, NULL);
}

gchar *
clawt_agent_launch_state_dir(
	const gchar *config_path
){
	g_autofree gchar *dir = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *parent = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *top = NULL;

	g_return_val_if_fail(config_path != NULL, NULL);

	dir = g_path_get_dirname(config_path);
	id = g_path_get_basename(dir);
	parent = g_path_get_dirname(dir);
	name = g_path_get_basename(parent);
	top = g_path_get_dirname(parent);

	if (g_strcmp0(name, LAUNCH) == 0)
		return g_build_filename(top, AGENTS, id, NULL);

	/*
	 * An agent called "launch" has its own state directory of that name,
	 * in agents/; only outside one is it clawt_agent_launch_dir()'s.
	 */
	if (g_strcmp0(id, LAUNCH) == 0 && g_strcmp0(name, AGENTS) != 0)
		return g_steal_pointer(&parent);

	return g_steal_pointer(&dir);
}

/* @name in the launch directory for a confined agent, else beside it. */
static gchar *
path_for(
	ClawtAgentConfig *agent,
	const gchar      *agent_state_dir,
	const gchar      *name
){
	g_autofree gchar *dir = NULL;

	if (!clawt_agent_confine_tools_wanted(agent))
		return g_build_filename(agent_state_dir, name, NULL);

	dir = clawt_agent_launch_dir(agent_state_dir);
	return g_build_filename(dir, name, NULL);
}

gchar *
clawt_agent_launch_config_path(
	ClawtAgentConfig *agent,
	const gchar      *agent_state_dir
){
	g_return_val_if_fail(agent != NULL, NULL);
	g_return_val_if_fail(agent_state_dir != NULL, NULL);

	return path_for(agent, agent_state_dir, "config.yaml");
}

gchar *
clawt_agent_launch_settings_path(
	ClawtAgentConfig *agent,
	const gchar      *agent_state_dir
){
	g_return_val_if_fail(agent != NULL, NULL);
	g_return_val_if_fail(agent_state_dir != NULL, NULL);

	return path_for(agent, agent_state_dir, "claude-settings.json");
}

gchar *
clawt_agent_launch_mcp_path(
	const gchar *agent_state_dir
){
	g_autofree gchar *dir = NULL;

	g_return_val_if_fail(agent_state_dir != NULL, NULL);

	dir = clawt_agent_launch_dir(agent_state_dir);
	return g_build_filename(dir, "mcp.json", NULL);
}

gchar *
clawt_agent_launch_relay_path(
	const gchar *agent_state_dir
){
	g_autofree gchar *dir = NULL;

	g_return_val_if_fail(agent_state_dir != NULL, NULL);

	dir = clawt_agent_launch_dir(agent_state_dir);
	return g_build_filename(dir, "relay.yaml", NULL);
}

/* ── The git of a CLI whose tools are its computer's ─────────────── */

gchar *
clawt_agent_launch_git_dir(
	const gchar *agent_state_dir
){
	g_autofree gchar *dir = NULL;

	g_return_val_if_fail(agent_state_dir != NULL, NULL);

	dir = clawt_agent_launch_dir(agent_state_dir);
	return g_build_filename(dir, "git", NULL);
}

gboolean
clawt_agent_launch_make_git_dir(
	const gchar  *git_dir,
	GError      **error
){
	/* Bare: with a work tree, a status would list the whole workspace. */
	static const gchar config[] =
		"[core]\n\trepositoryformatversion = 0\n\tbare = true\n";
	g_autofree gchar *launch = NULL;
	g_autofree gchar *objects = NULL;
	g_autofree gchar *refs = NULL;
	g_autofree gchar *head = NULL;
	g_autofree gchar *settings = NULL;

	g_return_val_if_fail(git_dir != NULL, FALSE);

	launch = g_path_get_dirname(git_dir);
	objects = g_build_filename(git_dir, "objects", NULL);
	refs = g_build_filename(git_dir, "refs", NULL);
	head = g_build_filename(git_dir, "HEAD", NULL);
	settings = g_build_filename(git_dir, "config", NULL);

	/* HEAD last: git takes a directory for a repository by it. */
	return clawt_ensure_dir(launch, 0700, error) &&
	       clawt_remove_tree(git_dir, launch, error) &&
	       clawt_ensure_dir(git_dir, 0700, error) &&
	       clawt_ensure_dir(objects, 0700, error) &&
	       clawt_ensure_dir(refs, 0700, error) &&
	       clawt_write_file_atomic(settings, config, -1, 0600, FALSE,
	                               error) &&
	       clawt_write_file_atomic(head, "ref: refs/heads/main\n", -1, 0600,
	                               FALSE, error);
}

/* Whether @name says where a repository is or what it is configured as. */
static gboolean
git_variable_is_ours(
	const gchar *name
){
	static const gchar *const names[] = {
		"GIT_DIR", "GIT_WORK_TREE", "GIT_COMMON_DIR", "GIT_INDEX_FILE",
		"GIT_OBJECT_DIRECTORY", "GIT_ALTERNATE_OBJECT_DIRECTORIES",
		"GIT_NAMESPACE", "GIT_CONFIG", "GIT_CONFIG_PARAMETERS",
		"GIT_CONFIG_COUNT", "GIT_TERMINAL_PROMPT", "GIT_OPTIONAL_LOCKS",
		NULL
	};

	return g_strv_contains(names, name) ||
	       g_str_has_prefix(name, "GIT_CONFIG_KEY_") ||
	       g_str_has_prefix(name, "GIT_CONFIG_VALUE_");
}

guint
clawt_agent_launch_git_environment(
	GHashTable  *environment,
	const gchar *git_dir
){
	static const gchar *const ours[][2] = {
		{ "GIT_CONFIG_COUNT", "2" },
		{ "GIT_CONFIG_KEY_0", "core.fsmonitor" },
		{ "GIT_CONFIG_VALUE_0", "false" },
		{ "GIT_CONFIG_KEY_1", "core.hooksPath" },
		{ "GIT_CONFIG_VALUE_1", "/dev/null" },
		{ "GIT_TERMINAL_PROMPT", "0" },
		{ "GIT_OPTIONAL_LOCKS", "0" }
	};
	GHashTableIter iter;
	gpointer key;
	guint dropped = 0;
	guint i;

	g_return_val_if_fail(environment != NULL, 0);
	g_return_val_if_fail(git_dir != NULL, 0);

	g_hash_table_iter_init(&iter, environment);
	while (g_hash_table_iter_next(&iter, &key, NULL)) {
		if (!git_variable_is_ours((const gchar *)key))
			continue;
		g_hash_table_iter_remove(&iter);
		dropped++;
	}

	g_hash_table_replace(environment, g_strdup("GIT_DIR"),
	                     g_strdup(git_dir));
	for (i = 0; i < G_N_ELEMENTS(ours); i++)
		g_hash_table_replace(environment, g_strdup(ours[i][0]),
		                     g_strdup(ours[i][1]));

	return dropped;
}

/* ── What a libreclaw can do ─────────────────────────────────────── */

/* One file's answer, and what the file was when it was given. */
typedef struct {
	dev_t    device;
	ino_t    inode;
	goffset  size;
	gint64   mtime;
	gboolean has;
} Probe;

G_LOCK_DEFINE_STATIC(probes);
static GHashTable *probes = NULL;       /* "marker\npath" -> Probe */

/*
 * Whether @data holds @needle, without memmem(): gnu89 and glibc's
 * feature macros make it a declaration we would have to ask for, and
 * this runs once per build of a binary.
 */
static gboolean
bytes_contain(const gchar *data, gsize length, const gchar *needle)
{
	gsize needle_length = strlen(needle);
	const gchar *at = data;
	const gchar *end = data + length;

	if (needle_length == 0 || length < needle_length)
		return FALSE;

	while ((gsize)(end - at) >= needle_length) {
		const gchar *first = memchr(at, needle[0],
		                            (gsize)(end - at) - needle_length + 1);

		if (first == NULL)
			return FALSE;

		if (memcmp(first, needle, needle_length) == 0)
			return TRUE;

		at = first + 1;
	}

	return FALSE;
}

/* It prints a list and is done; one that takes longer is not answering. */
#define FEATURES_SECONDS 5

/*
 * Asks a libreclaw that may be run and not read whether it has @marker.
 *
 * Installed like that on purpose: the kernel then keeps the environment
 * and the open files of its processes from the user's other processes, so
 * one agent's command cannot look into another agent (VENTURE #1064).
 * Its `--features` names what it has, a line each.  Anything else -- an
 * older one, which does not know the option, a script, which cannot be
 * run without being read -- gives no answer, and no answer is an error.
 */
static gboolean
ask_for_feature(
	const gchar  *libreclaw,
	const gchar  *marker,
	const gchar  *feature,
	gboolean     *out_has,
	GError      **error
){
	const gchar *argv[] = { NULL, "--features", NULL };
	g_autofree gchar *printed = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(GError) local = NULL;
	gint status = -1;

	argv[0] = libreclaw;
	if (!clawt_run_argv_bounded(argv, FEATURES_SECONDS, &status, &printed,
	                            NULL, &local) || status != 0 ||
	    printed == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "%s cannot be read to see whether it has %s, and it "
		            "does not say so itself: `%s --features` %s. Make it "
		            "readable, or use libreclaw 0.51.0 or newer",
		            libreclaw, feature, libreclaw,
		            local != NULL ? local->message : "failed");
		return FALSE;
	}

	lines = g_strsplit(printed, "\n", -1);
	*out_has = g_strv_contains((const gchar *const *)lines, marker);
	return TRUE;
}

gboolean
clawt_libreclaw_contains(
	const gchar  *libreclaw,
	const gchar  *marker,
	const gchar  *feature,
	gboolean     *out_has,
	GError      **error
){
	GStatBuf st;
	Probe *probe;
	g_autoptr(GMappedFile) mapped = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *key = NULL;

	g_return_val_if_fail(libreclaw != NULL, FALSE);
	g_return_val_if_fail(marker != NULL, FALSE);
	g_return_val_if_fail(feature != NULL, FALSE);
	g_return_val_if_fail(out_has != NULL, FALSE);

	*out_has = FALSE;

	if (g_stat(libreclaw, &st) != 0) {
		gint saved = errno;

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "cannot read %s to see whether it has %s: %s",
		            libreclaw, feature, g_strerror(saved));
		return FALSE;
	}

	key = g_strconcat(marker, "\n", libreclaw, NULL);

	/* A rebuild in place changes the size or the time, a mv the inode. */
	G_LOCK(probes);
	probe = probes != NULL ? g_hash_table_lookup(probes, key) : NULL;
	if (probe != NULL && probe->device == st.st_dev &&
	    probe->inode == st.st_ino && probe->size == (goffset)st.st_size &&
	    probe->mtime == (gint64)st.st_mtime) {
		*out_has = probe->has;
		G_UNLOCK(probes);
		return TRUE;
	}
	G_UNLOCK(probes);

	mapped = g_mapped_file_new(libreclaw, FALSE, &local);
	if (mapped == NULL &&
	    g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_ACCES)) {
		if (!ask_for_feature(libreclaw, marker, feature, out_has, error))
			return FALSE;
	} else if (mapped == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "cannot read %s to see whether it has %s: %s",
		            libreclaw, feature, local->message);
		return FALSE;
	} else {
		*out_has = bytes_contain(g_mapped_file_get_contents(mapped),
		                         g_mapped_file_get_length(mapped),
		                         marker);
	}

	G_LOCK(probes);
	if (probes == NULL)
		probes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
		                               g_free);
	probe = g_new0(Probe, 1);
	probe->device = st.st_dev;
	probe->inode = st.st_ino;
	probe->size = (goffset)st.st_size;
	probe->mtime = (gint64)st.st_mtime;
	probe->has = *out_has;
	g_hash_table_replace(probes, g_steal_pointer(&key), probe);
	G_UNLOCK(probes);

	return TRUE;
}

/* Whether @path is an executable itself and not a script around one. */
static gboolean
is_program(
	const gchar  *path,
	GError      **error
){
	gchar magic[4] = { 0 };
	gssize got;
	gint fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0) {
		gint saved = errno;

		/* One that cannot be read is asked, which a script cannot be. */
		if (saved == EACCES)
			return TRUE;

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "cannot read %s to see whether it has ai.mcp_config: %s",
		            path, g_strerror(saved));
		return FALSE;
	}

	got = read(fd, magic, sizeof magic);
	close(fd);
	if (got == (gssize)sizeof magic && memcmp(magic, "\177ELF", 4) == 0)
		return TRUE;

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
	            "%s is not a program but a script or something else, and "
	            "what it starts cannot be checked. "
	            "defaults.libreclaw_binary has to be the libreclaw program "
	            "itself; what a script sets for it belongs in the agent's "
	            "`env`", path);
	return FALSE;
}

gboolean
clawt_libreclaw_takes_mcp_config(
	const gchar  *libreclaw,
	gboolean     *out_takes,
	GError      **error
){
	g_return_val_if_fail(out_takes != NULL, FALSE);

	if (libreclaw == NULL) {
		*out_takes = lc_config_get_mcp_config != NULL;
		return TRUE;
	}

	*out_takes = FALSE;

	/* A script that names the key says nothing about what it starts. */
	if (!is_program(libreclaw, error))
		return FALSE;

	return clawt_libreclaw_contains(libreclaw, MCP_CONFIG_MARKER,
	                                "ai.mcp_config", out_takes, error);
}

gboolean
clawt_agent_launch_check_libreclaw(
	gboolean      confined,
	const gchar  *libreclaw,
	GError      **error
){
	gboolean takes = FALSE;

	if (!confined)
		return TRUE;

	/* Not known is not started: this is what the confinement rests on. */
	if (!clawt_libreclaw_takes_mcp_config(libreclaw, &takes, error)) {
		g_prefix_error(error, "computer.confine_tools: ");
		return FALSE;
	}

	if (takes)
		return TRUE;

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
	            "computer.confine_tools: %s does not know ai.mcp_config, so "
	            "the agent's CLI would also start what its computer leaves in "
	            "the workspace. Rebuild libreclaw from the version this "
	            "clawtilla is pinned to, or set defaults.libreclaw_binary to "
	            "one that has it",
	            libreclaw != NULL ? libreclaw
	                              : "the libreclaw built into clawtillad");
	return FALSE;
}
