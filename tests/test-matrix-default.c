/*
 * test-matrix-default.c - New Matrix integrations are on matrix-glib
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #717.  A new Matrix integration says `backend: matrix-glib`,
 * written into it at integration.add from the field table's initial
 * value, so an existing one with no backend stays on libsoup.  Around
 * that:
 *
 *   - a request that names a backend keeps it, and no other type is given
 *     a Matrix value;
 *   - an add or update that would put the channel on an embedded agent is
 *     refused, names the way out, and changes nothing -- but an update to
 *     an integration that already reached one is not blamed for it;
 *   - an integration with no backend is left with none (libsoup) by the
 *     daemon's start and by an edit;
 *   - a libreclaw built without the channel is told apart from one built
 *     with it by reading the file, and a process agent that wants the
 *     channel is refused on the first and started on the second.
 *
 * The daemon is driven through clawt_daemon_handle_request(), with no
 * socket and nothing started.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>

/* ── The daemon ──────────────────────────────────────────────────── */

typedef struct {
	gchar        *dir;
	GMainContext *context;
	ClawtDaemon  *daemon;
} DaemonFixture;

/*
 * Two agents: "proc" on the default process runtime, "emb" embedded.
 * @integrations is appended as the config's integrations: block.
 */
static void
daemon_setup_with(
	DaemonFixture *fixture,
	const gchar   *integrations,
	const gchar   *libreclaw
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-mxdefault-XXXXXX", NULL);
	path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n  extra_dirs: []\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"connectors:\n  dir: \"%s/connectors.d\"\n"
		"agents:\n"
		"  - id: proc\n    runtime:\n      autostart: false\n"
		"  - id: emb\n    runtime:\n      type: embedded\n"
		"      autostart: false\n"
		"%s",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, fixture->dir, fixture->dir,
		integrations != NULL ? integrations : "");
	g_assert_true(g_file_set_contents(path, yaml, -1, &error));

	/* The token an integration given as written before 0.94.0 names. */
	{
		g_autofree gchar *secrets = g_build_filename(fixture->dir,
		                                             "secrets", NULL);
		g_autofree gchar *token = g_build_filename(
			secrets, "hornbill-matrix-token", NULL);

		g_assert_cmpint(g_mkdir_with_parents(secrets, 0700), ==, 0);
		g_assert_true(g_file_set_contents(token, "not-a-token", -1,
		                                  &error));
		g_assert_cmpint(g_chmod(token, 0600), ==, 0);
	}

	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(path, fixture->context);

	if (libreclaw != NULL)
		clawt_daemon_set_libreclaw_binary(fixture->daemon, libreclaw);

	g_assert_true(clawt_daemon_start(fixture->daemon, NULL));
}

static void
daemon_setup(
	DaemonFixture *fixture,
	const gchar   *integrations
){
	daemon_setup_with(fixture, integrations, NULL);
}

static void
daemon_teardown(
	DaemonFixture *fixture
){
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);

	while (g_main_context_iteration(fixture->context, FALSE))
		;

	g_clear_pointer(&fixture->context, g_main_context_unref);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
}

static JsonNode *
ask(
	DaemonFixture *fixture,
	const gchar   *kind,
	const gchar   *payload_json
){
	g_autoptr(JsonNode) frame = clawt_ipc_request_new(kind, "t1");
	g_autoptr(JsonParser) parser = json_parser_new();

	g_assert_true(json_parser_load_from_data(parser, payload_json, -1,
	                                         NULL));
	clawt_ipc_frame_set_payload(frame,
	                            json_node_copy(json_parser_get_root(parser)));

	return clawt_daemon_handle_request(fixture->daemon, frame);
}

static gboolean
reply_ok(
	JsonNode *reply
){
	return reply != NULL &&
	       json_object_get_boolean_member(json_node_get_object(reply), "ok");
}

static const gchar *
error_message(
	JsonNode *reply
){
	return json_object_get_string_member(json_node_get_object(reply),
	                                     "error");
}

/*
 * The instance's own `backend`, as the daemon holds it, or NULL when none
 * is written -- asked with has_key, because the getter falls back to the
 * schema default, which is notify's `desktop`.
 */
static const gchar *
backend_of(
	DaemonFixture *fixture,
	const gchar   *name
){
	ClawtIntegrationConfig *instance = clawt_config_get_integration(
		clawt_daemon_get_config(fixture->daemon), name);

	g_assert_nonnull(instance);

	if (!clawt_integration_config_has_key(instance, NULL, "backend"))
		return NULL;

	return clawt_integration_config_get_string(instance, NULL, "backend");
}

/* Whether @agent_id's Matrix channel would be libreclaw's matrix-glib. */
static gboolean
agent_wants_glib(
	DaemonFixture *fixture,
	const gchar   *agent_id
){
	ClawtConfig *config = clawt_daemon_get_config(fixture->daemon);

	return clawt_config_agent_wants_matrix_glib(
		config, clawt_config_get_agent(config, agent_id));
}

/* ── integration.add ─────────────────────────────────────────────── */

/*
 * The add with no backend writes matrix-glib, and the process agent it
 * reaches is then on the matrix-glib channel.
 */
static void
test_add_writes_matrix_glib(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) added = NULL;

	daemon_setup(&fixture, NULL);

	added = ask(&fixture, "integration.add",
	            "{\"name\":\"home\",\"type\":\"matrix\","
	            "\"secret_key\":\"access_token\",\"secret_backend\":\"file\",\"secret_locator\":\"hornbill-matrix-token\","
	            "\"homeserver\":\"https://matrix.example.org\","
	            "\"user_id\":\"@proc:example.org\","
	            "\"scope\":\"selected\",\"agents\":[\"proc\"]}");
	g_assert_true(reply_ok(added));
	g_assert_cmpstr(backend_of(&fixture, "home"), ==, "matrix-glib");
	g_assert_true(agent_wants_glib(&fixture, "proc"));

	daemon_teardown(&fixture);
}

/* One request may write several secrets: the first, and a list. */
static void
test_two_secrets_are_both_saved(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) added = NULL;
	g_autoptr(JsonNode) refused = NULL;
	g_autoptr(ClawtSecretRef) token = NULL;
	g_autoptr(ClawtSecretRef) password = NULL;
	ClawtIntegrationConfig *instance;

	daemon_setup(&fixture, NULL);

	added = ask(&fixture, "integration.add",
	            "{\"name\":\"home\",\"type\":\"matrix\",\"scope\":\"none\","
	            "\"secret_key\":\"access_token\",\"secret_backend\":\"env\","
	            "\"secret_locator\":\"TOK\",\"secrets\":[{\"key\":\"password\","
	            "\"backend\":\"file\",\"locator\":\"/p\"}]}");
	g_assert_true(reply_ok(added));

	instance = clawt_config_get_integration(
		clawt_daemon_get_config(fixture.daemon), "home");
	token = clawt_integration_config_get_secret(instance, NULL,
	                                            "access_token");
	password = clawt_integration_config_get_secret(instance, NULL,
	                                               "password");
	g_assert_nonnull(token);
	g_assert_cmpint(clawt_secret_ref_get_backend(token), ==,
	                CLAWT_SECRET_BACKEND_ENV);
	g_assert_cmpstr(clawt_secret_ref_get_locator(token), ==, "TOK");
	g_assert_nonnull(password);
	g_assert_cmpint(clawt_secret_ref_get_backend(password), ==,
	                CLAWT_SECRET_BACKEND_FILE);
	g_assert_cmpstr(clawt_secret_ref_get_locator(password), ==, "/p");

	/* One that says nothing to look up is refused, and nothing is made. */
	refused = ask(&fixture, "integration.add",
	              "{\"name\":\"other\",\"type\":\"matrix\","
	              "\"secrets\":[{\"key\":\"password\",\"backend\":\"env\"}]}");
	g_assert_false(reply_ok(refused));
	g_assert_null(clawt_config_get_integration(
		clawt_daemon_get_config(fixture.daemon), "other"));

	/* Nor is part of a refused change kept for the next save to write. */
	g_clear_pointer(&refused, json_node_unref);
	refused = ask(&fixture, "integration.update",
	              "{\"name\":\"home\",\"homeserver\":\"https://m.example\","
	              "\"secrets\":[{\"key\":\"access_token\",\"backend\":\"env\","
	              "\"locator\":\"NEW\"},{\"key\":\"password\","
	              "\"backend\":\"vault\",\"locator\":\"x\"}]}");
	g_assert_false(reply_ok(refused));
	instance = clawt_config_get_integration(
		clawt_daemon_get_config(fixture.daemon), "home");
	g_assert_nonnull(instance);
	g_clear_pointer(&token, clawt_secret_ref_free);
	token = clawt_integration_config_get_secret(instance, NULL,
	                                            "access_token");
	g_assert_nonnull(token);
	g_assert_cmpstr(clawt_secret_ref_get_locator(token), ==, "TOK");
	g_assert_null(clawt_integration_config_get_string(instance, NULL,
	                                                  "homeserver"));

	daemon_teardown(&fixture);
}

/* A backend the request names is the request's answer. */
static void
test_add_keeps_a_named_backend(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) added = NULL;

	daemon_setup(&fixture, NULL);

	added = ask(&fixture, "integration.add",
	            "{\"name\":\"home\",\"type\":\"matrix\","
	            "\"secret_key\":\"access_token\",\"secret_backend\":\"file\",\"secret_locator\":\"hornbill-matrix-token\","
	            "\"backend\":\"libsoup\","
	            "\"scope\":\"selected\",\"agents\":[\"proc\"]}");
	g_assert_true(reply_ok(added));
	g_assert_cmpstr(backend_of(&fixture, "home"), ==, "libsoup");
	g_assert_false(agent_wants_glib(&fixture, "proc"));

	daemon_teardown(&fixture);
}

/*
 * `backend` is a notify key too, with values of its own: the Matrix
 * initial value must not reach a notifier.
 */
static void
test_add_leaves_other_types_alone(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) added = NULL;

	daemon_setup(&fixture, NULL);

	added = ask(&fixture, "integration.add",
	            "{\"name\":\"ping\",\"type\":\"notify\","
	            "\"scope\":\"none\"}");
	g_assert_true(reply_ok(added));
	g_assert_null(backend_of(&fixture, "ping"));

	daemon_teardown(&fixture);
}

/*
 * Reaching an embedded agent with the new default is refused where it
 * arrives, naming the agent and both ways out, and leaves nothing
 * behind; the same add on libsoup is accepted.
 */
static void
test_add_refuses_an_embedded_agent(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) refused = NULL;
	g_autoptr(JsonNode) plain = NULL;

	daemon_setup(&fixture, NULL);

	refused = ask(&fixture, "integration.add",
	              "{\"name\":\"home\",\"type\":\"matrix\","
	            "\"secret_key\":\"access_token\",\"secret_backend\":\"file\",\"secret_locator\":\"hornbill-matrix-token\","
	              "\"scope\":\"all\"}");
	g_assert_false(reply_ok(refused));
	/* emb alone: proc runs as a process and is not the problem. */
	g_assert_nonnull(strstr(error_message(refused), "channel on emb, which"));
	g_assert_nonnull(strstr(error_message(refused), "runtime.type: process"));
	g_assert_nonnull(strstr(error_message(refused), "backend=libsoup"));
	g_assert_null(clawt_config_get_integration(
		clawt_daemon_get_config(fixture.daemon), "home"));

	plain = ask(&fixture, "integration.add",
	            "{\"name\":\"home\",\"type\":\"matrix\","
	            "\"secret_key\":\"access_token\",\"secret_backend\":\"file\",\"secret_locator\":\"hornbill-matrix-token\","
	            "\"backend\":\"libsoup\",\"scope\":\"all\"}");
	g_assert_true(reply_ok(plain));

	daemon_teardown(&fixture);
}

/* ── integration.update ──────────────────────────────────────────── */

/*
 * Moving an integration that reaches an embedded agent onto matrix-glib
 * is refused, and the instance is as it was: the refused edit must not
 * be left in memory for the next save to write.
 */
static void
test_update_refuses_and_undoes(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) refused = NULL;

	daemon_setup(&fixture,
	             "integrations:\n"
	             "  - name: home\n"
	             "    type: matrix\n"
	             "    scope: selected\n"
	             "    agents: [emb]\n"
	             "    access_token: {file: hornbill-matrix-token}\n"
	             "    backend: libsoup\n");

	refused = ask(&fixture, "integration.update",
	              "{\"name\":\"home\",\"backend\":\"matrix-glib\"}");
	g_assert_false(reply_ok(refused));
	g_assert_nonnull(strstr(error_message(refused), "emb"));
	g_assert_cmpstr(backend_of(&fixture, "home"), ==, "libsoup");
	g_assert_false(agent_wants_glib(&fixture, "emb"));

	daemon_teardown(&fixture);
}

/*
 * The render's own warnings about the agent this config already broke --
 * the refusal, and the reload carrying on with its old config.yaml --
 * are expected and not what the test is about; any other warning is
 * counted, and the count must stay at zero.
 */
static void
swallow_embedded_warning(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	guint *unexpected = user_data;

	(void)domain;
	(void)level;

	if (strstr(message, "an embedded agent cannot run it") != NULL ||
	    strstr(message, "emb is starting against the config.yaml") != NULL)
		return;

	g_printerr("unexpected warning: %s\n", message);
	(*unexpected)++;
}

/*
 * An integration that already put the channel on an embedded agent can
 * still be edited: that agent's problem is its render's to report, not
 * this request's to be refused for.
 */
static void
test_update_is_not_blamed_for_what_was_there(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) edited = NULL;
	GLogLevelFlags fatal;
	guint unexpected = 0;
	guint handler;

	/* A handler of our own, with warnings no longer always fatal. */
	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
	                            swallow_embedded_warning, &unexpected);

	daemon_setup(&fixture,
	             "integrations:\n"
	             "  - name: home\n"
	             "    type: matrix\n"
	             "    scope: selected\n"
	             "    agents: [emb]\n"
	             "    access_token: {file: hornbill-matrix-token}\n"
	             "    backend: matrix-glib\n");

	edited = ask(&fixture, "integration.update",
	             "{\"name\":\"home\",\"rooms\":[\"!abc:example.org\"]}");
	g_assert_true(reply_ok(edited));

	daemon_teardown(&fixture);
	g_log_remove_handler(G_LOG_DOMAIN, handler);
	g_log_set_always_fatal(fatal);
	g_assert_cmpuint(unexpected, ==, 0);
}

/*
 * Two references sent at once are both written, beside the one the
 * request's own members carry; one that names no secret is refused.
 */
static void
test_update_writes_every_secret(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) edited = NULL;
	g_autoptr(JsonNode) refused = NULL;
	g_autoptr(ClawtSecretRef) token = NULL;
	g_autoptr(ClawtSecretRef) admin = NULL;
	ClawtIntegrationConfig *instance;

	daemon_setup(&fixture,
	             "integrations:\n"
	             "  - name: inbox\n"
	             "    type: agentmail\n"
	             "    scope: none\n");

	edited = ask(&fixture, "integration.update",
	             "{\"name\":\"inbox\",\"secret_key\":\"token\","
	             "\"secret_backend\":\"env\",\"secret_locator\":\"T1\","
	             "\"secrets\":[{\"key\":\"admin_token\","
	             "\"backend\":\"env\",\"locator\":\"T2\"}]}");
	g_assert_true(reply_ok(edited));

	instance = clawt_config_get_integration(
		clawt_daemon_get_config(fixture.daemon), "inbox");
	token = clawt_integration_config_get_secret(instance, NULL, "token");
	admin = clawt_integration_config_get_secret(instance, NULL,
	                                            "admin_token");
	g_assert_nonnull(token);
	g_assert_nonnull(admin);
	g_assert_cmpstr(clawt_secret_ref_get_locator(token), ==, "T1");
	g_assert_cmpstr(clawt_secret_ref_get_locator(admin), ==, "T2");

	refused = ask(&fixture, "integration.update",
	              "{\"name\":\"inbox\",\"secrets\":[7]}");
	g_assert_false(reply_ok(refused));

	daemon_teardown(&fixture);
}

/*
 * A refused update changes nothing, in memory either: the half of it
 * that came before the refusal used to be saved by the next update.
 */
static void
test_a_refused_update_leaves_nothing(
	void
){
	static const gchar *const bad[] = {
		"{\"name\":\"inbox\",\"wake\":\"never\","
		"\"secret_key\":\"token\",\"secret_backend\":\"env\","
		"\"secret_locator\":\"T1\","
		"\"secrets\":[{\"key\":\"nope\",\"locator\":\"T2\"}]}",
		"{\"name\":\"inbox\",\"wake\":\"never\",\"secrets\":7}",
	};
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) later = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	guint i;

	daemon_setup(&fixture,
	             "integrations:\n"
	             "  - name: inbox\n"
	             "    type: agentmail\n"
	             "    scope: none\n");

	for (i = 0; i < G_N_ELEMENTS(bad); i++) {
		g_autoptr(JsonNode) refused = ask(&fixture, "integration.update",
		                                  bad[i]);

		g_assert_false(reply_ok(refused));
	}

	later = ask(&fixture, "integration.update",
	            "{\"name\":\"inbox\",\"max_wakes_per_hour\":3}");
	g_assert_true(reply_ok(later));

	path = g_build_filename(fixture.dir, "config.yaml", NULL);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "max_wakes_per_hour: 3"));
	g_assert_null(strstr(text, "never"));
	g_assert_null(strstr(text, "T1"));

	daemon_teardown(&fixture);
}

/*
 * null for a number takes the key out, which is how a client says its box
 * was left empty; 0 stays a number somebody can mean (VENTURE #1001).
 */
static void
test_update_null_number_is_unset(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) zero = NULL;
	g_autoptr(JsonNode) cleared = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;

	daemon_setup(&fixture,
	             "integrations:\n"
	             "  - name: mail\n"
	             "    type: email\n"
	             "    scope: selected\n"
	             "    agents: []\n"
	             "    enabled: false\n");
	path = g_build_filename(fixture.dir, "config.yaml", NULL);

	zero = ask(&fixture, "integration.update",
	           "{\"name\":\"mail\",\"imap_port\":0}");
	g_assert_true(reply_ok(zero));
	g_assert_true(g_file_get_contents(path, &before, NULL, NULL));
	g_assert_nonnull(strstr(before, "imap_port: 0"));

	cleared = ask(&fixture, "integration.update",
	              "{\"name\":\"mail\",\"imap_port\":null}");
	g_assert_true(reply_ok(cleared));
	g_assert_true(g_file_get_contents(path, &after, NULL, NULL));
	g_assert_null(strstr(after, "imap_port"));

	daemon_teardown(&fixture);
}

/* ── An existing integration ─────────────────────────────────────── */

/*
 * One written before 0.94.0 has no backend, and stays on libsoup: the
 * daemon's start does not migrate it, and editing it does not either --
 * only integration.add writes the key.  (That such an integration
 * renders no backend at all is test-matrix-state's
 * /matrix-state/render/plain-untouched.)
 */
static void
test_existing_without_backend_stays_libsoup(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) edited = NULL;

	daemon_setup(&fixture,
	             "integrations:\n"
	             "  - name: hornbill\n"
	             "    type: matrix\n"
	             "    scope: selected\n"
	             "    agents: [proc]\n"
	             "    homeserver: https://matrix.example.org\n"
	             "    user_id: \"@proc:example.org\"\n"
	             "    access_token: {file: hornbill-matrix-token}\n");

	g_assert_null(backend_of(&fixture, "hornbill"));
	g_assert_false(agent_wants_glib(&fixture, "proc"));

	edited = ask(&fixture, "integration.update",
	             "{\"name\":\"hornbill\",\"rooms\":[\"!abc:example.org\"]}");
	g_assert_true(reply_ok(edited));
	g_assert_null(backend_of(&fixture, "hornbill"));
	g_assert_false(agent_wants_glib(&fixture, "proc"));

	daemon_teardown(&fixture);
}

/* ── agent.set runtime.type ──────────────────────────────────────── */

/*
 * An agent already on the matrix-glib channel made embedded is refused
 * where it arrives, with the render's own refusal, and nothing is kept:
 * agent.set renders the changed agent before it saves and rolls the
 * change back when this change broke the render, so the one refusal
 * function (the render's check_matrix_runtime()) answers here too.  The
 * same change for an agent whose Matrix channel is libsoup is allowed.
 * VENTURE #717's hand-back took the refusal to be at render only; this
 * holds that it is not, so a later reordering of agent.set cannot make
 * it so silently.
 */
static void
test_set_embedded_refused_on_matrix_glib(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) refused = NULL;
	g_autoptr(JsonNode) allowed = NULL;
	ClawtConfig *config;

	daemon_setup(&fixture,
	             "integrations:\n"
	             "  - name: home\n"
	             "    type: matrix\n"
	             "    scope: selected\n"
	             "    agents: [proc]\n"
	             "    homeserver: https://matrix.example.org\n"
	             "    user_id: \"@proc:example.org\"\n"
	             "    access_token: {file: hornbill-matrix-token}\n"
	             "    backend: matrix-glib\n"
	             "  - name: plain\n"
	             "    type: matrix\n"
	             "    scope: selected\n"
	             "    agents: [emb]\n"
	             "    homeserver: https://matrix.example.org\n"
	             "    user_id: \"@emb:example.org\"\n"
	             "    access_token: {file: hornbill-matrix-token}\n");
	config = clawt_daemon_get_config(fixture.daemon);
	g_assert_true(agent_wants_glib(&fixture, "proc"));

	refused = ask(&fixture, "agent.set",
	              "{\"agent\":\"proc\",\"key\":\"runtime.type\","
	              "\"value\":\"embedded\"}");
	g_assert_false(reply_ok(refused));
	g_assert_nonnull(strstr(error_message(refused),
	                        "an embedded agent cannot run it"));
	g_assert_nonnull(strstr(error_message(refused), "runtime.type: process"));
	g_assert_nonnull(strstr(error_message(refused), "backend: libsoup"));
	g_assert_cmpint(clawt_agent_config_get_enum(
	                    clawt_config_get_agent(config, "proc"),
	                    "runtime.type"), ==, CLAWT_RUNTIME_PROCESS);

	/* nor on disk: only emb's own line says embedded */
	{
		g_autofree gchar *path = g_build_filename(fixture.dir,
		                                          "config.yaml", NULL);
		g_autofree gchar *saved = NULL;

		g_assert_true(g_file_get_contents(path, &saved, NULL, NULL));
		g_assert_cmpuint(clawt_test_count_substrings(saved,
		                                              "type: embedded"),
		                 ==, 1);
	}

	/* libsoup's channel runs embedded: there and back is allowed */
	allowed = ask(&fixture, "agent.set",
	              "{\"agent\":\"emb\",\"key\":\"runtime.type\","
	              "\"value\":\"process\"}");
	g_assert_true(reply_ok(allowed));
	g_clear_pointer(&allowed, json_node_unref);
	allowed = ask(&fixture, "agent.set",
	              "{\"agent\":\"emb\",\"key\":\"runtime.type\","
	              "\"value\":\"embedded\"}");
	g_assert_true(reply_ok(allowed));

	daemon_teardown(&fixture);
}

/* ── Creating an agent under a fleet-wide matrix-glib channel ──────── */

/*
 * agent.create, clawtilla_create_agent and the custodial team all go
 * through clawt_daemon_create_agent().  An embedded agent there (the
 * tool takes runtime.type among its settings) under a matrix-glib
 * integration reaching every agent could not render: it was saved,
 * reported made, and refused at its first render.  Refused where it
 * arrives now, with the render's own refusal and the agent's name, and
 * nothing is kept (VENTURE #727).  A process agent under the same
 * integration, and an embedded one on libsoup, are made.
 */
#define FLEET_MATRIX(backend) \
	"integrations:\n" \
	"  - name: home\n" \
	"    type: matrix\n" \
	"    scope: all\n" \
	"    homeserver: https://matrix.example.org\n" \
	"    user_id: \"@fleet:example.org\"\n" \
	"    access_token: {file: hornbill-matrix-token}\n" \
	"    backend: " backend "\n"

/*
 * The fixture's embedded agent "emb" is reached by the fleet-wide
 * integration too, so its render is refused at start and at each
 * reload, as it should be; that warning is true and not what these
 * tests are about.
 */
static void
swallow_warnings(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        data
){
	(void)domain;
	(void)level;
	(void)message;
	(void)data;
}

typedef struct {
	GLogLevelFlags was_fatal;
	guint          handler;
} Swallowed;

static void
swallow_begin(
	Swallowed *swallowed
){
	swallowed->was_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	swallowed->handler = g_log_set_handler("Clawtilla",
	                                       G_LOG_LEVEL_WARNING |
	                                       G_LOG_FLAG_FATAL |
	                                       G_LOG_FLAG_RECURSION,
	                                       swallow_warnings, NULL);
}

static void
swallow_end(
	Swallowed *swallowed
){
	g_log_remove_handler("Clawtilla", swallowed->handler);
	g_log_set_always_fatal(swallowed->was_fatal);
}

static gboolean
keep_waiting(
	gpointer data
){
	(void)data;
	return G_SOURCE_CONTINUE;
}

/*
 * Waits for the reload after a create's save to make @agent_id, in the
 * loop, with a timer as the ceiling of each wait and a watchdog over it.
 */
static void
wait_for_agent(
	DaemonFixture *fixture,
	const gchar   *agent_id
){
	GSource *ceiling = g_timeout_source_new(50);
	gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

	g_source_set_callback(ceiling, keep_waiting, NULL, NULL);
	g_source_attach(ceiling, fixture->context);
	while (clawt_agent_manager_get(clawt_daemon_get_agents(fixture->daemon),
	                               agent_id) == NULL) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(fixture->context, TRUE);
	}
	g_source_destroy(ceiling);
	g_source_unref(ceiling);
}

/* An embedded agent named @agent_id, through the one create path. */
static gboolean
create_embedded(
	DaemonFixture  *fixture,
	const gchar    *agent_id,
	GError        **error
){
	g_autoptr(GHashTable) fields = g_hash_table_new(g_str_hash,
	                                                g_str_equal);

	g_hash_table_insert(fields, (gpointer)"runtime.type",
	                    (gpointer)"embedded");

	return clawt_daemon_create_agent(fixture->daemon, agent_id, fields,
	                                 NULL, NULL, NULL, NULL, NULL, error);
}

static void
test_create_embedded_refused_on_matrix_glib(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) created = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *saved = NULL;
	Swallowed swallowed;

	swallow_begin(&swallowed);
	daemon_setup(&fixture, FLEET_MATRIX("matrix-glib"));

	g_assert_false(create_embedded(&fixture, "newbie", &error));
	g_assert_nonnull(error);
	g_test_message("refused: %s", error->message);
	g_assert_nonnull(strstr(error->message, "newbie"));
	g_assert_nonnull(strstr(error->message,
	                        "an embedded agent cannot run it"));
	g_assert_nonnull(strstr(error->message, "runtime.type: process"));

	/* not in memory, not in the manager, not on disk */
	g_assert_null(clawt_config_get_agent(
		clawt_daemon_get_config(fixture.daemon), "newbie"));
	g_assert_null(clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture.daemon), "newbie"));
	path = g_build_filename(fixture.dir, "config.yaml", NULL);
	g_assert_true(g_file_get_contents(path, &saved, NULL, NULL));
	g_assert_null(strstr(saved, "newbie"));

	/* agent.create makes a process agent, which runs the channel */
	created = ask(&fixture, "agent.create", "{\"id\":\"other\"}");
	g_assert_cmpstr(reply_ok(created) ? NULL : error_message(created), ==,
	                NULL);
	wait_for_agent(&fixture, "other");

	daemon_teardown(&fixture);
	swallow_end(&swallowed);
}

static void
test_create_embedded_allowed_on_libsoup(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	Swallowed swallowed;

	swallow_begin(&swallowed);
	daemon_setup(&fixture, FLEET_MATRIX("libsoup"));

	g_assert_true(create_embedded(&fixture, "newbie", &error));
	g_assert_no_error(error);
	wait_for_agent(&fixture, "newbie");

	daemon_teardown(&fixture);
	swallow_end(&swallowed);
}

/* ── Doors that replace the whole config (VENTURE #731) ──────────── */

/*
 * fleet.import and a config revision restore save a whole config.  They
 * used to save it and then list the agents whose render it broke; now
 * the merged config is rendered first, and an agent it would newly break
 * refuses the request, named, with nothing saved.
 */

/* Whether clawtilla.yaml on disk names @needle. */
static gboolean
saved_has(
	DaemonFixture *fixture,
	const gchar   *needle
){
	g_autofree gchar *path = g_build_filename(fixture->dir, "config.yaml",
	                                          NULL);
	g_autofree gchar *saved = NULL;

	g_assert_true(g_file_get_contents(path, &saved, NULL, NULL));
	return strstr(saved, needle) != NULL;
}

/*
 * The pack is the fleet itself, emb renamed emb2 on the way in: a new
 * embedded agent, which a scope: all matrix-glib integration reaches.
 * emb is already refused under it and is not this import's doing.
 */
static JsonNode *
import_emb_as_emb2(
	DaemonFixture *fixture
){
	g_autofree gchar *pack = g_build_filename(fixture->dir, "pack", NULL);
	g_autofree gchar *payload = NULL;
	g_autoptr(JsonNode) exported = NULL;

	payload = g_strdup_printf("{\"dir\":\"%s\"}", pack);
	exported = ask(fixture, "fleet.export", payload);
	g_assert_true(reply_ok(exported));

	g_free(payload);
	payload = g_strdup_printf("{\"dir\":\"%s\",\"resolutions\":"
	                          "\"agent:emb=rename:emb2,"
	                          "agent:proc=rename:proc2\","
	                          "\"allow_dangerous\":true}", pack);
	return ask(fixture, "fleet.import", payload);
}

static void
test_import_refused_on_matrix_glib(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) refused = NULL;
	Swallowed swallowed;

	swallow_begin(&swallowed);
	daemon_setup(&fixture, FLEET_MATRIX("matrix-glib"));

	refused = import_emb_as_emb2(&fixture);
	g_assert_false(reply_ok(refused));
	g_test_message("refused: %s", error_message(refused));
	g_assert_nonnull(strstr(error_message(refused), "nothing was saved"));
	g_assert_nonnull(strstr(error_message(refused), "emb2"));
	g_assert_nonnull(strstr(error_message(refused),
	                        "an embedded agent cannot run it"));
	/* proc2 is a process agent and renders; emb was broken already */
	g_assert_null(strstr(error_message(refused), "proc2 ("));
	g_assert_null(strstr(error_message(refused), "emb ("));

	g_assert_null(clawt_config_get_agent(
		clawt_daemon_get_config(fixture.daemon), "emb2"));
	g_assert_false(saved_has(&fixture, "emb2"));

	daemon_teardown(&fixture);
	swallow_end(&swallowed);
}

static void
test_import_allowed_on_libsoup(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) imported = NULL;
	Swallowed swallowed;

	swallow_begin(&swallowed);
	daemon_setup(&fixture, FLEET_MATRIX("libsoup"));

	imported = import_emb_as_emb2(&fixture);
	g_assert_cmpstr(reply_ok(imported) ? NULL : error_message(imported), ==,
	                NULL);
	g_assert_nonnull(clawt_config_get_agent(
		clawt_daemon_get_config(fixture.daemon), "emb2"));

	daemon_teardown(&fixture);
	swallow_end(&swallowed);
}

/* clawtilla.yaml as the fixture wrote it, plus @integrations; reloaded. */
static void
hand_edit(
	DaemonFixture *fixture,
	const gchar   *original,
	const gchar   *integrations
){
	g_autofree gchar *path = g_build_filename(fixture->dir, "config.yaml",
	                                          NULL);
	g_autofree gchar *text = g_strconcat(original, integrations, NULL);
	g_autoptr(JsonNode) reloaded = NULL;

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	reloaded = ask(fixture, "control.reload", "{}");
	g_assert_true(reply_ok(reloaded));
}

/* The id of the newest config revision. */
static gint64
newest_config_revision(
	DaemonFixture *fixture
){
	g_autoptr(JsonNode) listed = ask(fixture, "revision.list",
		"{\"kind\":\"config\",\"subject\":\"config\"}");
	JsonObject *result;
	JsonArray *revisions;

	g_assert_true(reply_ok(listed));
	result = json_object_get_object_member(json_node_get_object(listed),
	                                       "payload");
	g_assert_nonnull(result);
	revisions = json_object_get_array_member(result, "revisions");
	g_assert_cmpuint(json_array_get_length(revisions), >, 0);
	return json_object_get_int_member(
		json_array_get_object_element(revisions, 0), "id");
}

/*
 * A revision that puts emb, embedded, under a scope: all matrix-glib
 * integration -- made by hand, which is the one way to get such a
 * version recorded, since every other door refuses it -- restored over
 * a config where emb renders: refused, naming emb, nothing saved.
 */
static void
test_restore_refused_on_matrix_glib(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) refused = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *original = NULL;
	g_autofree gchar *payload = NULL;
	gint64 bad;
	Swallowed swallowed;

	swallow_begin(&swallowed);
	daemon_setup(&fixture, NULL);
	path = g_build_filename(fixture.dir, "config.yaml", NULL);
	g_assert_true(g_file_get_contents(path, &original, NULL, NULL));

	hand_edit(&fixture, original, FLEET_MATRIX("matrix-glib"));
	bad = newest_config_revision(&fixture);
	hand_edit(&fixture, original, FLEET_MATRIX("libsoup"));
	g_assert_cmpint(newest_config_revision(&fixture), >, bad);

	payload = g_strdup_printf("{\"id\":\"%" G_GINT64_FORMAT "\"}", bad);
	refused = ask(&fixture, "revision.restore", payload);
	g_assert_false(reply_ok(refused));
	g_test_message("refused: %s", error_message(refused));
	g_assert_nonnull(strstr(error_message(refused), "nothing was saved"));
	g_assert_nonnull(strstr(error_message(refused), "emb ("));
	g_assert_null(strstr(error_message(refused), "proc ("));

	/* still on libsoup, in memory and on disk */
	g_assert_true(saved_has(&fixture, "backend: libsoup"));
	g_assert_false(saved_has(&fixture, "backend: matrix-glib"));
	g_assert_false(agent_wants_glib(&fixture, "emb"));

	daemon_teardown(&fixture);
	swallow_end(&swallowed);
}

/*
 * A version naming its token file restores (VENTURE #736): the history
 * keeps `access_token: {file: ...}` as written, where it used to keep
 * `{[REDACTED]`, which did not parse.
 */
static void
test_restore_with_a_token_file(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) restored = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *original = NULL;
	g_autofree gchar *payload = NULL;
	ClawtIntegrationConfig *home;
	gint64 wanted;
	Swallowed swallowed;

	swallow_begin(&swallowed);
	daemon_setup(&fixture, NULL);
	path = g_build_filename(fixture.dir, "config.yaml", NULL);
	g_assert_true(g_file_get_contents(path, &original, NULL, NULL));

	hand_edit(&fixture, original, FLEET_MATRIX("libsoup"));
	wanted = newest_config_revision(&fixture);
	hand_edit(&fixture, original, "");
	g_assert_null(clawt_config_get_integration(
		clawt_daemon_get_config(fixture.daemon), "home"));

	payload = g_strdup_printf("{\"id\":\"%" G_GINT64_FORMAT "\"}",
	                          wanted);
	restored = ask(&fixture, "revision.restore", payload);
	g_assert_cmpstr(reply_ok(restored) ? NULL : error_message(restored), ==,
	                NULL);

	home = clawt_config_get_integration(
		clawt_daemon_get_config(fixture.daemon), "home");
	g_assert_nonnull(home);
	g_assert_true(saved_has(&fixture,
	                        "access_token: {file: hornbill-matrix-token}"));
	g_assert_false(saved_has(&fixture, "REDACTED"));

	daemon_teardown(&fixture);
	swallow_end(&swallowed);
}

/* ── The libreclaw executable ────────────────────────────────────── */

/* Writes @contents to @dir/@name and returns the path. */
static gchar *
write_binary(
	const gchar *dir,
	const gchar *name,
	const gchar *contents
){
	g_autoptr(GError) error = NULL;
	gchar *path = g_build_filename(dir, name, NULL);

	g_assert_true(g_file_set_contents(path, contents, -1, &error));
	g_assert_cmpint(g_chmod(path, 0755), ==, 0);

	return path;
}

/*
 * The word is read from the file; a missing file is "did not say", never
 * "no"; and a file rebuilt in place is read again.
 */
static void
test_probe_reads_the_file(
	void
){
	g_autofree gchar *dir = g_dir_make_tmp("clawt-mxprobe-XXXXXX", NULL);
	g_autofree gchar *with = NULL;
	g_autofree gchar *without = NULL;
	g_autofree gchar *missing = NULL;
	g_autoptr(GError) error = NULL;
	gboolean has = TRUE;

	with = write_binary(dir, "with",
	                    "\177ELF...usage...matrix-forget -c config.yaml");
	without = write_binary(dir, "without", "\177ELF...usage...matrix-verify");
	missing = g_build_filename(dir, "missing", NULL);

	g_assert_true(clawt_libreclaw_has_matrix_glib(with, &has, &error));
	g_assert_no_error(error);
	g_assert_true(has);

	g_assert_true(clawt_libreclaw_has_matrix_glib(without, &has, &error));
	g_assert_no_error(error);
	g_assert_false(has);

	g_assert_false(clawt_libreclaw_has_matrix_glib(missing, &has, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);

	/* The cached "no" must not outlive a rebuild with the channel. */
	g_free(write_binary(dir, "without",
	                    "\177ELF... a longer build with matrix-forget"));
	g_assert_true(clawt_libreclaw_has_matrix_glib(without, &has, &error));
	g_assert_true(has);

	clawt_test_remove_tree(dir);
}

/*
 * The libreclaw this tree built answers as it was built: the marker is
 * a fact about libreclaw's main(), and this is where a libreclaw that
 * moved it would be noticed.  Skipped when deps/libreclaw has no
 * executable or no record of how it was built.
 */
static void
test_probe_agrees_with_the_build(
	void
){
	g_autofree gchar *libreclaw = g_build_filename(
		CLAWT_TEST_SRCDIR, "deps", "libreclaw", "build", "release",
		"libreclaw", NULL);
	g_autofree gchar *stamp_path = g_build_filename(
		CLAWT_TEST_SRCDIR, "deps", "libreclaw", "build", "release",
		"clawtilla-deps.stamp", NULL);
	g_autofree gchar *stamp = NULL;
	g_autoptr(GError) error = NULL;
	gboolean built_with;
	gboolean has = FALSE;

	if (!g_file_test(libreclaw, G_FILE_TEST_IS_EXECUTABLE) ||
	    !g_file_get_contents(stamp_path, &stamp, NULL, NULL)) {
		g_test_skip("deps/libreclaw is not built here");
		return;
	}

	built_with = strstr(stamp, "\nflags MATRIX_GLIB=1") != NULL;

	g_assert_true(clawt_libreclaw_has_matrix_glib(libreclaw, &has, &error));
	g_assert_no_error(error);
	g_assert_cmpint(has, ==, built_with);
}

/*
 * A process agent that wants the channel is refused on a libreclaw that
 * lacks it, naming the binary and the build; started on one that has
 * it; and not asked at all when it does not want it.
 */
static void
test_start_refuses_a_libreclaw_without_it(
	void
){
	g_autofree gchar *dir = g_dir_make_tmp("clawt-mxstart-XXXXXX", NULL);
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(ClawtProcessRuntime) runtime = NULL;
	g_autofree gchar *with = NULL;
	g_autofree gchar *without = NULL;
	g_autofree gchar *yaml = NULL;
	g_auto(GStrv) argv = NULL;
	g_auto(GStrv) env = NULL;
	g_autoptr(GError) error = NULL;

	yaml = g_strdup_printf("daemon:\n  state_dir: \"%s/state\"\n"
	                       "defaults:\n  workspace_root: \"%s/agents\"\n"
	                       "agents:\n  - id: proc\n", dir, dir);
	config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);

	with = write_binary(dir, "libreclaw-with", "#!/bin/sh\n# matrix-forget\n");
	without = write_binary(dir, "libreclaw-without", "#!/bin/sh\nexit 0\n");

	runtime = clawt_process_runtime_new(clawt_config_get_agent(config,
	                                                           "proc"),
	                                    "/dev/null");
	clawt_process_runtime_set_wants_matrix_glib(runtime, TRUE);

	clawt_process_runtime_set_binary(runtime, without);
	g_assert_false(clawt_process_runtime_prepare(runtime, &argv, &env,
	                                             &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
	g_assert_nonnull(strstr(error->message, without));
	g_assert_nonnull(strstr(error->message, "MATRIX_GLIB"));
	g_assert_nonnull(strstr(error->message, "backend: libsoup"));
	g_clear_error(&error);

	clawt_process_runtime_set_binary(runtime, with);
	g_assert_true(clawt_process_runtime_prepare(runtime, &argv, &env,
	                                            &error));
	g_assert_no_error(error);
	g_clear_pointer(&argv, g_strfreev);
	g_clear_pointer(&env, g_strfreev);

	clawt_process_runtime_set_wants_matrix_glib(runtime, FALSE);
	clawt_process_runtime_set_binary(runtime, without);
	g_assert_true(clawt_process_runtime_prepare(runtime, &argv, &env,
	                                            &error));
	g_assert_no_error(error);

	clawt_test_remove_tree(dir);
}

/* The start's refusal, logged as it fails; anything else is counted. */
static void
swallow_start_refusal(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	guint *unexpected = user_data;

	(void)domain;
	(void)level;

	if (strstr(message, "was built without it") != NULL)
		return;

	g_printerr("unexpected warning: %s\n", message);
	(*unexpected)++;
}

/*
 * The daemon's own start path tells the runtime what the agent's Matrix
 * channel is: without that, the refusal above is a setter nothing calls,
 * and an agent on matrix-glib started on a libreclaw without it as it
 * did before 0.94.0.
 */
static void
test_daemon_start_refuses_a_libreclaw_without_it(
	void
){
	g_autofree gchar *bin = g_dir_make_tmp("clawt-mxbin-XXXXXX", NULL);
	g_autofree gchar *without = NULL;
	DaemonFixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	GLogLevelFlags fatal;
	guint unexpected = 0;
	guint handler;
	gboolean started;

	without = write_binary(bin, "libreclaw", "#!/bin/sh\nexit 0\n");

	daemon_setup_with(&fixture,
	                  "integrations:\n"
	                  "  - name: home\n"
	                  "    type: matrix\n"
	                  "    scope: selected\n"
	                  "    agents: [proc]\n"
	                  "    homeserver: https://matrix.example.org\n"
	                  "    user_id: \"@proc:example.org\"\n"
	                  "    access_token: {file: hornbill-matrix-token}\n"
	                  "    backend: matrix-glib\n",
	                  without);

	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
	                            swallow_start_refusal, &unexpected);

	started = clawt_daemon_start_agent(fixture.daemon, "proc", &error);

	g_log_remove_handler(G_LOG_DOMAIN, handler);
	g_log_set_always_fatal(fatal);

	g_assert_false(started);
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, without));
	g_assert_nonnull(strstr(error->message, "was built without it"));
	g_assert_cmpuint(unexpected, ==, 0);

	daemon_teardown(&fixture);
	clawt_test_remove_tree(bin);
}

int
main(
	int   argc,
	char *argv[]
){
	clawt_test_init(&argc, &argv);

	g_test_add_func("/matrix-default/add/writes-matrix-glib",
	                test_add_writes_matrix_glib);
	g_test_add_func("/matrix-default/add/two-secrets",
	                test_two_secrets_are_both_saved);
	g_test_add_func("/matrix-default/add/named-backend-kept",
	                test_add_keeps_a_named_backend);
	g_test_add_func("/matrix-default/add/other-types-untouched",
	                test_add_leaves_other_types_alone);
	g_test_add_func("/matrix-default/add/embedded-refused",
	                test_add_refuses_an_embedded_agent);
	g_test_add_func("/matrix-default/update/embedded-refused-undone",
	                test_update_refuses_and_undoes);
	g_test_add_func("/matrix-default/update/existing-not-blamed",
	                test_update_is_not_blamed_for_what_was_there);
	g_test_add_func("/matrix-default/update/null-number-is-unset",
	                test_update_null_number_is_unset);
	g_test_add_func("/matrix-default/update/every-secret",
	                test_update_writes_every_secret);
	g_test_add_func("/matrix-default/update/refused-leaves-nothing",
	                test_a_refused_update_leaves_nothing);
	g_test_add_func("/matrix-default/set/embedded-refused",
	                test_set_embedded_refused_on_matrix_glib);
	g_test_add_func("/matrix-default/create/embedded-refused",
	                test_create_embedded_refused_on_matrix_glib);
	g_test_add_func("/matrix-default/create/embedded-on-libsoup",
	                test_create_embedded_allowed_on_libsoup);
	g_test_add_func("/matrix-default/import/embedded-refused",
	                test_import_refused_on_matrix_glib);
	g_test_add_func("/matrix-default/import/embedded-on-libsoup",
	                test_import_allowed_on_libsoup);
	g_test_add_func("/matrix-default/restore/embedded-refused",
	                test_restore_refused_on_matrix_glib);
	g_test_add_func("/matrix-default/restore/token-file",
	                test_restore_with_a_token_file);
	g_test_add_func("/matrix-default/existing-stays-libsoup",
	                test_existing_without_backend_stays_libsoup);
	g_test_add_func("/matrix-default/probe/reads-the-file",
	                test_probe_reads_the_file);
	g_test_add_func("/matrix-default/probe/agrees-with-the-build",
	                test_probe_agrees_with_the_build);
	g_test_add_func("/matrix-default/start/refuses-without-channel",
	                test_start_refuses_a_libreclaw_without_it);
	g_test_add_func("/matrix-default/start/daemon-refuses-without-channel",
	                test_daemon_start_refuses_a_libreclaw_without_it);

	return g_test_run();
}
