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
 *   - a value set under a section the file left empty is really set, and
 *     one that has nowhere to go is refused;
 *   - room.set judges everything before it applies any of it, and its
 *     members as room.create does;
 *   - a shared folder is not added to an agent whose computer is another
 *     record's;
 *   - a config version put back keeps the secrets the history left out;
 *   - a message nobody's mailbox has room for is refused and not recorded;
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

	return g_test_run();
}
