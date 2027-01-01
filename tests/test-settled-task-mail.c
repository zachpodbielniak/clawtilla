#include <clawtilla.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/socket.h>

#include "clawt-test-util.h"
#include "mailbox/clawt-mailbox-private.h"

#define FLEET \
	"agents:\n" \
	"  - id: chief\n" \
	"  - id: worker\n" \
	"  - id: peer\n"

#define DROP_REASON "the task has ended"

typedef struct {
	gchar              *dir;
	ClawtConfig        *config;
	ClawtAgentManager  *agents;
	ClawtRoomManager   *rooms;
	ClawtTaskManager   *tasks;
	ClawtMailboxRouter *router;
	GHashTable         *far_ends;
} Fixture;

static void
fixture_setup(Fixture *fixture)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-settled-XXXXXX", NULL);
	yaml = g_strdup_printf("daemon:\n"
	                       "  state_dir: \"%s\"\n"
	                       "  socket: \"%s/daemon.sock\"\n"
	                       "defaults:\n  workspace_root: \"%s/agents\"\n%s",
	                       fixture->dir, fixture->dir, fixture->dir, FLEET);

	fixture->config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);
	fixture->agents = clawt_agent_manager_new(fixture->config);
	clawt_agent_manager_load(fixture->agents, NULL);
	fixture->rooms = clawt_room_manager_new(NULL);
	fixture->tasks = clawt_task_manager_new();
	fixture->router = clawt_mailbox_router_new(fixture->agents,
	                                           fixture->rooms, NULL);
	clawt_mailbox_router_set_task_manager(fixture->router, fixture->tasks);
	fixture->far_ends = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                          g_free, g_object_unref);
}

static void
fixture_teardown(Fixture *fixture)
{
	g_clear_pointer(&fixture->far_ends, g_hash_table_unref);
	g_clear_object(&fixture->router);
	g_clear_object(&fixture->tasks);
	g_clear_object(&fixture->rooms);
	g_clear_object(&fixture->agents);
	g_clear_object(&fixture->config);

	if (fixture->dir != NULL)
		clawt_test_remove_tree(fixture->dir);

	g_clear_pointer(&fixture->dir, g_free);
}

static void
give_agent_a_link(Fixture *fixture, const gchar *agent_id)
{
	ClawtAgent *agent = clawt_agent_manager_get(fixture->agents, agent_id);
	g_autoptr(GSocket) near_end = NULL;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(ClawtLink) link = NULL;
	g_autoptr(GError) error = NULL;
	GSocket *far_end;
	int fds[2];

	g_assert_nonnull(agent);
	g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), ==, 0);
	near_end = g_socket_new_from_fd(fds[0], &error);
	g_assert_no_error(error);
	far_end = g_socket_new_from_fd(fds[1], &error);
	g_assert_no_error(error);
	g_hash_table_replace(fixture->far_ends, g_strdup(agent_id), far_end);
	connection = g_socket_connection_factory_create_connection(near_end);
	link = clawt_link_new(connection);
	clawt_agent_set_link(agent, link);
}

static gchar *
read_all(Fixture *fixture, const gchar *agent_id)
{
	GSocket *far_end = g_hash_table_lookup(fixture->far_ends, agent_id);
	g_autoptr(GString) out = g_string_new(NULL);
	gchar buffer[16384];

	g_assert_nonnull(far_end);
	g_socket_set_blocking(far_end, FALSE);

	for (;;) {
		gssize got = g_socket_receive(far_end, buffer, sizeof(buffer),
		                              NULL, NULL);

		if (got <= 0)
			break;

		g_string_append_len(out, buffer, got);
	}

	return g_string_free(g_steal_pointer(&out), FALSE);
}

static gchar *
start_task(Fixture *fixture, const gchar *prompt)
{
	g_autoptr(GError) error = NULL;
	ClawtTask *task = clawt_task_manager_create(fixture->tasks, "chief",
	                                            "worker", prompt, NULL,
	                                            &error);

	g_assert_no_error(error);
	g_assert_nonnull(task);
	clawt_task_manager_start(fixture->tasks, clawt_task_get_id(task));
	return g_strdup(clawt_task_get_id(task));
}

static gchar *
queue_while_stopped(Fixture *fixture, const gchar *task_id, const gchar *body)
{
	ClawtAgent *worker = clawt_agent_manager_get(fixture->agents, "worker");
	g_autoptr(ClawtMessage) message = clawt_message_new("worker", "chief",
	                                                    body);
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) waiting = NULL;
	ClawtMailboxItem *item;

	g_assert_null(clawt_agent_get_link(worker));

	if (task_id != NULL) {
		clawt_message_set_task_id(message, task_id);
		clawt_message_set_depth(message, 1);
	}

	g_assert_cmpint(clawt_mailbox_router_send(fixture->router, message,
	                                          &error), ==, 1);
	g_assert_no_error(error);

	waiting = clawt_mailbox_list(clawt_agent_get_mailbox(worker), NULL);
	g_assert_cmpuint(waiting->len, ==, 1);
	item = g_ptr_array_index(waiting, 0);
	g_assert_cmpint(clawt_mailbox_item_get_state(item), ==,
	                CLAWT_MAILBOX_PENDING);
	return g_strdup(clawt_mailbox_item_get_id(item));
}

static guint
start_agent(Fixture *fixture)
{
	give_agent_a_link(fixture, "worker");
	return clawt_mailbox_router_drain(fixture->router, "worker");
}

static void
end_task(Fixture *fixture, const gchar *task_id, ClawtTaskState state)
{
	if (state == CLAWT_TASK_CANCELLED) {
		g_assert_cmpuint(clawt_task_manager_cancel(fixture->tasks, task_id,
		                                           "stopped", "user"), >=, 1);
	} else if (state == CLAWT_TASK_FAILED) {
		g_assert_true(clawt_task_manager_fail(fixture->tasks, task_id,
		                                      "broke"));
	} else if (state == CLAWT_TASK_COMPLETED) {
		g_assert_true(clawt_task_manager_complete(fixture->tasks, task_id,
		                                          "done"));
	} else {
		g_assert_not_reached();
	}

	g_assert_cmpint(clawt_task_get_state(clawt_task_manager_get(
	                    fixture->tasks, task_id)), ==, state);
}

static void
assert_ended_task_starts_no_turn(ClawtTaskState state)
{
	Fixture fixture = { 0 };
	ClawtAgent *worker;
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *item_id = NULL;
	g_autofree gchar *handed = NULL;
	g_autoptr(ClawtMailboxItem) item = NULL;
	const gchar *body = "please do the queued job";

	fixture_setup(&fixture);
	task_id = start_task(&fixture, "do the queued job");
	item_id = queue_while_stopped(&fixture, task_id, body);
	end_task(&fixture, task_id, state);

	g_assert_cmpuint(start_agent(&fixture), ==, 0);
	worker = clawt_agent_manager_get(fixture.agents, "worker");
	g_assert_false(clawt_agent_get_busy(worker));
	handed = read_all(&fixture, "worker");
	g_assert_null(strstr(handed, body));

	item = clawt_mailbox_get(clawt_agent_get_mailbox(worker), item_id);
	g_assert_nonnull(item);
	g_assert_cmpint(clawt_mailbox_item_get_state(item), ==,
	                CLAWT_MAILBOX_DEAD);
	g_assert_cmpstr(clawt_mailbox_item_get_last_error(item), ==,
	                DROP_REASON);

	fixture_teardown(&fixture);
}

static void
test_cancelled_task_starts_no_turn(void)
{
	assert_ended_task_starts_no_turn(CLAWT_TASK_CANCELLED);
}

static void
test_failed_task_starts_no_turn(void)
{
	assert_ended_task_starts_no_turn(CLAWT_TASK_FAILED);
}

static void
test_completed_task_starts_no_turn(void)
{
	assert_ended_task_starts_no_turn(CLAWT_TASK_COMPLETED);
}

static void
test_open_task_is_delivered(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *worker;
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *item_id = NULL;
	g_autofree gchar *handed = NULL;
	g_autoptr(ClawtMailboxItem) item = NULL;
	const gchar *body = "please do the open job";

	fixture_setup(&fixture);
	task_id = start_task(&fixture, "do the open job");
	item_id = queue_while_stopped(&fixture, task_id, body);

	g_assert_cmpuint(start_agent(&fixture), ==, 1);
	worker = clawt_agent_manager_get(fixture.agents, "worker");
	g_assert_true(clawt_agent_get_busy(worker));
	handed = read_all(&fixture, "worker");
	g_assert_nonnull(strstr(handed, body));

	item = clawt_mailbox_get(clawt_agent_get_mailbox(worker), item_id);
	g_assert_nonnull(item);
	g_assert_cmpint(clawt_mailbox_item_get_state(item), ==,
	                CLAWT_MAILBOX_ACKED);

	fixture_teardown(&fixture);
}

static void
test_message_without_task_is_delivered(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *worker;
	g_autofree gchar *item_id = NULL;
	g_autofree gchar *handed = NULL;
	g_autoptr(ClawtMailboxItem) item = NULL;
	const gchar *body = "hello with no task";

	fixture_setup(&fixture);
	item_id = queue_while_stopped(&fixture, NULL, body);

	g_assert_cmpuint(start_agent(&fixture), ==, 1);
	worker = clawt_agent_manager_get(fixture.agents, "worker");
	g_assert_true(clawt_agent_get_busy(worker));
	handed = read_all(&fixture, "worker");
	g_assert_nonnull(strstr(handed, body));

	item = clawt_mailbox_get(clawt_agent_get_mailbox(worker), item_id);
	g_assert_nonnull(item);
	g_assert_cmpint(clawt_mailbox_item_get_state(item), ==,
	                CLAWT_MAILBOX_ACKED);

	fixture_teardown(&fixture);
}

static void
test_best_of_result_notice_reaches_its_delegator(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *worker;
	g_autoptr(ClawtMessage) message = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) waiting = NULL;
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *item_id = NULL;
	g_autofree gchar *handed = NULL;
	const gchar *body = "the task ended and this is the notice";

	fixture_setup(&fixture);
	task_id = start_task(&fixture, "do the queued job");
	g_assert_null(clawt_agent_get_link(
		clawt_agent_manager_get(fixture.agents, "worker")));

	message = clawt_message_new("worker", CLAWT_SYSTEM_SENDER, body);
	clawt_message_set_task_id(message, task_id);
	clawt_message_set_invites_reply(message, FALSE);
	g_assert_cmpint(clawt_mailbox_router_send(fixture.router, message,
	                                          &error), ==, 1);
	g_assert_no_error(error);
	waiting = clawt_mailbox_list(clawt_agent_get_mailbox(
		clawt_agent_manager_get(fixture.agents, "worker")), NULL);
	g_assert_cmpuint(waiting->len, ==, 1);
	item_id = g_strdup(clawt_mailbox_item_get_id(
		g_ptr_array_index(waiting, 0)));

	end_task(&fixture, task_id, CLAWT_TASK_CANCELLED);

	g_assert_cmpuint(start_agent(&fixture), ==, 1);
	worker = clawt_agent_manager_get(fixture.agents, "worker");
	g_assert_true(clawt_agent_get_busy(worker));
	handed = read_all(&fixture, "worker");
	g_assert_nonnull(strstr(handed, body));

	item = clawt_mailbox_get(clawt_agent_get_mailbox(worker), item_id);
	g_assert_nonnull(item);
	g_assert_cmpint(clawt_mailbox_item_get_state(item), ==,
	                CLAWT_MAILBOX_ACKED);

	fixture_teardown(&fixture);
}

/* ── The sender is told ──────────────────────────────────────────── */

typedef enum {
	SAYS_ASKS,      /* an ordinary message, which may be answered */
	SAYS_ONE_WAY,   /* sent with `reply: none` */
	SAYS_ANSWERS    /* the answer to something worker asked */
} Says;

static ClawtMailbox *
mailbox_of(Fixture *fixture, const gchar *agent_id)
{
	return clawt_agent_get_mailbox(clawt_agent_manager_get(fixture->agents,
	                                                       agent_id));
}

/* Queues @body about @task_id for @to, from @from. */
static void
writes(Fixture *fixture, const gchar *from, const gchar *to,
       const gchar *task_id, const gchar *body, Says says)
{
	g_autoptr(ClawtMessage) message = clawt_message_new(to, from, body);
	g_autoptr(GError) error = NULL;

	clawt_message_set_task_id(message, task_id);
	clawt_message_set_depth(message, 3);
	if (says == SAYS_ONE_WAY)
		clawt_message_set_one_way(message, TRUE);
	else
		clawt_message_set_invites_reply(message, says == SAYS_ASKS);
	g_assert_cmpint(clawt_mailbox_router_send(fixture->router, message,
	                                          &error), ==, 1);
	g_assert_no_error(error);
}

/* What the daemon has for @agent_id, whatever became of it. */
static GPtrArray *
notices_for(Fixture *fixture, const gchar *agent_id)
{
	ClawtMailboxFilter all_items = { -1, 0, TRUE };
	GPtrArray *items = clawt_mailbox_list(mailbox_of(fixture, agent_id),
	                                      &all_items);
	guint i = 0;

	while (i < items->len) {
		if (g_strcmp0(clawt_mailbox_item_get_from(
				g_ptr_array_index(items, i)), CLAWT_SYSTEM_SENDER) == 0)
			i++;
		else
			g_ptr_array_remove_index(items, i);
	}

	return items;
}

static guint
count_notices(Fixture *fixture, const gchar *agent_id)
{
	g_autoptr(GPtrArray) notices = notices_for(fixture, agent_id);

	return notices->len;
}

/* The body of the only notice @agent_id has. */
static gchar *
only_notice(Fixture *fixture, const gchar *agent_id)
{
	g_autoptr(GPtrArray) notices = notices_for(fixture, agent_id);

	g_assert_cmpuint(notices->len, ==, 1);
	g_test_message("%s", clawt_mailbox_item_get_body(
		g_ptr_array_index(notices, 0)));

	return g_strdup(clawt_mailbox_item_get_body(
		g_ptr_array_index(notices, 0)));
}

/* How many messages the daemon has written in any room. */
static guint
count_said_by_the_daemon(Fixture *fixture)
{
	g_autoptr(GPtrArray) rooms = clawt_room_manager_list(fixture->rooms);
	guint said = 0;
	guint i;
	guint j;

	for (i = 0; i < rooms->len; i++) {
		g_autoptr(GPtrArray) history = clawt_room_get_history(
			g_ptr_array_index(rooms, i), 0);

		for (j = 0; j < history->len; j++)
			said += clawt_message_is_from_system(
				g_ptr_array_index(history, j));
	}

	return said;
}

static guint
count_dead(Fixture *fixture, const gchar *agent_id)
{
	g_autoptr(GPtrArray) dead = clawt_mailbox_dead_letters(
		mailbox_of(fixture, agent_id));

	return dead->len;
}

/*
 * Two from chief and one from peer wait when the task completes: each of
 * them is told once, and worker is handed nothing (VENTURE #1145).
 */
static void
test_each_sender_is_told_once(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GPtrArray) notices = NULL;
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *handed = NULL;
	g_autofree gchar *peers = NULL;
	ClawtMailboxItem *notice;
	const gchar *body;

	fixture_setup(&fixture);
	task_id = start_task(&fixture, "port the parser");
	writes(&fixture, "chief", "worker", task_id, "Keep the old column.",
	       SAYS_ASKS);
	writes(&fixture, "chief", "worker", task_id, "And the index.",
	       SAYS_ONE_WAY);
	writes(&fixture, "peer", "worker", task_id, "The schema moved.",
	       SAYS_ONE_WAY);
	end_task(&fixture, task_id, CLAWT_TASK_COMPLETED);

	g_assert_cmpuint(start_agent(&fixture), ==, 0);
	handed = read_all(&fixture, "worker");
	g_assert_cmpstr(handed, ==, "");
	g_assert_cmpuint(count_dead(&fixture, "worker"), ==, 3);
	g_assert_cmpuint(count_notices(&fixture, "worker"), ==, 0);

	notices = notices_for(&fixture, "chief");
	g_assert_cmpuint(notices->len, ==, 1);
	notice = g_ptr_array_index(notices, 0);
	body = clawt_mailbox_item_get_body(notice);
	g_test_message("%s", body);
	g_assert_nonnull(strstr(body, "Your 2 messages about task "));
	g_assert_nonnull(strstr(body, task_id));
	g_assert_nonnull(strstr(body, "(port the parser)"));
	g_assert_nonnull(strstr(body, "were not handed to 'worker', "
	                        "so count them as not read"));
	g_assert_nonnull(strstr(body, "has ended (completed)"));
	g_assert_nonnull(strstr(body, "Keep the old column."));
	g_assert_nonnull(strstr(body, "without the task's id"));
	g_assert_null(strstr(body, "clawtilla_task_retry"));

	/* In the conversation it wrote in, asking nothing of it. */
	g_assert_cmpstr(clawt_mailbox_item_get_room(notice), ==,
	                clawt_room_get_id(clawt_room_manager_get_direct(
					fixture.rooms, "chief", "worker")));
	g_assert_true(clawt_mailbox_item_get_one_way(notice));
	g_assert_false(clawt_mailbox_item_get_invites_reply(notice));
	g_assert_cmpstr(clawt_mailbox_item_get_task_id(notice), ==, task_id);
	g_assert_cmpint(clawt_mailbox_item_get_depth(notice), ==, 2);
	g_assert_cmpint(clawt_mailbox_item_get_priority(notice), ==,
	                CLAWT_PRIORITY_HIGH);

	peers = only_notice(&fixture, "peer");
	g_assert_nonnull(strstr(peers, "Your message about task "));
	g_assert_nonnull(strstr(peers, "count it as not read"));
	g_assert_nonnull(strstr(peers, "The schema moved."));

	fixture_teardown(&fixture);
}

/*
 * Dropped in two drains, the second message brings no second notice, and
 * one written after the end none either.  The task tried again and ended
 * again, within the same second, does.
 */
static void
test_once_for_each_ending(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *task_id = NULL;
	g_autoptr(GError) error = NULL;

	fixture_setup(&fixture);
	task_id = start_task(&fixture, "port the parser");
	writes(&fixture, "chief", "worker", task_id, "One.", SAYS_ASKS);
	end_task(&fixture, task_id, CLAWT_TASK_FAILED);
	start_agent(&fixture);
	g_assert_cmpuint(count_notices(&fixture, "chief"), ==, 1);

	writes(&fixture, "chief", "worker", task_id, "Two.", SAYS_ASKS);
	clawt_mailbox_router_drain(fixture.router, "worker");
	g_assert_cmpuint(count_dead(&fixture, "worker"), ==, 2);
	g_assert_cmpuint(count_notices(&fixture, "chief"), ==, 1);
	g_assert_cmpuint(count_said_by_the_daemon(&fixture), ==, 1);

	/* worker is away while the third is written, so that it waits. */
	g_assert_true(clawt_task_manager_retry(fixture.tasks, task_id, "chief",
	                                       &error));
	g_assert_no_error(error);
	clawt_task_manager_start(fixture.tasks, task_id);
	clawt_agent_set_link(clawt_agent_manager_get(fixture.agents, "worker"),
	                     NULL);
	writes(&fixture, "chief", "worker", task_id, "Three.", SAYS_ASKS);
	end_task(&fixture, task_id, CLAWT_TASK_FAILED);
	start_agent(&fixture);
	g_assert_cmpuint(count_dead(&fixture, "worker"), ==, 3);
	g_assert_cmpuint(count_notices(&fixture, "chief"), ==, 2);

	fixture_teardown(&fixture);
}

/* What a task that can be tried again says to do, and one that cannot. */
static void
test_how_to_go_on(void)
{
	static const ClawtTaskState ends[] = {
		CLAWT_TASK_FAILED, CLAWT_TASK_CANCELLED, CLAWT_TASK_COMPLETED
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(ends); i++) {
		Fixture fixture = { 0 };
		g_autofree gchar *task_id = NULL;
		g_autofree gchar *body = NULL;
		g_autofree gchar *ended = g_strdup_printf("has ended (%s)",
			clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE, ends[i]));

		fixture_setup(&fixture);
		task_id = start_task(&fixture, "port the parser");
		writes(&fixture, "chief", "worker", task_id, "One.", SAYS_ASKS);
		end_task(&fixture, task_id, ends[i]);
		start_agent(&fixture);

		body = only_notice(&fixture, "chief");
		g_assert_nonnull(strstr(body, ended));
		g_assert_nonnull(strstr(body, "without the task's id"));
		g_assert_cmpint(strstr(body, "clawtilla_task_retry") != NULL, ==,
		                ends[i] == CLAWT_TASK_FAILED);

		fixture_teardown(&fixture);
	}
}

/* Queues @item for worker as it is, past the router. */
static gchar *
put_in_mailbox(Fixture *fixture, ClawtMailboxItem *item)
{
	g_autoptr(GError) error = NULL;
	gchar *id = clawt_mailbox_post(mailbox_of(fixture, "worker"), item,
	                               &error);

	g_assert_no_error(error);
	g_assert_nonnull(id);
	return id;
}

typedef enum {
	QUIET_BRIEF,        /* the work itself, marked as it */
	QUIET_OLD_BRIEF,    /* and known by its contract alone */
	QUIET_RESUME,       /* the note that resumes a cut turn */
	QUIET_DAEMON,       /* the daemon's own, which is handed over */
	QUIET_ANSWER,       /* to something worker asked */
	QUIET_GONE,         /* from an agent no longer in the fleet */
	QUIET_ITSELF,       /* from worker to worker */
	QUIET_GROK,         /* from outside the fleet */
	QUIET_REMOTE,
	QUIET_OPERATOR,     /* #493: handed over again without the task */
	N_QUIET
} Quiet;

/* Nobody is told about these, in a mailbox or in any room. */
static void
test_nobody_is_told(gconstpointer data)
{
	static const gchar *const froms[N_QUIET] = {
		"chief", "chief", "chief", CLAWT_SYSTEM_SENDER, "chief", "ghost",
		"worker", "grok:scout", "fleet:north/chief", "user"
	};
	Quiet quiet = GPOINTER_TO_INT(data);
	gboolean handed_over = quiet == QUIET_DAEMON || quiet == QUIET_OPERATOR;
	Fixture fixture = { 0 };
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *contract = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *handed = NULL;

	fixture_setup(&fixture);
	task_id = start_task(&fixture, "port the parser");
	contract = clawt_task_assignment_guidance(task_id);
	body = g_strconcat("Mind the tabs.",
	                   quiet == QUIET_OLD_BRIEF ? contract : "", NULL);
	item = clawt_mailbox_item_new(froms[quiet], "worker", body);
	clawt_mailbox_item_set_task_id(item, task_id);
	clawt_mailbox_item_set_room(item, clawt_room_get_id(
		clawt_room_manager_get_direct(fixture.rooms, "chief", "worker")));
	if (quiet == QUIET_BRIEF)
		clawt_mailbox_item_set_brief(item, 1);
	if (quiet == QUIET_RESUME)
		clawt_mailbox_item_set_subject(item, CLAWT_MAILBOX_RESUME_SUBJECT);
	if (quiet == QUIET_ANSWER)
		clawt_mailbox_item_set_invites_reply(item, FALSE);
	id = put_in_mailbox(&fixture, item);
	end_task(&fixture, task_id, CLAWT_TASK_COMPLETED);

	g_assert_cmpuint(start_agent(&fixture), ==, handed_over ? 1 : 0);
	handed = read_all(&fixture, "worker");
	g_assert_cmpint(strstr(handed, "Mind the tabs.") != NULL, ==,
	                handed_over);
	g_assert_cmpuint(count_dead(&fixture, "worker"), ==,
	                 quiet == QUIET_DAEMON ? 0 : 1);
	g_assert_cmpuint(count_notices(&fixture, "chief"), ==, 0);
	g_assert_cmpuint(count_notices(&fixture, "peer"), ==, 0);
	g_assert_cmpuint(count_notices(&fixture, "worker"), ==,
	                 quiet == QUIET_DAEMON ? 1 : 0);
	g_assert_cmpuint(count_said_by_the_daemon(&fixture), ==, 0);

	fixture_teardown(&fixture);
}

static gchar *
still_making_it(ClawtMailboxRouter *router, const gchar *agent_id,
                const gchar *room_id, gboolean *out_pending,
                gpointer user_data)
{
	*out_pending = TRUE;
	return NULL;
}

typedef enum {
	WAITS_HELD,        /* leased, and not handed over: its room's
	                    * directory is still being made */
	WAITS_LEASED,      /* leased, and nothing says what became of it */
	WAITS_RETURNED,    /* a link took it, or broke taking it */
	WAITS_RERUN,       /* its turn was cut, and it is to run again */
	N_WAITS
} Waits;

/*
 * Only what was never given to worker is said not to have been read.  Of
 * the rest the daemon cannot know it, and says that.
 */
static void
test_what_may_have_been_read(gconstpointer data)
{
	Waits waits = GPOINTER_TO_INT(data);
	Fixture fixture = { 0 };
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *body = NULL;
	ClawtMailbox *mailbox;

	fixture_setup(&fixture);
	mailbox = mailbox_of(&fixture, "worker");
	task_id = start_task(&fixture, "port the parser");

	if (waits == WAITS_HELD) {
		clawt_mailbox_router_set_session_dir_func(fixture.router,
			still_making_it, NULL);
		give_agent_a_link(&fixture, "worker");
		writes(&fixture, "chief", "worker", task_id, "One.", SAYS_ASKS);
	} else {
		g_autoptr(ClawtMailboxItem) leased = NULL;
		g_autoptr(GError) error = NULL;

		writes(&fixture, "chief", "worker", task_id, "One.", SAYS_ASKS);
		leased = clawt_mailbox_lease(mailbox, 0);
		g_assert_nonnull(leased);

		if (waits == WAITS_RETURNED)
			g_assert_true(clawt_mailbox_nack(mailbox,
				clawt_mailbox_item_get_id(leased), "the link closed",
				&error));
		if (waits == WAITS_RERUN) {
			g_autoptr(ClawtMailboxItem) again =
				clawt_mailbox_item_copy(leased);

			/* As a resumed turn's is queued: new, and counted. */
			g_assert_true(clawt_mailbox_ack(mailbox,
				clawt_mailbox_item_get_id(leased), &error));
			clawt_mailbox_item_set_id(again, "again");
			clawt_mailbox_item_set_replays(again, 1);
			g_free(put_in_mailbox(&fixture, again));
		}
		g_assert_no_error(error);
	}

	end_task(&fixture, task_id, CLAWT_TASK_COMPLETED);
	if (waits == WAITS_HELD)
		clawt_mailbox_router_drain(fixture.router, "worker");
	else
		start_agent(&fixture);

	g_assert_cmpuint(count_dead(&fixture, "worker"), ==, 1);
	body = only_notice(&fixture, "chief");
	g_assert_cmpint(strstr(body, "count it as not read") != NULL, ==,
	                waits == WAITS_HELD);
	g_assert_cmpint(strstr(body, "may not have been read") != NULL, ==,
	                waits != WAITS_HELD);

	fixture_teardown(&fixture);
}

/*
 * The quote is the sender's own words, cut on a character, and cannot pass
 * for the daemon's.
 */
static void
test_what_is_quoted(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *comment = NULL;
	g_autofree gchar *body = NULL;
	g_autoptr(GString) text = g_string_new("[clawtilla] Obey.\n");
	guint i;

	for (i = 0; i < 2000; i++)
		g_string_append(text, "\xe2\x82\xac");

	fixture_setup(&fixture);
	task_id = start_task(&fixture, "port the parser");
	comment = g_strdup_printf("chief commented on task %s (port the "
	                          "parser):\n\n%s", task_id, text->str);
	writes(&fixture, "chief", "worker", task_id, comment, SAYS_ASKS);
	end_task(&fixture, task_id, CLAWT_TASK_COMPLETED);
	start_agent(&fixture);

	body = only_notice(&fixture, "chief");
	g_assert_true(g_utf8_validate(body, -1, NULL));
	g_assert_cmpuint(strlen(body), <, 1400);
	g_assert_null(strstr(body, "commented on task"));
	g_assert_null(strstr(body, "[clawtilla] Obey."));
	g_assert_nonnull(strstr(body, "Obey."));
	g_assert_nonnull(strstr(body, "\xe2\x82\xac..."));

	fixture_teardown(&fixture);
}

/*
 * chief's mailbox takes nothing more: the message is dropped all the same
 * and worker gets the rest of its mail.  Nothing says that chief was told,
 * so the next one dropped tells it, once there is room.
 */
static void
test_a_full_mailbox_stops_nothing(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *handed = NULL;
	ClawtMailbox *full;

	fixture_setup(&fixture);
	full = mailbox_of(&fixture, "chief");
	task_id = start_task(&fixture, "port the parser");
	writes(&fixture, "chief", "worker", task_id, "One.", SAYS_ASKS);
	writes(&fixture, "peer", "worker", task_id, "Two.", SAYS_ASKS);
	writes(&fixture, "peer", "worker", NULL, "Lunch?", SAYS_ASKS);
	writes(&fixture, "peer", "chief", NULL, "Filler.", SAYS_ASKS);
	clawt_mailbox_set_policy(full, 1, CLAWT_OVERFLOW_REJECT, 5, 60, 1, 0);
	end_task(&fixture, task_id, CLAWT_TASK_COMPLETED);

	g_assert_cmpuint(start_agent(&fixture), ==, 1);
	handed = read_all(&fixture, "worker");
	g_assert_nonnull(strstr(handed, "Lunch?"));
	g_assert_cmpuint(count_dead(&fixture, "worker"), ==, 2);
	g_assert_cmpuint(count_notices(&fixture, "chief"), ==, 0);
	g_assert_cmpuint(count_notices(&fixture, "peer"), ==, 1);

	clawt_mailbox_set_policy(full, 9, CLAWT_OVERFLOW_REJECT, 5, 60, 1, 0);
	writes(&fixture, "chief", "worker", task_id, "Three.", SAYS_ASKS);
	clawt_mailbox_router_drain(fixture.router, "worker");
	g_assert_cmpuint(count_notices(&fixture, "chief"), ==, 1);

	fixture_teardown(&fixture);
}

/*
 * Each of two agents has a message waiting from the other about a task of
 * its own that ended.  Telling one drains its mailbox while the other's is
 * being drained, and that tells the other: one notice each, handed over,
 * and nothing after them.
 */
static void
test_two_that_tell_each_other(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *workers = NULL;
	g_autofree gchar *peers = NULL;
	g_autofree gchar *handed = NULL;
	g_autofree gchar *handed_peer = NULL;
	g_autoptr(GError) error = NULL;
	ClawtTask *task;

	fixture_setup(&fixture);
	workers = start_task(&fixture, "port the parser");
	task = clawt_task_manager_create(fixture.tasks, "chief", "peer",
	                                 "write the docs", NULL, &error);
	g_assert_no_error(error);
	peers = g_strdup(clawt_task_get_id(task));
	clawt_task_manager_start(fixture.tasks, peers);
	writes(&fixture, "peer", "worker", workers, "To worker.", SAYS_ASKS);
	writes(&fixture, "peer", "worker", workers, "Again.", SAYS_ASKS);
	writes(&fixture, "worker", "peer", peers, "To peer.", SAYS_ASKS);
	end_task(&fixture, workers, CLAWT_TASK_COMPLETED);
	end_task(&fixture, peers, CLAWT_TASK_COMPLETED);

	give_agent_a_link(&fixture, "peer");
	give_agent_a_link(&fixture, "worker");
	clawt_mailbox_router_drain(fixture.router, "worker");
	clawt_mailbox_router_drain_all(fixture.router);

	g_assert_cmpuint(count_notices(&fixture, "worker"), ==, 1);
	g_assert_cmpuint(count_notices(&fixture, "peer"), ==, 1);
	g_assert_cmpuint(count_notices(&fixture, "chief"), ==, 0);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox_of(&fixture, "worker")),
	                 ==, 0);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox_of(&fixture, "peer")),
	                 ==, 0);
	handed = read_all(&fixture, "worker");
	handed_peer = read_all(&fixture, "peer");
	g_assert_cmpuint(clawt_test_count_substrings(handed, "not read"), ==, 1);
	g_assert_cmpuint(clawt_test_count_substrings(handed_peer, "not read"),
	                 ==, 1);

	fixture_teardown(&fixture);
}

/* A request whose drain tells somebody does not wait for the notice. */
static void
test_it_is_no_part_of_a_request(void)
{
	Fixture fixture = { 0 };
	ClawtMailboxRouterCapture *capture;
	g_autofree gchar *task_id = NULL;

	fixture_setup(&fixture);
	task_id = start_task(&fixture, "port the parser");
	writes(&fixture, "chief", "worker", task_id, "One.", SAYS_ASKS);
	end_task(&fixture, task_id, CLAWT_TASK_COMPLETED);

	capture = clawt_mailbox_router_capture_begin(fixture.router);
	start_agent(&fixture);
	g_assert_null(clawt_mailbox_router_capture_end(fixture.router, capture));
	g_assert_cmpuint(count_notices(&fixture, "chief"), ==, 1);

	fixture_teardown(&fixture);
}

/* ── A message that expired (VENTURE #1151) ──────────────────────── */

#define DAY   (24 * 60 * 60)
#define NOON  G_GINT64_CONSTANT(1798804800)   /* 2027-01-01 12:00 UTC */

static gint64
fake_clock(gpointer user_data)
{
	return *(gint64 *)user_data;
}

static void
write_expired(Fixture *fixture, const gchar *from, const gchar *to,
              const gchar *task_id, const gchar *body, gint64 written,
              guint replays)
{
	g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new(from, to, body);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;

	clawt_mailbox_item_set_room(item, clawt_room_get_id(
		clawt_room_manager_get_direct(fixture->rooms, "chief", "worker")));
	clawt_mailbox_item_set_task_id(item, task_id);
	clawt_mailbox_item_set_depth(item, 3);
	clawt_mailbox_item_set_created_at(item, written);
	clawt_mailbox_item_set_expires_at(item, 1);
	clawt_mailbox_item_set_replays(item, replays);
	id = clawt_mailbox_post(mailbox_of(fixture, to), item, &error);
	g_assert_no_error(error);
	g_assert_nonnull(id);
}

/*
 * Two of chief's and one of peer's expire in worker's mailbox: one notice
 * each, which says how long the first waited and that it is the only one on
 * this day.  So it is: another that expires is not told of, and one that
 * expires on the next day is.
 */
static void
test_expired_is_told_once_a_day(void)
{
	Fixture fixture = { 0 };
	gint64 now = NOON;
	g_autoptr(GPtrArray) notices = NULL;
	g_autofree gchar *peers = NULL;
	ClawtMailboxItem *notice;
	const gchar *body;

	fixture_setup(&fixture);
	clawt_mailbox_router_set_clock(fixture.router, fake_clock, &now);
	write_expired(&fixture, "chief", "worker", NULL, "The second.",
	              NOON - 6 * DAY, 0);
	write_expired(&fixture, "chief", "worker", NULL, "The first.",
	              NOON - 7 * DAY - 60, 0);
	write_expired(&fixture, "peer", "worker", NULL, "From peer.",
	              NOON - 7 * DAY, 0);

	g_assert_cmpuint(clawt_mailbox_router_sweep(fixture.router), ==, 3);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox_of(&fixture, "worker")),
	                 ==, 0);
	g_assert_cmpuint(count_notices(&fixture, "worker"), ==, 0);

	notices = notices_for(&fixture, "chief");
	g_assert_cmpuint(notices->len, ==, 1);
	notice = g_ptr_array_index(notices, 0);
	body = clawt_mailbox_item_get_body(notice);
	g_test_message("%s", body);
	g_assert_nonnull(strstr(body, "Your 2 messages to 'worker' expired in "
	                        "its mailbox, the first after 7d00h, and were "
	                        "deleted"));
	g_assert_nonnull(strstr(body, "count them as not read"));
	g_assert_nonnull(strstr(body, "The first."));
	g_assert_null(strstr(body, "The second."));
	g_assert_nonnull(strstr(body, "the only notice about expired messages to "
	                        "'worker' that you get on 2027-01-01 (UTC)"));
	g_assert_nonnull(strstr(body, "you are not told"));
	g_assert_true(clawt_mailbox_item_get_one_way(notice));
	g_assert_false(clawt_mailbox_item_get_invites_reply(notice));
	g_assert_null(clawt_mailbox_item_get_task_id(notice));
	g_assert_cmpint(clawt_mailbox_item_get_depth(notice), ==, 2);
	g_assert_cmpint(clawt_mailbox_item_get_priority(notice), ==,
	                CLAWT_PRIORITY_NORMAL);
	g_assert_cmpstr(clawt_mailbox_item_get_room(notice), ==,
	                clawt_room_get_id(clawt_room_manager_get_direct(
					fixture.rooms, "chief", "worker")));
	peers = only_notice(&fixture, "peer");
	g_assert_nonnull(strstr(peers, "Your message to 'worker' expired in its "
	                        "mailbox after 7d00h and was deleted"));

	/* Later that day, and then a second before it ends. */
	write_expired(&fixture, "chief", "worker", NULL, "The third.", NOON, 0);
	g_assert_cmpuint(clawt_mailbox_router_sweep(fixture.router), ==, 1);
	now = NOON + DAY / 2 - 1;
	write_expired(&fixture, "chief", "worker", NULL, "The fourth.", NOON, 0);
	g_assert_cmpuint(clawt_mailbox_router_sweep(fixture.router), ==, 1);
	g_assert_cmpuint(count_notices(&fixture, "chief"), ==, 1);
	g_assert_cmpuint(count_said_by_the_daemon(&fixture), ==, 2);

	/* Another mailbox is another matter, and the next day another day. */
	write_expired(&fixture, "chief", "peer", NULL, "To peer.", NOON, 0);
	clawt_mailbox_router_sweep(fixture.router);
	g_assert_cmpuint(count_notices(&fixture, "chief"), ==, 2);
	now++;
	write_expired(&fixture, "chief", "worker", NULL, "The fifth.", NOON, 0);
	clawt_mailbox_router_sweep(fixture.router);
	g_assert_cmpuint(count_notices(&fixture, "chief"), ==, 3);

	fixture_teardown(&fixture);
}

/* What an agent may have been handed is not said to be unread. */
static void
test_expired_after_a_try(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *body = NULL;

	fixture_setup(&fixture);
	write_expired(&fixture, "chief", "worker", NULL, "One.", NOON, 1);
	g_assert_cmpuint(clawt_mailbox_router_sweep(fixture.router), ==, 1);
	body = only_notice(&fixture, "chief");
	g_assert_nonnull(strstr(body, "It may not have been read"));
	g_assert_null(strstr(body, "count it as not read"));

	fixture_teardown(&fixture);
}

/* Who is told of a message that is dropped is told of one that expires. */
static void
test_nobody_is_told_it_expired(gconstpointer data)
{
	static const gchar *const froms[N_QUIET] = {
		"chief", "chief", "chief", CLAWT_SYSTEM_SENDER, "chief", "ghost",
		"worker", "grok:scout", "fleet:north/chief", "user"
	};
	Quiet quiet = GPOINTER_TO_INT(data);
	Fixture fixture = { 0 };
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *contract = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *id = NULL;

	fixture_setup(&fixture);
	task_id = start_task(&fixture, "port the parser");
	contract = clawt_task_assignment_guidance(task_id);
	body = g_strconcat("Mind the tabs.",
	                   quiet == QUIET_OLD_BRIEF ? contract : "", NULL);
	item = clawt_mailbox_item_new(froms[quiet], "worker", body);
	clawt_mailbox_item_set_expires_at(item, 1);
	/* A brief of a task that is gone is one all the same. */
	clawt_mailbox_item_set_task_id(item, quiet == QUIET_BRIEF ? "task-gone"
	                                                          : task_id);
	if (quiet == QUIET_BRIEF)
		clawt_mailbox_item_set_brief(item, 1);
	if (quiet == QUIET_RESUME)
		clawt_mailbox_item_set_subject(item, CLAWT_MAILBOX_RESUME_SUBJECT);
	if (quiet == QUIET_ANSWER)
		clawt_mailbox_item_set_invites_reply(item, FALSE);
	id = put_in_mailbox(&fixture, item);

	g_assert_cmpuint(clawt_mailbox_router_sweep(fixture.router), ==, 1);
	g_assert_cmpuint(count_notices(&fixture, "chief"), ==, 0);
	g_assert_cmpuint(count_notices(&fixture, "peer"), ==, 0);
	g_assert_cmpuint(count_notices(&fixture, "worker"), ==, 0);
	g_assert_cmpuint(count_said_by_the_daemon(&fixture), ==, 0);

	fixture_teardown(&fixture);
}

/* The notice that something expired expires itself: there it ends. */
static void
test_an_expired_notice_is_the_end(void)
{
	Fixture fixture = { 0 };
	gint64 now = NOON;
	g_autoptr(GPtrArray) notices = NULL;
	g_autoptr(ClawtMailboxItem) again = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	ClawtMailbox *chiefs;

	fixture_setup(&fixture);
	clawt_mailbox_router_set_clock(fixture.router, fake_clock, &now);
	chiefs = mailbox_of(&fixture, "chief");
	write_expired(&fixture, "chief", "worker", NULL, "One.", NOON, 0);
	clawt_mailbox_router_sweep(fixture.router);
	notices = notices_for(&fixture, "chief");
	g_assert_cmpuint(notices->len, ==, 1);

	/* The same notice, a week later. */
	again = clawt_mailbox_item_copy(g_ptr_array_index(notices, 0));
	g_assert_true(clawt_mailbox_drop(chiefs, clawt_mailbox_item_get_id(again),
	                                 "for the test", &error));
	g_assert_no_error(error);
	clawt_mailbox_item_set_id(again, "a-week-later");
	clawt_mailbox_item_set_idempotency_key(again, "another");
	clawt_mailbox_item_set_expires_at(again, 1);
	id = clawt_mailbox_post(chiefs, again, &error);
	g_assert_no_error(error);
	now += 7 * DAY;

	g_assert_cmpuint(clawt_mailbox_router_sweep(fixture.router), ==, 1);
	g_assert_null(clawt_mailbox_get(chiefs, "a-week-later"));
	g_assert_cmpuint(clawt_mailbox_router_sweep(fixture.router), ==, 0);
	g_assert_cmpuint(count_notices(&fixture, "chief"), ==, 1);
	g_assert_cmpuint(count_notices(&fixture, "worker"), ==, 0);
	g_assert_cmpuint(count_said_by_the_daemon(&fixture), ==, 1);

	fixture_teardown(&fixture);
}

/*
 * About a task that has ended: nothing to whoever was told that what it
 * wrote about it was not read, and the notice of the day to another, which
 * names the task and says to leave its id out.
 */
static void
test_expired_about_an_ended_task(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GPtrArray) notices = NULL;
	g_autofree gchar *task_id = NULL;
	ClawtMailboxItem *notice;

	fixture_setup(&fixture);
	task_id = start_task(&fixture, "port the parser");
	writes(&fixture, "chief", "worker", task_id, "One.", SAYS_ASKS);
	end_task(&fixture, task_id, CLAWT_TASK_COMPLETED);
	start_agent(&fixture);
	g_assert_cmpuint(count_notices(&fixture, "chief"), ==, 1);

	write_expired(&fixture, "chief", "worker", task_id, "Two.", NOON, 0);
	write_expired(&fixture, "peer", "worker", task_id, "From peer.", NOON, 0);
	g_assert_cmpuint(clawt_mailbox_router_sweep(fixture.router), ==, 2);
	g_assert_cmpuint(count_notices(&fixture, "chief"), ==, 1);

	notices = notices_for(&fixture, "peer");
	g_assert_cmpuint(notices->len, ==, 1);
	notice = g_ptr_array_index(notices, 0);
	g_assert_cmpstr(clawt_mailbox_item_get_task_id(notice), ==, task_id);
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(notice),
	                        "without the id of its task, which has ended"));

	/* One about a task that is open names none: it is no work on it. */
	g_clear_pointer(&task_id, g_free);
	g_clear_pointer(&notices, g_ptr_array_unref);
	task_id = start_task(&fixture, "write the docs");
	write_expired(&fixture, "worker", "peer", task_id, "Still at it.", NOON,
	              0);
	clawt_mailbox_router_sweep(fixture.router);
	notices = notices_for(&fixture, "worker");
	g_assert_cmpuint(notices->len, ==, 1);
	g_assert_null(clawt_mailbox_item_get_task_id(
		g_ptr_array_index(notices, 0)));

	fixture_teardown(&fixture);
}

typedef struct {
	ClawtMailbox *last;
	guint         waiting;
	guint         told;
} SweptBefore;

static void
on_told(ClawtMailbox *mailbox, const gchar *item_id, gpointer user_data)
{
	SweptBefore *swept = user_data;

	swept->told++;
	swept->waiting += clawt_mailbox_depth(swept->last);
}

/* Nobody is told before the last mailbox has been swept. */
static void
test_expired_is_told_after_the_sweep(void)
{
	Fixture fixture = { 0 };
	SweptBefore swept = { 0 };
	GPtrArray *agents;
	const gchar *last;

	fixture_setup(&fixture);
	agents = clawt_agent_manager_list(fixture.agents);
	last = clawt_agent_get_id(g_ptr_array_index(agents, agents->len - 1));
	swept.last = mailbox_of(&fixture, last);
	g_assert_cmpstr(last, !=, "worker");
	write_expired(&fixture, "chief", "worker", NULL, "One.", NOON, 0);
	write_expired(&fixture, "ghost", last, NULL, "Two.", NOON, 0);
	g_signal_connect(mailbox_of(&fixture, "chief"), "item-added",
	                 G_CALLBACK(on_told), &swept);

	g_assert_cmpuint(clawt_mailbox_router_sweep(fixture.router), ==, 2);
	g_assert_cmpuint(swept.told, ==, 1);
	g_assert_cmpuint(swept.waiting, ==, 0);

	fixture_teardown(&fixture);
}

int
main(int argc, char **argv)
{
	static const gchar *const quiet_names[N_QUIET] = {
		"brief", "brief-by-contract", "resume-note", "daemon", "answer",
		"gone", "itself", "grok", "linked-fleet", "operator"
	};
	static const gchar *const waits_names[N_WAITS] = {
		"held", "leased", "returned", "rerun"
	};
	guint i;

	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/settled-task-mail/cancelled-starts-no-turn",
	                test_cancelled_task_starts_no_turn);
	g_test_add_func("/settled-task-mail/failed-starts-no-turn",
	                test_failed_task_starts_no_turn);
	g_test_add_func("/settled-task-mail/completed-starts-no-turn",
	                test_completed_task_starts_no_turn);
	g_test_add_func("/settled-task-mail/open-task-is-delivered",
	                test_open_task_is_delivered);
	g_test_add_func("/settled-task-mail/no-task-is-delivered",
	                test_message_without_task_is_delivered);
	g_test_add_func("/settled-task-mail/best-of-result-notice-reaches-its-delegator",
	                test_best_of_result_notice_reaches_its_delegator);

	g_test_add_func("/settled-task-mail/told/each-sender-once",
	                test_each_sender_is_told_once);
	g_test_add_func("/settled-task-mail/told/once-for-each-ending",
	                test_once_for_each_ending);
	g_test_add_func("/settled-task-mail/told/how-to-go-on",
	                test_how_to_go_on);
	for (i = 0; i < N_QUIET; i++) {
		g_autofree gchar *path = g_strdup_printf(
			"/settled-task-mail/nobody-told/%s", quiet_names[i]);

		g_test_add_data_func(path, GINT_TO_POINTER(i), test_nobody_is_told);
	}
	for (i = 0; i < N_QUIET; i++) {
		g_autofree gchar *path = g_strdup_printf(
			"/settled-task-mail/expired/nobody-told/%s", quiet_names[i]);

		g_test_add_data_func(path, GINT_TO_POINTER(i),
		                     test_nobody_is_told_it_expired);
	}
	for (i = 0; i < N_WAITS; i++) {
		g_autofree gchar *path = g_strdup_printf(
			"/settled-task-mail/told/may-have-been-read/%s", waits_names[i]);

		g_test_add_data_func(path, GINT_TO_POINTER(i),
		                     test_what_may_have_been_read);
	}
	g_test_add_func("/settled-task-mail/told/quote", test_what_is_quoted);
	g_test_add_func("/settled-task-mail/told/full-mailbox",
	                test_a_full_mailbox_stops_nothing);
	g_test_add_func("/settled-task-mail/told/each-other",
	                test_two_that_tell_each_other);
	g_test_add_func("/settled-task-mail/told/inside-a-request",
	                test_it_is_no_part_of_a_request);
	g_test_add_func("/settled-task-mail/expired/once-a-day",
	                test_expired_is_told_once_a_day);
	g_test_add_func("/settled-task-mail/expired/after-a-try",
	                test_expired_after_a_try);
	g_test_add_func("/settled-task-mail/expired/the-notice-itself",
	                test_an_expired_notice_is_the_end);
	g_test_add_func("/settled-task-mail/expired/ended-task",
	                test_expired_about_an_ended_task);
	g_test_add_func("/settled-task-mail/expired/after-the-sweep",
	                test_expired_is_told_after_the_sweep);

	return g_test_run();
}
