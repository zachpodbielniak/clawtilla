/*
 * test-matrix-state.c - Encrypted Matrix agents: config, refusal, keys
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #475.  libreclaw's matrix-glib channel (encrypted rooms) is in
 * the libreclaw executable only (decision 0b6f1393), so clawtilla:
 *
 *   - renders the channel's keys from the matrix integration, with the
 *     trust defaults of decision e21e4fd3 written out;
 *   - refuses a value libreclaw would refuse, and the channel on an
 *     embedded agent, naming the fix;
 *   - knows where libreclaw keeps the agent's crypto state -- the same
 *     place libreclaw computes from the rendered config -- and that a
 *     confined agent's box has it writable;
 *   - deletes it through `libreclaw matrix-forget`, on a worker, bounded.
 */

#include <clawtilla.h>
#include <yaml-glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "clawt-test-util.h"

typedef struct {
	gchar       *dir;
	gchar       *state;
	ClawtConfig *config;
} Fixture;

/*
 * A fleet of one agent, "cipher", whose state directory is real: a
 * render writes files there for some providers.
 */
static void
fixture_setup(Fixture *fixture, const gchar *body)
{
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-mx-XXXXXX", NULL);
	fixture->state = g_build_filename(fixture->dir, "state", "agents",
	                                  "cipher", NULL);
	g_assert_cmpint(g_mkdir_with_parents(fixture->state, 0700), ==, 0);

	yaml = g_strdup_printf(
		"daemon:\n"
		"  state_dir: \"%s/state\"\n"
		"defaults:\n"
		"  workspace_root: \"%s/agents\"\n"
		"%s",
		fixture->dir, fixture->dir, body);

	fixture->config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);
	g_assert_nonnull(fixture->config);
}

static void
fixture_teardown(Fixture *fixture)
{
	g_clear_object(&fixture->config);
	clawt_test_remove_tree(fixture->dir);
	g_clear_pointer(&fixture->dir, g_free);
	g_clear_pointer(&fixture->state, g_free);
}

static gchar *
render(Fixture *fixture, GError **error)
{
	ClawtAgentConfig *agent = clawt_config_get_agent(fixture->config,
	                                                 "cipher");

	g_assert_nonnull(agent);

	return clawt_config_render_agent(fixture->config, agent,
	                                 "/run/agents.sock", fixture->state,
	                                 error);
}

/* A scalar under the rendered document's @section.@key, or NULL. */
static gchar *
rendered_value(const gchar *yaml, const gchar *section, const gchar *sub,
               const gchar *key)
{
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) error = NULL;
	YamlNode *node;

	g_assert_true(yaml_parser_load_from_data(parser, yaml, -1, &error));
	g_assert_no_error(error);

	node = yaml_parser_get_root(parser);
	g_assert_nonnull(node);
	node = yaml_mapping_get_member(yaml_node_get_mapping(node), section);

	if (node != NULL && sub != NULL)
		node = yaml_mapping_get_member(yaml_node_get_mapping(node), sub);

	if (node == NULL)
		return NULL;

	node = yaml_mapping_get_member(yaml_node_get_mapping(node), key);

	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SCALAR)
		return NULL;

	return g_strdup(yaml_node_get_string(node));
}

/* The shared Matrix instance every config test starts from. */
#define MATRIX_INSTANCE \
	"integrations:\n" \
	"  - name: home\n" \
	"    type: matrix\n" \
	"    scope: selected\n" \
	"    agents: [cipher]\n" \
	"    homeserver: https://matrix.example.org\n" \
	"    user_id: \"@cipher:example.org\"\n"

/* ── Rendering ───────────────────────────────────────────────────── */

/*
 * encryption: true reaches channels.matrix, with the trust keys at
 * clawtilla's defaults (verified, unverified) although the integration does
 * not set them, and device_id as written.
 */
static void
test_render_encrypted_defaults(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *encryption = NULL;
	g_autofree gchar *share = NULL;
	g_autofree gchar *accept = NULL;
	g_autofree gchar *device = NULL;
	g_autofree gchar *backend = NULL;

	fixture_setup(&fixture,
		MATRIX_INSTANCE
		"    encryption: true\n"
		"    device_id: ABCDEFGHIJ\n"
		"agents:\n"
		"  - id: cipher\n");

	yaml = render(&fixture, &error);
	g_assert_no_error(error);
	g_assert_nonnull(yaml);

	encryption = rendered_value(yaml, "channels", "matrix", "encryption");
	share = rendered_value(yaml, "channels", "matrix", "encryption_share");
	accept = rendered_value(yaml, "channels", "matrix", "encryption_accept");
	device = rendered_value(yaml, "channels", "matrix", "device_id");
	backend = rendered_value(yaml, "channels", "matrix", "backend");

	g_assert_cmpstr(encryption, ==, "true");
	/* Strict since 0.96.0 (VENTURE #806), as libreclaw 0.45.0's own. */
	g_assert_cmpstr(share, ==, "verified");
	g_assert_cmpstr(accept, ==, "unverified");
	g_assert_cmpstr(device, ==, "ABCDEFGHIJ");
	/* Not written: libreclaw's own default stands. */
	g_assert_null(backend);

	fixture_teardown(&fixture);
}

/* The strict pair, written, is rendered as written. */
static void
test_render_strict_kept(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *share = NULL;
	g_autofree gchar *accept = NULL;
	g_autofree gchar *backend = NULL;

	fixture_setup(&fixture,
		MATRIX_INSTANCE
		"    backend: matrix-glib\n"
		"    encryption_share: verified\n"
		"    encryption_accept: verified\n"
		"agents:\n"
		"  - id: cipher\n");

	yaml = render(&fixture, &error);
	g_assert_no_error(error);

	share = rendered_value(yaml, "channels", "matrix", "encryption_share");
	accept = rendered_value(yaml, "channels", "matrix", "encryption_accept");
	backend = rendered_value(yaml, "channels", "matrix", "backend");

	g_assert_cmpstr(share, ==, "verified");
	g_assert_cmpstr(accept, ==, "verified");
	g_assert_cmpstr(backend, ==, "matrix-glib");

	fixture_teardown(&fixture);
}

/*
 * A plain Matrix channel gets none of it -- and not notify's schema
 * default for `backend` ("desktop") either, which reading an unset key
 * would have produced.
 */
static void
test_render_plain_untouched(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;

	fixture_setup(&fixture,
		MATRIX_INSTANCE
		"agents:\n"
		"  - id: cipher\n");

	yaml = render(&fixture, &error);
	g_assert_no_error(error);

	g_assert_nonnull(strstr(yaml, "  matrix:\n"));
	g_assert_null(strstr(yaml, "encryption"));
	g_assert_null(strstr(yaml, "backend:"));
	g_assert_null(strstr(yaml, "desktop"));

	fixture_teardown(&fixture);
}

/* A value libreclaw would refuse is refused here, by key and value. */
static void
test_typo_refused(void)
{
	static const gchar *const bodies[] = {
		"    encryption: true\n    encryption_share: everyone\n",
		"    encryption: true\n    encryption_accept: anyone\n",
		"    backend: matrixglib\n",
		NULL
	};
	guint i;

	for (i = 0; bodies[i] != NULL; i++) {
		Fixture fixture = { 0 };
		g_autoptr(GError) error = NULL;
		g_autoptr(GPtrArray) bindings = NULL;
		g_autoptr(GError) invalid = NULL;
		g_autofree gchar *body = g_strconcat(MATRIX_INSTANCE, bodies[i],
		                                     "agents:\n  - id: cipher\n",
		                                     NULL);
		g_autofree gchar *yaml = NULL;

		fixture_setup(&fixture, body);

		yaml = render(&fixture, &error);
		g_assert_null(yaml);
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
		g_assert_nonnull(strstr(error->message, "is not one of"));

		/* And the binding says so wherever bindings are listed. */
		bindings = clawt_integration_resolve_for_agent(
			fixture.config, clawt_config_get_agent(fixture.config,
			                                       "cipher"));
		g_assert_false(clawt_integration_binding_validate(
			clawt_integration_find_binding(bindings, "matrix"),
			&invalid));
		g_assert_nonnull(invalid);

		fixture_teardown(&fixture);
	}
}

/*
 * The matrix-glib channel on an embedded agent is refused, naming both
 * halves of the fix -- whichever way it was asked for: the integration's
 * encryption, its backend, or the agent's own libreclaw: passthrough.
 */
static void
test_embedded_refused(void)
{
	static const gchar *const bodies[] = {
		MATRIX_INSTANCE "    encryption: true\n"
		"agents:\n  - id: cipher\n    runtime:\n      type: embedded\n",

		MATRIX_INSTANCE "    backend: matrix-glib\n"
		"agents:\n  - id: cipher\n    runtime:\n      type: embedded\n",

		MATRIX_INSTANCE
		"agents:\n  - id: cipher\n    runtime:\n      type: embedded\n"
		"    libreclaw:\n      channels:\n        matrix:\n"
		"          encryption: true\n",
		NULL
	};
	guint i;

	for (i = 0; bodies[i] != NULL; i++) {
		Fixture fixture = { 0 };
		g_autoptr(GError) error = NULL;
		g_autofree gchar *yaml = NULL;

		fixture_setup(&fixture, bodies[i]);

		g_assert_true(clawt_config_agent_wants_matrix_glib(
			fixture.config, clawt_config_get_agent(fixture.config,
			                                       "cipher")));

		yaml = render(&fixture, &error);
		g_assert_null(yaml);
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
		g_assert_nonnull(strstr(error->message, "runtime.type: process"));
		g_assert_nonnull(strstr(error->message, "MATRIX_GLIB=1"));

		fixture_teardown(&fixture);
	}
}

/* ...and nothing else about an embedded agent's Matrix channel is. */
static void
test_embedded_plain_renders(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;

	fixture_setup(&fixture,
		MATRIX_INSTANCE
		"    backend: libsoup\n"
		"agents:\n  - id: cipher\n    runtime:\n      type: embedded\n");

	g_assert_false(clawt_config_agent_wants_matrix_glib(
		fixture.config, clawt_config_get_agent(fixture.config, "cipher")));

	yaml = render(&fixture, &error);
	g_assert_no_error(error);
	g_assert_nonnull(yaml);

	fixture_teardown(&fixture);
}

/*
 * One default, three places: the schema (documentation, generated
 * files), the form (a choice's first value) and the render.
 */
static void
test_defaults_agree(void)
{
	static const struct {
		const gchar *key;
		const gchar *value;
	} defaults[] = {
		{ "encryption_share",  CLAWT_MATRIX_ENCRYPTION_SHARE_DEFAULT },
		{ "encryption_accept", CLAWT_MATRIX_ENCRYPTION_ACCEPT_DEFAULT }
	};
	const ClawtIntegrationField *fields;
	gsize n = 0;
	guint i;

	fields = clawt_integration_fields("matrix", &n);

	for (i = 0; i < G_N_ELEMENTS(defaults); i++) {
		g_autofree gchar *shared = g_strdup_printf("integrations.%s",
		                                           defaults[i].key);
		g_autofree gchar *inline_key = g_strdup_printf(
			"agents.integrations.matrix.%s", defaults[i].key);
		const ClawtSchemaEntry *entry;
		gboolean found = FALSE;
		gsize f;

		entry = clawt_config_schema_lookup(shared);
		g_assert_nonnull(entry);
		g_assert_cmpstr(entry->default_value, ==, defaults[i].value);

		entry = clawt_config_schema_lookup(inline_key);
		g_assert_nonnull(entry);
		g_assert_cmpstr(entry->default_value, ==, defaults[i].value);

		for (f = 0; f < n; f++) {
			if (g_strcmp0(fields[f].key, defaults[i].key) != 0)
				continue;

			g_assert_cmpstr(clawt_integration_field_default(&fields[f]),
			                ==, defaults[i].value);
			found = TRUE;
		}

		g_assert_true(found);
	}
}

/* ── Where the state is ──────────────────────────────────────────── */

/*
 * clawt_matrix_state_dir() is the place libreclaw computes from the
 * rendered config: <session.persist_dir>/agents/<agent.name>/matrix
 * (lc_matrix_glib_crypto_state_location()).
 */
static void
test_state_dir_matches_render(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *persist = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *libreclaws = NULL;
	g_autofree gchar *ours = NULL;

	fixture_setup(&fixture,
		MATRIX_INSTANCE
		"    encryption: true\n"
		"agents:\n"
		"  - id: cipher\n"
		"    name: Cipher-1\n");

	yaml = render(&fixture, &error);
	g_assert_no_error(error);

	persist = rendered_value(yaml, "session", NULL, "persist_dir");
	name = rendered_value(yaml, "agent", NULL, "name");
	g_assert_nonnull(persist);
	g_assert_cmpstr(name, ==, "Cipher-1");

	libreclaws = g_build_filename(persist, "agents", name, "matrix", NULL);
	ours = clawt_matrix_state_dir(fixture.state, name);
	g_assert_cmpstr(ours, ==, libreclaws);

	fixture_teardown(&fixture);
}

static void
test_state_present(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-mx-XXXXXX", NULL);
	g_autofree gchar *agents = g_build_filename(dir, "sessions", "agents",
	                                            "old-name", NULL);
	g_autofree gchar *matrix = clawt_matrix_state_dir(dir, "old-name");

	g_assert_false(clawt_matrix_state_present(dir));

	/* An agent directory without matrix/ is not state. */
	g_assert_cmpint(g_mkdir_with_parents(agents, 0700), ==, 0);
	g_assert_false(clawt_matrix_state_present(dir));

	/* Under any name, so a renamed agent's old state still counts. */
	g_assert_cmpint(g_mkdir_with_parents(matrix, 0700), ==, 0);
	g_assert_true(clawt_matrix_state_present(dir));

	clawt_test_remove_tree(dir);
}

/*
 * A confined agent's box has its crypto state writable: it is inside the
 * agent's state directory, which is bound read-write (--bind), and the
 * sandbox's own check agrees.
 */
static void
test_confined_box_has_it(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) wrapped = NULL;
	g_autofree gchar *workspace = NULL;
	g_autofree gchar *matrix = NULL;
	g_autofree gchar *prefix = NULL;
	g_autofree gchar *bin = NULL;
	g_autofree gchar *stub = NULL;
	g_autofree gchar *saved_path = g_strdup(g_getenv("PATH"));
	g_autofree gchar *body = NULL;
	const gchar *argv[] = { "libreclaw", NULL };
	guint i;
	gboolean bound = FALSE;

	fixture_setup(&fixture, "");
	workspace = g_build_filename(fixture.dir, "workspace", NULL);
	g_assert_cmpint(g_mkdir_with_parents(workspace, 0700), ==, 0);
	g_clear_object(&fixture.config);

	/*
	 * A bubblewrap of the test's own, on PATH before the config loads:
	 * without one the agent is a shadow and nothing is built.
	 */
	bin = g_build_filename(fixture.dir, "bin", NULL);
	g_assert_cmpint(g_mkdir_with_parents(bin, 0700), ==, 0);
	stub = g_build_filename(bin, "bwrap", NULL);
	g_assert_true(g_file_set_contents(stub, "#!/bin/sh\nexit 0\n", -1,
	                                  NULL));
	g_assert_cmpint(g_chmod(stub, 0700), ==, 0);
	g_setenv("PATH", bin, TRUE);

	body = g_strdup_printf(
		"daemon:\n  state_dir: \"%s/state\"\n"
		MATRIX_INSTANCE "    encryption: true\n"
		"agents:\n  - id: cipher\n    workspace: \"%s\"\n"
		"    runtime:\n      confine: bwrap\n",
		fixture.dir, workspace);
	fixture.config = clawt_config_load_from_string(body, &error);
	g_assert_no_error(error);
	g_assert_false(clawt_agent_config_is_shadow(
		clawt_config_get_agent(fixture.config, "cipher")));

	matrix = clawt_matrix_state_dir(fixture.state, "cipher");
	prefix = g_strconcat(fixture.state, G_DIR_SEPARATOR_S, NULL);
	g_assert_true(g_str_has_prefix(matrix, prefix));

	sandbox = clawt_agent_confine_build(
		clawt_config_get_agent(fixture.config, "cipher"), fixture.state,
		NULL, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(sandbox);

	wrapped = clawt_sandbox_wrap_argv(sandbox, argv);

	for (i = 0; wrapped[i] != NULL && wrapped[i + 1] != NULL; i++) {
		if (g_strcmp0(wrapped[i], "--bind") == 0 &&
		    g_strcmp0(wrapped[i + 1], fixture.state) == 0)
			bound = TRUE;
	}

	g_assert_true(bound);
	g_assert_true(clawt_sandbox_path_is_allowed(sandbox, matrix));

	g_setenv("PATH", saved_path, TRUE);
	fixture_teardown(&fixture);
}

/* ── Forgetting it ───────────────────────────────────────────────── */

typedef struct {
	gchar    *libreclaw;
	gchar    *state;
	guint     timeout;
	gboolean  ok;
	GError   *error;
	gint64    took_us;
} ForgetRun;

static gpointer
forget_thread(gpointer data)
{
	ForgetRun *run = data;
	gint64 start = g_get_monotonic_time();

	run->ok = clawt_matrix_state_forget(run->libreclaw, run->state,
	                                    run->timeout, &run->error);
	run->took_us = g_get_monotonic_time() - start;

	return NULL;
}

/* Runs the forget on a thread of its own, as the store writer does. */
static void
forget_on_worker(ForgetRun *run)
{
	GThread *thread = g_thread_new("forget", forget_thread, run);

	g_thread_join(thread);
}

static gchar *
write_script(const gchar *dir, const gchar *name, const gchar *body)
{
	gchar *path = g_build_filename(dir, name, NULL);

	g_assert_true(g_file_set_contents(path, body, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);

	return path;
}

/*
 * A libreclaw that does with its config what matrix-forget does, and
 * writes down what it was given: its arguments, the name, and where the
 * persist_dir leads.
 */
static gchar *
write_forgetter(const gchar *dir, const gchar *log)
{
	g_autofree gchar *body = g_strdup_printf(
		"#!/bin/sh\n"
		"value () { sed -n \"s/^ *$1: *//p\" \"$2\" | tr -d '\"' | tr -d \"'\"; }\n"
		"name=$(value name \"$3\")\n"
		"root=$(value persist_dir \"$3\")\n"
		"echo \"$1 $2 $4 $name $(readlink -f \"$root\")\" >> '%s'\n"
		"echo \"$3\" >> '%s.config'\n"
		"rm -rf \"$root/agents/$name/matrix\"\n", log, log);

	return write_script(dir, "libreclaw", body);
}

/*
 * What libreclaw deletes is this agent's, whatever the config.yaml and
 * the links in its state directory say: that is its workspace, and its
 * computer writes there (VENTURE #1030).  Every name it has state under
 * goes, and with no config.yaml at all, as when a restart finishes a
 * purge.
 */
static void
test_forget_runs_libreclaw(void)
{
	g_autofree gchar *made = g_dir_make_tmp("clawt-mx-XXXXXX", NULL);
	g_autofree gchar *dir = realpath(made, NULL);
	g_autofree gchar *state = g_build_filename(dir, "agents", "cipher",
	                                           NULL);
	g_autofree gchar *sessions = g_build_filename(state, "sessions", NULL);
	g_autofree gchar *other = g_build_filename(dir, "agents", "victim",
	                                           NULL);
	g_autofree gchar *matrix = clawt_matrix_state_dir(state, "cipher");
	g_autofree gchar *renamed = clawt_matrix_state_dir(state, "Old: name");
	g_autofree gchar *theirs = clawt_matrix_state_dir(other, "victim");
	g_autofree gchar *linked = g_build_filename(sessions, "agents", "victim",
	                                            NULL);
	g_autofree gchar *their_name = g_path_get_dirname(theirs);
	g_autofree gchar *config = g_build_filename(state, "config.yaml", NULL);
	g_autofree gchar *launch = g_build_filename(dir, "launch", NULL);
	g_autofree gchar *log = g_build_filename(dir, "argv", NULL);
	g_autofree gchar *config_log = g_strconcat(log, ".config", NULL);
	g_autofree gchar *hostile = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *configs = NULL;
	g_autofree gchar *one = NULL;
	g_autofree gchar *two = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(GDir) left = NULL;
	ForgetRun run = { 0 };
	guint i;

	g_assert_cmpint(g_mkdir_with_parents(matrix, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(renamed, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(theirs, 0700), ==, 0);
	g_assert_cmpint(symlink(their_name, linked), ==, 0);
	hostile = g_strdup_printf("agent:\n  name: victim\n"
	                          "session:\n  persist_dir: \"%s/sessions\"\n",
	                          other);
	g_assert_true(g_file_set_contents(config, hostile, -1, NULL));

	run.libreclaw = write_forgetter(dir, log);
	run.state = state;
	run.timeout = 10;
	forget_on_worker(&run);
	g_assert_no_error(run.error);
	g_assert_true(run.ok);

	g_assert_true(g_file_get_contents(log, &said, NULL, NULL));
	one = g_strdup_printf("matrix-forget -c --yes cipher %s\n", sessions);
	two = g_strdup_printf("matrix-forget -c --yes Old: name %s\n", sessions);
	g_assert_nonnull(strstr(said, one));
	g_assert_nonnull(strstr(said, two));
	g_assert_cmpuint(strlen(said), ==, strlen(one) + strlen(two));
	g_assert_false(g_file_test(matrix, G_FILE_TEST_EXISTS));
	g_assert_false(clawt_matrix_state_present(state));
	g_assert_true(g_file_test(theirs, G_FILE_TEST_IS_DIR));

	/* Its config was the daemon's, and is gone. */
	g_assert_true(g_file_get_contents(config_log, &configs, NULL, NULL));
	lines = g_strsplit(g_strstrip(configs), "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
		g_assert_true(g_str_has_prefix(lines[i], launch));
	left = g_dir_open(launch, 0, NULL);
	g_assert_nonnull(left);
	g_assert_null(g_dir_read_name(left));

	/* A `sessions` that leads to another agent's is not looked into. */
	clawt_test_remove_tree(sessions);
	{
		g_autofree gchar *elsewhere = g_build_filename(other, "sessions",
		                                               NULL);

		g_assert_cmpint(symlink(elsewhere, sessions), ==, 0);
	}
	g_assert_false(clawt_matrix_state_present(state));
	forget_on_worker(&run);
	g_assert_false(run.ok);
	g_assert_nonnull(run.error);
	g_assert_true(g_file_test(theirs, G_FILE_TEST_IS_DIR));

	g_clear_error(&run.error);
	g_free(run.libreclaw);
	clawt_test_remove_tree(dir);
}

/* An agent's state directory with something to forget in it. */
static gchar *
state_to_forget(const gchar *dir)
{
	gchar *state = g_build_filename(dir, "agents", "cipher", NULL);
	g_autofree gchar *matrix = clawt_matrix_state_dir(state, "cipher");

	g_assert_cmpint(g_mkdir_with_parents(matrix, 0700), ==, 0);
	return state;
}

/*
 * A libreclaw without matrix-forget -- one built without MATRIX_GLIB=1,
 * whose option parser refuses --yes -- is an error that says so and
 * carries what it printed.
 */
static void
test_forget_failure_explained(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-mx-XXXXXX", NULL);
	g_autofree gchar *state = state_to_forget(dir);
	ForgetRun run = { 0 };

	run.libreclaw = write_script(dir, "libreclaw",
		"#!/bin/sh\n"
		"echo 'Error: Unknown option --yes' >&2\n"
		"exit 1\n");
	run.state = state;
	run.timeout = 10;

	forget_on_worker(&run);

	g_assert_false(run.ok);
	g_assert_error(run.error, CLAWT_ERROR, CLAWT_ERROR_FAILED);
	g_assert_nonnull(strstr(run.error->message, "exit status 1"));
	g_assert_nonnull(strstr(run.error->message, "MATRIX_GLIB=1"));
	g_assert_nonnull(strstr(run.error->message, "Unknown option --yes"));

	g_clear_error(&run.error);
	g_free(run.libreclaw);
	clawt_test_remove_tree(dir);
}

/*
 * How long the next SIGKILL sent through kill() is held back, in
 * microseconds; 0 sends at once.  See kill() below.
 */
static gint delay_sigkill_us = 0;

/* The last pid a SIGKILL was sent to through kill(), or 0. */
static gint last_sigkill_pid = 0;

/*
 * The test binary's own kill(), which GLib's calls resolve to: the
 * executable is linked with --export-dynamic, and its definitions come
 * before libc's.  GSubprocess sends g_subprocess_force_exit()'s SIGKILL
 * from GLib's worker thread, so holding it back here is a worker thread
 * that is slow to get round to it -- the loaded machine of VENTURE #841,
 * on demand.  Every other signal, and every SIGKILL while the delay is
 * 0, goes straight to the kernel.
 */
int
kill(pid_t pid, int sig)
{
	gint delay = g_atomic_int_get(&delay_sigkill_us);

	if (sig == SIGKILL) {
		g_atomic_int_set(&last_sigkill_pid, (gint)pid);
		if (delay > 0)
			g_usleep((gulong)delay);
	}

	return (int)syscall(SYS_kill, pid, sig);
}

/*
 * A libreclaw that hangs is killed at the deadline, not waited for --
 * and is gone by the time the call returns.  g_subprocess_force_exit()
 * only queues the signal on GLib's worker thread, so a forget that
 * returned straight after it left the hung process alive (or an unreaped
 * zombie) for however long the worker took; a test binary exiting in
 * that window left a `sleep 60` behind (VENTURE #841).  kill(pid, 0)
 * succeeds on both, so it fails without the wait.
 */
static void
test_forget_timeout(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-mx-XXXXXX", NULL);
	g_autofree gchar *libreclaw = NULL;
	g_autofree gchar *state = state_to_forget(dir);
	guint round;

	libreclaw = write_script(dir, "libreclaw",
		"#!/bin/sh\n"
		"exec sleep 60\n");

	/*
	 * Three rounds: now and then GLib's cancelled communicate completes
	 * only after the child is dead, which hides the missing wait for that
	 * one round (3 of 20 single rounds passed without the fix).
	 */
	for (round = 0; round < 3; round++) {
		ForgetRun run = { 0 };
		gint pid;

		run.libreclaw = libreclaw;
		run.state = state;
		run.timeout = 1;

		/* A worker thread half a second behind, every time. */
		g_atomic_int_set(&last_sigkill_pid, 0);
		g_atomic_int_set(&delay_sigkill_us, 500000);
		forget_on_worker(&run);
		g_atomic_int_set(&delay_sigkill_us, 0);

		g_assert_false(run.ok);
		g_assert_error(run.error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT);
		g_assert_cmpint(run.took_us, <, 15 * G_USEC_PER_SEC);

		/*
		 * The SIGKILL was sent before the call returned, to the child,
		 * and the child has been reaped: kill(pid, 0) succeeds on a
		 * process still running and on a zombie nobody has waited for.
		 * Whether the shell had exec'd sleep yet does not matter; `exec`
		 * keeps the pid.
		 */
		pid = g_atomic_int_get(&last_sigkill_pid);
		g_assert_cmpint(pid, >, 0);
		g_assert_cmpint(kill((pid_t)pid, 0), ==, -1);
		g_assert_cmpint(errno, ==, ESRCH);

		g_clear_error(&run.error);
	}

	clawt_test_remove_tree(dir);
}

/* The thread that owns the daemon's loop is refused, and nothing runs. */
static void
test_forget_refused_on_loop(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-mx-XXXXXX", NULL);
	g_autofree gchar *marker = g_build_filename(dir, "ran", NULL);
	g_autofree gchar *body = g_strdup_printf("#!/bin/sh\ntouch '%s'\n",
	                                         marker);
	g_autofree gchar *libreclaw = write_script(dir, "libreclaw", body);
	g_autoptr(GError) error = NULL;

	g_assert_true(g_main_context_acquire(NULL));

	g_assert_false(clawt_matrix_state_forget(libreclaw, dir, 5, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED);
	g_assert_false(g_file_test(marker, G_FILE_TEST_EXISTS));

	g_main_context_release(NULL);
	clawt_test_remove_tree(dir);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/matrix-state/render/encrypted-defaults",
	                test_render_encrypted_defaults);
	g_test_add_func("/matrix-state/render/strict-kept",
	                test_render_strict_kept);
	g_test_add_func("/matrix-state/render/plain-untouched",
	                test_render_plain_untouched);
	g_test_add_func("/matrix-state/render/typo-refused", test_typo_refused);
	g_test_add_func("/matrix-state/render/embedded-refused",
	                test_embedded_refused);
	g_test_add_func("/matrix-state/render/embedded-plain-renders",
	                test_embedded_plain_renders);
	g_test_add_func("/matrix-state/defaults-agree", test_defaults_agree);
	g_test_add_func("/matrix-state/dir/matches-render",
	                test_state_dir_matches_render);
	g_test_add_func("/matrix-state/dir/present", test_state_present);
	g_test_add_func("/matrix-state/dir/confined-box-has-it",
	                test_confined_box_has_it);
	g_test_add_func("/matrix-state/forget/runs-libreclaw",
	                test_forget_runs_libreclaw);
	g_test_add_func("/matrix-state/forget/failure-explained",
	                test_forget_failure_explained);
	g_test_add_func("/matrix-state/forget/timeout", test_forget_timeout);
	g_test_add_func("/matrix-state/forget/refused-on-loop",
	                test_forget_refused_on_loop);

	return g_test_run();
}
