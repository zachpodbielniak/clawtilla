/*
 * test-agent-lifecycle.c - What a rename, a removal and a stop may undo
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An agent's files, container and history are the parts of a fleet
 * nobody can write again, and the verbs that move or delete them did it
 * before the configuration that said so was on disk (VENTURE #998,
 * #1001, #1002).  clawt_config_save() answers when the save is queued;
 * one refused because the file was edited by hand is found out on the
 * writer, later.  Each case here makes such a refusal, or slows the step
 * under test, and looks at what is left.
 *
 * The slow steps are held for HELD_MS and the bound on them is that a
 * 20 ms tick went on firing, not how long anything took.
 */

#include <clawtilla.h>

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

#define HELD_MS   (600)
#define MIN_TICKS (8)

/* ── A computer that is slow to go ───────────────────────────────── */

#define TEST_TYPE_BOX (test_box_get_type())
G_DECLARE_FINAL_TYPE(TestBox, test_box, TEST, BOX, ClawtComputer)

struct _TestBox {
    ClawtComputer parent_instance;

    guint     hold_ms;       /* each verb sleeps this long */
    gint      starts;        /* atomic, as are the rest */
    gint      stops;
    gint      teardowns;
    gint      on_main;       /* stops and teardowns on the main thread */
    gint      in_verb;       /* verbs under way now */
    gint      overlaps;      /* ones begun while another was */
    GThread  *main_thread;
};

G_DEFINE_FINAL_TYPE(TestBox, test_box, CLAWT_TYPE_COMPUTER)

static void
box_hold(TestBox *self, gint *count, gboolean going_down)
{
    if (going_down && g_thread_self() == self->main_thread)
        g_atomic_int_inc(&self->on_main);
    if (g_atomic_int_add(&self->in_verb, 1) > 0)
        g_atomic_int_inc(&self->overlaps);
    if (self->hold_ms > 0)
        g_usleep((gulong)self->hold_ms * 1000);
    g_atomic_int_add(&self->in_verb, -1);
    g_atomic_int_inc(count);
}

static gboolean
box_provision(ClawtComputer *computer, GError **error)
{
    (void)computer;
    (void)error;
    return TRUE;
}

static gboolean
box_start(ClawtComputer *computer, GError **error)
{
    (void)error;
    box_hold(TEST_BOX(computer), &TEST_BOX(computer)->starts, FALSE);
    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_RUNNING, NULL);
    return TRUE;
}

static gboolean
box_stop(ClawtComputer *computer, GError **error)
{
    (void)error;
    box_hold(TEST_BOX(computer), &TEST_BOX(computer)->stops, TRUE);
    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_STOPPED, NULL);
    return TRUE;
}

static gboolean
box_teardown(ClawtComputer *computer, GError **error)
{
    (void)error;
    box_hold(TEST_BOX(computer), &TEST_BOX(computer)->teardowns, TRUE);
    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ABSENT, NULL);
    return TRUE;
}

static ClawtComputerType
box_get_type(ClawtComputer *computer)
{
    (void)computer;
    /* a machine of its own, and none of the container's refresh calls */
    return CLAWT_COMPUTER_VM;
}

static void
test_box_class_init(TestBoxClass *klass)
{
    ClawtComputerClass *computer_class = CLAWT_COMPUTER_CLASS(klass);

    computer_class->provision = box_provision;
    computer_class->start = box_start;
    computer_class->stop = box_stop;
    computer_class->teardown = box_teardown;
    computer_class->get_computer_type = box_get_type;
}

static void
test_box_init(TestBox *self)
{
    self->main_thread = g_thread_self();
}

/* ── The daemon ──────────────────────────────────────────────────── */

typedef struct {
    gchar        *dir;
    gchar        *config_path;
    GMainContext *context;
    ClawtDaemon  *daemon;
    ClawtClient  *client;
    GSource      *ticker;
    guint         ticks;
    const gchar  *pod;       /* a pod file's text, set before the setup */
    const gchar   *resuming;    /* must be on its way out once started */
    gboolean       no_modules;  /* podomation's are not where it looks */
} Fixture;

static gboolean
tick(gpointer data)
{
    ((Fixture *)data)->ticks++;
    return G_SOURCE_CONTINUE;
}

/* A daemon on the fixture's files, and a client of it. */
static void
fixture_up(Fixture *fixture)
{
    g_autofree gchar *socket = NULL;
    g_autoptr(GError) error = NULL;

    fixture->context = g_main_context_new();
    g_main_context_push_thread_default(fixture->context);
    fixture->daemon = clawt_daemon_new(fixture->config_path,
                                       fixture->context);
    g_assert_true(clawt_daemon_start(fixture->daemon, &error));
    g_assert_no_error(error);

    /* Before the loop runs, which is where a removal ends: asked over the
     * socket, a quick one was over first on a loaded machine. */
    if (fixture->resuming != NULL)
        g_assert_true(fixture->daemon->removing != NULL &&
                      g_hash_table_contains(fixture->daemon->removing,
                                            fixture->resuming));
    clawt_daemon_render_flush(fixture->daemon);
    clawt_store_writer_flush();

    socket = g_build_filename(fixture->dir, "daemon.sock", NULL);
    fixture->client = clawt_client_new(socket);
    g_assert_true(clawt_client_connect(fixture->client, &error));
    g_assert_no_error(error);

    fixture->ticker = g_timeout_source_new(20);
    g_source_set_callback(fixture->ticker, tick, fixture, NULL);
    g_source_attach(fixture->ticker, fixture->context);
}

static void
fixture_setup(Fixture *fixture, const gchar *agents)
{
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *modules = NULL;
    g_autofree gchar *binary = g_build_filename(CLAWT_TEST_FIXTURES,
                                                "fake-libreclaw", NULL);

    fixture->dir = g_dir_make_tmp("clawt-lifecycle-XXXXXX", NULL);
    g_assert_nonnull(fixture->dir);
    fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
                                            NULL);

    modules = fixture->no_modules
        ? g_strdup_printf("  pod_module_dir: \"%s/none\"\n", fixture->dir)
        : g_strdup("");

    yaml = g_strdup_printf(
        "daemon:\n"
        "  tailscale: false\n"
        "%s"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/daemon.sock\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "secrets:\n  dir: \"%s/secrets\"\n"
        "skills:\n  dir: \"%s/skills\"\n"
        "defaults:\n"
        "  workspace_root: \"%s/agents\"\n"
        "  exchange_dir: \"%s/exchange\"\n"
        "  libreclaw_binary: \"%s\"\n"
        "%s",
        modules, fixture->dir, fixture->dir, fixture->dir, fixture->dir,
        fixture->dir, fixture->dir, fixture->dir, binary, agents);
    g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1, NULL));

    if (fixture->pod != NULL) {
        g_autofree gchar *pods = g_build_filename(fixture->dir, "pods", NULL);
        g_autofree gchar *pod = g_build_filename(pods, "test.pod", NULL);

        g_assert_cmpint(g_mkdir(pods, 0700), ==, 0);
        g_assert_true(g_file_set_contents(pod, fixture->pod, -1, NULL));
    }

    fixture_up(fixture);
}

static void
fixture_down(Fixture *fixture)
{
    g_source_destroy(fixture->ticker);
    g_source_unref(fixture->ticker);
    g_clear_object(&fixture->client);
    clawt_daemon_stop(fixture->daemon);
    clawt_test_daemon_stopped();
    g_clear_object(&fixture->daemon);

    while (g_main_context_iteration(fixture->context, FALSE))
        ;
    g_main_context_pop_thread_default(fixture->context);
    g_main_context_unref(fixture->context);
}

static void
fixture_teardown(Fixture *fixture)
{
    fixture_down(fixture);
    clawt_test_remove_tree(fixture->dir);
    g_free(fixture->dir);
    g_free(fixture->config_path);
}

/* One request over the socket, begun and later waited for. */
typedef struct {
    gboolean  done;
    JsonNode *reply;
    GError   *error;
    guint     ticks;     /* fired between the two */
} Ask;

static void
on_answered(GObject *source, GAsyncResult *result, gpointer data)
{
    Ask *ask = data;

    ask->reply = clawt_client_request_finish(CLAWT_CLIENT(source), result,
                                             &ask->error);
    ask->done = TRUE;
}

static void
ask_begin(Fixture *fixture, Ask *ask, const gchar *kind, const gchar *json)
{
    g_autoptr(JsonNode) payload = json_from_string(json, NULL);

    g_assert_nonnull(payload);
    memset(ask, 0, sizeof *ask);
    ask->ticks = fixture->ticks;
    clawt_client_request_async(fixture->client, kind,
                               g_steal_pointer(&payload), NULL, on_answered,
                               ask);
}

static void
ask_wait(Fixture *fixture, Ask *ask)
{
    gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

    while (!ask->done) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture->context, TRUE);
    }
    ask->ticks = fixture->ticks - ask->ticks;
}

static void
ask_clear(Ask *ask)
{
    g_clear_pointer(&ask->reply, json_node_unref);
    g_clear_error(&ask->error);
}

static void
ask_ok(Fixture *fixture, const gchar *kind, const gchar *json)
{
    Ask ask;

    ask_begin(fixture, &ask, kind, json);
    ask_wait(fixture, &ask);
    g_assert_no_error(ask.error);
    ask_clear(&ask);
}

/* The refusal @kind meets, which must contain @what. */
static void
ask_refused(Fixture *fixture, const gchar *kind, const gchar *json,
            const gchar *what)
{
    Ask ask;

    ask_begin(fixture, &ask, kind, json);
    ask_wait(fixture, &ask);
    g_assert_nonnull(ask.error);
    g_test_message("%s: %s", kind, ask.error->message);
    g_assert_nonnull(strstr(ask.error->message, what));
    ask_clear(&ask);
}

/* The same in-process, where nobody can be answered later. */
static JsonNode *
handle(Fixture *fixture, const gchar *kind, const gchar *json)
{
    g_autoptr(JsonNode) frame = clawt_ipc_request_new(kind, "t1");

    clawt_ipc_frame_set_payload(frame, json_from_string(json, NULL));
    return clawt_daemon_handle_request(fixture->daemon, frame);
}

/* Somebody edits the file: the daemon's next save is refused. */
static void
edit_by_hand(Fixture *fixture)
{
    g_autofree gchar *text = NULL;
    g_autofree gchar *edited = NULL;

    g_assert_true(g_file_get_contents(fixture->config_path, &text, NULL,
                                      NULL));
    edited = g_strconcat(text, "# by hand\n", NULL);
    g_assert_true(g_file_set_contents(fixture->config_path, edited, -1,
                                      NULL));
}

static ClawtAgent *
agent_of(Fixture *fixture, const gchar *id)
{
    return clawt_agent_manager_get(clawt_daemon_get_agents(fixture->daemon),
                                   id);
}

static ClawtAgentConfig *
config_of(Fixture *fixture, const gchar *id)
{
    return clawt_config_get_agent(clawt_daemon_get_config(fixture->daemon),
                                  id);
}

/* @id gets a machine of its own that holds each verb for @hold_ms. */
static TestBox *
give_box(Fixture *fixture, const gchar *id, guint hold_ms)
{
    TestBox *box = g_object_new(TEST_TYPE_BOX, NULL);

    box->hold_ms = hold_ms;
    clawt_computer_set_state(CLAWT_COMPUTER(box),
                             CLAWT_COMPUTER_STATE_RUNNING, NULL);
    clawt_agent_set_computer(agent_of(fixture, id), CLAWT_COMPUTER(box));
    return box;
}

/* A file in @id's workspace, whose path is returned. */
static gchar *
put_file(Fixture *fixture, const gchar *id)
{
    g_autofree gchar *dir = g_build_filename(fixture->dir, "agents", id,
                                             NULL);
    gchar *path = g_build_filename(dir, "NOTES.org", NULL);

    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(path, "kept\n", -1, NULL));
    return path;
}

/* @text said by the operator to @id; the room's transcript is returned. */
static gchar *
say(Fixture *fixture, const gchar *id, const gchar *text)
{
    ClawtRoomManager *rooms = clawt_daemon_get_rooms(fixture->daemon);
    ClawtRoom *room = clawt_room_manager_get_direct(rooms, "user", id);
    g_autoptr(ClawtMessage) message = clawt_message_new(
        clawt_room_get_id(room), "user", text);

    clawt_room_append(room, message, NULL);
    clawt_transcript_index_add_queued(fixture->daemon->transcripts,
                                      clawt_room_get_id(room), message);
    clawt_store_writer_flush();
    return clawt_room_manager_get_transcript_path(rooms,
                                                  clawt_room_get_id(room));
}

static guint
recalled(Fixture *fixture, const gchar *word)
{
    g_autoptr(GPtrArray) hits = clawt_transcript_index_search(
        fixture->daemon->transcripts, word, NULL, NULL, 0, 10, NULL);

    return hits != NULL ? hits->len : 0;
}

static guint
sessions_of(Fixture *fixture, const gchar *id)
{
    g_autoptr(GPtrArray) rows = clawt_session_store_list(
        fixture->daemon->sessions, id, TRUE);

    return rows->len;
}

/* ── Removing ────────────────────────────────────────────────────── */

#define ONE_AGENT "agents:\n  - id: kudu\n  - id: oryx\n"

static void
assert_untouched(Fixture *fixture, TestBox *box, const gchar *file)
{
    clawt_store_writer_flush();
    g_assert_nonnull(config_of(fixture, "kudu"));
    g_assert_nonnull(agent_of(fixture, "kudu"));
    g_assert_true(g_file_test(file, G_FILE_TEST_IS_REGULAR));
    g_assert_cmpint(g_atomic_int_get(&box->teardowns), ==, 0);
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 0);
    /* the fake never links, so running is `starting` for as long as it is */
    g_assert_cmpint(clawt_agent_get_state(agent_of(fixture, "kudu")), ==,
                    CLAWT_AGENT_STATE_STARTING);
}

/*
 * The save that takes the agent out of the file is refused: the agent is
 * as it was -- running, its machine up, its files there -- and the next
 * try, the edit taken up, removes it.
 */
static void
test_a_refused_removal_destroys_nothing(void)
{
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *file = NULL;
    g_autofree gchar *record = NULL;
    const gchar *remove = "{\"agent\":\"kudu\",\"remove_files\":true,"
                          "\"remove_computer\":true}";

    fixture_setup(&fixture,
                  "agents:\n  - id: kudu\n    env:\n"
                  "      FAKE_LIBRECLAW_SLEEP: \"60\"\n"
                  "    runtime:\n      restart: never\n  - id: oryx\n");
    g_assert_true(clawt_daemon_start_agent(fixture.daemon, "kudu", &error));
    g_assert_no_error(error);
    box = give_box(&fixture, "kudu", 0);
    file = put_file(&fixture, "kudu");

    edit_by_hand(&fixture);
    ask_refused(&fixture, "agent.remove", remove, "changed on disk");
    assert_untouched(&fixture, box, file);
    record = g_build_filename(fixture.dir, "state", "teardowns", "kudu.yaml",
                              NULL);
    g_assert_false(g_file_test(record, G_FILE_TEST_EXISTS));

    /* and with nobody to answer later */
    edit_by_hand(&fixture);
    reply = handle(&fixture, "agent.remove", remove);
    g_assert_true(clawt_ipc_frame_is_error(reply));
    assert_untouched(&fixture, box, file);

    ask_ok(&fixture, "agent.remove", remove);
    g_assert_null(config_of(&fixture, "kudu"));
    g_assert_null(agent_of(&fixture, "kudu"));
    g_assert_cmpint(g_atomic_int_get(&box->teardowns), ==, 1);
    g_assert_false(g_file_test(file, G_FILE_TEST_EXISTS));

    /* one that was never there destroys nothing either, and says so */
    ask_refused(&fixture, "agent.remove", remove, "no such agent");

    fixture_teardown(&fixture);
}

/*
 * A machine slow to go does not hold the daemon, and the id is not free
 * until it has gone: a new agent of that name would be given the old
 * one's container, or lose its files to the old one's removal.
 */
static void
test_a_removal_keeps_the_loop(void)
{
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    Ask removal;

    fixture_setup(&fixture, ONE_AGENT);
    box = give_box(&fixture, "kudu", HELD_MS);

    ask_begin(&fixture, &removal, "agent.remove",
              "{\"agent\":\"kudu\",\"remove_computer\":true}");
    while (agent_of(&fixture, "kudu") != NULL)
        g_main_context_iteration(fixture.context, TRUE);

    ask_refused(&fixture, "agent.create",
                "{\"id\":\"kudu\",\"start\":false}", "still being removed");
    g_assert_cmpint(g_atomic_int_get(&box->teardowns), ==, 0);

    ask_wait(&fixture, &removal);
    g_assert_no_error(removal.error);
    g_assert_cmpuint(removal.ticks, >=, MIN_TICKS);
    g_assert_cmpint(g_atomic_int_get(&box->teardowns), ==, 1);
    g_assert_cmpint(g_atomic_int_get(&box->on_main), ==, 0);
    ask_clear(&removal);

    ask_ok(&fixture, "agent.create", "{\"id\":\"kudu\",\"start\":false}");
    fixture_teardown(&fixture);
}

/* A file with something in it, its directories made. */
static void
write_file(const gchar *path, const gchar *text)
{
    g_autofree gchar *dir = g_path_get_dirname(path);

    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/* Until no removal is under way. */
static void
wait_removed(Fixture *fixture)
{
    gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

    while (fixture->daemon->removing != NULL &&
           g_hash_table_size(fixture->daemon->removing) > 0) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture->context, TRUE);
    }
}

#define QEMU_AGENT                                                          \
    "agents:\n  - id: kudu\n    runtime:\n      autostart: false\n"         \
    "    computer:\n      type: vm\n      vm:\n        backend: qemu\n"      \
    "  - id: oryx\n    runtime:\n      autostart: false\n"

/*
 * A daemon that stopped between the agent leaving the file and its machine
 * and files going finishes the removal at its next start, from what was
 * written down first.  The stop is played by putting back what a removal
 * under way had on disk: a real one is over before a test can stop it.
 */
static void
test_a_cut_short_removal_is_finished(void)
{
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    g_autofree gchar *record = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *file = NULL;
    g_autofree gchar *theirs = NULL;
    g_autofree gchar *state = NULL;
    g_autofree gchar *disk = g_build_filename(
        g_get_user_data_dir(), "clawtilla", "vms", "kudu", "overlay.qcow2",
        NULL);
    GStatBuf status;
    Ask removal;

    fixture_setup(&fixture, QEMU_AGENT);
    box = give_box(&fixture, "kudu", HELD_MS);
    file = put_file(&fixture, "kudu");
    theirs = put_file(&fixture, "oryx");
    record = g_build_filename(fixture.dir, "state", "teardowns", "kudu.yaml",
                              NULL);
    state = g_build_filename(fixture.dir, "state", "agents", "kudu", "kept",
                             NULL);

    ask_begin(&fixture, &removal, "agent.remove",
              "{\"agent\":\"kudu\",\"remove_files\":true,"
              "\"remove_computer\":true}");
    while (agent_of(&fixture, "kudu") != NULL)
        g_main_context_iteration(fixture.context, TRUE);

    g_assert_true(g_file_get_contents(record, &text, NULL, NULL));
    g_assert_cmpint(g_stat(record, &status), ==, 0);
    g_assert_cmpint(status.st_mode & 0777, ==, 0600);

    /* and an unhindered one leaves no record */
    ask_wait(&fixture, &removal);
    g_assert_no_error(removal.error);
    ask_clear(&removal);
    g_assert_false(g_file_test(file, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(record, G_FILE_TEST_EXISTS));
    fixture_down(&fixture);

    write_file(record, text);
    write_file(file, "left\n");
    write_file(state, "left\n");
    write_file(disk, "left\n");
    fixture.resuming = "kudu";
    fixture_up(&fixture);
    wait_removed(&fixture);

    g_assert_false(g_file_test(disk, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(file, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(state, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(record, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(theirs, G_FILE_TEST_EXISTS));

    ask_ok(&fixture, "agent.create", "{\"id\":\"kudu\",\"start\":false}");
    fixture_teardown(&fixture);
}

/* A record of @id: its workspace, and a qemu machine when @machine. */
static gchar *
put_record(Fixture *fixture, const gchar *id, const gchar *workspace,
           gboolean machine)
{
    g_autofree gchar *name = g_strconcat(id, ".yaml", NULL);
    gchar *path = g_build_filename(fixture->dir, "state", "teardowns", name,
                                   NULL);
    g_autofree gchar *text = g_strdup_printf(
        "agent: %s\n%sfiles:\n  workspace: \"%s\"\n"
        "  state_dir: \"%s/state/agents/%s\"\n", id,
        machine ? "computer:\n  computer.type: vm\n"
                  "  computer.vm.backend: qemu\n" : "",
        workspace, fixture->dir, id);

    write_file(path, text);
    return path;
}

/*
 * What a record may not do: take what an agent has now, reach outside the
 * roots, or destroy a machine that did not say it was gone.
 */
static void
test_a_removal_is_not_finished_on_a_guess(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GSocketListener) qmp = g_socket_listener_new();
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *sockets = g_build_filename(g_get_user_runtime_dir(),
                                                 "clawtilla", "vm", NULL);
    g_autofree gchar *socket = g_build_filename(sockets, "clawt-busy", NULL);
    g_autofree gchar *disk = g_build_filename(
        g_get_user_data_dir(), "clawtilla", "vms", "busy", "overlay.qcow2",
        NULL);
    g_autofree gchar *busy_file = NULL;
    g_autofree gchar *oryx_file = NULL;
    g_autofree gchar *outside_file = NULL;
    g_autofree gchar *oryx_dir = NULL;
    g_autofree gchar *outside_dir = NULL;
    g_autofree gchar *busy_dir = NULL;
    g_autofree gchar *oryx = NULL;
    g_autofree gchar *outside = NULL;
    g_autofree gchar *taken = NULL;
    g_autofree gchar *busy = NULL;
    g_autofree gchar *junk = NULL;
    g_autofree gchar *left = NULL;
    g_autofree gchar *lent = NULL;
    g_autofree gchar *lent_file = NULL;
    g_autofree gchar *lent_dir = NULL;
    g_autofree gchar *lent_disk = g_build_filename(
        g_get_user_data_dir(), "clawtilla", "vms", "lent", "overlay.qcow2",
        NULL);

    /* a machine nobody is on has the name the removed agent's had */
    fixture_setup(&fixture, QEMU_AGENT
                  "computers:\n  - id: bench\n    type: vm\n    vm:\n"
                  "      backend: qemu\n      domain: clawt-lent\n");
    fixture_down(&fixture);

    oryx_file = put_file(&fixture, "oryx");
    busy_file = put_file(&fixture, "busy");
    outside_file = g_build_filename(fixture.dir, "elsewhere", "mine", NULL);
    write_file(outside_file, "mine\n");
    write_file(disk, "in use\n");
    oryx_dir = g_path_get_dirname(oryx_file);
    busy_dir = g_path_get_dirname(busy_file);
    outside_dir = g_path_get_dirname(outside_file);

    oryx = put_record(&fixture, "oryx", oryx_dir, FALSE);
    outside = put_record(&fixture, "outside", outside_dir, FALSE);
    taken = put_record(&fixture, "taken", oryx_dir, FALSE);
    busy = put_record(&fixture, "busy", busy_dir, TRUE);
    lent_file = put_file(&fixture, "lent");
    lent_dir = g_path_get_dirname(lent_file);
    write_file(lent_disk, "mine\n");
    lent = put_record(&fixture, "lent", lent_dir, TRUE);
    junk = g_build_filename(fixture.dir, "state", "teardowns", "junk.yaml",
                            NULL);
    write_file(junk, "agent: kudu\nfiles: {}\n");

    /* something answers for busy's guest, so its disk is in use */
    g_assert_cmpint(g_mkdir_with_parents(sockets, 0700), ==, 0);
    address = g_unix_socket_address_new(socket);
    g_assert_true(g_socket_listener_add_address(
        qmp, address, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, NULL,
        NULL, &error));
    g_assert_no_error(error);

    fixture_up(&fixture);
    wait_removed(&fixture);

    /* the agent that has the id, and the one that has the directory */
    g_assert_true(g_file_test(oryx_file, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(oryx, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(taken, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(lent, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(lent_disk, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(lent_file, G_FILE_TEST_EXISTS));

    /* outside the roots, reported once; unreadable, left where it is */
    g_assert_true(g_file_test(outside_file, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(outside, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(junk, G_FILE_TEST_EXISTS));

    /* the files went, the machine is still on the record */
    g_assert_true(g_file_test(disk, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(busy_file, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_get_contents(busy, &left, NULL, NULL));
    g_assert_nonnull(strstr(left, "computer.vm.backend"));
    g_assert_null(strstr(left, "workspace"));
    fixture_down(&fixture);

    /* and goes at the start after the guest has */
    g_socket_listener_close(qmp);
    fixture_up(&fixture);
    wait_removed(&fixture);
    g_assert_false(g_file_test(disk, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(busy, G_FILE_TEST_EXISTS));

    fixture_teardown(&fixture);
}

/*
 * A machine nobody could be asked about, podomation's module being
 * missing, stays on the record through the removal and the next start.
 */
static void
test_an_unasked_machine_stays_on_the_record(void)
{
    static const gchar *const types[] = { "container", "distrobox" };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(types); i++) {
        Fixture fixture = { 0 };
        g_autofree gchar *agents = g_strdup_printf(
            "agents:\n  - id: kudu\n    runtime:\n      autostart: false\n"
            "    computer:\n      type: %s\n      %s:\n"
            "        image: fedora:latest\n  - id: oryx\n", types[i],
            types[i]);
        g_autofree gchar *record = NULL;
        g_autofree gchar *file = NULL;
        guint n;

        g_test_message("%s", types[i]);
        fixture.no_modules = TRUE;
        fixture_setup(&fixture, agents);
        file = put_file(&fixture, "kudu");
        record = g_build_filename(fixture.dir, "state", "teardowns",
                                  "kudu.yaml", NULL);
        ask_ok(&fixture, "agent.remove",
               "{\"agent\":\"kudu\",\"remove_files\":true,"
               "\"remove_computer\":true}");

        for (n = 0; n < 2; n++) {
            g_autofree gchar *left = NULL;

            g_assert_false(g_file_test(file, G_FILE_TEST_EXISTS));
            g_assert_true(g_file_get_contents(record, &left, NULL, NULL));
            g_assert_nonnull(strstr(left, types[i]));
            g_assert_null(strstr(left, "workspace"));
            if (n == 1)
                break;

            fixture_down(&fixture);
            fixture.resuming = "kudu";
            fixture_up(&fixture);
            wait_removed(&fixture);
        }

        fixture_teardown(&fixture);
    }
}

/*
 * Its conversations go with its files: the direct room both ways round,
 * from disk, from memory and from what recall searches -- and nobody
 * else's do.
 */
static void
test_a_removed_agent_is_forgotten(void)
{
    Fixture fixture = { 0 };
    ClawtRoomManager *rooms;
    g_autofree gchar *mine = NULL;
    g_autofree gchar *theirs = NULL;
    g_autofree gchar *room_id = NULL;
    g_autoptr(GPtrArray) history = NULL;

    /* `zebra` sorts after `user`, `kudu` before it */
    fixture_setup(&fixture, "agents:\n  - id: zebra\n  - id: kudu\n");
    rooms = clawt_daemon_get_rooms(fixture.daemon);
    mine = say(&fixture, "zebra", "the aubergine plan");
    theirs = say(&fixture, "kudu", "the marmalade plan");
    room_id = clawt_room_manager_direct_id("user", "zebra");
    ask_ok(&fixture, "session.new", "{\"agent\":\"zebra\"}");
    ask_ok(&fixture, "session.new", "{\"agent\":\"kudu\"}");
    g_assert_cmpuint(recalled(&fixture, "aubergine"), ==, 1);

    ask_ok(&fixture, "agent.remove",
           "{\"agent\":\"zebra\",\"remove_files\":true}");

    g_assert_false(g_file_test(mine, G_FILE_TEST_EXISTS));
    g_assert_null(clawt_room_manager_get(rooms, room_id));
    g_assert_cmpuint(recalled(&fixture, "aubergine"), ==, 0);

    ask_ok(&fixture, "agent.create", "{\"id\":\"zebra\",\"start\":false}");
    history = clawt_room_get_history(
        clawt_room_manager_get_direct(rooms, "user", "zebra"), 0);
    g_assert_cmpuint(history->len, ==, 0);
    g_assert_cmpuint(sessions_of(&fixture, "zebra"), ==, 0);
    g_assert_cmpuint(sessions_of(&fixture, "kudu"), ==, 1);

    g_assert_true(g_file_test(theirs, G_FILE_TEST_EXISTS));
    g_assert_cmpuint(recalled(&fixture, "marmalade"), ==, 1);

    fixture_teardown(&fixture);
}

/* A named session that is deleted is not recalled either. */
static void
test_a_deleted_session_is_forgotten(void)
{
    Fixture fixture = { 0 };
    Ask made;
    JsonObject *session;
    ClawtRoom *room;
    g_autoptr(ClawtMessage) message = NULL;
    g_autofree gchar *json = NULL;

    fixture_setup(&fixture, ONE_AGENT);
    ask_begin(&fixture, &made, "session.new", "{\"agent\":\"kudu\"}");
    ask_wait(&fixture, &made);
    g_assert_no_error(made.error);
    session = json_node_get_object(made.reply);

    room = clawt_room_manager_get(
        clawt_daemon_get_rooms(fixture.daemon),
        json_object_get_string_member(session, "room"));
    g_assert_nonnull(room);
    message = clawt_message_new(clawt_room_get_id(room), "user",
                                "the aubergine plan");
    clawt_transcript_index_add_queued(fixture.daemon->transcripts,
                                      clawt_room_get_id(room), message);
    g_free(say(&fixture, "kudu", "the marmalade plan"));
    g_assert_cmpuint(recalled(&fixture, "aubergine"), ==, 1);

    json = g_strdup_printf("{\"agent\":\"kudu\",\"sid\":\"%s\","
                           "\"confirm\":true}",
                           json_object_get_string_member(session, "sid"));
    ask_ok(&fixture, "session.delete", json);
    clawt_store_writer_flush();
    g_assert_cmpuint(recalled(&fixture, "aubergine"), ==, 0);
    g_assert_cmpuint(recalled(&fixture, "marmalade"), ==, 1);

    ask_clear(&made);
    fixture_teardown(&fixture);
}

/* Which conversations are an agent's own, by their ids. */
static void
test_whose_conversation(void)
{
    static const struct {
        const gchar *room;
        gboolean     kudus;
    } rooms[] = {
        { "dm:kudu:user", TRUE },
        { "dm:aardvark:kudu", TRUE },
        { "dm:grok:helper:kudu", TRUE },
        { "dm:kudu:grok:helper", TRUE },
        { "session:kudu:s-1", TRUE },
        { "inbox:kudu:mail", TRUE },
        { "fed:home:kudu:oryx", TRUE },
        { "dm:kudu-2:user", FALSE },
        { "dm:oryx:user", FALSE },
        { "dm:aardvark:grok:kudu", FALSE },
        { "fed:kudu:oryx:zebra", FALSE },
        { "fed:home:oryx:kudu", FALSE },
        { "fedroom:kudu:ops", FALSE },
        { "routine:kudu", FALSE },
        { "kudu", FALSE },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(rooms); i++) {
        g_test_message("%s", rooms[i].room);
        g_assert_cmpint(clawt_room_id_is_of_agent(rooms[i].room, "kudu"), ==,
                        rooms[i].kudus);
    }
    g_assert_false(clawt_room_id_is_of_agent(NULL, "kudu"));
}

/* ── Forgetting what is left on disk ─────────────────────────────── */

static void
test_forget_names_one_directory(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *file = NULL;
    g_autofree gchar *stray = NULL;
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    static const gchar *const bad[] = { "", ".", "..", "a/b" };
    guint i;

    fixture_setup(&fixture, ONE_AGENT);
    file = put_file(&fixture, "kudu");
    stray = g_build_filename(fixture.dir, "agents", "stray", NULL);
    first = g_strconcat(stray, ".discarded", NULL);
    second = g_strconcat(stray, ".2.discarded", NULL);

    for (i = 0; i < G_N_ELEMENTS(bad); i++) {
        g_autofree gchar *json = g_strdup_printf("{\"id\":\"%s\"}", bad[i]);

        ask_refused(&fixture, "agent.forget", json, "not a plain agent id");
        g_assert_true(g_file_test(file, G_FILE_TEST_IS_REGULAR));
    }

    ask_refused(&fixture, "agent.forget", "{\"id\":\"stray\"}",
                "nothing on disk");

    /* Put aside, and again when an agent of that name left another. */
    g_free(put_file(&fixture, "stray"));
    ask_ok(&fixture, "agent.forget", "{\"id\":\"stray\"}");
    g_assert_false(g_file_test(stray, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(first, G_FILE_TEST_IS_DIR));

    g_free(put_file(&fixture, "stray"));
    ask_ok(&fixture, "agent.forget", "{\"id\":\"stray\"}");
    g_assert_false(g_file_test(stray, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(second, G_FILE_TEST_IS_DIR));

    fixture_teardown(&fixture);
}

/* ── Renaming ────────────────────────────────────────────────────── */

/*
 * A podman that keeps one container's name in a file, so what it is
 * called at the end can be asked.  With @hold_commit a commit says it has
 * begun (`committing`) and waits for `go`; one nobody lets go writes
 * `gave-up` after ten seconds rather than hang the test.
 */
static gchar *
fake_podman(Fixture *fixture, gboolean hold_commit)
{
    g_autofree gchar *script = g_build_filename(fixture->dir, "podman", NULL);
    g_autofree gchar *name = g_build_filename(fixture->dir, "box-name", NULL);
    g_autofree gchar *commit = hold_commit
        ? g_strdup_printf("cd '%s' && : > committing; i=0; "
                          "while [ ! -e go ]; do sleep 0.05; i=$((i+1)); "
                          "[ $i -lt 200 ] || { : > gave-up; break; }; done",
                          fixture->dir)
        : g_strdup(":");
    g_autofree gchar *text = g_strdup_printf(
        "#!/bin/sh\n"
        "case \"$1\" in --url|--connection) shift 2;; esac\n"
        "case \"$1\" in\n"
        "ps) n=$(cat '%s'); [ \"$4\" = \"name=^$(echo \"$n\" |"
        " sed 's/[.-]/\\\\&/g')\\$\" ] || [ \"$4\" = \"name=^$n\\$\" ]"
        " && echo \"$n\";;\n"
        "commit) %s;;\n"
        "rename) printf '%%s' \"$3\" > '%s';;\n"
        "esac\n"
        "exit 0\n", name, commit, name);

    g_assert_true(g_file_set_contents(name, "clawt-kudu", -1, NULL));
    g_assert_true(g_file_set_contents(script, text, -1, NULL));
    g_assert_cmpint(g_chmod(script, 0755), ==, 0);
    clawt_daemon_rename_set_podman(script);
    return g_steal_pointer(&name);
}

static void
assert_not_renamed(Fixture *fixture, const gchar *file,
                   const gchar *transcript, const gchar *box_name)
{
    g_autofree gchar *said = NULL;
    g_autofree gchar *name = NULL;
    g_autofree gchar *moved = g_build_filename(fixture->dir, "agents",
                                               "zebra", NULL);
    g_autofree gchar *room_id = clawt_room_manager_direct_id("user", "kudu");

    clawt_store_writer_flush();
    g_assert_nonnull(config_of(fixture, "kudu"));
    g_assert_nonnull(agent_of(fixture, "kudu"));
    g_assert_null(config_of(fixture, "zebra"));
    g_assert_null(agent_of(fixture, "zebra"));
    g_assert_true(g_file_test(file, G_FILE_TEST_IS_REGULAR));
    g_assert_false(g_file_test(moved, G_FILE_TEST_EXISTS));

    g_assert_nonnull(clawt_room_manager_get(
        clawt_daemon_get_rooms(fixture->daemon), room_id));
    g_assert_true(g_file_get_contents(transcript, &said, NULL, NULL));
    g_assert_nonnull(strstr(said, "the aubergine plan"));

    g_assert_true(g_file_get_contents(box_name, &name, NULL, NULL));
    g_assert_cmpstr(name, ==, "clawt-kudu");
}

#define BOXED_AGENT \
    "agents:\n  - id: kudu\n    computer:\n      type: container\n" \
    "      container:\n        image: fedora:latest\n"

/*
 * The save of the new id is refused after the files have moved: the
 * answer is the refusal, not a success, and the workspace, the only copy
 * of the conversation and the container are all back.
 */
static void
test_a_refused_rename_is_undone(void)
{
    Fixture fixture = { 0 };
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *file = NULL;
    g_autofree gchar *transcript = NULL;
    g_autofree gchar *box_name = NULL;
    const gchar *rename = "{\"from\":\"kudu\",\"to\":\"zebra\"}";

    fixture_setup(&fixture, BOXED_AGENT);
    box_name = fake_podman(&fixture, FALSE);
    file = put_file(&fixture, "kudu");
    transcript = say(&fixture, "kudu", "the aubergine plan");

    edit_by_hand(&fixture);
    ask_refused(&fixture, "agent.rename", rename, "changed on disk");
    assert_not_renamed(&fixture, file, transcript, box_name);

    edit_by_hand(&fixture);
    reply = handle(&fixture, "agent.rename", rename);
    g_assert_true(clawt_ipc_frame_is_error(reply));
    assert_not_renamed(&fixture, file, transcript, box_name);

    /* the edit taken up, it goes through */
    ask_ok(&fixture, "agent.rename", rename);
    g_assert_null(config_of(&fixture, "kudu"));
    g_assert_nonnull(agent_of(&fixture, "zebra"));
    g_assert_false(g_file_test(file, G_FILE_TEST_EXISTS));
    clawt_store_writer_flush();
    g_assert_false(g_file_test(transcript, G_FILE_TEST_EXISTS));

    clawt_daemon_rename_set_podman(NULL);
    fixture_teardown(&fixture);
}

static void
note_written(gpointer data)
{
    g_atomic_int_set((gint *)data, 1);
}

/*
 * A commit in progress holds neither the loop nor the thread every store
 * is written on, and what is said meanwhile goes with the agent.
 */
static void
test_a_rename_leaves_the_writer_free(void)
{
    Fixture fixture = { 0 };
    Ask renaming;
    ClawtRoomManager *rooms;
    g_autofree gchar *transcript = NULL;
    g_autofree gchar *box_name = NULL;
    g_autofree gchar *new_path = NULL;
    g_autofree gchar *new_room = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *committing = NULL;
    g_autofree gchar *go = NULL;
    g_autofree gchar *gave_up = NULL;
    gint written = 0;
    gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

    fixture_setup(&fixture, BOXED_AGENT);
    rooms = clawt_daemon_get_rooms(fixture.daemon);
    box_name = fake_podman(&fixture, TRUE);

    ask_begin(&fixture, &renaming, "agent.rename",
              "{\"from\":\"kudu\",\"to\":\"zebra\"}");

    committing = g_build_filename(fixture.dir, "committing", NULL);
    go = g_build_filename(fixture.dir, "go", NULL);
    gave_up = g_build_filename(fixture.dir, "gave-up", NULL);
    while (!g_file_test(committing, G_FILE_TEST_EXISTS)) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, TRUE);
    }

    ask_refused(&fixture, "agent.create",
                "{\"id\":\"zebra\",\"start\":false}", "being renamed");

    transcript = say(&fixture, "kudu", "the aubergine plan");
    clawt_store_writer_push(note_written, &written, NULL);
    clawt_store_writer_flush();
    g_assert_cmpint(g_atomic_int_get(&written), ==, 1);
    /* written during the commit, not once it was over */
    g_assert_false(g_file_test(gave_up, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_set_contents(go, "", -1, NULL));

    ask_wait(&fixture, &renaming);
    g_assert_no_error(renaming.error);
    ask_clear(&renaming);
    clawt_store_writer_flush();

    new_room = clawt_room_manager_direct_id("user", "zebra");
    new_path = clawt_room_manager_get_transcript_path(rooms, new_room);
    g_assert_true(g_file_get_contents(new_path, &text, NULL, NULL));
    g_assert_nonnull(strstr(text, "the aubergine plan"));
    g_assert_false(g_file_test(transcript, G_FILE_TEST_EXISTS));

    clawt_daemon_rename_set_podman(NULL);
    fixture_teardown(&fixture);
}

static void
hold_writer(gpointer data)
{
    (void)data;
    g_usleep(HELD_MS * 1000);
}

/*
 * What recall searches moves with the conversation, so the next agent
 * given the old id, and purged, does not take it along.  And a room that
 * began while the files were waiting to move goes too.
 */
static void
test_a_rename_takes_what_was_said(void)
{
    Fixture fixture = { 0 };
    ClawtRoomManager *rooms;
    ClawtRoom *room;
    Ask renaming;
    g_autoptr(ClawtMessage) message = NULL;
    g_autoptr(GPtrArray) hits = NULL;
    g_autofree gchar *room_id = clawt_room_manager_direct_id("user", "zebra");
    g_autofree gchar *late = NULL;
    g_autofree gchar *late_from = NULL;
    g_autofree gchar *late_to = NULL;
    g_autofree gchar *text = NULL;
    const gchar *mine[] = { NULL, NULL };
    gint64 until;

    fixture_setup(&fixture, ONE_AGENT);
    rooms = clawt_daemon_get_rooms(fixture.daemon);
    g_free(say(&fixture, "kudu", "the aubergine plan"));

    clawt_store_writer_push(hold_writer, NULL, NULL);
    ask_begin(&fixture, &renaming, "agent.rename",
              "{\"from\":\"kudu\",\"to\":\"zebra\"}");
    until = g_get_monotonic_time() + HELD_MS * 1000 / 2;
    while (g_get_monotonic_time() < until)
        g_main_context_iteration(fixture.context, TRUE);
    g_assert_false(renaming.done);

    room = clawt_room_manager_get_direct(rooms, "oryx", "kudu");
    late_from = clawt_room_manager_get_transcript_path(
        rooms, clawt_room_get_id(room));
    message = clawt_message_new(clawt_room_get_id(room), "kudu",
                                "the marmalade plan");
    clawt_room_append(room, message, NULL);

    ask_wait(&fixture, &renaming);
    g_assert_no_error(renaming.error);
    ask_clear(&renaming);
    clawt_store_writer_flush();

    late = clawt_room_manager_direct_id("oryx", "zebra");
    late_to = clawt_room_manager_get_transcript_path(rooms, late);
    g_assert_false(g_file_test(late_from, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_get_contents(late_to, &text, NULL, NULL));
    g_assert_nonnull(strstr(text, "the marmalade plan"));

    ask_ok(&fixture, "agent.create", "{\"id\":\"kudu\",\"start\":false}");
    ask_ok(&fixture, "agent.remove",
           "{\"agent\":\"kudu\",\"remove_files\":true}");

    mine[0] = room_id;
    hits = clawt_transcript_index_search(fixture.daemon->transcripts,
                                         "aubergine", mine, NULL, 0, 10,
                                         NULL);
    g_assert_cmpuint(hits->len, ==, 1);

    fixture_teardown(&fixture);
}

/* An agent on hold is on hold under its new id, across a restart too. */
static void
test_a_rename_keeps_the_hold(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *held = NULL;
    g_autofree gchar *state = NULL;

    fixture_setup(&fixture, ONE_AGENT);
    ask_ok(&fixture, "control.pause", "{\"agent\":\"kudu\"}");
    g_assert_true(clawt_hold_covers(fixture.daemon->hold, "kudu"));

    ask_ok(&fixture, "agent.rename", "{\"from\":\"kudu\",\"to\":\"zebra\"}");
    g_assert_true(clawt_hold_covers(fixture.daemon->hold, "zebra"));
    g_assert_false(clawt_hold_covers(fixture.daemon->hold, "kudu"));

    clawt_store_writer_flush();
    state = g_build_filename(fixture.dir, "state", "hold.yaml", NULL);
    g_assert_true(g_file_get_contents(state, &held, NULL, NULL));
    g_assert_nonnull(strstr(held, "zebra"));
    g_assert_null(strstr(held, "kudu"));

    fixture_teardown(&fixture);
}

/* A handoff in @store as `from>to owner@room`, or "gone". */
static gchar *
handoff_line(ClawtHandoffStore *store, const gchar *id)
{
    g_autoptr(ClawtHandoff) handoff = clawt_handoff_store_get(store, id);

    if (handoff == NULL)
        return g_strdup("gone");

    return g_strdup_printf("%s>%s %s@%s",
                           clawt_handoff_get_from_agent(handoff),
                           clawt_handoff_get_to_agent(handoff),
                           clawt_handoff_get_owner(handoff),
                           clawt_handoff_get_room(handoff));
}

/*
 * A handoff still waiting names the agent by its new id, whichever side
 * it was on, and so does a receipt; one between two others is untouched.
 * On disk, not only in the running daemon (VENTURE #1014).
 */
static void
test_a_rename_moves_its_handoffs(void)
{
    static const struct {
        const gchar *from;
        const gchar *to;
        const gchar *room;
        gboolean     settled;
        const gchar *after;
    } rows[] = {
        { "kudu", "oryx", "dm:kudu:oryx", FALSE,
          "zebra>oryx zebra@dm:oryx:zebra" },
        { "oryx", "kudu", "ops", FALSE, "oryx>zebra oryx@ops" },
        { "oryx", "kudu", "dm:kudu:oryx", TRUE,
          "oryx>zebra oryx@dm:oryx:zebra" },
        { "oryx", "eland", "dm:eland:oryx", FALSE,
          "oryx>eland oryx@dm:eland:oryx" },
    };
    Fixture fixture = { 0 };
    g_autoptr(ClawtHandoffStore) reopened = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = NULL;
    gchar *ids[G_N_ELEMENTS(rows)];
    guint i;

    fixture_setup(&fixture, ONE_AGENT);

    for (i = 0; i < G_N_ELEMENTS(rows); i++) {
        g_autoptr(ClawtHandoff) handoff = clawt_handoff_new(
            "task-1", rows[i].from, rows[i].to, "it is yours");

        clawt_handoff_set_owner(handoff, rows[i].from);
        clawt_handoff_set_room(handoff, rows[i].room);
        g_assert_true(clawt_handoff_store_queue(fixture.daemon->handoffs,
                                                handoff, &error));
        g_assert_no_error(error);

        if (rows[i].settled) {
            clawt_handoff_set_state(handoff, CLAWT_HANDOFF_DONE);
            clawt_handoff_set_settled_at(handoff, 1000);
            g_assert_true(clawt_handoff_store_update(
                fixture.daemon->handoffs, handoff, &error));
            g_assert_no_error(error);
        }
        ids[i] = g_strdup(clawt_handoff_get_id(handoff));
    }

    ask_ok(&fixture, "agent.rename", "{\"from\":\"kudu\",\"to\":\"zebra\"}");

    path = g_build_filename(fixture.dir, "state", "handoffs.db", NULL);
    reopened = clawt_handoff_store_new(path, &error);
    g_assert_no_error(error);

    for (i = 0; i < G_N_ELEMENTS(rows); i++) {
        g_autofree gchar *live = handoff_line(fixture.daemon->handoffs,
                                              ids[i]);
        g_autofree gchar *kept = handoff_line(reopened, ids[i]);

        g_assert_cmpstr(live, ==, rows[i].after);
        g_assert_cmpstr(kept, ==, rows[i].after);
        g_free(ids[i]);
    }

    g_clear_object(&reopened);
    fixture_teardown(&fixture);
}

/*
 * A question kept under the old id: the inbox showed an agent that was
 * gone, and answering it reached nobody (VENTURE #1014).
 */
static void
test_a_rename_moves_its_decisions(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtDecision) asked = clawt_decision_new("d-asked", "kudu",
                                                        "Which host?");
    g_autoptr(ClawtDecision) other = clawt_decision_new("d-other", "oryx",
                                                        "Which port?");
    g_autoptr(ClawtDecision) moved = NULL;
    g_autoptr(ClawtDecision) left = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *one = NULL;
    g_autofree gchar *two = NULL;

    fixture_setup(&fixture, ONE_AGENT);
    clawt_decision_set_room(asked, "dm:kudu:oryx");
    clawt_decision_set_room(other, "ops");
    one = clawt_decision_store_post(fixture.daemon->decisions, asked, &error);
    g_assert_no_error(error);
    two = clawt_decision_store_post(fixture.daemon->decisions, other, &error);
    g_assert_no_error(error);

    ask_ok(&fixture, "agent.rename", "{\"from\":\"kudu\",\"to\":\"zebra\"}");

    moved = clawt_decision_store_get(fixture.daemon->decisions, one);
    left = clawt_decision_store_get(fixture.daemon->decisions, two);
    g_assert_cmpstr(clawt_decision_get_agent(moved), ==, "zebra");
    g_assert_cmpstr(clawt_decision_get_room(moved), ==, "dm:oryx:zebra");
    g_assert_cmpstr(clawt_decision_get_agent(left), ==, "oryx");
    g_assert_cmpstr(clawt_decision_get_room(left), ==, "ops");

    fixture_teardown(&fixture);
}

/* ── Stopping ────────────────────────────────────────────────────── */

typedef struct {
    gboolean  called;
    gchar    *error;
} Started;

static void
on_started(ClawtDaemon *self, const gchar *agent_id, const GError *error,
           gpointer data)
{
    Started *started = data;

    (void)self;
    (void)agent_id;
    started->called = TRUE;
    started->error = error != NULL ? g_strdup(error->message) : NULL;
}

/*
 * A stop that comes while the start is still on its way -- its machine
 * coming up -- is a stop: the agent does not come up behind it, and the
 * machine goes down again.  The state says stopped the whole time.
 */
static void
test_a_stop_reaches_a_start_on_its_way(void)
{
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    g_autoptr(GError) error = NULL;
    Started started = { 0 };
    Ask stop;
    gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

    fixture_setup(&fixture,
                  "agents:\n  - id: kudu\n    env:\n"
                  "      FAKE_LIBRECLAW_SLEEP: \"60\"\n"
                  "    runtime:\n      restart: never\n");
    box = give_box(&fixture, "kudu", HELD_MS);
    clawt_computer_set_state(CLAWT_COMPUTER(box),
                             CLAWT_COMPUTER_STATE_STOPPED, NULL);

    clawt_daemon_start_agent_then(fixture.daemon, "kudu", on_started,
                                  &started, NULL);
    g_assert_cmpint(clawt_agent_get_state(agent_of(&fixture, "kudu")), ==,
                    CLAWT_AGENT_STATE_STOPPED);

    ask_begin(&fixture, &stop, "agent.stop", "{\"agent\":\"kudu\"}");
    ask_wait(&fixture, &stop);
    g_assert_no_error(stop.error);
    g_assert_true(json_object_get_boolean_member(
        json_node_get_object(stop.reply), "stopped"));
    ask_clear(&stop);

    while (!started.called) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, TRUE);
    }
    g_assert_nonnull(started.error);
    g_assert_nonnull(strstr(started.error, "stopped before it had started"));

    while (clawt_computer_get_state(CLAWT_COMPUTER(box)) !=
           CLAWT_COMPUTER_STATE_STOPPED) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, TRUE);
    }
    g_assert_cmpint(clawt_agent_get_state(agent_of(&fixture, "kudu")), ==,
                    CLAWT_AGENT_STATE_STOPPED);
    g_assert_cmpint(g_atomic_int_get(&box->on_main), ==, 0);
    g_clear_pointer(&started.error, g_free);

    /* and the next start is nobody's to stop */
    box->hold_ms = 0;
    g_assert_true(clawt_daemon_start_agent(fixture.daemon, "kudu", &error));
    g_assert_no_error(error);

    fixture_teardown(&fixture);
}

#define SLOW_AGENT \
    "agents:\n  - id: kudu\n    env:\n" \
    "      FAKE_LIBRECLAW_SLEEP: \"60\"\n" \
    "    runtime:\n      restart: never\n"

static void
wait_for_state(Fixture *fixture, const gchar *id, ClawtAgentState state)
{
    gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

    while (clawt_agent_get_state(agent_of(fixture, id)) != state) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture->context, TRUE);
    }
}

/*
 * A restart that comes while a start is binding the agent's own socket:
 * the second start leaves the socket to the first, which is stopped --
 * and serves it all the same, or the agent comes up with none.
 */
static void
test_a_restart_keeps_the_socket(void)
{
    Fixture fixture = { 0 };
    Started started = { 0 };
    g_autofree gchar *path = NULL;

    fixture_setup(&fixture, SLOW_AGENT);
    clawt_daemon_start_agent_then(fixture.daemon, "kudu", on_started,
                                  &started, NULL);
    clawt_daemon_stop_agent(fixture.daemon, "kudu", TRUE);
    clawt_daemon_start_agent_then(fixture.daemon, "kudu", NULL, NULL, NULL);

    wait_for_state(&fixture, "kudu", CLAWT_AGENT_STATE_STARTING);
    g_assert_true(started.called);
    g_assert_nonnull(started.error);

    path = clawt_config_agent_socket_path(
        clawt_daemon_get_config(fixture.daemon), "kudu");
    g_assert_true(clawt_ipc_server_has_agent_socket(
        fixture.daemon->ipc_server, "kudu", path));
    g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));

    g_free(started.error);
    fixture_teardown(&fixture);
}

/*
 * An agent says `stopped` while its machine is still going down and while
 * a start of it is on its way: what takes its machine or its files away
 * is refused in both.
 */
static void
test_an_unsettled_agent_is_left_alone(void)
{
    static const gchar *const rename =
        "{\"from\":\"kudu\",\"to\":\"zebra\"}";
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    g_autoptr(GError) error = NULL;
    Started started = { 0 };
    Ask stop;

    fixture_setup(&fixture, SLOW_AGENT);
    box = give_box(&fixture, "kudu", 0);
    g_assert_true(clawt_daemon_start_agent(fixture.daemon, "kudu", &error));
    g_assert_no_error(error);

    box->hold_ms = 2 * HELD_MS;
    ask_begin(&fixture, &stop, "agent.stop", "{\"agent\":\"kudu\"}");
    wait_for_state(&fixture, "kudu", CLAWT_AGENT_STATE_STOPPED);
    ask_refused(&fixture, "agent.rename", rename, "still stopping");
    ask_refused(&fixture, "computer.rebuild", "{\"agent\":\"kudu\"}",
                "still stopping");
    g_assert_false(stop.done);
    ask_wait(&fixture, &stop);
    g_assert_no_error(stop.error);
    ask_clear(&stop);

    clawt_daemon_start_agent_then(fixture.daemon, "kudu", on_started,
                                  &started, NULL);
    ask_refused(&fixture, "agent.rename", rename, "on its way up");
    ask_refused(&fixture, "computer.rebuild", "{\"agent\":\"kudu\"}",
                "on its way up");
    g_assert_false(started.called);

    /* and a reset ends the start rather than clear sessions under it */
    ask_ok(&fixture, "agent.reset", "{\"agent\":\"kudu\"}");
    while (!started.called)
        g_main_context_iteration(fixture.context, TRUE);
    g_assert_nonnull(started.error);
    g_assert_nonnull(strstr(started.error, "stopped before it had started"));

    g_free(started.error);
    fixture_teardown(&fixture);
}

/* A machine slow to stop does not hold the daemon, for stop or restart. */
static void
test_a_stop_keeps_the_loop(void)
{
    static const gchar *const kinds[] = { "agent.stop", "agent.restart" };
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    guint i;

    fixture_setup(&fixture,
                  "agents:\n  - id: kudu\n    env:\n"
                  "      FAKE_LIBRECLAW_SLEEP: \"60\"\n"
                  "    runtime:\n      restart: never\n");
    box = give_box(&fixture, "kudu", 0);

    for (i = 0; i < G_N_ELEMENTS(kinds); i++) {
        g_autoptr(GError) error = NULL;
        Ask ask;

        g_test_message("%s", kinds[i]);
        box->hold_ms = 0;
        g_assert_true(clawt_daemon_start_agent(fixture.daemon, "kudu",
                                               &error));
        g_assert_no_error(error);
        box->hold_ms = HELD_MS;

        ask_begin(&fixture, &ask, kinds[i], "{\"agent\":\"kudu\"}");
        ask_wait(&fixture, &ask);
        g_assert_no_error(ask.error);
        g_assert_cmpuint(ask.ticks, >=, MIN_TICKS);
        ask_clear(&ask);

        g_assert_cmpint(g_atomic_int_get(&box->stops), ==, (gint)i + 1);
        g_assert_cmpint(g_atomic_int_get(&box->on_main), ==, 0);
        g_assert_cmpint(clawt_agent_get_state(agent_of(&fixture, "kudu")),
                        ==, i == 0 ? CLAWT_AGENT_STATE_STOPPED
                                   : CLAWT_AGENT_STATE_STARTING);
    }

    fixture_teardown(&fixture);
}

/* ── A machine going down, whoever asked (VENTURE #1014) ─────────── */

#define SLOW_RUNTIME \
    "    env:\n      FAKE_LIBRECLAW_SLEEP: \"60\"\n" \
    "    runtime:\n      restart: never\n      autostart: false\n"

#define SHARED_FLEET \
    "computers:\n  - id: alpha\n    type: vm\n" \
    "    vm:\n      backend: qemu\n" \
    "agents:\n" \
    "  - id: kudu\n" SLOW_RUNTIME \
    "    computer:\n      use: alpha\n" \
    "  - id: oryx\n" SLOW_RUNTIME \
    "    computer:\n      use: alpha\n"

/* Until every machine on its way down is down. */
static void
wait_machines_down(Fixture *fixture)
{
    gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

    while (fixture->daemon->machines_down > 0) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture->context, TRUE);
    }
}

static void
wait_for_count(Fixture *fixture, gint *count, gint wanted)
{
    gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

    while (g_atomic_int_get(count) < wanted) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture->context, TRUE);
    }
}

static void
start_now(Fixture *fixture, const gchar *id)
{
    g_autoptr(GError) error = NULL;

    g_assert_true(clawt_daemon_start_agent(fixture->daemon, id, &error));
    g_assert_no_error(error);
    clawt_daemon_render_flush(fixture->daemon);
}

/* What the agent's own libreclaw does: @id is RUNNING while this is open. */
static GSocketConnection *
link_agent(Fixture *fixture, const gchar *id)
{
    g_autofree gchar *path = g_build_filename(fixture->dir, "state",
                                              "agents.sock", NULL);
    g_autofree gchar *state = clawt_config_agent_state_dir(
        clawt_daemon_get_config(fixture->daemon), id);
    g_autofree gchar *token_path = g_build_filename(state, "token", NULL);
    g_autofree gchar *token = NULL;
    g_autofree gchar *hello = NULL;
    g_autoptr(GSocketClient) client = g_socket_client_new();
    g_autoptr(GSocketAddress) address = g_unix_socket_address_new(path);
    g_autoptr(GError) error = NULL;
    GSocketConnection *connection;

    g_assert_true(g_file_get_contents(token_path, &token, NULL, NULL));
    connection = g_socket_client_connect(client,
                                         G_SOCKET_CONNECTABLE(address), NULL,
                                         &error);
    g_assert_no_error(error);
    hello = g_strdup_printf(
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":"
        "{\"agent_id\":\"%s\",\"token\":\"%s\"}}\n", id, g_strstrip(token));
    g_assert_true(g_output_stream_write_all(
        g_io_stream_get_output_stream(G_IO_STREAM(connection)), hello,
        strlen(hello), NULL, NULL, &error));
    g_assert_no_error(error);
    wait_for_state(fixture, id, CLAWT_AGENT_STATE_RUNNING);
    return connection;
}

/* Two agents, one machine: the last of them to stop takes it down. */
static void
test_a_shared_machine_keeps_the_loop(void)
{
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    Started started = { 0 };
    Ask ask;

    fixture_setup(&fixture, SHARED_FLEET);
    box = give_box(&fixture, "kudu", 0);
    clawt_agent_set_computer(agent_of(&fixture, "oryx"), CLAWT_COMPUTER(box));
    start_now(&fixture, "kudu");
    start_now(&fixture, "oryx");
    box->hold_ms = HELD_MS;

    /* not from under the other */
    ask_ok(&fixture, "agent.stop", "{\"agent\":\"kudu\"}");
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 0);

    ask_begin(&fixture, &ask, "agent.stop", "{\"agent\":\"oryx\"}");
    wait_for_state(&fixture, "oryx", CLAWT_AGENT_STATE_STOPPED);

    /* nobody starts on it while it goes; one nobody waits for is kept */
    clawt_daemon_start_agent_then(fixture.daemon, "kudu", on_started,
                                  &started, NULL);
    while (!started.called)
        g_main_context_iteration(fixture.context, TRUE);
    g_assert_nonnull(started.error);
    g_assert_nonnull(strstr(started.error, "is being stopped"));
    clawt_daemon_start_agent_background(fixture.daemon, "kudu");
    g_assert_false(ask.done);

    ask_wait(&fixture, &ask);
    g_assert_no_error(ask.error);
    g_assert_cmpuint(ask.ticks, >=, MIN_TICKS);
    ask_clear(&ask);
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 1);
    g_assert_cmpint(g_atomic_int_get(&box->on_main), ==, 0);
    wait_for_state(&fixture, "kudu", CLAWT_AGENT_STATE_STARTING);

    g_free(started.error);
    fixture_teardown(&fixture);
}

/*
 * One agent stops while another is still coming up on their machine: it
 * stays up for that one -- and goes when that start is stopped too, which
 * is then the last that wanted it.
 */
static void
test_a_shared_machine_waits_for_a_start(void)
{
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    Started started = { 0 };

    fixture_setup(&fixture, SHARED_FLEET);
    box = give_box(&fixture, "kudu", 0);
    clawt_agent_set_computer(agent_of(&fixture, "oryx"), CLAWT_COMPUTER(box));
    start_now(&fixture, "kudu");

    clawt_daemon_start_agent_then(fixture.daemon, "oryx", on_started,
                                  &started, NULL);
    ask_ok(&fixture, "agent.stop", "{\"agent\":\"kudu\"}");
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 0);
    wait_for_state(&fixture, "oryx", CLAWT_AGENT_STATE_STARTING);
    g_assert_null(started.error);

    /* again, with that start stopped while it is bringing it up */
    start_now(&fixture, "kudu");
    ask_ok(&fixture, "agent.stop", "{\"agent\":\"oryx\"}");
    box->hold_ms = 2 * HELD_MS;
    clawt_daemon_start_agent_then(fixture.daemon, "oryx", on_started,
                                  &started, NULL);
    clawt_daemon_stop_agent_then(fixture.daemon, "kudu", NULL, NULL, NULL);
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 0);
    clawt_daemon_stop_agent_then(fixture.daemon, "oryx", NULL, NULL, NULL);
    wait_for_count(&fixture, &box->stops, 1);
    wait_machines_down(&fixture);
    g_assert_nonnull(started.error);
    g_assert_cmpint(clawt_computer_get_state(CLAWT_COMPUTER(box)), ==,
                    CLAWT_COMPUTER_STATE_STOPPED);

    g_free(started.error);
    fixture_teardown(&fixture);
}

/*
 * An agent stopped on its way up and removed before that start is over
 * leaves the machine to whoever runs on it.  Its entry has gone by then,
 * and with nobody on the machine it still goes down, once, as the shared
 * machine it is.
 */
static void
test_a_removed_start_leaves_a_shared_machine(void)
{
    guint i;

    for (i = 0; i < 2; i++) {
        gboolean used = i == 0;
        Fixture fixture = { 0 };
        g_autoptr(TestBox) box = NULL;
        Started started = { 0 };

        g_test_message("%s", used ? "kudu is on it" : "nobody is on it");
        fixture_setup(&fixture, SHARED_FLEET);
        box = give_box(&fixture, "kudu", 0);
        clawt_agent_set_computer(agent_of(&fixture, "oryx"),
                                 CLAWT_COMPUTER(box));
        if (used)
            start_now(&fixture, "kudu");
        box->hold_ms = 2 * HELD_MS;

        clawt_daemon_start_agent_then(fixture.daemon, "oryx", on_started,
                                      &started, NULL);
        while (g_atomic_int_get(&box->in_verb) == 0)
            g_main_context_iteration(fixture.context, TRUE);
        ask_ok(&fixture, "agent.stop", "{\"agent\":\"oryx\"}");
        ask_ok(&fixture, "agent.remove", "{\"agent\":\"oryx\"}");
        g_assert_null(config_of(&fixture, "oryx"));
        g_assert_false(started.called);

        while (!started.called)
            g_main_context_iteration(fixture.context, TRUE);
        g_assert_nonnull(started.error);

        /* on its way down as alpha, which is what kudu's start asks after */
        if (!used)
            g_assert_false(clawt_daemon_machine_check_startable(
                fixture.daemon, "kudu", NULL));
        wait_machines_down(&fixture);
        g_assert_cmpint(g_atomic_int_get(&box->stops), ==, used ? 0 : 1);
        g_assert_cmpint(clawt_computer_get_state(CLAWT_COMPUTER(box)), ==,
                        used ? CLAWT_COMPUTER_STATE_RUNNING
                             : CLAWT_COMPUTER_STATE_STOPPED);

        g_free(started.error);
        fixture_teardown(&fixture);
    }
}

/*
 * An idle agent's machine goes down off the loop, and the message that
 * wakes it meanwhile is not lost: it is up again once the machine is free.
 */
static void
test_an_idle_stop_keeps_the_loop(void)
{
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    g_autoptr(GSocketConnection) link = NULL;
    gint64 *since;
    guint before;

    fixture_setup(&fixture,
                  "agents:\n  - id: kudu\n" SLOW_RUNTIME
                  "      idle_stop_hours: 1\n");
    box = give_box(&fixture, "kudu", 0);
    start_now(&fixture, "kudu");
    link = link_agent(&fixture, "kudu");
    box->hold_ms = HELD_MS;

    since = g_hash_table_lookup(fixture.daemon->idle_started, "kudu");
    g_assert_nonnull(since);
    *since -= 2 * 3600;
    before = fixture.ticks;
    clawt_daemon_idle_tick(fixture.daemon);
    g_assert_true(clawt_daemon_idle_is_asleep(fixture.daemon, "kudu"));
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 0);

    ask_ok(&fixture, "msg.send",
           "{\"target\":\"kudu\",\"body\":\"are you there?\"}");
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 0);
    wait_machines_down(&fixture);
    g_assert_cmpuint(fixture.ticks - before, >=, MIN_TICKS);
    g_assert_cmpint(g_atomic_int_get(&box->on_main), ==, 0);

    wait_for_state(&fixture, "kudu", CLAWT_AGENT_STATE_STARTING);
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 1);

    g_io_stream_close(G_IO_STREAM(link), NULL, NULL);
    fixture_teardown(&fixture);
}

/* A pod's stop_agent and restart_agent, on events nothing else sends. */
static void
test_a_pod_stop_keeps_the_loop(void)
{
    static const gchar *const kinds[] = { "trigger.changed",
                                          "trigger.verified" };
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    guint i;

    fixture.pod = "pod w = clawtilla->new(\"kudu\");\n"
                  "w->on_trigger_changed =>\n"
                  "    clawtilla->stop_agent(agent: \"kudu\");\n"
                  "w->on_trigger_verified =>\n"
                  "    clawtilla->restart_agent(agent: \"kudu\");\n";
    fixture_setup(&fixture, "agents:\n  - id: kudu\n" SLOW_RUNTIME);
    box = give_box(&fixture, "kudu", 0);

    for (i = 0; i < G_N_ELEMENTS(kinds); i++) {
        guint before;

        g_test_message("%s", kinds[i]);
        box->hold_ms = 0;
        start_now(&fixture, "kudu");
        box->hold_ms = HELD_MS;

        before = fixture.ticks;
        clawt_event_bus_emit(clawt_daemon_get_event_bus(fixture.daemon),
                             kinds[i], "kudu");
        wait_for_count(&fixture, &box->stops, (gint)i + 1);
        wait_machines_down(&fixture);
        g_assert_cmpuint(fixture.ticks - before, >=, MIN_TICKS);
        g_assert_cmpint(g_atomic_int_get(&box->on_main), ==, 0);
        if (i == 1)
            wait_for_state(&fixture, "kudu", CLAWT_AGENT_STATE_STARTING);
        g_assert_cmpint(clawt_agent_get_state(agent_of(&fixture, "kudu")),
                        ==, i == 0 ? CLAWT_AGENT_STATE_STOPPED
                                   : CLAWT_AGENT_STATE_STARTING);
    }

    fixture_teardown(&fixture);
}

static gboolean
note_rebuilt(ClawtDaemon *daemon, const gchar *agent_id, gchar **out_note,
             gpointer data, GError **error)
{
    (void)out_note;
    (void)error;
    g_assert_cmpint(clawt_agent_get_state(clawt_agent_manager_get(
                        daemon->agents, agent_id)), ==,
                    CLAWT_AGENT_STATE_STOPPED);
    g_assert_cmpuint(daemon->machines_down, ==, 0);
    (*(gint *)data)++;
    return TRUE;
}

/* The operator's yes to a rebuild @id asked for. */
static void
approve_rebuild(Fixture *fixture, const gchar *id)
{
    g_autoptr(ClawtDecision) decision = clawt_decision_new(
        CLAWT_REBUILD_DECISION_PREFIX "1", id, "rebuild it?");

    clawt_decision_answer(decision, "approve",
                          g_get_real_time() / G_USEC_PER_SEC);
    g_assert_true(clawt_daemon_rebuild_settle(fixture->daemon, decision,
                                              "answered"));
}

/* An approved rebuild stops the machine first, and waits for that. */
static void
test_a_rebuilds_stop_keeps_the_loop(void)
{
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    gint rebuilt = 0;
    guint before;

    fixture_setup(&fixture, "agents:\n  - id: kudu\n" SLOW_RUNTIME);
    fixture.daemon->rebuild_func = note_rebuilt;
    fixture.daemon->rebuild_func_data = &rebuilt;
    box = give_box(&fixture, "kudu", 0);
    start_now(&fixture, "kudu");
    box->hold_ms = HELD_MS;

    before = fixture.ticks;
    approve_rebuild(&fixture, "kudu");
    wait_for_count(&fixture, &rebuilt, 1);
    g_assert_cmpuint(fixture.ticks - before, >=, MIN_TICKS);
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 1);
    g_assert_cmpint(g_atomic_int_get(&box->on_main), ==, 0);
    wait_for_state(&fixture, "kudu", CLAWT_AGENT_STATE_STARTING);

    /* and one the daemon stops under is not begun */
    approve_rebuild(&fixture, "kudu");
    wait_for_state(&fixture, "kudu", CLAWT_AGENT_STATE_STOPPED);
    clawt_daemon_stop(fixture.daemon);
    g_assert_cmpint(rebuilt, ==, 1);
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 2);

    fixture_teardown(&fixture);
}

/*
 * The agent is removed, machine and all, while its machine is still being
 * stopped: the removal waits for the stop rather than race it.
 */
static void
test_a_removal_waits_for_the_stop(void)
{
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    Ask stop;
    Ask removal;

    fixture_setup(&fixture, "agents:\n  - id: kudu\n" SLOW_RUNTIME
                            "  - id: oryx\n");
    box = give_box(&fixture, "kudu", 0);
    start_now(&fixture, "kudu");
    box->hold_ms = HELD_MS;

    ask_begin(&fixture, &stop, "agent.stop", "{\"agent\":\"kudu\"}");
    wait_for_state(&fixture, "kudu", CLAWT_AGENT_STATE_STOPPED);
    ask_begin(&fixture, &removal, "agent.remove",
              "{\"agent\":\"kudu\",\"remove_computer\":true}");
    while (agent_of(&fixture, "kudu") != NULL)
        g_main_context_iteration(fixture.context, TRUE);
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 0);

    ask_wait(&fixture, &stop);
    g_assert_no_error(stop.error);
    g_assert_cmpint(g_atomic_int_get(&box->teardowns), ==, 0);
    ask_wait(&fixture, &removal);
    g_assert_no_error(removal.error);
    g_assert_cmpint(g_atomic_int_get(&box->teardowns), ==, 1);
    g_assert_cmpint(g_atomic_int_get(&box->overlaps), ==, 0);
    g_assert_cmpint(clawt_computer_get_state(CLAWT_COMPUTER(box)), ==,
                    CLAWT_COMPUTER_STATE_ABSENT);
    g_assert_cmpint(g_atomic_int_get(&box->on_main), ==, 0);
    ask_clear(&stop);
    ask_clear(&removal);

    fixture_teardown(&fixture);
}

/*
 * A rebuild is refused while somebody is bringing the machine up: another
 * agent on a shared one, whose state says `stopped` until its launch and
 * `starting` until it links, or `computer start` itself.
 */
static void
test_no_rebuild_under_a_start(void)
{
    static const gchar *const rebuild = "{\"agent\":\"kudu\"}";
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    Ask up;

    fixture_setup(&fixture, SHARED_FLEET);
    box = give_box(&fixture, "kudu", HELD_MS);
    clawt_agent_set_computer(agent_of(&fixture, "oryx"), CLAWT_COMPUTER(box));

    clawt_daemon_start_agent_background(fixture.daemon, "oryx");
    g_assert_cmpint(clawt_agent_get_state(agent_of(&fixture, "oryx")), ==,
                    CLAWT_AGENT_STATE_STOPPED);
    ask_refused(&fixture, "computer.rebuild", rebuild,
                "oryx is running or on the way up on it; stop oryx");
    ask_refused(&fixture, "computer.stop", rebuild, "stop oryx");
    wait_for_state(&fixture, "oryx", CLAWT_AGENT_STATE_STARTING);
    ask_refused(&fixture, "computer.rebuild", rebuild, "stop oryx");
    ask_ok(&fixture, "agent.stop", "{\"agent\":\"oryx\"}");

    /* the machine alone, with no agent of it up or coming up */
    ask_begin(&fixture, &up, "computer.start", rebuild);
    ask_refused(&fixture, "computer.rebuild", rebuild, "is being started");
    g_assert_false(up.done);

    /* which an agent may join, as it always could */
    clawt_daemon_start_agent_background(fixture.daemon, "kudu");
    g_assert_true(clawt_daemon_start_pending(fixture.daemon, "kudu"));
    ask_wait(&fixture, &up);
    g_assert_no_error(up.error);
    ask_clear(&up);
    wait_for_state(&fixture, "kudu", CLAWT_AGENT_STATE_STARTING);
    g_assert_cmpint(g_atomic_int_get(&box->teardowns), ==, 0);

    fixture_teardown(&fixture);
}

/* A daemon that stops waits for it, and starts nothing afterwards. */
static void
test_a_stopping_daemon_waits_for_the_machine(void)
{
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    Ask restart;

    fixture_setup(&fixture, "agents:\n  - id: kudu\n" SLOW_RUNTIME);
    box = give_box(&fixture, "kudu", 0);
    start_now(&fixture, "kudu");
    box->hold_ms = HELD_MS;

    ask_begin(&fixture, &restart, "agent.restart", "{\"agent\":\"kudu\"}");
    wait_for_state(&fixture, "kudu", CLAWT_AGENT_STATE_STOPPED);
    clawt_daemon_stop(fixture.daemon);
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 1);
    g_assert_cmpint(g_atomic_int_get(&box->starts), ==, 1);
    g_assert_cmpint(clawt_agent_get_state(agent_of(&fixture, "kudu")), ==,
                    CLAWT_AGENT_STATE_STOPPED);

    ask_wait(&fixture, &restart);
    g_assert_nonnull(restart.error);
    ask_clear(&restart);
    fixture_teardown(&fixture);
}

/* ── Helpers ─────────────────────────────────────────────────────── */

#define PARENT_AGENT \
    "agents:\n  - id: kudu\n    tools:\n      ephemeral: true\n" \
    "    computer:\n      type: container\n      container:\n" \
    "        name: kudus-own\n        image: fedora:latest\n"

/* A reaped helper takes its container with it, off the loop. */
static void
test_a_reaped_helper_takes_its_container(void)
{
    static const gchar *const kinds[] = { "agent.reap", "agent.remove" };
    Fixture fixture = { 0 };
    guint i;

    fixture_setup(&fixture, "agents:\n  - id: kudu\n    tools:\n"
                            "      ephemeral: true\n");

    for (i = 0; i < G_N_ELEMENTS(kinds); i++) {
        g_autoptr(JsonNode) args = json_from_string(
            "{\"description\":\"reads the logs\"}", NULL);
        g_autoptr(TestBox) box = NULL;
        g_autoptr(GError) error = NULL;
        g_autofree gchar *child = NULL;
        g_autofree gchar *json = NULL;
        g_autofree gchar *record = NULL;
        Ask ask;

        child = clawt_daemon_ephemeral_spawn(fixture.daemon, "kudu",
                                             json_node_get_object(args),
                                             &error);
        g_assert_no_error(error);
        box = give_box(&fixture, child, HELD_MS);
        json = g_strdup_printf("{\"agent\":\"%s\",\"force\":true}", child);

        record = g_strdup_printf("%s/state/teardowns/%s.yaml", fixture.dir,
                                 child);

        ask_begin(&fixture, &ask, kinds[i], json);
        while (agent_of(&fixture, child) != NULL)
            g_main_context_iteration(fixture.context, TRUE);
        g_assert_true(g_file_test(record, G_FILE_TEST_EXISTS));
        ask_wait(&fixture, &ask);
        g_assert_no_error(ask.error);
        g_assert_false(g_file_test(record, G_FILE_TEST_EXISTS));
        g_assert_cmpuint(ask.ticks, >=, MIN_TICKS);
        ask_clear(&ask);

        g_assert_null(agent_of(&fixture, child));
        g_assert_cmpint(g_atomic_int_get(&box->teardowns), ==, 1);
        g_assert_cmpint(g_atomic_int_get(&box->on_main), ==, 0);
    }

    fixture_teardown(&fixture);
}

/* A helper stopped as it came up is not tried again behind the stop. */
static void
test_a_stopped_helper_is_not_retried(void)
{
    Fixture fixture = { 0 };
    g_autoptr(JsonNode) args = json_from_string(
        "{\"description\":\"reads the logs\"}", NULL);
    g_autoptr(TestBox) box = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *child = NULL;
    gint64 until;

    fixture_setup(&fixture, "agents:\n  - id: kudu\n    tools:\n"
                            "      ephemeral: true\n");
    fixture.daemon->ephemeral_no_start = TRUE;
    child = clawt_daemon_ephemeral_spawn(fixture.daemon, "kudu",
                                         json_node_get_object(args), &error);
    g_assert_no_error(error);
    fixture.daemon->ephemeral_no_start = FALSE;
    fixture.daemon->ephemeral_retry_ms = 20;
    box = give_box(&fixture, child, 0);

    clawt_daemon_ephemeral_start(fixture.daemon, child);
    g_assert_true(clawt_daemon_stop_agent(fixture.daemon, child, TRUE));

    until = g_get_monotonic_time() + HELD_MS * 1000;
    while (g_get_monotonic_time() < until)
        g_main_context_iteration(fixture.context, TRUE);
    g_assert_cmpint(clawt_agent_get_state(agent_of(&fixture, child)), ==,
                    CLAWT_AGENT_STATE_STOPPED);
    /* not up and gone again in between, either */
    g_assert_cmpint(g_atomic_int_get(&box->starts), ==, 0);

    fixture_teardown(&fixture);
}

/* A helper's container is its own, whatever its parent's is called. */
static void
test_a_helper_has_its_own_container_name(void)
{
    Fixture fixture = { 0 };
    ClawtAgentConfig *helper;

    fixture_setup(&fixture, PARENT_AGENT);
    helper = clawt_config_add_ephemeral_agent(
        clawt_daemon_get_config(fixture.daemon), "helper", "kudu", NULL);
    g_assert_nonnull(helper);
    g_assert_cmpstr(clawt_agent_config_get_string(
                        config_of(&fixture, "kudu"),
                        "computer.container.name"), ==, "kudus-own");
    g_assert_cmpstr(clawt_agent_config_get_string(
                        helper, "computer.container.name"), !=, "kudus-own");
    g_assert_cmpstr(clawt_agent_config_get_string(
                        helper, "computer.container.image"), ==,
                    "fedora:latest");
    clawt_config_remove_ephemeral_agent(
        clawt_daemon_get_config(fixture.daemon), "helper");

    fixture_teardown(&fixture);
}

/*
 * A skill test's scratch agent takes its machine down with it (VENTURE
 * #1020): the container is the copy's own, made for the one run, and was
 * left running under an agent that no longer existed.
 */
static void
test_a_skill_test_stops_its_machine(void)
{
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    g_autoptr(JsonNode) ran = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *skill = NULL;
    g_autofree gchar *test = NULL;
    JsonObject *run;
    gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

    fixture_setup(&fixture, "agents:\n  - id: oryx\n    computer:\n"
                            "      type: none\n    env:\n"
                            "      FAKE_LIBRECLAW_SLEEP: \"60\"\n");
    dir = g_build_filename(fixture.dir, "skills", "notes", "tests", NULL);
    skill = g_build_filename(fixture.dir, "skills", "notes", "SKILL.md",
                             NULL);
    test = g_build_filename(dir, "a.yaml", NULL);
    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(skill,
        "---\nname: notes\ndescription: Use this for notes\n---\nx\n", -1,
        NULL));
    g_assert_true(g_file_set_contents(test,
        "input: \"Notes\"\nexpect: [\"ok\"]\n", -1, NULL));
    ask_ok(&fixture, "skill.reload", "{}");

    ran = handle(&fixture, "skill.test_run",
                 "{\"skill\":\"notes\",\"agent\":\"oryx\"}");
    g_assert_false(clawt_ipc_frame_is_error(ran));
    run = json_array_get_object_element(json_object_get_array_member(
        clawt_ipc_frame_get_payload(ran), "runs"), 0);

    /* Launched is enough: the fake never dials in, so it stays STARTING. */
    while (clawt_agent_get_state(agent_of(&fixture,
               json_object_get_string_member(run, "agent"))) ==
           CLAWT_AGENT_STATE_STOPPED) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, TRUE);
    }
    box = give_box(&fixture, json_object_get_string_member(run, "agent"), 0);

    clawt_task_manager_complete(clawt_daemon_get_tasks(fixture.daemon),
                                json_object_get_string_member(run, "task"),
                                "ok");

    /* The agent goes from an idle, and its machine on a thread. */
    while (agent_of(&fixture, json_object_get_string_member(run, "agent")) !=
               NULL || g_atomic_int_get(&box->stops) == 0) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, TRUE);
    }
    g_assert_cmpint(g_atomic_int_get(&box->on_main), ==, 0);

    fixture_teardown(&fixture);
}

/* ── A start that fails ──────────────────────────────────────────── */

/* It lets go of its state directory: the next start may be here too. */
static void
test_a_failed_start_lets_go(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-lifecycle-XXXXXX", NULL);
    g_autofree gchar *file = g_build_filename(dir, "file", NULL);
    g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
    g_autoptr(GMainContext) context = g_main_context_new();
    static const gchar *const sockets[] = { "file/daemon.sock",
                                            "daemon.sock" };
    ClawtDaemon *daemons[2];
    guint i;

    g_assert_true(g_file_set_contents(file, "", -1, NULL));

    for (i = 0; i < 2; i++) {
        g_autoptr(GError) error = NULL;
        g_autofree gchar *yaml = g_strdup_printf(
            "daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
            "  socket: \"%s/%s\"\n  automation_dir: \"%s/pods\"\n"
            "secrets:\n  dir: \"%s/secrets\"\nskills:\n"
            "  dir: \"%s/skills\"\ndefaults:\n"
            "  workspace_root: \"%s/agents\"\n",
            dir, dir, sockets[i], dir, dir, dir, dir);

        g_assert_true(g_file_set_contents(path, yaml, -1, NULL));
        daemons[i] = clawt_daemon_new(path, context);

        /* the first cannot have its socket; the second can */
        g_assert_cmpint(clawt_daemon_start(daemons[i], &error), ==, i == 1);
        if (error != NULL)
            g_test_message("%s", error->message);
        g_assert_cmpint(error == NULL, ==, i == 1);
    }

    /* and so can the one that failed, once what stopped it is put right */
    clawt_daemon_stop(daemons[1]);
    clawt_test_daemon_stopped();
    g_assert_cmpint(g_unlink(file), ==, 0);
    g_assert_cmpint(g_mkdir(file, 0700), ==, 0);
    {
        g_autoptr(GError) error = NULL;

        g_assert_true(clawt_daemon_start(daemons[0], &error));
        g_assert_no_error(error);
    }

    for (i = 0; i < 2; i++) {
        clawt_daemon_stop(daemons[i]);
        clawt_test_daemon_stopped();
        g_object_unref(daemons[i]);
    }
    while (g_main_context_iteration(context, FALSE))
        ;
    clawt_test_remove_tree(dir);
}

int
main(int argc, char **argv)
{
    g_autofree gchar *data = g_dir_make_tmp("clawt-lifecycle-data-XXXXXX",
                                            NULL);
    g_autofree gchar *runtime = g_build_filename(data, "run", NULL);
    gint status;

    g_setenv("XDG_DATA_HOME", data, TRUE);
    /* a qemu guest's control socket, removed with the guest */
    g_assert_cmpint(g_mkdir(runtime, 0700), ==, 0);
    g_setenv("XDG_RUNTIME_DIR", runtime, TRUE);
    clawt_test_init(&argc, &argv);
    /* a refused save and a reload over one warn, which is the case here */
    g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR);

    g_test_add_func("/agent-lifecycle/remove/refused-destroys-nothing",
                    test_a_refused_removal_destroys_nothing);
    g_test_add_func("/agent-lifecycle/remove/finished-by-the-next-start",
                    test_a_cut_short_removal_is_finished);
    g_test_add_func("/agent-lifecycle/remove/not-on-a-guess",
                    test_a_removal_is_not_finished_on_a_guess);
    g_test_add_func("/agent-lifecycle/remove/unasked-stays-on-the-record",
                    test_an_unasked_machine_stays_on_the_record);
    g_test_add_func("/agent-lifecycle/remove/keeps-the-loop",
                    test_a_removal_keeps_the_loop);
    g_test_add_func("/agent-lifecycle/remove/forgets-its-conversations",
                    test_a_removed_agent_is_forgotten);
    g_test_add_func("/agent-lifecycle/session/deleted-is-forgotten",
                    test_a_deleted_session_is_forgotten);
    g_test_add_func("/agent-lifecycle/whose-conversation",
                    test_whose_conversation);
    g_test_add_func("/agent-lifecycle/forget/names-one-directory",
                    test_forget_names_one_directory);
    g_test_add_func("/agent-lifecycle/rename/refused-is-undone",
                    test_a_refused_rename_is_undone);
    g_test_add_func("/agent-lifecycle/rename/leaves-the-writer-free",
                    test_a_rename_leaves_the_writer_free);
    g_test_add_func("/agent-lifecycle/rename/keeps-the-hold",
                    test_a_rename_keeps_the_hold);
    g_test_add_func("/agent-lifecycle/rename/moves-its-handoffs",
                    test_a_rename_moves_its_handoffs);
    g_test_add_func("/agent-lifecycle/rename/moves-its-decisions",
                    test_a_rename_moves_its_decisions);
    g_test_add_func("/agent-lifecycle/stop/reaches-a-start-on-its-way",
                    test_a_stop_reaches_a_start_on_its_way);
    g_test_add_func("/agent-lifecycle/rename/takes-what-was-said",
                    test_a_rename_takes_what_was_said);
    g_test_add_func("/agent-lifecycle/restart/keeps-the-socket",
                    test_a_restart_keeps_the_socket);
    g_test_add_func("/agent-lifecycle/stop/unsettled-is-left-alone",
                    test_an_unsettled_agent_is_left_alone);
    g_test_add_func("/agent-lifecycle/helper/stopped-is-not-retried",
                    test_a_stopped_helper_is_not_retried);
    g_test_add_func("/agent-lifecycle/stop/keeps-the-loop",
                    test_a_stop_keeps_the_loop);
    g_test_add_func("/agent-lifecycle/machine/shared-keeps-the-loop",
                    test_a_shared_machine_keeps_the_loop);
    g_test_add_func("/agent-lifecycle/machine/shared-waits-for-a-start",
                    test_a_shared_machine_waits_for_a_start);
    g_test_add_func("/agent-lifecycle/machine/a-removed-start-leaves-it",
                    test_a_removed_start_leaves_a_shared_machine);
    g_test_add_func("/agent-lifecycle/machine/idle-keeps-the-loop",
                    test_an_idle_stop_keeps_the_loop);
    g_test_add_func("/agent-lifecycle/machine/pod-keeps-the-loop",
                    test_a_pod_stop_keeps_the_loop);
    g_test_add_func("/agent-lifecycle/machine/rebuild-keeps-the-loop",
                    test_a_rebuilds_stop_keeps_the_loop);
    g_test_add_func("/agent-lifecycle/machine/removal-waits-for-the-stop",
                    test_a_removal_waits_for_the_stop);
    g_test_add_func("/agent-lifecycle/machine/no-rebuild-under-a-start",
                    test_no_rebuild_under_a_start);
    g_test_add_func("/agent-lifecycle/machine/a-stopping-daemon-waits",
                    test_a_stopping_daemon_waits_for_the_machine);
    g_test_add_func("/agent-lifecycle/reap/takes-its-container",
                    test_a_reaped_helper_takes_its_container);
    g_test_add_func("/agent-lifecycle/helper/has-its-own-container-name",
                    test_a_helper_has_its_own_container_name);
    g_test_add_func("/agent-lifecycle/skill-test/stops-its-machine",
                    test_a_skill_test_stops_its_machine);
    g_test_add_func("/agent-lifecycle/daemon/a-failed-start-lets-go",
                    test_a_failed_start_lets_go);

    status = g_test_run();
    clawt_test_remove_tree(data);
    return status;
}
