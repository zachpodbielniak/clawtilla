/*
 * test-reactions.c - Emoji reactions: the model, the transcript, the
 *                    emoji-only rule, the tools, the wake and the IPC
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #202 (epic #199).  A reaction is an emoji on a message.  Agents
 * answer a person with one when that is all they have to say; people put
 * them on agents' messages from any client and the agent is woken.  The
 * rules these tests hold down:
 *
 *   - one emoji is one grapheme cluster, and one to three of them and
 *     nothing else is a reaction ("👍 done" is a message);
 *   - only a turn a person started becomes a reaction: an agent-to-agent
 *     message and a delegated task keep "the last words are the message
 *     (or the result)";
 *   - the reaction goes on the message that started the turn;
 *   - a reaction is a transcript line of its own and survives a restart;
 *   - both switches -- orchestration.reactions and reaction_wakes -- do
 *     what they say.
 */

#include <clawtilla.h>
#include <string.h>
#include <sys/socket.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

#define THUMBS "\360\237\221\215"
#define PARTY  "\360\237\216\211"
#define JOY    "\360\237\230\202"
#define FAMILY \
	"\360\237\221\250\342\200\215\360\237\221\251\342\200\215" \
	"\360\237\221\247\342\200\215\360\237\221\246"

/* ── The emoji helpers ────────────────────────────────────────────── */

static void
test_emoji_classifier(void)
{
	g_auto(GStrv) keys = NULL;
	g_autofree gchar *key = NULL;

	g_assert_true(clawt_emoji_is_reaction(THUMBS));
	g_assert_true(clawt_emoji_is_reaction(" " FAMILY " "));
	g_assert_true(clawt_emoji_is_reaction(THUMBS PARTY JOY));
	g_assert_true(clawt_emoji_is_reaction(":+1:"));
	g_assert_false(clawt_emoji_is_reaction(THUMBS PARTY JOY THUMBS));
	g_assert_false(clawt_emoji_is_reaction(THUMBS " done"));
	g_assert_false(clawt_emoji_is_reaction(""));
	g_assert_false(clawt_emoji_is_reaction(NULL));

	keys = clawt_emoji_split_reaction(THUMBS THUMBS PARTY);
	g_assert_cmpuint(g_strv_length(keys), ==, 2);

	key = clawt_emoji_reaction_key(":tada:");
	g_assert_cmpstr(key, ==, PARTY);
}

/* When `:` completion opens, in every client. */
static void
test_emoji_prefix_at(void)
{
	gsize start = 99;
	g_autofree gchar *a = clawt_emoji_prefix_at("nice :jo", 8, &start);
	g_autofree gchar *b = clawt_emoji_prefix_at(":+1", 3, NULL);
	g_autofree gchar *c = clawt_emoji_prefix_at("(:tada", 6, NULL);
	g_autofree gchar *mid = clawt_emoji_prefix_at(":joy and more", 4, NULL);

	g_assert_cmpstr(a, ==, "jo");
	g_assert_cmpuint(start, ==, 5);
	g_assert_cmpstr(b, ==, "+1");
	g_assert_cmpstr(c, ==, "tada");
	g_assert_cmpstr(mid, ==, "joy");

	/* Too short, or not at the start of a word: quiet. */
	g_assert_null(clawt_emoji_prefix_at("a :j", 4, NULL));
	g_assert_null(clawt_emoji_prefix_at("at 12:30", 8, NULL));
	g_assert_null(clawt_emoji_prefix_at("http://ex", 9, NULL));
	g_assert_null(clawt_emoji_prefix_at("key:value", 9, NULL));
	g_assert_null(clawt_emoji_prefix_at("no colon", 8, NULL));
	g_assert_null(clawt_emoji_prefix_at(":jo", 99, NULL));
	g_assert_null(clawt_emoji_prefix_at(NULL, 0, NULL));
}

static void
test_emoji_insert_and_complete(void)
{
	gsize cursor = 0;
	g_autofree gchar *out = clawt_emoji_insert("nice :ta and", 5, 8, PARTY,
	                                           &cursor);
	g_autoptr(GPtrArray) choices = clawt_emoji_complete("joy", 0);
	g_autofree gchar *label = NULL;
	g_autofree gchar *expanded = clawt_emoji_expand("ok :+1: and :nope:");

	g_assert_cmpstr(out, ==, "nice " PARTY " and");
	g_assert_cmpuint(cursor, ==, strlen("nice " PARTY));

	g_assert_cmpuint(choices->len, >=, 1);
	g_assert_cmpuint(choices->len, <=, CLAWT_EMOJI_COMPLETE_MAX);
	g_assert_cmpstr(lc_emoji_info_get_glyph(g_ptr_array_index(choices, 0)),
	                ==, JOY);
	label = clawt_emoji_choice_label(g_ptr_array_index(choices, 0));
	g_assert_nonnull(strstr(label, ":joy:"));
	g_assert_nonnull(strstr(label, "face with tears of joy"));

	g_assert_cmpstr(expanded, ==, "ok " THUMBS " and :nope:");
}

/* ── The model ────────────────────────────────────────────────────── */

static void
test_message_reactions(void)
{
	g_autoptr(ClawtMessage) message = clawt_message_new("r", "worker", "done");
	g_autoptr(ClawtMessage) copy = NULL;
	g_autoptr(ClawtReaction) mine = clawt_reaction_new("user", NULL, THUMBS, 10);
	g_autoptr(ClawtReaction) theirs = clawt_reaction_new("chief", "Chief",
	                                                     THUMBS, 11);
	GPtrArray *reactions;

	g_assert_null(clawt_message_get_reactions(message));
	g_assert_true(clawt_message_add_reaction(message, mine));
	g_assert_false(clawt_message_add_reaction(message, mine));
	g_assert_true(clawt_message_add_reaction(message, theirs));
	g_assert_true(clawt_message_has_reaction(message, "user", THUMBS));

	reactions = clawt_message_get_reactions(message);
	g_assert_cmpuint(reactions->len, ==, 2);

	/* A copy carries them, independently. */
	copy = clawt_message_copy(message);
	g_assert_true(clawt_message_remove_reaction(message, "user", THUMBS));
	g_assert_false(clawt_message_remove_reaction(message, "user", THUMBS));
	g_assert_cmpuint(clawt_message_get_reactions(copy)->len, ==, 2);
	g_assert_true(clawt_message_remove_reaction(message, "chief", THUMBS));
	g_assert_null(clawt_message_get_reactions(message));
}

static void
test_summary_and_json(void)
{
	g_autoptr(GPtrArray) reactions =
		g_ptr_array_new_with_free_func((GDestroyNotify)clawt_reaction_free);
	g_autoptr(GPtrArray) back = NULL;
	g_autofree gchar *summary = NULL;
	JsonNode *node;

	g_assert_null(clawt_reaction_summary(reactions));
	g_assert_null(clawt_reactions_to_json(reactions));

	g_ptr_array_add(reactions, clawt_reaction_new("user", NULL, THUMBS, 1));
	g_ptr_array_add(reactions, clawt_reaction_new("kudu", "Kudu", PARTY, 2));
	g_ptr_array_add(reactions, clawt_reaction_new("chief", NULL, THUMBS, 3));

	summary = clawt_reaction_summary(reactions);
	g_assert_cmpstr(summary, ==, THUMBS " 2 (user, chief)  " PARTY " 1 (Kudu)");

	node = clawt_reactions_to_json(reactions);
	back = clawt_reactions_from_json(node);
	json_node_unref(node);
	g_assert_cmpuint(back->len, ==, 3);
	g_assert_cmpstr(clawt_reaction_get_sender_name(g_ptr_array_index(back, 1)),
	                ==, "Kudu");
	g_assert_cmpint(clawt_reaction_get_timestamp(g_ptr_array_index(back, 2)),
	                ==, 3);
}

static void
test_human_facing(void)
{
	g_assert_true(clawt_reaction_turn_is_human_facing("user", NULL));
	g_assert_true(clawt_reaction_turn_is_human_facing("user", ""));
	g_assert_false(clawt_reaction_turn_is_human_facing("user", "task-1"));
	g_assert_false(clawt_reaction_turn_is_human_facing("chief", NULL));
	g_assert_false(clawt_reaction_turn_is_human_facing(CLAWT_SYSTEM_SENDER,
	                                                   NULL));
	g_assert_false(clawt_reaction_turn_is_human_facing(NULL, NULL));
}

/* ── The transcript ───────────────────────────────────────────────── */

static void
test_room_reaction_survives_a_restart(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-react-room-XXXXXX", NULL);
	g_autofree gchar *id = NULL;

	{
		g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(dir);
		g_autoptr(ClawtMessage) message = NULL;
		g_autoptr(ClawtReaction) up = clawt_reaction_new("user", NULL, THUMBS, 5);
		g_autoptr(ClawtReaction) party = clawt_reaction_new("user", NULL, PARTY, 6);
		g_autoptr(GError) error = NULL;
		gboolean changed = FALSE;
		ClawtRoom *room = clawt_room_manager_get_direct(rooms, "user", "worker");

		message = clawt_message_new(clawt_room_get_id(room), "worker",
		                            "Deployed.");
		g_assert_true(clawt_room_append(room, message, &error));
		id = g_strdup(clawt_message_get_id(message));

		g_assert_true(clawt_room_react(room, id, up, TRUE, &changed, &error));
		g_assert_true(changed);
		/* Twice is once. */
		g_assert_true(clawt_room_react(room, id, up, TRUE, &changed, &error));
		g_assert_false(changed);
		g_assert_true(clawt_room_react(room, id, party, TRUE, &changed, &error));
		g_assert_true(clawt_room_react(room, id, party, FALSE, &changed, &error));
		g_assert_true(changed);
		g_assert_no_error(error);

		/* Unknown message: refused, by name. */
		g_assert_false(clawt_room_react(room, "no-such", up, TRUE, NULL, &error));
		g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	}

	{
		g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(dir);
		g_autoptr(GPtrArray) history = NULL;
		ClawtRoom *room;
		ClawtMessage *back;
		GPtrArray *reactions;

		/* lines are appended on the store writer (VENTURE #416) */
		clawt_room_manager_flush(rooms);
		g_assert_cmpuint(clawt_room_manager_load_direct(rooms), >=, 1);
		room = clawt_room_manager_get_direct(rooms, "user", "worker");
		history = clawt_room_get_history(room, 0);

		/* One message: the reaction lines are not messages. */
		g_assert_cmpuint(history->len, ==, 1);
		back = g_ptr_array_index(history, 0);
		g_assert_cmpstr(clawt_message_get_id(back), ==, id);
		reactions = clawt_message_get_reactions(back);
		g_assert_nonnull(reactions);
		g_assert_cmpuint(reactions->len, ==, 1);
		g_assert_cmpstr(clawt_reaction_get_emoji(g_ptr_array_index(reactions, 0)),
		                ==, THUMBS);
		g_assert_cmpint(clawt_reaction_get_timestamp(
			g_ptr_array_index(reactions, 0)), ==, 5);
	}

	clawt_test_remove_tree(dir);
}

/* ── The link ─────────────────────────────────────────────────────── */

/* Reads one frame the link wrote, from the agent's end. */
static JsonObject *
read_frame(GSocket *far_end, gchar **kind)
{
	gchar buffer[8192];
	gssize got;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;
	gchar *nl;
	JsonObject *envelope;

	got = g_socket_receive(far_end, buffer, sizeof(buffer) - 1, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(got, >, 0);
	buffer[got] = '\0';
	nl = strchr(buffer, '\n');
	if (nl != NULL)
		*nl = '\0';
	g_assert_true(json_parser_load_from_data(parser, buffer, -1, NULL));
	envelope = json_node_get_object(json_parser_get_root(parser));
	*kind = g_strdup(json_object_get_string_member(envelope, "kind"));
	return json_object_ref(json_object_get_object_member(envelope, "payload"));
}

/*
 * A person's delivery says its reply may be a reaction; a peer's or a
 * task's does not; nor does anything to an agent whose libreclaw did not
 * list the feature, or with reactions off.  And a reaction goes out as a
 * chat.reaction.
 */
static void
test_link_reactions_flag(void)
{
	g_autoptr(GSocket) near_end = NULL;
	g_autoptr(GSocket) far_end = NULL;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(ClawtLink) link = NULL;
	g_autoptr(GError) error = NULL;
	int fds[2];
	const struct {
		const gchar *from;
		const gchar *task;
		gboolean     feature;
		gboolean     enabled;
		gboolean     expect;
	} cases[] = {
		{ "user",  NULL,     TRUE,  TRUE,  TRUE  },
		{ "chief", NULL,     TRUE,  TRUE,  FALSE },
		{ "user",  "task-1", TRUE,  TRUE,  FALSE },
		{ "user",  NULL,     FALSE, TRUE,  FALSE },
		{ "user",  NULL,     TRUE,  FALSE, FALSE },
	};
	guint i;

	g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), ==, 0);
	near_end = g_socket_new_from_fd(fds[0], &error);
	far_end = g_socket_new_from_fd(fds[1], &error);
	g_assert_no_error(error);
	connection = g_socket_connection_factory_create_connection(near_end);
	link = clawt_link_new(connection);

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(JsonObject) payload = NULL;
		g_autofree gchar *kind = NULL;

		clawt_link_set_can_reactions(link, cases[i].feature);
		clawt_link_set_reactions_enabled(link, cases[i].enabled);
		g_assert_true(clawt_link_deliver_full(link, "dm:user:worker",
			cases[i].from, NULL, "deploy that", cases[i].task, NULL, NULL,
			TRUE, &error));
		g_assert_no_error(error);

		payload = read_frame(far_end, &kind);
		g_assert_cmpstr(kind, ==, "chat.message_in");
		g_assert_cmpint(json_object_get_boolean_member_with_default(payload,
			"reactions", FALSE), ==, cases[i].expect);
	}

	/* The daemon telling the agent about a reaction on its message. */
	{
		g_autoptr(JsonObject) payload = NULL;
		g_autofree gchar *kind = NULL;

		clawt_link_set_can_reactions(link, TRUE);
		g_assert_true(clawt_link_send_reaction(link, "dm:user:worker", "m-1",
			THUMBS, TRUE, "user", "Zach", TRUE, "Deployed.", &error));
		payload = read_frame(far_end, &kind);
		g_assert_cmpstr(kind, ==, "chat.reaction");
		g_assert_cmpstr(json_object_get_string_member(payload, "message_id"),
		                ==, "m-1");
		g_assert_cmpstr(json_object_get_string_member(payload, "key"), ==, THUMBS);
		g_assert_true(json_object_get_boolean_member(payload, "own"));
		g_assert_cmpstr(json_object_get_string_member(payload, "excerpt"),
		                ==, "Deployed.");
	}
}

/* ── The daemon ───────────────────────────────────────────────────── */

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	ClawtDaemon  *daemon;
	GMainContext *context;

	ClawtLinkServer *links;
	ClawtAgent      *worker;

	/* message.reaction events seen: "message emoji added" */
	GPtrArray       *reactions;
} Fixture;

static void
on_bus_event(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
	Fixture *fixture = user_data;

	(void)bus;

	if (g_strcmp0(clawt_event_get_kind(event), "message.reaction") != 0)
		return;

	g_ptr_array_add(fixture->reactions, g_strdup_printf("%s %s %" G_GINT64_FORMAT,
		clawt_event_get_detail(event, "message"),
		clawt_event_get_detail(event, "emoji"),
		clawt_event_get_detail_int(event, "added")));
}

/*
 * A daemon with a chief and a worker under a temporary directory (see
 * test-grok-turn.c for why each path is pinned); @worker_yaml is added to
 * the worker's entry.
 */
static void
fixture_setup(Fixture *fixture, const gchar *worker_yaml)
{
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-reactions-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"orchestration:\n"
		"  turn_reply_settle_ms: 50\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"agents:\n  - id: chief\n  - id: worker\n%s"
		"defaults:\n  workspace_root: \"%s/agents\"\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		worker_yaml != NULL ? worker_yaml : "", fixture->dir);
	g_file_set_contents(fixture->config_path, yaml, -1, &error);
	g_assert_no_error(error);

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	fixture->daemon = clawt_daemon_new(fixture->config_path, fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, NULL));

	fixture->reactions = g_ptr_array_new_with_free_func(g_free);
	g_signal_connect(clawt_daemon_get_event_bus(fixture->daemon), "event",
	                 G_CALLBACK(on_bus_event), fixture);

	fixture->links = clawt_daemon_get_link_server(fixture->daemon);
	fixture->worker = clawt_agent_manager_get(fixture->daemon->agents,
	                                          "worker");
}

static void
fixture_teardown(Fixture *fixture)
{
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);

	while (g_main_context_iteration(fixture->context, FALSE))
		;

	g_main_context_pop_thread_default(fixture->context);
	g_clear_pointer(&fixture->context, g_main_context_unref);
	g_clear_pointer(&fixture->reactions, g_ptr_array_unref);
	clawt_test_remove_tree(fixture->dir);
	g_clear_pointer(&fixture->dir, g_free);
	g_clear_pointer(&fixture->config_path, g_free);
}

static void
spin(Fixture *fixture, guint ms)
{
	gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < deadline)
		g_main_context_iteration(fixture->context, FALSE);
}

/*
 * A message from @from in @room_id, recorded, and its delivery to the
 * worker as the turn now running (with @task_id when it carries one).
 * Returns the message's id.
 */
static gchar *
start_turn(Fixture *fixture, const gchar *room_id, const gchar *from,
           const gchar *body, const gchar *task_id)
{
	ClawtRoom *room = clawt_room_manager_get(fixture->daemon->rooms, room_id);
	g_autoptr(ClawtMessage) message = clawt_message_new(room_id, from, body);
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_nonnull(room);
	clawt_message_set_task_id(message, task_id);
	g_assert_true(clawt_room_append(room, message, &error));
	g_assert_no_error(error);

	item = clawt_mailbox_item_new(from, "worker", body);
	clawt_mailbox_item_set_room(item, room_id);
	clawt_mailbox_item_set_task_id(item, task_id);
	clawt_mailbox_item_set_message_id(item, clawt_message_get_id(message));
	clawt_agent_deliver_item(fixture->worker, item, TRUE);

	return g_strdup(clawt_message_get_id(message));
}

/* The worker's final words, as libreclaw sends them, typing and all. */
static void
worker_says(Fixture *fixture, const gchar *room_id, const gchar *body,
            const gchar *task_id)
{
	g_signal_emit_by_name(fixture->links, "typing", "worker", room_id, TRUE);
	g_signal_emit_by_name(fixture->links, "typing", "worker", room_id, FALSE);
	g_signal_emit_by_name(fixture->links, "message", "worker", room_id, body,
	                      task_id);
	spin(fixture, 200);
}

/* Messages the worker has in @room_id. */
static guint
worker_messages(Fixture *fixture, const gchar *room_id)
{
	ClawtRoom *room = clawt_room_manager_get(fixture->daemon->rooms, room_id);
	g_autoptr(GPtrArray) history = clawt_room_get_history(room, 0);
	guint i;
	guint n = 0;

	for (i = 0; i < history->len; i++)
		if (g_strcmp0(clawt_message_get_sender_id(
				g_ptr_array_index(history, i)), "worker") == 0)
			n++;
	return n;
}

static ClawtMessage *
message_in(Fixture *fixture, const gchar *room_id, const gchar *id)
{
	return clawt_room_get_message(
		clawt_room_manager_get(fixture->daemon->rooms, room_id), id);
}

static const gchar *
operator_room(Fixture *fixture)
{
	return clawt_room_get_id(clawt_room_manager_get_direct(
		fixture->daemon->rooms, "user", "worker"));
}

/* An emoji-only answer to a person is a reaction on their message. */
static void
test_operator_turn_becomes_reaction(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *asked = NULL;
	ClawtMessage *message;
	GPtrArray *reactions;
	const gchar *room;

	fixture_setup(&fixture, NULL);
	room = operator_room(&fixture);

	asked = start_turn(&fixture, room, "user", "deploy that", NULL);
	worker_says(&fixture, room, THUMBS " " PARTY, NULL);

	/* No message from the worker; two reactions on the operator's. */
	g_assert_cmpuint(worker_messages(&fixture, room), ==, 0);
	message = message_in(&fixture, room, asked);
	reactions = clawt_message_get_reactions(message);
	g_assert_nonnull(reactions);
	g_assert_cmpuint(reactions->len, ==, 2);
	g_assert_cmpstr(clawt_reaction_get_sender_id(g_ptr_array_index(reactions, 0)),
	                ==, "worker");
	g_assert_cmpstr(clawt_reaction_get_emoji(g_ptr_array_index(reactions, 0)),
	                ==, THUMBS);
	g_assert_cmpuint(fixture.reactions->len, ==, 2);

	fixture_teardown(&fixture);
}

/* Words with the emoji: a message, as always. */
static void
test_words_stay_a_message(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *asked = NULL;
	const gchar *room;

	fixture_setup(&fixture, NULL);
	room = operator_room(&fixture);

	asked = start_turn(&fixture, room, "user", "deploy that", NULL);
	worker_says(&fixture, room, THUMBS " done", NULL);

	g_assert_cmpuint(worker_messages(&fixture, room), ==, 1);
	g_assert_null(clawt_message_get_reactions(message_in(&fixture, room, asked)));
	g_assert_cmpuint(fixture.reactions->len, ==, 0);

	fixture_teardown(&fixture);
}

/* Another agent's message: the last words are still the message. */
static void
test_peer_turn_stays_text(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *asked = NULL;
	const gchar *room;

	fixture_setup(&fixture, NULL);
	room = clawt_room_get_id(clawt_room_manager_get_direct(
		fixture.daemon->rooms, "chief", "worker"));

	asked = start_turn(&fixture, room, "chief", "status?", NULL);
	worker_says(&fixture, room, THUMBS, NULL);

	g_assert_cmpuint(worker_messages(&fixture, room), ==, 1);
	g_assert_null(clawt_message_get_reactions(message_in(&fixture, room, asked)));

	fixture_teardown(&fixture);
}

/* A delegated task's turn is never answered with a bare reaction. */
static void
test_task_turn_stays_text(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *asked = NULL;
	ClawtTask *task;
	const gchar *room;

	fixture_setup(&fixture, NULL);
	room = operator_room(&fixture);
	task = clawt_task_manager_create(fixture.daemon->tasks, "user", "worker",
	                                 "Ship it", NULL, NULL);
	g_assert_nonnull(task);

	asked = start_turn(&fixture, room, "user", "ship it",
	                   clawt_task_get_id(task));
	worker_says(&fixture, room, THUMBS, clawt_task_get_id(task));

	g_assert_null(clawt_message_get_reactions(message_in(&fixture, room, asked)));
	g_assert_cmpuint(fixture.reactions->len, ==, 0);

	fixture_teardown(&fixture);
}

/* orchestration.reactions off for the agent: the emoji is a message. */
static void
test_switched_off_stays_text(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *asked = NULL;
	const gchar *room;

	fixture_setup(&fixture, "    reactions: false\n");
	room = operator_room(&fixture);

	asked = start_turn(&fixture, room, "user", "deploy that", NULL);
	worker_says(&fixture, room, THUMBS, NULL);

	g_assert_cmpuint(worker_messages(&fixture, room), ==, 1);
	g_assert_null(clawt_message_get_reactions(message_in(&fixture, room, asked)));

	fixture_teardown(&fixture);
}

/* What the worker's mailbox holds, as one string. */
static gchar *
worker_mailbox(Fixture *fixture)
{
	g_autoptr(GPtrArray) items = clawt_mailbox_list(
		clawt_agent_get_mailbox(fixture->worker), NULL);
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < items->len; i++)
		g_string_append_printf(out, "%s\n", clawt_mailbox_item_get_body(
			g_ptr_array_index(items, i)));
	return g_string_free(out, FALSE);
}

/*
 * A person's reaction on the agent's message, over IPC: recorded, shown
 * in room.history, and it wakes the agent; taken back, it does not.
 */
static void
test_ipc_react_wakes_and_shows(void)
{
	Fixture fixture = { 0 };
	ClawtRoom *room;
	g_autoptr(ClawtMessage) said = NULL;
	g_autoptr(JsonNode) frame = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(JsonNode) history_frame = NULL;
	g_autoptr(JsonNode) history = NULL;
	g_autofree gchar *payload = NULL;
	g_autofree gchar *mailbox = NULL;
	g_autofree gchar *history_text = NULL;

	fixture_setup(&fixture, NULL);
	room = clawt_room_manager_get_direct(fixture.daemon->rooms, "user", "worker");
	said = clawt_message_new(clawt_room_get_id(room), "worker", "Deployed.");
	g_assert_true(clawt_room_append(room, said, NULL));

	payload = g_strdup_printf("{\"room\":\"%s\",\"message\":\"%s\","
	                          "\"emoji\":\":+1:\"}",
	                          clawt_room_get_id(room), clawt_message_get_id(said));
	frame = clawt_ipc_request_new("message.react", "t1");
	{
		g_autoptr(JsonParser) parser = json_parser_new();

		g_assert_true(json_parser_load_from_data(parser, payload, -1, NULL));
		clawt_ipc_frame_set_payload(frame,
			json_node_copy(json_parser_get_root(parser)));
	}
	reply = clawt_daemon_handle_request(fixture.daemon, frame);
	g_assert_false(clawt_ipc_frame_is_error(reply));
	g_assert_cmpstr(json_object_get_string_member(
		clawt_ipc_frame_get_payload(reply), "emoji"), ==, THUMBS);

	/* Woken: a note from the operator naming what and where. */
	mailbox = worker_mailbox(&fixture);
	g_assert_nonnull(strstr(mailbox, "user reacted " THUMBS " (thumbs up)"));
	g_assert_nonnull(strstr(mailbox, "Deployed."));

	/* room.history carries it. */
	history_frame = clawt_ipc_request_new("room.history", "t2");
	{
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autofree gchar *p = g_strdup_printf("{\"room\":\"%s\"}",
		                                      clawt_room_get_id(room));

		g_assert_true(json_parser_load_from_data(parser, p, -1, NULL));
		clawt_ipc_frame_set_payload(history_frame,
			json_node_copy(json_parser_get_root(parser)));
	}
	history = clawt_daemon_handle_request(fixture.daemon, history_frame);
	history_text = json_to_string(history, FALSE);
	g_assert_nonnull(strstr(history_text, "\"reactions\""));
	g_assert_nonnull(strstr(history_text, THUMBS));

	/* Not an emoji: refused. */
	{
		g_autoptr(JsonNode) bad = clawt_ipc_request_new("message.react", "t3");
		g_autoptr(JsonNode) refused = NULL;
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autofree gchar *p = g_strdup_printf(
			"{\"room\":\"%s\",\"message\":\"%s\",\"emoji\":\"hello\"}",
			clawt_room_get_id(room), clawt_message_get_id(said));

		g_assert_true(json_parser_load_from_data(parser, p, -1, NULL));
		clawt_ipc_frame_set_payload(bad,
			json_node_copy(json_parser_get_root(parser)));
		refused = clawt_daemon_handle_request(fixture.daemon, bad);
		g_assert_true(clawt_ipc_frame_is_error(refused));
	}

	fixture_teardown(&fixture);
}

/* reaction_wakes off: recorded, shown, nobody woken. */
static void
test_wakes_switched_off(void)
{
	Fixture fixture = { 0 };
	ClawtRoom *room;
	g_autoptr(ClawtMessage) said = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *mailbox = NULL;

	fixture_setup(&fixture, "    reaction_wakes: false\n");
	room = clawt_room_manager_get_direct(fixture.daemon->rooms, "user", "worker");
	said = clawt_message_new(clawt_room_get_id(room), "worker", "Deployed.");
	g_assert_true(clawt_room_append(room, said, NULL));

	g_assert_true(clawt_daemon_react(fixture.daemon, clawt_room_get_id(room),
	                                 clawt_message_get_id(said), "user", NULL,
	                                 THUMBS, TRUE, NULL, &error));
	g_assert_no_error(error);
	g_assert_true(clawt_message_has_reaction(said, "user", THUMBS) ||
	              clawt_message_has_reaction(message_in(&fixture,
	                  clawt_room_get_id(room), clawt_message_get_id(said)),
	                  "user", THUMBS));
	mailbox = worker_mailbox(&fixture);
	g_assert_null(strstr(mailbox, "reacted"));
	g_assert_cmpuint(fixture.reactions->len, ==, 1);

	fixture_teardown(&fixture);
}

/* What an MCP tool call answered. */
static gchar *
call_tool(Fixture *fixture, const gchar *room_id, const gchar *tool,
          const gchar *arguments, gboolean *is_error)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *request = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"%s\",\"arguments\":%s}}", tool, arguments);
	g_autoptr(JsonNode) response = NULL;
	JsonObject *result;
	JsonArray *content;

	g_assert_true(json_parser_load_from_data(parser, request, -1, NULL));
	response = clawt_mcp_tools_call(fixture->daemon->mcp_tools, "worker",
	                                room_id, json_parser_get_root(parser));
	result = json_object_get_object_member(json_node_get_object(response),
	                                       "result");
	*is_error = json_object_get_boolean_member_with_default(result, "isError",
	                                                        FALSE);
	content = json_object_get_array_member(result, "content");
	return g_strdup(json_object_get_string_member(
		json_array_get_object_element(content, 0), "text"));
}

/*
 * clawtilla_react with no message_id: the message that started the
 * turn -- not the newest one in the room.  Then unreact, and a refusal
 * for something that is not an emoji.
 */
static void
test_tool_default_target(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *asked = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *back = NULL;
	g_autofree gchar *bad = NULL;
	gboolean is_error = FALSE;
	const gchar *room;

	fixture_setup(&fixture, NULL);
	room = operator_room(&fixture);
	asked = start_turn(&fixture, room, "user", "deploy that", NULL);

	/* The turn is running, as it is whenever a tool is called. */
	g_signal_emit_by_name(fixture.links, "typing", "worker", room, TRUE);

	/* A later message in the room must not be the target. */
	{
		g_autoptr(ClawtMessage) later = clawt_message_new(room, "user",
		                                                  "and then this");

		g_assert_true(clawt_room_append(clawt_room_manager_get(
			fixture.daemon->rooms, room), later, NULL));
	}

	text = call_tool(&fixture, room, "clawtilla_react",
	                 "{\"emoji\":\":eyes:\"}", &is_error);
	if (is_error)
		g_test_message("clawtilla_react: %s", text);
	g_assert_false(is_error);
	g_assert_nonnull(strstr(text, asked));
	g_assert_cmpuint(clawt_message_get_reactions(
		message_in(&fixture, room, asked))->len, ==, 1);

	back = call_tool(&fixture, room, "clawtilla_unreact",
	                 "{\"emoji\":\":eyes:\"}", &is_error);
	g_assert_false(is_error);
	g_assert_null(clawt_message_get_reactions(message_in(&fixture, room, asked)));

	/* A conversation named by the agent it is with is that room. */
	{
		ClawtRoom *pair = clawt_room_manager_get_direct(
			fixture.daemon->rooms, "chief", "worker");
		g_autoptr(ClawtMessage) said = clawt_message_new(
			clawt_room_get_id(pair), "chief", "All yours.");
		g_autofree gchar *arguments = g_strdup_printf(
			"{\"emoji\":\":eyes:\",\"room_id\":\"chief\","
			"\"message_id\":\"%s\"}", clawt_message_get_id(said));
		g_autofree gchar *by_agent = NULL;

		g_assert_true(clawt_room_append(pair, said, NULL));
		by_agent = call_tool(&fixture, room, "clawtilla_react", arguments,
		                     &is_error);
		g_test_message("by agent: %s", by_agent);
		g_assert_false(is_error);
		g_assert_cmpuint(clawt_message_get_reactions(message_in(&fixture,
			clawt_room_get_id(pair),
			clawt_message_get_id(said)))->len, ==, 1);
	}

	bad = call_tool(&fixture, room, "clawtilla_react",
	                "{\"emoji\":\"looks good\"}", &is_error);
	g_assert_true(is_error);

	fixture_teardown(&fixture);
}

/* room_history names each message's id, and shows reactions. */
static void
test_history_tool_shows_ids(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *asked = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *expect = NULL;
	gboolean is_error = FALSE;
	const gchar *room;

	fixture_setup(&fixture, NULL);
	room = operator_room(&fixture);
	asked = start_turn(&fixture, room, "user", "deploy that", NULL);
	g_assert_true(clawt_daemon_react(fixture.daemon, room, asked, "worker",
	                                 NULL, THUMBS, TRUE, NULL, NULL));

	{
		g_autofree gchar *args = g_strdup_printf("{\"room_id\":\"%s\"}", room);

		text = call_tool(&fixture, room, "clawtilla_room_history", args,
		                 &is_error);
	}
	g_assert_false(is_error);
	expect = g_strdup_printf("[%s] user: deploy that", asked);
	g_assert_nonnull(strstr(text, expect));
	g_assert_nonnull(strstr(text, "reactions: " THUMBS " 1 (worker)"));

	fixture_teardown(&fixture);
}

/* The generated TOOLS.org region says what a reaction is, when on. */
static void
test_guidance_in_tools_region(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *on = NULL;

	fixture_setup(&fixture, NULL);
	on = clawt_mcp_tools_describe_for_agent(fixture.daemon->mcp_tools, "worker");
	g_assert_nonnull(strstr(on, "* Reactions"));
	g_assert_nonnull(strstr(on, "clawtilla_react"));
	fixture_teardown(&fixture);

	{
		Fixture off_fixture = { 0 };
		g_autofree gchar *off = NULL;

		fixture_setup(&off_fixture, "    reactions: false\n");
		off = clawt_mcp_tools_describe_for_agent(off_fixture.daemon->mcp_tools,
		                                         "worker");
		g_assert_null(strstr(off, "* Reactions"));
		fixture_teardown(&off_fixture);
	}
}

int
main(int argc, char **argv)
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/reactions/emoji/classifier", test_emoji_classifier);
	g_test_add_func("/reactions/emoji/prefix-at", test_emoji_prefix_at);
	g_test_add_func("/reactions/emoji/insert-and-complete",
	                test_emoji_insert_and_complete);
	g_test_add_func("/reactions/model/message", test_message_reactions);
	g_test_add_func("/reactions/model/summary-and-json", test_summary_and_json);
	g_test_add_func("/reactions/model/human-facing", test_human_facing);
	g_test_add_func("/reactions/room/survives-a-restart",
	                test_room_reaction_survives_a_restart);
	g_test_add_func("/reactions/link/reactions-flag", test_link_reactions_flag);
	g_test_add_func("/reactions/daemon/operator-turn-becomes-reaction",
	                test_operator_turn_becomes_reaction);
	g_test_add_func("/reactions/daemon/words-stay-a-message",
	                test_words_stay_a_message);
	g_test_add_func("/reactions/daemon/peer-turn-stays-text",
	                test_peer_turn_stays_text);
	g_test_add_func("/reactions/daemon/task-turn-stays-text",
	                test_task_turn_stays_text);
	g_test_add_func("/reactions/daemon/switched-off-stays-text",
	                test_switched_off_stays_text);
	g_test_add_func("/reactions/daemon/ipc-react-wakes-and-shows",
	                test_ipc_react_wakes_and_shows);
	g_test_add_func("/reactions/daemon/wakes-switched-off",
	                test_wakes_switched_off);
	g_test_add_func("/reactions/daemon/tool-default-target",
	                test_tool_default_target);
	g_test_add_func("/reactions/daemon/history-tool-shows-ids",
	                test_history_tool_shows_ids);
	g_test_add_func("/reactions/daemon/guidance-in-tools-region",
	                test_guidance_in_tools_region);

	return g_test_run();
}
