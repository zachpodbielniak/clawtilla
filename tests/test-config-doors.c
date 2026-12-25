/*
 * test-config-doors.c - What a request may put in the configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A request that changes the fleet either changes what it says it did or
 * is refused where it arrives, with nothing changed:
 *
 *   - free text with a control character or a line separator in it, from a
 *     client or an agent's tool, is refused before anything is written;
 *   - text that is not a number, or not true or false, is refused for a
 *     setting that is one, at every door, and one list of words says what
 *     true and false are;
 *   - a name the fleet does not have is refused by a request that would
 *     otherwise do nothing for it, or save it for nobody;
 *   - what an integration does not write is not reported as if it did;
 *   - a value set under a section the file left empty is really set, and
 *     one that has nowhere to go is refused;
 *   - room.set judges everything before it applies any of it, and its
 *     members as room.create does;
 *   - a shared folder is not added to an agent whose computer is another
 *     record's;
 *   - a config version put back keeps the secrets the history left out;
 *   - a message nobody's mailbox has room for is refused and not recorded;
 *   - a provider no agent can run on, a setting inside a list and a choice
 *     an integration or a trigger does not have are refused, and said at
 *     load when the file already holds one;
 *   - work for an agent whose mailbox takes nothing fails, saying why.
 *
 * Hermetic: a scratch daemon, no agent process, no network.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"

#include "chat/clawt-room-manager.h"
#include "clawt-store-writer.h"
#include "core/clawt-daemon-private.h"

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	ClawtDaemon  *daemon;
	GMainContext *context;
} Fixture;

/* An agent whose mailbox.db is a directory before the daemon starts. */
static const gchar *shut_out = NULL;

/* @id's mailbox file is something SQLite cannot open. */
static void
block_mailbox(
	Fixture     *fixture,
	const gchar *id
){
	g_autofree gchar *path = g_build_filename(fixture->dir, "state",
	                                          "agents", id, "mailbox.db",
	                                          NULL);

	g_assert_cmpint(g_mkdir_with_parents(path, 0700), ==, 0);
}

static void
fixture_setup(
	Fixture     *fixture,
	const gchar *body
){
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-doors-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
	                                        NULL);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"%s",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, fixture->dir, body);
	g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1,
	                                  &error));
	g_assert_no_error(error);

	if (shut_out != NULL)
		block_mailbox(fixture, shut_out);

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	fixture->daemon = clawt_daemon_new(fixture->config_path,
	                                   fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);
}

static void
fixture_teardown(
	Fixture *fixture
){
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);

	while (g_main_context_iteration(fixture->context, FALSE))
		;

	g_main_context_pop_thread_default(fixture->context);
	g_clear_pointer(&fixture->context, g_main_context_unref);
	clawt_test_remove_tree(fixture->dir);
	g_clear_pointer(&fixture->dir, g_free);
	g_clear_pointer(&fixture->config_path, g_free);
}

/* One request, made in-process; its answer. */
static JsonNode *
ask(
	Fixture     *fixture,
	const gchar *kind,
	const gchar *payload_json
){
	g_autoptr(JsonNode) frame = clawt_ipc_request_new(kind, "t1");
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;

	json_parser_load_from_data(parser, payload_json, -1, &error);
	g_assert_no_error(error);
	clawt_ipc_frame_set_payload(frame,
		json_node_copy(json_parser_get_root(parser)));

	return clawt_daemon_handle_request(fixture->daemon, frame);
}

static void
assert_done(
	Fixture     *fixture,
	const gchar *kind,
	const gchar *payload_json
){
	g_autoptr(JsonNode) reply = ask(fixture, kind, payload_json);

	if (clawt_ipc_frame_is_error(reply)) {
		g_autofree gchar *text = json_to_string(reply, FALSE);

		g_error("%s %s: %s", kind, payload_json, text);
	}
}

/* Refused, saying @needle, with the configuration file as it was. */
static void
assert_refused(
	Fixture     *fixture,
	const gchar *kind,
	const gchar *payload_json,
	const gchar *needle
){
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	g_autofree gchar *held_before =
		clawt_config_to_string(clawt_daemon_get_config(fixture->daemon));
	g_autofree gchar *held_after = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(JsonNode) reply = NULL;

	g_assert_true(g_file_get_contents(fixture->config_path, &before, NULL,
	                                  NULL));
	reply = ask(fixture, kind, payload_json);
	text = json_to_string(reply, FALSE);
	g_test_message("%s: %s", kind, text);
	g_assert_true(clawt_ipc_frame_is_error(reply));
	g_assert_nonnull(strstr(text, needle));

	g_assert_true(g_file_get_contents(fixture->config_path, &after, NULL,
	                                  NULL));
	g_assert_cmpstr(after, ==, before);
	held_after =
		clawt_config_to_string(clawt_daemon_get_config(fixture->daemon));
	g_assert_cmpstr(held_after, ==, held_before);
}

static const gchar TWO_AGENTS[] =
	"agents:\n"
	"  - id: chief\n"
	"    computer:\n      type: none\n"
	"  - id: bob\n"
	"    computer:\n      type: none\n";

/* ── Free text ───────────────────────────────────────────────────── */

/*
 * Every request that writes free text, with a character that has no
 * place in it; and the same with an ordinary text, so the refusal is
 * known to be about the character.
 */
static void
test_text_is_judged_where_it_arrives(void)
{
	static const struct {
		const gchar *kind;
		const gchar *format;   /* %s is the text */
	} doors[] = {
		{ "room.create", "{\"room\":\"r%u\",\"name\":\"%s\"}" },
		{ "room.set", "{\"room\":\"ops\",\"x\":\"%u\",\"name\":\"%s\"}" },
		{ "team.create", "{\"id\":\"t%u\",\"name\":\"%s\"}" },
		{ "team.set",
		  "{\"team\":\"crew\",\"x\":\"%u\",\"key\":\"description\","
		  "\"value\":\"%s\"}" },
		{ "project.create", "{\"project\":\"p%u\",\"goal\":\"%s\"}" },
		{ "project.set",
		  "{\"project\":\"site\",\"x\":\"%u\",\"key\":\"goal\","
		  "\"value\":\"%s\"}" },
		{ "routine.add",
		  "{\"id\":\"n%u\",\"agent\":\"chief\",\"schedule\":\"daily\","
		  "\"at\":\"09:00\",\"instructions\":\"%s\"}" },
		{ "trigger.add",
		  "{\"id\":\"g%u\",\"agent\":\"chief\",\"instructions\":\"%s\"}" },
		{ "agent.create", "{\"id\":\"a%u\",\"description\":\"%s\"}" },
		{ "agent.set",
		  "{\"agent\":\"chief\",\"x\":\"%u\",\"key\":\"description\","
		  "\"value\":\"%s\"}" },
		{ "integration.add",
		  "{\"name\":\"i%u\",\"type\":\"libresearch\","
		  "\"description\":\"%s\"}" },
		{ "agent.mount.add",
		  "{\"agent\":\"chief\",\"x\":\"%u\",\"source\":\"/usr/share\",\"relabel\":\"none\","
		  "\"target\":\"/mnt/%s\"}" },
		{ "account.add",
		  "{\"id\":\"w%u\",\"provider\":\"claude-code\","
		  "\"config_dir\":\"/tmp/none\",\"description\":\"%s\"}" }
	};
	static const struct {
		const gchar *text;
		const gchar *needle;
	} bad[] = {
		{ "a\\u2028b", "U+2028" },
		{ "a\\u0085b", "U+0085" },
		{ "a\\rb", "U+000D" },
		{ "a\\u001bb", "U+001B" }
	};
	Fixture fixture = { 0 };
	guint i;
	guint j;

	fixture_setup(&fixture, TWO_AGENTS);
	assert_done(&fixture, "room.create", "{\"room\":\"ops\"}");
	assert_done(&fixture, "team.create", "{\"id\":\"crew\"}");
	assert_done(&fixture, "project.create", "{\"project\":\"site\"}");

	for (i = 0; i < G_N_ELEMENTS(doors); i++) {
		g_autofree gchar *head = NULL;
		g_autofree gchar *fine = NULL;
		const gchar *hole = strstr(doors[i].format, "%u");
		const gchar *text = strstr(doors[i].format, "%s");

		head = g_strdup_printf("%.*s%u%.*s",
			(gint)(hole - doors[i].format), doors[i].format, i,
			(gint)(text - hole - 2), hole + 2);

		for (j = 0; j < G_N_ELEMENTS(bad); j++) {
			g_autofree gchar *payload = g_strconcat(head, bad[j].text, text + 2,
			                                        NULL);

			assert_refused(&fixture, doors[i].kind, payload,
			               bad[j].needle);
		}

		fine = g_strconcat(head, "Caf\xc3\xa9 & co", text + 2, NULL);
		assert_done(&fixture, doors[i].kind, fine);
	}

	/* A name is one line; a description may be several. */
	assert_refused(&fixture, "room.set",
	               "{\"room\":\"ops\",\"name\":\"a\\nb\"}", "one line");
	assert_refused(&fixture, "team.set",
	               "{\"team\":\"crew\",\"key\":\"name\",\"value\":\"a\\nb\"}",
	               "one line");
	assert_done(&fixture, "agent.set",
	            "{\"agent\":\"chief\",\"key\":\"description\","
	            "\"value\":\"a\\r\\nb\\n\\tc\"}");

	fixture_teardown(&fixture);
}

/* ── Numbers and flags ───────────────────────────────────────────── */

typedef struct {
	const gchar *kind;
	const gchar *payload;
	const gchar *needle;
} Door;

static const gchar FURNISHED[] =
	"agents:\n"
	"  - id: chief\n"
	"    computer:\n      type: none\n"
	"  - id: bob\n"
	"    computer:\n      type: none\n"
	"teams:\n"
	"  - id: crew\n"
	"projects:\n"
	"  - id: site\n"
	"rooms:\n"
	"  - id: ops\n    members: [chief]\n"
	"routines:\n"
	"  - id: r1\n    agent: chief\n    schedule: daily\n    at: '09:00'\n"
	"    instructions: look\n    jitter_seconds: 7\n    enabled: false\n"
	"triggers:\n"
	"  - id: t1\n    agent: chief\n    instructions: look\n"
	"integrations:\n"
	"  - name: alerts\n    type: notify\n    scope: none\n";

/*
 * A number or a flag given as something else, at each door that writes
 * one: refused, with nothing changed.  Every row was saved as 0, as false
 * or as the reader's fallback, and reported as saved.
 */
static void
test_numbers_and_flags_are_judged(void)
{
	static const Door doors[] = {
		{ "agent.set",
		  "{\"agent\":\"chief\",\"key\":\"session.max_age_minutes\","
		  "\"value\":\"abc\"}", "whole number" },
		{ "agent.set",
		  "{\"agent\":\"chief\",\"key\":\"session.max_age_minutes\","
		  "\"value\":\"3x\"}", "whole number" },
		{ "agent.set",
		  "{\"agent\":\"chief\",\"key\":\"session.max_sessions\","
		  "\"value\":\"0\"}", "positive number" },
		{ "agent.set",
		  "{\"agent\":\"chief\",\"key\":\"mailbox.max_depth\","
		  "\"value\":\"lots\"}", "whole number" },
		{ "agent.set",
		  "{\"agent\":\"chief\",\"key\":\"runtime.autostart\","
		  "\"value\":\"maybe\"}", "true or false" },
		{ "agent.set",
		  "{\"agent\":\"chief\",\"key\":\"runtime.autostart\","
		  "\"value\":[true]}", "not a list" },
		{ "agent.create",
		  "{\"id\":\"new\",\"vm_cpus\":\"lots\"}", "whole number" },
		{ "team.set",
		  "{\"team\":\"crew\",\"key\":\"order\",\"value\":\"abc\"}",
		  "whole number" },
		{ "team.set",
		  "{\"team\":\"crew\",\"key\":\"colour\",\"value\":\"red\"}",
		  "no setting" },
		{ "routine.update", "{\"id\":\"r1\",\"enabled\":\"maybe\"}",
		  "true or false" },
		{ "routine.update", "{\"id\":\"r1\",\"jitter_seconds\":\"soon\"}",
		  "whole number" },
		{ "trigger.update", "{\"id\":\"t1\",\"worktree\":\"maybe\"}",
		  "true or false" },
		{ "integration.update",
		  "{\"name\":\"alerts\",\"enabled\":\"maybe\"}", "true or false" },
		{ "room.set", "{\"room\":\"ops\",\"require_mention\":\"maybe\"}",
		  "true or false" },
		{ "room.create",
		  "{\"room\":\"two\",\"require_mention\":\"maybe\"}",
		  "true or false" },
		{ "incident.configure", "{\"enabled\":\"maybe\"}", "true or false" },
		{ "office.set", "{\"enabled\":\"maybe\"}", "true or false" },
		{ "broker.serve", "{\"enabled\":\"maybe\"}", "true or false" },
		{ "connector.settings", "{\"max_result_bytes\":\"abc\"}",
		  "whole number" },
		{ "agent.mount.add",
		  "{\"agent\":\"chief\",\"source\":\"/usr/share\","
		  "\"relabel\":\"none\",\"target\":\"/mnt/x\","
		  "\"required\":\"maybe\"}", "true or false" }
	};
	Fixture fixture = { 0 };
	guint i;

	fixture_setup(&fixture, FURNISHED);

	for (i = 0; i < G_N_ELEMENTS(doors); i++)
		assert_refused(&fixture, doors[i].kind, doors[i].payload,
		               doors[i].needle);

	/* And a JSON number is a number, not a value left out. */
	assert_done(&fixture, "agent.create", "{\"id\":\"new\",\"vm_cpus\":3}");
	g_assert_cmpint(clawt_agent_config_get_int(
		clawt_config_get_agent(clawt_daemon_get_config(fixture.daemon),
		                       "new"), "computer.vm.cpus"), ==, 3);

	fixture_teardown(&fixture);
}

/*
 * What is accepted is what is read: one list of words for a flag, at
 * every door, and written as the flag it is.
 */
static void
test_a_flag_is_one_list_of_words(void)
{
	static const struct {
		const gchar *json;
		gboolean     on;
	} words[] = {
		{ "\"on\"", TRUE },    { "\"off\"", FALSE },
		{ "\"Yes\"", TRUE },   { "\"No\"", FALSE },
		{ "\"1\"", TRUE },     { "\"0\"", FALSE },
		{ "\"TRUE\"", TRUE },  { "\"false\"", FALSE },
		{ "true", TRUE },      { "false", FALSE },
		{ "1", TRUE },         { "0", FALSE }
	};
	Fixture fixture = { 0 };
	guint i;

	fixture_setup(&fixture, FURNISHED);

	for (i = 0; i < G_N_ELEMENTS(words); i++) {
		g_autofree gchar *agent = g_strdup_printf(
			"{\"agent\":\"chief\",\"key\":\"browser.allow_scripts\","
			"\"value\":%s}", words[i].json);
		g_autofree gchar *routine = g_strdup_printf(
			"{\"id\":\"r1\",\"worktree\":%s}", words[i].json);
		g_autofree gchar *room = g_strdup_printf(
			"{\"room\":\"ops\",\"require_mention\":%s}", words[i].json);
		g_autofree gchar *integration = g_strdup_printf(
			"{\"name\":\"alerts\",\"enabled\":%s}", words[i].json);
		g_autofree gchar *text = NULL;
		g_autoptr(ClawtConfig) again = NULL;
		g_autoptr(GError) error = NULL;
		ClawtAgentConfig *chief;

		assert_done(&fixture, "agent.set", agent);
		assert_done(&fixture, "routine.update", routine);
		assert_done(&fixture, "room.set", room);
		assert_done(&fixture, "integration.update", integration);

		g_assert_true(g_file_get_contents(fixture.config_path, &text, NULL,
		                                  NULL));
		again = clawt_config_load_from_string(text, &error);
		g_assert_no_error(error);
		chief = clawt_config_get_agent(again, "chief");
		g_assert_cmpstr(clawt_agent_config_get_string(chief,
		                                              "browser.allow_scripts"),
		                ==, words[i].on ? "true" : "false");
		g_assert_cmpint(clawt_routine_get_boolean(
			clawt_config_get_routine(again, "r1"), "worktree"), ==,
			words[i].on);
		g_assert_cmpint(clawt_integration_config_get_enabled(
			clawt_config_get_integration(again, "alerts")), ==,
			words[i].on);
	}

	/* An empty field is "not set": the default is read again. */
	assert_done(&fixture, "routine.update",
	            "{\"id\":\"r1\",\"jitter_seconds\":\"\"}");
	g_assert_false(clawt_routine_has_key(
		clawt_config_get_routine(clawt_daemon_get_config(fixture.daemon),
		                         "r1"), "jitter_seconds"));

	fixture_teardown(&fixture);
}

/* The setter itself, for a door that has no check of its own. */
static void
test_the_setter_refuses_what_it_cannot_read(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
		"agents:\n  - id: chief\n    session:\n      max_sessions: 4\n",
		&error);
	ClawtAgentConfig *chief = clawt_config_get_agent(config, "chief");

	g_assert_no_error(error);
	g_assert_false(clawt_agent_config_set_from_string(
		chief, "session.max_sessions", "abc"));
	g_assert_cmpint(clawt_agent_config_get_int(chief, "session.max_sessions"),
	                ==, 4);
	g_assert_false(clawt_agent_config_set_from_string(
		chief, "runtime.autostart", "maybe"));
	g_assert_false(clawt_agent_config_has_key(chief, "runtime.autostart"));
	g_assert_true(clawt_agent_config_set_from_string(
		chief, "session.max_sessions", "6"));
	g_assert_cmpint(clawt_agent_config_get_int(chief, "session.max_sessions"),
	                ==, 6);
	g_assert_true(clawt_agent_config_set_from_string(
		chief, "runtime.autostart", "On"));
	g_assert_cmpstr(clawt_agent_config_get_string(chief, "runtime.autostart"),
	                ==, "true");
}

/*
 * The same mistake made by hand in the file is said at load, and a file
 * without one says nothing.
 */
static void
test_a_bad_number_in_the_file_is_said(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
		"daemon:\n  tailscale: perhaps\n"
		"agents:\n  - id: chief\n    session:\n      max_age_minutes: 3x\n"
		"routines:\n  - id: r1\n    agent: chief\n    instructions: a\n"
		"    schedule: daily\n    at: '09:00'\n    enabled: 1\n"
		"    worktree: si\n", &error);
	g_autofree gchar *said = NULL;
	GPtrArray *warnings;

	g_assert_no_error(error);
	warnings = clawt_config_get_warnings(config);
	g_ptr_array_add(warnings, NULL);
	said = g_strjoinv("\n", (gchar **)warnings->pdata);
	g_ptr_array_set_size(warnings, (gint)warnings->len - 1);

	g_assert_nonnull(strstr(said, "'perhaps' is not a value for "
	                              "daemon.tailscale"));
	g_assert_nonnull(strstr(said, "'3x' is not a value for "
	                              "session.max_age_minutes"));
	g_assert_nonnull(strstr(said, "'si' is not a value for worktree"));
	g_assert_null(strstr(said, "for enabled"));
	g_assert_true(clawt_routine_get_boolean(
		clawt_config_get_routine(config, "r1"), "enabled"));
}

/* ── Names nobody has ────────────────────────────────────────────── */

/*
 * A typo in a name, at each door that answered "ok" to one: refused as
 * not found, naming it where the message can, and nothing written.
 */
static void
test_an_unknown_name_is_refused(void)
{
	static const Door doors[] = {
		{ "agent.stop", "{\"agent\":\"typo\"}", "typo" },
		{ "agent.reorder", "{\"agents\":\"typo,other\"}", "typo" },
		{ "fleet.reorder", "{\"entries\":\"a:typo,r:nowhere\"}", "typo" },
		{ "control.resume", "{\"agent\":\"typo\"}", "typo" },
		{ "notice.unmute", "{\"agent\":\"typo\"}", "no agent" },
		{ "computer.release", "{\"agent\":\"typo\"}", "typo" },
		{ "teach.remove", "{\"id\":\"typo\"}", "no recording" },
		{ "routine.history", "{\"id\":\"typo\"}", "no routine" },
		{ "trigger.capture", "{\"id\":\"typo\"}", "no trigger" },
		{ "trigger.deliveries", "{\"id\":\"typo\"}", "no trigger" },
		{ "trigger.update", "{\"id\":\"t1\",\"agent\":\"typo\"}", "typo" },
		{ "trigger.update", "{\"id\":\"t1\",\"agents\":\"bob, typo\"}",
		  "typo" },
		{ "trigger.update", "{\"id\":\"t1\",\"agents\":[\"typo\"]}",
		  "typo" },
		{ "trigger.update", "{\"id\":\"t1\",\"room\":\"typo\"}",
		  "no room" },
		{ "trigger.add",
		  "{\"id\":\"t2\",\"agent\":\"typo\",\"instructions\":\"x\"}",
		  "typo" },
		{ "integration.update",
		  "{\"name\":\"alerts\",\"scope\":\"selected\","
		  "\"agents\":[\"bob\",\"typo\"]}", "typo" },
		{ "integration.update",
		  "{\"name\":\"alerts\",\"agent\":\"typo\",\"title\":\"x\"}",
		  "typo" },
		{ "integration.add",
		  "{\"name\":\"more\",\"type\":\"notify\","
		  "\"scope\":\"selected\",\"agents\":[\"typo\"]}", "typo" },
		{ "project.set",
		  "{\"project\":\"site\",\"key\":\"agents\","
		  "\"value\":\"bob,typo\"}", "typo" },
		{ "project.set",
		  "{\"project\":\"site\",\"key\":\"review_by\","
		  "\"value\":\"typo\"}", "typo" },
		{ "project.create",
		  "{\"project\":\"new\",\"review_by\":\"typo\"}", "typo" },
		{ "project.set",
		  "{\"project\":\"site\",\"key\":\"directory\","
		  "\"value\":\".\"}", "not a full path" },
		{ "project.set",
		  "{\"project\":\"site\",\"key\":\"directory\","
		  "\"value\":\"~other/repo\"}", "not a full path" },
		{ "project.create",
		  "{\"project\":\"new\",\"directory\":\"src/new\"}",
		  "not a full path" },
		/* this one ended the daemon: written, unreadable, no error set */
		{ "skill.create",
		  "{\"name\":\"bad\",\"description\":\"use <b>it</b>\","
		  "\"body\":\"x\"}", "description" },
		{ "revision.list", "{\"kind\":\"shwo\"}", "shwo" },
		{ "revision.list",
		  "{\"kind\":\"persona\",\"subject\":\"typo/SOUL.org\"}",
		  "typo/SOUL.org" },
		{ "revision.list",
		  "{\"kind\":\"skill\",\"subject\":\"typo\"}", "typo" },
		{ "revision.restore", "{\"id\":\"1x\"}", "1x" },
		{ "revision.show", "{\"id\":\"1x\"}", "1x" },
		{ "revision.diff", "{\"from\":\"1\",\"to\":\"2x\"}", "2x" },
		{ "agent.set",
		  "{\"agent\":\"chief\",\"key\":\"review_by\","
		  "\"value\":\"typo\"}", "typo" },
		{ "agent.set",
		  "{\"agent\":\"chief\",\"key\":\"review_by\","
		  "\"value\":\"chief\"}", "own work" },
		{ "skill.assign", "{\"name\":\"typo\",\"agent\":\"chief\"}",
		  "no skill" }
	};
	/* And the same requests with a name there is. */
	static const Door fine[] = {
		{ "agent.reorder", "{\"agents\":\"bob,typo,chief\"}", NULL },
		{ "fleet.reorder", "{\"entries\":\"r:ops,a:chief\"}", NULL },
		{ "control.resume", "{\"agent\":\"chief\"}", NULL },
		{ "computer.release", "{\"agent\":\"chief\"}", NULL },
		{ "routine.history", "{\"id\":\"r1\"}", NULL },
		{ "trigger.capture", "{\"id\":\"t1\"}", NULL },
		{ "trigger.deliveries", "{\"id\":\"t1\"}", NULL },
		{ "trigger.deliveries", "{}", NULL },
		{ "trigger.update",
		  "{\"id\":\"t1\",\"agent\":\"bob\",\"agents\":\"chief\","
		  "\"room\":\"ops\"}", NULL },
		{ "trigger.update", "{\"id\":\"t1\",\"room\":\"dm:chief:user\"}",
		  NULL },
		/* an agent's id is the operator's chat with it */
		{ "trigger.update", "{\"id\":\"t1\",\"room\":\"bob\"}", NULL },
		{ "integration.update",
		  "{\"name\":\"alerts\",\"scope\":\"selected\","
		  "\"agents\":[\"bob\"]}", NULL },
		{ "project.set",
		  "{\"project\":\"site\",\"key\":\"agents\","
		  "\"value\":\"bob, chief\"}", NULL },
		{ "project.set",
		  "{\"project\":\"site\",\"key\":\"review_by\","
		  "\"value\":\"lead\"}", NULL },
		{ "agent.set",
		  "{\"agent\":\"chief\",\"key\":\"review_by\","
		  "\"value\":\"operator\"}", NULL },
		{ "agent.set",
		  "{\"agent\":\"chief\",\"key\":\"review_by\","
		  "\"value\":\"bob\"}", NULL },
		{ "project.set",
		  "{\"project\":\"site\",\"key\":\"directory\","
		  "\"value\":\"/src/site\"}", NULL },
		{ "project.set",
		  "{\"project\":\"site\",\"key\":\"directory\","
		  "\"value\":\"\"}", NULL },
		{ "revision.list", "{\"kind\":\"config\"}", NULL },
		/* a real agent's file with no version yet is an empty list */
		{ "revision.list",
		  "{\"kind\":\"persona\",\"subject\":\"chief/NOPE.org\"}",
		  NULL },
		{ "agent.stop", "{\"agent\":\"chief\"}", NULL }
	};
	Fixture fixture = { 0 };
	guint i;

	fixture_setup(&fixture, FURNISHED);

	for (i = 0; i < G_N_ELEMENTS(doors); i++)
		assert_refused(&fixture, doors[i].kind, doors[i].payload,
		               doors[i].needle);

	for (i = 0; i < G_N_ELEMENTS(fine); i++)
		assert_done(&fixture, fine[i].kind, fine[i].payload);

	/* below the home directory: stored as given, and read as the path */
	{
		ClawtConfig *config;
		g_autoptr(ClawtProjectSpec) project = NULL;
		g_autofree gchar *path = g_build_filename(g_get_home_dir(), "repo",
		                                          NULL);
		g_autofree gchar *text = NULL;

		assert_done(&fixture, "project.set",
		            "{\"project\":\"site\",\"key\":\"directory\","
		            "\"value\":\"~/repo\"}");
		config = clawt_daemon_get_config(fixture.daemon);
		project = clawt_config_get_project(config, "site");
		g_assert_cmpstr(project->directory, ==,
		                path);
		g_assert_true(g_file_get_contents(fixture.config_path, &text, NULL,
		                                  NULL));
		g_assert_nonnull(strstr(text, "~/repo"));
	}

	fixture_teardown(&fixture);
}

/*
 * What an entry already names may stay: every client sends a list back
 * whole, so refusing a removed agent in it would freeze the entry.
 */
static void
test_a_name_already_there_may_stay(void)
{
	Fixture fixture = { 0 };

	fixture_setup(&fixture,
		"agents:\n"
		"  - id: chief\n    computer:\n      type: none\n"
		"projects:\n"
		"  - id: site\n    agents: [gone]\n    review_by: gone\n"
		"triggers:\n"
		"  - id: t1\n    agent: gone\n    agents: [gone2]\n"
		"    room: attic\n    instructions: look\n"
		"integrations:\n"
		"  - name: alerts\n    type: notify\n    scope: selected\n"
		"    agents: [gone]\n");

	assert_done(&fixture, "project.set",
	            "{\"project\":\"site\",\"key\":\"agents\","
	            "\"value\":\"gone,chief\"}");
	assert_done(&fixture, "project.set",
	            "{\"project\":\"site\",\"key\":\"review_by\","
	            "\"value\":\"gone\"}");
	assert_done(&fixture, "trigger.update",
	            "{\"id\":\"t1\",\"agent\":\"gone\",\"agents\":\"gone2\","
	            "\"room\":\"attic\",\"instructions\":\"look again\"}");
	assert_done(&fixture, "integration.update",
	            "{\"name\":\"alerts\",\"scope\":\"selected\","
	            "\"agents\":[\"gone\",\"chief\"]}");

	fixture_teardown(&fixture);
}

/* ── Values with nobody to read them ─────────────────────────────── */

/* Whether the loaded file complains of @needle. */
static gboolean
load_says(Fixture *fixture, const gchar *needle)
{
	GPtrArray *said_at_load = clawt_config_get_warnings(
		clawt_daemon_get_config(fixture->daemon));
	guint i;

	for (i = 0; i < said_at_load->len; i++)
		if (strstr(g_ptr_array_index(said_at_load, i), needle) != NULL)
			return TRUE;

	return FALSE;
}

/* The daemon prints its load warnings too; load_says() is the test. */
static void
drop_message(const gchar *domain, GLogLevelFlags level, const gchar *message,
             gpointer data)
{
	(void)data;

	if ((level & G_LOG_LEVEL_MASK) <= G_LOG_LEVEL_CRITICAL)
		g_log_default_handler(domain, level, message, NULL);
}

/*
 * A provider nothing can run was saved and refused at every turn instead,
 * and a setting inside a list was saved where nothing reads it
 * (VENTURE #1023, #1024).
 */
static void
test_a_setting_nothing_can_use_is_refused(void)
{
	Fixture fixture = { 0 };
	GLogLevelFlags fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	GLogFunc handler = g_log_set_default_handler(drop_message, NULL);

	fixture_setup(&fixture,
		"agents:\n"
		"  - id: chief\n"
		"    model:\n      provider: opencode\n"
		"    runtime:\n      cli_path: /bin/true\n"
		"    computer:\n      type: none\n"
		"  - id: bob\n"
		"    model:\n      provider: openai\n"
		"    computer:\n      type: none\n"
		"      mounts:\n        mode: ro\n");

	/* what the old spelling left behind is named, not just "could not" */
	{
		g_autofree gchar *mount = g_strdup_printf(
			"{\"agent\":\"bob\",\"source\":\"%s/share\",\"target\":\"/w\",\"create\":true}",
			fixture.dir);

		assert_refused(&fixture, "agent.mount.add", mount, "is not a list");
	}

	/* the file loads, and says so */
	g_assert_nonnull(clawt_config_get_agent(
		clawt_daemon_get_config(fixture.daemon), "bob"));
	g_assert_true(load_says(&fixture, "openai"));

	assert_refused(&fixture, "agent.set",
	               "{\"agent\":\"chief\",\"key\":\"model.provider\","
	               "\"value\":\"openai\"}", "openai");
	assert_refused(&fixture, "agent.set",
	               "{\"agent\":\"chief\",\"key\":\"model.provider\","
	               "\"value\":\"no-such\"}", "opencode");
	assert_refused(&fixture, "agent.set",
	               "{\"agent\":\"chief\",\"key\":\"computer.mounts.mode\","
	               "\"value\":\"ro\"}", "computer.mounts");
	assert_refused(&fixture, "agent.set",
	               "{\"agent\":\"chief\","
	               "\"key\":\"model.fallbacks.provider\","
	               "\"value\":\"opencode\"}", "model.fallbacks");

	assert_done(&fixture, "agent.set",
	            "{\"agent\":\"chief\",\"key\":\"model.provider\","
	            "\"value\":\"codex-cli\"}");
	/* another name of one libreclaw knows */
	assert_done(&fixture, "agent.set",
	            "{\"agent\":\"chief\",\"key\":\"model.provider\","
	            "\"value\":\"claude\"}");
	assert_done(&fixture, "agent.set",
	            "{\"agent\":\"chief\",\"key\":\"model.provider\","
	            "\"value\":\"\"}");

	fixture_teardown(&fixture);
	g_log_set_default_handler(handler, NULL);
	g_log_set_always_fatal(fatal);
}

/*
 * A choice the integration does not have: an unknown `events` word
 * silenced the notifier and an unknown `priority` was sent as normal,
 * both reported as saved (VENTURE #1023).
 */
static void
test_an_integration_choice_is_one_of_its_own(void)
{
	static const struct {
		const gchar *payload;
		const gchar *needle;
	} bad[] = {
		{ "{\"name\":\"pager\",\"events\":[\"question\",\"eror\"]}",
		  "eror" },
		{ "{\"name\":\"pager\",\"priority\":\"hihg\"}", "urgent" },
		{ "{\"name\":\"pager\",\"backend\":\"libsoup\"}", "desktop" },
		{ "{\"name\":\"pager\",\"quiet_hours\":\"at night\"}",
		  "23:00-07:00" },
		{ "{\"name\":\"mx\",\"backend\":\"ntfy\"}", "matrix-glib" },
		{ "{\"name\":\"mx\",\"encryption_share\":\"everyone\"}",
		  "cross_signed" },
		{ "{\"name\":\"tools\",\"url\":\"mcp.example.com/mcp\"}",
		  "https://" },
		{ "{\"name\":\"tools\",\"url\":\"ftp://mcp.example.com/\"}",
		  "https://" },
		{ "{\"name\":\"tools\",\"url\":\"https:///mcp\"}", "https://" }
	};
	Fixture fixture = { 0 };
	GLogLevelFlags fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	GLogFunc handler = g_log_set_default_handler(drop_message, NULL);
	ClawtIntegrationConfig *pager;
	gsize i;

	fixture_setup(&fixture,
		"agents:\n"
		"  - id: chief\n    computer:\n      type: none\n"
		"integrations:\n"
		"  - name: pager\n    type: notify\n    backend: desktop\n"
		"    enabled: false\n"
		"  - name: old\n    type: notify\n    backend: desktop\n"
		"    enabled: false\n    priority: loud\n"
		"    events: [question, eror]\n    quiet_hours: late\n"
		"  - name: mx\n    type: matrix\n    enabled: false\n"
		"  - name: tools\n    type: connector\n    provider: remote\n"
		"    url: https://mcp.example.com/mcp\n    enabled: false\n");

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
		assert_refused(&fixture, "integration.update", bad[i].payload,
		               bad[i].needle);

	assert_refused(&fixture, "integration.add",
	               "{\"name\":\"p2\",\"type\":\"notify\","
	               "\"backend\":\"desktop\",\"priority\":\"loud\"}",
	               "urgent");
	g_assert_null(clawt_config_get_integration(
		clawt_daemon_get_config(fixture.daemon), "p2"));

	/* a tool server's address: it was kept, and could never work */
	assert_refused(&fixture, "integration.add",
	               "{\"name\":\"p3\",\"type\":\"connector\","
	               "\"url\":\"not a url\"}", "https://");
	assert_refused(&fixture, "integration.add",
	               "{\"name\":\"p3\",\"type\":\"mcp\","
	               "\"url\":\"not a url\"}", "https://");
	g_assert_null(clawt_config_get_integration(
		clawt_daemon_get_config(fixture.daemon), "p3"));
	/* a path has to be on something, and `remote` has no instance */
	assert_refused(&fixture, "integration.update",
	               "{\"name\":\"tools\",\"url\":\"/api/mcp\"}", "https://");
	assert_done(&fixture, "integration.update",
	            "{\"name\":\"tools\",\"url\":\"http://[::1]:8080/mcp\"}");
	/* where the catalogue knows an instance, it is a path on that */
	assert_done(&fixture, "integration.add",
	            "{\"name\":\"forge\",\"type\":\"connector\","
	            "\"provider\":\"gitlab\",\"enabled\":false,"
	            "\"instance\":\"https://git.example.com\","
	            "\"url\":\"/api/v4/mcp\"}");
	assert_done(&fixture, "integration.update",
	            "{\"name\":\"forge\",\"url\":\"api/v5/mcp\"}");
	assert_refused(&fixture, "integration.update",
	               "{\"name\":\"forge\",\"url\":\"ftp://x/mcp\"}", "https://");

	assert_done(&fixture, "integration.update",
	            "{\"name\":\"pager\",\"events\":[\"question\",\"done\"],"
	            "\"priority\":\"high\",\"quiet_hours\":\"23:00-07:00\"}");
	/* the notifier reads them in any case, so they are taken in any */
	assert_done(&fixture, "integration.update",
	            "{\"name\":\"pager\",\"events\":[\"Question\",\"ERROR\"]}");
	g_assert_false(load_says(&fixture, "Question"));
	/* the block inside an agent is the same integration */
	assert_refused(&fixture, "agent.set",
	               "{\"agent\":\"chief\","
	               "\"key\":\"integrations.matrix.encryption_share\","
	               "\"value\":\"everyone\"}", "cross_signed");
	/* blank is not set, not a value called nothing */
	assert_done(&fixture, "integration.update",
	            "{\"name\":\"mx\",\"backend\":\"\"}");
	pager = clawt_config_get_integration(
		clawt_daemon_get_config(fixture.daemon), "pager");
	g_assert_cmpstr(clawt_integration_config_get_string(pager, NULL,
	                                                    "priority"),
	                ==, "high");

	/* What the file already held is said, and may be sent back. */
	g_assert_true(load_says(&fixture, "loud"));
	g_assert_true(load_says(&fixture, "eror"));
	g_assert_true(load_says(&fixture, "late"));
	assert_done(&fixture, "integration.update",
	            "{\"name\":\"old\",\"priority\":\"loud\","
	            "\"events\":[\"question\",\"eror\"],\"title\":\"x\"}");

	fixture_teardown(&fixture);
	g_log_set_default_handler(handler, NULL);
	g_log_set_always_fatal(fatal);
}

/* Who is calling decides how a delivery is authenticated (#1023). */
static void
test_a_trigger_provider_is_a_known_one(void)
{
	Fixture fixture = { 0 };
	GLogLevelFlags fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	GLogFunc handler = g_log_set_default_handler(drop_message, NULL);

	fixture_setup(&fixture,
		"agents:\n"
		"  - id: chief\n    computer:\n      type: none\n"
		"triggers:\n"
		"  - id: t1\n    agent: chief\n    instructions: look\n"
		"    provider: github\n"
		"  - id: t2\n    agent: chief\n    instructions: look\n"
		"    provider: githup\n");

	g_assert_true(load_says(&fixture, "githup"));
	assert_refused(&fixture, "trigger.update",
	               "{\"id\":\"t1\",\"provider\":\"githup\"}", "gitlab");
	assert_refused(&fixture, "trigger.add",
	               "{\"id\":\"t3\",\"agent\":\"chief\","
	               "\"instructions\":\"look\",\"provider\":\"bitbucket\"}",
	               "gitlab");
	assert_done(&fixture, "trigger.update",
	            "{\"id\":\"t1\",\"provider\":\"gitlab\"}");
	assert_done(&fixture, "trigger.update",
	            "{\"id\":\"t2\",\"provider\":\"githup\","
	            "\"instructions\":\"look again\"}");

	fixture_teardown(&fixture);
	g_log_set_default_handler(handler, NULL);
	g_log_set_always_fatal(fatal);
}

/* ── What an integration reports ─────────────────────────────────── */

/*
 * `integration.list` reports what is written, and the form's default for
 * the rest is what the daemon reads (VENTURE #1020): an editor saves every
 * choice it draws, so a wrong value for a missing key is a change nobody
 * made.  A Matrix integration with no `backend` was reported on
 * `desktop`, notify's.
 */
static void
test_an_unwritten_choice_is_not_reported(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) reply = NULL;
	JsonArray *list;
	guint i;
	guint choices = 0;

	fixture_setup(&fixture,
		"agents:\n  - id: chief\n    computer:\n      type: none\n"
		"integrations:\n"
		"  - name: home\n    type: matrix\n    scope: none\n"
		"  - name: alerts\n    type: notify\n    scope: none\n"
		"  - name: mail\n    type: agentmail\n    scope: none\n"
		"  - name: books\n    type: connector\n    scope: none\n"
		"  - name: loud\n    type: notify\n    scope: none\n"
		"    backend: ntfy\n    priority: high\n");

	reply = ask(&fixture, "integration.list", "{}");
	g_assert_false(clawt_ipc_frame_is_error(reply));
	list = json_object_get_array_member(
		clawt_ipc_frame_get_payload(reply), "integrations");
	g_assert_cmpuint(json_array_get_length(list), ==, 5);

	for (i = 0; i < json_array_get_length(list); i++) {
		JsonObject *one = json_array_get_object_element(list, i);
		const gchar *name = json_object_get_string_member(one, "name");
		ClawtIntegrationConfig *instance = clawt_config_get_integration(
			clawt_daemon_get_config(fixture.daemon), name);
		const ClawtIntegrationField *fields;
		gsize n = 0;
		gsize f;

		if (g_strcmp0(name, "loud") == 0) {
			g_assert_cmpstr(json_object_get_string_member(one, "backend"),
			                ==, "ntfy");
			g_assert_cmpstr(json_object_get_string_member(one, "priority"),
			                ==, "high");
			continue;
		}

		fields = clawt_integration_fields(
			json_object_get_string_member(one, "type"), &n);

		for (f = 0; f < n; f++) {
			const gchar *stands_for =
				clawt_integration_field_default(&fields[f]);

			if (fields[f].kind != CLAWT_FIELD_CHOICE)
				continue;

			choices++;
			g_test_message("%s.%s", name, fields[f].key);
			g_assert_false(json_object_has_member(one, fields[f].key));

			if (g_strcmp0(name, "home") == 0 &&
			    g_strcmp0(fields[f].key, "backend") == 0)
				g_assert_cmpstr(stands_for, ==, "libsoup");
			else
				g_assert_cmpstr(stands_for, ==,
				                clawt_integration_config_get_string(
				                    instance, NULL, fields[f].key));
		}
	}

	g_assert_cmpuint(choices, >=, 7);

	fixture_teardown(&fixture);
}

/* ── A section the file left empty ───────────────────────────────── */

static void
test_agent_set_under_an_empty_section(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *text = NULL;
	g_autoptr(ClawtConfig) again = NULL;
	g_autoptr(GError) error = NULL;

	fixture_setup(&fixture,
		"agents:\n"
		"  - id: chief\n"
		"    computer:\n      type: none\n"
		"    runtime:\n"
		"    browser: nothing\n");

	assert_done(&fixture, "agent.set",
	            "{\"agent\":\"chief\",\"key\":\"runtime.autostart\","
	            "\"value\":\"true\"}");
	g_assert_true(g_file_get_contents(fixture.config_path, &text, NULL, NULL));
	again = clawt_config_load_from_string(text, &error);
	g_assert_no_error(error);
	g_assert_true(clawt_agent_config_get_boolean(
		clawt_config_get_agent(again, "chief"), "runtime.autostart"));

	/* Something else is there: said, not swallowed. */
	assert_refused(&fixture, "agent.set",
	               "{\"agent\":\"chief\",\"key\":\"browser.allow_scripts\","
	               "\"value\":\"true\"}", "Nothing was changed");

	fixture_teardown(&fixture);
}

/* ── room.set ────────────────────────────────────────────────────── */

static void
test_room_set_changes_all_or_nothing(void)
{
	Fixture fixture = { 0 };
	ClawtRoom *room;

	fixture_setup(&fixture, TWO_AGENTS);
	assert_done(&fixture, "room.create",
	            "{\"room\":\"ops\",\"name\":\"Ops\",\"members\":\"chief\"}");
	room = clawt_room_manager_get(clawt_daemon_get_rooms(fixture.daemon),
	                              "ops");
	g_assert_nonnull(room);

	/* no such agent, and no id at all */
	assert_refused(&fixture, "room.set",
	               "{\"room\":\"ops\",\"name\":\"New\","
	               "\"members\":\"chief,ghost\"}", "ghost");
	assert_refused(&fixture, "room.set",
	               "{\"room\":\"ops\",\"name\":\"New\","
	               "\"members\":\"chief,not an id\"}", "not an agent id");
	/* the last field refused, the ones before it not applied */
	assert_refused(&fixture, "room.set",
	               "{\"room\":\"ops\",\"name\":\"New\",\"members\":\"bob\","
	               "\"max_chain\":101}", "max_chain");
	g_assert_cmpstr(clawt_room_get_name(room), ==, "Ops");
	g_assert_true(clawt_room_has_member(room, "chief"));
	g_assert_false(clawt_room_has_member(room, "bob"));
	g_assert_false(clawt_room_has_member(room, "ghost"));

	/* one already in the room may stay, whatever became of it */
	clawt_room_add_member(room, "gone");
	assert_done(&fixture, "room.set",
	            "{\"room\":\"ops\",\"members\":\"chief, bob, gone\","
	            "\"max_chain\":3}");
	g_assert_true(clawt_room_has_member(room, "bob"));
	g_assert_true(clawt_room_has_member(room, "gone"));
	g_assert_cmpuint(clawt_room_get_max_chain(room), ==, 3);

	fixture_teardown(&fixture);
}

/* ── Shared folders of an agent on a shared computer ─────────────── */

static void
test_no_folder_on_a_shared_computer(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *payload = NULL;
	g_autofree gchar *shared = NULL;

	fixture_setup(&fixture,
		"computers:\n"
		"  - id: bench\n"
		"    type: container\n"
		"    container:\n      image: example.com/none:1\n"
		"agents:\n"
		"  - id: chief\n"
		"    computer:\n      use: bench\n"
		"  - id: bob\n"
		"    computer:\n      type: container\n"
		"      container:\n        image: example.com/none:1\n");

	shared = g_build_filename(fixture.dir, "shared", NULL);
	g_assert_cmpint(g_mkdir(shared, 0700), ==, 0);
	payload = g_strdup_printf("{\"agent\":\"chief\",\"source\":\"%s\","
	                          "\"target\":\"/srv/x\"}", shared);
	assert_refused(&fixture, "agent.mount.add", payload, "bench");
	assert_refused(&fixture, "agent.mount.remove",
	               "{\"agent\":\"chief\",\"target\":\"/srv/x\"}", "bench");

	/* one with a computer of its own still can */
	g_clear_pointer(&payload, g_free);
	payload = g_strdup_printf("{\"agent\":\"bob\",\"source\":\"%s\","
	                          "\"target\":\"/srv/x\"}", shared);
	assert_done(&fixture, "agent.mount.add", payload);

	fixture_teardown(&fixture);
}

/* ── A config version put back ───────────────────────────────────── */

static void
test_a_restore_keeps_the_secrets(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) listed = NULL;
	g_autofree gchar *restore = NULL;
	g_autofree gchar *text = NULL;
	JsonArray *revisions;
	gint64 id = 0;

	fixture_setup(&fixture,
		"agents:\n"
		"  - id: chief\n"
		"    description: first\n"
		"    computer:\n      type: none\n"
		"    env:\n      forge_token: live-forge-value\n");

	assert_done(&fixture, "agent.set",
	            "{\"agent\":\"chief\",\"key\":\"description\","
	            "\"value\":\"second\"}");
	assert_done(&fixture, "agent.set",
	            "{\"agent\":\"chief\",\"key\":\"description\","
	            "\"value\":\"third\"}");

	listed = ask(&fixture, "revision.list", "{\"kind\":\"config\"}");
	revisions = json_object_get_array_member(
		clawt_ipc_frame_get_payload(listed), "revisions");
	g_assert_cmpuint(json_array_get_length(revisions), >=, 2);
	id = json_object_get_int_member(
		json_array_get_object_element(revisions, 1), "id");

	restore = g_strdup_printf("{\"id\":\"%" G_GINT64_FORMAT "\"}", id);
	{
		g_autoptr(JsonNode) shown = ask(&fixture, "revision.show", restore);
		g_autofree gchar *kept = json_to_string(shown, FALSE);

		g_assert_false(clawt_ipc_frame_is_error(shown));
		g_assert_nonnull(strstr(kept, "[REDACTED]"));
		g_assert_null(strstr(kept, "live-forge-value"));
	}
	assert_done(&fixture, "revision.restore", restore);
	g_assert_true(g_file_get_contents(fixture.config_path, &text, NULL,
	                                  NULL));
	g_assert_nonnull(strstr(text, "second"));
	g_assert_nonnull(strstr(text, "live-forge-value"));
	g_assert_null(strstr(text, "REDACTED"));

	fixture_teardown(&fixture);
}

/* ── A full mailbox ──────────────────────────────────────────────── */

static gint
say(
	Fixture     *fixture,
	const gchar *room,
	const gchar *from,
	const gchar *body,
	GError     **error
){
	g_autoptr(ClawtMessage) message = clawt_message_new(room, from, body);

	return clawt_mailbox_router_send(
		clawt_daemon_get_router(fixture->daemon), message, error);
}

static guint
said(
	Fixture     *fixture,
	const gchar *room_id,
	const gchar *body
){
	ClawtRoom *room = clawt_room_manager_get(
		clawt_daemon_get_rooms(fixture->daemon), room_id);
	g_autoptr(GPtrArray) history = clawt_room_get_history(room, 0);
	guint found = 0;
	guint i;

	for (i = 0; history != NULL && i < history->len; i++)
		if (g_strcmp0(clawt_message_get_body(g_ptr_array_index(history, i)),
		              body) == 0)
			found++;

	return found;
}

/*
 * Refused, not recorded, and not counted: a sender trying the same words
 * again is told the same thing each time, and once there is room they go.
 */
static void
test_a_full_mailbox_refuses_the_message(void)
{
	Fixture fixture = { 0 };
	ClawtMailbox *bob;
	guint i;

	fixture_setup(&fixture,
		"orchestration:\n"
		"  mailbox:\n    max_depth: 1\n    overflow: block-sender\n"
		"agents:\n"
		"  - id: chief\n    computer:\n      type: none\n"
		"  - id: bob\n    computer:\n      type: none\n"
		"  - id: carol\n    computer:\n      type: none\n");
	bob = clawt_agent_get_mailbox(clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture.daemon), "bob"));

	{
		g_autoptr(GError) error = NULL;

		g_assert_cmpint(say(&fixture, "bob", "user", "one", &error), ==, 1);
		g_assert_no_error(error);
	}

	for (i = 0; i < 5; i++) {
		g_autoptr(GError) error = NULL;

		g_assert_cmpint(say(&fixture, "bob", "chief", "two", &error), ==, -1);
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_BUSY);
	}
	g_assert_cmpuint(said(&fixture, "dm:bob:chief", "two"), ==, 0);

	/*
	 * An answer's writer has ended its turn and cannot send it again, so
	 * it is kept where it was said, marked as not delivered.
	 */
	{
		g_autoptr(ClawtMessage) answer = clawt_message_new("dm:bob:chief",
		                                                   "chief", "42");
		g_autoptr(GPtrArray) history = NULL;
		g_autoptr(GError) error = NULL;
		ClawtMessage *last;

		clawt_message_set_invites_reply(answer, FALSE);
		g_assert_false(clawt_daemon_route_answer(fixture.daemon, answer,
		                                         &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_BUSY);
		g_assert_cmpuint(said(&fixture, "dm:bob:chief", "42"), ==, 1);
		history = clawt_room_get_history(clawt_room_manager_get(
			clawt_daemon_get_rooms(fixture.daemon), "dm:bob:chief"), 0);
		last = g_ptr_array_index(history, history->len - 1);
		g_assert_cmpstr(clawt_message_get_skipped(last), ==, "bob");
	}

	/* A room where only one is full reaches the rest and says so. */
	assert_done(&fixture, "room.create",
	            "{\"room\":\"ops\",\"members\":\"bob,carol\"}");
	assert_done(&fixture, "room.set",
	            "{\"room\":\"ops\",\"require_mention\":false}");
	{
		g_autoptr(GError) error = NULL;
		ClawtMessage *last;
		g_autoptr(GPtrArray) history = NULL;

		g_assert_cmpint(say(&fixture, "ops", "user", "all hands", &error),
		                ==, 1);
		g_assert_no_error(error);
		g_assert_cmpuint(said(&fixture, "ops", "all hands"), ==, 1);
		history = clawt_room_get_history(clawt_room_manager_get(
			clawt_daemon_get_rooms(fixture.daemon), "ops"), 0);
		last = g_ptr_array_index(history, history->len - 1);
		g_assert_cmpstr(clawt_message_get_skipped(last), ==, "bob");
		g_assert_nonnull(strstr(clawt_message_get_skip_reason(last),
		                        "mailbox is full"));
	}

	/* Room again, and the same words are delivered. */
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(ClawtMailboxItem) item = clawt_mailbox_lease(bob, 60);

		g_assert_nonnull(item);
		g_assert_true(clawt_mailbox_ack(bob, clawt_mailbox_item_get_id(item),
		                                &error));
		g_assert_no_error(error);
		g_assert_cmpint(say(&fixture, "bob", "chief", "two", &error), ==, 1);
		g_assert_no_error(error);
	}

	fixture_teardown(&fixture);
}

/* The operator's task and a VENTURE ticket for @agent both fail, with @why. */
static void
assert_work_fails(
	Fixture     *fixture,
	const gchar *agent,
	const gchar *why
){
	g_autofree gchar *payload = g_strdup_printf(
		"{\"agent\":\"%s\",\"prompt\":\"count the chairs\"}", agent);
	g_autoptr(JsonNode) reply = ask(fixture, "task.create", payload);
	g_autofree gchar *text = json_to_string(reply, FALSE);
	g_autofree gchar *ticket = NULL;
	g_autoptr(GPtrArray) tasks = NULL;
	guint i;

	g_test_message("task.create for %s: %s", agent, text);
	g_assert_true(clawt_ipc_frame_is_error(reply));
	g_assert_nonnull(strstr(text, agent));
	g_assert_nonnull(strstr(text, why));

	ticket = clawt_daemon_venture_mirror_intake(fixture->daemon, agent, 70,
		"New work", "d", "https://venture.test/ticket/70", NULL);
	g_assert_nonnull(ticket);

	/* and an automation's delegate action */
	{
		g_autoptr(GHashTable) params = g_hash_table_new(g_str_hash,
		                                                g_str_equal);
		g_autoptr(GHashTable) result = NULL;
		g_autoptr(GError) error = NULL;

		g_hash_table_insert(params, "agent", (gpointer)agent);
		g_hash_table_insert(params, "prompt", "count them again");
		g_assert_false(clawt_daemon_pod_action("delegate", params, &result,
		                                       fixture->daemon, &error));
		g_assert_nonnull(error);
		g_assert_nonnull(strstr(error->message, why));
	}

	tasks = clawt_task_manager_list(clawt_daemon_get_tasks(fixture->daemon),
	                                agent, TRUE);
	g_assert_cmpuint(tasks->len, ==, 3);
	for (i = 0; i < tasks->len; i++)
		g_assert_cmpint(clawt_task_get_state(g_ptr_array_index(tasks, i)),
		                ==, CLAWT_TASK_FAILED);
}

/*
 * Work for an agent whose mailbox takes nothing -- full, or a file that
 * could not be opened, at the daemon's start or when the agent was made
 * later -- fails with the agent and the reason.  It counted as delivered,
 * to nobody, and stayed pending (VENTURE #1014).
 */
static void
test_work_no_mailbox_takes_fails(void)
{
	Fixture fixture = { 0 };
	GLogLevelFlags fatal = g_log_set_always_fatal(
		G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL);

	shut_out = "carol";
	fixture_setup(&fixture,
		"orchestration:\n"
		"  mailbox:\n    max_depth: 1\n    overflow: reject\n"
		"agents:\n"
		"  - id: chief\n    computer:\n      type: none\n"
		"  - id: bob\n    computer:\n      type: none\n"
		"  - id: carol\n    computer:\n      type: none\n");
	shut_out = NULL;

	{
		g_autoptr(GError) error = NULL;

		g_assert_cmpint(say(&fixture, "bob", "chief", "one", &error), ==, 1);
		g_assert_no_error(error);
		g_assert_cmpint(say(&fixture, "bob", "user", "two", &error), ==, -1);
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_FULL);
	}
	assert_work_fails(&fixture, "bob", "mailbox is full");

	/* no mailbox at all */
	assert_work_fails(&fixture, "carol", "could not be opened");
	{
		g_autoptr(GError) error = NULL;

		g_assert_cmpint(say(&fixture, "carol", "user", "two", &error),
		                ==, -1);
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE);
	}

	/* one whose file is opened behind it, and will not open */
	block_mailbox(&fixture, "dave");
	assert_done(&fixture, "agent.create", "{\"id\":\"dave\",\"start\":false}");
	clawt_store_writer_flush();
	while (g_main_context_iteration(fixture.context, FALSE))
		;
	assert_work_fails(&fixture, "dave", "could not be opened");

	/* a room somebody else in it heard is still a success, and says who not */
	assert_done(&fixture, "room.create",
	            "{\"room\":\"ops\",\"members\":\"chief,carol\"}");
	assert_done(&fixture, "room.set",
	            "{\"room\":\"ops\",\"require_mention\":false}");
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(GPtrArray) history = NULL;
		ClawtMessage *last;

		g_assert_cmpint(say(&fixture, "ops", "user", "all hands", &error),
		                ==, 1);
		g_assert_no_error(error);
		history = clawt_room_get_history(clawt_room_manager_get(
			clawt_daemon_get_rooms(fixture.daemon), "ops"), 0);
		last = g_ptr_array_index(history, history->len - 1);
		g_assert_cmpstr(clawt_message_get_skipped(last), ==, "carol");
		g_assert_nonnull(strstr(clawt_message_get_skip_reason(last),
		                        "could not be opened"));
	}

	/* nobody mentioned in a room that asks for it: 0, and no error */
	assert_done(&fixture, "room.set",
	            "{\"room\":\"ops\",\"require_mention\":true}");
	{
		g_autoptr(GError) error = NULL;

		g_assert_cmpint(say(&fixture, "ops", "chief", "thinking", &error),
		                ==, 0);
		g_assert_no_error(error);
	}

	fixture_teardown(&fixture);
	g_log_set_always_fatal(fatal);
}

/* ── A forgotten room ────────────────────────────────────────────── */

static void
slow_job(
	gpointer data
){
	(void)data;
	g_usleep(200 * 1000);
}

/*
 * A transcript line still waiting for the store writer when the room is
 * forgotten does not bring the file back.
 */
static void
test_a_forgotten_transcript_stays_gone(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-doors-XXXXXX", NULL);
	g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(dir);
	g_autoptr(ClawtMessage) message = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GDir) listing = NULL;
	ClawtRoom *room;

	room = clawt_room_manager_create(rooms, "ops", "Ops", &error);
	g_assert_no_error(error);

	clawt_store_writer_push(slow_job, NULL, NULL);
	message = clawt_message_new("ops", "user", "delete me");
	g_assert_true(clawt_room_append(room, message, &error));
	g_assert_true(clawt_room_manager_forget(rooms, "ops"));
	clawt_store_writer_flush();

	listing = g_dir_open(dir, 0, &error);
	g_assert_no_error(error);
	g_assert_null(g_dir_read_name(listing));

	g_clear_object(&rooms);
	clawt_test_remove_tree(dir);
}

int
main(
	int    argc,
	char **argv
){
	clawt_test_init(&argc, &argv);

	g_test_add_func("/config-doors/work-no-mailbox-takes-fails",
	                test_work_no_mailbox_takes_fails);
	g_test_add_func("/config-doors/text-is-judged",
	                test_text_is_judged_where_it_arrives);
	g_test_add_func("/config-doors/agent-set-under-an-empty-section",
	                test_agent_set_under_an_empty_section);
	g_test_add_func("/config-doors/room-set-all-or-nothing",
	                test_room_set_changes_all_or_nothing);
	g_test_add_func("/config-doors/no-folder-on-a-shared-computer",
	                test_no_folder_on_a_shared_computer);
	g_test_add_func("/config-doors/a-restore-keeps-the-secrets",
	                test_a_restore_keeps_the_secrets);
	g_test_add_func("/config-doors/a-full-mailbox-refuses",
	                test_a_full_mailbox_refuses_the_message);
	g_test_add_func("/config-doors/a-forgotten-transcript-stays-gone",
	                test_a_forgotten_transcript_stays_gone);

	g_test_add_func("/config-doors/numbers-and-flags-are-judged",
	                test_numbers_and_flags_are_judged);
	g_test_add_func("/config-doors/a-flag-is-one-list-of-words",
	                test_a_flag_is_one_list_of_words);
	g_test_add_func("/config-doors/the-setter-refuses",
	                test_the_setter_refuses_what_it_cannot_read);
	g_test_add_func("/config-doors/a-bad-number-in-the-file-is-said",
	                test_a_bad_number_in_the_file_is_said);

	g_test_add_func("/config-doors/an-unknown-name-is-refused",
	                test_an_unknown_name_is_refused);
	g_test_add_func("/config-doors/a-name-already-there-may-stay",
	                test_a_name_already_there_may_stay);

	g_test_add_func("/config-doors/a-setting-nothing-can-use",
	                test_a_setting_nothing_can_use_is_refused);
	g_test_add_func("/config-doors/an-integration-choice",
	                test_an_integration_choice_is_one_of_its_own);
	g_test_add_func("/config-doors/a-trigger-provider",
	                test_a_trigger_provider_is_a_known_one);

	g_test_add_func("/config-doors/an-unwritten-choice-is-not-reported",
	                test_an_unwritten_choice_is_not_reported);

	return g_test_run();
}
