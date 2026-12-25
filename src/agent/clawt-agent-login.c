/*
 * clawt-agent-login.c - A boxed agent's own copy of its CLI's login
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>

/* A credential larger than this is not one. */
#define CREDENTIAL_MAX (1024 * 1024)

/* A settings or account file larger than this is left out. */
#define SETTINGS_MAX (16 * 1024 * 1024)

/* A token longer than this is not taken from an agent. */
#define TOKEN_MAX (16 * 1024)

/* Claude Code shortens a longer transcript directory name with a hash. */
#define CLAUDE_SLUG_MAX (200)

/* A file monitor can miss a change (inotify limits); looked at this often. */
#define BACKSTOP_SECONDS (30)

/* ── What each CLI keeps in its login ────────────────────────────── */

/*
 * By name, and never "everything but": a file a CLI starts keeping next
 * year is not shown to an agent until somebody has looked at it.
 *
 *  - credential: the file the CLI signs in with, carried both ways.
 *  - only: the credential's members an agent is given; NULL for all.
 *    Claude Code keeps the operator's MCP servers' tokens in the same
 *    file, which are not the agent's.
 *  - files: settings, copied from the live login at every start.
 *  - once: copied when the agent has none, then the agent's own.
 *  - dirs: bound read-only from the live login.
 *  - every_file: a CLI whose credential file is not known by name: every
 *    regular file at the top is copied at every start, and nothing is
 *    carried back.
 */
typedef struct {
	const gchar        *cli;
	const gchar        *base;      /* the path's own name, NULL for any */
	const gchar        *credential;
	const gchar *const *only;
	const gchar *const *files;
	const gchar *const *once;
	const gchar *const *dirs;
	gboolean            every_file;
} Layout;

static const gchar *const CLAUDE_ONLY[] = {
	"claudeAiOauth", "organizationUuid", NULL
};
static const gchar *const CLAUDE_FILES[] = {
	"settings.json", "settings.local.json", "CLAUDE.md", NULL
};
static const gchar *const CLAUDE_DIRS[] = {
	"agents", "commands", "hooks", "local", "output-styles", "plugins",
	"rules", "skills", NULL
};
static const gchar *const CODEX_FILES[] = {
	"config.toml", "AGENTS.md", "AGENTS.override.md", NULL
};
static const gchar *const CODEX_ONCE[] = { "installation_id", NULL };
static const gchar *const CODEX_DIRS[] = {
	"bin", "packages", "plugins", "prompts", "rules", "skills", NULL
};
static const gchar *const GROK_FILES[] = {
	"config.toml", "managed_config.toml", "AGENTS.md", NULL
};
static const gchar *const GROK_ONCE[] = {
	"agent_id", "trusted_folders.toml", NULL
};
static const gchar *const GROK_DIRS[] = {
	"agents", "bin", "bundled", "commands", "downloads", "hooks",
	"installed-plugins", "rules", "skills", "vendor", NULL
};
static const gchar *const OPENCODE_FILES[] = {
	"opencode.json", "opencode.jsonc", "config.json", "tui.json",
	"AGENTS.md", NULL
};
static const gchar *const OPENCODE_DIRS[] = {
	"agent", "agents", "command", "commands", "mode", "modes", "plugin",
	"plugins", "skill", "skills", "themes", "tool", "tools", NULL
};
static const gchar *const CURSOR_FILES[] = {
	"cli-config.json", "AGENTS.md", NULL
};
static const gchar *const CURSOR_DIRS[] = {
	"agents", "commands", "rules", "skills", NULL
};
static const gchar *const GEMINI_DIRS[] = { "config", "skills", NULL };

/* claude-tmux is claude-code here; see layout_for(). */
static const Layout LAYOUTS[] = {
	{ "claude-code", NULL, ".credentials.json", CLAUDE_ONLY, CLAUDE_FILES,
	  NULL, CLAUDE_DIRS, FALSE },
	{ "codex-cli", NULL, "auth.json", NULL, CODEX_FILES, CODEX_ONCE,
	  CODEX_DIRS, FALSE },
	{ "grok-build", NULL, "auth.json", NULL, GROK_FILES, GROK_ONCE,
	  GROK_DIRS, FALSE },
	/*
	 * Three directories called opencode: settings, data, state.  The
	 * names below do not meet between them, so one row does for all.
	 */
	{ "opencode", NULL, "auth.json", NULL, OPENCODE_FILES, NULL,
	  OPENCODE_DIRS, FALSE },
	{ "cursor", ".cursor", NULL, NULL, CURSOR_FILES, NULL, CURSOR_DIRS,
	  FALSE },
	{ "cursor", NULL, "auth.json", NULL, NULL, NULL, NULL, FALSE },
	{ "antigravity", NULL, NULL, NULL, NULL, NULL, GEMINI_DIRS, TRUE },
};

/*
 * The members of a credential an agent's CLI may change in the live one:
 * the tokens and when they run out.  Everything else in there -- grok's
 * `oidc_issuer`, which says where the refresh token is *sent*, among
 * them -- stays the operator's.
 */
static const gchar *const TOKEN_MEMBERS[] = {
	"accessToken", "refreshToken", "expiresAt", "refreshTokenExpiresAt",
	"access_token", "refresh_token", "id_token", "expires_at",
	"last_refresh", "create_time",
	"access", "refresh", "expires",
	NULL
};

/* Members that say whose login it is. */
static const gchar *const IDENTITY_MEMBERS[] = {
	"accountUuid", "organizationUuid", "account_id", "accountId",
	"user_id", "principal_id", "team_id", "email", "oidc_issuer",
	"oidc_client_id", "auth_mode", "type",
	NULL
};

static const gchar *
cli_of(const gchar *provider)
{
	const gchar *cli = lc_provider_type_normalize(provider, "agent");

	return (g_strcmp0(cli, "claude-tmux") == 0) ? "claude-code" : cli;
}

static const Layout *
layout_for(const gchar *cli, const gchar *login)
{
	g_autofree gchar *base = g_path_get_basename(login);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(LAYOUTS); i++) {
		if (g_strcmp0(LAYOUTS[i].cli, cli) == 0 &&
		    (LAYOUTS[i].base == NULL ||
		     g_strcmp0(LAYOUTS[i].base, base) == 0))
			return &LAYOUTS[i];
	}

	return NULL;
}

const gchar *
clawt_login_nth_loaded_dir(const gchar *provider, const gchar *login,
                           guint nth)
{
	const gchar *cli = cli_of(provider);
	const Layout *layout;
	guint i;

	g_return_val_if_fail(login != NULL, NULL);

	layout = cli != NULL ? layout_for(cli, login) : NULL;
	if (layout == NULL)
		return NULL;

	for (i = 0; layout->dirs != NULL && layout->dirs[i] != NULL; i++) {
		if (i == nth)
			return layout->dirs[i];
	}

	return NULL;
}

/* ── The plan ────────────────────────────────────────────────────── */

typedef struct {
	gchar        *live;     /* what the CLI is told, as spelled */
	gchar        *mine;     /* the private one */
	const Layout *layout;
	gboolean      state;    /* Claude Code's account file, not a directory */
	gchar        *history;  /* the live transcripts of this workspace */
	gchar        *past;     /* private, over `projects` */
} Login;

struct _ClawtLoginPlan {
	gint       refs;
	gchar     *agent_id;
	gchar     *provider;
	gchar     *workspace;  /* canonical, nullable */
	gboolean   copy;       /* a rehearsal's */
	GPtrArray *logins;     /* Login*, owned */
};

static void
login_free(gpointer data)
{
	Login *login = data;

	g_free(login->live);
	g_free(login->mine);
	g_free(login->history);
	g_free(login->past);
	g_free(login);
}

gchar *
clawt_login_private_root(ClawtConfig *config, const gchar *agent_id)
{
	g_autofree gchar *state = NULL;

	g_return_val_if_fail(CLAWT_IS_CONFIG(config), NULL);

	state = clawt_config_get_path_value(config, "daemon.state_dir");
	if (state == NULL)
		state = clawt_expand_path("~/.clawtilla");

	return g_build_filename(state, "logins", agent_id, NULL);
}

gchar *
clawt_login_private_path(ClawtConfig *config, const gchar *agent_id,
                         guint index, const gchar *login)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *name = NULL;

	g_return_val_if_fail(agent_id != NULL, NULL);
	g_return_val_if_fail(login != NULL, NULL);

	root = clawt_login_private_root(config, agent_id);
	base = g_path_get_basename(login);

	/* Numbered: opencode's three directories have one name. */
	name = g_strdup_printf("%u-%s", index, base);

	return g_build_filename(root, name, NULL);
}

/* The directory Claude Code keeps a workspace's transcripts in. */
static gchar *
claude_slug(const gchar *workspace)
{
	gchar *slug = g_strdup(workspace);
	gchar *p;

	for (p = slug; *p != '\0'; p++) {
		/*
		 * One dash per UTF-16 unit is what the CLI writes; a path that
		 * is not ASCII is left to the private directory instead.
		 */
		if (!g_ascii_isalnum(*p))
			*p = '-';
	}

	return slug;
}

ClawtLoginPlan *
clawt_login_plan_new(ClawtAgentConfig *agent)
{
	ClawtConfig *fleet;
	ClawtLoginPlan *self;
	g_auto(GStrv) paths = NULL;
	g_autofree gchar *workspace = NULL;
	const gchar *provider;
	const gchar *cli;
	guint i;

	g_return_val_if_fail(agent != NULL, NULL);

	fleet = clawt_agent_config_get_config(agent);
	paths = clawt_agent_confine_login_paths(agent);

	if (fleet == NULL || paths == NULL || paths[0] == NULL)
		return NULL;

	provider = clawt_agent_config_get_string(agent, "model.provider");
	cli = cli_of(provider);
	workspace = clawt_agent_config_get_workspace(agent);

	self = g_new0(ClawtLoginPlan, 1);
	self->refs = 1;
	self->agent_id = g_strdup(clawt_agent_config_get_id(agent));
	self->provider = g_strdup(provider);
	self->workspace = (workspace != NULL)
		? clawt_canonicalize_missing(workspace) : NULL;
	self->copy = clawt_agent_config_get_rehearsal_id(agent) != NULL;
	self->logins = g_ptr_array_new_with_free_func(login_free);

	for (i = 0; paths[i] != NULL; i++) {
		Login *login = g_new0(Login, 1);

		login->live = g_strdup(paths[i]);
		login->mine = clawt_login_private_path(fleet, self->agent_id, i,
		                                       paths[i]);
		login->layout = layout_for(cli, paths[i]);
		login->state = g_strcmp0(cli, "claude-code") == 0 &&
		               g_str_has_suffix(paths[i], "/.claude.json");
		g_ptr_array_add(self->logins, login);

		if (g_strcmp0(cli, "claude-code") != 0 || login->state ||
		    self->copy)
			continue;

		/*
		 * Bound over the private directory by itself, so `projects` is
		 * a mount point in the box and cannot be moved aside and
		 * replaced with a link by the agent.
		 */
		login->past = g_strconcat(login->mine, "-projects", NULL);

		if (self->workspace != NULL &&
		    g_str_is_ascii(self->workspace) &&
		    strlen(self->workspace) <= CLAUDE_SLUG_MAX) {
			g_autofree gchar *slug = claude_slug(self->workspace);

			login->history = g_build_filename(login->live, "projects",
			                                  slug, NULL);
		}
	}

	return self;
}

ClawtLoginPlan *
clawt_login_plan_ref(ClawtLoginPlan *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	g_atomic_int_inc(&self->refs);

	return self;
}

void
clawt_login_plan_unref(ClawtLoginPlan *self)
{
	if (self == NULL || !g_atomic_int_dec_and_test(&self->refs))
		return;

	g_free(self->agent_id);
	g_free(self->provider);
	g_free(self->workspace);
	g_ptr_array_unref(self->logins);
	g_free(self);
}

/* ── Files ───────────────────────────────────────────────────────── */

/*
 * A regular file's contents, at most @max bytes, or NULL.
 *
 * With @trusted FALSE the file is the agent's: a link is not followed,
 * because it would name whatever the agent chose, and neither a FIFO nor
 * a device is waited on.
 */
static gchar *
read_file(const gchar *path, gboolean trusted, gsize max, gsize *length,
          struct stat *st)
{
	g_autoptr(GByteArray) bytes = g_byte_array_new();
	struct stat local;
	guint8 buffer[16384];
	gssize got;
	gint fd;

	if (st == NULL)
		st = &local;

	fd = g_open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY |
	                  (trusted ? 0 : O_NOFOLLOW), 0);
	if (fd < 0)
		return NULL;

	if (fstat(fd, st) != 0 || !S_ISREG(st->st_mode)) {
		close(fd);
		return NULL;
	}

	for (;;) {
		got = read(fd, buffer, sizeof(buffer));
		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		if (bytes->len + (gsize)got > max) {
			got = -1;
			break;
		}
		g_byte_array_append(bytes, buffer, (guint)got);
	}

	close(fd);

	if (got < 0)
		return NULL;

	if (length != NULL)
		*length = bytes->len;
	g_byte_array_append(bytes, (const guint8 *)"", 1);

	return (gchar *)g_byte_array_free(g_steal_pointer(&bytes), FALSE);
}

/*
 * Replaces @path by a rename, so a link the agent left there is replaced
 * and not written through, and nobody reads half a token.
 */
static gboolean
write_file(const gchar *path, const gchar *text, gssize length,
           GError **error)
{
	return g_file_set_contents_full(path, text, length,
	                                G_FILE_SET_CONTENTS_CONSISTENT, 0600,
	                                error);
}

/* A place in a private directory something will be mounted on. */
static void
make_mount_point(const gchar *path)
{
	struct stat st;

	/*
	 * bwrap follows a link at a mount point, so one the agent left would
	 * have it make a directory wherever the link says.
	 */
	if (lstat(path, &st) == 0) {
		if (S_ISDIR(st.st_mode))
			return;
		if (g_unlink(path) != 0)
			g_warning("cannot clear %s: %s", path, g_strerror(errno));
	}

	if (g_mkdir(path, 0700) != 0)
		g_warning("cannot make %s: %s", path, g_strerror(errno));
}

/* ── Claude Code's account file ──────────────────────────────────── */

static JsonNode *
parse_object(const gchar *text, gssize length)
{
	g_autoptr(JsonParser) parser = json_parser_new_immutable();
	JsonNode *root;

	if (text == NULL ||
	    !json_parser_load_from_data(parser, text, length, NULL))
		return NULL;

	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root) ||
	    json_node_get_object(root) == NULL)
		return NULL;

	return json_node_ref(root);
}

/* An object of our own with the members of @node; values are shared. */
static JsonObject *
thaw(JsonNode *node)
{
	JsonObject *from = json_node_get_object(node);
	JsonObject *out = json_object_new();
	g_autoptr(GList) names = json_object_get_members(from);
	GList *l;

	for (l = names; l != NULL; l = l->next)
		json_object_set_member(out, l->data,
			json_node_copy(json_object_get_member(from, l->data)));

	return out;
}

static gchar *
object_text(JsonObject *object)
{
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);

	json_node_set_object(node, object);
	json_generator_set_root(generator, node);

	return json_generator_to_data(generator, NULL);
}

gchar *
clawt_login_claude_state_without_servers(const gchar *text, gsize length,
                                         const gchar *workspace)
{
	g_autoptr(JsonNode) node = parse_object(text, (gssize)length);
	g_autoptr(JsonObject) root = NULL;
	JsonNode *projects;

	if (node == NULL)
		return g_strdup("{}\n");

	root = thaw(node);
	json_object_remove_member(root, "mcpServers");

	projects = json_object_get_member(root, "projects");
	if (projects != NULL && JSON_NODE_HOLDS_OBJECT(projects)) {
		JsonObject *kept = json_object_new();
		JsonObject *from = json_node_get_object(projects);
		g_autoptr(GList) names = json_object_get_members(from);
		GList *l;

		for (l = names; l != NULL; l = l->next) {
			JsonNode *one = json_object_get_member(from, l->data);
			JsonObject *clean;

			/* Where else the operator works is not the agent's. */
			if (!JSON_NODE_HOLDS_OBJECT(one) ||
			    (workspace != NULL &&
			     g_strcmp0(l->data, workspace) != 0))
				continue;

			clean = thaw(one);
			json_object_remove_member(clean, "mcpServers");
			json_object_set_object_member(kept, l->data, clean);
		}

		json_object_set_object_member(root, "projects", kept);
	}

	return object_text(root);
}

/*
 * The agent's own account file: made from the live one once, and after
 * that its own, but for who is signed in.
 */
static void
prepare_claude_state(ClawtLoginPlan *self, const gchar *live,
                     const gchar *mine)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) theirs = NULL;
	g_autoptr(JsonNode) ours = NULL;
	g_autoptr(JsonObject) out = NULL;
	g_autofree gchar *live_text = NULL;
	g_autofree gchar *mine_text = NULL;
	g_autofree gchar *text = NULL;
	JsonNode *account;
	gsize length = 0;

	live_text = read_file(live, TRUE, SETTINGS_MAX, &length, NULL);
	if (live_text == NULL)
		return;

	theirs = parse_object(live_text, (gssize)length);
	if (theirs == NULL)
		return;

	mine_text = read_file(mine, FALSE, SETTINGS_MAX, NULL, NULL);
	ours = parse_object(mine_text, -1);

	if (ours == NULL) {
		text = clawt_login_claude_state_without_servers(
			live_text, length, self->workspace);
	} else {
		JsonNode *now = json_object_get_member(
			json_node_get_object(ours), "oauthAccount");

		account = json_object_get_member(json_node_get_object(theirs),
		                                 "oauthAccount");
		if (account == NULL ||
		    (now != NULL && json_node_equal(now, account)))
			return;

		out = thaw(ours);
		json_object_set_member(out, "oauthAccount",
		                       json_node_copy(account));
		text = object_text(out);
	}

	if (!write_file(mine, text, -1, &error))
		g_warning("agent %s: its own %s could not be written: %s",
		          self->agent_id, live, error->message);
}

/* ── The credential ──────────────────────────────────────────────── */

/* @live as an agent is given it: with only the members in @only. */
static gchar *
credential_for_agent(const Layout *layout, const gchar *live)
{
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(JsonObject) out = NULL;
	guint i;

	if (layout->only == NULL)
		return g_strdup(live);

	node = parse_object(live, -1);
	if (node == NULL)
		return NULL;

	out = json_object_new();
	for (i = 0; layout->only[i] != NULL; i++) {
		JsonNode *member = json_object_get_member(
			json_node_get_object(node), layout->only[i]);

		if (member != NULL)
			json_object_set_member(out, layout->only[i],
			                       json_node_copy(member));
	}

	return object_text(out);
}

static gboolean
is_string(JsonNode *node)
{
	return JSON_NODE_HOLDS_VALUE(node) &&
	       json_node_get_value_type(node) == G_TYPE_STRING;
}

/* Whether @theirs is signed in as somebody other than @live is. */
static gboolean
names_another_account(JsonObject *live, JsonObject *theirs, guint depth)
{
	g_autoptr(GList) names = json_object_get_members(live);
	GList *l;

	for (l = names; l != NULL && depth < 6; l = l->next) {
		JsonNode *a = json_object_get_member(live, l->data);
		JsonNode *b = json_object_get_member(theirs, l->data);

		if (b == NULL)
			continue;

		if (JSON_NODE_HOLDS_OBJECT(a) && JSON_NODE_HOLDS_OBJECT(b)) {
			if (names_another_account(json_node_get_object(a),
			                          json_node_get_object(b), depth + 1))
				return TRUE;
		} else if (g_strv_contains(IDENTITY_MEMBERS, l->data) &&
		           is_string(a) && !json_node_equal(a, b)) {
			return TRUE;
		}
	}

	return FALSE;
}

/* A copy of @live with @theirs' tokens; @changed when one differed. */
static JsonObject *
merge_tokens(JsonObject *live, JsonObject *theirs, guint depth,
             gboolean *changed)
{
	JsonObject *out = json_object_new();
	g_autoptr(GList) names = json_object_get_members(live);
	GList *l;

	for (l = names; l != NULL; l = l->next) {
		JsonNode *a = json_object_get_member(live, l->data);
		JsonNode *b = json_object_get_member(theirs, l->data);

		if (b != NULL && depth < 6 && JSON_NODE_HOLDS_OBJECT(a) &&
		    JSON_NODE_HOLDS_OBJECT(b)) {
			json_object_set_object_member(out, l->data, merge_tokens(
				json_node_get_object(a), json_node_get_object(b),
				depth + 1, changed));
			continue;
		}

		if (b != NULL && g_strv_contains(TOKEN_MEMBERS, l->data) &&
		    JSON_NODE_HOLDS_VALUE(a) && JSON_NODE_HOLDS_VALUE(b) &&
		    json_node_get_value_type(a) == json_node_get_value_type(b) &&
		    !json_node_equal(a, b) &&
		    (!is_string(b) || (*json_node_get_string(b) != '\0' &&
		                       strlen(json_node_get_string(b)) <=
		                           TOKEN_MAX))) {
			*changed = TRUE;
			a = b;
		}

		json_object_set_member(out, l->data, json_node_copy(a));
	}

	return out;
}

static gchar *
merge_credential(const Layout *layout, const gchar *live,
                 const gchar *theirs, GError **error)
{
	g_autoptr(JsonNode) a = parse_object(live, -1);
	g_autoptr(JsonNode) b = parse_object(theirs, -1);
	g_autoptr(JsonObject) out = NULL;
	gboolean changed = FALSE;

	/* Half a file, or none: the next look has the whole of it. */
	if (a == NULL || b == NULL)
		return NULL;

	if (layout->only != NULL) {
		JsonObject *few = json_object_new();
		guint i;

		for (i = 0; layout->only[i] != NULL; i++) {
			JsonNode *member = json_object_get_member(
				json_node_get_object(b), layout->only[i]);

			if (member != NULL)
				json_object_set_member(few, layout->only[i],
				                       json_node_copy(member));
		}
		json_node_unref(b);
		b = json_node_new(JSON_NODE_OBJECT);
		json_node_take_object(b, few);
	}

	if (names_another_account(json_node_get_object(a),
	                          json_node_get_object(b), 0)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
		                    "it is signed in to another account");
		return NULL;
	}

	out = merge_tokens(json_node_get_object(a), json_node_get_object(b), 0,
	                   &changed);

	return changed ? object_text(out) : NULL;
}

gchar *
clawt_login_merge_credential(const gchar *provider, const gchar *live,
                             const gchar *theirs, GError **error)
{
	const gchar *cli = cli_of(provider);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(LAYOUTS); i++) {
		if (g_strcmp0(LAYOUTS[i].cli, cli) == 0 &&
		    LAYOUTS[i].credential != NULL)
			return merge_credential(&LAYOUTS[i], live, theirs, error);
	}

	return NULL;
}

/*
 * One credential on both sides, and what each held when last looked at.
 * With nothing remembered, the newer file is the one that changed.
 */
typedef struct {
	const gchar  *agent_id;    /* the plan's */
	const Layout *layout;
	gchar        *live;        /* resolved: a rename keeps a link a link */
	gchar        *mine;
	gchar        *seen_live;   /* checksums, NULL before the first look */
	gchar        *seen_mine;
	GFileMonitor *live_monitor;
	GFileMonitor *mine_monitor;
} Pair;

static void
pair_free(gpointer data)
{
	Pair *pair = data;

	if (pair->live_monitor != NULL)
		g_file_monitor_cancel(pair->live_monitor);
	if (pair->mine_monitor != NULL)
		g_file_monitor_cancel(pair->mine_monitor);
	g_clear_object(&pair->live_monitor);
	g_clear_object(&pair->mine_monitor);
	g_free(pair->live);
	g_free(pair->mine);
	g_free(pair->seen_live);
	g_free(pair->seen_mine);
	g_free(pair);
}

static Pair *
pair_new(ClawtLoginPlan *plan, Login *login)
{
	Pair *pair;
	g_autofree gchar *live = NULL;

	if (plan->copy || login->state || login->layout == NULL ||
	    login->layout->credential == NULL)
		return NULL;

	live = g_build_filename(login->live, login->layout->credential, NULL);

	pair = g_new0(Pair, 1);
	pair->agent_id = plan->agent_id;
	pair->layout = login->layout;
	pair->live = clawt_canonicalize_missing(live);
	pair->mine = g_build_filename(login->mine, login->layout->credential,
	                              NULL);

	return pair;
}

static gchar *
checksum(const gchar *text)
{
	return (text != NULL)
		? g_compute_checksum_for_string(G_CHECKSUM_SHA256, text, -1)
		: g_strdup("");
}

static gint
newer(const struct stat *a, const struct stat *b)
{
	if (a->st_mtim.tv_sec != b->st_mtim.tv_sec)
		return a->st_mtim.tv_sec > b->st_mtim.tv_sec ? 1 : -1;
	if (a->st_mtim.tv_nsec != b->st_mtim.tv_nsec)
		return a->st_mtim.tv_nsec > b->st_mtim.tv_nsec ? 1 : -1;
	return 0;
}

/* The start's own look and the thread's never interleave. */
static GMutex pair_lock;

/*
 * Brings the two together.  Returns TRUE when the live credential was
 * changed, so the other agents on it are due a look.
 */
static gboolean
pair_sync(Pair *pair)
{
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&pair_lock);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *live = NULL;
	g_autofree gchar *mine = NULL;
	g_autofree gchar *live_sum = NULL;
	g_autofree gchar *mine_sum = NULL;
	struct stat live_st;
	struct stat mine_st;
	gboolean from_agent;
	gboolean wrote = FALSE;

	live = read_file(pair->live, TRUE, CREDENTIAL_MAX, NULL, &live_st);
	mine = read_file(pair->mine, FALSE, CREDENTIAL_MAX, NULL, &mine_st);
	live_sum = checksum(live);
	mine_sum = checksum(mine);

	if (g_strcmp0(live_sum, pair->seen_live) == 0 &&
	    g_strcmp0(mine_sum, pair->seen_mine) == 0)
		return FALSE;

	/*
	 * Signed out on the live side: nothing to give and nothing an agent
	 * may add, so the agent's is taken away with it.
	 */
	if (live == NULL) {
		if (mine != NULL && g_unlink(pair->mine) != 0)
			g_warning("agent %s: its credential could not be removed: %s",
			          pair->agent_id, g_strerror(errno));
		goto remember;
	}

	/* One of them half written: the write's end is another look. */
	{
		g_autoptr(JsonNode) whole = parse_object(live, -1);

		if (whole == NULL)
			return FALSE;
	}

	if (mine == NULL)
		from_agent = FALSE;
	else if (pair->seen_live == NULL)
		from_agent = newer(&mine_st, &live_st) > 0;
	else if (g_strcmp0(live_sum, pair->seen_live) == 0)
		from_agent = TRUE;
	else if (g_strcmp0(mine_sum, pair->seen_mine) == 0)
		from_agent = FALSE;
	else
		from_agent = newer(&mine_st, &live_st) > 0;

	if (from_agent) {
		g_autoptr(JsonNode) whole = parse_object(mine, -1);
		g_autofree gchar *merged = NULL;

		if (whole == NULL)
			return FALSE;

		merged = merge_credential(pair->layout, live, mine, &error);

		if (error != NULL) {
			g_warning("agent %s: the login its CLI left was not taken: "
			          "%s; it has its account's own again", pair->agent_id,
			          error->message);
			g_clear_error(&error);
		} else if (merged == NULL) {
			goto remember;
		} else if (write_file(pair->live, merged, -1, &error)) {
			g_message("agent %s refreshed its login's token",
			          pair->agent_id);
			g_free(live_sum);
			live_sum = checksum(merged);
			wrote = TRUE;
			goto remember;
		} else {
			g_warning("agent %s: the token its CLI refreshed could not be "
			          "saved to %s: %s", pair->agent_id, pair->live,
			          error->message);
			return FALSE;
		}
	}

	/* The live one, given to the agent. */
	{
		g_autofree gchar *given = credential_for_agent(pair->layout, live);

		if (given != NULL && g_strcmp0(given, mine) != 0) {
			struct timespec times[2];

			if (!write_file(pair->mine, given, -1, &error)) {
				g_warning("agent %s: it could not be given its login: %s",
				          pair->agent_id, error->message);
				return FALSE;
			}

			/* As old as what it was made from, for the next start. */
			times[0] = live_st.st_mtim;
			times[1] = live_st.st_mtim;
			utimensat(AT_FDCWD, pair->mine, times, AT_SYMLINK_NOFOLLOW);
			g_free(mine_sum);
			mine_sum = checksum(given);
		}
	}

remember:
	g_free(pair->seen_live);
	g_free(pair->seen_mine);
	pair->seen_live = g_steal_pointer(&live_sum);
	pair->seen_mine = g_steal_pointer(&mine_sum);

	return wrote;
}

/* ── Before a start ──────────────────────────────────────────────── */

static void
copy_settings_file(ClawtLoginPlan *self, Login *login, const gchar *name,
                   gboolean once)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *from = g_build_filename(login->live, name, NULL);
	g_autofree gchar *to = g_build_filename(login->mine, name, NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *now = NULL;
	gsize length = 0;
	gsize now_length = 0;

	now = read_file(to, FALSE, SETTINGS_MAX, &now_length, NULL);
	if (once && now != NULL)
		return;

	text = read_file(from, TRUE, SETTINGS_MAX, &length, NULL);

	if (text == NULL) {
		/* Taken out of the live login: out of the agent's as well. */
		if (!once && now != NULL &&
		    !g_file_test(from, G_FILE_TEST_EXISTS))
			g_unlink(to);
		return;
	}

	if (now != NULL && now_length == length &&
	    memcmp(now, text, length) == 0)
		return;

	if (!write_file(to, text, (gssize)length, &error))
		g_warning("agent %s: %s could not be copied for it: %s",
		          self->agent_id, from, error->message);
}

static void
copy_every_file(ClawtLoginPlan *self, Login *login)
{
	g_autoptr(GDir) dir = g_dir_open(login->live, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *path = g_build_filename(login->live, name, NULL);

		if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
			copy_settings_file(self, login, name, FALSE);
	}
}

static gboolean
make_dir(const gchar *path, GError **error)
{
	if (g_mkdir_with_parents(path, 0700) == 0 &&
	    g_file_test(path, G_FILE_TEST_IS_DIR))
		return TRUE;

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
	            "the agent's own login directory %s cannot be made: %s",
	            path, g_strerror(errno));
	return FALSE;
}

gboolean
clawt_login_plan_prepare(ClawtLoginPlan *self, GError **error)
{
	guint i;
	guint j;

	g_return_val_if_fail(self != NULL, FALSE);

	if (self->copy)
		return TRUE;

	for (i = 0; i < self->logins->len; i++) {
		Login *login = g_ptr_array_index(self->logins, i);
		const Layout *layout = login->layout;
		Pair *pair;

		if (login->state) {
			g_autofree gchar *parent = g_path_get_dirname(login->mine);

			if (!make_dir(parent, error))
				return FALSE;
			prepare_claude_state(self, login->live, login->mine);
			continue;
		}

		if (!make_dir(login->mine, error) ||
		    (login->past != NULL && !make_dir(login->past, error)))
			return FALSE;

		if (login->past != NULL) {
			g_autofree gchar *over = g_build_filename(login->mine,
			                                          "projects", NULL);
			g_autofree gchar *a = g_build_filename(login->live,
			                                       ".claude.json", NULL);
			g_autofree gchar *b = g_build_filename(login->mine,
			                                       ".claude.json", NULL);

			make_mount_point(over);

			/* An account's directory holds the account file as well. */
			prepare_claude_state(self, a, b);

			if (login->history != NULL &&
			    g_file_test(login->live, G_FILE_TEST_IS_DIR)) {
				g_autofree gchar *slug = g_path_get_basename(
					login->history);
				g_autofree gchar *under = g_build_filename(
					login->past, slug, NULL);

				g_mkdir_with_parents(login->history, 0700);
				make_mount_point(under);
			}
		}

		if (layout == NULL)
			continue;

		for (j = 0; layout->files != NULL && layout->files[j] != NULL; j++)
			copy_settings_file(self, login, layout->files[j], FALSE);

		for (j = 0; layout->once != NULL && layout->once[j] != NULL; j++)
			copy_settings_file(self, login, layout->once[j], TRUE);

		if (layout->every_file)
			copy_every_file(self, login);

		for (j = 0; layout->dirs != NULL && layout->dirs[j] != NULL; j++) {
			g_autofree gchar *from = g_build_filename(
				login->live, layout->dirs[j], NULL);
			g_autofree gchar *over = g_build_filename(
				login->mine, layout->dirs[j], NULL);

			if (g_file_test(from, G_FILE_TEST_IS_DIR))
				make_mount_point(over);
		}

		pair = pair_new(self, login);
		if (pair != NULL) {
			pair_sync(pair);
			pair_free(pair);
		}
	}

	return TRUE;
}

void
clawt_login_plan_add_binds(ClawtLoginPlan *self, ClawtSandbox *sandbox)
{
	guint i;
	guint j;

	g_return_if_fail(self != NULL);
	g_return_if_fail(CLAWT_IS_SANDBOX(sandbox));

	for (i = 0; i < self->logins->len; i++) {
		Login *login = g_ptr_array_index(self->logins, i);
		const Layout *layout = login->layout;

		/*
		 * Not there: the CLI starts signed out.  Never replaced by the
		 * live login.
		 */
		if (!g_file_test(login->mine, G_FILE_TEST_EXISTS))
			continue;

		clawt_sandbox_add_bind(sandbox, login->mine, login->live, TRUE);

		/* A rehearsal's copy has everything in its own directory. */
		if (self->copy || login->state)
			continue;

		if (login->past != NULL &&
		    g_file_test(login->past, G_FILE_TEST_IS_DIR)) {
			g_autofree gchar *over = g_build_filename(login->live,
			                                          "projects", NULL);

			clawt_sandbox_add_bind(sandbox, login->past, over, TRUE);

			if (login->history != NULL &&
			    g_file_test(login->history, G_FILE_TEST_IS_DIR))
				clawt_sandbox_add_bind(sandbox, login->history,
				                       login->history, TRUE);
		}

		for (j = 0; layout != NULL && layout->dirs != NULL &&
		            layout->dirs[j] != NULL; j++) {
			g_autofree gchar *from = g_build_filename(
				login->live, layout->dirs[j], NULL);

			if (g_file_test(from, G_FILE_TEST_IS_DIR))
				clawt_sandbox_add_bind(sandbox, from, from, FALSE);
		}
	}
}

/* ── While agents run ────────────────────────────────────────────── */

typedef struct {
	ClawtLoginPlan *plan;
	GPtrArray      *pairs;   /* Pair*, owned */
} Watch;

/*
 * Everything but the context and the thread belongs to the thread.
 */
struct _ClawtLoginSync {
	GThread      *thread;
	GMainContext *context;
	GMainLoop    *loop;
	GHashTable   *watches;   /* agent id -> Watch*, owned */
};

static void
watch_free(gpointer data)
{
	Watch *watch = data;

	g_ptr_array_unref(watch->pairs);
	clawt_login_plan_unref(watch->plan);
	g_free(watch);
}

/*
 * Every pair, and again for as long as one changed a live credential:
 * the others on it are given it before they need it.  A round changes a
 * live file only from a private one that differed, so it ends; the count
 * is for an agent that writes without stopping.
 */
static void
sync_all(ClawtLoginSync *self)
{
	guint round;

	for (round = 0; round < 4; round++) {
		gboolean again = FALSE;
		GHashTableIter iter;
		gpointer value;
		guint i;

		g_hash_table_iter_init(&iter, self->watches);
		while (g_hash_table_iter_next(&iter, NULL, &value)) {
			Watch *watch = value;

			for (i = 0; i < watch->pairs->len; i++)
				again |= pair_sync(g_ptr_array_index(watch->pairs, i));
		}

		if (!again)
			return;
	}
}

static void
on_credential_changed(GFileMonitor *monitor, GFile *file, GFile *other,
                      GFileMonitorEvent event, gpointer user_data)
{
	(void)monitor;
	(void)file;
	(void)other;

	if (event == G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED)
		return;

	sync_all(user_data);
}

static gboolean
on_backstop(gpointer user_data)
{
	sync_all(user_data);

	return G_SOURCE_CONTINUE;
}

static GFileMonitor *
monitor_new(ClawtLoginSync *self, const gchar *path)
{
	g_autoptr(GFile) file = g_file_new_for_path(path);
	GFileMonitor *monitor = g_file_monitor_file(
		file, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);

	/* None to be had: the backstop looks instead. */
	if (monitor == NULL)
		return NULL;

	g_file_monitor_set_rate_limit(monitor, 50);
	g_signal_connect(monitor, "changed",
	                 G_CALLBACK(on_credential_changed), self);

	return monitor;
}

static gpointer
sync_thread(gpointer data)
{
	ClawtLoginSync *self = data;
	GSource *backstop = g_timeout_source_new_seconds(BACKSTOP_SECONDS);

	/* The monitors take the context that is the thread's. */
	g_main_context_push_thread_default(self->context);
	g_source_set_callback(backstop, on_backstop, self, NULL);
	g_source_attach(backstop, self->context);

	g_main_loop_run(self->loop);

	sync_all(self);
	g_source_destroy(backstop);
	g_source_unref(backstop);
	g_hash_table_remove_all(self->watches);

	/* What a cancelled monitor still has queued holds it. */
	while (g_main_context_iteration(self->context, FALSE))
		;
	g_main_context_pop_thread_default(self->context);

	return NULL;
}

ClawtLoginSync *
clawt_login_sync_new(void)
{
	ClawtLoginSync *self = g_new0(ClawtLoginSync, 1);

	self->context = g_main_context_new();
	self->loop = g_main_loop_new(self->context, FALSE);
	self->watches = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                      watch_free);
	self->thread = g_thread_new("clawt-logins", sync_thread, self);

	return self;
}

typedef struct {
	ClawtLoginSync *sync;
	ClawtLoginPlan *plan;      /* to watch, or NULL */
	gchar          *agent_id;  /* to stop watching */
	GMutex          lock;
	GCond           cond;
	gboolean        done;
} Ask;

static gboolean
on_ask(gpointer user_data)
{
	Ask *ask = user_data;
	ClawtLoginSync *self = ask->sync;

	if (ask->plan != NULL) {
		Watch *watch = g_new0(Watch, 1);
		guint i;

		watch->plan = ask->plan;
		watch->pairs = g_ptr_array_new_with_free_func(pair_free);

		for (i = 0; i < watch->plan->logins->len; i++) {
			Pair *pair = pair_new(watch->plan,
				g_ptr_array_index(watch->plan->logins, i));

			if (pair == NULL)
				continue;

			pair->live_monitor = monitor_new(self, pair->live);
			pair->mine_monitor = monitor_new(self, pair->mine);
			g_ptr_array_add(watch->pairs, pair);
		}

		g_hash_table_replace(self->watches,
		                     g_strdup(watch->plan->agent_id), watch);
		/* What changed between the start's look and the monitors. */
		sync_all(self);
		g_free(ask);

		return G_SOURCE_REMOVE;
	}

	/* A token it refreshed a moment ago is the live login's too. */
	sync_all(self);
	g_hash_table_remove(self->watches, ask->agent_id);

	g_mutex_lock(&ask->lock);
	ask->done = TRUE;
	g_cond_signal(&ask->cond);
	g_mutex_unlock(&ask->lock);

	return G_SOURCE_REMOVE;
}

static void
ask_thread(ClawtLoginSync *self, Ask *ask)
{
	GSource *source = g_idle_source_new();

	ask->sync = self;
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, on_ask, ask, NULL);
	g_source_attach(source, self->context);
	g_source_unref(source);
}

void
clawt_login_sync_watch(ClawtLoginSync *self, ClawtLoginPlan *plan)
{
	Ask *ask;

	g_return_if_fail(self != NULL);
	g_return_if_fail(plan != NULL);

	if (plan->copy)
		return;

	ask = g_new0(Ask, 1);
	ask->plan = clawt_login_plan_ref(plan);
	ask_thread(self, ask);
}

void
clawt_login_sync_unwatch(ClawtLoginSync *self, const gchar *agent_id)
{
	Ask ask = { 0 };

	g_return_if_fail(self != NULL);
	g_return_if_fail(agent_id != NULL);

	ask.agent_id = (gchar *)agent_id;
	g_mutex_init(&ask.lock);
	g_cond_init(&ask.cond);
	ask_thread(self, &ask);

	g_mutex_lock(&ask.lock);
	while (!ask.done)
		g_cond_wait(&ask.cond, &ask.lock);
	g_mutex_unlock(&ask.lock);

	g_mutex_clear(&ask.lock);
	g_cond_clear(&ask.cond);
}

static gboolean
on_quit(gpointer user_data)
{
	ClawtLoginSync *self = user_data;

	g_main_loop_quit(self->loop);

	return G_SOURCE_REMOVE;
}

void
clawt_login_sync_free(ClawtLoginSync *self)
{
	GSource *source;

	if (self == NULL)
		return;

	/*
	 * Asked from the loop itself: a quit before the thread has reached
	 * g_main_loop_run() is forgotten by it.  Behind any watch asked for.
	 */
	source = g_idle_source_new();
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, on_quit, self, NULL);
	g_source_attach(source, self->context);
	g_source_unref(source);

	g_thread_join(self->thread);
	g_hash_table_unref(self->watches);
	g_main_loop_unref(self->loop);
	g_main_context_unref(self->context);
	g_free(self);
}
